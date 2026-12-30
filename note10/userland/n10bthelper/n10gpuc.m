/*
 * v676 / v678 (GPU design 50, 54.3), "n10bthelper gpuc <part>": the Metal parts through N10Metal over the gallium driver, one per
 * process, with our own metallib (n10c2.metal). 2: C1 (a pass that only clears) and C2 (one triangle); 3 indexed quad with a vertex
 * descriptor and scissor; 4 blending; 5 textured quads; 6 half values and control flow; 7 a buffer changed between command buffers, load
 * action Load, setVertexBytes; 8 create / draw / release rounds; 9 speed; 10 C2 again after two refused shaders.
 * v685 (gpu-port 83.5): 32 two devices, 33 mip levels, 34 blit copies.
 * v680 (design 62.4): 20 = C11, command buffers committed without waiting; 21 = C12, a right pass, a wanted fault, a right pass.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "n10_gpu_abi.h"
#include "n10_gpu_job.h"
#include "n10gputest.h"
#include "n10c_scenes.h"
#include "n10g.h"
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
static int c_bad;                          /* v687: the exit code of a part whose result the live gate reads */
static id<MTLDevice> c_dev;
static id<MTLCommandQueue> c_q;
static id<MTLLibrary> c_lib;
static id<MTLTexture> c_target;
static void (*c_stats)(uint32_t *buffers, uint64_t *bytes);
static uint32_t c_px[4096];
static int (*c_kstats)(uint64_t out[4]);       /* v679: live, parked, table pages, buffers made (the library's connection) */
static void (*c_fault)(void);                  /* v680: n10g_test_fault */

/* v680 (design 62.1): the library's die() and notes go into the result text too */
static void
c_line(const char *s)
{
	static size_t left = 100;               /* v680 (review B1): these are notes; the part's own lines carry the verdict */
	const size_t n = strlen(s) + 1u;

	if (n <= left) {
		left -= n;
		n10g_say(c_conn, "%s", s);
	}
}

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

/* kind: 0 plain, 1 with the vertex descriptor of C3, 2 blending one / one minus source alpha; format: of colour target 0; the caller owns it */
static id<MTLRenderPipelineState>
c_pipeline(NSString *vs, NSString *fs, int kind, MTLPixelFormat format)
{
	MTLRenderPipelineDescriptor *d = [[NSClassFromString(@"MTLRenderPipelineDescriptor") alloc] init];
	id<MTLFunction> vf = [c_lib newFunctionWithName:vs], ff = [c_lib newFunctionWithName:fs];
	id<MTLRenderPipelineState> ps = nil;
	NSError *err = nil;

	d.vertexFunction = vf;
	d.fragmentFunction = ff;
	d.colorAttachments[0].pixelFormat = format;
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

/* v683 (75.1 item 3): the draws the bundle skipped, since the process started */
static uint32_t
c_skipped(void)
{
	uint32_t n[4] = { 0, 0, 0, 0 };
	const SEL sel = sel_registerName("n10Counts:");
	Class cls = [c_dev class];

	if (class_getClassMethod(cls, sel) != NULL) {
		((void (*)(id, SEL, uint32_t *))objc_msgSend)((id)cls, sel, n);
	}
	return n[1];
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
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0, MTLPixelFormatRGBA8Unorm);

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
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c3_vs", @"n10c_fs", 1, MTLPixelFormatRGBA8Unorm);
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
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c_fs", 2, MTLPixelFormatRGBA8Unorm);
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
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", six ? @"n10c6_fs" : @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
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
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0, MTLPixelFormatRGBA8Unorm);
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
		id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0, MTLPixelFormatRGBA8Unorm);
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
		if (i % 25u == 24u && c_stats != NULL && c_kstats != NULL) {
			uint64_t k[4] = { 0 };

			c_stats(&after, &bytes1);
			(void)c_kstats(k);
			n10g_say(c_conn, "N679C8 at=%u ok=%u bo=%u kb=%u live=%u parked=%u tables=%u", i + 1u, good, after, (uint32_t)(bytes1 >> 10),
			    (uint32_t)k[0], (uint32_t)k[1], (uint32_t)k[2]);
		}
	}
	if (c_stats != NULL) {
		c_stats(&after, &bytes1);
	}
	/* + 2: the driver's shader pool may hold another slab */
	n10g_say(c_conn, "N678C8 ok=%u rounds=%u/%u bo=%u->%u kb=%u->%u ms=%u", c_stats != NULL && good == C_ROUNDS && after <= before + 2u ? 1u : 0u,
	    good, i, before, after, (uint32_t)(bytes0 >> 10), (uint32_t)(bytes1 >> 10), (uint32_t)(n10t_now_ms() - t0));
}

/* v679: C9: 1024 x 1024, 300 frames each, then 60 blended at 1125 x 2436; part 15 is the same with the buffer cache.
 * C9 (v678): 1024 x 1024, 30 frames each of a clear, an opaque quad, a blended textured quad */
static void
c_speed(void)
{
	id<MTLRenderPipelineState> opaque = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0, MTLPixelFormatRGBA8Unorm), blended = nil;
	id<MTLBuffer> pos = c_buffer(cs_full, sizeof(cs_full)), col = c_buffer(cs_red, sizeof(cs_red));
	id<MTLTexture> big = c_texture(MTLPixelFormatRGBA8Unorm, 1024, 1024, NULL, 0);
	uint8_t rgba[64];
	id<MTLTexture> t4;
	id<MTLSamplerState> linear = c_sampler(MTLSamplerMinMagFilterLinear);
	uint32_t bad = 0;
	uint64_t start = n10t_now_ms();

	id<MTLTexture> panel = c_texture(MTLPixelFormatRGBA8Unorm, 1125, 2436, NULL, 0);
	uint64_t k0[4] = { 0 }, k1[4] = { 0 };
	uint32_t done[4] = { 0, 0, 0, 0 }, total[4] = { 0, 0, 0, 0 };

	cs_texels4(rgba, 0);
	t4 = c_texture(MTLPixelFormatRGBA8Unorm, 4, 4, rgba, 16);
	blended = c_pipeline(@"n10c5_vs", @"n10c5_fs", 2, MTLPixelFormatRGBA8Unorm);
	if (opaque != nil && blended != nil && big != nil && t4 != nil) {
		if (c_kstats != NULL) {
			(void)c_kstats(k0);
		}
		for (uint32_t kind = 0; kind < 4u; kind++) {
			uint64_t t0 = n10t_now_ms();
			const uint32_t frames = kind == 3u ? 60u : 300u;
			const uint64_t until = 11000u * (kind + 1u);    /* each kind its share of the child's time */

			for (uint32_t f = 0; f < frames && n10t_now_ms() - start < until; f++, done[kind]++) {
				@autoreleasepool {
					id<MTLCommandBuffer> cb = [c_q commandBuffer];
					id<MTLRenderCommandEncoder> enc =
					    [cb renderCommandEncoderWithDescriptor:c_pass(kind == 3u ? panel : big, MTLLoadActionClear, 0, 0, 1)];

					if (kind == 1u) {
						c_strip(enc, opaque, pos, col);
					} else if (kind >= 2u) {
						[enc setFragmentTexture:t4 atIndex:0];
						[enc setFragmentSamplerState:linear atIndex:0];
						c_strip(enc, blended, pos, nil);
					}
					c_finish(cb, enc);
					bad += [cb status] != MTLCommandBufferStatusCompleted ? 1u : 0u;
				}
			}
			total[kind] = (uint32_t)(n10t_now_ms() - t0);
		}
		if (c_kstats != NULL) {
			(void)c_kstats(k1);
		}
		const uint32_t all = done[0] + done[1] + done[2] + done[3];

		n10g_say(c_conn, "N679C9 ok=%u cache=%u bad=%u frames=%u/%u/%u/%u ms=%u/%u/%u/%u made100=%u live=%u parked=%u tables=%u",
		    bad == 0u && done[0] != 0u && done[1] != 0u && done[2] != 0u && done[3] != 0u ? 1u : 0u, c_part == 15u ? 1u : 0u,
		    bad, done[0], done[1], done[2], done[3], total[0], total[1], total[2], total[3], all ? (uint32_t)((k1[3] - k0[3]) * 100u / all) : 0u,
		    (uint32_t)k1[0], (uint32_t)k1[1], (uint32_t)k1[2]);
	}
	[t4 release];
	[big release];
	[panel release];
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
	id<MTLRenderPipelineState> loop = c_pipeline(@"n10c2_vs", @"n10c_loop_fs", 0, MTLPixelFormatRGBA8Unorm), bits = c_pipeline(@"n10c2_vs", @"n10c_bits_fs", 0, MTLPixelFormatRGBA8Unorm);

	n10g_say(c_conn, "N678C10 refused=%u%u", loop == nil ? 1u : 0u, bits == nil ? 1u : 0u);
	[(id)loop release];
	[(id)bits release];
	c_first(0);
}

/* ---- v679 (GPU design 58.6): K, the service's buffers without Mesa, on the test's own connection ---- */
struct k_bo { uint32_t h; uint64_t va; uint8_t *p; };

static int
k_new(uint32_t bytes, uint64_t hint, struct k_bo *b)
{
	uint64_t in[3] = { bytes, 0, hint }, out[2] = { 0, 0 };

	memset(b, 0, sizeof(*b));
	if (n10t_call(c_conn, N10_SEL_BO_CREATE, in, 3, out, 2, NULL, 0) != 0) {
		return 0;
	}
	b->h = (uint32_t)out[0];
	b->va = out[1];
	return 1;
}

static int
k_free(const struct k_bo *b)
{
	uint64_t h = b->h;

	return n10t_call(c_conn, N10_SEL_BO_FREE, &h, 1, NULL, 0, NULL, 0) == 0;
}

/* the job at job->va on slot 1; 1 = done */
static int
k_run(const struct k_bo *job)
{
	uint64_t in[2] = { job->va, 1u }, id = 0, w[2], r[4] = { 0, 0, 0, 0 };

	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (n10t_call(c_conn, N10_SEL_SUBMIT, in, 2, &id, 1, NULL, 0) != 0) {
		return 0;
	}
	w[0] = id;
	w[1] = 2000u;
	if (n10t_call(c_conn, N10_SEL_WAIT, w, 2, r, 4, NULL, 0) != 0) {
		return 0;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return r[0] == N10_ST_DONE;
}

static int
k_null(const struct k_bo *job)
{
	n10_job_null((uint32_t *)(void *)job->p, 1u, 0u);
	return k_run(job);
}

static void
k_stats(uint64_t s[N10_STATS])
{
	memset(s, 0, N10_STATS * sizeof(s[0]));
	(void)n10t_call(c_conn, N10_SEL_STATS, NULL, 0, s, N10_STATS, NULL, 0);
}

static int
n10gpu_k(uint32_t part)
{
	struct k_bo job, a, b, canary;
	uint64_t s[N10_STATS], t0 = n10t_now_ms();
	uint32_t good = 0, n = 0;
	static struct k_bo many[200];
	int ok = 0;

	if (!k_new(0x4000u, 0, &job) || (job.p = n10t_map(c_conn, job.h, 0x4000u)) == NULL) {
		n10g_say(c_conn, "N679K%u ok=0 nobuffer", part - 10u);
		return 1;
	}
	uint32_t wraps = 0;

	if (part == 11u) {                      /* K1 (v680, design 62.1): 5000 rounds: two buffers, a job, two frees */
		uint64_t tables = 0, last = 0;

		for (n = 0; n < 5000u && n10t_now_ms() - t0 < 45000u; n++) {
			if (!k_new(0x10000u, 0, &a)) {
				break;
			}
			wraps += a.va < last ? 1u : 0u;         /* a lower address than the one before: the search wrapped */
			last = a.va;
			if (!k_new(0x10000u, 0, &b)) {
				break;
			}
			wraps += b.va < last ? 1u : 0u;
			last = b.va;
			if (!k_null(&job) || !k_free(&a) || !k_free(&b)) {
				break;
			}
			if (n == 3999u) {
				k_stats(s);
				tables = s[N10_STAT_TABLES];
			}
		}
		k_stats(s);
		ok = n == 5000u && s[N10_STAT_PARKED] <= 4u && s[N10_STAT_TABLES] <= 219u && s[N10_STAT_TABLES] == tables && wraps != 0u;
		good = n;
	} else if (part == 12u) {               /* K2: 200 frees without a job, then 200 creates */
		for (uint32_t r = 0; r < 2u; r++) {
			for (n = 0; n < 200u && k_new(0x1000u, 0, &many[n]); n++) {
				good++;
			}
			for (uint32_t i = 0; i < n && r == 0u; i++) {
				(void)k_free(&many[i]);
			}
		}
		k_stats(s);
		ok = good == 400u && k_null(&job);
	} else {                                /* K3: the same addresses again: the second write must land in the new buffer */
		if (k_new(0x10000u, 0, &a) && k_new(0x10000u, 0, &canary) && (a.p = n10t_map(c_conn, a.h, 0x10000u)) != NULL &&
		    (canary.p = n10t_map(c_conn, canary.h, 0x10000u)) != NULL) {
			*(volatile uint64_t *)(void *)canary.p = 0x1111111111111111ull;
			n10_job_write((uint32_t *)(void *)job.p, 1u, 0u, a.va, 7u /* IMM64 */, 0x2222222222222222ull);
			good += k_run(&job) && *(volatile uint64_t *)(void *)a.p == 0x2222222222222222ull ? 1u : 0u;
			(void)k_free(&a);
			good += k_null(&job) ? 1u : 0u;         /* the flush before it lets the range go */
			if (k_new(0x10000u, a.va, &b) && b.va == a.va && (b.p = n10t_map(c_conn, b.h, 0x10000u)) != NULL) {
				*(volatile uint64_t *)(void *)b.p = 0u;
				n10_job_write((uint32_t *)(void *)job.p, 1u, 0u, b.va, 7u, 0x3333333333333333ull);
				good += k_run(&job) && *(volatile uint64_t *)(void *)b.p == 0x3333333333333333ull ? 1u : 0u;
			}
			good += *(volatile uint64_t *)(void *)canary.p == 0x1111111111111111ull ? 1u : 0u;
		}
		k_stats(s);
		ok = good == 4u;
	}
	n10g_say(c_conn, "N679K%u ok=%d n=%u live=%u parked=%u tables=%u rst=%u flt=%u/%u ms=%u wraps=%u", part - 10u, ok, good, (uint32_t)s[N10_STAT_LIVE],
	    (uint32_t)s[N10_STAT_PARKED], (uint32_t)s[N10_STAT_TABLES], (uint32_t)s[N10_STAT_RESETS], (uint32_t)s[N10_STAT_JOBFAULT],
	    (uint32_t)s[N10_STAT_MMUFAULT], (uint32_t)(n10t_now_ms() - t0), wraps);
	return ok ? 0 : 1;
}

/* C6b: four constant samplers of the metallib */
static void
c_constant(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c6b_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLTexture> t2 = c_texture(MTLPixelFormatRGBA8Unorm, 2, 2, cs_texels2, 8);

	if (ps != nil && t2 != nil) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 0)];

		[enc setFragmentTexture:t2 atIndex:0];
		c_strip(enc, ps, full, nil);
		c_finish(cb, enc);
		c_judge("samplers", CS_SAMPLERS, cb);
	}
	[t2 release];
	[full release];
	[(id)ps release];
}

/* v680 (design 62.4): C11: 16 command buffers on one serial queue, none waited for before the next commit */
static void
c_async(void)
{
	id<MTLCommandBuffer> cb[16];
	__block uint32_t done = 0, order = 0, wrong = 0;
	uint32_t ok = 0;

	for (uint32_t i = 0; i < 16u; i++) {
		cb[i] = [[c_q commandBuffer] retain];
		id<MTLRenderCommandEncoder> enc = [cb[i] renderCommandEncoderWithDescriptor:
		    c_pass(c_target, MTLLoadActionClear, i == 15u ? 1.0 : 0.0, 0, i == 15u ? 0.0 : 1.0)];

		[enc endEncoding];
		[cb[i] addCompletedHandler:^(id<MTLCommandBuffer> b) {
			(void)b;
			wrong |= __atomic_fetch_add(&order, 1u, __ATOMIC_SEQ_CST) != i;
			(void)__atomic_add_fetch(&done, 1u, __ATOMIC_SEQ_CST);
		}];
		[cb[i] commit];
	}
	[cb[15] waitUntilCompleted];
	for (uint32_t i = 0; i < 16u; i++) {
		ok += [cb[i] status] == MTLCommandBufferStatusCompleted ? 1u : 0u;
	}
	for (uint32_t i = 0; i < 100u && __atomic_load_n(&done, __ATOMIC_SEQ_CST) < 16u; i++) {
		n10t_sleep_ms(10);
	}
	c_read();
	n10g_say(c_conn, "N680C11 ok=%u done=%u/%u order=%u px=%08x", ok == 16u && done == 16u && !wrong && c_px[2080] == 0xff0000ffu ? 1u : 0u,
	    ok, done, wrong ? 0u : 1u, c_px[2080]);
	for (uint32_t i = 0; i < 16u; i++) {
		[cb[i] release];
	}
}

