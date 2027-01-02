// v669 (GPU design 27.4 / 28.2): the device. It registers with Metal (the two device protocols, featureProfile, maxBufferLength) and keeps one
// connection to the accelerator service.
#import "N10Metal.h"
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

int n10_bb;
static uint32_t n10_swconn;
static uint64_t n10_sw_start, n10_sw_since;     // ms; since != 0 while a command buffer runs
static uint32_t n10_sw_slow, n10_sw_fault, n10_sw_runs;
static uint64_t n10_sw_total, n10_sw_first[3];
uint32_t n10_blits;
uint64_t n10_cop_us, n10_cop_bytes;
/* v689 (gpu-port 97.1): this command buffer's thread totals at its start; slow ones; all buffers by time, [0] shadow [1] live */
#define N10_HIST 8u
static uint64_t n10_s0[7], n10_s0_cop, n10_hist_at, n10_slow_max;
static uint32_t n10_slow_n, n10_hist[2][N10_HIST];
#define N10_SW_WINDOW 200u
/* v691 (gpu-port 105.6): per command buffer pass, draw, blit, job, bo, tmp, ub, udyn, ukb, then us: thread handover, map, free, index, constants, emit, blit */
/* v692 (gpu-port 109.4): and then gpu wait, us, pass, sync, cpu */
#define N10_M 33u      // v707 / v708: and parts of "emit", scanout
static uint64_t n10_c0[N10G_COUNTS], n10_m_sum[N10_M];
static uint64_t n10_ca_us;                  // v693 (114.6): us from the last SwapEnd to this commit, in LIVE
static uint64_t n10_cc_us, n10_cc_n;        // v697 (gpu-port 129.3): this thread's CPU us between the same two points; 1 = same thread
// v725 (254 item 3): this thread's CPU ns at the buffer's start; sums of [0] in-time and [1] late buffers: count, wall, thread, op 11 / 12 / 15, map (us)
static uint64_t n10_th_us;                  // v726: this buffer's thread time (commit and worker), for op 14
static uint64_t n10_th0, n10_late[2][10];     // v726: 5..9: emit, pass change, descriptors (draw_vbo), blit, sync
static uint64_t n10_k0_wcpu;                  // v738 (gpu-port 278.5 item 9): the library thread's CPU for this thread's calls, at run begin
static uint32_t n10_m_n, n10_m_live, n10_m_k;
static uint64_t n10_t_us, n10_t_lib[2], n10_t_sum[3];      // v685 (84.2): this command buffer's start and library times; pass, sync, CPU sums
// v725 (254 item 5): the redrawn box of this buffer, and the counts by buffer interval ([0] 27-40 ms, [1] under 20 ms) and box area
static uint32_t n10_dmg[4] = { ~0u, ~0u, 0u, 0u }, n10_area[2][3];
static uint64_t n10_dmg_at;

void n10_damage(const uint32_t *r)
{
	const uint32_t x0 = r != NULL ? r[0] : 0u, y0 = r != NULL ? r[1] : 0u;
	const uint32_t x1 = r != NULL ? r[0] + r[2] : 1125u, y1 = r != NULL ? r[1] + r[3] : 2436u;

	n10_dmg[0] = x0 < n10_dmg[0] ? x0 : n10_dmg[0];
	n10_dmg[1] = y0 < n10_dmg[1] ? y0 : n10_dmg[1];
	n10_dmg[2] = x1 > n10_dmg[2] ? x1 : n10_dmg[2];
	n10_dmg[3] = y1 > n10_dmg[3] ? y1 : n10_dmg[3];
}

static void n10_damage_end(void)
{
	if (n10_dmg[2] <= n10_dmg[0] || n10_dmg[3] <= n10_dmg[1]) {
		return;                 // this buffer did not draw to the screen
	}
	const uint64_t w = (n10_dmg[2] < 1125u ? n10_dmg[2] : 1125u) - (uint64_t)n10_dmg[0];
	const uint64_t h = (n10_dmg[3] < 2436u ? n10_dmg[3] : 2436u) - (uint64_t)n10_dmg[1];
	const uint64_t pct = w * h * 100u / (1125u * 2436u), dt = n10_t_us - n10_dmg_at;

	if (n10_dmg_at != 0u && ((dt >= 27000u && dt <= 40000u) || dt < 20000u)) {
		n10_area[dt < 20000u ? 1 : 0][pct < 10u ? 0 : pct < 60u ? 1 : 2]++;        // under 10 % of the screen, under 60 %, more
	}
	n10_dmg_at = n10_t_us;
	n10_dmg[0] = n10_dmg[1] = ~0u;
	n10_dmg[2] = n10_dmg[3] = 0u;
}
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
	// v695 (gpu-port 119.1): backboardd's lines also into the result text, on its own connection; of the N692B pairs every 4th
	if (n10_bb && n10_swconn != 0u && strncmp(line, "N692B mem", 9) != 0) {
		const char *k = strncmp(line, "N692B ", 6) == 0 ? strstr(line, " k=") : NULL;

		if (k == NULL || strtoul(k + 3, NULL, 10) % 4u == 1u) {
			n10m_log(n10_swconn, N10_SEL_LOG, line, strlen(line) < N10_LOG_MAX ? strlen(line) : N10_LOG_MAX);
		}
	}
}

