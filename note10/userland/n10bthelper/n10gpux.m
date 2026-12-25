// v669 (GPU design 28.3 and 28.6): the evidence of every ladder child, and ladder X (Metal objects through the public API).
// Built without ARC into n10bthelper. The helper does not link Metal: classes come from NSClassFromString, functions from dlsym, and only the
// SDK's types are used.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "n10_gpu_abi.h"
#include "n10_gpu_job.h"
#include "n10gputest.h"

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);

/* ---- evidence ---------------------------------------------------------------------------------------------------------------------------- */
#define E_KEEP  216u            /* two "N668E err" lines of 108 bytes */
static volatile sig_atomic_t e_step = 1;
static int e_rd = -1;
static char e_kept[E_KEEP], e_part[256];
static size_t e_nkept, e_npart;
static uint8_t e_stack[0x10000] __attribute__((aligned(16)));

static void
keep(const char *t, size_t n)
{
	if (n > E_KEEP) {
		t += n - E_KEEP;
		n = E_KEEP;
	}
	if (e_nkept + n > E_KEEP) {
		size_t drop = e_nkept + n - E_KEEP;

		memmove(e_kept, e_kept + drop, e_nkept - drop);
		e_nkept -= drop;
	}
	memcpy(e_kept + e_nkept, t, n);
	e_nkept += n;
}

/* a whole line of descriptor 2: our own lines are dropped (the kernel has copied them), the rest is kept */
static void
take_line(void)
{
	if (e_npart != 0 && !(e_npart >= 4u && memcmp(e_part, "N668", 4) == 0)) {
		keep(e_part, e_npart);
		keep(" ", 1);
	}
	e_npart = 0;
}

void
n10e_drain(void)
{
	char b[128];
	ssize_t n;

	if (e_rd < 0) {
		return;
	}
	while ((n = read(e_rd, b, sizeof(b))) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			if (b[i] == '\n') {
				take_line();
			} else {
				if (e_npart == sizeof(e_part)) {
					take_line();
				}
				e_part[e_npart++] = b[i];
			}
		}
	}
}

/* one line to descriptor 2 only, at most 119 bytes, printable */
static void
e_out(const char *fmt, ...)
{
	char b[N10_LOG_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b) - 1u, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(b) - 2) {
		n = (int)sizeof(b) - 2;
	}
	for (int i = 0; i < n; i++) {
		if (b[i] < 0x20 || b[i] > 0x7e) {
			b[i] = ' ';
		}
	}
	b[n] = '\n';
	n10e_drain();
	(void)write(2, b, (size_t)n + 1u);
}

void
n10e_err(void)
{
	n10e_drain();
	take_line();
	for (size_t at = 0; at < e_nkept; at += 108u) {
		e_out("N668E err %.*s", (int)(e_nkept - at < 108u ? e_nkept - at : 108u), e_kept + at);
	}
	e_nkept = 0;
}

void
n10e_step(uint32_t s)
{
	n10e_drain();
	e_step = (sig_atomic_t)s;
}

/* "image+offset" (the image name cut to 16 characters), raw hex without an image */
static void
where(uintptr_t pc, char *out, size_t n)
{
	Dl_info i;

	if (pc != 0 && dladdr((const void *)pc, &i) != 0 && i.dli_fname != NULL) {
		const char *s = i.dli_fname, *c;

		for (c = s; *c != 0; c++) {
			if (*c == '/') {
				s = c + 1;
			}
		}
		(void)snprintf(out, n, "%.16s+%lx", s, (unsigned long)(pc - (uintptr_t)i.dli_fbase));
	} else {
		(void)snprintf(out, n, "%lx", (unsigned long)pc);
	}
}

static void
bt_lines(const uintptr_t *a, uint32_t n)
{
	for (uint32_t at = 0; at < n; at += 4u) {
		char w[4][28] = { "", "", "", "" };

		for (uint32_t i = 0; i < 4u && at + i < n; i++) {
			where(a[at + i], w[i], sizeof(w[i]));
		}
		e_out("N668E bt %s %s %s %s", w[0], w[1], w[2], w[3]);
	}
}

