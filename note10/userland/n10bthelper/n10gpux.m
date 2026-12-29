// v669 (GPU design 28.3 and 28.6): the evidence of every ladder child, and ladder X (Metal objects through the public API).
// Built without ARC into n10bthelper. The helper does not link Metal: classes come from NSClassFromString, functions from dlsym, and only the
// SDK's types are used.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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

/* ---- v671 (GPU design 34.8), step X8: what CoreAnimation asks of a Metal device. Logging stand-ins on our classes; QuartzCore by run-time lookup. ---- */
#define X8_SENDS        60u             /* result lines for forwarded sends; more are only counted */
#define X8_PAIRS        200u
#define X8_PIPES        16u
#define X8_TEXS         16u

static pthread_mutex_t x8_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t x8_conn, x8_all, x8_distinct, x8_ns, x8_pipes, x8_texs;
static struct { Class cls; SEL sel; } x8_seen[X8_PAIRS];
static Class x8_stub;
static int x8_stubs;           /* v674 (design 43.5): the retry answers object returns with a stub */
static IMP x8_new_texture;
/* v676 / v678 (GPU design 50.3, 54.4): per-pipeline survey, skipped draws, the last command buffer, the 3 s stop */
static void (*x8_survey)(const void *bc, size_t len, const char *name, void (*say)(const char *line));
static uint32_t x8_skip, x8_progress, x8_done;
static id<MTLCommandQueue> x8_queue;
static uint32_t x8_nsurveyed;
static IMP x8_new_pipeline;            /* N10Metal's own newRenderPipelineStateWithDescriptor:error: */
static Class x8_device_class;           /* for +n10Counts: (NULL: N10Metal has no gallium) */
/* v684 (gpu-port 79.3): X10, CARenderer without our queue and without stand-ins; the other parts fail (rc 74) when they needed one */
static int x10_own, x8_hack;
/* v685 (gpu-port 83.5): X11, an image at a third of its size with a trilinear filter; 1 = that frame was right, with a blit encoder asked for */
static int x11_ok;

static uint32_t
x11_blits(void)
{
	const SEL sel = sel_registerName("n10Blits");

	return x8_device_class != Nil && class_getClassMethod(x8_device_class, sel) != NULL ?
	    ((uint32_t (*)(id, SEL))objc_msgSend)((id)x8_device_class, sel) : 0u;
}

/* one line of the result text, written at once */
static void
x8_text(const char *fmt, ...)
{
	char b[N10_LOG_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n <= 0 || x8_conn == 0) {
		return;
	}
	n = n < (int)sizeof(b) - 1 ? n : (int)sizeof(b) - 1;
	for (int i = 0; i < n; i++) {
		if (b[i] < 0x20 || b[i] > 0x7e) {
			b[i] = '?';
		}
	}
	n10t_see(b);
	(void)n10t_call(x8_conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)n);
	(void)__atomic_add_fetch(&x8_progress, 1u, __ATOMIC_RELAXED);
}

/*
 * v680 (design 62.1, review B1): the result text has 64 KiB for every part and the kernel. Lines of detail (what N10Metal, Mesa and the
 * survey say, and one line per attribute, selector or texture) share a budget per child; the verdict lines of X8 / X9 have none.
 */
static size_t x8_detail_left;
static uint32_t x8_frame_no, x8_npx;

static void
x8_line(const char *s)
{
	const size_t n = strlen(s) + 1u;

	(void)__atomic_add_fetch(&x8_progress, 1u, __ATOMIC_RELAXED);      /* a dropped line is still progress */
	if (n > x8_detail_left) {
		return;
	}
	x8_detail_left -= n;
	x8_text("%s", s);
}

static void
x8_detail(const char *fmt, ...)
{
	char b[N10_LOG_MAX];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	x8_line(b);
}

/* v680 (design 62.3): the crc that stands for a function (never its code) */
static uint32_t x8_vcrc, x8_fcrc;
static uint32_t
x8_crc(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;

	while (n-- != 0) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = c >> 1 ^ (0xedb88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}

/* what one function of a pipeline needs from the translator (names, counts, reasons; never its code). Vertex first: the names link. */
static uint32_t
x8_function(id<MTLFunction> f, const char *tag)
{
	if (x8_survey == NULL || f == nil) {
		return 0;
	}
	NSData *bc = [(NSObject *)f respondsToSelector:@selector(bitcodeData)] ? [(NSObject *)f bitcodeData] : nil;

	if ([bc length] != 0) {
		x8_survey([bc bytes], [bc length], tag, x8_line);
	} else {
		x8_text("N678S %.6s no bitcode", tag);
	}
	return x8_crc([bc bytes], [bc length]);
}

/* everything committed to the queue before this is done when it returns */
static void
x8_drain(void)
{
	id<MTLCommandBuffer> cb = [x8_queue commandBuffer];

	[cb commit];
	[cb waitUntilCompleted];
}

/* GPU design 50.5: no line for 3 s ends the step */
static void *
x8_watch(void *arg)
{
	uint32_t seen = 0, still = 0;

	(void)arg;
	while (__atomic_load_n(&x8_done, __ATOMIC_RELAXED) == 0 && still < 30u) {
		n10t_sleep_ms(100);
		uint32_t now = __atomic_load_n(&x8_progress, __ATOMIC_RELAXED);
		still = now == seen ? still + 1u : 0u;
		seen = now;
	}
	if (__atomic_load_n(&x8_done, __ATOMIC_RELAXED) == 0) {
		x8_text("N668X8 stall 3s");
		_exit(81);
	}
	return NULL;
}

static char
x8_letter(const char *cls)
{
	static const struct { const char *name; char c; } k[] = { { "N10MTLDevice", 'D' }, { "N10MTLCommandQueue", 'Q' }, { "N10MTLCommandBuffer", 'C' },
		{ "N10MTLRenderEncoder", 'E' }, { "N10MTLBuffer", 'B' }, { "N10MTLTexture", 'T' }, { "N10XStub", 'S' } };

	for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
		if (strcmp(cls, k[i].name) == 0) {
			return k[i].c;
		}
	}
	return '?';
}