// selector 13: op 3 = status, 4 = bad, 7 = one refused item (v689: arg 1 = a surface of the display's size), 8 = slow buffers, v690: 9 = one buffer's
// pass | sync << 32 in us (the FPS line's parts); returns the requests
static uint64_t n10_sw_op(uint64_t op, uint64_t arg)
{
	const uint64_t in[2] = { op, arg };
	uint64_t out[10] = { 0 };

	(void)n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 10);
	return out[6];
}

// v732 (gpu-port 269.3): selector 13 op 20 / 21; only backboardd is taken
int n10_async_promise(uint32_t surface)
{
	const uint64_t in[2] = { 20u, surface };
	uint64_t out[10] = { 0 };

	return n10_bb && n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 10) == 0 && out[0] == 1u;
}

void n10_async_kept(void)
{
	(void)n10_sw_op(21u, 0u);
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
	uint64_t out[10] = { 0 };

	return n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 10) == 0 ? out[0] : 0u;
}

// v693 (gpu-port 114.3): counts the LIVE periods seen by this process's passes
uint32_t n10_live_period(void)
{
	static uint32_t period, was;

	if (!n10_bb) {
		return 0;
	}
	const uint32_t live = n10_sw_state() == 3u ? 1u : 0u;

	if (__atomic_exchange_n(&was, live, __ATOMIC_ACQ_REL) == 0u && live != 0u) {
		(void)__atomic_add_fetch(&period, 1u, __ATOMIC_ACQ_REL);
	}
	return live != 0u ? __atomic_load_n(&period, __ATOMIC_ACQUIRE) : 0u;
}

/*
 * v689 (gpu-port 97.2): reasons 1 (pipeline refused), 10 (texture refused) and 11 (blit refused) no longer stop the switch: in shadow and in live the
 * item is listed by its caller and counted by the kernel (the helper's S22 is then LIMITED).
 */
void n10_sw_later(uint32_t reason)
{
	(void)reason;
	if (n10_bb) {
		(void)n10_sw_op(7u, 0u);
	}
}

