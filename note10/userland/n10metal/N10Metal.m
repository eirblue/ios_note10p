// v669 (GPU design 27.4 / 28.2): the device. It registers with Metal (the two device protocols, featureProfile, maxBufferLength) and keeps one
// connection to the accelerator service.
#import "N10Metal.h"
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int n10_bb;
static uint32_t n10_swconn;
static uint64_t n10_sw_start, n10_sw_since;     // ms; since != 0 while a command buffer runs
static uint32_t n10_sw_slow, n10_sw_imports, n10_sw_fault, n10_sw_runs;
static uint64_t n10_sw_total, n10_sw_first[3];

static uint64_t n10_sw_ms(void)
{
	mach_timebase_info_data_t tb;

	(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000u;
}

// to descriptor 2: the kernel takes lines that begin with "N6" from backboardd while the switch is on (200 at most)
void n10_sw_note(const char *line)
{
	char b[150];
	const int n = snprintf(b, sizeof(b), "%s\n", line);

	if (n > 0) {
		(void)write(2, b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b) - 1));
	}
}

// selector 13: op 3 = status, 4 = bad; returns the requests
static uint64_t n10_sw_op(uint64_t op, uint64_t arg)
{
	const uint64_t in[2] = { op, arg };
	uint64_t out[7] = { 0 };

	(void)n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 7);
	return out[6];
}

void n10_sw_bad(uint32_t reason)
{
	char b[64];

	if (!n10_bb) {
		return;
	}
	(void)snprintf(b, sizeof(b), "N681B bad=%u", reason);
	n10_sw_note(b);
	(void)n10_sw_op(4u, reason);
}

// bad(4): a command buffer that runs for more than 2 s
static void *n10_sw_watch(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(200000);
		const uint64_t since = __atomic_load_n(&n10_sw_since, __ATOMIC_ACQUIRE);

		if (since != 0 && n10_sw_ms() - since > 2000u) {
			n10_sw_bad(4u);
			return NULL;
		}
	}
}

void n10_sw_init(uint32_t conn)
{
	pthread_t t;

	n10_bb = 1;
	n10_swconn = conn;
	n10_sw_start = n10_sw_ms();
	n10_sw_fault = (n10_sw_op(3u, 0) & 4u) != 0;          // S25: a fault is wanted
	if (pthread_create(&t, NULL, n10_sw_watch, NULL) != 0) {
		n10_sw_bad(8u);
		return;
	}
	(void)pthread_detach(t);
	n10_sw_note("N681B init");
}

void n10_sw_run_begin(void)
{
	if (!n10_bb) {
		return;
	}
	if (n10_sw_fault != 0 && n10_sw_ms() - n10_sw_start >= 8000u) {
		void (*fault)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "n10g_test_fault");
		void *lib = fault == NULL ? dlopen(N10MESA_PATH, RTLD_NOW) : NULL;

		fault = fault == NULL && lib != NULL ? (void (*)(void))dlsym(lib, "n10g_test_fault") : fault;
		n10_sw_fault = 0;
		n10_sw_note(fault != NULL ? "N681B fault wanted" : "N681B fault hook missing");
		if (fault != NULL) {
			fault();
		}
	}
	__atomic_store_n(&n10_sw_since, n10_sw_ms(), __ATOMIC_RELEASE);
}

