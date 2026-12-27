/*
 * v676 / v678 (GPU design 50, 54.3), "n10bthelper gpuc <part>": the Metal parts through N10Metal over the gallium driver, one per
 * process, with our own metallib (n10c2.metal). 2: C1 (a pass that only clears) and C2 (one triangle); 3 indexed quad with a vertex
 * descriptor and scissor; 4 blending; 5 textured quads; 6 half values and control flow; 7 a buffer changed between command buffers, load
 * action Load, setVertexBytes; 8 create / draw / release rounds; 9 speed; 10 C2 again after two refused shaders.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10gputest.h"
#include "n10c_scenes.h"
#include "n10c2_metallib.h"             /* n10c2_metallib[], n10c2_metallib_len: made by the workflow from n10c2.metal */

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);

@protocol N10AcceleratorDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

#define N10_BUNDLE      "/System/Library/Extensions/N10Metal.bundle"
#define C_BACK          0xffff0000u     /* (0, 0, 1, 1) as RGBA8 in a little-endian word */
#define C_ROUNDS        300u

static uint32_t c_conn, c_part;
static id<MTLDevice> c_dev;
static id<MTLCommandQueue> c_q;
static id<MTLLibrary> c_lib;
static id<MTLTexture> c_target;
static void (*c_stats)(uint32_t *buffers, uint64_t *bytes);
static uint32_t c_px[4096];

static uint32_t
c_done_jobs(uint32_t conn)
{
	uint64_t s[N10_STATS] = { 0 };

	(void)n10t_call(conn, N10_SEL_STATS, NULL, 0, s, N10_STATS, NULL, 0);
	return (uint32_t)s[N10_STAT_DONE];
}

/* 1 = every channel within 1 of want */
static int
c_near(uint32_t got, uint32_t want)
{
	for (int c = 0; c < 32; c += 8) {
		int d = (int)(got >> c & 0xffu) - (int)(want >> c & 0xffu);

		if (d > 1 || d < -1) {
			return 0;
		}
	}
	return 1;
}

static MTLRenderPassDescriptor *
c_pass(id<MTLTexture> tex, MTLLoadAction load, double r, double g, double b)
{
	MTLRenderPassDescriptor *pd = [NSClassFromString(@"MTLRenderPassDescriptor") renderPassDescriptor];

	pd.colorAttachments[0].texture = tex;
	pd.colorAttachments[0].loadAction = load;
	pd.colorAttachments[0].storeAction = MTLStoreActionStore;
	pd.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
	return pd;
}