@interface NSObject (N10L3)
- (void)n10SetL3:(BOOL)on;
- (uint32_t)n10L3Count;
- (uint32_t)n10L3On;
- (uint32_t)n10Rebuilds;
@end

/*
 * v702 C52 (gpu-port 144.3 item 2): L3 on for this queue only. Six command buffers on one queue, none waited for, the fourth with a wanted
 * fault: the handlers run in commit order, only the fourth ends with an error, the later ones still draw, and at least one handler runs after
 * its buffer was scheduled (the commit did not wait for the GPU).
 */
static void
c_l3(void)
{
	id<MTLCommandBuffer> cb[6];
	__block uint32_t done = 0, order = 0, wrong = 0, err = 0;
	uint32_t early = 0, async = 0;
	const uint32_t has = [(id)c_q respondsToSelector:@selector(n10SetL3:)] && c_fault != NULL ? 1u : 0u;

	if (has != 0u) {
		[(id)c_q n10SetL3:YES];
		for (uint32_t i = 0; i < 6u; i++) {
			cb[i] = [[c_q commandBuffer] retain];
			id<MTLRenderCommandEncoder> enc = [cb[i] renderCommandEncoderWithDescriptor:
			    c_pass(c_target, MTLLoadActionClear, i == 5u ? 1.0 : 0.0, 0, i == 5u ? 0.0 : 1.0)];

			[enc endEncoding];
			[cb[i] addCompletedHandler:^(id<MTLCommandBuffer> b) {
				wrong |= __atomic_fetch_add(&order, 1u, __ATOMIC_SEQ_CST) != i;
				if ([b status] == MTLCommandBufferStatusError) {
					(void)__atomic_or_fetch(&err, 1u << i, __ATOMIC_SEQ_CST);
				}
				(void)__atomic_add_fetch(&done, 1u, __ATOMIC_SEQ_CST);
			}];
			if (i == 3u) {
				c_fault();
			}
			[cb[i] commit];
			[cb[i] waitUntilScheduled];
			early += __atomic_load_n(&done, __ATOMIC_SEQ_CST) < i + 1u ? 1u : 0u;
		}
		[cb[5] waitUntilCompleted];
		for (uint32_t i = 0; i < 300u && __atomic_load_n(&done, __ATOMIC_SEQ_CST) < 6u; i++) {
			n10t_sleep_ms(10);
		}
		async = [(id)c_q n10L3Count];
		[(id)c_q n10SetL3:NO];
		c_read();
		for (uint32_t i = 0; i < 6u; i++) {
			[cb[i] release];
		}
	}
	c_bad = has == 0u || done != 6u || wrong != 0u || err != 1u << 3 || early == 0u || async < 4u || c_px[2080] != 0xff0000ffu;
	n10g_say(c_conn, "N702C52 ok=%u done=%u/6 order=%u err=%x early=%u left=%u px=%08x", c_bad == 0 ? 1u : 0u, done, wrong != 0u ? 0u : 1u, err,
	    early, async, c_px[2080]);
}

/* v703 C54: a command buffer of 20 passes, committed without a wait; its handler records into done / err / order at bit i */
static id<MTLCommandBuffer>
l3_cb(id<MTLRenderPipelineState> ps)
{
	id<MTLCommandBuffer> cb = [c_q commandBuffer];

	for (uint32_t i = 0; i < 20u; i++) {
		uint32_t w[4] = { 7u, 68u, 129u, 190u };
		const MTLScissorRect r = { i % 8u * 8u, i / 8u % 8u * 8u, 8u, 8u };
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, i != 0u ? MTLLoadActionLoad : MTLLoadActionClear, 0, 0, 1)];

		[enc setRenderPipelineState:ps];
		[enc setVertexBytes:cs_full length:sizeof(cs_full) atIndex:1];
		[enc setVertexBytes:w length:sizeof(w) atIndex:0];
		[enc setFragmentBytes:w length:sizeof(w) atIndex:0];
		[enc setScissorRect:r];
		[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[enc endEncoding];
	}
	return cb;
}

/*
 * v703 C54 (gpu-port 160.3): L3 on for this queue only. (a) two buffers ahead, together more than the 48 places of the queue, a wanted fault
 * in the first: both handlers come in order, the first reports it, L3 is off. (b) a fault in each of two buffers: both report it. (c) a
 * handler that commits on the same queue does not stop it.
 */
static void
c_l3_two(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c40_vs", @"n10c40_fs", 0, MTLPixelFormatRGBA8Unorm);
	__block uint32_t done = 0, err = 0, order = 0, wrong = 0, nested = 0;
	__block uint32_t step = 0, nst = 0;                     // v704 (164 item 4): how far the nested buffer came, its status and error
	__block long ncode = 0;
	uint32_t err1 = 0, done1 = 0, off = 0, err2 = 0, done2 = 0, flt[2] = { 0, 0 };
	const uint32_t has = ps != nil && c_fault != NULL && [(id)c_q respondsToSelector:@selector(n10L3On)] ? 1u : 0u;

	for (uint32_t round = 0; has != 0u && round < 2u; round++) {
		@autoreleasepool {
			id<MTLCommandBuffer> cb[2];
			uint64_t s[N10_STATS];

			k_stats(s);
			const uint64_t f0 = s[N10_STAT_JOBFAULT] + s[N10_STAT_MMUFAULT];

			done = err = order = 0;
			[(id)c_q n10SetL3:YES];
			for (uint32_t i = 0; i < 2u; i++) {
				cb[i] = [l3_cb(ps) retain];
				[cb[i] addCompletedHandler:^(id<MTLCommandBuffer> b) {
					wrong |= __atomic_fetch_add(&order, 1u, __ATOMIC_SEQ_CST) != i;
					if ([b status] == MTLCommandBufferStatusError) {
						(void)__atomic_or_fetch(&err, 1u << i, __ATOMIC_SEQ_CST);
					}
					(void)__atomic_add_fetch(&done, 1u, __ATOMIC_SEQ_CST);
				}];
			}
			for (uint32_t i = 0; i < 2u; i++) {
				if (i == 0u || round == 1u) {
					c_fault();
				}
				[cb[i] commit];
				if (i == 0u && round == 1u) {
					[cb[0] waitUntilScheduled];     /* v705 (gpu-port 167): the first wanted fault is taken, else both calls melt into one */
				}
			}
			for (uint32_t i = 0; i < 300u && __atomic_load_n(&done, __ATOMIC_SEQ_CST) < 2u; i++) {
				n10t_sleep_ms(10);
			}
			if (round == 0u) {
				done1 = done;
				err1 = err;
				off = [(id)c_q n10L3On] == 0u ? 1u : 0u;
			} else {
				done2 = done;
				err2 = err;
			}
			k_stats(s);
			flt[round] = (uint32_t)(s[N10_STAT_JOBFAULT] + s[N10_STAT_MMUFAULT] - f0);     /* expected 1, then 2 */
			[cb[0] release];
			[cb[1] release];
		}
	}
	if (has != 0u && done1 == 2u && done2 == 2u) {
		@autoreleasepool {
			[(id)c_q n10SetL3:YES];
			id<MTLCommandBuffer> first = l3_cb(ps);

			[first addCompletedHandler:^(id<MTLCommandBuffer> b) {
				(void)b;
				__atomic_store_n(&step, 1u, __ATOMIC_SEQ_CST);  // in the handler
				id<MTLCommandBuffer> more = l3_cb(ps);

				[more addCompletedHandler:^(id<MTLCommandBuffer> m) {
					nst = (uint32_t)[m status];
					ncode = [m error] != nil ? (long)[[m error] code] : 0;
					(void)__atomic_add_fetch(&nested, [m status] == MTLCommandBufferStatusCompleted ? 1u : 0u, __ATOMIC_SEQ_CST);
				}];
				__atomic_store_n(&step, 2u, __ATOMIC_SEQ_CST);  // made
				[more commit];
				(void)__atomic_or_fetch(&step, 4u, __ATOMIC_SEQ_CST);   // the commit came back
			}];
			[first commit];
			for (uint32_t i = 0; i < 300u && __atomic_load_n(&nested, __ATOMIC_SEQ_CST) == 0u; i++) {
				n10t_sleep_ms(10);
			}
		}
		[(id)c_q n10SetL3:NO];
	}
	// step 1 in the handler, 2 committing, 6 the commit came back; st = MTLCommandBufferStatus (0 = its handler did not run)
	n10g_say(c_conn, "N704C54 step=%u st=%u err=%ld flt=%u/%u rb=%u", step, nst, ncode, flt[0], flt[1],
	    [(id)c_q respondsToSelector:@selector(n10Rebuilds)] ? [(id)c_q n10Rebuilds] : 0u);
	c_bad = has == 0u || done1 != 2u || err1 != 1u || off == 0u || done2 != 2u || err2 != 3u || nested != 1u || wrong != 0u;
	n10g_say(c_conn, "N703C54 ok=%u two=%u/%x off=%u both=%u/%x nested=%u order=%u", c_bad == 0 ? 1u : 0u, done1, err1, off, done2, err2, nested,
	    wrong != 0u ? 0u : 1u);
}

/* v680 (design 62.2, C12): objects made before the fault must draw right after it (the library makes a new context) */
static void
c_recover(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c6b_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLTexture> t2 = c_texture(MTLPixelFormatRGBA8Unorm, 2, 2, cs_texels2, 8);

	if (ps == nil || t2 == nil || c_fault == NULL) {
		n10g_say(c_conn, "N680C12 ok=0 ps=%u tex=%u hook=%u", ps != nil ? 1u : 0u, t2 != nil ? 1u : 0u, c_fault != NULL ? 1u : 0u);
	}
	for (uint32_t pass = 0; ps != nil && t2 != nil && c_fault != NULL && pass < 3u; pass++) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 0)];

		if (pass == 1u) {
			c_fault();
		}
		[enc setFragmentTexture:t2 atIndex:0];
		c_strip(enc, ps, full, nil);
		c_finish(cb, enc);
		if (pass == 1u) {
			n10g_say(c_conn, "N680C12 wanted fault: st=%u ok=%u", (uint32_t)[cb status], [cb status] == MTLCommandBufferStatusError ? 1u : 0u);
		} else {
			c_judge(pass == 0u ? "before" : "after", CS_SAMPLERS, cb);
		}
	}
	[t2 release];
	[full release];
	[(id)ps release];
}

/* ---- v679: S, textures over IOSurfaces ---- */
static IOSurfaceRef
s_new(size_t w, size_t h)
{
	NSDictionary *p = @{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
	    (id)kIOSurfaceBytesPerRow : @((w * 4u + 63u) & ~(size_t)63u), (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') };

	return IOSurfaceCreate((CFDictionaryRef)p);
}

/* the caller owns it */
static id<MTLTexture>
s_texture(IOSurfaceRef s)
{
	MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
	id<MTLTexture> t;

	[td setTextureType:MTLTextureType2D];
	[td setPixelFormat:MTLPixelFormatBGRA8Unorm];
	[td setWidth:IOSurfaceGetWidth(s)];
	[td setHeight:IOSurfaceGetHeight(s)];
	[td setUsage:MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
	t = [c_dev newTextureWithDescriptor:td iosurface:s plane:0];
	[td release];
	return t;
}

/* pixels of the 64 x 64 surface equal to want, read by the CPU under the lock */
static uint32_t
s_count(IOSurfaceRef s, uint32_t want)
{
	uint32_t n = 0;

	if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != 0) {
		return 0;
	}
	const uint8_t *base = IOSurfaceGetBaseAddress(s);
	const size_t row = IOSurfaceGetBytesPerRow(s);

	for (uint32_t y = 0; base != NULL && y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			n += ((const uint32_t *)(const void *)(base + y * row))[x] == want ? 1u : 0u;
		}
	}
	(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return n;
}

static void
s_cpu(IOSurfaceRef s, uint32_t v)
{
	if (IOSurfaceLock(s, 0, NULL) != 0) {
		return;
	}
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	const size_t row = IOSurfaceGetBytesPerRow(s);

	for (uint32_t y = 0; base != NULL && y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			((uint32_t *)(void *)(base + y * row))[x] = v;
		}
	}
	(void)IOSurfaceUnlock(s, 0, NULL);
}

static int
s_clear(id<MTLTexture> t, double r, double g, double b)
{
	id<MTLCommandBuffer> cb = [c_q commandBuffer];

	c_finish(cb, [cb renderCommandEncoderWithDescriptor:c_pass(t, MTLLoadActionClear, r, g, b)]);
	return [cb status] == MTLCommandBufferStatusCompleted;
}

/* raw: 1 = the kernel refuses this id */
static int
s_refused(uint64_t id)
{
	uint64_t in[2] = { id, 0 }, out[4];

	return n10t_call(c_conn, N10_SEL_SURF_IMPORT, in, 2, out, 4, NULL, 0) != 0;
}

/* S1 import, clear, CPU read; S2 a surface nobody has, 0 and a planar one are refused */
static void
s_import(void)
{
	IOSurfaceRef s = s_new(64, 64);
	NSDictionary *plane0 = @{ (id)kIOSurfacePlaneWidth : @64, (id)kIOSurfacePlaneHeight : @64, (id)kIOSurfacePlaneBytesPerElement : @1,
	    (id)kIOSurfacePlaneBytesPerRow : @64, (id)kIOSurfacePlaneOffset : @0 };
	NSDictionary *plane1 = @{ (id)kIOSurfacePlaneWidth : @32, (id)kIOSurfacePlaneHeight : @32, (id)kIOSurfacePlaneBytesPerElement : @2,
	    (id)kIOSurfacePlaneBytesPerRow : @64, (id)kIOSurfacePlaneOffset : @4096 };
	IOSurfaceRef planar = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @64, (id)kIOSurfaceHeight : @64,
	    (id)kIOSurfacePixelFormat : @((uint32_t)'420v'), (id)kIOSurfaceAllocSize : @8192, (id)kIOSurfacePlaneInfo : @[ plane0, plane1 ] });
	id<MTLTexture> t = s != NULL ? s_texture(s) : nil;

	if (t != nil) {
		s_cpu(s, 0x5a5a5a5au);
		const int done = s_clear(t, 0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0);
		const uint32_t n = s_count(s, 0xff112233u);

		n10g_say(c_conn, "N679S1 ok=%u px=%u/4096 row=%u", done && n == 4096u ? 1u : 0u, n, (uint32_t)IOSurfaceGetBytesPerRow(s));
	} else {
		n10g_say(c_conn, "N679S1 ok=0 surface=%u texture=0", s != NULL ? 1u : 0u);
	}
	const int none = s_refused(0xfff0u) != 0, zero = s_refused(0u) != 0, two = planar != NULL ? s_refused(IOSurfaceGetID(planar)) : -1;

	n10g_say(c_conn, "N679S2 ok=%u none=%d zero=%d planar=%d", none && zero && two == 1 ? 1u : 0u, none, zero, two);
	/* v681 (design 67.4): 20 rounds, a surface texture made and released before its surface */
	uint32_t made = 0;

	for (uint32_t i = 0; i < 20u && s != NULL; i++) {
		@autoreleasepool {
			id<MTLTexture> u = s_texture(s);

			made += u != nil ? 1u : 0u;
			[u release];
		}
	}
	n10g_say(c_conn, "N681S1r ok=%u made=%u/20", made == 20u ? 1u : 0u, made);
	[t release];
	if (s != NULL) {
		CFRelease(s);
	}
	if (planar != NULL) {
		CFRelease(planar);
	}
}