// bad(4): a command buffer that runs too long: v689 2 s in live, 5 s in shadow
static void *n10_sw_watch(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(200000);
		const uint64_t since = __atomic_load_n(&n10_sw_since, __ATOMIC_ACQUIRE);

		if (since != 0 && n10_sw_ms() - since > 2000u && (n10_sw_ms() - since > 5000u || n10_sw_state() == 3u)) {
			n10_sw_bad(4u);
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

	const uint32_t n = n10_bb ? __atomic_add_fetch(&told, 1u, __ATOMIC_RELAXED) : 0u;

	if (n != 0u && n <= 16u) {
		(void)snprintf(b, sizeof(b), "N681B tex refused f=%lu %lux%lu mips=%lu type=%lu use=%lu", format, width, height, mips, type, usage);
		n10_sw_note(b);
		if (n == 1u) {
			n10_mem_list();
		}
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

/*
 * v689 (gpu-port 97.5, C39): the parts of the last command buffer, for the test tool too, in us: total, lock, pass, sync, gpu, compile, buffer
 * create. One submit thread at a time.
 */
uint64_t n10_acct[7];
static uint64_t n10_a0[7], n10_a_t[2], n10_a_us;

static void n10_acct_begin(void)
{
	if (n10_lib.slow != NULL && n10_lib.times != NULL) {
		n10_lib.slow(n10_a0);
		n10_lib.times(n10_a_t);
		n10_a_us = n10_sw_us();
	}
}

static void n10_acct_end(void)
{
	uint64_t v[7], t[2];

	if (n10_lib.slow == NULL || n10_lib.times == NULL) {
		return;
	}
	n10_acct[0] = n10_sw_us() - n10_a_us;
	n10_lib.slow(v);
	n10_lib.times(t);
	n10_acct[1] = (v[0] - n10_a0[0]) / 1000u;
	n10_acct[2] = (t[0] - n10_a_t[0]) / 1000u;
	n10_acct[3] = (t[1] - n10_a_t[1]) / 1000u;
	n10_acct[4] = (v[1] - n10_a0[1]) / 1000u;
	n10_acct[5] = (v[6] - n10_a0[6]) / 1000u;
	n10_acct[6] = (v[2] - n10_a0[2]) / 1000u;
}

void n10_sw_run_begin(void)
{
	n10_acct_begin();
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
	const uint64_t se = n10_m_live != 0u ? n10_sw_op(10u, 0u) : 0u;

	n10_ca_us = se & 0xffffffffull;
	n10_cc_n = n10_m_live != 0u && se >> 32 != 0xffffffffull ? 1u : 0u;
	n10_cc_us = n10_cc_n != 0u ? se >> 32 : 0u;
	if (n10_lib.times != NULL) {
		n10_lib.times(n10_t_lib);
	}
	if (n10_lib.slow != NULL) {
		n10_lib.slow(n10_s0);
	}
	if (n10_lib.counts != NULL) {
		n10_lib.counts(n10_c0);
	}
	n10_s0_cop = __atomic_load_n(&n10_cop_us, __ATOMIC_RELAXED);
	n10_t_us = n10_sw_us();
	n10_th0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
	if (n10_lib.kinds != NULL) {
		uint64_t k[9];

		n10_lib.kinds(k);
		n10_k0_wcpu = k[0];
	}
	__atomic_store_n(&n10_sw_since, n10_sw_ms(), __ATOMIC_RELEASE);
}

/*
 * v737 (gpu-port 277.9 items 1, 2): lines inside an "fps on" window (op 19 place 255 = its number, 0 = none), to the result text only.
 * N737L w wall/thread n=passes/draws a=create,pass change,draw_vbo,emit,blit,gpu wait,op 11 b=lock,compile,copy,sync,map,free,index,uniforms,
 * thread handover,state,textures,scanout rest; in 0.1 ms. "emit" is the rest of the draw time, so pass change, draw_vbo, state, textures are inside it.
 * N737G w gap=start to start end=last end to start arr=last end to submit (below 0: submitted while the last one ran) q=submit to start
 * cpu=process CPU since the last end; in 0.1 ms. arr large with cpu small = nothing arrived.
 * k=all threads' time in the library since the last end: buffer,texture,write,read,release,pipeline,pass,other
 */
#define N10_LONG_US     15000u
#define N10_GAP_US      25000u
static uint64_t n10_gap_start, n10_gap_end, n10_gap_cpu;
// v738 (item 8), v739 (279.8 item 6): all threads' library time by kind at the last end
static uint64_t n10_gap_k[9];

static uint64_t n10_cpu_us(void)
{
	struct timespec t = { 0, 0 };

	(void)clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// the window's number if one more of this kind of line may go out in it, else 0
static uint32_t n10_win_line(uint32_t *win, uint32_t *n, uint32_t max)
{
	const uint64_t in[2] = { 19u, 255u };
	uint64_t out[10] = { 0 };
	const uint32_t w = n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 10) == 0 ? (uint32_t)out[0] : 0u;

	if (w != *win) {
		*win = w;
		*n = 0;
	}
	return w != 0u && (*n)++ < max ? w : 0u;
}

static void n10_win_note(const char *line)
{
	const size_t len = strlen(line);

	n10m_log(n10_swconn, N10_SEL_LOG, line, len < N10_LOG_MAX ? len : N10_LOG_MAX);
}

extern int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);   // libproc; no header in the iOS SDK

// v740 (gpu-port 280.6 item 4): CPU and runnable time (mach units; runnable counts running too) of a process
static int n10_rusage(int pid, uint64_t *cpu, uint64_t *run)
{
	static int said;
	struct rusage_info_v4 ri;

	if (pid <= 0) {
		return 0;
	}
	if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) != 0) {
		if (said++ == 0) {
			char b[64];

			(void)snprintf(b, sizeof(b), "N740P rusage pid=%d errno=%d", pid, errno);
			n10_win_note(b);
		}
		return 0;
	}
	*cpu = ri.ri_user_time + ri.ri_system_time;
	*run = ri.ri_runnable_time;
	return 1;
}