/* the caller owns it */
static id<MTLTexture>
c_texture(MTLPixelFormat format, NSUInteger w, NSUInteger h, const void *data, NSUInteger row)
{
	MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
	id<MTLTexture> t;

	[td setTextureType:MTLTextureType2D];
	[td setPixelFormat:format];
	[td setWidth:w];
	[td setHeight:h];
	[td setStorageMode:MTLStorageModeShared];
	[td setUsage:data != NULL ? MTLTextureUsageShaderRead : MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
	t = [c_dev newTextureWithDescriptor:td];
	[td release];
	if (t != nil && data != NULL) {
		[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:data bytesPerRow:row];
	}
	return t;
}

/* kind: 0 plain, 1 with the vertex descriptor of C3, 2 blending one / one minus source alpha; the caller owns it */
static id<MTLRenderPipelineState>
c_pipeline(NSString *vs, NSString *fs, int kind)
{
	MTLRenderPipelineDescriptor *d = [[NSClassFromString(@"MTLRenderPipelineDescriptor") alloc] init];
	id<MTLFunction> vf = [c_lib newFunctionWithName:vs], ff = [c_lib newFunctionWithName:fs];
	id<MTLRenderPipelineState> ps = nil;
	NSError *err = nil;

	d.vertexFunction = vf;
	d.fragmentFunction = ff;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	if (kind == 1) {
		MTLVertexDescriptor *vd = [NSClassFromString(@"MTLVertexDescriptor") vertexDescriptor];

		vd.attributes[0].format = MTLVertexFormatFloat4;
		vd.attributes[0].offset = 0;
		vd.attributes[0].bufferIndex = 0;
		vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
		vd.attributes[1].offset = 16;
		vd.attributes[1].bufferIndex = 0;
		vd.layouts[0].stride = sizeof(struct cs_vertex);
		d.vertexDescriptor = vd;
	} else if (kind == 2) {
		d.colorAttachments[0].blendingEnabled = YES;
		d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	}
	if (vf != nil && ff != nil) {
		ps = [c_dev newRenderPipelineStateWithDescriptor:d error:&err];
	}
	if (ps == nil) {
		n10g_say(c_conn, "N678C%u pipe fail: %.90s", c_part, [[err localizedDescription] UTF8String] ?: "no function");
	}
	[d release];
	[vf release];
	[ff release];
	return ps;
}

static void
c_finish(id<MTLCommandBuffer> cb, id<MTLRenderCommandEncoder> enc)
{
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
}

static void
c_read(void)
{
	memset(c_px, 0, sizeof(c_px));
	[c_target getBytes:c_px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
}

static void
c_judge(const char *what, enum cs_scene scene, id<MTLCommandBuffer> cb)
{
	c_read();
	const unsigned bad = cs_bad(scene, c_px);

	n10g_say(c_conn, "N678C%u %s ok=%u st=%u px=%u/4096 p=%08x/%08x/%08x", c_part, what, bad == 0 ? 1u : 0u, (uint32_t)[cb status],
	    4096u - bad, c_px[20 * 64 + 20], c_px[44 * 64 + 44], c_px[8 * 64 + 56]);
}

/* one strip of four vertices with positions in buffer 0 and, if given, colours in buffer 1 */
static void
c_strip(id<MTLRenderCommandEncoder> enc, id<MTLRenderPipelineState> ps, id<MTLBuffer> pos, id<MTLBuffer> col)
{
	[enc setRenderPipelineState:ps];
	[enc setVertexBuffer:pos offset:0 atIndex:0];
	if (col != nil) {
		[enc setVertexBuffer:col offset:0 atIndex:1];
	}
	[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static id<MTLBuffer>
c_buffer(const void *data, NSUInteger bytes)
{
	return [c_dev newBufferWithBytes:data length:bytes options:0];
}

/* C1 (clear only) and C2 (library -> functions -> pipeline -> one triangle); part 10 runs C2 alone */
static void
c_first(int clear_too)
{
	uint64_t t0 = n10t_now_ms();
	uint32_t j0, good = 0;
	id<MTLCommandBuffer> cb;

	if (clear_too) {
		j0 = c_done_jobs(c_conn);
		cb = [c_q commandBuffer];
		memset(c_px, 0x5a, sizeof(c_px));
		[c_target replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:c_px bytesPerRow:256];
		c_finish(cb, [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0x11 / 255.0, 0x22 / 255.0,
		    0x33 / 255.0)]);
		c_read();
		for (uint32_t i = 0; i < 4096u; i++) {
			good += c_px[i] == 0xff332211u ? 1u : 0u;
		}
		n10g_say(c_conn, "N678C1 ok=%u st=%u px=%u/4096 p0=%08x jobs=%u", good == 4096u ? 1u : 0u, (uint32_t)[cb status], good, c_px[0],
		    c_done_jobs(c_conn) - j0);
	}
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0);

	if (ps == nil) {
		return;
	}
	static const float pos[12] = { -0.5f, -0.5f, 0, 1, 0.5f, -0.5f, 0, 1, 0.0f, 0.5f, 0, 1 };
	static const float col[12] = { 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1 };
	const uint32_t want = 0xffbf4040u;      /* zyx * 0.5 + 0.25 of red: (64, 64, 191, 255) */
	id<MTLBuffer> vb = c_buffer(pos, sizeof(pos)), cbuf = c_buffer(col, sizeof(col));
	uint32_t covered = 0, other = 0;

	j0 = c_done_jobs(c_conn);
	cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0.0, 0.0, 1.0)];
	[enc setRenderPipelineState:ps];
	[enc setVertexBuffer:vb offset:0 atIndex:0];
	[enc setVertexBuffer:cbuf offset:0 atIndex:1];
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	c_finish(cb, enc);
	c_read();
	for (uint32_t i = 0; i < 4096u; i++) {
		if (c_near(c_px[i], want)) {
			covered++;
		} else if (!c_near(c_px[i], C_BACK)) {
			other++;
		}
	}
	/* rows from the top: (32,32) and (20,44) are inside the triangle, (20,20) is not */
	n10g_say(c_conn, "N678C%u tri ok=%u st=%u in=%08x low=%08x out=%08x cov=%u other=%u jobs=%u ms=%u", c_part,
	    c_near(c_px[32 * 64 + 32], want) && c_near(c_px[44 * 64 + 20], want) && c_near(c_px[20 * 64 + 20], C_BACK) && other == 0 &&
	    covered >= 480u && covered <= 544u ? 1u : 0u,
	    (uint32_t)[cb status], c_px[32 * 64 + 32], c_px[44 * 64 + 20], c_px[20 * 64 + 20], covered, other, c_done_jobs(c_conn) - j0,
	    (uint32_t)(n10t_now_ms() - t0));
	[vb release];
	[cbuf release];
	[(id)ps release];
}

