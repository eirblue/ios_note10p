// v669 (GPU design 28.2): the classes of the N10Metal bundle. Built without ARC. The _MTL base classes are in Metal.framework and have no public
// header: each is declared here with the methods that are sent to super, and no base ivar is touched.
#ifndef N10METAL_H
#define N10METAL_H

#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <math.h>
#include <objc/runtime.h>
#include <stdint.h>

#include "n10_gpu_abi.h"
#include "n10_gpu_job.h"
#include "n10_gpu_frag.h"

struct __IOSurface;

// N10Transport.c (the host test replaces that file)
int n10m_open(mach_port_t service, uint32_t *conn);
void n10m_close(uint32_t conn);
int n10m_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout);
void *n10m_map(uint32_t conn, uint32_t handle, uint64_t bytes);
void n10m_unmap(uint32_t conn, void *p);

typedef struct { NSUInteger a, b; } N10Pair;                                     // MTLSizeAndAlign
typedef struct { NSUInteger w, h, d; } N10Size;                                  // MTLSize
typedef struct { NSUInteger x, y, z, w, h, d; } N10Region;                       // MTLRegion
typedef struct { double r, g, b, a; } N10Color;                                  // MTLClearColor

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
}
- (id)device;
@end

#define N10_OPS 8u
typedef struct { uint32_t clear, slot, color; uint64_t address; id texture; } N10Op;

@interface N10MTLCommandBuffer : _MTLCommandBuffer {
	id _n10dev;
	N10Op _n10op[N10_OPS];
	uint32_t _n10ops;
}
- (id)device;
- (BOOL)n10AddJob:(uint64_t)address slot:(uint32_t)slot;
- (BOOL)n10AddClear:(id)texture color:(uint32_t)color;
- (NSError *)n10Run;
@end

@interface N10MTLRenderEncoder : NSObject {
	N10MTLCommandBuffer *_n10cb;
	id _n10tex;
	NSUInteger _n10load;
	uint32_t _n10color;
	id _n10state;				// v676: the pass state of N10MTLGallium.m (gallium only)
	uint32_t _n10draws;
}
- (instancetype)initWithCommandBuffer:(N10MTLCommandBuffer *)buffer descriptor:(id)descriptor;
- (void)endEncoding;
@end

@interface N10MTLBuffer : _MTLResource {
	id _n10dev;
	N10BO _n10bo;
	NSUInteger _n10len;
}
- (instancetype)initWithDevice:(id)device length:(NSUInteger)length;
- (NSUInteger)length;
- (void *)contents;
- (uint64_t)gpuAddress;
@end

@interface N10MTLTexture : _MTLResource {
	id _n10dev;
	N10BO _n10bo;
	NSUInteger _n10w, _n10h, _n10stride, _n10usage;
}
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (uint64_t)n10Address;
- (NSUInteger)n10Stride;
- (NSUInteger)width;
- (NSUInteger)height;
- (void *)n10Map;
@end

// v676 (GPU design 50): Mesa's gallium driver (n10mesa.dylib) instead of our own clear job and, with it, render pipelines and draws.
// Off until +[N10MTLDevice n10Gallium] is called (the test tool); nothing else changes without it.
extern BOOL n10_gallium;
uint32_t n10_gallium_op(const N10Op *op, uint64_t *r);

#endif