void n10_sw_gap(uint64_t t0)
{
	static uint32_t win, said;

	if (!n10_bb) {
		return;
	}
	mach_timebase_info_data_t tb;

	(void)mach_timebase_info(&tb);
	const uint64_t now = n10_sw_us(), at = t0 * tb.numer / tb.denom / 1000u, last = n10_gap_start;
	uint32_t w;

	n10_gap_start = now;
	// v740: both processes' figures at every start; [0] the front app, [1] ours
	static int app_was;
	static uint64_t cpu_was[2], run_was[2];
	static int had[2];
	const int app = n10_lib.front != NULL ? (int)n10_lib.front() : 0;
	uint64_t cpu[2] = { 0, 0 }, run[2] = { 0, 0 };
	const int ok[2] = { n10_rusage(app, &cpu[0], &run[0]), n10_rusage((int)getpid(), &cpu[1], &run[1]) };
	unsigned d[2][2] = { { 0, 0 }, { 0, 0 } };      // CPU and waiting, 0.1 ms

	for (int i = 0; i < 2; i++) {
		if (ok[i] && had[i] && (i == 1 || app == app_was)) {
			const uint64_t c = (cpu[i] - cpu_was[i]) * tb.numer / tb.denom / 100000u, r = (run[i] - run_was[i]) * tb.numer / tb.denom / 100000u;

			d[i][0] = (unsigned)c;
			d[i][1] = (unsigned)(r > c ? r - c : 0u);
		}
		cpu_was[i] = cpu[i];
		run_was[i] = run[i];
		had[i] = ok[i];
	}
	app_was = app;
	if (last != 0u && n10_gap_end != 0u && now - last > N10_GAP_US && (w = n10_win_line(&win, &said, 24u)) != 0u) {
		char b[200];

		(void)snprintf(b, sizeof(b), "N737G w=%u gap=%llu end=%lld arr=%lld q=%lld cpu=%llu", w, (now - last) / 100u,
		    (long long)(now - n10_gap_end) / 100, (long long)(at - n10_gap_end) / 100, (long long)(now - at) / 100, (n10_cpu_us() - n10_gap_cpu) / 100u);
		const size_t len = strlen(b);

		if (n10_lib.kinds != NULL) {
			uint64_t k[9];

			n10_lib.kinds(k);
#define K(i) (unsigned)((k[i] - n10_gap_k[i]) / 100000u)
			(void)snprintf(b + len, sizeof(b) - len, " k=%u,%u,%u,%u,%u,%u,%u,%u", K(1), K(2), K(3), K(4), K(5), K(6), K(7), K(8));
#undef K
		}
		n10_win_note(b);
		(void)snprintf(b, sizeof(b), "N740P w=%u app=%d %u/%u bb=%u/%u", w, app, d[0][0], d[0][1], d[1][0], d[1][1]);
		n10_win_note(b);
	}
}

// v: lock, gpu wait, create, compile of n10g_slow as deltas, ns
static void n10_long_line(uint64_t us, const uint64_t m[N10_M], const uint64_t v[7], uint64_t cop)
{
	static uint32_t win, said;
	uint32_t w;

	if (us < N10_LONG_US || (w = n10_win_line(&win, &said, 24u)) == 0u) {
		return;
	}
	char b[160];
#define T(x) ((unsigned)((x) / 100u))
	(void)snprintf(b, sizeof(b), "N737L w=%u %u/%u n=%u/%u a=%u,%u,%u,%u,%u,%u,%u b=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u", w, T(us), T(n10_th_us),
	    (unsigned)m[0], (unsigned)m[1], T(v[2] / 1000u), T(m[30]), T(m[28]), T(m[14]), T(m[15]), T(v[1] / 1000u), T(m[31]), T(v[0] / 1000u),
	    T(v[6] / 1000u), T(cop), T(m[19]), T(m[10]), T(m[11]), T(m[12]), T(m[13]), T(m[9]), T(m[27]), T(m[29]), T(m[32]));
#undef T
	n10_win_note(b);
}