/* S3: draw into X, sample X into the target; the CPU writes X, sample again */
static void
s_sample(void)
{
	IOSurfaceRef s = s_new(64, 64);
	id<MTLTexture> t = s != NULL ? s_texture(s) : nil;
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);
	uint32_t n[2] = { 0, 0 };

	for (uint32_t i = 0; i < 2u && t != nil && ps != nil; i++) {
		if (i == 0u) {
			(void)s_clear(t, 1.0, 0.0, 0.0);
		} else {
			s_cpu(s, 0xff00ff00u);          /* BGRA: green */
		}
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

		[enc setFragmentTexture:t atIndex:0];
		[enc setFragmentSamplerState:near atIndex:0];
		c_strip(enc, ps, full, nil);
		c_finish(cb, enc);
		c_read();
		for (uint32_t k = 0; k < 4096u; k++) {
			n[i] += c_px[k] == (i == 0u ? 0xff0000ffu : 0xff00ff00u) ? 1u : 0u;     /* the target is RGBA */
		}
	}
	n10g_say(c_conn, "N679S3 ok=%u drawn=%u/4096 written=%u/4096", n[0] == 4096u && n[1] == 4096u ? 1u : 0u, n[0], n[1]);
	[t release];
	[full release];
	[near release];
	[(id)ps release];
	if (s != NULL) {
		CFRelease(s);
	}
}

/* one pass of an open command buffer: a into b, over the whole target */
static void
s_into(id<MTLCommandBuffer> cb, id<MTLTexture> a, id<MTLTexture> b, id<MTLRenderPipelineState> ps, id<MTLBuffer> full, id<MTLSamplerState> near)
{
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(b, MTLLoadActionClear, 0, 0, 0)];

	[enc setFragmentTexture:a atIndex:0];
	[enc setFragmentSamplerState:near atIndex:0];
	c_strip(enc, ps, full, nil);
	[enc endEncoding];
}

/*
 * v692 C47 (gpu-port 109.3): the surfaces' cache sync, 50 rounds, exact pixels: (a) the CPU writes, under the lock, a surface the GPU drew last,
 * (b) draw, then CPU read, (c) draw A, sample A into B in the same buffer, CPU read, (d) once, the same with the second pass failing.
 * v693 (114.3) (e): two passes into one target, then CPU read, with the LIVE rule forced on.
 */
static void
c_surfaces(void)
{
	IOSurfaceRef a = s_new(64, 64), b = s_new(64, 64);
	id<MTLTexture> ta = a != NULL ? s_texture(a) : nil, tb = b != NULL ? s_texture(b) : nil;
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatBGRA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);
	uint64_t n0[N10G_COUNTS] = { 0 }, n1[N10G_COUNTS] = { 0 };
	void (*counts)(uint64_t *) = NULL;
	void (*forced)(uint32_t) = NULL;
	void *mesa = dlopen(N10_BUNDLE "/n10mesa.dylib", RTLD_NOW);
	uint32_t i = 0, bad = 0, seed = 1;
	const uint64_t start = n10t_now_ms();

	if (mesa != NULL) {
		*(void **)&counts = dlsym(mesa, "n10g_counts");
		*(void **)&forced = dlsym(mesa, "n10g_test_live");
	}
	if (counts != NULL) {
		counts(n0);
	}
	for (; i < 50u && ta != nil && tb != nil && ps != nil && full != nil && n10t_now_ms() - start < 40000u; i++) {
		@autoreleasepool {
			const uint32_t red = i * 5u + 1u, v1 = 0xff000000u | red << 16 | 0x1140u, v2 = 0xff000000u | red << 16 | 0x5180u;
			const uint32_t v3 = 0xff000000u | red << 16 | 0x91c0u, v4 = 0xff000000u | red << 16 | 0xd1f0u;
			id<MTLCommandBuffer> cb;

			/* (a) */
			(void)s_clear(ta, red / 255.0, 0x11 / 255.0, 0x40 / 255.0);
			cb = [c_q commandBuffer];
			s_into(cb, ta, tb, ps, full, near);
			[cb commit];
			[cb waitUntilCompleted];
			bad += s_count(b, v1) != 4096u ? 1u : 0u;
			const uint32_t before = IOSurfaceGetSeed(a);

			s_cpu(a, v2);
			seed &= IOSurfaceGetSeed(a) != before ? 1u : 0u;
			cb = [c_q commandBuffer];
			s_into(cb, ta, tb, ps, full, near);
			[cb commit];
			[cb waitUntilCompleted];
			bad += s_count(b, v2) != 4096u ? 2u : 0u;
			/* (b) */
			(void)s_clear(ta, red / 255.0, 0x91 / 255.0, 0xc0 / 255.0);
			bad += s_count(a, v3) != 4096u ? 4u : 0u;
			/* (c), and once (d): the second pass goes to an unmapped address */
			if (i == 25u && c_fault != NULL) {
				c_fault();
				c_fault();
			}
			cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(ta, MTLLoadActionClear, red / 255.0, 0xd1 / 255.0, 0xf0 / 255.0)];

			[enc endEncoding];
			s_into(cb, ta, tb, ps, full, near);
			[cb commit];
			[cb waitUntilCompleted];
			bad += s_count(a, v4) != 4096u ? 8u : 0u;
			if (i == 25u && c_fault != NULL) {
				bad += [cb status] != MTLCommandBufferStatusError ? 16u : 0u;
			} else {
				bad += s_count(b, v4) != 4096u ? 32u : 0u;
			}
			/* (e) v693: without the hook it counts as bad */
			if (forced != NULL) {
				forced(1u);
				(void)s_clear(tb, red / 255.0, 0x11 / 255.0, 0x40 / 255.0);
				cb = [c_q commandBuffer];
				s_into(cb, tb, ta, ps, full, near);
				[cb commit];
				[cb waitUntilCompleted];
				bad += s_count(a, v1) != 4096u ? 64u : 0u;
				(void)s_clear(tb, red / 255.0, 0x51 / 255.0, 0x80 / 255.0);
				cb = [c_q commandBuffer];
				s_into(cb, tb, ta, ps, full, near);
				s_into(cb, tb, ta, ps, full, near);
				[cb commit];
				[cb waitUntilCompleted];
				bad += s_count(a, v2) != 4096u ? 64u : 0u;
				forced(0u);
			} else {
				bad |= 64u;
			}
		}
	}
	if (counts != NULL) {
		counts(n1);
	}
	n10g_say(c_conn, "N692C47 ok=%u seed=%u skipped=%u bad=%u rounds=%u", i == 50u && bad == 0u ? 1u : 0u, seed,
	    (uint32_t)(n1[N10G_SKIP] - n0[N10G_SKIP]), bad, i);
	c_bad = i != 50u || bad != 0u;
	[near release];
	[full release];
	[(id)ps release];
	[ta release];
	[tb release];
	if (a != NULL) {
		CFRelease(a);
	}
	if (b != NULL) {
		CFRelease(b);
	}
}

/* v695: one command buffer of passes; pass i fills the 8x8 tile i % 64 with a colour of i. 1 = completed */
static int
q_cb(id<MTLRenderPipelineState> ps, uint32_t first, uint32_t passes, MTLCommandBufferStatus *st)
{
	id<MTLCommandBuffer> cb = [c_q commandBuffer];

	for (uint32_t i = first; i < first + passes; i++) {
		uint32_t w[4];
		const MTLScissorRect r = { i % 8u * 8u, i / 8u % 8u * 8u, 8u, 8u };
		id<MTLRenderCommandEncoder> enc =
		    [cb renderCommandEncoderWithDescriptor:c_pass(c_target, i != first ? MTLLoadActionLoad : MTLLoadActionClear, 0, 0, 1)];

		for (uint32_t k = 0; k < 4u; k++) {
			w[k] = (i * 5u + k * 61u + 7u) & 255u;
		}
		[enc setRenderPipelineState:ps];
		[enc setVertexBytes:cs_full length:sizeof(cs_full) atIndex:1];
		[enc setVertexBytes:w length:sizeof(w) atIndex:0];
		[enc setFragmentBytes:w length:sizeof(w) atIndex:0];
		[enc setScissorRect:r];
		[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[enc endEncoding];
	}
	[cb commit];
	[cb waitUntilCompleted];
	*st = [cb status];
	return *st == MTLCommandBufferStatusCompleted;
}

/* the picture after q_cb(first, passes): wrong pixels */
static uint32_t
q_bad(uint32_t first, uint32_t passes)
{
	uint32_t bad = 0;

	c_read();
	for (uint32_t p = 0; p < 4096u; p++) {
		const uint32_t tile = p / 64u / 8u * 8u + p % 64u / 8u;
		uint32_t want = C_BACK;

		for (uint32_t i = first; i < first + passes; i++) {
			if (i % 64u == tile) {
				want = ((i * 5u + 7u) & 255u) | ((i * 5u + 68u) & 255u) << 8 | ((i * 5u + 129u) & 255u) << 16 |
				    ((i * 5u + 190u) & 255u) << 24;
			}
		}
		bad += c_px[p] != want ? 1u : 0u;
	}
	return bad;
}

/*
 * v695 C48 (gpu-port 119.3): the job queue. (a) 60 passes in one command buffer (more than 16 jobs), pixels equal to N10_QUEUE_JOBS=0;
 * (b) per-pass buffers are freed while later passes are queued and the library keeps no more buffers each time; (c) 1000 small passes,
 * pool buffers used again; (d) a fault in pass 2 of 5: the command buffer reports it, the next one works. v697 (129.1): (e) 200 passes
 * (more than 200 jobs, pool buffers used again), pixels equal to N10_QUEUE_JOBS=0; (f) a fault in the first pass of 40 (the queue fills).
 */
static void
c_queue(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c40_vs", @"n10c40_fs", 0, MTLPixelFormatRGBA8Unorm);
	static uint32_t old[4096];
	uint32_t a = 0, b = 0, c = 0, d = 0, e = 0, f = 0, bad = 0, i = 0;
	const uint64_t start = n10t_now_ms();
	MTLCommandBufferStatus st = (MTLCommandBufferStatus)0;

	if (ps != nil) {
		@autoreleasepool {
			(void)setenv("N10_QUEUE_JOBS", "0", 1);
			a = (uint32_t)q_cb(ps, 0u, 60u, &st);
			(void)unsetenv("N10_QUEUE_JOBS");
			bad += q_bad(0u, 60u);
			memcpy(old, c_px, sizeof(old));
			a &= (uint32_t)q_cb(ps, 0u, 60u, &st);
			bad += q_bad(0u, 60u);
			a &= memcmp(old, c_px, sizeof(old)) == 0 && bad == 0u ? 1u : 0u;
		}
		uint32_t live0 = 0, live1 = 0;
		uint64_t bytes = 0;

		b = 1u;
		for (uint32_t k = 0; k < 6u; k++) {
			@autoreleasepool {
				b &= (uint32_t)q_cb(ps, k, 40u, &st);
				const uint32_t w = q_bad(k, 40u);

				bad += w;
				b &= w == 0u ? 1u : 0u;
			}
			if (c_stats != NULL) {
				c_stats(k == 2u ? &live0 : &live1, &bytes);
			}
		}
		b &= live1 <= live0 + 8u ? 1u : 0u;
		@autoreleasepool {
			(void)setenv("N10_QUEUE_JOBS", "0", 1);
			e = (uint32_t)q_cb(ps, 0u, 200u, &st);
			(void)unsetenv("N10_QUEUE_JOBS");
			bad += q_bad(0u, 200u);
			memcpy(old, c_px, sizeof(old));
			e &= (uint32_t)q_cb(ps, 0u, 200u, &st);
			const uint32_t w = q_bad(0u, 200u);

			bad += w;
			e &= memcmp(old, c_px, sizeof(old)) == 0 && w == 0u && bad == 0u ? 1u : 0u;
		}
		if (c_fault != NULL) {
			@autoreleasepool {
				c_fault();              /* once: the next pass */
				(void)q_cb(ps, 0u, 40u, &st);
				f = st == MTLCommandBufferStatusError ? 1u : 0u;
				f &= (uint32_t)q_cb(ps, 3u, 5u, &st);
				const uint32_t w = q_bad(3u, 5u);

				bad += w;
				f &= w == 0u ? 1u : 0u;
			}
		}
		c = 1u;
		for (; i < 10u && n10t_now_ms() - start < 45000u; i++) {
			@autoreleasepool {
				c &= (uint32_t)q_cb(ps, i * 100u, 100u, &st);
				const uint32_t w = q_bad(i * 100u, 100u);

				bad += w;
				c &= w == 0u ? 1u : 0u;
			}
		}
		c &= i == 10u ? 1u : 0u;
		if (c_fault != NULL) {
			@autoreleasepool {
				c_fault();
				c_fault();
				(void)q_cb(ps, 0u, 5u, &st);
				d = st == MTLCommandBufferStatusError ? 1u : 0u;
				d &= (uint32_t)q_cb(ps, 3u, 5u, &st);
				const uint32_t w = q_bad(3u, 5u);

				bad += w;
				d &= w == 0u ? 1u : 0u;
			}
		}
	}
	n10g_say(c_conn, "N695C48 ok=%u a=%u b=%u c=%u d=%u e=%u f=%u bad=%u ms=%u", a & b & c & d & e & f, a, b, c, d, e, f, bad,
	    (uint32_t)(n10t_now_ms() - start));
	c_bad = (a & b & c & d & e & f) == 0u;
	[(id)ps release];
}

/*
 * v699 C49 (gpu-port 134): the panel copy of L2 from a test surface into an ordinary buffer of the panel's row length (5760), in the three byte
 * orders (as it is, red and blue swapped, swapped with alpha 255). Every pixel against the CPU's conversion; the bytes beyond 1125 pixels of
 * each row stay as they were.
 */
static void
c_scan(void)
{
	void *mesa = dlopen(N10_BUNDLE "/n10mesa.dylib", RTLD_NOW);
	void *(*surface)(uint32_t, uint32_t, uint32_t, uint32_t) = mesa != NULL ? (void *(*)(uint32_t, uint32_t, uint32_t, uint32_t))dlsym(mesa, "n10g_surface") : NULL;
	int (*scan)(void *, void *, uint32_t) = mesa != NULL ? (int (*)(void *, void *, uint32_t))dlsym(mesa, "n10g_scan") : NULL;
	void (*drop)(void *) = mesa != NULL ? (void (*)(void *))dlsym(mesa, "n10g_release") : NULL;
	IOSurfaceRef s = s_new(1125, 2436);
	IOSurfaceRef d = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @1125, (id)kIOSurfaceHeight : @2436,
	    (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfaceBytesPerRow : @5760, (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') });
	uint32_t bad[3] = { ~0u, ~0u, ~0u }, out = 0, all = 0;
	const uint64_t start = n10t_now_ms();
	void *a = NULL, *b = NULL;

	if (surface != NULL && scan != NULL && drop != NULL && s != NULL && d != NULL && IOSurfaceGetBytesPerRow(d) == 5760u &&
	    IOSurfaceLock(s, 0, NULL) == 0) {
		uint8_t *base = IOSurfaceGetBaseAddress(s);
		const size_t row = IOSurfaceGetBytesPerRow(s);

		for (uint32_t y = 0; y < 2436u; y++) {
			uint32_t *p = (uint32_t *)(void *)(base + y * row);

			for (uint32_t x = 0; x < 1125u; x++) {
				p[x] = (x * 3u + y * 7u) % 256u | ((x + y * 5u) % 256u) << 8 | ((x * 11u + y) % 256u) << 16 | ((x ^ y) % 256u) << 24;
			}
		}
		(void)IOSurfaceUnlock(s, 0, NULL);
		a = surface(IOSurfaceGetID(s), 80u, 1125u, 2436u);
		b = surface(IOSurfaceGetID(d), 80u, 1125u, 2436u);
	}
	for (uint32_t mode = 0; mode < 3u && a != NULL && b != NULL; mode++) {
		if (IOSurfaceLock(d, 0, NULL) != 0) {
			break;
		}
		memset(IOSurfaceGetBaseAddress(d), 0x5a, 5760u * 2436u);
		(void)IOSurfaceUnlock(d, 0, NULL);
		if (scan(a, b, mode) != 0 || IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != 0) {
			break;
		}
		if (IOSurfaceLock(d, kIOSurfaceLockReadOnly, NULL) == 0) {
			const uint8_t *from = IOSurfaceGetBaseAddress(s), *to = IOSurfaceGetBaseAddress(d);
			const size_t row = IOSurfaceGetBytesPerRow(s);
			uint32_t w = 0;

			for (uint32_t y = 0; y < 2436u; y++) {
				const uint8_t *p = from + y * row, *q = to + y * 5760u;

				for (uint32_t x = 0; x < 1125u; x++, p += 4, q += 4) {
					const uint8_t c0 = mode != 0u ? p[2] : p[0], c2 = mode != 0u ? p[0] : p[2], c3 = mode == 2u ? 255u : p[3];

					w += q[0] == c0 && q[1] == p[1] && q[2] == c2 && q[3] == c3 ? 0u : 1u;
				}
				for (uint32_t x = 4500u; x < 5760u; x++) {
					out += to[y * 5760u + x] != 0x5au ? 1u : 0u;
				}
			}
			bad[mode] = w;
			(void)IOSurfaceUnlock(d, kIOSurfaceLockReadOnly, NULL);
		}
		(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	}
	all = (bad[0] | bad[1] | bad[2] | out) == 0u ? 1u : 0u;
	n10g_say(c_conn, "N699C49 ok=%u tex=%u bad=%u/%u/%u out=%u ms=%u", all, a != NULL && b != NULL ? 1u : 0u, bad[0], bad[1], bad[2], out,
	    (uint32_t)(n10t_now_ms() - start));
	c_bad = all == 0u;
	if (drop != NULL && a != NULL) {
		drop(a);
	}
	if (drop != NULL && b != NULL) {
		drop(b);
	}
	if (s != NULL) {
		CFRelease(s);
	}
	if (d != NULL) {
		CFRelease(d);
	}
}

/*
 * v698 C50 (gpu-port 134.1 item 7): a 420f surface (format 500, 1125 x 2436, 1136 bytes per row) with a known pattern, drawn with a shader that
 * returns the texture's components. (a) with fragment buffer 3: R G B A = Cr Y Cb 255, the chroma of a 2x2 block repeated; (b) after the surface
 * changed; (c) without buffer 3: RGB, BT.601 full range; (d) v699: RGB again after the surface changed, same texture.
 */
#define C50_W 1125u
#define C50_H 2436u
#define C50_ROW 1136u
static void
c_yuv(void)
{
	NSDictionary *y = @{ (id)kIOSurfacePlaneWidth : @C50_W, (id)kIOSurfacePlaneHeight : @C50_H, (id)kIOSurfacePlaneBytesPerElement : @1,
	    (id)kIOSurfacePlaneBytesPerRow : @C50_ROW, (id)kIOSurfacePlaneOffset : @0 };
	NSDictionary *cbcr = @{ (id)kIOSurfacePlaneWidth : @((C50_W + 1u) / 2u), (id)kIOSurfacePlaneHeight : @(C50_H / 2u),
	    (id)kIOSurfacePlaneBytesPerElement : @2, (id)kIOSurfacePlaneBytesPerRow : @C50_ROW, (id)kIOSurfacePlaneOffset : @(C50_ROW * C50_H) };
	IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @C50_W, (id)kIOSurfaceHeight : @C50_H,
	    (id)kIOSurfacePixelFormat : @((uint32_t)'420f'), (id)kIOSurfaceAllocSize : @(C50_ROW * C50_H * 3u / 2u), (id)kIOSurfacePlaneInfo : @[ y, cbcr ] });
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);
	MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
	uint32_t *got = malloc(C50_W * C50_H * 4u);
	uint32_t ok[4] = { 0 }, bad = 0;
	const uint64_t start = n10t_now_ms();
	static const float matrix[16] = { 0 };

	[td setTextureType:MTLTextureType2D];
	[td setPixelFormat:(MTLPixelFormat)500];
	[td setWidth:C50_W];
	[td setHeight:C50_H];
	[td setUsage:MTLTextureUsageShaderRead];
	id<MTLTexture> t = s != NULL ? [c_dev newTextureWithDescriptor:td iosurface:s plane:0] : nil;
	id<MTLTexture> out = c_texture(MTLPixelFormatRGBA8Unorm, C50_W, C50_H, NULL, 0);

	[td release];
	for (uint32_t turn = 0; turn < 4u && ps != nil && t != nil && out != nil && got != NULL; turn++) {
		const uint32_t seed = turn == 0u ? 1u : turn == 3u ? 181u : 91u;

		@autoreleasepool {
			if (turn != 2u) {
				if (IOSurfaceLock(s, 0, NULL) != 0) {
					break;
				}
				uint8_t *yb = IOSurfaceGetBaseAddressOfPlane(s, 0), *cb = IOSurfaceGetBaseAddressOfPlane(s, 1);

				for (uint32_t py = 0; py < C50_H; py++) {
					for (uint32_t px = 0; px < C50_W; px++) {
						yb[py * C50_ROW + px] = (uint8_t)(px * 3u + py * 7u + seed);
					}
				}
				for (uint32_t cy = 0; cy < C50_H / 2u; cy++) {
					for (uint32_t cx = 0; cx < (C50_W + 1u) / 2u; cx++) {
						cb[cy * C50_ROW + cx * 2u] = (uint8_t)(cx * 5u + cy + seed);
						cb[cy * C50_ROW + cx * 2u + 1u] = (uint8_t)(cx + cy * 11u + seed);
					}
				}
				(void)IOSurfaceUnlock(s, 0, NULL);
			}
			id<MTLCommandBuffer> cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(out, MTLLoadActionClear, 0, 0, 1)];

			[enc setFragmentTexture:t atIndex:0];
			[enc setFragmentSamplerState:near atIndex:0];
			if (turn < 2u) {
				[enc setFragmentBytes:matrix length:sizeof(matrix) atIndex:3];
			}
			c_strip(enc, ps, full, nil);
			c_finish(cb, enc);
			memset(got, 0, C50_W * C50_H * 4u);
			[out getBytes:got bytesPerRow:C50_W * 4u fromRegion:MTLRegionMake2D(0, 0, C50_W, C50_H) mipmapLevel:0];
			uint32_t w = 0;

			for (uint32_t py = 0; py < C50_H; py++) {
				for (uint32_t px = 0; px < C50_W; px++) {
					const uint32_t cx = px / 2u, cy = py / 2u;
					const uint32_t l = (px * 3u + py * 7u + seed) & 255u, u = (cx * 5u + cy + seed) & 255u, v = (cx + cy * 11u + seed) & 255u;
					uint32_t want;

					if (turn < 2u) {
						want = v | l << 8 | u << 16 | 0xff000000u;
					} else {
						const float du = (float)u - 128.0f, dv = (float)v - 128.0f;
						const float c[3] = { (float)l + 1.402f * dv, (float)l - 0.344136f * du - 0.714136f * dv, (float)l + 1.772f * du };

						want = 0xff000000u;
						for (uint32_t i = 0; i < 3u; i++) {
							want |= (uint32_t)(c[i] < 0.0f ? 0.0f : c[i] > 255.0f ? 255.0f : c[i] + 0.5f) << (8u * i);
						}
					}
					w += c_near(got[py * C50_W + px], want) ? 0u : 1u;
				}
			}
			ok[turn] = [cb status] == MTLCommandBufferStatusCompleted && w == 0u ? 1u : 0u;
			bad += w;
		}
	}
	n10g_say(c_conn, "N698C50 ok=%u tex=%u a=%u b=%u c=%u d=%u bad=%u ms=%u", ok[0] & ok[1] & ok[2] & ok[3], t != nil ? 1u : 0u, ok[0], ok[1], ok[2],
	    ok[3], bad, (uint32_t)(n10t_now_ms() - start));
	c_bad = (ok[0] & ok[1] & ok[2] & ok[3]) == 0u;
	free(got);
	[out release];
	[t release];
	[near release];
	[full release];
	[(id)ps release];
	if (s != NULL) {
		CFRelease(s);
	}
}