// bad(2): a command buffer with an error; bad(3): three in a row over 100 ms, or one over 1 s (not in the first 5 s)
void n10_sw_run_end(int failed)
{
	if (!n10_bb) {
		return;
	}
	const uint64_t now = n10_sw_ms(), since = __atomic_exchange_n(&n10_sw_since, 0, __ATOMIC_ACQ_REL);
	const uint64_t ms = since != 0 ? now - since : 0;

	const uint32_t run = __atomic_add_fetch(&n10_sw_runs, 1u, __ATOMIC_RELAXED);

	n10_sw_total += ms;
	if (run <= 3u) {
		n10_sw_first[run - 1u] = ms;
	}
	if (run == 3u || run % 200u == 0u) {
		char b[128];

		(void)snprintf(b, sizeof(b), "N681B t n=%u ms=%llu first=%llu/%llu/%llu", run, n10_sw_total / run, n10_sw_first[0], n10_sw_first[1],
		    n10_sw_first[2]);
		n10_sw_note(b);
	}
	if (failed) {
		n10_sw_bad(2u);
	} else if (now - n10_sw_start >= 5000u) {
		n10_sw_slow = ms > 100u ? n10_sw_slow + 1u : 0u;
		if (ms > 1000u || n10_sw_slow >= 3u) {
			n10_sw_bad(3u);
		}
	}
}

// the surfaces the display path asks for (first 8)
void n10_sw_surface(uint32_t format, uint32_t width, uint32_t height, uint32_t row)
{
	static uint32_t told;
	char b[96];

	if (n10_bb && __atomic_add_fetch(&told, 1u, __ATOMIC_RELAXED) <= 8u) {
		(void)snprintf(b, sizeof(b), "N681B surface f=%u %ux%u row=%u", format, width, height, row);
		n10_sw_note(b);
	}
}

// a texture over a surface was refused; a surface of the display's size: bad(5)
void n10_sw_refused(uint32_t format, uint32_t width, uint32_t height, uint32_t row, uint32_t planes)
{
	char b[128];

	if (!n10_bb) {
		return;
	}
	if (__atomic_add_fetch(&n10_sw_imports, 1u, __ATOMIC_RELAXED) <= 16u) {
		(void)snprintf(b, sizeof(b), "N681B import refused f=%u %ux%u row=%u planes=%u", format, width, height, row, planes);
		n10_sw_note(b);
	}
	if (width == 1125u && height == 2436u) {
		n10_sw_bad(5u);
	}
}

extern kern_return_t IOObjectRetain(mach_port_t object);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *id);

void n10_add_protocol(Class cls, const char *name)
{
	Protocol *p = objc_getProtocol(name);

	if (p != NULL) {
		(void)class_addProtocol(cls, p);
	}
}

@implementation N10MTLDevice
+ (void)load
{
	n10_add_protocol(self, "MTLDevice");
	n10_add_protocol(self, "MTLDeviceSPI");
}

- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	const char *n = protocol != nil ? protocol_getName(protocol) : "";

	if (strcmp(n, "MTLDevice") == 0 || strcmp(n, "MTLDeviceSPI") == 0) {
		return YES;
	}
	return [super conformsToProtocol:protocol];
}

// the base initWithAcceleratorPort: is an unrecognized-selector stub: [super init] is the real base initializer
- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
	uint64_t in = N10_PARAM_ABI, abi = 0;

	self = [super init];
	if (self == nil) {
		return nil;
	}
	(void)IOObjectRetain(port);
	_n10port = port;
	if (n10m_open(port, &_n10conn) != 0) {
		[self release];
		return nil;
	}
	if (n10m_call(_n10conn, N10_SEL_PARAM, &in, 1, &abi, 1) != 0 || abi != N10_GPU_ABI_VERSION) {
		[self release];
		return nil;
	}
	(void)IORegistryEntryGetRegistryEntryID(port, &_n10rid);
	if (strcmp(getprogname(), "backboardd") == 0) {     // v681: Mesa's driver at once; without it the switch stops
		n10_sw_init(_n10conn);
		if (![N10MTLDevice n10Gallium]) {
			n10_sw_bad(7u);
			[self release];
			return nil;
		}
	}
	return self;
}

- (void)dealloc
{
	if (_n10conn != 0) {
		n10m_close(_n10conn);
	}
	if (_n10port != 0) {
		(void)IOObjectRelease(_n10port);
	}
	[super dealloc];
}

- (uint32_t)n10Conn { return _n10conn; }
- (void)n10Account:(int64_t)delta { (void)__atomic_add_fetch(&_n10bytes, (uint64_t)delta, __ATOMIC_RELAXED); }

