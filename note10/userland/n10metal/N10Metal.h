// v669 (GPU design 28.2): the classes of the N10Metal bundle. Built without ARC. The _MTL base classes are in Metal.framework and have no public
// header: each is declared here with the methods that are sent to super, and no base ivar is touched.
#ifndef N10METAL_H
#define N10METAL_H

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <math.h>
#include <objc/runtime.h>
#include <stdint.h>

#include "n10_gpu_abi.h"
#include "n10_gpu_job.h"
#include "n10_gpu_frag.h"
#include "n10g.h"
void n10_damage(const uint32_t *scissor);          // v725: x, y, w, h of one draw on a screen-size target, NULL = all of it
#include "n10_back.h"

struct __IOSurface;

// N10Transport.c (the host test replaces that file)
int n10m_open(mach_port_t service, uint32_t *conn);
void n10m_close(uint32_t conn);
int n10m_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout);
void n10m_log(uint32_t conn, uint32_t sel, const char *text, size_t len);           // v695: a struct-in call
void *n10m_map(uint32_t conn, uint32_t handle, uint64_t bytes);
void n10m_unmap(uint32_t conn, void *p);

typedef struct { NSUInteger a, b; } N10Pair;                                     // MTLSizeAndAlign
typedef struct { NSUInteger w, h, d; } N10Size;                                  // MTLSize
typedef struct { NSUInteger x, y, z; } N10Origin;                                // MTLOrigin
typedef struct { NSUInteger x, y, z, w, h, d; } N10Region;                       // MTLRegion
typedef struct { double r, g, b, a; } N10Color;                                  // MTLClearColor
typedef struct { double x, y, w, h, znear, zfar; } N10Viewport;                  // MTLViewport
typedef struct { NSUInteger x, y, w, h; } N10Scissor;                            // MTLScissorRect

// n10mesa.dylib's functions (n10g.h), filled by +[N10MTLDevice n10Gallium]
struct n10_gallium_api {
	void *(*buffer)(size_t bytes, void **contents);
	void *(*texture)(uint32_t format, uint32_t width, uint32_t height, uint32_t levels);
	int (*write)(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *data, size_t row);
	int (*read)(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *data, size_t row);
	void *(*sampler)(const struct n10g_sampler_desc *d);
	void *(*pipeline)(const struct n10g_pipeline_desc *d, char *why, size_t cap);
	void (*release)(void *object);
	int (*pass)(struct n10g_pass *p);
	void *(*surface)(uint32_t id, uint32_t format, uint32_t width, uint32_t height);      // v679
	void *(*view)(void *texture, uint32_t format);                                        // v684
	int (*mipmaps)(void *texture);                                                        // v685
	int (*copy)(void *source, uint32_t slevel, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, void *target, uint32_t dlevel,
	    uint32_t dx, uint32_t dy);
	int (*connect)(uint32_t connection);
	void (*times)(uint64_t out[2]);
	void *(*texture3)(uint32_t format, uint32_t width, uint32_t height, uint32_t depth);        // v689 (gpu-port 97.3)
	int (*write3)(void *texture, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth, const void *data, size_t row,
	    size_t image);
	void (*slow)(uint64_t out[7]);                                                        // v689 (97.1)
	void (*kinds)(uint64_t out[9]);                                                       // v738 (gpu-port 278.5 items 8, 9)
	void (*surface_memory)(void *texture, void *base, size_t alloc);                      // v739 (gpu-port 279.8 item 3)
	uint32_t (*front)(void);                                                              // v740 (gpu-port 280.6 item 4)
	void (*counts)(uint64_t out[N10G_COUNTS]);                                            // v691 (105.6)
	void (*begin)(void);                                                                  // v692 (109.3)
	int (*end)(void);                                                                     // v695: -1 = a job failed
	int (*end_later)(uint64_t *from, uint64_t *mark, uint32_t *job);                      // v702 (L3, C52)
	int (*wait_job)(uint32_t job, uint32_t ms);
	int (*finish)(uint64_t from, uint64_t mark);
	uint32_t (*l3)(void);	// v703: the kernel takes queued display copies
	void (*drain)(void);                                                                  // v695 (gpu-port 119.3)
	void (*wait_buffers)(const void *a, const void *b);                                   // v729
	uint32_t (*refusal)(void);                                                            // v695 (gpu-port 119.1)
	void (*locked)(void *texture);                                                         // v693 (114.3)
	void (*stats)(uint32_t *buffers, uint64_t *bytes);
};
extern struct n10_gallium_api n10_lib;