/*
 * v700 C51 (gpu-port 143.1 / 144.1): one surface looked up twice through a mach port; the creator's and one looked-up reference are
 * released; the other is read by the CPU and imported for a GPU copy. Trap 4 counting as a release left it at no reference.
 */
static void
c_ports(void)
{
	const uint64_t start = n10t_now_ms();
	IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @256, (id)kIOSurfaceHeight : @256,
	    (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfaceBytesPerRow : @1024, (id)kIOSurfaceAllocSize : @(256 * 1024),
	    (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') });
	IOSurfaceRef a = NULL, b = NULL;
	mach_port_t port = 0;
	uint32_t look = 0, rd = 0, tex = 0, gpu = 0;
	static uint32_t got[256 * 256];

	if (s != NULL && IOSurfaceLock(s, 0, NULL) == 0) {
		uint32_t *px = IOSurfaceGetBaseAddress(s);

		for (uint32_t i = 0; i < 256u * 256u; i++) {
			px[i] = 0xff000000u | i;
		}
		(void)IOSurfaceUnlock(s, 0, NULL);
		port = IOSurfaceCreateMachPort(s);
	}
	if (port != 0) {
		a = IOSurfaceLookupFromMachPort(port);
		b = IOSurfaceLookupFromMachPort(port);
	}
	look = a != NULL && b != NULL ? 1u : 0u;
	if (s != NULL) {
		CFRelease(s);
	}
	if (a != NULL) {
		CFRelease(a);
	}
	if (b != NULL && IOSurfaceLock(b, kIOSurfaceLockReadOnly, NULL) == 0) {
		const uint32_t *px = IOSurfaceGetBaseAddress(b);

		rd = 1u;
		for (uint32_t i = 0; i < 256u * 256u; i++) {
			rd &= px[i] == (0xff000000u | i) ? 1u : 0u;
		}
		(void)IOSurfaceUnlock(b, kIOSurfaceLockReadOnly, NULL);
	}
	if (b != NULL) {
		@autoreleasepool {
			MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];

			[td setTextureType:MTLTextureType2D];
			[td setPixelFormat:MTLPixelFormatBGRA8Unorm];
			[td setWidth:256];
			[td setHeight:256];
			[td setUsage:MTLTextureUsageShaderRead];
			id<MTLTexture> t = [c_dev newTextureWithDescriptor:td iosurface:b plane:0];
			id<MTLTexture> out = c_texture(MTLPixelFormatBGRA8Unorm, 256, 256, NULL, 0);

			[td release];
			tex = t != nil ? 1u : 0u;
			if (t != nil && out != nil) {
				id<MTLCommandBuffer> cb = [c_q commandBuffer];
				id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];

				[enc copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
				    toTexture:out destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
				[enc endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				memset(got, 0, sizeof(got));
				[out getBytes:got bytesPerRow:1024 fromRegion:MTLRegionMake2D(0, 0, 256, 256) mipmapLevel:0];
				gpu = [cb status] == MTLCommandBufferStatusCompleted ? 1u : 0u;
				for (uint32_t i = 0; i < 256u * 256u; i++) {
					gpu &= got[i] == (0xff000000u | i) ? 1u : 0u;
				}
			}
			[out release];
			[t release];
		}
		CFRelease(b);
	}
	if (port != 0) {
		(void)mach_port_deallocate(mach_task_self(), port);
	}
	c_bad = (look & rd & tex & gpu) == 0u;
	n10g_say(c_conn, "N700C51 ok=%u look=%u read=%u tex=%u gpu=%u ms=%u", look & rd & tex & gpu, look, rd, tex, gpu, (uint32_t)(n10t_now_ms() - start));
}

/*
 * v701 C53 (gpu-port 148.1 / 149.1): address room. 128 buffers of 1 MiB, every second one freed (holes of 1 MiB), then six display sized
 * surfaces imported as textures (10.7 MiB each, in one piece); every import must work.
 */
static void
c_room(void)
{
	const uint64_t start = n10t_now_ms();
	id<MTLBuffer> b[128];
	id<MTLTexture> t[6];
	uint32_t made = 0, got = 0;

	memset(b, 0, sizeof(b));
	memset(t, 0, sizeof(t));
	@autoreleasepool {
		MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];

		for (uint32_t i = 0; i < 128u; i++) {
			b[i] = [c_dev newBufferWithLength:1u << 20 options:MTLResourceStorageModeShared];
			made += b[i] != nil ? 1u : 0u;
		}
		for (uint32_t i = 0; i < 128u; i += 2u) {
			[b[i] release];
			b[i] = nil;
		}
		[td setTextureType:MTLTextureType2D];
		[td setPixelFormat:MTLPixelFormatBGRA8Unorm];
		[td setWidth:1125];
		[td setHeight:2436];
		[td setUsage:MTLTextureUsageShaderRead];
		for (uint32_t i = 0; i < 6u; i++) {
			IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @1125, (id)kIOSurfaceHeight : @2436,
			    (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') });

			if (s != NULL) {
				t[i] = [c_dev newTextureWithDescriptor:td iosurface:s plane:0];
				got += t[i] != nil ? 1u : 0u;
				CFRelease(s);
			}
		}
		[td release];
	}
	for (uint32_t i = 0; i < 6u; i++) {
		[t[i] release];
	}
	for (uint32_t i = 0; i < 128u; i++) {
		[b[i] release];
	}
	c_bad = made != 128u || got != 6u;
	n10g_say(c_conn, "N701C53 ok=%u buf=%u imp=%u ms=%u", c_bad == 0 ? 1u : 0u, made, got, (uint32_t)(n10t_now_ms() - start));
}

/* S4: 200 rounds; the surface is released before the texture */
static void
s_rounds(void)
{
	uint64_t k0[4] = { 0 }, k1[4] = { 0 }, t0 = n10t_now_ms();
	uint32_t i, good = 0;

	for (i = 0; i <= 200u && n10t_now_ms() - t0 < 45000u; i++) {
		@autoreleasepool {
			IOSurfaceRef s = s_new(64, 64);
			id<MTLTexture> t = s != NULL ? s_texture(s) : nil;

			if (t != nil) {
				const int done = s_clear(t, 0.0, 0.0, 1.0);

				good += i != 0u && done && s_count(s, 0xff0000ffu) == 4096u ? 1u : 0u;
			}
			if (s != NULL) {
				CFRelease(s);
			}
			[t release];
		}
		if (i == 0u && c_kstats != NULL) {
			(void)c_kstats(k0);
		}
	}
	if (c_kstats != NULL) {
		(void)c_kstats(k1);
	}
	n10g_say(c_conn, "N679S4 ok=%u rounds=%u live=%u->%u parked=%u->%u tables=%u->%u", good == 200u && k1[0] <= k0[0] + 2u ? 1u : 0u, good,
	    (uint32_t)k0[0], (uint32_t)k1[0], (uint32_t)k0[1], (uint32_t)k1[1], (uint32_t)k0[2], (uint32_t)k1[2]);
}

/* S5: an off screen surface of the panel's size: clear, quad, blend, 60 frames each */
static void
s_panel(void)
{
	IOSurfaceRef s = s_new(1125, 2436);
	id<MTLTexture> t = s != NULL ? s_texture(s) : nil;
	id<MTLRenderPipelineState> opaque = c_pipeline(@"n10c2_vs", @"n10c2_fs", 0, MTLPixelFormatBGRA8Unorm), blended = c_pipeline(@"n10c2_vs", @"n10c_fs", 2, MTLPixelFormatBGRA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full)), red = c_buffer(cs_red, sizeof(cs_red)),
	    glass = c_buffer(cs_glass_green, sizeof(cs_glass_green));
	uint32_t ms[3] = { 0, 0, 0 }, done[3] = { 0, 0, 0 }, bad = 0;
	uint64_t start = n10t_now_ms();
	const uint32_t skip0 = c_skipped();

	for (uint32_t kind = 0; kind < 3u && t != nil && opaque != nil && blended != nil; kind++) {
		uint64_t t0 = n10t_now_ms();

		for (uint32_t f = 0; f < 60u && n10t_now_ms() - start < 15000u * (kind + 1u); f++, done[kind]++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [c_q commandBuffer];
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(t, MTLLoadActionClear, 0, 0, 1)];

				if (kind == 1u) {
					c_strip(enc, opaque, full, red);
				} else if (kind == 2u) {
					c_strip(enc, blended, full, glass);
				}
				c_finish(cb, enc);
				bad += [cb status] != MTLCommandBufferStatusCompleted ? 1u : 0u;
			}
		}
		ms[kind] = (uint32_t)(n10t_now_ms() - t0);
	}
	/* the CPU fills the surface (dirty lines), the GPU draws over all of it, the CPU counts: n10c2_fs of red is B 191, G 64, R 64 */
	uint32_t px = 0;

	if (t != nil && opaque != nil && IOSurfaceLock(s, 0, NULL) == 0) {
		memset(IOSurfaceGetBaseAddress(s), 0x5a, IOSurfaceGetBytesPerRow(s) * 2436u);
		(void)IOSurfaceUnlock(s, 0, NULL);
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(t, MTLLoadActionClear, 0, 0, 1)];

			c_strip(enc, opaque, full, red);
			c_finish(cb, enc);
			bad += [cb status] != MTLCommandBufferStatusCompleted ? 1u : 0u;
		}
		if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) == 0) {
			const uint8_t *base = IOSurfaceGetBaseAddress(s);
			const size_t row = IOSurfaceGetBytesPerRow(s);

			for (uint32_t y = 0; base != NULL && y < 2436u; y++) {
				const uint8_t *q = base + y * row;

				for (uint32_t x = 0; x < 1125u; x++, q += 4) {
					px += abs(q[0] - 191) <= 2 && abs(q[1] - 64) <= 2 && abs(q[2] - 64) <= 2 && q[3] == 255 ? 1u : 0u;
				}
			}
			(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
		}
	}
	const uint32_t skip = c_skipped() - skip0;

	n10g_say(c_conn, "N679S5 ok=%u px=%u/2740500 bad=%u skip=%u row=%u frames=%u/%u/%u ms=%u/%u/%u", bad == 0u && px == 2740500u && skip == 0u ? 1u : 0u,
	    px, bad, skip, s != NULL ? (uint32_t)IOSurfaceGetBytesPerRow(s) : 0u, done[0], done[1], done[2], ms[0], ms[1], ms[2]);
	[t release];
	[full release];
	[red release];
	[glass release];
	[(id)opaque release];
	[(id)blended release];
	if (s != NULL) {
		CFRelease(s);
	}
}