/* v691 (105.6): this command buffer's figures; "emit" is the rest of the draw time, mostly Mesa itself */
static void n10_measure(uint64_t us, uint64_t pass, uint64_t sync, uint64_t m[N10_M])
{
	uint64_t c[N10G_COUNTS], v[7];
	uint64_t cop = __atomic_load_n(&n10_cop_us, __ATOMIC_RELAXED), known;

	memset(m, 0, N10_M * sizeof(m[0]));
	if (n10_lib.counts == NULL || n10_lib.slow == NULL) {
		return;
	}
	n10_lib.counts(c);
	n10_lib.slow(v);
	for (uint32_t i = 0; i < N10G_COUNTS; i++) {
		c[i] -= n10_c0[i];
	}
	for (uint32_t i = 0; i < 7u; i++) {
		v[i] -= n10_s0[i];
	}
	cop = cop >= n10_s0_cop ? cop - n10_s0_cop : cop;
	m[0] = c[N10G_PASS];
	m[1] = c[N10G_DRAW];
	m[2] = c[N10G_BLIT];
	m[3] = c[N10G_JOB];
	m[4] = v[3];
	m[5] = c[N10G_TMP];
	m[6] = c[N10G_UB];
	m[7] = c[N10G_UB_COMPUTED];
	m[8] = c[N10G_UB_BYTES] >> 10;
	m[9] = c[N10G_NS_THREAD] / 1000u;
	m[10] = c[N10G_NS_MAP] / 1000u;
	m[11] = c[N10G_NS_FREE] / 1000u;
	m[12] = c[N10G_NS_INDEX] / 1000u;
	m[13] = c[N10G_NS_UBO] / 1000u;
	m[15] = c[N10G_NS_BLIT] / 1000u;
	known = (v[0] + v[1] + v[2] + v[6]) / 1000u + cop + sync + m[9] + m[10] + m[11] + m[12] + m[13] + m[15];
	known += (c[N10G_NS_SCOP] + c[N10G_NS_SC]) / 1000u;  // v708 (gpu-port 185.1): scanout is not "emit"
	m[14] = us > known ? us - known : 0u;
	m[16] = v[1] / 1000u;
	m[17] = us;
	m[18] = pass;
	m[19] = sync;
	m[20] = us > pass + sync + m[15] ? us - pass - sync - m[15] : 0u;
	m[21] = n10_ca_us;
	m[22] = c[N10G_US_HW];          // v695 (gpu-port 119.5): the GPU's own job times
	m[23] = n10_cc_us;              // v697 (129.3): the last four are printed as sums, not means
	m[24] = n10_cc_n;
	uint64_t own = c[N10G_NS_WCPU];         // v738 (item 9): without the worker's time for other threads' calls

	if (n10_lib.kinds != NULL) {
		uint64_t k[9];

		n10_lib.kinds(k);
		own = k[0] - n10_k0_wcpu;
	}
	{	// v725: standing time = wall - thread; late = the buffer was open (encode before the commit + this) for more than a frame
		const uint64_t th = (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - n10_th0 + own) / 1000u;
		uint64_t *l = n10_late[n10_cc_us + us > 16667u ? 1 : 0];

		n10_th_us = th;
		l[0]++;
		l[1] += us;
		l[2] += th;
		l[3] += c[N10G_NS_SCOP] / 1000u;
		l[4] += c[N10G_NS_MAP] / 1000u;
		l[5] += m[14];
		l[6] += c[N10G_NS_PCHG] / 1000u;
		l[7] += c[N10G_NS_VBO] / 1000u;
		l[8] += c[N10G_NS_BLIT] / 1000u;
		l[9] += sync;
	}
	m[25] = c[N10G_QF];
	m[26] = c[N10G_NS_QF] / 1000u;
	for (uint32_t i = 0; i < 6u; i++) {         // v707 / v708: state, draw_vbo, textures, pass change, scanout's kernel calls, its rest
		m[27u + i] = c[N10G_NS_STATE + i] / 1000u;
	}
	n10_long_line(us, m, v, cop);
}

/* v692 (109.4), v698: three lines with a running number; 90 pairs at most (v709), of the 300 lines the kernel takes */
static void n10_measure_line(uint32_t n, const uint64_t m[N10_M], uint32_t div)
{
	uint64_t a[N10_M];
	char b[149];
	const uint32_t k = __atomic_add_fetch(&n10_m_k, 1u, __ATOMIC_RELAXED);

	if (k > 70u) {
		return;
	}
	for (uint32_t i = 0; i < N10_M; i++) {
		a[i] = m[i] / (div != 0u ? div : 1u);
	}
	(void)snprintf(b, sizeof(b), "N692B a k=%u n=%u pass=%llu draw=%llu blit=%llu job=%llu bo=%llu ub=%llu udyn=%llu ukb=%llu ca=%llu cc=%llu cn=%llu", k, n, a[0], a[1], a[2],
	    a[3], a[4], a[6], a[7], a[8], a[21], m[24] != 0u ? m[23] / m[24] : 0u, m[24]);
	n10_sw_note(b);
	(void)snprintf(b, sizeof(b), "N692B b k=%u us=%llu pass=%llu gpu=%llu hw=%llu sync=%llu cpu=%llu map=%llu free=%llu", k, a[17], a[18], a[16],
	    a[22], a[19], a[20], a[10], a[11]);
	n10_sw_note(b);
	(void)snprintf(b, sizeof(b), "N692B c k=%u ubo=%llu emit=%llu blit=%llu qf=%llu/%llu st=%llu dv=%llu tx=%llu pc=%llu o11=%llu sc=%llu up=%llu", k, a[13], a[14], a[15], m[25],
	    m[26] / 1000u, a[27], a[28], a[29], a[30], a[31], a[32], n10_sw_us() / 1000000u);       // v708: up in s, as in N707G
	n10_sw_note(b);
}

/* v692 (109.1 item 5): groups of the library's live textures; the list is never longer than the table */
#define N10_MEM_GROUPS 96u
static struct {
	uint32_t w, h, format, usage, count;
	uint64_t bytes;
} n10_mem[N10_MEM_GROUPS];
static pthread_mutex_t n10_mem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t n10_mem_lines;