// one buffer object of a connection, mapped
typedef struct { uint32_t handle; uint64_t va; void *map; uint64_t bytes; } N10BO;
BOOL n10_bo_new(uint32_t conn, uint64_t bytes, N10BO *bo);
void n10_bo_free(uint32_t conn, N10BO *bo);

void n10_add_protocol(Class cls, const char *name);

@interface _MTLDevice : NSObject
@end
@interface _MTLCommandQueue : NSObject
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (void)commandBufferDidComplete:(id)buffer startTime:(uint64_t)start completionTime:(uint64_t)end error:(id)error;
@end
@interface _MTLCommandBuffer : NSObject
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)debug;
- (void)didScheduleWithStartTime:(uint64_t)start endTime:(uint64_t)end error:(id)error;
@end
@interface _MTLResource : NSObject
@end

@interface N10MTLDevice : _MTLDevice {
	mach_port_t _n10port;
	uint32_t _n10conn;
	uint64_t _n10rid;
	uint64_t _n10bytes;
	BOOL _n10assert;
}
- (uint32_t)n10Conn;
- (void)n10Account:(int64_t)delta;
@end

@interface N10MTLCommandQueue : _MTLCommandQueue {
	id _n10dev;
	NSUInteger _n10prio, _n10back;		// v684: what getGPUPriority and getBackgroundGPUPriority return
	dispatch_queue_t _n10l3q;		// v702 (L3): completions, in order
	dispatch_semaphore_t _n10l3s;		// at most one picture in work and one waiting
	uint32_t _n10l3on, _n10l3n, _n10l3pend, _n10l3off;	// v703: blocks not yet run; L3 ended here
}
- (id)device;
@end

#define N10_OPS_MAX 4096u
typedef struct { uint32_t clear, slot, color; uint64_t address; id texture; } N10Op;

@interface N10MTLCommandBuffer : _MTLCommandBuffer {
	id _n10dev;
	N10Op *_n10op;				// grows
	uint32_t _n10ops, _n10room;
	BOOL _n10drop;				// an op could not be added: the buffer fails
	NSUInteger _n10protect;			// v684: protectionOptions
}
- (BOOL)n10Add:(const N10Op *)op;
- (id)device;
- (BOOL)n10AddJob:(uint64_t)address slot:(uint32_t)slot;
- (BOOL)n10AddClear:(id)texture color:(uint32_t)color;
- (NSError *)n10Run;
@end

@interface N10MTLCommandBuffer (N10Display)
- (uint32_t)n10DisplayTarget;		// v732: N10MTLGallium.m
@end
int n10_async_promise(uint32_t surface);	// v732 (N10Metal.m): 1 = the kernel took the promise, the buffer may run on the queue
void n10_async_kept(void);			// the oldest promise is kept

@interface N10MTLRenderEncoder : NSObject {
	N10MTLCommandBuffer *_n10cb;
	id _n10tex;
	NSUInteger _n10load;
	uint32_t _n10color;
	N10Color _n10clear;
	id _n10state;				// v676: the pass state of N10MTLGallium.m (gallium only)
	id _n10more[2];				// v682 (gpu-port 71.2): colour attachments 1 and 2 (gallium only)
	NSUInteger _n10moreload[2];
	N10Color _n10moreclear[2];
	uint32_t _n10level[3];			// v685 (gpu-port 83.2): the level drawn into, by attachment
	BOOL _n10refuse;			// a slice or a resolve texture: the pass is not run
}
- (instancetype)initWithCommandBuffer:(N10MTLCommandBuffer *)buffer descriptor:(id)descriptor;
- (void)endEncoding;
@end

// v685 (gpu-port 83.3): mip levels and copies; each call is an operation of the command buffer, run in order with the passes
@interface N10MTLBlitEncoder : NSObject {
	N10MTLCommandBuffer *_n10cb;
	NSUInteger _n10protect;
}
- (instancetype)initWithCommandBuffer:(N10MTLCommandBuffer *)buffer;
@end
uint32_t n10_blit_op(id blit, uint64_t run);	// N10_ST_DONE, else the command buffer fails

@interface N10MTLBuffer : _MTLResource {
	id _n10dev;
	N10BO _n10bo;				// with gallium only map (the contents) and bytes are used
	NSUInteger _n10len;
	void *_n10g;				// the library's object (gallium only)
}
- (void *)n10Object;
- (instancetype)initWithDevice:(id)device length:(NSUInteger)length;
- (NSUInteger)length;
- (void *)contents;
- (uint64_t)gpuAddress;
@end