/*
 * v682 (GPU design 71.6) / v683 (75.2): C22..C29, colour targets 0..2 (the draws of C22..C27 are those of n10r3b.c, which compiles the reads only).
 * formats and masks by attachment, format 0 = none; add = target 2 blends one / one.
 */
static id<MTLRenderPipelineState>
c_targets_pipe(NSString *fs, const uint32_t formats[3], const uint32_t masks[3], int add)
{
	MTLRenderPipelineDescriptor *d = [[NSClassFromString(@"MTLRenderPipelineDescriptor") alloc] init];
	id<MTLFunction> vf = [c_lib newFunctionWithName:@"n10c2_vs"], ff = [c_lib newFunctionWithName:fs];
	id<MTLRenderPipelineState> ps = nil;
	NSError *err = nil;

	d.vertexFunction = vf;
	d.fragmentFunction = ff;
	for (NSUInteger t = 0; t < 3u; t++) {
		d.colorAttachments[t].pixelFormat = (MTLPixelFormat)formats[t];
		d.colorAttachments[t].writeMask = (MTLColorWriteMask)masks[t];
	}
	if (add) {
		d.colorAttachments[2].blendingEnabled = YES;
		d.colorAttachments[2].sourceRGBBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[2].sourceAlphaBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[2].destinationRGBBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[2].destinationAlphaBlendFactor = MTLBlendFactorOne;
	}
	if (vf != nil && ff != nil) {
		ps = [c_dev newRenderPipelineStateWithDescriptor:d error:&err];
	}
	if (ps == nil) {
		n10g_say(c_conn, "N682C%u pipe fail: %.90s", c_part, [[err localizedDescription] UTF8String] ?: "no function");
	}
	[d release];
	[vf release];
	[ff release];
	return ps;
}

/* a pass over up to three targets: 0 and 1 cleared to CS_T_CLEAR, 2 to zero; then the draws of one whole or left-half strip each */
static uint32_t
c_targets_pass(id<MTLTexture> const tex[3], id<MTLRenderPipelineState> const *ps, const float *const *pos, uint32_t n)
{
	MTLRenderPassDescriptor *pd = [NSClassFromString(@"MTLRenderPassDescriptor") renderPassDescriptor];

	for (NSUInteger t = 0; t < 3u; t++) {
		pd.colorAttachments[t].texture = tex[t];
		if (tex[t] != nil) {
			pd.colorAttachments[t].loadAction = MTLLoadActionClear;
			pd.colorAttachments[t].storeAction = MTLStoreActionStore;
			pd.colorAttachments[t].clearColor = t < 2u ? MTLClearColorMake(0.2, 0.4, 0.6, 1.0) : MTLClearColorMake(0, 0, 0, 0);
		}
	}
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pd];
	id<MTLBuffer> red = c_buffer(cs_red, sizeof(cs_red));

	for (uint32_t i = 0; i < n; i++) {
		id<MTLBuffer> at = c_buffer(pos[i], sizeof(cs_full));

		c_strip(enc, ps[i], at, red);
		[at release];
	}
	c_finish(cb, enc);
	[red release];
	return (uint32_t)[cb status];
}

/* pixels of t not within 1 of l (left half) / r */
static uint32_t
c_halves(id<MTLTexture> t, uint32_t l, uint32_t r)
{
	memset(c_px, 0x5a, sizeof(c_px));
	[t getBytes:c_px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	return cs_halves_bad(c_px, l, r);
}

/* pixels of the R32Float target within 0.001 of l (left half) / r; v: the bits of the first value of each half */
static uint32_t
c_near_f(id<MTLTexture> t, float l, float r, uint32_t v[2])
{
	uint32_t near = 0;

	memset(c_px, 0xff, sizeof(c_px));
	[t getBytes:c_px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	for (uint32_t i = 0; i < 4096u; i++) {
		float f;

		memcpy(&f, &c_px[i], 4);
		f -= i % 64u < 32u ? l : r;
		near += f < 0.001f && f > -0.001f ? 1u : 0u;
	}
	v[0] = c_px[0];
	v[1] = c_px[32];
	return near;
}

static void
c_targets(uint32_t part)
{
	static const uint32_t two[3] = { 70, 70, 0 }, one[3] = { 70, 0, 0 }, full[3] = { 15, 15, 0 }, only0[3] = { 15, 0, 0 },
	    only1[3] = { 0, 15, 0 }, only2[3] = { 0, 0, 15 }, cover[3] = { 70, 0, 55 }, three[3] = { 70, 70, 55 }, bgra[3] = { 80, 80, 55 },
	    all[3] = { 15, 15, 15 };
	const uint32_t skip0 = c_skipped();
	const MTLPixelFormat colour = part == 29u ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
	id<MTLTexture> a = c_texture(colour, 64, 64, NULL, 0), b = c_texture(colour, 64, 64, NULL, 0),
	    c = part == 24u || part >= 28u ? c_texture(MTLPixelFormatR32Float, 64, 64, NULL, 0) : nil;
	id<MTLRenderPipelineState> ps[3] = { nil, nil, nil };
	const float *pos[3] = { cs_full, cs_left, cs_full };
	uint32_t st = 0, bad0 = 4096u, bad1 = 4096u, p0 = 0, p1 = 0, v[2] = { 0, 0 };
	char more[64] = "";
	int made = 0;

	switch (part) {
	case 22:
		ps[0] = c_targets_pipe(@"n10c22_fs", two, full, 0);
		made = a != nil && b != nil && ps[0] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, b, nil };

			st = c_targets_pass(tex, ps, pos, 1);
			bad0 = c_halves(a, CS_T_RED, CS_T_RED);
			p0 = c_px[0];
			bad1 = c_halves(b, CS_T_CYAN, CS_T_CYAN);
			p1 = c_px[0];
		}
		break;
	case 23:        /* mask 0 on target 0 and full on 1, then the reverse: the masked one keeps the clear colour */
		ps[0] = c_targets_pipe(@"n10c22_fs", two, only1, 0);
		ps[1] = c_targets_pipe(@"n10c22_fs", two, only0, 0);
		made = a != nil && b != nil && ps[0] != nil && ps[1] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, b, nil };

			st = c_targets_pass(tex, ps, pos, 1);
			bad0 = c_halves(a, CS_T_CLEAR, CS_T_CLEAR);
			p0 = c_px[0];
			bad1 = c_halves(b, CS_T_CYAN, CS_T_CYAN);
			p1 = c_px[0];
			st |= c_targets_pass(tex, ps + 1, pos, 1) << 8;
			const uint32_t t0b = c_halves(a, CS_T_RED, CS_T_RED), t1b = c_halves(b, CS_T_CLEAR, CS_T_CLEAR);

			(void)snprintf(more, sizeof(more), " t0b=%u t1b=%u", t0b, t1b);
			made = t0b == 0 && t1b == 0;
		}
		break;
	case 24:        /* coverage added twice on the left, once on the right, then read into target 0 */
		ps[0] = c_targets_pipe(@"n10c24_add_fs", cover, only2, 1);
		ps[1] = [ps[0] retain];
		ps[2] = c_targets_pipe(@"n10c24_read_fs", cover, only0, 0);
		made = a != nil && c != nil && ps[0] != nil && ps[2] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, nil, c };

			st = c_targets_pass(tex, ps, pos, 3);
			bad0 = c_halves(a, CS_T_COVER_L, CS_T_COVER_R);
			p0 = c_px[0];
			const uint32_t near = c_near_f(c, 0.4f, 0.2f, v);

			(void)snprintf(more, sizeof(more), " near=%u v=%08x/%08x", near, v[0], v[1]);
			bad1 = 0;
			made = near == 4096u;
		}
		break;
	case 25:        /* red, then the second draw reads it and inverts it */
		ps[0] = c_targets_pipe(@"n10c_fs", one, only0, 0);
		ps[1] = c_targets_pipe(@"n10c25_fs", one, only0, 0);
		made = a != nil && ps[0] != nil && ps[1] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, nil, nil };

			pos[1] = cs_full;
			st = c_targets_pass(tex, ps, pos, 2);
			bad0 = c_halves(a, CS_T_CYAN, CS_T_CYAN);
			p0 = c_px[0];
			bad1 = 0;
		}
		break;
	case 26:        /* three formats, a pass with one texture */
		ps[0] = c_targets_pipe(@"n10c26_fs", three, all, 0);
		made = a != nil && ps[0] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, nil, nil };

			st = c_targets_pass(tex, ps, pos, 1);
			bad0 = c_halves(a, CS_T_RED, CS_T_RED);
			p0 = c_px[0];
			bad1 = 0;
		}
		break;
	case 27:        /* a constant return: both zero over the clear colour */
		ps[0] = c_targets_pipe(@"n10c27_fs", two, full, 0);
		made = a != nil && b != nil && ps[0] != nil;
		if (made) {
			id<MTLTexture> const tex[3] = { a, b, nil };

			st = c_targets_pass(tex, ps, pos, 1);
			bad0 = c_halves(a, 0, 0);
			p0 = c_px[0];
			bad1 = c_halves(b, 0, 0);
			p1 = c_px[0];
		}
		break;
	case 28:        /* coverage alone, twice left and once right, read back by the CPU: blending without a read */
	case 29:        /* the formats of QuartzCore: coverage into 2, then a draw that reads 2 and writes 0, 1 and 2 */
		ps[0] = c_targets_pipe(@"n10c24_add_fs", part == 28u ? cover : bgra, only2, 1);
		ps[1] = [ps[0] retain];
		ps[2] = part == 29u ? c_targets_pipe(@"n10c29_fs", bgra, all, 0) : nil;
		made = a != nil && b != nil && c != nil && ps[0] != nil && (part == 28u || ps[2] != nil);
		if (made) {
			id<MTLTexture> const tex[3] = { a, part == 29u ? b : nil, c };

			st = c_targets_pass(tex, ps, pos, part == 28u ? 2u : 3u);
			if (part == 28u) {
				bad0 = 4096u - c_near_f(c, 0.4f, 0.2f, v);
				bad1 = 0;
				(void)snprintf(more, sizeof(more), " v=%08x/%08x", v[0], v[1]);
			} else {
				bad0 = c_halves(a, CS_T29_A_L, CS_T29_A_R);
				p0 = c_px[0];
				bad1 = c_halves(b, CS_T29_B_L, CS_T29_B_R);
				p1 = c_px[0];
				const uint32_t t2 = 4096u - c_near_f(c, 0.0f, 0.0f, v);

				(void)snprintf(more, sizeof(more), " t2=%u v=%08x/%08x", t2, v[0], v[1]);
				made = t2 == 0;
			}
		}
		break;
	default:
		break;
	}
	const uint32_t skip = c_skipped() - skip0;

	n10g_say(c_conn, "N682C%u ok=%u st=%x t0=%u t1=%u skip=%u p=%08x/%08x%s", part, made && bad0 == 0 && bad1 == 0 && skip == 0 ? 1u : 0u, st,
	    bad0, bad1, skip, p0, p1, more);
	for (uint32_t i = 0; i < 3u; i++) {
		[(id)ps[i] release];
	}
	[a release];
	[b release];
	[c release];
}

/* v684 (gpu-port 79.3): what only Apple's driver classes declare, for the compiler; the objects are the bundle's */
@protocol N10C30
- (void)setSubmissionQueue:(dispatch_queue_t)queue;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset;
- (NSUInteger)getGPUPriority;
- (NSUInteger)getBackgroundGPUPriority;
- (void)setProtectionOptions:(NSUInteger)options;
- (NSUInteger)protectionOptions;
- (void)setFragmentTexture:(id)texture atTextureIndex:(NSUInteger)ti samplerState:(id)sampler atSamplerIndex:(NSUInteger)si;
- (void)waitUntilComplete;
- (id)newLinearTextureWithDescriptor:(id)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image;
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(id)d deallocator:(id)deallocator;
- (id)newResourceGroupFromResources:(id const *)resources count:(NSUInteger)n;
- (id)newTextureLayoutWithDescriptor:(id)d isHeapOrBufferBacked:(BOOL)backed;
@end

/* C30: the methods of 78.2 and 78.3 on real objects, no stand-ins; then a textured draw on that queue with a completion handler */
static void
c_calls(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLTexture> t2 = c_texture(MTLPixelFormatRGBA8Unorm, 2, 2, cs_texels2, 8), view = nil;
	id<MTLSamplerState> linear = c_sampler(MTLSamplerMinMagFilterLinear);
	dispatch_queue_t submit = dispatch_queue_create("n10.c30.submit", NULL), complete = dispatch_queue_create("n10.c30.complete", NULL);
	__block uint32_t handled = 0;
	uint32_t step = 0, answers = 0, picture = 0;

	@try {
		id<MTLCommandQueue> q = [c_dev newCommandQueue];

		step = 1;
		[(id<N10C30>)q setSubmissionQueue:submit];
		[(id<N10C30>)q setCompletionQueue:complete];
		step = 2;
		(void)[(id<N10C30>)q setGPUPriority:4];
		answers += [(id<N10C30>)q getGPUPriority] == 4u ? 1u : 0u;
		(void)[(id<N10C30>)q setGPUPriority:2 offset:0];
		(void)[(id<N10C30>)q setBackgroundGPUPriority:3];
		answers += [(id<N10C30>)q getBackgroundGPUPriority] == 3u ? 1u : 0u;
		(void)[(id<N10C30>)q setBackgroundGPUPriority:1 offset:0];
		answers += [(id<N10C30>)q getGPUPriority] == 2u && [(id<N10C30>)q getBackgroundGPUPriority] == 1u ? 1u : 0u;
		step = 3;
		id<MTLCommandBuffer> cb = [q commandBuffer];

		[(id<N10C30>)cb setProtectionOptions:1];
		answers += [(id<N10C30>)cb protectionOptions] == 1u ? 1u : 0u;
		[(id<N10C30>)cb setProtectionOptions:0];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];    /* v686: v685 added the blit encoder; ended before the render one */

		answers += blit != nil ? 1u : 0u;
		[blit endEncoding];
		step = 4;
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

		[enc setFrontFacingWinding:MTLWindingClockwise];
		[enc setCullMode:MTLCullModeNone];
		[enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
		[enc setTriangleFillMode:MTLTriangleFillModeFill];
		[enc setBlendColorRed:0.0f green:0.0f blue:0.0f alpha:0.0f];
		[enc setDepthStencilState:nil];
		[enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
		step = 5;
		[(id<N10C30>)enc setFragmentTexture:t2 atTextureIndex:0 samplerState:linear atSamplerIndex:0];
		c_strip(enc, ps, full, nil);
		[enc endEncoding];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
			(void)b;
			(void)__atomic_add_fetch(&handled, 1u, __ATOMIC_SEQ_CST);
		}];
		[cb commit];
		[cb waitUntilCompleted];
		for (uint32_t i = 0; i < 100u && __atomic_load_n(&handled, __ATOMIC_SEQ_CST) == 0u; i++) {
			n10t_sleep_ms(10);
		}
		step = 6;
		[(id<N10C30>)c_target waitUntilComplete];
		c_read();
		picture = [cb status] == MTLCommandBufferStatusCompleted && cs_bad(CS_LINEAR, c_px) == 0 ? 1u : 0u;
		view = [t2 newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
		answers += view != nil ? 1u : 0u;
		answers += [t2 newTextureViewWithPixelFormat:MTLPixelFormatA8Unorm] == nil ? 1u : 0u;
		step = 7;
		answers += [(id<N10C30>)full newLinearTextureWithDescriptor:nil offset:0 bytesPerRow:0 bytesPerImage:0] == nil ? 1u : 0u;
		answers += [(id<N10C30>)c_dev newTextureWithBytesNoCopy:NULL length:0 descriptor:nil deallocator:nil] == nil ? 1u : 0u;
		answers += [(id<N10C30>)c_dev newResourceGroupFromResources:NULL count:0] == nil ? 1u : 0u;
		answers += [(id<N10C30>)c_dev newTextureLayoutWithDescriptor:nil isHeapOrBufferBacked:NO] == nil ? 1u : 0u;
		step = 8;
		[q release];
	} @catch (NSException *e) {
		n10g_say(c_conn, "N682C30 ex step=%u %.80s", step, [[e reason] UTF8String] ?: "-");
	}
	n10g_say(c_conn, "N682C30 ok=%u step=%u answers=%u/11 handler=%u picture=%u",
	    step == 8u && answers == 11u && handled == 1u && picture ? 1u : 0u, step, answers, handled, picture);
	[view release];
	[t2 release];
	[full release];
	[linear release];
	[(id)ps release];
	dispatch_release(submit);
	dispatch_release(complete);
}