// base methods whose default is useless
- (NSString *)name { return @"N10 Mali-G76"; }
- (mach_port_t)acceleratorPort { return _n10port; }
- (id)newCommandQueueWithDescriptor:(id)descriptor { return [[N10MTLCommandQueue alloc] initWithDevice:self descriptor:descriptor]; }

// MTLDevice
- (NSUInteger)currentAllocatedSize { return (NSUInteger)__atomic_load_n(&_n10bytes, __ATOMIC_RELAXED); }
- (BOOL)hasUnifiedMemory { return YES; }
- (N10Pair)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return (N10Pair){ (length + 4095u) & ~(NSUInteger)4095u, 4096u };
}
- (N10Pair)heapTextureSizeAndAlignWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return (N10Pair){ 0u, 4096u };
}
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (NSUInteger)maxBufferLength { return N10_BO_MAX; }
- (NSUInteger)maxThreadgroupMemoryLength { return 0x8000u; }
- (N10Size)maxThreadsPerThreadgroup { return (N10Size){ 1024u, 1024u, 1024u }; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 64u;
}
- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	N10MTLBuffer *b = [[N10MTLBuffer alloc] initWithDevice:self length:length];

	(void)options;
	if (b != nil && bytes != NULL) {
		memcpy([b contents], bytes, length);
	}
	return b;
}
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)deallocator
{
	(void)bytes; (void)length; (void)options; (void)deallocator;
	return nil;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return [[N10MTLBuffer alloc] initWithDevice:self length:length];
}
- (id)newDepthStencilStateWithDescriptor:(id)d { (void)d; return nil; }
- (id)newFence { return nil; }
- (id)newHeapWithDescriptor:(id)d { (void)d; return nil; }
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCommandCount:(NSUInteger)n options:(NSUInteger)o { (void)d; (void)n; (void)o; return nil; }
- (id)newSamplerStateWithDescriptor:(id)d { (void)d; return nil; }
- (id)newTextureWithDescriptor:(id)descriptor { return [[N10MTLTexture alloc] initWithDevice:self descriptor:descriptor]; }
- (id)newTextureWithDescriptor:(id)d iosurface:(struct __IOSurface *)s plane:(NSUInteger)p	// v679: with the gallium driver only
{
	return n10_gallium ? [[N10MTLTexture alloc] initWithDevice:self descriptor:d surface:s plane:p] : nil;
}
- (NSUInteger)recommendedMaxWorkingSetSize { return N10_CLIENT_MAX; }
- (uint64_t)registryID { return _n10rid; }
- (N10Size)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return (N10Size){ 0u, 0u, 0u };
}
- (N10Size)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples sparsePageSize:(NSInteger)page
{
	(void)type; (void)format; (void)samples; (void)page;
	return (N10Size){ 0u, 0u, 0u };
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1u; }

// v674 (GPU design 43.5): no pipeline libraries; the base method reads targetDeviceInfo (0 here) and faults in QuartzCore
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	(void)path;
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"N10Metal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey : @"N10 Mali-G76 has no pipeline libraries" }];
	}
	return nil;
}

// MTLDeviceSPI
- (NSUInteger)dedicatedMemorySize { return 0u; }
- (NSUInteger)doubleFPConfig { return 0u; }
- (NSUInteger)featureProfile { return 1u; }             // 27.5: the smallest profile with eight colour attachments (a placeholder)
- (NSUInteger)halfFPConfig { return 0u; }
- (BOOL)metalAssertionsEnabled { return _n10assert; }
- (id)newBufferWithIOSurface:(struct __IOSurface *)s { (void)s; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCount:(NSUInteger)n options:(NSUInteger)o { (void)d; (void)n; (void)o; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (void)setMetalAssertionsEnabled:(BOOL)on { _n10assert = on; }
- (NSUInteger)sharedMemorySize { return N10_CLIENT_MAX; }
- (NSUInteger)singleFPConfig { return 0x54u; }
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1u; }
@end