void n10_mem_texture(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint64_t bytes, int delta)
{
	uint32_t at = N10_MEM_GROUPS, i;

	if (!n10_bb) {
		return;
	}
	pthread_mutex_lock(&n10_mem_lock);
	for (i = 0; i < N10_MEM_GROUPS; i++) {
		if (n10_mem[i].count != 0u && n10_mem[i].w == w && n10_mem[i].h == h && n10_mem[i].format == format && n10_mem[i].usage == usage) {
			break;
		}
		if (n10_mem[i].count == 0u && at == N10_MEM_GROUPS) {
			at = i;
		}
	}
	if (i < N10_MEM_GROUPS) {
		n10_mem[i].count = delta > 0 ? n10_mem[i].count + 1u : n10_mem[i].count - 1u;
		n10_mem[i].bytes = delta > 0 ? n10_mem[i].bytes + bytes : n10_mem[i].count != 0u ? n10_mem[i].bytes - bytes : 0u;
	} else if (delta > 0 && at < N10_MEM_GROUPS) {
		n10_mem[at].w = w;
		n10_mem[at].h = h;
		n10_mem[at].format = format;
		n10_mem[at].usage = usage;
		n10_mem[at].count = 1u;
		n10_mem[at].bytes = bytes;
	}
	pthread_mutex_unlock(&n10_mem_lock);
	if (delta > 0) {
		n10_mem_step();
	}
}

void n10_mem_list(void)
{
	uint32_t buffers = 0, total = 0, i, k, len;
	uint64_t own = 0, last;
	uint8_t used[N10_MEM_GROUPS] = { 0 };
	char b[149];

	if (!n10_bb || n10_lib.stats == NULL || __atomic_add_fetch(&n10_mem_lines, 1u, __ATOMIC_RELAXED) > 12u) {
		return;
	}
	n10_lib.stats(&buffers, &own);
	pthread_mutex_lock(&n10_mem_lock);
	for (i = 0; i < N10_MEM_GROUPS; i++) {
		total += n10_mem[i].count;
	}
	len = (uint32_t)snprintf(b, sizeof(b), "N692B mem own=%llu n=%u", own >> 10, total);
	for (k = 0; k < 8u; k++) {
		uint32_t best = N10_MEM_GROUPS;

		last = 0;
		for (i = 0; i < N10_MEM_GROUPS; i++) {
			if (n10_mem[i].count != 0u && !used[i] && n10_mem[i].bytes >= last) {
				best = i;
				last = n10_mem[i].bytes;
			}
		}
		if (best == N10_MEM_GROUPS || len + 1u >= sizeof(b)) {
			break;
		}
		used[best] = 1u;
		len += (uint32_t)snprintf(b + len, sizeof(b) - len, " %ux%ux%u.%u:%u", n10_mem[best].w, n10_mem[best].h, n10_mem[best].format,
		    n10_mem[best].usage, n10_mem[best].count);
	}
	pthread_mutex_unlock(&n10_mem_lock);
	n10_sw_note(b);
}