/* one view sampled over the whole of c_target, into c_px */
static void
c_sample_view(id<MTLRenderPipelineState> ps, id<MTLTexture> view)
{
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

	[enc setFragmentTexture:view atIndex:0];
	[enc setFragmentSamplerState:near atIndex:0];
	c_strip(enc, ps, full, nil);
	c_finish(cb, enc);
	c_read();
	[full release];
	[near release];
}

/* C31: draw into 80 and sample through an 81 view; write format 10 and sample through a format 1 view */
static void
c_views(void)
{
	static const float colour[16] = { CS_H, 1, 0, 1, CS_H, 1, 0, 1, CS_H, 1, 0, 1, CS_H, 1, 0, 1 };
	static uint8_t ramp[4096];
	id<MTLRenderPipelineState> draw = c_pipeline(@"n10c2_vs", @"n10c_fs", 0, MTLPixelFormatBGRA8Unorm);
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full)), col = c_buffer(colour, sizeof(colour));
	id<MTLTexture> bgra = c_texture(MTLPixelFormatBGRA8Unorm, 64, 64, NULL, 0), srgb = nil, red = nil, alpha = nil;
	uint32_t near = 0, exact = 0;

	for (uint32_t i = 0; i < 4096u; i++) {
		ramp[i] = (uint8_t)(i % 64u * 3u + i / 64u);
	}
	red = c_texture(MTLPixelFormatR8Unorm, 64, 64, ramp, 64);
	if (draw != nil && ps != nil && bgra != nil && red != nil) {
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(bgra, MTLLoadActionClear, 0, 0, 0)];

		c_strip(enc, draw, full, col);
		c_finish(cb, enc);
		srgb = [bgra newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
		alpha = [red newTextureViewWithPixelFormat:MTLPixelFormatA8Unorm];
	}
	if (srgb != nil) {
		c_sample_view(ps, srgb);
		for (uint32_t i = 0; i < 4096u; i++) {          /* sRGB 128 is linear 55 */
			near += c_near(c_px[i], cs_rgba(55, 255, 0, 255)) ? 1u : 0u;
		}
	}
	if (alpha != nil) {
		c_sample_view(ps, alpha);
		for (uint32_t i = 0; i < 4096u; i++) {
			exact += c_px[i] == cs_rgba(0, 0, 0, ramp[i]) ? 1u : 0u;
		}
	}
	n10g_say(c_conn, "N682C31 ok=%u srgb=%u/4096 a8=%u/4096 p=%08x", near == 4096u && exact == 4096u ? 1u : 0u, near, exact, c_px[2080]);
	[srgb release];
	[alpha release];
	[bgra release];
	[red release];
	[full release];
	[col release];
	[(id)draw release];
	[(id)ps release];
}

/* C35 (gpu-port 88.2): the seven 1D tables of the UI process: written and read back with bytesPerRow 0 */
static void
c_ones(void)
{
	static const struct { uint32_t format, width, bytes; } want[7] = {
		{ 23u, 3072u, 2u }, { 23u, 3072u, 2u }, { 23u, 3072u, 2u }, { 25u, 4096u, 2u }, { 55u, 1024u, 4u }, { 55u, 4096u, 4u }, { 105u, 1024u, 8u },
	};
	static uint8_t in[4096u * 4u], out[4096u * 4u];         /* 105: 1024 x 8 */
	uint32_t made = 0, type0 = 0, same = 0;

	for (uint32_t i = 0; i < 7u; i++) {
		MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
		const uint32_t w = want[i].width, n = w * want[i].bytes;
		id<MTLTexture> t;

		[td setTextureType:MTLTextureType1D];
		[td setPixelFormat:(MTLPixelFormat)want[i].format];
		[td setWidth:w];
		[td setUsage:MTLTextureUsageShaderRead];
		t = [c_dev newTextureWithDescriptor:td];
		[td release];
		if (t == nil) {
			continue;
		}
		made++;
		type0 += [t textureType] == MTLTextureType1D ? 1u : 0u;
		for (uint32_t b = 0; b < n; b++) {
			in[b] = (uint8_t)(b * 7u + i);
		}
		memset(out, 0, n);
		[t replaceRegion:MTLRegionMake1D(0, w) mipmapLevel:0 withBytes:in bytesPerRow:0];
		[t getBytes:out bytesPerRow:0 fromRegion:MTLRegionMake1D(0, w) mipmapLevel:0];
		same += memcmp(in, out, n) == 0 ? 1u : 0u;
		[t release];
	}
	c_bad = made == 7u && type0 == 7u && same == 7u ? 0 : 1;
	n10g_say(c_conn, "N687C35 ok=%u made=%u type0=%u same=%u/7", c_bad == 0 ? 1u : 0u, made, type0, same);
}

/* ---- v685 (gpu-port 83.5): C32 two devices, C33 mip levels, C34 copies ---- */

/* C32: a second device of the process takes the same connection; the library opens none of its own */
static void
c_devices(void)
{
	Class cls = NSClassFromString(@"N10MTLDevice");
	mach_port_t s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE));
	id<MTLDevice> first = c_dev, second = s != 0 ? (id<MTLDevice>)[(id<N10AcceleratorDevice>)[cls alloc] initWithAcceleratorPort:s] : nil;
	id<MTLCommandQueue> first_q = c_q;
	id<MTLLibrary> first_lib = c_lib;
	uint32_t (*opens)(void) = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "n10g_opens");
	uint32_t conn[2] = { 0, 0 }, opened = 99u, live = 0, right = 0;
	uint64_t st[N10_STATS] = { 0 };
	NSError *err = nil;

	if (s != 0) {
		(void)IOObjectRelease(s);
	}
	if (opens == NULL) {
		void *mesa = dlopen(N10_BUNDLE "/n10mesa.dylib", RTLD_NOW);

		opens = mesa != NULL ? (uint32_t (*)(void))dlsym(mesa, "n10g_opens") : NULL;
	}
	Ivar iv = class_getInstanceVariable(cls, "_n10conn");

	if (second != nil && iv != NULL) {
		conn[0] = *(const uint32_t *)(const void *)((const char *)(const void *)first + ivar_getOffset(iv));
		conn[1] = *(const uint32_t *)(const void *)((const char *)(const void *)second + ivar_getOffset(iv));
		dispatch_data_t data = dispatch_data_create(n10c2_metallib, n10c2_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);

		c_dev = second;                 /* buffer, texture, pipeline and queue of the second device */
		c_q = [second newCommandQueue];
		c_lib = [second newLibraryWithData:data error:&err];
		dispatch_release(data);
		id<MTLRenderPipelineState> ps = c_pipeline(@"n10c2_vs", @"n10c_fs", 0, MTLPixelFormatRGBA8Unorm);
		id<MTLTexture> t = c_texture(MTLPixelFormatRGBA8Unorm, 64, 64, NULL, 0);
		id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full)), red = c_buffer(cs_red, sizeof(cs_red));

		if (ps != nil && t != nil && c_q != nil) {
			id<MTLCommandBuffer> cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(t, MTLLoadActionClear, 0, 0, 1)];

			c_strip(enc, ps, full, red);
			c_finish(cb, enc);
			memset(c_px, 0, sizeof(c_px));
			[t getBytes:c_px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
			for (uint32_t i = 0; i < 4096u; i++) {
				right += c_px[i] == 0xff0000ffu ? 1u : 0u;
			}
			/* the bundle's connection: the library's objects are this client's */
			if (n10t_call(conn[1], N10_SEL_STATS, NULL, 0, st, N10_STATS, NULL, 0) == 0) {
				live = (uint32_t)st[N10_STAT_LIVE];
			}
		}
		opened = opens != NULL ? opens() : 99u;
		[full release];
		[red release];
		[t release];
		[(id)ps release];
		[c_lib release];
		[c_q release];
		c_dev = first;
		c_q = first_q;
		c_lib = first_lib;
	}
	n10g_say(c_conn, "N685C32 ok=%u same=%u opens=%u live=%u px=%u/4096",
	    conn[0] != 0 && conn[0] == conn[1] && opened == 0 && live > 0 && right == 4096u ? 1u : 0u,
	    conn[0] != 0 && conn[0] == conn[1] ? 1u : 0u, opened, live, right);
	[second release];
}

/* the caller owns it */
static id<MTLTexture>
c_mips(MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger levels)
{
	MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
	id<MTLTexture> t;

	[td setTextureType:MTLTextureType2D];
	[td setPixelFormat:format];
	[td setWidth:w];
	[td setHeight:h];
	[td setMipmapLevelCount:levels];
	[td setStorageMode:MTLStorageModeShared];
	[td setUsage:MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
	t = [c_dev newTextureWithDescriptor:td];
	[td release];
	return t;
}

static void
c_fill_level(id<MTLTexture> t, uint32_t k, uint32_t w, uint32_t h, const void *data, uint32_t bytes)
{
	[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:k withBytes:data bytesPerRow:w * bytes];
}

static uint32_t c_level_px[CS33_W * CS33_H];

/* the texels of level k that are wrong; bits < 0: a generated level */
static uint32_t
c_level_bad(id<MTLTexture> t, uint32_t format, uint32_t k, int bits)
{
	const uint32_t w = cs33_side(CS33_W, k), h = cs33_side(CS33_H, k), bytes = format == 43u ? 2u : 4u;

	memset(c_level_px, 0x5a, sizeof(c_level_px));
	[t getBytes:c_level_px bytesPerRow:w * bytes fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:k];
	return bits < 0 ? cs33_mean_bad(c_level_px, format, w * h) : cs33_colour_bad(c_level_px, format, w * h, (uint32_t)bits);
}

/* clamped to one level, nearest between levels */
static id<MTLSamplerState>
c_level_sampler(MTLSamplerMinMagFilter filter)
{
	MTLSamplerDescriptor *d = [[NSClassFromString(@"MTLSamplerDescriptor") alloc] init];
	id<MTLSamplerState> s;

	d.minFilter = filter;
	d.magFilter = filter;
	d.mipFilter = MTLSamplerMipFilterNearest;
	s = [c_dev newSamplerStateWithDescriptor:d];
	[d release];
	return s;
}

/* one draw of a full quad into level k of a texture; returns 0 when the command buffer completed */
static uint32_t
c_level_pass(id<MTLTexture> target, uint32_t k, id<MTLRenderPipelineState> ps, id<MTLBuffer> full, id<MTLBuffer> colour,
    id<MTLTexture> source, id<MTLSamplerState> s, float lod)
{
	MTLRenderPassDescriptor *pd = c_pass(target, MTLLoadActionClear, 0, 0, 0);

	pd.colorAttachments[0].level = k;
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pd];

	if (source != nil) {
		[enc setFragmentTexture:source atIndex:0];
		[enc setFragmentSamplerState:s atIndex:0];
		[enc setFragmentBytes:&lod length:sizeof(lod) atIndex:0];
	}
	c_strip(enc, ps, full, colour);
	c_finish(cb, enc);
	return [cb status] == MTLCommandBufferStatusCompleted ? 0u : CS_SIZE;
}

