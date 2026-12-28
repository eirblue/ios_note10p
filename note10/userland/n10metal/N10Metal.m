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
uint32_t n10_blits;
uint64_t n10_cop_us, n10_cop_bytes;
static uint64_t n10_later;                      // v685: (ms of the first refused item) << 8 | its reason
#define N10_SW_WINDOW 200u
static uint64_t n10_t_us, n10_t_lib[2], n10_t_sum[3];      // v685 (84.2): this command buffer's start and library times; pass, sync, CPU sums
static uint32_t n10_t_each[N10_SW_WINDOW], n10_t_n;

// v685 (gpu-port 83.1): one connection per process, never closed: the kernel admits one in backboardd, and Mesa's driver uses it too
static pthread_mutex_t n10_conn_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t n10_conn;

uint32_t n10_connection(void)
{
	return __atomic_load_n(&n10_conn, __ATOMIC_ACQUIRE);
}

static uint64_t n10_sw_us(void)
{
	mach_timebase_info_data_t tb;

	(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000u;
}

static uint64_t n10_sw_ms(void)
{
	return n10_sw_us() / 1000u;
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

// selector 13: op 3 = status, 4 = bad, 7 = one refused surface (v688); returns the requests
static uint64_t n10_sw_op(uint64_t op, uint64_t arg)
{
	const uint64_t in[2] = { op, arg };
	uint64_t out[9] = { 0 };

	(void)n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 9);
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

// 3 = live
static uint64_t n10_sw_state(void)
{
	const uint64_t in[2] = { 3u, 0u };
	uint64_t out[9] = { 0 };

	return n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 9) == 0 ? out[0] : 0u;
}

/*
 * v685 (gpu-port 83.4): reasons 1 (pipeline refused), 10 (texture refused) and 11 (blit refused). In shadow the run goes on for 15 s and
 * lists what else is refused, then the switch stops with the first reason; live stops at once.
 */
void n10_sw_later(uint32_t reason)
{
	uint64_t none = 0;

	if (!n10_bb) {
		return;
	}
	if (n10_sw_state() == 3u) {
		n10_sw_bad(reason);
		return;
	}
	(void)__atomic_compare_exchange_n(&n10_later, &none, n10_sw_ms() << 8 | (reason & 0xffu), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

// bad(4): a command buffer that runs for more than 2 s; v685: the end of the 15 s after a refused item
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
		const uint64_t later = __atomic_load_n(&n10_later, __ATOMIC_ACQUIRE);

		if (later != 0 && n10_sw_ms() - (later >> 8) >= 15000u) {
			n10_sw_bad((uint32_t)(later & 0xffu));
			return NULL;
		}
	}
}

void n10_sw_stage(uint32_t stage)
{
	static const char *const names[] = { "N681B ctx queue", "N681B first pass", "N681B first commit" };
	static uint32_t told;

	if (n10_bb && stage < 3u && (__atomic_fetch_or(&told, 1u << stage, __ATOMIC_RELAXED) & 1u << stage) == 0) {
		n10_sw_note(names[stage]);
	}
}

void n10_sw_tex_refused(unsigned long format, unsigned long width, unsigned long height, unsigned long mips, unsigned long type,
    unsigned long usage)
{
	static uint32_t told;
	char b[128];

	if (n10_bb && __atomic_add_fetch(&told, 1u, __ATOMIC_RELAXED) <= 16u) {
		(void)snprintf(b, sizeof(b), "N681B tex refused f=%lu %lux%lu mips=%lu type=%lu use=%lu", format, width, height, mips, type, usage);
		n10_sw_note(b);
	}
	n10_sw_later(10u);
}

/*
 * v684 (gpu-port 79.2 item 1): stand-ins in backboardd only. A method that a class of the bundle does not have answers 0 or nil instead of
 * ending the process; each pair of class and selector is printed once. A new one while live stops the switch.
 */
#define N10_MISS_MAX 40u
static pthread_mutex_t n10_miss_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { Class cls; SEL sel; } n10_miss[N10_MISS_MAX];
static uint32_t n10_misses;

// NSObject's answer, else the selector's description in a protocol named MTL..., else "Q@:"
static id n10_miss_signature(id self, SEL cmd, SEL sel)
{
	IMP own = class_getMethodImplementation([NSObject class], cmd);
	NSMethodSignature *sig = ((NSMethodSignature *(*)(id, SEL, SEL))own)(self, cmd, sel);
	unsigned int count = 0;

	if (sig != nil) {
		return sig;
	}
	Protocol *__unsafe_unretained *protocols = objc_copyProtocolList(&count);
	const char *types = NULL;

	for (int required = 1; required >= 0 && types == NULL; required--) {
		for (unsigned int i = 0; i < count && types == NULL; i++) {
			if (strncmp(protocol_getName(protocols[i]), "MTL", 3) == 0) {
				types = protocol_getMethodDescription(protocols[i], sel, (BOOL)required, YES).types;
			}
		}
	}
	free(protocols);
	return [NSMethodSignature signatureWithObjCTypes:types != NULL ? types : "Q@:"];
}

static void n10_miss_forward(id self, SEL cmd, NSInvocation *inv)
{
	static const struct { const char *name; char c; } k[] = { { "N10MTLDevice", 'D' }, { "N10MTLCommandQueue", 'Q' },
		{ "N10MTLCommandBuffer", 'C' }, { "N10MTLRenderEncoder", 'E' }, { "N10MTLBuffer", 'B' }, { "N10MTLTexture", 'T' },
		{ "N10MTLSampler", 'S' }, { "N10MTLPipeline", 'P' }, { "N10MTLBlitEncoder", 'L' } };
	const Class cls = object_getClass(self);
	const SEL sel = [inv selector];
	const char *name = sel_getName(sel);
	const NSUInteger len = [[inv methodSignature] methodReturnLength];
	char letter = '?', line[128];
	uint32_t i;
	int fresh = 0;

	(void)cmd;
	if (len != 0 && len <= 256u) {
		uint8_t zero[256] = { 0 };

		[inv setReturnValue:zero];
	}
	if (strncmp(name, "draw", 4) == 0) {
		n10_missed_draw();
	}
	(void)pthread_mutex_lock(&n10_miss_lock);
	for (i = 0; i < n10_misses && (n10_miss[i].cls != cls || n10_miss[i].sel != sel); i++) {
	}
	if (i == n10_misses && i < N10_MISS_MAX) {
		n10_miss[i].cls = cls;
		n10_miss[i].sel = sel;
		n10_misses++;
		fresh = 1;
	}
	(void)pthread_mutex_unlock(&n10_miss_lock);
	if (!fresh) {
		return;
	}
	for (i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
		if (strcmp(class_getName(cls), k[i].name) == 0) {
			letter = k[i].c;
		}
	}
	(void)snprintf(line, sizeof(line), "N681B miss %c %.90s", letter, name);
	n10_sw_note(line);

	if (n10_sw_state() == 3u /* live */) {
		n10_sw_bad(9u);
	}
}

static void n10_stand_ins(void)
{
	static const char *const names[] = { "N10MTLDevice", "N10MTLCommandQueue", "N10MTLCommandBuffer", "N10MTLRenderEncoder",
		"N10MTLBuffer", "N10MTLTexture", "N10MTLSampler", "N10MTLPipeline", "N10MTLBlitEncoder" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Class c = objc_getClass(names[i]);

		if (c != Nil) {
			(void)class_addMethod(c, @selector(methodSignatureForSelector:), (IMP)n10_miss_signature, "@@::");
			(void)class_addMethod(c, @selector(forwardInvocation:), (IMP)n10_miss_forward, "v@:@");
		}
	}
}

// v684 (79.2 item 2): an uncaught exception says its name, its reason and where, then goes to the handler that was there
static NSUncaughtExceptionHandler *n10_ex_next;

static void n10_ex(NSException *e)
{
	const void *(*range)(size_t *) = (const void *(*)(size_t *))dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
	size_t size = 0, at = 0;
	const uintptr_t base = range != NULL ? (uintptr_t)range(&size) : 0;
	NSArray *stack = [e callStackReturnAddresses];
	char b[150];

	(void)snprintf(b, sizeof(b), "N681B ex %.40s %.90s", [[e name] UTF8String] ?: "-", [[e reason] UTF8String] ?: "-");
	for (char *p = b; *p != '\0'; p++) {
		if (*p < 0x20 || *p > 0x7e) {
			*p = ' ';
		}
	}
	n10_sw_note(b);
	at = (size_t)snprintf(b, sizeof(b), "N681B ex at");
	for (NSUInteger i = 0; i < [stack count] && i < 8u; i++) {
		const uintptr_t pc = (uintptr_t)[[stack objectAtIndex:i] unsignedLongLongValue];

		at += (size_t)snprintf(b + at, sizeof(b) - at, " %llx", base != 0 && pc >= base && pc - base < size ? (unsigned long long)(pc - base) : 0ull);
	}
	n10_sw_note(b);
	if (n10_ex_next != NULL) {
		n10_ex_next(e);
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
	n10_stand_ins();                                      // v684: before the driver loads
	n10_ex_next = NSGetUncaughtExceptionHandler();
	NSSetUncaughtExceptionHandler(n10_ex);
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
	if (n10_lib.times != NULL) {
		n10_lib.times(n10_t_lib);
	}
	n10_t_us = n10_sw_us();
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
	// v685 (84.2 item 4): the pass, cache sync and CPU parts of each command buffer, in us; one queue at a time is assumed, this is a measure only
	const uint64_t us = n10_sw_us() - n10_t_us;
	uint64_t lib[2] = { n10_t_lib[0], n10_t_lib[1] };

	if (n10_lib.times != NULL) {
		n10_lib.times(lib);
	}
	const uint64_t pass = (lib[0] - n10_t_lib[0]) / 1000u, sync = (lib[1] - n10_t_lib[1]) / 1000u;

	n10_t_sum[0] += pass;
	n10_t_sum[1] += sync;
	n10_t_sum[2] += us > pass + sync ? us - pass - sync : 0u;
	n10_t_each[n10_t_n++ % N10_SW_WINDOW] = us > 0xffffffffu ? 0xffffffffu : (uint32_t)us;
	if (run == 3u || run % 200u == 0u) {
		const uint32_t n = n10_t_n < N10_SW_WINDOW ? n10_t_n : N10_SW_WINDOW;
		uint32_t sorted[N10_SW_WINDOW];
		char b[149];

		for (uint32_t i = 0; i < n; i++) {
			uint32_t j = i, v = n10_t_each[i];

			for (; j > 0 && sorted[j - 1u] > v; j--) {
				sorted[j] = sorted[j - 1u];
			}
			sorted[j] = v;
		}
		(void)snprintf(b, sizeof(b), "N681B t n=%u ms=%llu first=%llu/%llu/%llu blit=%u pass=%llu sync=%llu cpu=%llu p90=%u max=%u cop=%llu/%llu",
		    run, n10_sw_total / run, n10_sw_first[0], n10_sw_first[1], n10_sw_first[2], __atomic_load_n(&n10_blits, __ATOMIC_RELAXED),
		    n10_t_sum[0] / n10_t_n, n10_t_sum[1] / n10_t_n, n10_t_sum[2] / n10_t_n, sorted[(n * 9u - 1u) / 10u], sorted[n - 1u],
		    __atomic_exchange_n(&n10_cop_us, 0u, __ATOMIC_RELAXED), __atomic_exchange_n(&n10_cop_bytes, 0u, __ATOMIC_RELAXED) >> 10);
		n10_sw_note(b);
		n10_t_sum[0] = n10_t_sum[1] = n10_t_sum[2] = 0;
		n10_t_n = 0;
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

/*
 * a texture over a surface was refused. v688 (93.3): counted by the kernel for the helper. LIVE: a surface of the display's size stops at once
 * (bad(5)), a smaller one is only listed. SHADOW: nothing is on the glass, so every size is listed for 15 s and then the switch stops with bad(5).
 */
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
	(void)n10_sw_op(7u, 0u);
	if (n10_sw_state() != 3u) {
		n10_sw_later(5u);
	} else if (width == 1125u && height == 2436u) {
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
	(void)pthread_mutex_lock(&n10_conn_lock);              // v685 (83.1): every device of the process takes the same one
	if (n10_conn == 0) {
		uint32_t c = 0;

		if (n10m_open(port, &c) == 0) {
			__atomic_store_n(&n10_conn, c, __ATOMIC_RELEASE);
		}
	}
	_n10conn = n10_conn;
	(void)pthread_mutex_unlock(&n10_conn_lock);
	if (_n10conn == 0) {
		[self release];
		return nil;
	}
	if (n10m_call(_n10conn, N10_SEL_PARAM, &in, 1, &abi, 1) != 0 || abi != N10_GPU_ABI_VERSION) {
		[self release];
		return nil;
	}
	(void)IORegistryEntryGetRegistryEntryID(port, &_n10rid);
	if (n10_gallium) {                                  // v685: the library was loaded before this device
		(void)n10_lib.connect(_n10conn);
	}
	if (strcmp(getprogname(), "backboardd") == 0) {     // v681: Mesa's driver at once; without it the switch stops
		if (!n10_bb) {
			n10_sw_init(_n10conn);
		}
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
- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	n10_sw_stage(N10_STAGE_QUEUE);
	return [[N10MTLCommandQueue alloc] initWithDevice:self descriptor:descriptor];
}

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
// v684 (gpu-port 78.3): special paths of the display code; it goes on without them
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(id)d deallocator:(id)deallocator
{
	(void)bytes; (void)length; (void)d; (void)deallocator;
	return nil;
}
- (id)newResourceGroupFromResources:(id const *)resources count:(NSUInteger)n { (void)resources; (void)n; return nil; }
- (id)newTextureLayoutWithDescriptor:(id)d isHeapOrBufferBacked:(BOOL)backed { (void)d; (void)backed; return nil; }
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