/* C3: indexed quad, attributes float4 + uchar4 normalized, 16 and 32-bit indices, scissor */
static void
c_indexed(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c3_vs", @"n10c_fs", 1);
	id<MTLBuffer> vb = c_buffer(cs_corner, sizeof(cs_corner));
	id<MTLBuffer> index[2] = { c_buffer(cs_index16, sizeof(cs_index16)), c_buffer(cs_index32, sizeof(cs_index32)) };

	for (uint32_t i = 0; i < 2u && ps != nil; i++) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

		[enc setRenderPipelineState:ps];
		[enc setVertexBuffer:vb offset:0 atIndex:0];
		[enc setScissorRect:(MTLScissorRect){ 0, 0, 40, 64 }];
		[enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:i == 0 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
		    indexBuffer:index[i] indexBufferOffset:0];
		c_finish(cb, enc);
		c_judge(i == 0 ? "u16" : "u32", CS_INDEXED, cb);
	}
	[index[0] release];
	[index[1] release];
	[vb release];
	[(id)ps release];
}

/* C4: two half transparent quads in one pass */
static void
c_blend(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c_fs", 2);
	id<MTLBuffer> pos = c_buffer(cs_middle, sizeof(cs_middle)), red = c_buffer(cs_glass_red, sizeof(cs_glass_red));
	id<MTLBuffer> green = c_buffer(cs_glass_green, sizeof(cs_glass_green));

	if (ps != nil) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0.2, 0.4, 0.6)];

		c_strip(enc, ps, pos, red);
		[enc setScissorRect:(MTLScissorRect){ 0, 0, 32, 64 }];
		c_strip(enc, ps, pos, green);
		c_finish(cb, enc);
		c_judge("blend", CS_BLEND, cb);
	}
	[pos release];
	[red release];
	[green release];
	[(id)ps release];
}

static id<MTLSamplerState>
c_sampler(MTLSamplerMinMagFilter filter)
{
	MTLSamplerDescriptor *d = [[NSClassFromString(@"MTLSamplerDescriptor") alloc] init];
	id<MTLSamplerState> s;

	d.minFilter = filter;
	d.magFilter = filter;
	s = [c_dev newSamplerStateWithDescriptor:d];
	[d release];
	return s;
}

static void
c_quad(const char *what, enum cs_scene scene, id<MTLRenderPipelineState> ps, id<MTLBuffer> full, id<MTLTexture> t, id<MTLSamplerState> s)
{
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

	[enc setFragmentTexture:t atIndex:0];
	[enc setFragmentSamplerState:s atIndex:0];
	c_strip(enc, ps, full, nil);
	c_finish(cb, enc);
	c_judge(what, scene, cb);
}

/* C5: formats 70 (nearest and linear), 80, 115; C6: half values and control flow */
static void
c_textured(int six)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", six ? @"n10c6_fs" : @"n10c5_fs", 0);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest), linear = c_sampler(MTLSamplerMinMagFilterLinear);
	uint8_t rgba[64], bgra[64];
	static uint16_t ramp[256 * 4];

	cs_texels4(rgba, 0);
	cs_texels4(bgra, 1);
	cs_ramp(ramp);
	id<MTLTexture> t4 = c_texture(MTLPixelFormatRGBA8Unorm, 4, 4, rgba, 16);
	id<MTLTexture> t2 = c_texture(MTLPixelFormatRGBA8Unorm, 2, 2, cs_texels2, 8);
	id<MTLTexture> t4b = c_texture(MTLPixelFormatBGRA8Unorm, 4, 4, bgra, 16);
	id<MTLTexture> t256 = c_texture(MTLPixelFormatRGBA16Float, 256, 1, ramp, 256 * 8);

	n10g_say(c_conn, "N678C%u tex=%u%u%u%u smp=%u%u", c_part, t4 != nil, t2 != nil, t4b != nil, t256 != nil, near != nil, linear != nil);
	if (ps != nil && six) {
		c_quad("half", CS_HALF, ps, full, t4, near);
	} else if (ps != nil) {
		c_quad("nearest", CS_NEAREST, ps, full, t4, near);
		c_quad("linear", CS_LINEAR, ps, full, t2, linear);
		c_quad("bgra", CS_NEAREST, ps, full, t4b, near);
		c_quad("ramp", CS_RAMP, ps, full, t256, linear);
	}
	[t4 release];
	[t2 release];
	[t4b release];
	[t256 release];
	[near release];
	[linear release];
	[full release];
	[(id)ps release];
}