/* C33 for one format: levels written by the CPU and sampled; drawn into; generated; drawn each from the one before */
static void
c_levels_one(uint32_t format)
{
	const uint32_t bytes = format == 43u ? 2u : 4u;
	static uint32_t data[CS33_W * CS33_H];
	const MTLPixelFormat f = (MTLPixelFormat)format;
	id<MTLTexture> t = c_mips(f, CS33_W, CS33_H, CS33_LEVELS), m = c_mips(f, CS33_W, CS33_H, CS33_LEVELS),
	    d = c_mips(f, CS33_W, CS33_H, CS33_LEVELS);
	id<MTLRenderPipelineState> sample = c_pipeline(@"n10c5_vs", @"n10c33_fs", 0, MTLPixelFormatRGBA8Unorm),
	    fill = c_pipeline(@"n10c2_vs", @"n10c_fs", 0, f), down = c_pipeline(@"n10c5_vs", @"n10c33_fs", 0, f);
	id<MTLSamplerState> near = c_level_sampler(MTLSamplerMinMagFilterNearest), linear = c_level_sampler(MTLSamplerMinMagFilterLinear);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	uint32_t a = 0, b = 0, c = 0, dd = 0, red = 0;
	const int made = t != nil && m != nil && d != nil && sample != nil && fill != nil && down != nil && near != nil && linear != nil;

	if (made) {
		for (uint32_t k = 0; k < CS33_LEVELS; k++) {
			const uint32_t w = cs33_side(CS33_W, k), h = cs33_side(CS33_H, k);

			cs33_colour(data, format, w * h, k + 1u);
			c_fill_level(t, k, w, h, data, bytes);
		}
		for (uint32_t k = 0; k < CS33_LEVELS; k++) {
			a += c_level_pass(c_target, 0, sample, full, nil, t, near, (float)k);
			c_read();
			for (uint32_t i = 0; i < 4096u; i++) {
				a += c_px[i] != cs33_seen(k + 1u) ? 1u : 0u;
			}
		}
		for (uint32_t k = 0; k < CS33_LEVELS; k++) {
			const uint32_t bits = CS33_LEVELS - k;
			float colour[16];

			for (uint32_t i = 0; i < 16u; i++) {
				colour[i] = (float)(bits >> (i & 3u) & 1u);
			}
			id<MTLBuffer> col = c_buffer(colour, sizeof(colour));

			b += c_level_pass(t, k, fill, full, col, nil, nil, 0);
			b += c_level_bad(t, format, k, (int)bits);
			if (k == 1u) {
				red = format == 43u ? c_level_px[0] & 0xffffu : c_level_px[0];
			}
			[col release];
		}
		cs33_pattern(data, format);
		c_fill_level(m, 0, CS33_W, CS33_H, data, bytes);
		c_fill_level(d, 0, CS33_W, CS33_H, data, bytes);
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

		[blit generateMipmapsForTexture:m];
		[blit endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		c += blit != nil && [cb status] == MTLCommandBufferStatusCompleted ? 0u : CS_SIZE;
		for (uint32_t k = 1; k < CS33_LEVELS; k++) {
			c += c_level_bad(m, format, k, -1);
		}
		for (uint32_t k = 1; k < CS33_LEVELS; k++) {
			dd += c_level_pass(d, k, down, full, nil, d, linear, (float)(k - 1u));
			dd += c_level_bad(d, format, k, -1);
		}
	}
	n10g_say(c_conn, "N685C33 ok=%u f=%u a=%u b=%u c=%u d=%u red=%08x",
	    made && a == 0 && b == 0 && c == 0 && dd == 0 && (format != 43u || red == 0xfc00u) ? 1u : 0u, format, a, b, c, dd, red);
	[t release];
	[m release];
	[d release];
	[(id)sample release];
	[(id)fill release];
	[(id)down release];
	[near release];
	[linear release];
	[full release];
}

static void
c_blit_copy(id<MTLBlitCommandEncoder> blit, id<MTLTexture> from, NSUInteger slevel, NSUInteger sx, NSUInteger sy, NSUInteger w,
    NSUInteger h, id<MTLTexture> to, NSUInteger dlevel, NSUInteger dx, NSUInteger dy)
{
	[blit copyFromTexture:from sourceSlice:0 sourceLevel:slevel sourceOrigin:MTLOriginMake(sx, sy, 0) sourceSize:MTLSizeMake(w, h, 1)
	    toTexture:to destinationSlice:0 destinationLevel:dlevel destinationOrigin:MTLOriginMake(dx, dy, 0)];
}

/* C34: texture to texture, surface to texture, texture to surface: exact, nothing outside touched */
static void
c_copies(void)
{
	static uint32_t px[4096];
	id<MTLTexture> s = c_mips(MTLPixelFormatBGRA8Unorm, 64, 64, 3), d = c_mips(MTLPixelFormatBGRA8Unorm, 64, 64, 3),
	    from = c_mips(MTLPixelFormatBGRA8Unorm, 64, 64, 1);
	IOSurfaceRef in = s_new(64, 64), out = s_new(64, 64);
	id<MTLTexture> tin = in != NULL ? s_texture(in) : nil, tout = out != NULL ? s_texture(out) : nil;
	uint32_t bad[3] = { 0, 0, 0 }, st = 0;
	const int made = s != nil && d != nil && from != nil && tin != nil && tout != nil;

	if (made) {
		cs34_fill(px, 64, 64, 1);
		c_fill_level(s, 0, 64, 64, px, 4);
		cs34_fill(px, 32, 32, 2);
		c_fill_level(s, 1, 32, 32, px, 4);
		cs34_fill(px, 64, 64, 3);
		c_fill_level(d, 0, 64, 64, px, 4);
		c_fill_level(from, 0, 64, 64, px, 4);
		cs34_fill(px, 16, 16, 4);
		c_fill_level(d, 2, 16, 16, px, 4);
		cs34_fill(px, 64, 64, 5);
		c_fill_level(tin, 0, 64, 64, px, 4);
		cs34_fill(px, 64, 64, 6);
		c_fill_level(tout, 0, 64, 64, px, 4);
		id<MTLCommandBuffer> cb = [c_q commandBuffer];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

		c_blit_copy(blit, s, 1, 4, 6, 20, 10, d, 0, 30, 40);
		c_blit_copy(blit, s, 0, 10, 12, 8, 8, d, 2, 4, 4);
		c_blit_copy(blit, tin, 0, 3, 5, 24, 16, from, 0, 8, 9);
		c_blit_copy(blit, s, 0, 7, 2, 30, 20, tout, 0, 11, 13);
		[blit endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		st = blit != nil ? (uint32_t)[cb status] : 0u;
		[d getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
		bad[0] = cs34_bad(px, 64, 64, 30, 40, 20, 10, 4, 6, 2, 3);
		[d getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:2];
		bad[0] += cs34_bad(px, 16, 16, 4, 4, 8, 8, 10, 12, 1, 4);
		[from getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
		bad[1] = cs34_bad(px, 64, 64, 8, 9, 24, 16, 3, 5, 5, 3);
		[tout getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
		bad[2] = cs34_bad(px, 64, 64, 11, 13, 30, 20, 7, 2, 1, 6);
	}
	n10g_say(c_conn, "N685C34 ok=%u st=%u tt=%u st2=%u ts=%u", made && st == MTLCommandBufferStatusCompleted && bad[0] == 0 && bad[1] == 0 &&
	    bad[2] == 0 ? 1u : 0u, st, bad[0], bad[1], bad[2]);
	[tin release];
	[tout release];
	[s release];
	[d release];
	[from release];
	if (in != NULL) {
		CFRelease(in);
	}
	if (out != NULL) {
		CFRelease(out);
	}
}

/*
 * v688 C36 (gpu-port 93.4): surfaces that cannot be direct images (LA08, L008, both planes of 420f, BGRA with a row that is not a multiple of 64):
 * each is drawn 1:1 and every pixel compared with the CPU's bytes, then changed by the CPU and drawn again.
 */
static void
c_copied(void)
{
	static const struct { uint32_t format, w, h, bpr, bpp, plane; } k[5] = {
		{ 30, 230, 186, 480, 2, 0 }, { 10, 787, 186, 800, 1, 0 }, { 10, 787, 1705, 800, 1, 0 }, { 30, 394, 853, 800, 2, 1 }, { 80, 230, 186, 928, 4, 0 } };
	NSDictionary *y = @{ (id)kIOSurfacePlaneWidth : @787, (id)kIOSurfacePlaneHeight : @1705, (id)kIOSurfacePlaneBytesPerElement : @1,
	    (id)kIOSurfacePlaneBytesPerRow : @800, (id)kIOSurfacePlaneOffset : @0 };
	NSDictionary *cbcr = @{ (id)kIOSurfacePlaneWidth : @394, (id)kIOSurfacePlaneHeight : @853, (id)kIOSurfacePlaneBytesPerElement : @2,
	    (id)kIOSurfacePlaneBytesPerRow : @800, (id)kIOSurfacePlaneOffset : @1368064 };
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c5_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);
	uint32_t *got = malloc(787u * 1705u * 4u);
	uint32_t kinds = 0, same = 0, again = 0;

	for (uint32_t i = 0; i < 5u && ps != nil && got != NULL; i++) {
		@autoreleasepool {
			IOSurfaceRef s;

			if (i == 2u || i == 3u) {
				s = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @787, (id)kIOSurfaceHeight : @1705,
				    (id)kIOSurfacePixelFormat : @((uint32_t)'420f'), (id)kIOSurfaceAllocSize : @2050464, (id)kIOSurfacePlaneInfo : @[ y, cbcr ] });
			} else {
				s = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth : @(k[i].w), (id)kIOSurfaceHeight : @(k[i].h),
				    (id)kIOSurfaceBytesPerElement : @(k[i].bpp), (id)kIOSurfaceBytesPerRow : @(k[i].bpr),
				    (id)kIOSurfacePixelFormat : @(i == 0u ? (uint32_t)'LA08' : i == 1u ? (uint32_t)'L008' : (uint32_t)'BGRA') });
			}
			MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];

			[td setTextureType:MTLTextureType2D];
			[td setPixelFormat:(MTLPixelFormat)k[i].format];
			[td setWidth:k[i].w];
			[td setHeight:k[i].h];
			[td setUsage:MTLTextureUsageShaderRead];
			id<MTLTexture> t = s != NULL ? [c_dev newTextureWithDescriptor:td iosurface:s plane:k[i].plane] : nil;
			id<MTLTexture> out = c_texture(MTLPixelFormatRGBA8Unorm, k[i].w, k[i].h, NULL, 0);
			uint32_t equal = 0;

			[td release];
			for (uint32_t turn = 0; turn < 2u && t != nil && out != nil; turn++) {
				const uint32_t seed = turn == 0u ? 1u + i : 101u + i;

				if (IOSurfaceLock(s, 0, NULL) != 0) {
					break;
				}
				uint8_t *base = IOSurfaceGetPlaneCount(s) != 0u ? IOSurfaceGetBaseAddressOfPlane(s, k[i].plane) : IOSurfaceGetBaseAddress(s);
				const size_t row = IOSurfaceGetPlaneCount(s) != 0u ? IOSurfaceGetBytesPerRowOfPlane(s, k[i].plane) : IOSurfaceGetBytesPerRow(s);

				if (base != NULL) {
					cs36_fill(base, row, k[i].w, k[i].h, k[i].bpp, seed);
				}
				(void)IOSurfaceUnlock(s, 0, NULL);
				id<MTLCommandBuffer> cb = [c_q commandBuffer];
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(out, MTLLoadActionClear, 0, 0, 1)];

				[enc setFragmentTexture:t atIndex:0];
				[enc setFragmentSamplerState:near atIndex:0];
				c_strip(enc, ps, full, nil);
				c_finish(cb, enc);
				memset(got, 0, (size_t)k[i].w * k[i].h * 4u);
				[out getBytes:got bytesPerRow:k[i].w * 4u fromRegion:MTLRegionMake2D(0, 0, k[i].w, k[i].h) mipmapLevel:0];
				uint32_t bad = 0;

				for (uint32_t py = 0; py < k[i].h; py++) {
					for (uint32_t px = 0; px < k[i].w; px++) {
						bad += c_near(got[py * k[i].w + px], cs36_want(k[i].bpp, px, py, seed)) ? 0u : 1u;
					}
				}
				equal |= bad == 0u ? 1u << turn : 0u;
			}
			kinds += t != nil ? 1u : 0u;
			same += equal & 1u;
			again += equal >> 1;
			[t release];
			[out release];
			if (s != NULL) {
				CFRelease(s);
			}
		}
	}
	n10g_say(c_conn, "N688C36 ok=%u kinds=%u/5 same=%u/5 again=%u/5", kinds == 5u && same == 5u && again == 5u ? 1u : 0u, kinds, same, again);
	free(got);
	[full release];
	[(id)near release];
	[(id)ps release];
}

/* v688 C37: one display-size surface imported until the kernel refuses (v689: at least 14 times, why=5), released, and the same again */
static void
c_limit(void)
{
	IOSurfaceRef s = s_new(1125, 2436);
	uint64_t h[40], st[10] = { 0 };
	const uint64_t status[2] = { 3u, 0u };
	uint32_t n[2] = { 0, 0 }, why = 0, own[2] = { 0, 0 };

	for (uint32_t round = 0; round < 2u && s != NULL; round++) {
		(void)n10t_call(c_conn, N10_SEL_SWITCH, status, 2, st, 10, NULL, 0);
		if (round == 0u) {
			own[0] = (uint32_t)(st[7] >> 40);
		}
		while (n[round] < 40u) {
			const uint64_t in[2] = { IOSurfaceGetID(s), 0 };
			uint64_t out[4] = { 0 };

			if (n10t_call(c_conn, N10_SEL_SURF_IMPORT, in, 2, out, 4, NULL, 0) != 0) {
				break;
			}
			h[n[round]++] = out[0];
		}
		if (round == 0u && n10t_call(c_conn, N10_SEL_SWITCH, status, 2, st, 10, NULL, 0) == 0) {
			why = (uint32_t)(st[7] >> 32) & 0xffu;
		}
		for (uint32_t i = 0; i < n[round]; i++) {
			(void)n10t_call(c_conn, N10_SEL_BO_FREE, &h[i], 1, NULL, 0, NULL, 0);
		}
	}
	if (n10t_call(c_conn, N10_SEL_SWITCH, status, 2, st, 10, NULL, 0) == 0) {
		own[1] = (uint32_t)(st[7] >> 40);
	}
	const int enough = n[0] >= 14u;          /* v689 (97.4): 160 MiB of surfaces, 10976 KB each */

	n10g_say(c_conn, "N689C37 ok=%u n=%u/%u why=%u own=%u->%u%s", enough && why == 5u && n[1] == n[0] && own[1] == own[0] ? 1u : 0u, n[0], n[1],
	    why, own[0], own[1], enough ? "" : " LIMITED");
	if (s != NULL) {
		CFRelease(s);
	}
}

/* v689 C38 (gpu-port 97.5): 3D textures: two formats, the upload in two parts, a missing or wrong texture on the unit, the address mode of r */
static uint32_t
c38_draw(id<MTLRenderPipelineState> ps, id<MTLBuffer> full, id<MTLTexture> t, id<MTLSamplerState> s, float z)
{
	id<MTLBuffer> at = c_buffer(&z, sizeof(z));
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 1, 0, 0)];

	if (t != nil) {
		[enc setFragmentTexture:t atIndex:0];
	}
	[enc setFragmentSamplerState:s atIndex:0];
	[enc setFragmentBuffer:at offset:0 atIndex:0];
	c_strip(enc, ps, full, nil);
	c_finish(cb, enc);
	c_read();
	[at release];
	return (uint32_t)[cb status];
}

static id<MTLTexture>
c38_texture(MTLPixelFormat format, NSUInteger d)
{
	MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
	id<MTLTexture> t;

	[td setTextureType:MTLTextureType3D];
	[td setPixelFormat:format];
	[td setWidth:16];
	[td setHeight:16];
	[td setDepth:d];
	[td setUsage:MTLTextureUsageShaderRead];
	t = [c_dev newTextureWithDescriptor:td];
	[td release];
	return t;
}

static void
c_volume(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c38_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest), linear = c_sampler(MTLSamplerMinMagFilterLinear), wrap, held;
	MTLSamplerDescriptor *sd = [[NSClassFromString(@"MTLSamplerDescriptor") alloc] init];
	id<MTLTexture> a = c38_texture(MTLPixelFormatBGRA8Unorm, 16), b = c38_texture(MTLPixelFormatRGBA16Float, 32), flat;
	static uint32_t bytes[16u * 16u * 16u];
	static uint16_t halves[16u * 16u * 16u * 4u];
	uint32_t ok[4] = { 0, 0, 0, 0 };

	sd.rAddressMode = MTLSamplerAddressModeRepeat;
	wrap = [c_dev newSamplerStateWithDescriptor:sd];
	sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
	held = [c_dev newSamplerStateWithDescriptor:sd];
	[sd release];
	for (uint32_t i = 0; i < 16u * 16u * 16u; i++) {
		bytes[i] = cs38_bgra(cs38_texel(i & 15u, i >> 4 & 15u, i >> 8));
	}
	[a replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 16) mipmapLevel:0 slice:0 withBytes:bytes bytesPerRow:64 bytesPerImage:1024];
	for (uint32_t half = 0; half < 2u; half++) {            /* two uploads, at z = 0 and 16 */
		for (uint32_t i = 0; i < 16u * 16u * 16u; i++) {
			const uint32_t v = cs38_texel(i & 15u, i >> 4 & 15u, (i >> 8) + 16u * half);

			for (uint32_t c = 0; c < 4u; c++) {
				halves[i * 4u + c] = cs38_half(v >> (8u * c) & 0xffu);
			}
		}
		[b replaceRegion:MTLRegionMake3D(0, 0, 16u * half, 16, 16, 16) mipmapLevel:0 slice:0 withBytes:halves bytesPerRow:128 bytesPerImage:2048];
	}
	flat = c_texture(MTLPixelFormatRGBA8Unorm, 16, 16, bytes, 64);
	if (ps != nil && a != nil && b != nil && flat != nil) {
		ok[0] = c38_draw(ps, full, a, near, 5.5f / 16.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 5.5f / 16.0f, 0, 0, 0) == 0u;
		ok[0] &= c38_draw(ps, full, a, linear, 6.0f / 16.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 6.0f / 16.0f, 1, 0, 0) == 0u;
		ok[1] = c38_draw(ps, full, b, linear, 16.0f / 32.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 32, 16.0f / 32.0f, 1, 0, 0) == 0u;
		ok[1] &= c38_draw(ps, full, b, near, 20.5f / 32.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 32, 20.5f / 32.0f, 0, 0, 0) == 0u;
		ok[2] = c38_draw(ps, full, nil, near, 0.5f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 0.5f, 0, 0, 1) == 0u;
		ok[2] &= c38_draw(ps, full, flat, near, 0.5f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 0.5f, 0, 0, 1) == 0u;
		ok[3] = c38_draw(ps, full, a, wrap, 1.0f + 2.5f / 16.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 1.0f + 2.5f / 16.0f, 0, 1, 0) == 0u;
		ok[3] &= c38_draw(ps, full, a, held, 1.0f + 2.5f / 16.0f) == MTLCommandBufferStatusCompleted && cs38_bad(c_px, 16, 1.0f + 2.5f / 16.0f, 0, 0, 0) == 0u;
	}
	n10g_say(c_conn, "N689C38 ok=%u a=%u b=%u c=%u d=%u", ok[0] & ok[1] & ok[2] & ok[3], ok[0], ok[1], ok[2], ok[3]);
	[flat release];
	[a release];
	[b release];
	[(id)wrap release];
	[(id)held release];
	[(id)near release];
	[(id)linear release];
	[full release];
	[(id)ps release];
}

/* v689 C39: the parts of a slow command buffer add up while another thread makes pipelines */
static uint32_t c39_stop;