static void
on_signal(int sig, siginfo_t *info, void *context)
{
	const ucontext_t *uc = (const ucontext_t *)context;
	uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
	uintptr_t lr = (uintptr_t)arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
	uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
	uintptr_t a[8];
	uint32_t n = 0;
	char p[28], l[28];

	where(pc, p, sizeof(p));
	where(lr, l, sizeof(l));
	e_out("N668E sig=%d s=%u fa=%llx pc=%s lr=%s", sig, (uint32_t)e_step, (unsigned long long)(uintptr_t)info->si_addr, p, l);
	while (n < 8u && fp != 0 && (fp & 7u) == 0) {
		uintptr_t next = ((const uintptr_t *)fp)[0], ret = ((const uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		a[n++] = ret;
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	bt_lines(a, n);
	n10e_err();
	_exit(64 + (int)e_step);
}

static void
on_exception(NSException *e)
{
	NSArray *r = [e callStackReturnAddresses];
	uintptr_t a[8];
	uint32_t n = 0;

	e_out("N668E ex s=%u %s: %s", (uint32_t)e_step, [[e name] UTF8String], [[e reason] UTF8String]);
	while (n < 8u && n < [r count]) {
		a[n] = (uintptr_t)[[r objectAtIndex:n] unsignedLongLongValue];
		n++;
	}
	bt_lines(a, n);
	n10e_err();
	_exit(64 + (int)e_step);
}

void
n10e_start(int pipe_fd2)
{
	static const int sigs[7] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT, SIGTERM };
	stack_t st;
	struct sigaction sa;
	int p[2];

	memset(&st, 0, sizeof(st));
	st.ss_sp = e_stack;
	st.ss_size = sizeof(e_stack);
	(void)sigaltstack(&st, NULL);
	if (pipe_fd2 != 0 && pipe(p) == 0) {
		(void)fcntl(p[0], F_SETFL, O_NONBLOCK);
		(void)fcntl(p[1], F_SETFL, O_NONBLOCK);
		if (dup2(p[1], 2) == 2) {
			e_rd = p[0];
		}
		if (p[1] != 2) {
			(void)close(p[1]);
		}
		NSSetUncaughtExceptionHandler(&on_exception);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_signal;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	for (int i = 0; i < 7; i++) {
		(void)sigaction(sigs[i], &sa, NULL);
	}
}

/* E4: Metal's failure reports, two per child */
void
n10e_metal(void *metal)
{
	static int armed, said;
	void (*set)(void (^)(uint64_t, const char *, uint64_t, NSString *));

	if (metal == NULL || armed != 0) {
		return;
	}
	set = (void (*)(void (^)(uint64_t, const char *, uint64_t, NSString *)))dlsym(metal, "MTLSetReportFailureBlock");
	if (set == NULL) {
		return;
	}
	armed = 1;
	set(^(uint64_t type, const char *function, uint64_t line, NSString *message) {
		if (said++ < 2) {
			e_out("N668E rf t=%llu %s:%llu %s", (unsigned long long)type, function != NULL ? function : "?", (unsigned long long)line,
			    message != nil ? [message UTF8String] : "");
		}
	});
}

/* ---- ladder X (28.6) --------------------------------------------------------------------------------------------------------------------- */
#define N10_BUNDLE      "/System/Library/Extensions/N10Metal.bundle"

@interface NSObject (N10X)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (BOOL)n10AddJob:(uint64_t)address slot:(uint32_t)slot;
- (NSData *)bitcodeData;
@end

static uint32_t x_ran, x_order[8];

static void
on_done(id<MTLCommandBuffer> cb, uint32_t tag)
{
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		uint32_t at = __atomic_fetch_add(&x_ran, 1u, __ATOMIC_SEQ_CST);

		(void)done;
		if (at < 8u) {
			x_order[at] = tag;
		}
	}];
}

/* the handler may run a moment after the wait returns */
static void
await_ran(uint32_t want)
{
	for (int i = 0; i < 1000 && __atomic_load_n(&x_ran, __ATOMIC_SEQ_CST) < want; i++) {
		(void)usleep(1000);
	}
}

static int
done_ok(id<MTLCommandBuffer> cb)
{
	return cb != nil && [cb status] == MTLCommandBufferStatusCompleted && [cb error] == nil;
}

/* one buffer alone: status 4, no error, its handler once */
static int
x_one(id<MTLCommandBuffer> cb)
{
	__atomic_store_n(&x_ran, 0u, __ATOMIC_SEQ_CST);
	on_done(cb, 0);
	[cb commit];
	[cb waitUntilCompleted];
	await_ran(1);
	return done_ok(cb) && __atomic_load_n(&x_ran, __ATOMIC_SEQ_CST) == 1u;
}

/* (c): eight committed in a row, then waited for in order; how many ended well with their handler in commit order */
static uint32_t
x_eight(id<MTLCommandQueue> q)
{
	id<MTLCommandBuffer> cb[8];
	uint32_t good = 0;

	__atomic_store_n(&x_ran, 0u, __ATOMIC_SEQ_CST);
	for (uint32_t i = 0; i < 8u; i++) {
		cb[i] = [q commandBuffer];
		on_done(cb[i], i + 1u);
		[cb[i] commit];
	}
	for (uint32_t i = 0; i < 8u; i++) {
		[cb[i] waitUntilCompleted];
	}
	await_ran(8);
	for (uint32_t i = 0; i < 8u; i++) {
		good += done_ok(cb[i]) && x_order[i] == i + 1u ? 1u : 0u;
	}
	return good;
}

/* a write-value job in buffer a on slot 1; returns the buffer's status */
static uint32_t
x_job(id<MTLCommandQueue> q, id<MTLBuffer> a, uint64_t target, uint64_t value, id<MTLCommandBuffer> *out)
{
	id<MTLCommandBuffer> cb = [q commandBuffer];

	n10_job_write((uint32_t *)[a contents], 1u, 0u, target, 7u /* 64 bit immediate */, value);
	if (cb == nil || ![(NSObject *)cb n10AddJob:[a gpuAddress] slot:1u]) {
		return 0u;
	}
	[cb commit];
	[cb waitUntilCompleted];
	*out = cb;
	return (uint32_t)[cb status];
}

int
n10gpu_x(uint32_t start, uint32_t last, uint32_t how)
{
	uint32_t pass = 0, fail = 0, d = 0, qok = 0, cbn = 0, bufok = 0, wv[3] = { 0, 0, 0 }, conn;
	int clr = -1;
	uint32_t fns = 0, fn = 0, ty[3] = { 0, 0, 0 }, bcn = 0, par = 0, md[3] = { 0, 0, 0 };
	size_t bcb = 0;
	uint64_t t0 = n10t_now_ms();
	id<MTLDevice> dev = nil;
	id<MTLCommandQueue> q = nil;
	id<MTLTexture> tex = nil;
	void *metal;

#define X(bit, ok) do { if ((bit) + 1u >= start && (bit) + 1u <= last) { if (ok) { pass |= 1u << (bit); } else { fail |= 1u << (bit); n10e_err(); } } } while (0)
#define WANT(s) ((s) >= start && (s) <= last)
	n10e_start(1);
	conn = n10t_open();
	n10e_step(1);                           /* X1 and X2 run in every child */
	@autoreleasepool {
		metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		(void)dlopen(N10_BUNDLE "/N10Metal", RTLD_NOW);
		n10e_metal(metal);
		if (how == 1u && metal != NULL) {
			id<MTLDevice> (*create)(void) = (id<MTLDevice> (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice");

			dev = create != NULL ? create() : nil;
			d = dev != nil ? 1u : 0u;
		}
		if (dev == nil) {
			Class cls = NSClassFromString(@"N10MTLDevice");
			mach_port_t s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE));

			if (cls != Nil && s != 0) {
				dev = (id<MTLDevice>)[[cls alloc] initWithAcceleratorPort:s];
				d = dev != nil ? 2u : 0u;
			}
			if (s != 0) {
				(void)IOObjectRelease(s);
			}
		}
		X(0u, dev != nil && [dev registryID] != 0 && [dev maxBufferLength] == 0x1000000u && [dev hasUnifiedMemory] && [dev currentAllocatedSize] == 0);
	}
	n10e_step(2);
	@autoreleasepool {
		q = [dev newCommandQueue];
		[q setLabel:@"n10"];
		qok = q != nil && strcmp(object_getClassName(q), "N10MTLCommandQueue") == 0 && [q device] == dev && [[q label] isEqualToString:@"n10"];
		X(1u, qok);
	}
	if (WANT(3u)) {
		n10e_step(3);
		@autoreleasepool {
			cbn += x_one([q commandBuffer]) ? 1u : 0u;
			cbn += x_one([q commandBufferWithUnretainedReferences]) ? 1u : 0u;
			cbn += x_eight(q);
			X(2u, cbn == 10u);
		}
	}
	if (WANT(4u)) {
		n10e_step(4);
		@autoreleasepool {
			static uint8_t bytes[4096];
			id<MTLBuffer> b = [dev newBufferWithLength:65536 options:0], c;
			volatile uint32_t *w;

			for (uint32_t i = 0; i < 4096u; i++) {
				bytes[i] = (uint8_t)(i * 7u + 3u);
			}
			c = [dev newBufferWithBytes:bytes length:sizeof(bytes) options:0];
			w = (volatile uint32_t *)[b contents];
			bufok = b != nil && c != nil && [b length] == 65536u && w != NULL && [b gpuAddress] != 0 && ([b gpuAddress] & 0xfffu) == 0;
			if (bufok) {
				for (uint32_t i = 0; i < 16384u; i++) {
					w[i] = i ^ 0xa5a50000u;
				}
				for (uint32_t i = 0; i < 16384u; i++) {
					bufok &= w[i] == (i ^ 0xa5a50000u);
				}
				bufok &= memcmp([c contents], bytes, sizeof(bytes)) == 0 && [dev currentAllocatedSize] == 69632u;
			}
			[b release];
			[c release];
			bufok &= [dev currentAllocatedSize] == 0;
			X(3u, bufok);
		}
	}
	if (WANT(5u)) {
		n10e_step(5);
		@autoreleasepool {
			id<MTLBuffer> a = [dev newBufferWithLength:4096 options:0], b = [dev newBufferWithLength:4096 options:0];
			id<MTLCommandBuffer> cb = nil;
			int ok = a != nil && b != nil;

			if (ok) {
				volatile uint64_t *v = (volatile uint64_t *)[b contents];

				*v = 0;
				wv[0] = x_job(q, a, [b gpuAddress], 0x1122334455667788ull, &cb);
				ok = wv[0] == MTLCommandBufferStatusCompleted && *v == 0x1122334455667788ull;
				wv[1] = x_job(q, a, 0xF0000000ull, 1u, &cb);
				ok &= wv[1] == MTLCommandBufferStatusError && [[[[cb error] userInfo] objectForKey:@"N10Status"] unsignedIntValue] == N10_ST_MMU_FAULT &&
				    [[[[cb error] userInfo] objectForKey:@"N10Address"] unsignedLongLongValue] == 0xF0000000ull;
				wv[2] = x_job(q, a, [b gpuAddress], 0x8877665544332211ull, &cb);
				ok &= wv[2] == MTLCommandBufferStatusCompleted && *v == 0x8877665544332211ull;
			}
			[a release];
			[b release];
			X(4u, ok);
		}
	}
	if (WANT(6u)) {
		n10e_step(6);
		@autoreleasepool {
			static uint32_t px[4096];
			MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];
			MTLRenderPassDescriptor *pd = [NSClassFromString(@"MTLRenderPassDescriptor") renderPassDescriptor];
			id<MTLCommandBuffer> cb = nil;
			int ok = 0;

			[td setTextureType:MTLTextureType2D];
			[td setPixelFormat:MTLPixelFormatRGBA8Unorm];
			[td setWidth:64];
			[td setHeight:64];
			[td setStorageMode:MTLStorageModeShared];
			[td setUsage:MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
			tex = [dev newTextureWithDescriptor:td];
			[td release];
			if (tex != nil) {
				id<MTLRenderCommandEncoder> enc;

				for (uint32_t i = 0; i < 4096u; i++) {
					px[i] = 0x5a5a5a5au;
				}
				[tex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:256];
				pd.colorAttachments[0].texture = tex;
				pd.colorAttachments[0].loadAction = MTLLoadActionClear;
				pd.colorAttachments[0].storeAction = MTLStoreActionStore;
				pd.colorAttachments[0].clearColor = MTLClearColorMake(0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 1.0);
				cb = [q commandBuffer];
				enc = [cb renderCommandEncoderWithDescriptor:pd];
				[enc endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				memset(px, 0, sizeof(px));
				[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
				clr = 0;
				for (uint32_t i = 0; i < 4096u; i++) {
					clr += px[i] == 0xff332211u ? 1 : 0;
				}
				ok = [cb status] == MTLCommandBufferStatusCompleted && clr == 4096;
			}
			X(5u, ok);
		}
	}
	if (WANT(7u)) {                         /* v670 (31.7): function objects, their bitcode, LLVM */
		n10e_step(7);
		@autoreleasepool {
			NSError *err = nil;
			id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/default.metallib"]
			    error:&err];
			NSArray *names = [lib functionNames];
			int told = 0;

			fns = (uint32_t)[names count];
			for (NSString *name in names) {
				@autoreleasepool {
					id<MTLFunction> f = [lib newFunctionWithName:name];
					NSData *bc = f != nil ? [(NSObject *)f bitcodeData] : nil;
					uint32_t one[3] = { 0, 0, 0 };
					int parsed = 0;

					if (f != nil) {
						uint32_t t = (uint32_t)[f functionType];

						if (fn == 0) {
							char b[N10_LOG_MAX];
							int len = snprintf(b, sizeof(b), "N668X cls %.40s %.40s", object_getClassName(lib), object_getClassName(f));

							(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)(len < (int)sizeof(b) - 1 ? len : (int)sizeof(b) - 1));
						}
						fn++;
						if (t >= 1u && t <= 3u) {
							ty[t - 1u]++;
						}
					}
					if (bc != nil && [bc length] != 0) {
						bcn++;
						bcb += [bc length];
						parsed = n10gpu_bitcode([bc bytes], [bc length], one) == 0;
					}
					if (parsed) {
						par++;
						for (int i = 0; i < 3; i++) {
							md[i] += one[i] != 0 ? 1u : 0u;
						}
					} else if (told == 0) {
						char b[N10_LOG_MAX];
						int len = snprintf(b, sizeof(b), "N668X bad %.90s", [name UTF8String]);

						told = 1;
						(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)(len < (int)sizeof(b) - 1 ? len : (int)sizeof(b) - 1));
					}
					[f release];
				}
			}
			[lib release];
			X(6u, fns == 141u && fn == 141u && ty[0] == 39u && ty[1] == 95u && ty[2] == 7u && bcn == 141u && par == 141u);
		}
	}
	if (start >= 7u) {
		n10g_say(conn, "N668X x=%x/%x from=%u d=%u fn=%u/%u ty=%u/%u/%u bc=%u par=%u md=%u/%u/%u kb=%u ms=%u", pass, fail, start, d, fn, fns, ty[0],
		    ty[1], ty[2], bcn, par, md[0], md[1], md[2], (uint32_t)(bcb / 1024u), (uint32_t)(n10t_now_ms() - t0));
	} else {
		n10g_say(conn, "N668X x=%x/%x from=%u d=%u q=%u cb=%u/%u buf=%u wv=%u/%u/%u clr=%d ms=%u", pass, fail, start, d, qok, cbn, 10u, bufok, wv[0], wv[1],
	    wv[2], clr, (uint32_t)(n10t_now_ms() - t0));
	}
	n10e_step(15);                          /* teardown: the result is out */
	@autoreleasepool {
		[tex release];
		[q release];
		[dev release];
	}
	if (conn != 0) {
		n10t_close(conn);
	}
#undef X
#undef WANT
	return 0;
}