// a list at each new 32 MiB of own memory
void n10_mem_step(void)
{
	static uint32_t step;
	uint32_t buffers = 0;
	uint64_t own = 0;

	if (!n10_bb || n10_lib.stats == NULL) {
		return;
	}
	n10_lib.stats(&buffers, &own);
	const uint32_t now = (uint32_t)(own >> 25);
	uint32_t old = __atomic_load_n(&step, __ATOMIC_RELAXED);

	if (now > old && __atomic_compare_exchange_n(&step, &old, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		n10_mem_list();
	}
}

// v689 (97.1): where the time of one command buffer over 100 ms went; us total, "sync" the surfaces' cache work
static void n10_sw_slow_line(uint64_t ms, uint64_t us, uint64_t sync)
{
	uint64_t v[7], part, cop = __atomic_load_n(&n10_cop_us, __ATOMIC_RELAXED);
	char b[150];

	n10_slow_max = ms > n10_slow_max ? ms : n10_slow_max;
	n10_slow_n++;
	(void)n10_sw_op(8u, (n10_slow_n < 0xffffu ? n10_slow_n : 0xffffu) | (n10_slow_max < 0xffffu ? n10_slow_max : 0xffffu) << 16);
	if (n10_slow_n > 24u) {
		return;                 // counted only; the "hist" line has the count
	}
	memcpy(v, n10_s0, sizeof(v));
	if (n10_lib.slow != NULL) {
		n10_lib.slow(v);
	}
	for (uint32_t i = 0; i < 7u; i++) {
		v[i] -= n10_s0[i];
	}
	cop = cop >= n10_s0_cop ? cop - n10_s0_cop : cop;
	part = (v[0] + v[1] + v[2] + v[6]) / 1000u + cop + sync;
	(void)snprintf(b, sizeof(b), "N689B slow n=%u ms=%llu lock=%llu draw=%llu gpu=%llu comp=%llu/%llu bo=%llu/%llu/%llu cop=%llu sync=%llu",
	    n10_slow_n, ms, v[0] / 1000u, us > part ? us - part : 0u, v[1] / 1000u, v[5], v[6] / 1000u, v[3], v[2] / 1000u, v[4] >> 10, cop, sync);
	n10_sw_note(b);
}

static void n10_sw_hist_line(void)
{
	char b[150];
	const uint32_t *s = n10_hist[0], *l = n10_hist[1];

	(void)snprintf(b, sizeof(b), "N689B hist s=%u/%u/%u/%u/%u/%u/%u/%u l=%u/%u/%u/%u/%u/%u/%u/%u slow=%u max=%llu", s[0], s[1], s[2], s[3], s[4], s[5],
	    s[6], s[7], l[0], l[1], l[2], l[3], l[4], l[5], l[6], l[7], n10_slow_n, n10_slow_max);
	n10_sw_note(b);
}

// bad(2): a command buffer with an error; bad(3), v689 (97.2): in live, ten in a row over 250 ms (not in the first 5 s); shadow has no slow stop
void n10_sw_run_end(int failed)
{
	n10_acct_end();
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

	const uint32_t live = n10_sw_state() == 3u ? 1u : 0u;
	static const uint16_t upto[N10_HIST - 1u] = { 8, 16, 33, 50, 100, 250, 1000 };        // ms
	uint32_t at = 0;

	while (at < N10_HIST - 1u && ms > upto[at]) {
		at++;
	}
	n10_hist[live][at]++;
	if (live != 0u) {       // v690 (gpu-port 101.5)
		(void)n10_sw_op(9u, (pass < 0xffffffffull ? pass : 0xffffffffull) | (sync < 0xffffffffull ? sync : 0xffffffffull) << 32);
	}
	uint64_t m[N10_M];

	n10_measure(us, pass, sync, m);
	n10_gap_end = n10_sw_us();
	n10_gap_cpu = n10_cpu_us();
	if (n10_lib.kinds != NULL) {
		n10_lib.kinds(n10_gap_k);
	}
	n10_damage_end();
	if (live != 0u) {       // v700 (gpu-port 144.3): this buffer's CPU us, cc + its own time outside the GPU waits; the kernel times the jobs
		// v707 (gpu-port 178.1 item 2): and in the high half the us this buffer was open (encode before the commit, then until now)
		const uint64_t cpu = m[23] + (m[17] > m[16] ? m[17] - m[16] : 0u), open = m[23] + m[17];
		const uint64_t th = n10_th_us / 100u < 0xfffu ? n10_th_us / 100u : 0xfffu;      // v726: 0.1 ms in bits 20..31

		(void)n10_sw_op(14u, (cpu < 0xfffffull ? cpu : 0xfffffull) | th << 20 | (open < 0xffffffffull ? open : 0xffffffffull) << 32);
	}
	if (ms > 100u) {
		n10_sw_slow_line(ms, us, sync);
		if (n10_slow_n <= 12u) {
			n10_measure_line(n10_slow_n, m, 1u);
		}
	}
	if (live != n10_m_live) {               // v692 (109.4): a mean never mixes shadow and live
		n10_m_live = live;
		n10_m_n = 0;
		memset(n10_m_sum, 0, sizeof(n10_m_sum));
		memset(n10_late, 0, sizeof(n10_late));
		if (live != 0u) {
			n10_mem_list();                 // v692 (109.1): shadow, and with it S22, is over
		}
	}
	for (uint32_t i = 0; i < N10_M; i++) {
		n10_m_sum[i] += m[i];
	}
	n10_m_n++;
	if (n10_m_n >= (live != 0u ? 70u : 200u) || run == 3u) {        // v725: 70, as there is a fourth line
		const uint64_t *a = n10_late[0], *z = n10_late[1];
		const uint64_t an = a[0] != 0u ? a[0] : 1u, zn = z[0] != 0u ? z[0] : 1u;
		char d[149];

		n10_measure_line(run, n10_m_sum, n10_m_n);
		// in / late = count, wall us, thread us, op 11-15 us, map us; a30 / a60 = buffers 27-40 ms / under 20 ms apart by redrawn area
		(void)snprintf(d, sizeof(d), "N692B d k=%u in=%llu,%llu,%llu,%llu,%llu late=%llu,%llu,%llu,%llu,%llu a30=%u,%u,%u a60=%u,%u,%u",
		    __atomic_load_n(&n10_m_k, __ATOMIC_RELAXED), a[0], a[1] / an, a[2] / an, a[3] / an, a[4] / an, z[0], z[1] / zn, z[2] / zn, z[3] / zn, z[4] / zn,
		    n10_area[0][0], n10_area[0][1], n10_area[0][2], n10_area[1][0], n10_area[1][1], n10_area[1][2]);
		if (__atomic_load_n(&n10_m_k, __ATOMIC_RELAXED) <= 70u) {
			n10_sw_note(d);
			// v726 (gpu-port 257 item 5): means of the late buffers only, us
			(void)snprintf(d, sizeof(d), "N692B e k=%u emit=%llu pc=%llu dv=%llu blit=%llu sync=%llu",
			    __atomic_load_n(&n10_m_k, __ATOMIC_RELAXED), z[5] / zn, z[6] / zn, z[7] / zn, z[8] / zn, z[9] / zn);
			n10_sw_note(d);
		}
		memset(n10_late, 0, sizeof(n10_late));
		memset(n10_area, 0, sizeof(n10_area));
		n10_m_n = 0;
		memset(n10_m_sum, 0, sizeof(n10_m_sum));
	}
	n10_t_sum[0] += pass;
	n10_t_sum[1] += sync;
	n10_t_sum[2] += us > pass + sync + m[15] ? us - pass - sync - m[15] : 0u;      // v691: blits are their own figure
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
	if (run == 3u || run % 200u == 0u || now - n10_hist_at >= 10000u) {       // v689: at least every 10 s while buffers run
		n10_hist_at = now;
		n10_sw_hist_line();
	}
	if (failed) {
		n10_sw_bad(2u);
	} else if (now - n10_sw_start >= 5000u) {
		n10_sw_slow = live != 0u && ms > 250u ? n10_sw_slow + 1u : 0u;
		if (n10_sw_slow >= 10u) {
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
 * a texture over a surface was refused. v688 (93.3): counted by the kernel for the helper. v689 (97.2): LIVE: a surface of the display's size stops
 * at once (bad(5)), a smaller one is only listed (v724: the display's own surfaces are known by their id). SHADOW: listed, no stop; one of the display's size is counted apart and fails S22.
 */
void n10_sw_refused(uint32_t stage, uint32_t format, uint32_t width, uint32_t height, uint32_t row, uint32_t planes, uint32_t usage,
    uint32_t type, uint32_t levels, uint32_t sid)
{
	char b[160];

	if (!n10_bb) {
		return;
	}
	{
		// v724 (gpu-port 250.1 item 6): one line per distinct kind (size, row, why), 32 kinds at most
		static uint64_t kind[32];
		static uint32_t kinds;
		uint32_t why = 0u, i = 0u;

		if (stage == 3u) {      // the kernel's reason for its last refused import (selector 13, the low byte)
			const uint64_t in[2] = { 3u, 0u };
			uint64_t out[10] = { 0 };

			why = n10m_call(n10_swconn, N10_SEL_SWITCH, in, 2, out, 10) == 0 ? (uint32_t)out[7] & 0xffu : 0u;
		}
		const uint64_t key = 1ull << 63 | (uint64_t)width << 44 | (uint64_t)height << 28 | (uint64_t)(row & 0xffffu) << 12 | (uint64_t)(stage & 15u) << 8 | why;
		const uint32_t n = __atomic_load_n(&kinds, __ATOMIC_RELAXED);

		while (i < n && i < 32u && __atomic_load_n(&kind[i], __ATOMIC_RELAXED) != key) {
			i++;
		}
		if (i == n && n < 32u) {
			__atomic_store_n(&kind[n], key, __ATOMIC_RELAXED);
			__atomic_store_n(&kinds, n + 1u, __ATOMIC_RELAXED);
			(void)snprintf(b, sizeof(b), "N695B import refused stage=%u f=%u %ux%u row=%u planes=%u usage=%u type=%u levels=%u why=%u id=%u", stage,
			    format, width, height, row, planes, usage, type, levels, why, sid);
			n10_sw_note(b);
		}
	}
	// v724 (gpu-port 250.1 item 4): the display's own surfaces are the ones SwapEnd shows (selector 13 op 16); none known: a target with row 4608
	const uint64_t ask[2] = { 16u, sid };
	uint64_t shown[10] = { 0 };
	const bool known = n10m_call(n10_swconn, N10_SEL_SWITCH, ask, 2, shown, 10) == 0 && shown[1] != 0u;
	const uint32_t disp = planes == 0u && (format == 80u || format == 81u) &&
	    (known ? shown[0] != 0u : width == 1125u && height == 2436u && row == 4608u && (usage & 4u) != 0u) ? 1u : 0u;

	(void)n10_sw_op(7u, disp);
	if (disp != 0u && n10_sw_state() == 3u) {
		if (n10_lib.drain != NULL) {
			n10_lib.drain();        // v695 (119.3): before the switch stops
		}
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