static void *
c39_maker(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&c39_stop, __ATOMIC_ACQUIRE)) {
		@autoreleasepool {
			id<MTLRenderPipelineState> ps = c_pipeline(@"n10c5_vs", @"n10c6_fs", 0, MTLPixelFormatRGBA8Unorm);

			[(id)ps release];
		}
		usleep(200);
	}
	return NULL;
}

static void
c_account(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c39_vs", @"n10c39_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	id<MTLTexture> panel = c_texture(MTLPixelFormatRGBA8Unorm, 1125, 2436, NULL, 0);
	void *bundle = dlopen(N10_BUNDLE "/N10Metal", RTLD_NOW);
	const uint64_t *acct = bundle != NULL ? (const uint64_t *)dlsym(bundle, "n10_acct") : NULL;
	uint64_t got[7] = { 0 }, most = 0;
	uint32_t ran = 0, add = 0;
	pthread_t t;

	__atomic_store_n(&c39_stop, 0u, __ATOMIC_RELEASE);
	if (ps != nil && full != nil && panel != nil && acct != NULL && pthread_create(&t, NULL, c39_maker, NULL) == 0) {
		for (uint32_t k = 0; k < 8u; k++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [c_q commandBuffer];
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(panel, MTLLoadActionClear, 0, 0, 1)];

				for (uint32_t i = 0; i < 12u; i++) {
					c_strip(enc, ps, full, nil);
				}
				c_finish(cb, enc);
				const uint64_t total = acct[0], sum = acct[1] + acct[2] + acct[3];

				ran += [cb status] == MTLCommandBufferStatusCompleted ? 1u : 0u;
				add += sum <= total + total / 10u && sum + total / 10u >= total && acct[4] + acct[5] + acct[6] <= acct[2] + total / 10u ? 1u : 0u;
				if (acct[1] >= most) {
					most = acct[1];
					memcpy(got, acct, sizeof(got));
				}
			}
		}
		__atomic_store_n(&c39_stop, 1u, __ATOMIC_RELEASE);
		(void)pthread_join(t, NULL);
	}
	n10g_say(c_conn, "N689C39 ok=%u ran=%u add=%u us=%llu lock=%llu pass=%llu sync=%llu gpu=%llu comp=%llu bo=%llu",
	    ran == 8u && add == 8u && most >= 100u ? 1u : 0u, ran, add, got[0], got[1], got[2], got[3], got[4], got[5], got[6]);
	[panel release];
	[full release];
	[(id)ps release];
}

/* v690 C40 (gpu-port 101.3): the words both stages read from buffer 0 come from where Metal bound it */
static int
c40_draw(id<MTLRenderPipelineState> ps, id<MTLBuffer> full, id<MTLBuffer> u, NSUInteger offset, const uint32_t *bytes, uint32_t want)
{
	id<MTLCommandBuffer> cb = [c_q commandBuffer];
	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];
	uint32_t n = 0;

	[enc setRenderPipelineState:ps];
	if (bytes != NULL) {
		[enc setVertexBytes:bytes length:16 atIndex:0];
		[enc setFragmentBytes:bytes length:16 atIndex:0];
	} else {
		[enc setVertexBuffer:u offset:offset atIndex:0];
		[enc setFragmentBuffer:u offset:offset atIndex:0];
	}
	[enc setVertexBuffer:full offset:0 atIndex:1];
	[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	c_finish(cb, enc);
	c_read();
	for (uint32_t i = 0; i < 4096u; i++) {
		n += c_px[i] == want ? 1u : 0u;
	}
	return [cb status] == MTLCommandBufferStatusCompleted && n == 4096u;
}

static void
c_blocks(void)
{
	/* four words per case; the pixel is their low bytes, red first */
	static const uint32_t w[6][4] = { { 11, 23, 37, 53 }, { 61, 73, 87, 103 }, { 111, 123, 137, 153 }, { 161, 173, 187, 203 },
		{ 211, 223, 237, 253 }, { 19, 29, 39, 49 } };
#define C40_PX(k) (w[k][0] | w[k][1] << 8 | w[k][2] << 16 | w[k][3] << 24)
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c40_vs", @"n10c40_fs", 0, MTLPixelFormatRGBA8Unorm);
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full)), u, brief;
	uint32_t all[128] = { 0 }, ok[5] = { 0, 0, 0, 0, 0 };

	memcpy(all, w[0], sizeof(w[0]));
	memcpy(all + 64, w[1], sizeof(w[1]));                           /* at byte 256 */
	u = c_buffer(all, sizeof(all));
	brief = c_buffer(w[3], 8u);                                     /* words 2 and 3 are beyond its end: 0 */
	if (ps != nil && full != nil && u != nil && brief != nil) {
		ok[0] = (uint32_t)c40_draw(ps, full, u, 0, NULL, C40_PX(0));
		ok[1] = (uint32_t)c40_draw(ps, full, u, 256, NULL, C40_PX(1));
		ok[2] = (uint32_t)c40_draw(ps, full, nil, 0, w[2], C40_PX(2));
		ok[3] = (uint32_t)c40_draw(ps, full, brief, 0, NULL, w[3][0] | w[3][1] << 8);
		ok[4] = (uint32_t)c40_draw(ps, full, u, 0, NULL, C40_PX(0));
		memcpy([u contents], w[4], sizeof(w[4]));               /* the CPU writes between the two passes */
		ok[4] &= (uint32_t)c40_draw(ps, full, u, 0, NULL, C40_PX(4));
	}
#undef C40_PX
	n10g_say(c_conn, "N690C40 ok=%u a=%u b=%u c=%u d=%u e=%u", ok[0] & ok[1] & ok[2] & ok[3] & ok[4], ok[0], ok[1], ok[2], ok[3], ok[4]);
	[brief release];
	[u release];
	[full release];
	[(id)ps release];
}

/* v690 C41 (gpu-port 101.4), at the level the parent set: S16's null and write job, one scene with exact pixels (S3) and C2's triangle */
static void
c_ladder(void)
{
	struct k_bo job, data;
	uint32_t null_ok = 0, write_ok = 0;

	if (k_new(0x4000u, 0, &job) && (job.p = n10t_map(c_conn, job.h, 0x4000u)) != NULL) {
		null_ok = k_null(&job) ? 1u : 0u;
		if (k_new(0x4000u, 0, &data) && (data.p = n10t_map(c_conn, data.h, 0x4000u)) != NULL) {
			*(volatile uint64_t *)(void *)data.p = 0u;
			n10_job_write((uint32_t *)(void *)job.p, 1u, 0u, data.va, 7u /* IMM64 */, 0x4444444444444444ull);
			write_ok = k_run(&job) && *(volatile uint64_t *)(void *)data.p == 0x4444444444444444ull ? 1u : 0u;
			(void)k_free(&data);
		}
		(void)k_free(&job);
	}
	n10g_say(c_conn, "N690C41J ok=%u null=%u write=%u", null_ok & write_ok, null_ok, write_ok);
	s_sample();                     /* N679S3: every pixel exact */
	s_sample();
}

/*
 * v691 C42 (gpu-port 105.6): 30 frames, each a command buffer of 12 passes with 4 indexed draws; every draw's constants lie in a 128 KiB
 * buffer at an offset of 4 modulo 16 (copied for the draw). Pass p, draw d fills 16 x 5 pixels, all are checked. bo and ukb are counted
 * after the third frame: buffers made in those 27 frames, and KiB of constants copied per frame.
 */
static void
c_cached(void)
{
	id<MTLRenderPipelineState> ps = c_pipeline(@"n10c40_vs", @"n10c40_fs", 0, MTLPixelFormatRGBA8Unorm);
	static const uint16_t corners[4] = { 0, 1, 2, 3 };
	static uint8_t data[128u << 10];
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full)), index = c_buffer(corners, sizeof(corners)), u;
	const uint32_t cache = c_part == 42u || c_part == 45u ? 1u : 0u, trim = c_part == 42u || c_part == 46u ? 1u : 0u;
	uint32_t want[12][4], bad = 0, done = 0, ms = 0;
	uint64_t k0[4] = { 0 }, k1[4] = { 0 }, n0[N10G_COUNTS] = { 0 }, n1[N10G_COUNTS] = { 0 };
	void (*counts)(uint64_t *) = NULL;
	void *mesa = dlopen(N10_BUNDLE "/n10mesa.dylib", RTLD_NOW);

	if (mesa != NULL) {
		*(void **)&counts = dlsym(mesa, "n10g_counts");
	}
	for (uint32_t i = 0; i < 48u; i++) {
		uint32_t w[4];

		for (uint32_t k = 0; k < 4u; k++) {
			w[k] = (i * 5u + k * 61u + 7u) & 255u;
		}
		want[i / 4u][i % 4u] = w[0] | w[1] << 8 | w[2] << 16 | w[3] << 24;
		memcpy(data + 4u + i * 2048u, w, sizeof(w));
	}
	u = c_buffer(data, sizeof(data));
	if (ps != nil && full != nil && index != nil && u != nil) {
		const uint64_t start = n10t_now_ms();

		for (uint32_t f = 0; f < 30u && n10t_now_ms() - start < 40000u; f++, done++) {
			if (f == 3u && c_kstats != NULL && counts != NULL) {
				(void)c_kstats(k0);
				counts(n0);
			}
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [c_q commandBuffer];

				for (uint32_t p = 0; p < 12u; p++) {
					id<MTLRenderCommandEncoder> enc =
					    [cb renderCommandEncoderWithDescriptor:c_pass(c_target, p ? MTLLoadActionLoad : MTLLoadActionClear, 0, 0, 1)];

					[enc setRenderPipelineState:ps];
					[enc setVertexBuffer:full offset:0 atIndex:1];
					for (uint32_t d = 0; d < 4u; d++) {
						const NSUInteger at = 4u + (p * 4u + d) * 2048u;
						const MTLScissorRect r = { d * 16u, p * 5u, 16u, 5u };

						[enc setVertexBuffer:u offset:at atIndex:0];
						[enc setFragmentBuffer:u offset:at atIndex:0];
						[enc setScissorRect:r];
						[enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:4 indexType:MTLIndexTypeUInt16
						    indexBuffer:index indexBufferOffset:0];
					}
					[enc endEncoding];
				}
				[cb commit];
				[cb waitUntilCompleted];
				bad += [cb status] != MTLCommandBufferStatusCompleted ? 4096u : 0u;
				c_read();
				for (uint32_t i = 0; i < 64u * 60u; i++) {
					bad += c_px[i] != want[i / 64u / 5u][i % 64u / 16u] ? 1u : 0u;
				}
			}
		}
		ms = (uint32_t)(n10t_now_ms() - start);
		if (c_kstats != NULL && counts != NULL) {
			(void)c_kstats(k1);
			counts(n1);
		}
	}
	n10g_say(c_conn, "N691C42 ok=%u cache=%u trim=%u bad=%u frames=%u ms=%u bo=%u ukb=%u", done == 30u && bad == 0u ? 1u : 0u, cache, trim, bad,
	    done, ms, (uint32_t)(k1[3] - k0[3]), (uint32_t)(((n1[N10G_UB_BYTES] - n0[N10G_UB_BYTES]) >> 10) / 27u));
	[u release];
	[index release];
	[full release];
	[(id)ps release];
}

/* v691 C43 (gpu-port 105.4): the six loop shaders, seven cases, against the CPU's model */
static void
c_loops(void)
{
	static NSString *const names[6] = { @"n10c43_a_fs", @"n10c43_b_fs", @"n10c43_c_fs", @"n10c43_e_fs", @"n10c43_f_fs", @"n10c43_g_fs" };
	id<MTLRenderPipelineState> ps[6];
	id<MTLBuffer> full = c_buffer(cs_full, sizeof(cs_full));
	uint32_t texels[16], ok[CS43_CASES] = { 0 };
	id<MTLTexture> t;
	id<MTLSamplerState> near = c_sampler(MTLSamplerMinMagFilterNearest);

	cs43_texels(texels);
	t = c_texture(MTLPixelFormatRGBA8Unorm, 16, 1, texels, 64);
	for (uint32_t i = 0; i < 6u; i++) {
		ps[i] = c_pipeline(@"n10c2_vs", names[i], 0, MTLPixelFormatRGBA8Unorm);
	}
	for (uint32_t i = 0; i < CS43_CASES; i++) {
		const uint32_t which = cs43_u[i][3], want = cs43_want(i);
		uint32_t n = 0;

		if (ps[which] == nil || full == nil || t == nil) {
			continue;
		}
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [c_q commandBuffer];
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(c_target, MTLLoadActionClear, 0, 0, 1)];

			[enc setRenderPipelineState:ps[which]];
			[enc setVertexBuffer:full offset:0 atIndex:0];
			[enc setVertexBuffer:full offset:0 atIndex:1];
			[enc setFragmentBytes:cs43_u[i] length:16 atIndex:0];
			[enc setFragmentTexture:t atIndex:0];
			[enc setFragmentSamplerState:near atIndex:0];
			[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
			c_finish(cb, enc);
			c_read();
			for (uint32_t j = 0; j < 4096u; j++) {
				n += c_px[j] == want ? 1u : 0u;
			}
			ok[i] = [cb status] == MTLCommandBufferStatusCompleted && n == 4096u ? 1u : 0u;
		}
	}
	n10g_say(c_conn, "N691C43 ok=%u a=%u b=%u c=%u d=%u e=%u f=%u g=%u", ok[0] & ok[1] & ok[2] & ok[3] & ok[4] & ok[5] & ok[6], ok[0], ok[1], ok[2],
	    ok[3], ok[4], ok[5], ok[6]);
	for (uint32_t i = 0; i < 6u; i++) {
		[(id)ps[i] release];
	}
	[near release];
	[t release];
	[full release];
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
	if (part >= 11u && part <= 13u) {       /* v679: K needs only the service */
		const int r = conn != 0 ? n10gpu_k(part) : 1;

		n10e_step(3);
		if (conn != 0) {
			n10t_close(conn);
		}
		return r;
	}
	/* v691 (gpu-port 105.1): the library keeps pool buffers unless told; C9's part 9 measures without, part 15 with. C42: 44 and 46 without
	 * the cache, 44 and 45 without the trim of copied constants */
	if (part == 9u || part == 44u || part == 46u) {
		(void)setenv("N10_BOCACHE", "0", 1);
	}
	if (part == 44u || part == 45u) {
		(void)setenv("N10_TRIM", "0", 1);
	}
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
			/* v696 (gpu-port 124.1): the driver's load lines (N696B) into the result text */
			((void (*)(id, SEL, void *))objc_msgSend)((id)cls, sel_registerName("n10SetSay:"), (void *)c_line);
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
				*(void **)&c_kstats = dlsym(mesa, "n10g_kstats");
				*(void **)&c_fault = dlsym(mesa, "n10g_test_fault");
				void (*set_say)(void (*say)(const char *line)) = (void (*)(void (*)(const char *)))dlsym(mesa, "n10g_set_say");
				if (set_say != NULL) {
					set_say(c_line);
				}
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
			case 14: c_constant(); break;
			case 15: c_speed(); break;
			case 16: s_import(); break;
			case 17: s_sample(); break;
			case 18: s_rounds(); break;
			case 19: s_panel(); break;
			case 20: c_async(); break;
			case 21: c_recover(); break;
			case 22: case 23: case 24: case 25: case 26: case 27: case 28: case 29: c_targets(part); break;
			case 30: c_calls(); break;
			case 31: c_views(); break;
			case 32: c_devices(); break;
			case 33: c_levels_one(80u); c_levels_one(43u); break;
			case 34: c_copies(); break;
			case 35: c_ones(); break;
			case 36: c_copied(); break;
			case 37: c_limit(); break;
			case 38: c_volume(); break;
			case 39: c_account(); break;
			case 40: c_blocks(); break;
			case 41: c_ladder(); break;
			case 42: case 44: case 45: case 46: c_cached(); break;
			case 43: c_loops(); break;
			case 47: c_surfaces(); break;
			case 48: c_queue(); break;
			case 49: c_scan(); break;
			case 50: c_yuv(); break;
			case 51: c_ports(); break;
			case 52: c_l3(); break;
			case 53: c_room(); break;
			case 54: c_l3_two(); break;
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
	return (c_part == 35u || c_part == 47u || c_part == 48u || c_part == 49u || c_part == 50u || c_part == 51u || c_part == 52u || c_part == 53u || c_part == 54u) && (c_bad != 0 || c_target == nil) ? 1 : 0;
}