/* NSObject's answer, else the description of the selector in a protocol named MTL..., else "Q@:" (the caller reads 0 or nil) */
static id
x8_signature(id self, SEL cmd, SEL sel)
{
	static Protocol *__unsafe_unretained *protocols;
	static unsigned int nprotocols;
	IMP own = class_getMethodImplementation([NSObject class], cmd);
	NSMethodSignature *sig = ((NSMethodSignature *(*)(id, SEL, SEL))own)(self, cmd, sel);

	if (sig != nil) {
		return sig;
	}
	pthread_mutex_lock(&x8_lock);
	if (protocols == NULL) {
		protocols = objc_copyProtocolList(&nprotocols);
	}
	pthread_mutex_unlock(&x8_lock);
	for (int required = 1; required >= 0; required--) {
		for (unsigned int i = 0; i < nprotocols; i++) {
			struct objc_method_description d;

			if (strncmp(protocol_getName(protocols[i]), "MTL", 3) != 0) {
				continue;
			}
			d = protocol_getMethodDescription(protocols[i], sel, (BOOL)required, YES);
			if (d.types != NULL) {
				return [NSMethodSignature signatureWithObjCTypes:d.types];
			}
		}
	}
	__atomic_fetch_add(&x8_ns, 1u, __ATOMIC_RELAXED);
	return [NSMethodSignature signatureWithObjCTypes:"Q@:"];
}

static void
x8_forward(id self, SEL cmd, NSInvocation *inv)
{
	Class cls = object_getClass(self);
	SEL sel = [inv selector];
	NSUInteger len = [[inv methodSignature] methodReturnLength];
	uint32_t i;

	(void)cmd;
	if (len != 0 && len <= 64u) {
		uint8_t zero[64] = { 0 };

		[inv setReturnValue:zero];
	}
	if (x8_stubs && len == sizeof(id)) {
		const char *t = [[inv methodSignature] methodReturnType];

		while (*t != '\0' && strchr("rnNoORV", *t) != NULL) {
			t++;
		}
		if (*t == '@' && t[1] != '?') {
			id stub = [[x8_stub alloc] init];

			if (strncmp(sel_getName(sel), "new", 3) != 0) {
				[stub autorelease];
			}
			[inv setReturnValue:&stub];
		}
	}
	if (strncmp(sel_getName(sel), "drawPrimitives", 14) == 0 || strncmp(sel_getName(sel), "drawIndexedPrimitives", 21) == 0) {
		(void)__atomic_add_fetch(&x8_skip, 1u, __ATOMIC_RELAXED);
	}
	pthread_mutex_lock(&x8_lock);
	x8_all++;
	for (i = 0; i < x8_distinct && i < X8_PAIRS && (x8_seen[i].cls != cls || x8_seen[i].sel != sel); i++) {
	}
	if (i == x8_distinct && i < X8_PAIRS) {
		x8_seen[i].cls = cls;
		x8_seen[i].sel = sel;
		x8_distinct++;
		if (i < X8_SENDS) {
			x8_detail("N668X8 s%u %c %.90s", i + 1u, x8_letter(class_getName(cls)), sel_getName(sel));
		}
	}
	pthread_mutex_unlock(&x8_lock);
}

static void
x8_pipeline(MTLRenderPipelineDescriptor *d)
{
	pthread_mutex_lock(&x8_lock);
	uint32_t n = ++x8_pipes;
	pthread_mutex_unlock(&x8_lock);
	if (n > X8_PIPES || d == nil) {
		return;
	}
	MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];

	x8_detail("N668X8 p%u v=%.24s f=%.24s fmt=%u bl=%u %u/%u/%u/%u wm=%x d=%u s=%u vd=%u", n, [[d.vertexFunction name] UTF8String] ?: "-",
	    [[d.fragmentFunction name] UTF8String] ?: "-", (unsigned)c.pixelFormat, c.blendingEnabled ? 1u : 0u, (unsigned)c.sourceRGBBlendFactor,
	    (unsigned)c.destinationRGBBlendFactor, (unsigned)c.sourceAlphaBlendFactor, (unsigned)c.destinationAlphaBlendFactor, (unsigned)c.writeMask,
	    (unsigned)d.depthAttachmentPixelFormat, (unsigned)d.rasterSampleCount, d.vertexDescriptor != nil ? 1u : 0u);
	MTLVertexDescriptor *vd = d.vertexDescriptor;

	for (NSUInteger a = 0; vd != nil && a < 31u; a++) {
		MTLVertexAttributeDescriptor *e = vd.attributes[a];

		if (e.format != MTLVertexFormatInvalid) {
			MTLVertexBufferLayoutDescriptor *l = vd.layouts[e.bufferIndex];

			x8_detail("N678X8 p%u a%u fmt=%u off=%u buf=%u stride=%u step=%u", n, (unsigned)a, (unsigned)e.format, (unsigned)e.offset,
			    (unsigned)e.bufferIndex, (unsigned)l.stride, (unsigned)l.stepFunction);
		}
	}
	char tag[8];

	(void)snprintf(tag, sizeof(tag), "p%uv", n);
	x8_vcrc = x8_function(d.vertexFunction, tag);
	(void)snprintf(tag, sizeof(tag), "p%uf", n);
	x8_fcrc = x8_function(d.fragmentFunction, tag);
	x8_nsurveyed++;
}

/* v678: the hooks print their lines and then call the real method; a refused pipeline returns nil and the error */
static id
x8_pipe1(id self, SEL cmd, id desc, NSError **err)
{
	NSError *why = nil;
	id p = nil;

	(void)cmd;
	x8_pipeline(desc);
	if (x8_new_pipeline != NULL) {
		p = ((id (*)(id, SEL, id, NSError **))x8_new_pipeline)(self, sel_registerName("newRenderPipelineStateWithDescriptor:error:"), desc, &why);
	}
	if (p == nil) {
		x8_text("N678X8 refused: %.90s", [[why localizedDescription] UTF8String] ?: "-");
	}
	{
		MTLRenderPipelineColorAttachmentDescriptor *c = ((MTLRenderPipelineDescriptor *)desc).colorAttachments[0];

		/* v680 (design 62.3, PX): one line per pipeline of f1 and X9, and every refused one; told apart by the crcs */
		if (((x8_frame_no == 1u || x8_frame_no == 9u || x8_frame_no == 12u) && x8_npx < 8u) || (p == nil && x8_npx < 10u)) {
			x8_npx++;
			x8_text("N680PX v=%08x f=%08x fmt=%u bl=%u ok=%u %.40s", x8_vcrc, x8_fcrc, (unsigned)c.pixelFormat, c.blendingEnabled ? 1u : 0u,
		    p != nil ? 1u : 0u, p != nil ? "" : [[why localizedDescription] UTF8String] ?: "-");
		}
	}
	if (err != NULL) {
		*err = why;
	}
	return p;
}

static id
x8_pipe2(id self, SEL cmd, id desc, NSUInteger options, id *reflection, NSError **err)
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return x8_pipe1(self, cmd, desc, err);
}

static void
x8_pipe3(id self, SEL cmd, id desc, void (^done)(id, NSError *))
{
	NSError *why = nil;
	id p = x8_pipe1(self, cmd, desc, &why);

	if (done != nil) {
		done(p, why);
	}
	[p release];
}

