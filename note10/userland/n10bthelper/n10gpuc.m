/*
 * v676 (GPU design 50), "n10bthelper gpuc": parts C1 and C2, the first Metal drawing through N10Metal over the gallium driver.
 * C1: a render pass that only clears, every pixel compared. C2: our own metallib (n10c2.metal) -> library, functions, pipeline state,
 * one triangle, pixels compared with what the shader computes.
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
#include "n10c2_metallib.h"             /* n10c2_metallib[], n10c2_metallib_len: made by the workflow from n10c2.metal */

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);

@protocol N10AcceleratorDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

#define N10_BUNDLE      "/System/Library/Extensions/N10Metal.bundle"
#define C_BACK          0xffff0000u     /* (0, 0, 1, 1) as RGBA8 in a little-endian word */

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
c_pass(id<MTLTexture> tex, double r, double g, double b)
{
	MTLRenderPassDescriptor *pd = [NSClassFromString(@"MTLRenderPassDescriptor") renderPassDescriptor];

	pd.colorAttachments[0].texture = tex;
	pd.colorAttachments[0].loadAction = MTLLoadActionClear;
	pd.colorAttachments[0].storeAction = MTLStoreActionStore;
	pd.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
	return pd;
}

int
n10gpu_c(void)
{
	uint64_t t0 = n10t_now_ms();
	uint32_t conn, on = 0;
	static uint32_t px[4096];

	n10e_start(1);
	conn = n10t_open();
	n10e_step(1);
	@autoreleasepool {
		void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		Class cls, td_class;
		mach_port_t s;
		id<MTLDevice> dev = nil;
		id<MTLCommandQueue> q = nil;
		id<MTLTexture> tex = nil;

		(void)dlopen(N10_BUNDLE "/N10Metal", RTLD_NOW);
		n10e_metal(metal);
		cls = NSClassFromString(@"N10MTLDevice");
		s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE));
		if (cls != Nil && s != 0 && class_getClassMethod(cls, sel_registerName("n10Gallium")) != NULL) {
			on = ((BOOL (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("n10Gallium")) ? 1u : 0u;
			dev = (id<MTLDevice>)[(id<N10AcceleratorDevice>)[cls alloc] initWithAcceleratorPort:s];
		}
		if (s != 0) {
			(void)IOObjectRelease(s);
		}
		td_class = NSClassFromString(@"MTLTextureDescriptor");
		if (on && dev != nil && td_class != Nil) {
			MTLTextureDescriptor *td = [[td_class alloc] init];

			q = [dev newCommandQueue];
			[td setTextureType:MTLTextureType2D];
			[td setPixelFormat:MTLPixelFormatRGBA8Unorm];
			[td setWidth:64];
			[td setHeight:64];
			[td setStorageMode:MTLStorageModeShared];
			[td setUsage:MTLTextureUsageRenderTarget];
			tex = [dev newTextureWithDescriptor:td];
			[td release];
		}
		n10g_say(conn, "N676C on=%u dev=%u q=%u tex=%u", on, dev != nil ? 1u : 0u, q != nil ? 1u : 0u, tex != nil ? 1u : 0u);
		if (tex != nil && q != nil) {
			/* C1: clear only */
			uint32_t j0 = c_done_jobs(conn), good = 0;
			id<MTLCommandBuffer> cb = [q commandBuffer];

			n10e_step(2);
			memset(px, 0x5a, sizeof(px));
			[tex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:256];
			[[cb renderCommandEncoderWithDescriptor:c_pass(tex, 0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0)] endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			memset(px, 0, sizeof(px));
			[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
			for (uint32_t i = 0; i < 4096u; i++) {
				good += px[i] == 0xff332211u ? 1u : 0u;
			}
			n10g_say(conn, "N676C1 ok=%u st=%u px=%u/4096 p0=%08x jobs=%u", good == 4096u ? 1u : 0u, (uint32_t)[cb status], good, px[0],
			    c_done_jobs(conn) - j0);

			/* C2: library -> functions -> pipeline -> one triangle */
			n10e_step(3);
			NSError *err = nil;
			dispatch_data_t data = dispatch_data_create(n10c2_metallib, n10c2_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
			id<MTLLibrary> lib = [dev newLibraryWithData:data error:&err];
			id<MTLFunction> vf = [lib newFunctionWithName:@"n10c2_vs"], ff = [lib newFunctionWithName:@"n10c2_fs"];
			id<MTLRenderPipelineState> ps = nil;

			n10g_say(conn, "N676C2 lib=%u v=%u f=%u", lib != nil ? 1u : 0u, vf != nil ? 1u : 0u, ff != nil ? 1u : 0u);
			if (vf != nil && ff != nil) {
				MTLRenderPipelineDescriptor *d = [[NSClassFromString(@"MTLRenderPipelineDescriptor") alloc] init];

				d.vertexFunction = vf;
				d.fragmentFunction = ff;
				d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
				n10e_step(4);
				ps = [dev newRenderPipelineStateWithDescriptor:d error:&err];
				if (ps == nil) {
					n10g_say(conn, "N676C2 pipe fail: %.80s", [[err localizedDescription] UTF8String] ?: "-");
				}
				[d release];
			}
			if (ps != nil) {
				static const float pos[12] = { -0.5f, -0.5f, 0, 1, 0.5f, -0.5f, 0, 1, 0.0f, 0.5f, 0, 1 };
				static const float col[12] = { 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1 };
				const uint32_t want = 0xffbf4040u;      /* zyx * 0.5 + 0.25 of red: (64, 64, 191, 255) */
				id<MTLBuffer> vb = [dev newBufferWithBytes:pos length:sizeof(pos) options:0];
				id<MTLBuffer> cbuf = [dev newBufferWithBytes:col length:sizeof(col) options:0];
				uint32_t covered = 0, other = 0;

				n10e_step(5);
				j0 = c_done_jobs(conn);
				cb = [q commandBuffer];
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:c_pass(tex, 0.0, 0.0, 1.0)];
				[enc setRenderPipelineState:ps];
				[enc setVertexBuffer:vb offset:0 atIndex:0];
				[enc setVertexBuffer:cbuf offset:0 atIndex:1];
				[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				[enc endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				memset(px, 0, sizeof(px));
				[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
				for (uint32_t i = 0; i < 4096u; i++) {
					if (c_near(px[i], want)) {
						covered++;
					} else if (!c_near(px[i], C_BACK)) {
						other++;
					}
				}
				/* rows from the top: (32,32) and (20,44) are inside the triangle, (20,20) is not */
				n10g_say(conn, "N676C2 ok=%u st=%u in=%08x low=%08x out=%08x cov=%u other=%u jobs=%u ms=%u",
				    c_near(px[32 * 64 + 32], want) && c_near(px[44 * 64 + 20], want) && c_near(px[20 * 64 + 20], C_BACK) && other == 0 &&
				    covered >= 480u && covered <= 544u ? 1u : 0u,
				    (uint32_t)[cb status], px[32 * 64 + 32], px[44 * 64 + 20], px[20 * 64 + 20], covered, other, c_done_jobs(conn) - j0,
				    (uint32_t)(n10t_now_ms() - t0));
				[vb release];
				[cbuf release];
				[(id)ps release];
			}
			[vf release];
			[ff release];
			[lib release];
			dispatch_release(data);
		}
		n10e_step(6);
		[tex release];
		[q release];
		[dev release];
	}
	if (conn != 0) {
		n10t_close(conn);
	}
	return 0;
}