@interface N10MTLTexture : _MTLResource {
	id _n10dev;
	N10BO _n10bo;
	NSUInteger _n10w, _n10h, _n10stride, _n10usage, _n10format;
	void *_n10g;				// the library's object (gallium only)
	IOSurfaceRef _n10surf;			// v679: the texture is over this surface (retained)
	id _n10parent;				// v684: a view keeps the texture it is of
	NSUInteger _n10levels;			// v685: mip levels
	BOOL _n10type1;				// v687: a 1D texture (inside: 2D of one row)
	NSUInteger _n10d;			// v689 (gpu-port 97.3): a 3D texture's depth, else 0
	BOOL _n10copy;				// v688 (93.2): a surface that cannot be a direct image: a library texture, filled before a pass
	NSUInteger _n10plane;
	uint64_t _n10copied;			// the command buffer run it was filled for
	BOOL _n10listed;			// v692: counted in the "N692B mem" list
	BOOL _n10back;				// v723 (gpu-port 246.1): the copy is drawn into and read back
	BOOL _n10yuv, _n10rgb;			// v698 (gpu-port 134.1): a format 500 copy; no fragment buffer 3: converted to RGB
	uint64_t _n10seed;			// v698: IOSurfaceGetSeed + 1 of the converted picture, 0 = none
}
- (void *)n10Object;
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor surface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (uint64_t)n10Address;
- (BOOL)n10IsCopy;
- (BOOL)n10IsBack;
- (void)n10CopyBack;
- (NSUInteger)pixelFormat;
- (NSUInteger)textureType;
- (BOOL)n10IsYuv;
- (void)n10Rgb:(BOOL)rgb;				// v698: how the next n10CopyIn converts a format 500 picture
- (void)n10CopyIn:(uint64_t)run;		// v688: no-op unless n10IsCopy; once per run
- (IOSurfaceRef)iosurface;		// v692: the seed is read in N10MTLGallium.m
- (NSUInteger)n10Stride;
- (NSUInteger)width;
- (NSUInteger)height;
- (void *)n10Map;
@end

// v676 (GPU design 50): Mesa's gallium driver (n10mesa.dylib) instead of our own clear job and, with it, render pipelines and draws.
// Off until +[N10MTLDevice n10Gallium] is called (the test tool); nothing else changes without it.
#define N10MESA_PATH "/System/Library/Extensions/N10Metal.bundle/n10mesa.dylib"
extern BOOL n10_gallium;
uint32_t n10_gallium_op(const N10Op *op, uint64_t *r, uint64_t run);
extern uint64_t n10_cop_us, n10_cop_bytes;	// v688: copies of surfaces that are not direct images, since the last "N681B t" line

@interface N10MTLDevice (N10GalliumOn)
+ (BOOL)n10Gallium;
@end

// v681 (GPU design 67.3): the driver inside backboardd. Every failure ends in n10_sw_bad: the kernel stops the switch and kills the
// process, and its successor draws in software.
extern int n10_bb;                                              // 1 = this process is backboardd
uint32_t n10_live_period(void);                                 // v693 (114.3): the running LIVE period, 0 = none
void n10_sw_init(uint32_t conn);
void n10_sw_bad(uint32_t reason);
void n10_sw_later(uint32_t reason);		// v689 (gpu-port 97.2): a refused item is counted; no stop, in shadow and in live
uint32_t n10_connection(void);		// v685 (83.1): the process's one connection, 0 = none yet
void n10_sw_note(const char *line);
void n10_sw_gap(uint64_t t0);     // v737: before n10_sw_run_begin; t0 = mach time the buffer was submitted
void n10_sw_run_begin(void);
void n10_sw_run_end(int failed);
// v692 (gpu-port 109.1 item 5): the live textures of the library by size, format and use; the 8 largest groups as "N692B mem" lines (12 at most)
void n10_mem_texture(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint64_t bytes, int delta);
void n10_mem_list(void);
void n10_mem_step(void);
void n10_sw_refused(uint32_t stage, uint32_t format, uint32_t width, uint32_t height, uint32_t row, uint32_t planes, uint32_t usage,
    uint32_t type, uint32_t levels, uint32_t sid);
void n10_sw_surface(uint32_t format, uint32_t width, uint32_t height, uint32_t row);
// v684 (gpu-port 79.2): a stage reached (once each), a refused texture without a surface, a draw that a stand-in took
enum { N10_STAGE_QUEUE, N10_STAGE_PASS, N10_STAGE_COMMIT };
void n10_sw_stage(uint32_t stage);
void n10_sw_tex_refused(unsigned long format, unsigned long width, unsigned long height, unsigned long mips, unsigned long type,
    unsigned long usage);
void n10_missed_draw(void);
extern uint32_t n10_blits;				// blit encoders asked for

#endif
