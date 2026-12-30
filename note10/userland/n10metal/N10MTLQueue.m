// v669 (GPU design 28.2): command queue, command buffer and a render encoder that can only clear. The base classes run the machinery; the queue's
// submitCommandBuffers:count: is the driver's hook.
#import "N10Metal.h"
#include <mach/mach_time.h>

@interface N10RPAttachment : NSObject
- (id)texture;
- (NSUInteger)loadAction;
- (N10Color)clearColor;
- (NSUInteger)level;
- (NSUInteger)slice;
- (id)resolveTexture;
@end
@interface N10RPArray : NSObject
- (N10RPAttachment *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface N10RPDesc : NSObject
- (N10RPArray *)colorAttachments;
@end

@implementation N10MTLCommandQueue
+ (void)load
{
	n10_add_protocol(self, "MTLCommandQueue");
}

- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor
{
	self = [super initWithDevice:device descriptor:descriptor];
	if (self != nil) {
		_n10dev = device;
	}
	return self;
}

- (id)device { return _n10dev; }

/*
 * v684 (gpu-port 79.1 item 1): what QuartzCore asks of a queue it made itself. The completion queue is the base class's variable, which its
 * dealloc releases; Apple's subclass stores it there the same way. Priorities have no effect here.
 */
- (void)setCompletionQueue:(id)queue
{
	Ivar v = class_getInstanceVariable(object_getClass(self), "_completionQueueDispatch");

	if (v == NULL || queue == nil) {
		return;
	}
	id *at = (id *)(void *)((char *)(void *)self + ivar_getOffset(v));
	id old = *at;

	*at = [queue retain];
	[old release];
}
- (BOOL)setGPUPriority:(NSUInteger)priority { _n10prio = priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset { (void)offset; _n10prio = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { _n10back = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset { (void)offset; _n10back = priority; return YES; }
- (NSUInteger)getGPUPriority { return _n10prio; }
- (NSUInteger)getBackgroundGPUPriority { return _n10back; }

- (id)commandBuffer
{
	return [[[N10MTLCommandBuffer alloc] initWithQueue:self retainedReferences:YES synchronousDebugMode:NO] autorelease];
}

- (id)commandBufferWithUnretainedReferences
{
	return [[[N10MTLCommandBuffer alloc] initWithQueue:self retainedReferences:NO synchronousDebugMode:NO] autorelease];
}

/*
 * v702 (gpu-port 144.3 item 2 / 155.1, userland part): with L3 on the commit returns when the jobs are queued and the completion handlers run
 * when the last job has ended, in order, from _n10l3q; at most one command buffer in work and one waiting. A command buffer that drew into a
 * surface still ends before "scheduled" (the swap copies at once: the present thread is not built). A failed job, or 100 ms without an end,
 * turns L3 off for this queue. Off by default: only the C52 test turns it on; backboardd never does.
 */
static char n10_l3_key;		// v703: marks the completion queue
static __thread unsigned n10_in_handler;	// v704: this thread runs completion handlers, whatever queue it is on

- (void)n10L3Queue
{
	if (_n10l3q == NULL) {
		_n10l3q = dispatch_queue_create("n10.l3", NULL);
		_n10l3s = dispatch_semaphore_create(2);
		if (_n10l3q != NULL) {
			dispatch_queue_set_specific(_n10l3q, &n10_l3_key, self, NULL);
		}
	}
}

- (void)n10SetL3:(BOOL)on
{
	if (on) {
		__atomic_store_n(&_n10l3off, 0u, __ATOMIC_RELEASE);
		[self n10L3Queue];
	}
	__atomic_store_n(&_n10l3on, on && n10_gallium && _n10l3q != NULL && _n10l3s != NULL ? 1u : 0u, __ATOMIC_RELEASE);
}

- (uint32_t)n10L3Count { return _n10l3n; }
- (uint32_t)n10L3On { return __atomic_load_n(&_n10l3on, __ATOMIC_ACQUIRE); }
// v708 (gpu-port 185.1 item 2): contexts made again in this process, for C54's line
- (uint32_t)n10Rebuilds
{
	uint64_t c[N10G_COUNTS] = { 0 };

	if (n10_lib.counts != NULL) {
		n10_lib.counts(c);
	}
	return (uint32_t)c[N10G_REBUILD];
}

- (void)dealloc
{
	if (_n10l3q != NULL) {
		dispatch_release(_n10l3q);
	}
	if (_n10l3s != NULL) {
		dispatch_release(_n10l3s);
	}
	[super dealloc];
}

// both calls happen once per buffer on every path: without them waitUntilCompleted never returns
- (void)submitCommandBuffers:(id const *)list count:(NSUInteger)n
{
	n10_sw_stage(N10_STAGE_COMMIT);
	for (NSUInteger i = 0; i < n; i++) {
		@autoreleasepool {
			N10MTLCommandBuffer *b = list[i];
			uint64_t t0 = mach_absolute_time();
			NSError *error;
			// v703 (160.2): the test's switch, or the kernel takes queued display copies ("gpu l3 on")
			if (n10_gallium && __atomic_load_n(&_n10l3off, __ATOMIC_ACQUIRE) == 0u && n10_lib.l3() != 0u) {
				[self n10L3Queue];
			}
			// a commit from a completion handler on the completion queue must not wait for that queue (v702 F3)
			// v704: the system's class may pass the commit on to another queue; the thread tells, the queue need not
			const BOOL inside = _n10l3q != NULL && (n10_in_handler != 0u || dispatch_get_specific(&n10_l3_key) == (void *)self);
			const BOOL l3 = !inside && _n10l3q != NULL && __atomic_load_n(&_n10l3off, __ATOMIC_ACQUIRE) == 0u &&
			    (__atomic_load_n(&_n10l3on, __ATOMIC_ACQUIRE) != 0u || (n10_gallium && n10_lib.l3() != 0u));
			BOOL bad = NO;

			if (l3) {
				dispatch_semaphore_wait(_n10l3s, DISPATCH_TIME_FOREVER);
			}
			n10_sw_run_begin();
			if (n10_gallium) {
				n10_lib.begin();        // v692 (gpu-port 109.3): one cache sync after the whole buffer
			}
			error = [b n10Run];
			if (l3) {
				uint64_t from = 0, mark = 0;
				uint32_t job = 0;
				const int left = n10_lib.end_later(&from, &mark, &job);

				if (left == 1 && error == nil) {
					n10_sw_run_end(NO);
					[b didScheduleWithStartTime:t0 endTime:t0 error:nil];
					_n10l3n++;
					(void)__atomic_add_fetch(&_n10l3pend, 1u, __ATOMIC_ACQ_REL);
					dispatch_async(_n10l3q, ^{
						@autoreleasepool {
							if (n10_lib.wait_job(job, 500u) != 0) {
								__atomic_store_n(&_n10l3off, 1u, __ATOMIC_RELEASE);
								__atomic_store_n(&_n10l3on, 0u, __ATOMIC_RELEASE);
								(void)n10_lib.wait_job(job, 2000u);
							}
							NSError *e = nil;

							if (n10_lib.finish(from, mark) != 0) {
								__atomic_store_n(&_n10l3off, 1u, __ATOMIC_RELEASE);
								__atomic_store_n(&_n10l3on, 0u, __ATOMIC_RELEASE);
								e = [NSError errorWithDomain:@"MTLCommandBufferErrorDomain" code:1 userInfo:nil];
							}
							n10_in_handler++;
							[self commandBufferDidComplete:b startTime:t0 completionTime:mach_absolute_time() error:e];
							n10_in_handler--;
						}
						(void)__atomic_sub_fetch(&_n10l3pend, 1u, __ATOMIC_ACQ_REL);
						dispatch_semaphore_signal(_n10l3s);
					});
					continue;
				}
				bad = left == 1 ? n10_lib.finish(from, mark) != 0 : left != 0;
			} else if (n10_gallium) {
				bad = n10_lib.end() != 0;
			}
			if (bad && error == nil) {        // v695 (gpu-port 119.3): a queued job failed
				error = [NSError errorWithDomain:@"MTLCommandBufferErrorDomain" code:1 userInfo:nil];
			}
			if (_n10l3q != NULL && !inside) {
				dispatch_sync(_n10l3q, ^{});        // v702: the handlers of the buffers left before run first
			}
			n10_sw_run_end(error != nil);
			// v681 (design 66.2): "scheduled" only after the GPU is done: the swap copies the surface at once
			[b didScheduleWithStartTime:t0 endTime:t0 error:nil];
			if (inside && __atomic_load_n(&_n10l3pend, __ATOMIC_ACQUIRE) > 1u) {   // v703: after the buffers left before
				dispatch_async(_n10l3q, ^{
					@autoreleasepool {
						n10_in_handler++;
						[self commandBufferDidComplete:b startTime:t0 completionTime:mach_absolute_time() error:error];
						n10_in_handler--;
					}
				});
			} else {
				n10_in_handler++;
				[self commandBufferDidComplete:b startTime:t0 completionTime:mach_absolute_time() error:error];
				n10_in_handler--;
			}
			if (l3) {
				dispatch_semaphore_signal(_n10l3s);
			}
		}
	}
}
@end

@implementation N10MTLCommandBuffer
+ (void)load
{
	n10_add_protocol(self, "MTLCommandBuffer");
}

- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)debug
{
	self = [super initWithQueue:queue retainedReferences:retained synchronousDebugMode:debug];
	if (self != nil) {
		_n10dev = [(N10MTLCommandQueue *)queue device];
	}
	return self;
}

- (id)device { return _n10dev; }

- (BOOL)n10Add:(const N10Op *)op
{
	if (_n10ops == _n10room) {
		const uint32_t room = _n10room != 0u ? _n10room * 2u : 8u;
		N10Op *grown = room <= N10_OPS_MAX ? realloc(_n10op, room * sizeof(*grown)) : NULL;

		if (grown == NULL) {
			_n10drop = YES;
			return NO;
		}
		_n10op = grown;
		_n10room = room;
	}
	_n10op[_n10ops++] = *op;
	return YES;
}

- (BOOL)n10AddJob:(uint64_t)address slot:(uint32_t)slot
{
	const N10Op op = { 0u, slot, 0u, address, nil };

	return [self n10Add:&op];
}

- (BOOL)n10AddClear:(id)texture color:(uint32_t)color
{
	const N10Op op = { 1u, 0u, color, 0u, texture };

	if (![self n10Add:&op]) {
		return NO;
	}
	[texture retain];
	return YES;
}

- (void)setProtectionOptions:(NSUInteger)options { _n10protect = options; }
- (NSUInteger)protectionOptions { return _n10protect; }

// v685 (gpu-port 83.3): with Mesa's driver only
- (id)blitCommandEncoder
{
	(void)__atomic_add_fetch(&n10_blits, 1u, __ATOMIC_RELAXED);
	return n10_gallium ? [[[N10MTLBlitEncoder alloc] initWithCommandBuffer:self] autorelease] : nil;
}

- (id)renderCommandEncoderWithDescriptor:(id)descriptor
{
	n10_sw_stage(N10_STAGE_PASS);
	return [[[N10MTLRenderEncoder alloc] initWithCommandBuffer:self descriptor:descriptor] autorelease];
}

// the job chain at address on slot; 0 = done, else the status of WAIT (255 = a call failed)
- (uint32_t)n10Submit:(uint64_t)address slot:(uint32_t)slot result:(uint64_t *)r
{
	uint32_t conn = [(N10MTLDevice *)_n10dev n10Conn];
	uint64_t in[2] = { address, slot }, id_ = 0, w[2];

	memset(r, 0, 4u * sizeof(r[0]));
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (n10m_call(conn, N10_SEL_SUBMIT, in, 2, &id_, 1) != 0) {
		return 255u;
	}
	w[0] = id_;
	w[1] = 2000u;
	if (n10m_call(conn, N10_SEL_WAIT, w, 2, r, 4) != 0) {
		return 255u;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return (uint32_t)r[0];
}

- (NSError *)n10Run
{
	if (_n10drop) {
		return [NSError errorWithDomain:@"MTLCommandBufferErrorDomain" code:8 userInfo:nil];
	}
	static uint64_t runs;
	const uint64_t run = __atomic_add_fetch(&runs, 1u, __ATOMIC_RELAXED);      // v688: a copied surface is filled once per command buffer

	for (uint32_t i = 0; i < _n10ops; i++) {
		const N10Op *op = &_n10op[i];
		uint64_t r[4] = { 0, 0, 0, 0 };
		uint32_t st = 255u;

		if (op->clear == 0u) {
			st = [self n10Submit:op->address slot:op->slot result:r];
		} else if (n10_gallium) {
			st = n10_gallium_op(op, r, run);
		} else {
			N10MTLTexture *t = (N10MTLTexture *)op->texture;
			N10MTLBuffer *page = [[N10MTLBuffer alloc] initWithDevice:_n10dev length:4096u];

			if (page != nil) {
				uint64_t job = n10_frag_clear((uint32_t *)[page contents], [page gpuAddress], [t n10Address], (uint32_t)[t n10Stride],
				    (uint32_t)[t width], (uint32_t)[t height], op->color);

				st = [self n10Submit:job slot:0u result:r];
				[page release];
			}
		}
		if (st != N10_ST_DONE) {
			NSDictionary *info = @{ @"N10Status" : @(st), @"N10Code" : @((uint32_t)r[1]), @"N10Address" : @((unsigned long long)(r[2] | r[3] << 32)) };

			return [NSError errorWithDomain:@"MTLCommandBufferErrorDomain" code:1 userInfo:info];
		}
	}
	return nil;
}

- (void)dealloc
{
	for (uint32_t i = 0; i < _n10ops; i++) {
		[_n10op[i].texture release];
	}
	free(_n10op);
	[super dealloc];
}
@end

@interface N10MTLRenderEncoder (N10Gallium)
- (void)n10EndPass;
@end

@implementation N10MTLRenderEncoder
+ (void)load
{
	n10_add_protocol(self, "MTLRenderCommandEncoder");
}

static uint32_t n10_channel(double v)
{
	v = v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v;
	return (uint32_t)lround(v * 255.0);
}

- (instancetype)initWithCommandBuffer:(N10MTLCommandBuffer *)buffer descriptor:(id)descriptor
{
	self = [super init];
	if (self != nil) {
		N10RPAttachment *a = [[(N10RPDesc *)descriptor colorAttachments] objectAtIndexedSubscript:0];
		N10Color c = [a clearColor];

		_n10cb = [buffer retain];
		_n10tex = [[a texture] retain];
		_n10load = [a loadAction];
		_n10clear = c;
		for (uint32_t i = 0; i < 2u && n10_gallium; i++) {      // v682: attachments 1 and 2
			N10RPAttachment *m = [[(N10RPDesc *)descriptor colorAttachments] objectAtIndexedSubscript:i + 1u];

			_n10more[i] = [[m texture] retain];
			_n10moreload[i] = [m loadAction];
			_n10moreclear[i] = [m clearColor];
		}
		for (uint32_t i = 0; i < 3u && n10_gallium; i++) {      // v685 (gpu-port 83.2 item 6): level and slice
			N10RPAttachment *m = [[(N10RPDesc *)descriptor colorAttachments] objectAtIndexedSubscript:i];

			if ([m texture] == nil) {
				continue;
			}
			_n10level[i] = [m level] > 31u ? 31u : (uint32_t)[m level];
			_n10refuse |= [m slice] != 0u || [m resolveTexture] != nil;
		}
		_n10color = n10_channel(c.r) | n10_channel(c.g) << 8 | n10_channel(c.b) << 16 | n10_channel(c.a) << 24;
	}
	return self;
}

- (void)endEncoding
{
	if (n10_gallium) {
		[self n10EndPass];
		return;
	}
	if ([_n10tex isKindOfClass:[N10MTLTexture class]] && _n10load == 2u /* MTLLoadActionClear */) {
		(void)[_n10cb n10AddClear:_n10tex color:_n10color];
	}
}

- (void)dealloc
{
	[_n10state release];
	[_n10tex release];
	[_n10more[0] release];
	[_n10more[1] release];
	[_n10cb release];
	[super dealloc];
}
@end