static void
x8_pipe4(id self, SEL cmd, id desc, NSUInteger options, void (^done)(id, id, NSError *))
{
	NSError *why = nil;
	id p = x8_pipe1(self, cmd, desc, &why);

	(void)options;
	if (done != nil) {
		done(p, nil, why);
	}
	[p release];
}

static id
x8_state(id self, SEL cmd, id desc)
{
	(void)self;
	(void)cmd;
	(void)desc;
	return [[x8_stub alloc] init];          /* "new" methods: the caller owns it */
}

static id
x8_texture(id self, SEL cmd, MTLTextureDescriptor *d)
{
	id t = ((id (*)(id, SEL, id))x8_new_texture)(self, cmd, d);

	pthread_mutex_lock(&x8_lock);
	uint32_t n = ++x8_texs;
	pthread_mutex_unlock(&x8_lock);
	if (n <= X8_TEXS) {
		x8_detail("N668X8 t%u fmt=%u w=%u h=%u use=%x ok=%u", n, (unsigned)d.pixelFormat, (unsigned)d.width, (unsigned)d.height, (unsigned)d.usage,
		    t != nil ? 1u : 0u);
	}
	return t;
}

static NSUInteger
x8_format80(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return 80u;                             /* BGRA8Unorm */
}

/* 1 = every class of the bundle has the stand-ins and the device the replaced methods */
static int
x8_install(void)
{
	static const char *const names[] = { "N10MTLDevice", "N10MTLCommandQueue", "N10MTLCommandBuffer", "N10MTLRenderEncoder", "N10MTLBuffer",
		"N10MTLTexture", "N10XStub" };
	Class dev = objc_getClass("N10MTLDevice");
	Method m;
	int ok = dev != Nil;

	x8_stub = objc_allocateClassPair([NSObject class], "N10XStub", 0);
	if (x8_stub == Nil) {
		return 0;
	}
	objc_registerClassPair(x8_stub);
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Class c = objc_getClass(names[i]);

		if (c == Nil) {
			ok = 0;
			continue;
		}
		(void)class_addMethod(c, @selector(methodSignatureForSelector:), (IMP)x8_signature, "@@::");
		(void)class_addMethod(c, @selector(forwardInvocation:), (IMP)x8_forward, "v@:@");
	}
	if (dev == Nil) {
		return 0;
	}
	m = class_getInstanceMethod(dev, sel_registerName("newRenderPipelineStateWithDescriptor:error:"));
	if (x8_device_class != Nil && m != NULL) {
		x8_new_pipeline = method_getImplementation(m);         /* +n10Gallium's */
	}
	(void)class_replaceMethod(dev, sel_registerName("newRenderPipelineStateWithDescriptor:error:"), (IMP)x8_pipe1, "@@:@^@");
	(void)class_replaceMethod(dev, sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:"), (IMP)x8_pipe2, "@@:@Q^@^@");
	(void)class_replaceMethod(dev, sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:"), (IMP)x8_pipe3, "v@:@@?");
	(void)class_replaceMethod(dev, sel_registerName("newRenderPipelineStateWithDescriptor:options:completionHandler:"), (IMP)x8_pipe4, "v@:@Q@?");
	if (x8_device_class == Nil) {
		(void)class_replaceMethod(dev, sel_registerName("newSamplerStateWithDescriptor:"), (IMP)x8_state, "@@:@");
	}
	m = class_getInstanceMethod(dev, sel_registerName("newTextureWithDescriptor:"));
	if (m != NULL) {
		x8_new_texture = method_getImplementation(m);
		(void)class_replaceMethod(dev, sel_registerName("newTextureWithDescriptor:"), (IMP)x8_texture, "@@:@");
	}
	return ok && x8_new_texture != NULL;
}

/* v678 (54.4): the counters of N10Metal: drew, skipped, jobs, failed passes */
static void
x8_counts(uint32_t c[4])
{
	memset(c, 0, 4u * sizeof(c[0]));
	if (x8_device_class != Nil) {
		((void (*)(id, SEL, uint32_t *))objc_msgSend)((id)x8_device_class, sel_registerName("n10Counts:"), c);
	}
}

static int
x8_expected(uint32_t f, const uint32_t *px, uint32_t *dir);

/*
 * X10: the renderer's own queue draws later than our drain. Read the target until a new job ran, none followed for 50 ms and the picture is
 * the expected one, for up to 1 s.
 */
static void
x10_wait(uint32_t f, id<MTLTexture> tex, uint32_t px[4096], const uint32_t before[4])
{
	uint32_t c[4], last = 0, still = 0, dir;

	for (uint32_t i = 0; i < 100u; i++) {
		x8_counts(c);
		still = c[2] == last ? still + 1u : 0u;
		last = c[2];
		[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
		if (c[2] != before[2] && still >= 5u && x8_expected(f, px, &dir)) {
			return;
		}
		(void)__atomic_add_fetch(&x8_progress, 1u, __ATOMIC_RELAXED);
		n10t_sleep_ms(10);
	}
}

/* every channel within 3 */
static int
x8_near(uint32_t got, uint32_t want)
{
	for (int c = 0; c < 32; c += 8) {
		int d = (int)(got >> c & 0xffu) - (int)(want >> c & 0xffu);

		if (d > 3 || d < -3) {
			return 0;
		}
	}
	return 1;
}

/* the four frames of 54.4 (RGBA memory order); 1 = as expected. *dir: frame 4's direction (1 red rises downwards, 2 falls) */
static int
x8_expected(uint32_t f, const uint32_t *px, uint32_t *dir)
{
	const uint32_t red = 0xff0000ffu;
	uint32_t bad = 0, green = 0, blue = 0, up = 0, down = 0;

	*dir = 0;
	if (f == 11u) {         /* v685 (X11): the mean of the image's green and blue, within 8, inside the layer */
		static const uint32_t at[3] = { 20u * 64u + 20u, 32u * 64u + 32u, 44u * 64u + 44u };

		for (uint32_t i = 0; i < 3u; i++) {
			for (int c = 0; c < 32; c += 8) {
				const int d = (int)(px[at[i]] >> c & 0xffu) - (int)(0xff808000u >> c & 0xffu);

				bad += d > 8 || d < -8 ? 1u : 0u;
			}
		}
		return bad == 0;
	}
	if (f == 5u) {  /* v683 (75.1 item 7): green inside the round mask, the background at a corner of the layer outside it */
		return x8_near(px[32u * 64u + 32u], 0xff00ff00u) && x8_near(px[17u * 64u + 17u], red);
	}
	if (f >= 5u) {                          /* v680: f5..f8 are a survey: the line says what was drawn and skipped */
		return 1;
	}
	if (f == 1u) {
		for (uint32_t i = 0; i < 4096u; i++) {
			bad += !x8_near(px[i], red) ? 1u : 0u;
		}
		return bad == 0;
	}
	if (!x8_near(px[4u * 64u + 4u], red)) {
		return 0;
	}
	if (f == 2u) {                          /* half green over red in the middle, the corner of the rounded square is red */
		const uint32_t c = px[32u * 64u + 32u];
		const int r = (int)(c & 0xffu), g = (int)(c >> 8 & 0xffu), b = (int)(c >> 16 & 0xffu);

		return r >= 124 && r <= 131 && g >= 124 && g <= 131 && b <= 3 && x8_near(px[17u * 64u + 17u], red);
	}
	if (f == 3u) {                          /* blue and green mixes only, both occur */
		for (uint32_t y = 16; y < 48u; y++) {
			for (uint32_t x = 16; x < 48u; x++) {
				const uint32_t c = px[y * 64u + x];
				const int r = (int)(c & 0xffu), g = (int)(c >> 8 & 0xffu), b = (int)(c >> 16 & 0xffu), a = (int)(c >> 24);

				bad += r > 3 || a < 252 || g + b < 252 || g + b > 258 ? 1u : 0u;
				green += g > 200 ? 1u : 0u;
				blue += b > 200 ? 1u : 0u;
			}
		}
		return bad == 0 && green != 0 && blue != 0;
	}
	for (uint32_t y = 17; y < 48u; y++) {   /* a gradient from blue to yellow */
		const int was = (int)(px[(y - 1u) * 64u + 32u] & 0xffu), is = (int)(px[y * 64u + 32u] & 0xffu);

		up += is > was ? 1u : 0u;
		down += is < was ? 1u : 0u;
	}
	*dir = up != 0 && down == 0 ? 1u : down != 0 && up == 0 ? 2u : 0u;
	const uint32_t first = px[16u * 64u + 32u], last = px[47u * 64u + 32u];
	const uint32_t low = *dir == 1u ? first : last, high = *dir == 1u ? last : first;

	return *dir != 0 && (low >> 16 & 0xffu) > 200u && (low & 0xffu) < 60u && (high & 0xffu) > 200u && (high >> 8 & 0xffu) > 200u &&
	    (high >> 16 & 0xffu) < 60u;
}

/* one line per frame; a frame passes only with every draw made */
static void
x8_frame(uint32_t f, const uint32_t *px, const uint32_t before[4], uint32_t forwarded)
{
	uint32_t now[4], dir = 0;

	x8_counts(now);
	const uint32_t drew = now[0] - before[0], skip = now[1] - before[1] + forwarded, jobs = now[2] - before[2], flt = now[3] - before[3];
	const int right = x8_expected(f, px, &dir);

	x8_text("N678X8 f=%u drew=%u skip=%u jobs=%u flt=%u ok=%u c=%08x,%08x,%08x,%08x d=%u", f, drew, skip, jobs, flt,
	    right && skip == 0 && flt == 0 ? 1u : 0u, px[4u * 64u + 4u], px[17u * 64u + 17u], px[32u * 64u + 32u], px[47u * 64u + 32u], dir);
}

/* v679 (design 58.4): no implicit animation: a change shows in the next frame as it is */
static void
x8_still(Class cat)
{
	((void (*)(id, SEL, BOOL))objc_msgSend)((id)cat, sel_registerName("setDisableActions:"), YES);
}

/*
 * v673 (GPU design 38.7): three more frames with the renderer of X8, each with its own sublayer: rounded and half transparent, an image, a
 * gradient. Each is announced first, so a death loses nothing already printed.
 * v680 (design 62.3): one frame per child (want = 2..8); 5 mask, 6 shadow, 7 masked round image, 8 rotated layer (survey).
 */
static void
x8_more(uint32_t conn, uint32_t want, uint32_t end, id r, id root, id<MTLTexture> tex, void *qc, void *cg)
{
	CGRect bounds = { { 0, 0 }, { 64, 64 } }, part = { { 16, 16 }, { 32, 32 } };
	void *(*colour)(double, double, double, double) = (void *(*)(double, double, double, double))dlsym(cg, "CGColorCreateSRGB");
	void *(*space)(void) = (void *(*)(void))dlsym(cg, "CGColorSpaceCreateDeviceRGB");
	void *(*provider)(void *, const void *, size_t, void *) = (void *(*)(void *, const void *, size_t, void *))dlsym(cg, "CGDataProviderCreateWithData");
	void *(*image)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, bool, int) =
	    (void *(*)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, bool, int))dlsym(cg, "CGImageCreate");
	double (*now)(void) = (double (*)(void))dlsym(qc, "CACurrentMediaTime");
	Class CAL = objc_getClass("CALayer"), CAG = objc_getClass("CAGradientLayer"), CAT = objc_getClass("CATransaction");
	static uint32_t dots[64], px[4096], fine[96 * 96];
	id prev = nil;
	uint32_t blits0 = 0;

	if (colour == NULL || now == NULL || CAL == Nil || CAT == Nil) {
		return;
	}
	for (uint32_t i = 0; i < 64u; i++) {
		dots[i] = ((i ^ i >> 3) & 1u) != 0 ? 0xff00ff00u : 0xffff0000u;
	}
	for (uint32_t f = want; f <= end; f++) {
		uint64_t s0[N10_STATS] = { 0 }, s1[N10_STATS] = { 0 };
		uint32_t nz = 0;
		id sub = nil;

		uint32_t before[4];
		const uint32_t forwarded = x8_skip;

		x8_text("N668X8 f%u", f);
		x8_still(CAT);
		x8_counts(before);
		if (f != 4u) {
			sub = [[CAL alloc] init];
		} else if (CAG != Nil) {
			sub = [[CAG alloc] init];
		}
		if (sub == nil) {
			continue;
		}
		((void (*)(id, SEL, CGRect))objc_msgSend)(sub, sel_registerName("setFrame:"), part);
		if (f == 2u) {
			((void (*)(id, SEL, void *))objc_msgSend)(sub, sel_registerName("setBackgroundColor:"), colour(0.0, 1.0, 0.0, 1.0));
			((void (*)(id, SEL, float))objc_msgSend)(sub, sel_registerName("setOpacity:"), 0.5f);
			((void (*)(id, SEL, double))objc_msgSend)(sub, sel_registerName("setCornerRadius:"), 8.0);
		} else if ((f == 3u || f == 7u) && space != NULL && provider != NULL && image != NULL) {
			void *img = image(8, 8, 8, 32, 32, space(), 1u /* premultiplied, alpha last */, provider(NULL, dots, sizeof(dots), NULL), NULL, false, 0);

			((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setContents:"), (id)img);
			if (f == 7u) {
				((void (*)(id, SEL, double))objc_msgSend)(sub, sel_registerName("setCornerRadius:"), 16.0);
				((void (*)(id, SEL, BOOL))objc_msgSend)(sub, sel_registerName("setMasksToBounds:"), YES);
			}
		} else if (f == 11u && space != NULL && provider != NULL && image != NULL) {
			for (uint32_t i = 0; i < 96u * 96u; i++) {      /* single pixels of green and blue */
				fine[i] = ((i ^ i / 96u) & 1u) != 0 ? 0xff00ff00u : 0xffff0000u;
			}
			void *img = image(96, 96, 8, 32, 384, space(), 1u /* premultiplied, alpha last */, provider(NULL, fine, sizeof(fine), NULL), NULL,
			    false, 0);

			blits0 = x11_blits();
			((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setContents:"), (id)img);
			((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setMinificationFilter:"), @"trilinear");
		} else if (f == 4u) {
			NSArray *two = [NSArray arrayWithObjects:(id)colour(0.0, 0.0, 1.0, 1.0), (id)colour(1.0, 1.0, 0.0, 1.0), nil];

			((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setColors:"), two);
		}
		if (f == 5u || f == 6u || f == 8u) {
			((void (*)(id, SEL, void *))objc_msgSend)(sub, sel_registerName("setBackgroundColor:"), colour(0.0, 1.0, 0.0, 1.0));
		}
		if (f == 5u) {          /* a round mask */
			id mask = [[CAL alloc] init];
			CGRect own = { { 0, 0 }, { 32, 32 } };

			((void (*)(id, SEL, CGRect))objc_msgSend)(mask, sel_registerName("setFrame:"), own);
			((void (*)(id, SEL, void *))objc_msgSend)(mask, sel_registerName("setBackgroundColor:"), colour(1.0, 1.0, 1.0, 1.0));
			((void (*)(id, SEL, double))objc_msgSend)(mask, sel_registerName("setCornerRadius:"), 16.0);
			((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setMask:"), mask);
			[mask release];
		} else if (f == 6u) {
			((void (*)(id, SEL, float))objc_msgSend)(sub, sel_registerName("setShadowOpacity:"), 1.0f);
			((void (*)(id, SEL, double))objc_msgSend)(sub, sel_registerName("setShadowRadius:"), 6.0);
		} else if (f == 8u) {
			[sub setValue:[NSNumber numberWithDouble:0.5] forKeyPath:@"transform.rotation.z"];
		}
		if (prev != nil) {
			((void (*)(id, SEL))objc_msgSend)(prev, sel_registerName("removeFromSuperlayer"));
			[prev release];
		}
		prev = sub;
		((void (*)(id, SEL, id))objc_msgSend)(root, sel_registerName("addSublayer:"), sub);
		((void (*)(id, SEL))objc_msgSend)(sub, sel_registerName("removeAllAnimations"));
		((void (*)(id, SEL))objc_msgSend)((id)CAT, sel_registerName("flush"));
		(void)n10t_call(conn, N10_SEL_STATS, NULL, 0, s0, N10_STATS, NULL, 0);
		((void (*)(id, SEL, double, const void *))objc_msgSend)(r, sel_registerName("beginFrameAtTime:timeStamp:"), now(), NULL);
		((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("updateBounds"));
		((void (*)(id, SEL, CGRect))objc_msgSend)(r, sel_registerName("addUpdateRect:"), bounds);
		((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("render"));
		((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("endFrame"));
		x8_drain();
		memset(px, 0, sizeof(px));
		[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
		if (x10_own) {
			x10_wait(f, tex, px, before);
		}
		for (uint32_t i = 0; i < 4096u; i++) {
			nz += px[i] != 0 ? 1u : 0u;
		}
		(void)n10t_call(conn, N10_SEL_STATS, NULL, 0, s1, N10_STATS, NULL, 0);
		n10g_say(conn, "N668X fr=%u sel=%u/%u ns=%u pipe=%u tex=%u jobs=%u px=%08x/%u", f, x8_distinct, x8_all, x8_ns, x8_pipes, x8_texs,
		    (uint32_t)(s1[N10_STAT_DONE] - s0[N10_STAT_DONE]), px[32u * 64u + 32u], nz);
		x8_frame(f, px, before, x8_skip - forwarded);
		if (f == 11u) {
			uint32_t now4[4], dir;

			x8_counts(now4);
			const uint32_t blits = x11_blits() - blits0, skip = now4[1] - before[1] + x8_skip - forwarded, flt = now4[3] - before[3];

			x11_ok = x8_expected(f, px, &dir) && skip == 0 && flt == 0 && blits > 0;
			x8_text("N685X11 ok=%u blits=%u skip=%u flt=%u c=%08x,%08x", x11_ok ? 1u : 0u, blits, skip, flt, px[20u * 64u + 20u],
			    px[32u * 64u + 32u]);
		}
	}
	[prev release];
}

/* ---- v680 (design 62.3): X9, a home screen through CARenderer into an own 1125 x 2436 surface ---- */
#define X9_W            1125u
#define X9_H            2436u
#define X9_FRAMES       60u
#define X9_LADDER       20u     /* v690 (gpu-port 101.4): frame 12 = X9's scene for 20 frames, for C41 */
static void (*x9_times)(uint64_t out[2]);

/* an image of our own pixels; kind 0 a wallpaper, 1 an icon, 2 a line of "text" (dark dashes on nothing) */
static id
x9_image(void *cg, uint32_t kind, uint32_t w, uint32_t h, uint32_t seed)
{
	void *(*space)(void) = (void *(*)(void))dlsym(cg, "CGColorSpaceCreateDeviceRGB");
	void *(*provider)(void *, const void *, size_t, void *) = (void *(*)(void *, const void *, size_t, void *))dlsym(cg, "CGDataProviderCreateWithData");
	void *(*image)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, bool, int) =
	    (void *(*)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, bool, int))dlsym(cg, "CGImageCreate");
	uint32_t *p = (uint32_t *)malloc((size_t)w * h * 4u);          /* kept until the child ends */

	if (p == NULL || space == NULL || provider == NULL || image == NULL) {
		return nil;
	}
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t c = 0;

			if (kind == 0u) {
				c = 0xff000000u | (x * 255u / w) | (y * 255u / h) << 8 | 0x80u << 16;
			} else if (kind == 1u) {
				c = 0xff000000u | (seed * 97u & 0xffu) | ((x ^ y) & 0x1fu) << 11 | (seed * 53u & 0xffu) << 16;
			} else if (((x / 3u) * 7u + seed) % 5u != 0u && x % 3u != 2u && y > 1u && y + 2u < h && ((x * 13u + y * 7u + seed) & 3u) != 0u) {
				c = 0xff202020u;
			}
			p[y * w + x] = c;
		}
	}
	return (id)image(w, h, 8, 32, w * 4u, space(), 1u /* premultiplied, alpha last */, provider(NULL, p, (size_t)w * h * 4u, NULL), NULL, false, 0);
}

static id
x9_layer(id root, double x, double y, double w, double h, id contents, void *colour, double radius)
{
	id l = [[objc_getClass("CALayer") alloc] init];
	CGRect f = { { x, y }, { w, h } };

	((void (*)(id, SEL, CGRect))objc_msgSend)(l, sel_registerName("setFrame:"), f);
	if (contents != nil) {
		((void (*)(id, SEL, id))objc_msgSend)(l, sel_registerName("setContents:"), contents);
	}
	if (colour != NULL) {
		((void (*)(id, SEL, void *))objc_msgSend)(l, sel_registerName("setBackgroundColor:"), colour);
	}
	if (radius > 0) {
		((void (*)(id, SEL, double))objc_msgSend)(l, sel_registerName("setCornerRadius:"), radius);
		((void (*)(id, SEL, BOOL))objc_msgSend)(l, sel_registerName("setMasksToBounds:"), YES);
	}
	((void (*)(id, SEL, id))objc_msgSend)(root, sel_registerName("addSublayer:"), l);
	return l;                               /* kept until the child ends */
}

static uint32_t x9_ladder;        /* v690: frame 12: the exit code, 128 + the rest frames' mean in ms; 0 = not passed */

static void
x9_run(id<MTLDevice> dev, id<MTLCommandQueue> q, void *qc, void *cg, uint32_t frames)
{
	Class CAR = objc_getClass("CARenderer"), CAL = objc_getClass("CALayer"), CAT = objc_getClass("CATransaction");
	void *(*colour)(double, double, double, double) =
	    cg != NULL ? (void *(*)(double, double, double, double))dlsym(cg, "CGColorCreateSRGB") : NULL;
	double (*now)(void) = qc != NULL ? (double (*)(void))dlsym(qc, "CACurrentMediaTime") : NULL;
	id const *key = qc != NULL ? (id const *)dlsym(qc, "kCARendererMetalCommandQueue") : NULL;
	NSDictionary *pr = @{ @"IOSurfaceWidth" : @(X9_W), @"IOSurfaceHeight" : @(X9_H), @"IOSurfaceBytesPerElement" : @4,
		@"IOSurfaceBytesPerRow" : @4544, @"IOSurfacePixelFormat" : @(0x42475241u) };
	IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)pr);
	id<MTLTexture> tex = nil;
	id r = nil, root, moving;
	CGRect bounds = { { 0, 0 }, { X9_W, X9_H } };
	uint64_t t0[2] = { 0, 0 }, t1[2] = { 0, 0 }, start, max_us = 0, total_us, first[3] = { 0, 0, 0 };
	uint32_t before[4], after[4], drawn = 0;

	if (s != NULL) {
		MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];

		[td setTextureType:MTLTextureType2D];
		[td setPixelFormat:MTLPixelFormatBGRA8Unorm];
		[td setWidth:X9_W];
		[td setHeight:X9_H];
		[td setStorageMode:MTLStorageModeShared];
		[td setUsage:MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
		tex = [dev newTextureWithDescriptor:td iosurface:s plane:0];
		[td release];
	}
	if (tex != nil && key != NULL && *key != nil && CAR != Nil && CAL != Nil && CAT != Nil && colour != NULL && now != NULL) {
		r = ((id (*)(id, SEL, id, id))objc_msgSend)(CAR, sel_registerName("rendererWithMTLTexture:options:"), tex,
		    [NSDictionary dictionaryWithObject:q forKey:*key]);
	}
	if (r == nil) {
		x8_text("N680X9 ok=0 surface=%u tex=%u renderer=0", s != NULL ? 1u : 0u, tex != nil ? 1u : 0u);
		return;
	}
	x8_still(CAT);
	root = [[CAL alloc] init];
	((void (*)(id, SEL, CGRect))objc_msgSend)(root, sel_registerName("setFrame:"), bounds);
	x9_layer(root, 0, 0, X9_W, X9_H, x9_image(cg, 0u, 281u, 609u, 0u), NULL, 0);
	for (uint32_t i = 0; i < 6u; i++) {             /* a row of small texts */
		x9_layer(root, 30 + i * 182, 40, 150, 30, x9_image(cg, 2u, 150u, 30u, i), NULL, 0);
	}
	for (uint32_t i = 0; i < 24u; i++) {            /* 24 round icons with labels */
		const double x = 60 + (i % 4u) * 270, y = 150 + (i / 4u) * 310;

		x9_layer(root, x, y, 180, 180, x9_image(cg, 1u, 60u, 60u, i + 1u), NULL, 40);
		x9_layer(root, x, y + 195, 180, 36, x9_image(cg, 2u, 180u, 36u, i + 7u), NULL, 0);
	}
	x9_layer(root, 30, 2100, 1065, 290, nil, colour(1.0, 1.0, 1.0, 0.5), 80);      /* the dock */
	moving = x9_layer(root, 0, 1000, 200, 200, nil, colour(1.0, 0.5, 0.0, 0.9), 100);
	((void (*)(id, SEL, id))objc_msgSend)(r, sel_registerName("setLayer:"), root);
	((void (*)(id, SEL, CGRect))objc_msgSend)(r, sel_registerName("setBounds:"), bounds);
	((void (*)(id, SEL))objc_msgSend)((id)CAT, sel_registerName("flush"));
	if (x9_times != NULL) {
		x9_times(t0);
	}
	x8_counts(before);
	start = n10t_now_us();
	for (uint32_t f = 0; f < frames; f++) {
		@autoreleasepool {
			const uint64_t from = n10t_now_us();
			CGRect at = { { f * 15.0, 1000 }, { 200, 200 } };

			x8_still(CAT);
			((void (*)(id, SEL, CGRect))objc_msgSend)(moving, sel_registerName("setFrame:"), at);
			((void (*)(id, SEL))objc_msgSend)((id)CAT, sel_registerName("flush"));
			((void (*)(id, SEL, double, const void *))objc_msgSend)(r, sel_registerName("beginFrameAtTime:timeStamp:"), now(), NULL);
			((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("updateBounds"));
			((void (*)(id, SEL, CGRect))objc_msgSend)(r, sel_registerName("addUpdateRect:"), bounds);
			((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("render"));
			((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("endFrame"));
			x8_drain();
			const uint64_t took = n10t_now_us() - from;

			if (f < 3u) {                       /* v681 (design 67.1 item 7) */
				first[f] = took;
			} else {
				max_us = took > max_us ? took : max_us;
			}
			drawn++;
			(void)__atomic_add_fetch(&x8_progress, 1u, __ATOMIC_RELAXED);
		}
	}
	total_us = n10t_now_us() - start;
	if (x9_times != NULL) {
		x9_times(t1);
	}
	x8_counts(after);
	{
		const uint32_t all = (uint32_t)(total_us / drawn / 100u), pass = (uint32_t)((t1[0] - t0[0]) / drawn / 100000u),
		    sync = (uint32_t)((t1[1] - t0[1]) / drawn / 100000u), ca = all > pass + sync ? all - pass - sync : 0u;

		/* v689 (97.5): the mean of the frames after the first */
		const uint32_t rest = drawn > 1u ? (uint32_t)((total_us - first[0]) / (drawn - 1u) / 100u) : 0u;

		/* milliseconds per frame, one decimal */
		x8_text("N680X9 ok=%u frames=%u ms=%u.%u ca=%u.%u pass=%u.%u sync=%u.%u max=%u first=%u/%u/%u drew=%u skip=%u flt=%u rest=%u.%u",
		    /* v690 (gpu-port 101.2): every frame drawn, none skipped, no fault; the times are printed only */
		    x9_ok(drawn, frames, after[1] - before[1], after[3] - before[3]) ? 1u : 0u, drawn, all / 10u, all % 10u, ca / 10u, ca % 10u,
		    pass / 10u, pass % 10u, sync / 10u, sync % 10u, (uint32_t)(max_us / 1000u), (uint32_t)(first[0] / 1000u),
		    (uint32_t)(first[1] / 1000u), (uint32_t)(first[2] / 1000u), after[0] - before[0], after[1] - before[1], after[3] - before[3], rest / 10u, rest % 10u);
		if (frames == X9_LADDER && x9_ok(drawn, frames, after[1] - before[1], after[3] - before[3])) {
			x9_ladder = 128u + ((rest + 5u) / 10u < 127u ? (rest + 5u) / 10u : 127u);
		}
	}
}

/* the steps of X8 after X1 / X2; returns the mask of the passed steps and prints the ring line */
static uint32_t
x8_run(uint32_t conn, id<MTLDevice> dev, id<MTLCommandQueue> q, int first_ok, uint32_t pass, uint32_t fail, uint64_t t0, uint32_t frame)
{
	uint32_t b = 0, renderer = 0, nz = 0, first = 0, jobs = 0;
	uint64_t s0[N10_STATS] = { 0 }, s1[N10_STATS] = { 0 };

	x8_conn = conn;
	x8_frame_no = frame;
	x8_detail_left = x8_stubs ? 0u : frame == 1u ? 1500u : frame == 9u || frame == 12u ? 200u : 100u;
	x10_own = frame == 10u || frame == 11u;
	@autoreleasepool {
		id<MTLTexture> tex = nil;
		id r = nil, layer = nil;
		CGRect bounds = { { 0, 0 }, { 64, 64 } };
		void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
		void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
		Class CAR, CAL, CAT;

		x8_text("N668X8 b0");
		x8_queue = q;
		{
			void *mesa = dlopen("/System/Library/Extensions/N10Metal.bundle/n10mesa.dylib", RTLD_NOW);
			pthread_t watch;

			if (mesa != NULL) {
				void (*set_say)(void (*say)(const char *line)) = (void (*)(void (*)(const char *)))dlsym(mesa, "n10g_set_say");

				*(void **)&x8_survey = dlsym(mesa, "n10g_survey");
				*(void **)&x9_times = dlsym(mesa, "n10g_times");
				if (set_say != NULL) {
					set_say(x8_line);
				}
			}
			/* v678: N10Metal draws (before the hooks, which call its methods) */
			Class device = objc_getClass("N10MTLDevice");

			if (device != Nil && class_getClassMethod(device, sel_registerName("n10Gallium")) != NULL &&
			    ((BOOL (*)(id, SEL))objc_msgSend)((id)device, sel_registerName("n10Gallium"))) {
				x8_device_class = device;
				/* v680: no line per draw in X9 */
				((void (*)(id, SEL, void *))objc_msgSend)((id)device, sel_registerName("n10SetSay:"), frame == 9u || frame == 12u ? NULL : (void *)x8_line);
			}
			if (pthread_create(&watch, NULL, x8_watch, NULL) == 0) {
				(void)pthread_detach(watch);
			}
		}
		if (first_ok && (x10_own || x8_install())) {
			b |= 1u;
		}
		x8_text("N668X8 b1");
		if (frame == 9u || frame == 12u) {
			if (b & 1u) {
				x9_run(dev, q, qc, cg, frame == 12u ? X9_LADDER : X9_FRAMES);
			}
			b = 0;                          /* none of the X8 steps below */
		}
		if (b & 1u) {
			MTLTextureDescriptor *td = [[NSClassFromString(@"MTLTextureDescriptor") alloc] init];

			[td setTextureType:MTLTextureType2D];
			[td setPixelFormat:MTLPixelFormatRGBA8Unorm];
			[td setWidth:64];
			[td setHeight:64];
			[td setStorageMode:MTLStorageModeShared];
			[td setUsage:MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead];
			tex = [dev newTextureWithDescriptor:td];
			[td release];
			b |= tex != nil ? 2u : 0u;
		}
		x8_text("N668X8 b2");
		n10e_step(9);                   /* from here to the x= line: the parent's one retry */
		CAR = objc_getClass("CARenderer");
		CAL = objc_getClass("CALayer");
		CAT = objc_getClass("CATransaction");
		if ((b & 2u) && qc != NULL && CAR != Nil) {
			id const *key = (id const *)dlsym(qc, "kCARendererMetalCommandQueue");

			if (key != NULL && *key != nil) {
				id opts = x10_own ? nil : [NSDictionary dictionaryWithObject:q forKey:*key];
				SEL sel = sel_registerName("rendererWithMTLTexture:options:");

				r = ((id (*)(id, SEL, id, id))objc_msgSend)(CAR, sel, tex, opts);
				renderer = r != nil ? 1u : 0u;
				if (r == nil) {
					Class tc = objc_getClass("N10MTLTexture");

					x8_hack = 1;
					(void)class_replaceMethod(tc, sel_registerName("pixelFormat"), (IMP)x8_format80, "Q@:");
					r = ((id (*)(id, SEL, id, id))objc_msgSend)(CAR, sel, tex, opts);
					renderer = r != nil ? 2u : 0u;
				}
			}
			b |= r != nil ? 4u : 0u;
		}
		x8_text("N668X8 b3");
		if ((b & 4u) && cg != NULL && CAL != Nil && CAT != Nil) {
			void *(*colour)(double, double, double, double) = (void *(*)(double, double, double, double))dlsym(cg, "CGColorCreateSRGB");

			if (colour != NULL) {
				layer = [[CAL alloc] init];
				x8_still(CAT);
				/* v679: setFrame also places it (position was left at 0,0: three quarters of the root were outside the target) */
				((void (*)(id, SEL, CGRect))objc_msgSend)(layer, sel_registerName("setFrame:"), bounds);
				((void (*)(id, SEL, void *))objc_msgSend)(layer, sel_registerName("setBackgroundColor:"), colour(1.0, 0.0, 0.0, 1.0));
				x8_text("N668X8 a1");
				((void (*)(id, SEL, id))objc_msgSend)(r, sel_registerName("setLayer:"), layer);
				x8_text("N668X8 a2");
				((void (*)(id, SEL, CGRect))objc_msgSend)(r, sel_registerName("setBounds:"), bounds);
				((void (*)(id, SEL))objc_msgSend)((id)CAT, sel_registerName("flush"));
				b |= 8u;
			}
		}
		x8_text("N668X8 b4");
		(void)n10t_call(conn, N10_SEL_STATS, NULL, 0, s0, N10_STATS, NULL, 0);
		if (b & 8u) {
			double (*now)(void) = (double (*)(void))dlsym(qc, "CACurrentMediaTime");

			if (now != NULL) {
				x8_text("N668X8 a3");
				((void (*)(id, SEL, double, const void *))objc_msgSend)(r, sel_registerName("beginFrameAtTime:timeStamp:"), now(), NULL);
				x8_text("N668X8 a4");
				((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("updateBounds"));
				x8_text("N668X8 a5");
				((void (*)(id, SEL, CGRect))objc_msgSend)(r, sel_registerName("addUpdateRect:"), bounds);
				x8_text("N668X8 a6");
				((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("render"));
				x8_text("N668X8 a7");
				((void (*)(id, SEL))objc_msgSend)(r, sel_registerName("endFrame"));
				b |= 16u;
			}
		}
		x8_text("N668X8 b5");
		if (b & 16u) {
			static uint32_t px[4096];
			static const uint32_t none[4] = { 0, 0, 0, 0 };     /* the first frame: everything since the start */

			x8_drain();

			memset(px, 0, sizeof(px));
			[tex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
			if (x10_own) {
				x10_wait(1u, tex, px, none);
			}
			first = px[0];
			for (uint32_t i = 0; i < 4096u; i++) {
				nz += px[i] != 0 ? 1u : 0u;
			}
			b |= 32u;
			if (frame == 1u || x10_own) {
				x8_frame(1, px, none, x8_skip);
			}
		}
		(void)n10t_call(conn, N10_SEL_STATS, NULL, 0, s1, N10_STATS, NULL, 0);
		jobs = (uint32_t)(s1[N10_STAT_DONE] - s0[N10_STAT_DONE]);
		if ((b & 4u) || frame == 9u || frame == 12u) {
			pass |= 1u << 7;
		} else {
			fail |= 1u << 7;
			n10e_err();
		}
		n10g_say(conn, "N668X x=%x/%x from=8 b=%x r=%u sel=%u/%u ns=%u pipe=%u tex=%u jobs=%u px=%08x/%u ms=%u", pass, fail, b, renderer, x8_distinct, x8_all,
		    x8_ns, x8_pipes, x8_texs, jobs, first, nz, (uint32_t)(n10t_now_ms() - t0));
		n10e_step(10);
		if (r != nil && layer != nil && (b & 16u) && qc != NULL && cg != NULL && ((frame >= 2u && frame <= 8u) || x10_own)) {
			x8_more(conn, frame == 10u ? 2u : frame, frame == 10u ? 6u : frame, r, layer, tex, qc, cg);
		}
		{
			uint32_t all[4];

			x8_counts(all);
			x8_text("N678X8 end drew=%u skip=%u jobs=%u flt=%u pipes=%u survey=%u gallium=%u", all[0], all[1] + x8_skip, all[2], all[3],
			    x8_pipes, x8_nsurveyed, x8_device_class != Nil ? 1u : 0u);
		}
		[layer release];
		[tex release];
	}
	__atomic_store_n(&x8_done, 1u, __ATOMIC_RELAXED);
	return b;
}

int
n10gpu_x(uint32_t start, uint32_t last, uint32_t how, uint32_t stubs)
{
	uint32_t pass = 0, fail = 0, d = 0, qok = 0, cbn = 0, bufok = 0, wv[3] = { 0, 0, 0 }, conn;
	int clr = -1, rc = 0;
	uint32_t fns = 0, fn = 0, ty[3] = { 0, 0, 0 }, bcn = 0, par = 0, md[3] = { 0, 0, 0 };
	size_t bcb = 0;
	uint64_t t0 = n10t_now_ms();
	id<MTLDevice> dev = nil;
	id<MTLCommandQueue> q = nil;
	id<MTLTexture> tex = nil;
	void *metal;

#define X(bit, ok) do { if ((bit) + 1u >= start && (bit) + 1u <= last) { if (ok) { pass |= 1u << (bit); } else { fail |= 1u << (bit); n10e_err(); } } } while (0)
#define WANT(s) ((s) >= start && (s) <= last)
	x8_stubs = stubs != 0u;
	if (stubs != 0u) {
		(void)setenv("N10_MRT", "0", 1);        /* v682 (71.3): the one retry draws as v680 */
	}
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
	if (start == 8u) {                      /* v671: step X8 and its own ring line; no restart. v680: last = the frame, 9 = X9 */
		n10e_step(8);
		if (last >= 10u) {          /* v684: an exception of the renderer is the result */
			@try {
				(void)x8_run(conn, dev, q, dev != nil && qok, pass, fail, t0, last);
			} @catch (NSException *e) {
				x8_text("N684X10 ex ok=0 %.80s", [[e reason] UTF8String] ?: "-");
			}
		} else {
			(void)x8_run(conn, dev, q, dev != nil && qok, pass, fail, t0, last);
		}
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
	if (start == 8u) {
		/* printed by x8_run */
	} else if (start >= 7u) {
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
	/* v684 (79.3): a part that needed a stand-in says which and does not pass */
	if (start == 8u && (x8_all != 0u || x8_hack)) {
		x8_conn = conn;
		for (uint32_t i = 0; i < x8_distinct && i < 4u; i++) {
			x8_text("N684X miss %c %.80s", x8_letter(class_getName(x8_seen[i].cls)), sel_getName(x8_seen[i].sel));
		}
		if (x8_hack) {
			x8_text("N684X miss T pixelFormat");
		}
		rc = 74;
	}
	if (start == 8u && last == 11u && rc == 0 && !x11_ok) {      /* v685: X11 */
		rc = 1;
	}
	if (start == 8u && last == 12u && rc == 0) {                 /* v690: the ladder's short X9 */
		rc = x9_ladder != 0u ? (int)x9_ladder : 1;
	}
	if (conn != 0) {
		n10t_close(conn);
	}
#undef X
#undef WANT
	return rc;
}