/* C7: the CPU changes a buffer between two command buffers; the second keeps the target and takes its positions from setVertexBytes */
static void
c_load(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0);
	id<MTLBuffer> pos = c_buffer(cs_left, sizeof(cs_left)), col = c_buffer(cs_red, sizeof(cs_red));

	if (ps != nil && col != nil) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

		c_strip(enc, ps, pos, col);
		c_finish(cb, enc);
		memcpy([col contents], cs_green, sizeof(cs_green));
		cb = [c_q commandBuffer];
		enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionLoad, 0, 0, 1)];
		[enc setRenderPipelineState:ps];
		[enc setVertexBytes:cs_right length:sizeof(cs_right) atIndex:0];
		[enc setVertexBuffer:col offset:0 atIndex:1];
		[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		c_finish(cb, enc);
		c_judge("load", CS_LOAD, cb);
	}
	[pos release];
	[col release];
	[(id)ps release];
}

/* one round of C8; 1 = drawn */
static int
c_round(void)
{
	int ok = 0;

	@autoreleasepool {
		id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0);
		id<MTLBuffer> pos = c_buffer(cs_full, sizeof(cs_full)), col = c_buffer(cs_red, sizeof(cs_red));
		id<MTLTexture> t = c_texture(MTLPixelFormatRGBA8Unorm, 16, 16, NULL, 0);

		if (ps != nil && pos != nil && col != nil && t != nil) {
			id<MTLCommandBuffer> cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(t, MTLLoadActionClear, 0, 0, 1)];
			uint32_t px = 0;

			c_strip(enc, ps, pos, col);
			c_finish(cb, enc);
			[t getBytes:&px bytesPerRow:4 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
			ok = c_near(px, 0xffbf4040u);
		}
		[t release];
		[pos release];
		[col release];
		[(id)ps release];
	}
	return ok;
}

static void
c_rounds(void)
{
	uint32_t before = 0, after = 0, good = 0, i;
	uint64_t bytes0 = 0, bytes1 = 0, t0 = n10t_now_ms();

	(void)c_round();                        /* what the context keeps is made by the first round */
	if (c_stats != NULL) {
		c_stats(&before, &bytes0);
	}
	for (i = 0; i < C_ROUNDS && n10t_now_ms() - t0 < 40000u; i++) {
		good += c_round() ? 1u : 0u;
		if (i % 100u == 99u && c_stats != NULL) {
			c_stats(&after, &bytes1);
			n10g_say(c_conn, "N678C8 at=%u ok=%u bo=%u kb=%u", i + 1u, good, after, (uint32_t)(bytes1 >> 10));
		}
	}
	if (c_stats != NULL) {
		c_stats(&after, &bytes1);
	}
	/* + 2: the driver's shader pool may hold another slab */
	n10g_say(c_conn, "N678C8 ok=%u rounds=%u/%u bo=%u->%u kb=%u->%u ms=%u", c_stats != NULL && good == C_ROUNDS && after <= before + 2u ? 1u : 0u,
	    good, i, before, after, (uint32_t)(bytes0 >> 10), (uint32_t)(bytes1 >> 10), (uint32_t)(n10t_now_ms() - t0));
}

/* C9: 1024 x 1024, 30 frames each of a clear, an opaque quad, a blended textured quad */
static void
c_speed(void)
{
	id<MTLRenderPipelineState> opaque = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0), blended = nil;
	id<MTLBuffer> pos = c_buffer(cs_full, sizeof(cs_full)), col = c_buffer(cs_red, sizeof(cs_red));
	id<MTLTexture> big = c_texture(MTLPixelFormatRGBA8Unorm, 1024, 1024, NULL, 0);
	uint8_t rgba[64];
	id<MTLTexture> t4;
	id<MTLSamplerState> linear = c_sampler(MTLSamplerMinMagFilterLinear);
	uint32_t ms[3] = { 0, 0, 0 }, bad = 0;
	uint64_t start = n10t_now_ms();

	cs_texels4(rgba, 0);
	t4 = c_texture(MTLPixelFormatRGBA8Unorm, 4, 4, rgba, 16);
	blended = c_pipeline(@"n10c5_vs", @"n10c5_fs", 2);
	if (opaque != nil && blended != nil && big != nil && t4 != nil) {
		for (uint32_t kind = 0; kind < 3u; kind++) {
			uint64_t t0 = n10t_now_ms();

			for (uint32_t f = 0; f < 30u && n10t_now_ms() - start < 45000u; f++) {
				@autoreleasepool {
					id<MTLCommandBuffer> cb = [c_q commandBuffer];
					id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(big, MTLLoadActionClear, 0, 0, 1)];

					if (kind == 1u) {
						c_strip(enc, opaque, pos, col);
					} else if (kind == 2u) {
						[enc setFragmentTexture:t4 atIndex:0];
						[enc setFragmentSamplerState:linear atIndex:0];
						c_strip(enc, blended, pos, nil);
					}
					c_finish(cb, enc);
					bad += [cb status] != MTLCommandBufferStatusCompleted ? 1u : 0u;
				}
			}
			ms[kind] = (uint32_t)(n10t_now_ms() - t0);
		}
		n10g_say(c_conn, "N678C9 bad=%u ms30 clear=%u quad=%u blend=%u", bad, ms[0], ms[1], ms[2]);
	}
	[t4 release];
	[big release];
	[pos release];
	[col release];
	[linear release];
	[(id)opaque release];
	[(id)blended release];
}

/* C10: a loop and the bits of a half are refused with a reason, then C2 still draws */
static void
c_refused(void)
{
	id<MTLRenderPipelineState> loop = c_pipeline(@"n10c2_vs", @"n10c_loop_fs", 0), bits = c_pipeline(@"n10c2_vs", @"n10c_bits_fs", 0);

	n10g_say(c_conn, "N678C10 refused=%u%u", loop == nil ? 1u : 0u, bits == nil ? 1u : 0u);
	[(id)loop release];
	[(id)bits release];
	c_first(0);
}

int
n10gpu_c(uint32_t part)
{
	uint32_t conn, on = 0;

	n10e_start(1);
	conn = n10t_open();
	c_conn = conn;
	c_part = part;
	n10e_step(1);
	@autoreleasepool {
		void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		Class cls;
		mach_port_t s;
		NSError *err = nil;
		dispatch_data_t data = NULL;

		(void)dlopen(N10_BUNDLE "/N10Metal", RTLD_NOW);
		n10e_metal(metal);
		cls = NSClassFromString(@"N10MTLDevice");
		s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE));
		if (cls != Nil && s != 0 && class_getClassMethod(cls, sel_registerName("n10Gallium")) != NULL) {
			on = ((BOOL (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("n10Gallium")) ? 1u : 0u;
			c_dev = (id<MTLDevice>)[(id<N10AcceleratorDevice>)[cls alloc] initWithAcceleratorPort:s];
		}
		if (s != 0) {
			(void)IOObjectRelease(s);
		}
		if (on && c_dev != nil) {
			void *mesa = dlopen(N10_BUNDLE "/n10mesa.dylib", RTLD_NOW);

			if (mesa != NULL) {
				*(void **)&c_stats = dlsym(mesa, "n10g_stats");
			}
			c_q = [c_dev newCommandQueue];
			c_target = c_texture(MTLPixelFormatRGBA8Unorm, 64, 64, NULL, 0);
			data = dispatch_data_create(n10c2_metallib, n10c2_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
			c_lib = [c_dev newLibraryWithData:data error:&err];
		}
		n10g_say(conn, "N678C%u on=%u dev=%u q=%u tex=%u lib=%u", part, on, c_dev != nil ? 1u : 0u, c_q != nil ? 1u : 0u,
		    c_target != nil ? 1u : 0u, c_lib != nil ? 1u : 0u);
		if (c_target != nil && c_q != nil && c_lib != nil) {
			n10e_step(2);
			switch (part) {
			case 2: c_first(1); break;
			case 3: c_indexed(); break;
			case 4: c_blend(); break;
			case 5: c_textured(0); break;
			case 6: c_textured(1); break;
			case 7: c_load(); break;
			case 8: c_rounds(); break;
			case 9: c_speed(); break;
			case 10: c_refused(); break;
			default: break;
			}
		}
		n10e_step(3);
		[c_lib release];
		if (data != NULL) {
			dispatch_release(data);
		}
		[c_target release];
		[c_q release];
		[c_dev release];
	}
	if (conn != 0) {
		n10t_close(conn);
	}
	return 0;
}
