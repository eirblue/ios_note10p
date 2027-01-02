/*
 * v668 (GPU design 25.7): the test of the GPU user client, built into n10bthelper (the only file of the system volume that is replaced) and run as
 * "n10bthelper gpu": ladder T (three rounds: polling, interrupts, interrupts + clock) and ladder P (the system LLVM, in a child "n10bthelper gpup").
 * v669 (GPU design 28): one T round, then ladders L and X in children, ladder F (the first fragment job) here, ladder X6, end.
 * Result lines start with "N668" and go to fd 2 (the kernel copies them to its log) and, while a connection is open, to the result text (LOG).
 * v670 (GPU design 31.9): one T round, ladder D (child "gpud", n10gpud.c), step X7, end; L, X3-X6 and F passed in v669 and are not run.
 * v671 (GPU design 34.9): one T round, ladder D (19 variants, every scene, the repeat), one T round under the chosen tune, step X8, end.
 * v673 (GPU design 38.5): T round, ladder D part one (child "gpud 1 36"), step X8, ladder D part two (child "gpud 37 51"), T round, end; before
 * each part the parent puts the mode and the default tune back.
 * With -DN10T_HOST the transport functions come from the host test.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10_gpu_job.h"
#include "n10_gpu_frag.h"
#include "n10gputest.h"

#define VA_JOB          0x10000000ull
#define VA_DATA         0x10001000ull
#define VA_HOLE         0x10002000ull
#define VA_LARGE        0x10200000ull
#define LARGE_BYTES     0x200000u
#define FILL            0x5a5a5a5au
#define IMM64           0x0123456789abcdefull
#define IMM32           0xcafef00du
#define WV_CYCLE        1u
#define WV_ZERO         3u
#define WV_IMM32        6u
#define WV_IMM64        7u
#define POST_MANDATORY  0x806Fu
#define POST_IRQ        ((1u << 14) | (1u << 17))
#define POST_CLOCK      (1u << 16)
#define POST_SLOT0      (1u << 19)

/* the step bits of a round's masks, in the order of the design's table */
enum { T1, T2, T3, T4, T5, T5B, T6, T7, T7B, T8, T9, T10 };

struct tbuf {
	uint64_t h, va;
	uint8_t *p;
};
struct tctx {
	uint32_t conn, pass, fail, jobs;
	struct tbuf job, data, large;
};

#define say n10g_say

/* v681 (design 67.1 item 5): what a child's own lines said: bit 0 "ok=1" seen, bit 1 "ok=0" seen */
static uint32_t t_seen;

void
n10t_see(const char *line)
{
	if (strncmp(line, "N680PX", 6) == 0 || strncmp(line, "N668X8 t", 8) == 0) {
		return;                 /* lines of detail, not results */
	}
	if (strstr(line, " ok=1") != NULL) {
		t_seen |= 1u;
	}
	if (strstr(line, " ok=0") != NULL) {
		t_seen |= 2u;
	}
}

/* the exit code of a test child: 0 only with a result line that said ok and none that said not */
int
n10t_verdict(int rc)
{
	return rc != 0 ? rc : t_seen == 1u ? 0 : 1;
}

void
say(uint32_t conn, const char *fmt, ...)
{
	char b[N10_LOG_MAX + 2];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, N10_LOG_MAX - 1u, fmt, ap);           /* a line is at most 119 bytes with its newline */
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)N10_LOG_MAX - 2) {
		n = (int)N10_LOG_MAX - 2;
	}
	for (int i = 0; i < n; i++) {
		if (b[i] < 0x20 || b[i] > 0x7e) {
			b[i] = ' ';
		}
	}
	n10t_see(b);
	if (conn != 0) {
		(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)n);
	}
	b[n] = '\n';
	n10t_print(b, (size_t)n + 1u);
}

static int
param(uint32_t conn, uint64_t id, uint64_t *v)
{
	*v = 0;
	return n10t_call(conn, N10_SEL_PARAM, &id, 1, v, 1, NULL, 0);
}

static int
stats(uint32_t conn, uint64_t s[N10_STATS])
{
	memset(s, 0, N10_STATS * sizeof(s[0]));
	return n10t_call(conn, N10_SEL_STATS, NULL, 0, s, N10_STATS, NULL, 0);
}

static int
mode(uint32_t conn, uint64_t want)
{
	uint64_t got = 0;

	return n10t_call(conn, N10_SEL_MODE, &want, 1, &got, 1, NULL, 0);
}

static int
buf_new(uint32_t conn, uint32_t bytes, uint64_t hint, struct tbuf *b)
{
	uint64_t in[3] = { bytes, 0, hint }, out[2] = { 0, 0 };

	b->p = NULL;
	if (n10t_call(conn, N10_SEL_BO_CREATE, in, 3, out, 2, NULL, 0) != 0) {
		return 0;
	}
	b->h = out[0];
	b->va = out[1];
	b->p = n10t_map(conn, (uint32_t)out[0], bytes);
	return b->p != NULL && b->va == hint;
}

/* 1 = the job finished with a status; r = status, slot or fault status, fault address low, high */
static int
run_ms(struct tctx *t, uint32_t conn, uint64_t jc, uint32_t slot, uint32_t ms, uint64_t r[4])
{
	uint64_t in[2] = { jc, slot }, id = 0, w[2];

	memset(r, 0, 4 * sizeof(r[0]));
	r[0] = N10_ST_PENDING;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (n10t_call(conn, N10_SEL_SUBMIT, in, 2, &id, 1, NULL, 0) != 0) {
		return 0;
	}
	t->jobs++;
	w[0] = id;
	w[1] = ms;
	if (n10t_call(conn, N10_SEL_WAIT, w, 2, r, 4, NULL, 0) != 0) {
		return 0;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return r[0] != N10_ST_PENDING;
}

static int
run(struct tctx *t, uint32_t conn, uint64_t jc, uint32_t slot, uint64_t r[4])
{
	return run_ms(t, conn, jc, slot, 5000u, r);
}

static uint32_t *
job_at(const struct tbuf *job, uint32_t off)
{
	return (uint32_t *)(void *)(job->p + off);
}

static uint64_t
r64(const uint8_t *p)
{
	return *(const volatile uint64_t *)(const void *)p;
}

static uint32_t
r32(const uint8_t *p)
{
	return *(const volatile uint32_t *)(const void *)p;
}

static void
fill(uint8_t *p, uint32_t bytes, uint32_t v)
{
	for (uint32_t i = 0; i < bytes / 4u; i++) {
		((volatile uint32_t *)(void *)p)[i] = v + i;
	}
}

static int
check(const uint8_t *p, uint32_t bytes, uint32_t v)
{
	for (uint32_t i = 0; i < bytes / 4u; i++) {
		if (((const volatile uint32_t *)(const void *)p)[i] != v + i) {
			return 0;
		}
	}
	return 1;
}

/* a null job on slot 1 at job+off: status 0 and the header's exception word 1 */
static int
null_job(struct tctx *t, uint32_t conn, const struct tbuf *job, uint32_t off)
{
	uint64_t r[4];

	n10_job_null(job_at(job, off), 1u, 0u);
	return run(t, conn, job->va + off, 1u, r) && r[0] == N10_ST_DONE && job_at(job, off)[0] == 1u;
}

static void
step(struct tctx *t, uint32_t n, int ok)
{
	if (ok) {
		t->pass |= 1u << n;
	} else {
		t->fail |= 1u << n;
	}
}

static int
write_chain(struct tctx *t)
{
	const struct tbuf *j = &t->job;
	uint64_t va = t->data.va, r[4];
	uint8_t *d = t->data.p;

	fill(d, 0x200u, FILL);
	n10_job_write(job_at(j, 0x040u), 1u, j->va + 0x080u, va + 0x00u, WV_ZERO, 0u);
	n10_job_write(job_at(j, 0x080u), 2u, j->va + 0x0c0u, va + 0x40u, WV_IMM64, IMM64);
	n10_job_write(job_at(j, 0x0c0u), 3u, j->va + 0x100u, va + 0x80u, WV_IMM32, IMM32);
	n10_job_write(job_at(j, 0x100u), 4u, 0u, va + 0xc0u, WV_CYCLE, 0u);
	return run(t, t->conn, j->va + 0x040u, 1u, r) && r[0] == N10_ST_DONE && r64(d) == 0u && r64(d + 0x40u) == IMM64 && r32(d + 0x80u) == IMM32 &&
	       r32(d + 0xc0u) != FILL + 0xc0u / 4u;
}

/* two connections, the same addresses, different contents */
static int
two_clients(struct tctx *t, uint32_t c2)
{
	struct tbuf job2, data2;
	uint64_t r[4];

	if (c2 == 0 || !buf_new(c2, 0x1000u, VA_JOB, &job2) || !buf_new(c2, 0x1000u, VA_DATA, &data2)) {
		return 0;
	}
	fill(t->data.p, 0x200u, FILL);
	fill(data2.p, 0x200u, FILL);
	n10_job_write(job_at(&t->job, 0x040u), 1u, 0u, VA_DATA, WV_IMM32, 0x11u);
	n10_job_write(job_at(&job2, 0x040u), 1u, 0u, VA_DATA, WV_IMM32, 0x22u);
	if (!run(t, t->conn, VA_JOB + 0x040u, 1u, r) || r[0] != N10_ST_DONE || !run(t, c2, VA_JOB + 0x040u, 1u, r) || r[0] != N10_ST_DONE) {
		return 0;
	}
	return r32(t->data.p) == 0x11u && r32(data2.p) == 0x22u;
}

static void
round_t(uint32_t round, uint64_t want)
{
	struct tctx t;
	uint64_t t0 = n10t_now_ms(), s0[N10_STATS], s1[N10_STATS], v, p1, p3, r[4], got = 0, khz = 0;
	uint32_t c2, slot0;
	int ok;

	memset(&t, 0, sizeof(t));
	t.conn = n10t_open();
	step(&t, T1, t.conn != 0);
	if (t.conn == 0) {
		say(0, "N668T r=%u m=0 t=%x/%x jobs=0 ms=%u", round, t.pass, t.fail, (uint32_t)(n10t_now_ms() - t0));
		return;
	}
	(void)mode(t.conn, want);
	(void)stats(t.conn, s0);
	ok = param(t.conn, 0x000u, &v) == 0 && v == 0x72110000u;
	ok &= param(t.conn, 0x100u, &v) == 0 && v == 0x770077u;
	ok &= param(t.conn, N10_PARAM_ABI, &v) == 0 && v == N10_GPU_ABI_VERSION;
	ok &= param(t.conn, N10_PARAM_POST1, &p1) == 0 && (p1 & POST_MANDATORY) == POST_MANDATORY;
	ok &= param(t.conn, N10_PARAM_POST3, &p3) == 0 && (p3 & POST_MANDATORY) == POST_MANDATORY;
	step(&t, T2, ok);

	ok = buf_new(t.conn, 0x1000u, VA_JOB, &t.job);
	ok &= buf_new(t.conn, 0x1000u, VA_DATA, &t.data);
	ok &= buf_new(t.conn, LARGE_BYTES, VA_LARGE, &t.large);
	if (ok) {
		fill(t.data.p, 0x1000u, 0x11000000u);
		fill(t.large.p, LARGE_BYTES, 0x22000000u);
		ok = check(t.data.p, 0x1000u, 0x11000000u) && check(t.large.p, LARGE_BYTES, 0x22000000u);
	}
	step(&t, T3, ok);
	if (ok) {
		step(&t, T4, null_job(&t, t.conn, &t.job, 0x000u));
		(void)param(t.conn, N10_PARAM_MODE, &got);              /* read while powered */
		(void)param(t.conn, N10_PARAM_CLOCK_KHZ, &khz);
		step(&t, T5, write_chain(&t));
		slot0 = (p1 & POST_SLOT0) != 0 ? 1u : 0u;
		if (slot0) {
			fill(t.data.p, 0x200u, FILL);
			n10_job_null(job_at(&t.job, 0x2c0u), 1u, 0u);
			n10_job_write(job_at(&t.job, 0x300u), 1u, 0u, VA_DATA + 0x180u, WV_IMM64, IMM64);
			ok = run(&t, t.conn, VA_JOB + 0x2c0u, 0u, r) && r[0] == N10_ST_DONE;
			ok &= run(&t, t.conn, VA_JOB + 0x300u, 0u, r) && r[0] == N10_ST_DONE && r64(t.data.p + 0x180u) == IMM64;
			step(&t, T5B, ok);
		}
		n10_job_write(job_at(&t.job, 0x1c0u), 1u, 0u, VA_HOLE, WV_IMM32, IMM32);
		ok = run(&t, t.conn, VA_JOB + 0x1c0u, 1u, r) && r[0] == N10_ST_MMU_FAULT && (r[2] | r[3] << 32) == VA_HOLE;
		if (!ok) {
			say(t.conn, "N668T t7 st=%u fs=%x fa=%x", (uint32_t)r[0], (uint32_t)r[1], (uint32_t)r[2]);
		}
		ok &= null_job(&t, t.conn, &t.job, 0x200u);
		step(&t, T7, ok);
		n10_job_header(job_at(&t.job, 0x240u), 0x7fu, 1u, 0u);
		ok = run(&t, t.conn, VA_JOB + 0x240u, 1u, r) && (r[0] == N10_ST_JOB_FAULT || r[0] == N10_ST_MMU_FAULT || r[0] == N10_ST_TIMEOUT);
		say(t.conn, "N668T t7b st=%u code=%x", (uint32_t)r[0], (uint32_t)r[1]);
		ok &= null_job(&t, t.conn, &t.job, 0x200u);
		step(&t, T7B, ok);
		c2 = n10t_open();
		step(&t, T8, two_clients(&t, c2));
		if (c2 != 0) {
			n10t_close(c2);
		}
	}
	/* T9: the last close powers off; a new connection powers on again */
	n10t_close(t.conn);
	t.conn = n10t_open();
	ok = t.conn != 0 && buf_new(t.conn, 0x1000u, VA_JOB, &t.job) && null_job(&t, t.conn, &t.job, 0x000u);
	if (t.conn != 0) {
		n10t_close(t.conn);
	}
	step(&t, T9, ok);
	t.conn = n10t_open();
	ok = t.conn != 0 && stats(t.conn, s1) == 0 && s1[N10_STAT_POWER] - s0[N10_STAT_POWER] == 2u;
	if (ok) {
		uint64_t dj = s1[N10_STAT_IRQ_JOB] - s0[N10_STAT_IRQ_JOB], done = s1[N10_STAT_DONE] - s0[N10_STAT_DONE];
		uint64_t di = dj + s1[N10_STAT_IRQ_MMU] - s0[N10_STAT_IRQ_MMU] + s1[N10_STAT_IRQ_GPU] - s0[N10_STAT_IRQ_GPU];

		if (want == 0u) {
			ok = di == 0u;
		} else {
			ok = dj >= done && s1[N10_STAT_SPURIOUS] == s0[N10_STAT_SPURIOUS] && s1[N10_STAT_STORM] == 0u &&
			    s1[N10_STAT_LATE] - s0[N10_STAT_LATE] <= 1u && got == want;
		}
		if ((want & N10_MODE_CLOCK) != 0u) {
			ok &= khz >= 140000u && khz <= 172000u;
		}
	}
	step(&t, T10, ok);
	say(t.conn, "N668T r=%u m=%x t=%x/%x jobs=%u ms=%u", round, (uint32_t)got, t.pass, t.fail, t.jobs, (uint32_t)(n10t_now_ms() - t0));
	if (t.conn != 0) {
		n10t_close(t.conn);
	}
}

/*
 * v669 (28.3): a ladder in a child. A child that died in step s says so itself and exits 64 + s: the ladder starts again at s + 1, at most
 * twice, and not when s is below the step it was started at (a prerequisite died again). Returns 1 when a child exited 0.
 */
static int
ladder(const char *mode_arg, char tag, uint32_t first, uint32_t last, uint32_t how, uint32_t limit_ms)
{
	uint32_t s = first, restarts = 0;

	for (;;) {
		char a_start[12], a_last[12], a_how[12];
		const char *argv[] = { "n10bthelper", mode_arg, a_start, NULL, NULL, NULL };
		uint32_t step;
		int code = 0, r;

		(void)snprintf(a_start, sizeof(a_start), "%u", s);
		if (tag == 'X' || tag == 'D') {
			(void)snprintf(a_last, sizeof(a_last), "%u", last);
			argv[3] = a_last;
		}
		if (tag == 'X') {
			(void)snprintf(a_how, sizeof(a_how), "%u", how);
			argv[4] = a_how;
		}
		r = n10t_child(argv, limit_ms, &code);
		if (r == N10T_SPAWN) {
			say(0, "N668%c die spawn", tag);
		} else if (r == N10T_SIGNAL) {
			say(0, "N668%c die sig=%d", tag, code);
		} else if (r == N10T_TIMEOUT) {
			say(0, "N668%c die timeout", tag);
		}
		if (r != N10T_EXIT) {
			return 0;
		}
		if (code == 0) {
			return 1;
		}
		if (code < 64) {
			return 0;
		}
		step = (uint32_t)code - 64u;
		if (step < s || step >= last || restarts >= 2u) {
			return 0;
		}
		restarts++;
		s = step + 1u;
	}
}

/* ---- v669 (28.5): ladder F, a fragment job that only clears, through the kernel interface ---- */
#define VA_FRAG         0x10400000ull
#define FRAG_BYTES      0x6000u
#define FRAG_TARGET     0x2000u         /* pages 2..5: 64 x 64, stride 256 */
#define FRAG_C1         0xff332211u
#define FRAG_C2         0xff665544u

static void
log_words(uint32_t conn, const char *what, const uint32_t *page)
{
	const uint32_t *j = page + N10_FR_JOB / 4u, *f = page + N10_FR_FBD / 4u, *r = page + N10_FR_RT / 4u;
	char b[N10_LOG_MAX];
	int n;

#define LOG_LINE(...) do { \
		n = snprintf(b, sizeof(b), __VA_ARGS__); \
		if (n > 0) { \
			(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)(n < (int)sizeof(b) - 1 ? n : (int)sizeof(b) - 1)); \
		} \
	} while (0)
	LOG_LINE("N668F %s job hdr0=%08x w4=%08x w9=%08x w10=%08x w11=%08x", what, j[0], j[4], j[9], j[10], j[11]);
	LOG_LINE("N668F %s fbd w4=%08x w5=%08x w8=%08x w10=%08x w11=%08x w12=%08x", what, f[4], f[5], f[8], f[10], f[11], f[12]);
	LOG_LINE("N668F %s rt w0=%08x w1=%08x w8=%08x w9=%08x w10=%08x w12=%08x", what, r[0], r[1], r[8], r[9], r[10], r[12]);
#undef LOG_LINE
}

/* one run of the ladder in the service's mode; 1 = F1 passed */
static int
ladder_f_run(uint32_t conn)
{
	struct tctx t;
	struct tbuf b;
	uint64_t r[4], s0[N10_STATS], s1[N10_STATS], m = 0, t0;
	uint32_t pass = 0, fail = 0, st1 = 9u, st2 = 9u, code = 0, fa = 0, px1 = 0, px2 = 0, bad = 0, bad_at = 0, us1 = 0, us2 = 0;
	int have_s0, f1 = 0;

	memset(&t, 0, sizeof(t));
	t.conn = conn;
	/* F0: create and map, a null job on slot 0 */
	if (buf_new(conn, FRAG_BYTES, VA_FRAG, &b)) {
		n10_job_null(job_at(&b, 0x1000u), 1u, 0u);
		step(&t, 0, run_ms(&t, conn, VA_FRAG + 0x1000u, 0u, 2000u, r) && r[0] == N10_ST_DONE);
	} else {
		step(&t, 0, 0);
	}
	(void)param(conn, N10_PARAM_MODE, &m);
	have_s0 = stats(conn, s0) == 0;
	if ((t.pass & 1u) != 0u) {
		volatile uint32_t *px = (volatile uint32_t *)(void *)(b.p + FRAG_TARGET);
		uint32_t i;

		/* F1: 64 x 64 */
		for (i = 0; i < 4096u; i++) {
			px[i] = 0x5a5a5a5au;
		}
		(void)n10_frag_clear(job_at(&b, 0u), VA_FRAG, VA_FRAG + FRAG_TARGET, 256u, 64u, 64u, FRAG_C1);
		t0 = n10t_now_us();
		if (run_ms(&t, conn, VA_FRAG, 0u, 2000u, r)) {
			st1 = (uint32_t)r[0];
		} else {
			st1 = 255u;
		}
		us1 = (uint32_t)(n10t_now_us() - t0);
		if (st1 != N10_ST_DONE) {
			code = (uint32_t)r[1];
			fa = (uint32_t)r[2];
		}
		for (i = 0; i < 4096u; i++) {
			if (px[i] == FRAG_C1) {
				px1++;
			} else if (bad_at == 0u) {
				bad = px[i];
				bad_at = i * 4u + 1u;
			}
		}
		log_words(conn, "f1", job_at(&b, 0u));
		f1 = st1 == N10_ST_DONE && px1 == 4096u;
		step(&t, 1, f1);
		/* F2: 48 x 32 on top, only after a good F1 status */
		if (st1 == N10_ST_DONE) {
			uint32_t out = 0;

			(void)n10_frag_clear(job_at(&b, 0x1000u), VA_FRAG + 0x1000u, VA_FRAG + FRAG_TARGET, 256u, 48u, 32u, FRAG_C2);
			t0 = n10t_now_us();
			if (run_ms(&t, conn, VA_FRAG + 0x1000u, 0u, 2000u, r)) {
				st2 = (uint32_t)r[0];
			} else {
				st2 = 255u;
			}
			us2 = (uint32_t)(n10t_now_us() - t0);
			if (st2 != N10_ST_DONE && code == 0u) {
				code = (uint32_t)r[1];
				fa = (uint32_t)r[2];
			}
			for (i = 0; i < 4096u; i++) {
				if (i % 64u < 48u && i / 64u < 32u) {
					px2 += px[i] == FRAG_C2 ? 1u : 0u;
				} else {
					out += px[i] == FRAG_C1 ? 1u : 0u;
				}
			}
			log_words(conn, "f2", job_at(&b, 0x1000u));
			step(&t, 2, st2 == N10_ST_DONE && px2 == 1536u && out == 2560u);
		}
	}
	/* F3: no fault and no reset over F1 and F2 */
	step(&t, 3, have_s0 && stats(conn, s1) == 0 && s1[N10_STAT_JOBFAULT] == s0[N10_STAT_JOBFAULT] &&
	    s1[N10_STAT_MMUFAULT] == s0[N10_STAT_MMUFAULT] && s1[N10_STAT_RESETS] == s0[N10_STAT_RESETS]);
	pass = t.pass;
	fail = t.fail;
	say(conn, "N668F f=%x/%x m=%x st=%u/%u code=%x fa=%x px=%u/%u bad=%x@%x us=%u/%u", pass, fail, (uint32_t)m, st1, st2, code, fa, px1, px2,
	    bad, bad_at != 0u ? bad_at - 1u : 0u, us1, us2);
	return f1;
}

/* in the service's mode; once more in mode 0 (26 MHz, polling) if F1 failed there (passed in v669: kept, not run since v670) */
static int __attribute__((unused))
ladder_f(void)
{
	uint32_t conn = n10t_open();
	uint64_t m = 0;
	int ok = 0;

	if (conn == 0) {
		say(0, "N668F f=0/1 open");
		return 0;
	}
	ok = ladder_f_run(conn);
	(void)param(conn, N10_PARAM_MODE, &m);
	n10t_close(conn);
	if (!ok && m != 0u) {
		conn = n10t_open();
		if (conn != 0) {
			(void)mode(conn, 0);
			ok = ladder_f_run(conn);
			n10t_close(conn);
		}
	}
	return ok;
}

/* v673 (design 38.5): the mode and the default tune again, with no buffer alive (no power-on); a child that died leaves neither behind */
static void
settle(uint64_t want)
{
	uint32_t conn = n10t_open();
	uint64_t tune = N10_TUNE_DEFAULT, got = 0;

	if (conn != 0) {
		(void)mode(conn, want);
		(void)n10t_call(conn, N10_SEL_TUNE, &tune, 1, &got, 1, NULL, 0);
		n10t_close(conn);
	}
}

/*
 * v680 (design 62.1): every part is one child, and each child leaves one line through the connection, whatever it did. No part decides
 * whether another runs. The list stops only when the service cannot be opened or the time budget is used.
 */
#define T_BUDGET_MS     150000u         /* no new child after this much test time */

struct t_part { char tag; const char *mode_arg; uint8_t num; };

static const struct t_part t_plan[] = {
	/*
	 * v697 (gpu-port 129.4): the job queue (C48 a-f) and the kept buffers (C42, which live needs). C43 and C47 passed in v696 and their code is
	 * unchanged: not run. C38, C40 and X9 passed in v690..v694: carried, not run.
	 */
	/* v699: C49 (the L2 copy), it does not gate live. v700: C51 (surface references, 143.1) is new, not a gate; C50 passed in v699, not run */
	/* v702 (155): C51 and C53 passed in v701, their code is unchanged: not run. C52 (L3 completion handlers) is new, not a gate */
	/* v706 (173.3): C48, C42, C49 passed in v705, their code is unchanged: carried, not run. C52 and C54 stay: "gpu l3 on" needs them */
	{ 'C', "gpuc", 52 }, { 'C', "gpuc", 54 },
};

#define T_TOP           433000u         /* the level C41 passed in v690 */
static uint32_t t_new;                  /* C38 bit 0, C40 bit 1, C42 bit 2, v696: C48 bit 3: live needs all four */
static int t_passed;                    /* the last part passed */
static int t_c49;                       /* v699: the L2 copy was right: "gpu l2 on" is taken only then */
static uint32_t t_l3;                   /* v703: C52 (bit 0) and C54 (bit 1) passed: "gpu l3 on" is taken only then */

/* job and MMU faults of the service since boot; -1 = it cannot be opened */
static int64_t
faults(void)
{
	uint64_t st[N10_STATS] = { 0 };
	uint32_t conn = n10t_open();

	if (conn == 0) {
		return -1;
	}
	(void)stats(conn, st);
	n10t_close(conn);
	return (int64_t)(st[N10_STAT_JOBFAULT] + st[N10_STAT_MMUFAULT]);
}

static uint32_t t_retries;

/* v681 (design 67.2): the parts the arm needs, all with rc=0 in this boot: K1, C8, C9, recovery, S1-S5, X8 f1-f6, X9; v684: C30 and X10; v685: C32..C34 and X11 */
static const struct t_part sw_need[] = {
	{ 'S', "gpuc", 16 }, { 'S', "gpuc", 17 }, { 'S', "gpuc", 18 }, { 'S', "gpuc", 19 }, { 'K', "gpuc", 11 }, { 'C', "gpuc", 8 },
	{ 'C', "gpuc", 9 }, { 'C', "gpuc", 21 }, { 'X', "gpux", 1 }, { 'X', "gpux", 2 }, { 'X', "gpux", 3 }, { 'X', "gpux", 4 },
	{ 'X', "gpux", 5 }, { 'X', "gpux", 6 }, { 'X', "gpux", 9 }, { 'C', "gpuc", 30 }, { 'X', "gpux", 10 },
	{ 'C', "gpuc", 32 }, { 'C', "gpuc", 33 }, { 'C', "gpuc", 34 }, { 'X', "gpux", 11 },
};
#define SW_S1_S5        0xfu
#define SW_NEED         0x1fffffu
/* v695: all carried (S1-S4 and C32 passed in v688, X9 in v694, the rest in v687), not run */
#define SW_CARRIED      0x001fffffu
static uint32_t t_good;
/* v683 (75.1 item 8): live also needs C22..C25 and C27..C29 (X5 is among the parts of the arm) */
static const uint8_t sw_live[] = { 22, 23, 24, 25, 27, 28, 29, 35 };       /* v687 (88.3): also C35 */
#define SW_LIVE_NEED    0xffu
#define SW_LIVE_CARRIED 0xffu                   /* v688: all passed in v687 (C25, C27 in v683), their code is unchanged */
static uint32_t t_live;

/* runs one part; 0 = the service is gone */
static int
t_one(const struct t_part *p, uint64_t want)
{
	char num[4];
	const char *argv[] = { "n10bthelper", p->mode_arg, num, NULL, NULL, NULL, NULL };
	const int64_t before = faults();
	const uint64_t t0 = n10t_now_ms();
	int64_t after;
	uint32_t conn;
	int code = 0, r, again = 0;

	if (before < 0) {
		return 0;
	}
	(void)snprintf(num, sizeof(num), "%u", p->num);
	if (p->tag == 'X') {            /* "gpux 8 <frame> 1 [stubs]": one frame of X8, 9 = X9, 10 = X10, 11 = X11 */
		argv[2] = "8";
		argv[3] = num;
		argv[4] = "1";
	}
	r = n10t_child(argv, 60000u, &code);
	/* v674 (design 43.5): an X8 child that died in the renderer runs once more, with stubs. v680: three such runs at most (result text) */
	if (p->tag == 'X' && p->num < 10u && t_retries < 3u && ((r == N10T_EXIT && (code == 64 + 9 || code == 81)) || r == N10T_SIGNAL || r == N10T_TIMEOUT)) {
		t_retries++;
		again = 1;                              /* v682 (71.3): the retry runs with stubs and mrt=0 and never counts for the arm */
		argv[5] = "1";
		r = n10t_child(argv, 60000u, &code);
	}
	t_passed = !again && r == N10T_EXIT && code == 0;
	if (t_passed && p->tag == 'C' && (p->num == 38u || p->num == 40u || p->num == 42u || p->num == 48u)) {
		t_new |= p->num == 38u ? 1u : p->num == 40u ? 2u : p->num == 42u ? 4u : 8u;
	}
	for (uint32_t i = 0; !again && r == N10T_EXIT && code == 0 && i < sizeof(sw_need) / sizeof(sw_need[0]); i++) {
		if (sw_need[i].tag == p->tag && sw_need[i].num == p->num) {
			t_good |= 1u << i;
		}
	}
	if (!again && r == N10T_EXIT && code == 0 && p->tag == 'C' && p->num == 49u) {
		t_c49 = 1;
	}
	if (!again && r == N10T_EXIT && code == 0 && p->tag == 'C' && (p->num == 52u || p->num == 54u)) {
		t_l3 |= p->num == 52u ? 1u : 2u;
	}
	for (uint32_t i = 0; !again && r == N10T_EXIT && code == 0 && p->tag == 'C' && i < sizeof(sw_live); i++) {
		if (sw_live[i] == p->num) {
			t_live |= 1u << i;
		}
	}
	settle(want);
	after = faults();
	conn = n10t_open();
	say(conn, "N668T part=%c%u rc=%d sig=%d flt=+%u ms=%u", p->tag, p->num,
	    r == N10T_EXIT ? code : r == N10T_TIMEOUT ? -2 : r == N10T_SPAWN ? -3 : -1, r == N10T_SIGNAL ? code : 0,
	    after > before ? (uint32_t)(after - before) : 0u, (uint32_t)(n10t_now_ms() - t0));
	if (conn != 0) {
		n10t_close(conn);
	}
	return conn != 0;
}

/* v690 (101.2): a part the arm or live needs; it is run a second time after 5 s when it fails */
static int
t_needed(const struct t_part *p)
{
	for (uint32_t i = 0; i < sizeof(sw_need) / sizeof(sw_need[0]); i++) {
		if (sw_need[i].tag == p->tag && sw_need[i].num == p->num) {
			return 1;
		}
	}
	return p->tag == 'C' && (p->num == 38u || p->num == 40u || p->num == 42u);
}

static int
t_run(const struct t_part *p, uint64_t want)
{
	int alive = t_one(p, want);

	if (alive && !t_passed && t_needed(p)) {
		n10t_sleep_ms(5000);
		alive = t_one(p, want);
	}
	return alive;
}

/* v722: what live needs without a part run in this boot, and what "gpu clk top" may ask for */
static void
carried(void)
{
	t_good = SW_CARRIED;
	t_live = SW_LIVE_CARRIED;
	t_new = 15u;                            /* v695: C38 and C40 carried; v706: C42 and C48 too */
	t_c49 = 1;                              /* v706: carried */
	{       /* v691: what "gpu clk top" may ask for */
		const uint32_t conn = n10t_open();
		const uint64_t top[2] = { N10_CLK_TOP, T_TOP };
		uint64_t out[5] = { 0 };

		if (conn != 0) {
			(void)n10t_call(conn, N10_SEL_CLOCK, top, 2, out, 5, NULL, 0);
			n10t_close(conn);
		}
	}
}

#define N722_TESTS      0       /* v722: 1 = the ladders of the builds before run again */

/* the list; *ran and *planned for the end line */
static void
t_parts(uint64_t want, uint32_t *ran, uint32_t *planned)
{
	const uint32_t n = sizeof(t_plan) / sizeof(t_plan[0]);
	const uint64_t t0 = n10t_now_ms();
	char left[N10_LOG_MAX] = "";
	size_t len = 0;
	int alive = 1;

	*ran = 0;
	*planned = n;
	t_retries = 0;
	carried();
	for (uint32_t i = 0; i < n; i++) {
		const struct t_part *p = &t_plan[i];
		int skip = !alive || n10t_now_ms() - t0 >= T_BUDGET_MS;

		if (!skip) {
			alive = t_run(p, want);
			*ran += alive ? 1u : 0u;
			skip = !alive;
		}
		if (skip && len + 6u < sizeof(left) - 20u) {
			len += (size_t)snprintf(left + len, sizeof(left) - len, " %c%u", p->tag, p->num);
		}
	}
	if (len != 0) {
		const uint32_t conn = n10t_open();

		say(conn, "N668T left (%s):%s", alive ? "time" : "no service", left);
		if (conn != 0) {
			n10t_close(conn);
		}
	}
}

/*
 * v681 (GPU design 67.2, 67.4): backboardd on the GPU, S20-S24 (v723: S25 dropped). The state is the kernel's (selector 13); every way out ends in OFF =
 * software. v722 (242): the helper starts it by itself once home is up; "gpu done" or the marker file of a start that did not end keeps software.
 */
#define SW_W            282u                    /* every 4th pixel of every 4th row of 1125 x 2436 */
#define SW_H            609u
#define SW_CLOCK_ROWS   150u                    /* status bar, clock and date: left out of the comparisons */
#define N722_MARK_MS    60000u                  /* v722: this long in LIVE and the start marker goes */
#define N722_COOL_C     80u                     /* v722: no start at or above this SoC temperature; waited for without a limit */
#define VA_SHOT         0x10600000ull
#define SW_SHADOW_MS    5000u                    /* v687 (88.2): S21 only if still in shadow this long after the client opened */

enum { SW_ARM = 1, SW_LIVE, SW_STATUS, SW_BAD, SW_SHOT, SW_OFF };
#define SW_REQ_DONE     8u                      /* v687: the console's "gpu done" */
struct sw_st { uint32_t state, reason, held, shown, req, ref, own, surf, slow, disp; uint64_t bytes, high; };     /* v688: ref = why | n << 8, own, surf in KB; v689: slow = count | longest ms << 16, disp = refused surfaces of the display's size */

static uint32_t sw_a[SW_W * SW_H], sw_b[SW_W * SW_H], sw_c[SW_W * SW_H];
static int sw_mode2;                            /* v693: not interrupt and clock mode (3) */

static int
sw_op(uint32_t conn, uint64_t op, uint64_t arg, struct sw_st *s)
{
	const uint64_t in[2] = { op, arg };
	uint64_t out[10] = { 0 };
	const int r = n10t_call(conn, N10_SEL_SWITCH, in, 2, out, 10, NULL, 0);

	if (s != NULL && r == 0) {
		s->state = (uint32_t)out[0];
		s->reason = (uint32_t)out[1];
		s->held = (uint32_t)out[2];
		s->shown = (uint32_t)out[3];
		s->bytes = out[4];
		s->high = out[5];
		s->req = (uint32_t)out[6];
		s->ref = (uint32_t)out[7];
		s->own = (uint32_t)out[8];
		s->surf = (uint32_t)(out[8] >> 32);
		s->slow = (uint32_t)out[9];
		s->disp = (uint32_t)(out[9] >> 32);
	}
	return r;
}

/* v699 (gpu-port 134): selector 13 op 13: arg 0 off, 1 on, 2 the compares (v701: three), 3 read; out: on | dead << 1, flips, CPU copies, compares, bad, why ended */
static void
sw_l2(uint32_t conn, uint64_t arg, uint64_t o[10])
{
	const uint64_t in[2] = { 13u, arg };
	uint64_t out[10] = { 0 };

	(void)n10t_call(conn, N10_SEL_SWITCH, in, 2, out, 10, NULL, 0);
	memcpy(o, out, sizeof(out));
}

/* the console's "gpu l2 on|off" (request bits 16, 32), passed on; "on" also starts S26's three compares */
static void
sw_l2_asked(uint32_t conn, uint32_t req, int *s26, int *s27)
{
	uint64_t o[10];

	if ((req & 16u) != 0 && !t_c49) {
		sw_l2(conn, 0u, o);             /* clears the request */
		say(conn, "N699L refused c49");
	} else if ((req & 16u) != 0) {
		sw_l2(conn, 1u, o);
		if (!*s26) {
			sw_l2(conn, 2u, o);
			*s26 = 1;
		}
		say(conn, "N699L on=%u dead=%u", (uint32_t)o[0] & 1u, (uint32_t)o[0] >> 1);
	} else if ((req & 32u) != 0) {
		sw_l2(conn, 0u, o);
		say(conn, "N699L on=%u dead=%u", (uint32_t)o[0] & 1u, (uint32_t)o[0] >> 1);
	}
	/* v703 (160.2): "gpu l3 on|off" (request bits 64, 128); the kernel takes "on" only with L2 alive; v709: after L2's */
	if ((req & 64u) != 0 && t_l3 != 3u) {
		sw_l2(conn, 5u, o);             /* clears the request */
		say(conn, "N703L refused c52=%u c54=%u", t_l3 & 1u, t_l3 >> 1);
	} else if ((req & 64u) != 0) {
		sw_l2(conn, 4u, o);
		*s27 |= (int)(o[6] & 1u);
		say(conn, "N703L on=%u off=%u", (uint32_t)o[6] & 1u, (uint32_t)o[6] >> 1);
	} else if ((req & 128u) != 0) {
		sw_l2(conn, 5u, o);
		say(conn, "N703L on=%u off=%u", (uint32_t)o[6] & 1u, (uint32_t)o[6] >> 1);
	}
}

/* v709 (gpu-port 190.2): L2, then L3, on by themselves while LIVE is held; 0 = as v708. Only the helper knows the test results */
#define N709_DEFAULTS   1
static uint32_t sw_off;                         /* "gpu l2 off" (32) / "gpu l3 off" (128) seen: final for this boot */
struct sw_def { int l2, l3; };                  /* 0 not yet, 1 on, 2 ended */

static void
sw_note_d(uint32_t conn, uint32_t l, const char *what, const char *why)
{
	say(conn, "N709D l%u=%s why=%s", l, what, why);
}

static void
sw_defaults(uint32_t conn, uint32_t req, int equal, struct sw_def *d, int *s26, int *s27)
{
	uint64_t o[10];

	/* an "off" counts from here; an "on" by the console afterwards is accepted again (sw_l2_asked) */
	sw_off = (sw_off | (req & (32u | 128u))) & ~((req & 16u) << 1 | (req & 64u) << 1);
	if (d->l2 == 0) {
		if (!equal || !t_c49 || (sw_off & 32u) != 0) {
			sw_note_d(conn, 2u, "refused", !equal ? "eq" : !t_c49 ? "c49" : "console");
			d->l2 = d->l3 = 2;
			return;
		}
		sw_l2(conn, 1u, o);
		sw_l2(conn, 2u, o);
		*s26 = 1;
		d->l2 = 1;
		sw_note_d(conn, 2u, "on", "-");
		return;
	}
	if (d->l2 != 1) {
		return;
	}
	sw_l2(conn, 3u, o);
	if (o[4] != 0u) {                                       /* S26: a compare was wrong */
		sw_l2(conn, 0u, o);
		sw_note_d(conn, 2u, "off", "s26");
		d->l2 = d->l3 = 2;
		return;
	}
	if ((o[0] & 2u) != 0 || ((o[0] & 1u) == 0 && (sw_off & 32u) == 0 && (req & 16u) == 0)) {
		sw_note_d(conn, 2u, "off", (o[0] & 2u) != 0 ? "dead" : "kernel");
		d->l2 = d->l3 = 2;
		return;
	}
	if (d->l3 == 0) {
		if (o[3] < 3u || (o[0] & 1u) == 0) {            /* no three changed pictures yet: wait */
			return;
		}
		if (t_l3 != 3u || (sw_off & 128u) != 0) {
			sw_note_d(conn, 3u, "refused", t_l3 != 3u ? "c52c54" : "console");
			d->l3 = 2;
			return;
		}
		sw_l2(conn, 4u, o);
		d->l3 = (o[6] & 1u) != 0 ? 1 : 2;
		*s27 |= (int)(o[6] & 1u);
		sw_note_d(conn, 3u, d->l3 == 1 ? "on" : "refused", d->l3 == 1 ? "-" : "kernel");
	} else if (d->l3 == 1) {
		const uint32_t bad = (uint32_t)(o[9] >> 16) & 0xffffu;

		if (bad != 0u || o[8] != 0u) {                  /* S27; v733 (271.1): a lost (replaced) picture no longer ends L3 */
			const char *why = bad != 0u ? "bad" : "order";

			sw_l2(conn, 5u, o);
			sw_note_d(conn, 3u, "off", why);
			d->l3 = 2;
		} else if ((o[6] >> 1) != 0u) {                 /* the kernel ended it: never turned on again */
			sw_note_d(conn, 3u, "off", "kernel");
			d->l3 = 2;
		}
	}
}

/* v689 (97.4): KB of backboardd's buffers that are neither live own buffers nor surfaces (freed, not yet given back) */
static uint32_t
sw_parked(const struct sw_st *s)
{
	const uint32_t all = (uint32_t)(s->bytes >> 10), live = s->own + s->surf;

	return all > live ? all - live : 0u;
}

static int
sw_shot(uint32_t conn, const struct tbuf *b, uint32_t source, uint32_t *to)
{
	if (sw_op(conn, SW_SHOT, source | b->h << 8, NULL) != 0) {
		return 0;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	memcpy(to, b->p, sizeof(sw_a));
	return 1;
}

/* 67.4: >= 99 % of the samples within 8 per channel, no 16 x 16 block more than half bad */
static int
sw_same(const uint32_t *a, const uint32_t *b, uint32_t *permille, uint32_t *blocks)
{
	uint32_t bad = 0, all = 0, worst = 0;

	for (uint32_t by = SW_CLOCK_ROWS; by < SW_H; by += 16u) {
		for (uint32_t bx = 0; bx < SW_W; bx += 16u) {
			uint32_t n = 0, m = 0;

			for (uint32_t y = by; y < by + 16u && y < SW_H; y++) {
				for (uint32_t x = bx; x < bx + 16u && x < SW_W; x++, n++) {
					const uint8_t *p = (const uint8_t *)(a + y * SW_W + x), *q = (const uint8_t *)(b + y * SW_W + x);

					for (uint32_t c = 0; c < 3u; c++) {
						if (p[c] > q[c] + 8 || q[c] > p[c] + 8) {
							m++;
							break;
						}
					}
				}
			}
			all += n;
			bad += m;
			worst += m * 2u > n ? 1u : 0u;
		}
	}
	*permille = all != 0 ? (uint32_t)((uint64_t)bad * 1000u / all) : 1000u;
	*blocks = worst;
	return all != 0 && bad * 100u <= all && worst == 0;
}

/* three equal shots, 2 s apart, within 60 s; the last one is left in "to" */
static int
sw_stable(uint32_t conn, const struct tbuf *b, uint32_t source, uint32_t *to)
{
	const uint64_t t0 = n10t_now_ms();
	uint32_t equal = 0, have = 0, pm = 0, blocks = 0;

	while (n10t_now_ms() - t0 < 60000u) {
		static uint32_t now[SW_W * SW_H];

		n10t_sleep_ms(2000);
		if (!sw_shot(conn, b, source, now)) {
			have = equal = 0;
			continue;
		}
		equal = have && sw_same(now, to, &pm, &blocks) ? equal + 1u : 0u;  /* v682 (71.4): the screenshot tolerance */
		memcpy(to, now, sizeof(now));
		have = 1;
		if (equal >= 2u) {
			return 1;
		}
	}
	return 0;
}

/* a process of this name with another pid than "old", within 60 s */
static int
sw_new_pid(const char *name, int old)
{
	const uint64_t t0 = n10t_now_ms();

	do {
		const int p = n10t_pid(name);

		if (p > 0 && p != old) {
			return p;
		}
		n10t_sleep_ms(500);
	} while (n10t_now_ms() - t0 < 60000u);
	return 0;
}

static int
sw_wait_state(uint32_t conn, uint32_t want, uint32_t ms, struct sw_st *s)
{
	const uint64_t t0 = n10t_now_ms();

	do {
		if (sw_op(conn, SW_STATUS, 0, s) == 0 && s->state == want) {
			return 1;
		}
		n10t_sleep_ms(500);
	} while (n10t_now_ms() - t0 < ms);
	return 0;
}

/* why=2 client gone, 6 job fault, 4 + bad: the state was on, so the client had opened */
static int
sw_gone(const struct sw_st *s)
{
	return s->state == 0u && (s->reason == 2u || s->reason == 6u || (s->reason & 0xffu) == 4u);
}

/*
 * arm and restart backboardd. v684 (gpu-port 79.4): 0 = its client never opened, 1 = open (SHADOW), 2 = opened and gone; it looks every 50 ms
 * for the first 10 s.
 */
static int
sw_arm(uint32_t conn, uint64_t fault, struct sw_st *s)
{
	const int old = n10t_pid("backboardd");

	if (old <= 0 || sw_op(conn, SW_ARM, (uint32_t)old | fault << 32, s) != 0 || !sw_wait_state(conn, 1u, 2000u, s)) {
		return 0;
	}
	n10t_kill(old);
	const uint64_t t0 = n10t_now_ms();

	do {
		if (sw_op(conn, SW_STATUS, 0, s) == 0) {
			if (s->state == 2u) {
				return 1;
			}
			if (sw_gone(s)) {
				return 2;
			}
		}
		n10t_sleep_ms(n10t_now_ms() - t0 < 10000u ? 50u : 500u);
	} while (n10t_now_ms() - t0 < 30000u);
	return 0;
}

/* v682 (71.4): the parts the arm needs that did not pass, by name */
static void
sw_missing(uint32_t conn)
{
	char names[96] = "";
	size_t len = 0;

	for (uint32_t i = 0; i < sizeof(sw_need) / sizeof(sw_need[0]) && len + 8u < sizeof(names); i++) {
		if ((t_good >> i & 1u) == 0) {
			len += (size_t)snprintf(names + len, sizeof(names) - len, " %c%u", sw_need[i].tag, sw_need[i].num);
		}
	}
	say(conn, "N681S refused good=%x need=%x missing:%s", t_good, SW_NEED, names);
}

/*
 * v723 (gpu-port 246.1 item 1): in LIVE the helper asks for T_TOP, and asks again while the level is lower (the kernel's heat rules decide: no
 * raise from 75 C, 156 MHz at 85 C). One line at the first reading and at each change, at most 8.
 */
static void
sw_clk(uint32_t conn, uint32_t *last, uint32_t *lines)
{
	uint64_t in[2] = { N10_CLK_QUERY, 0 }, out[5] = { 0 };

	if (n10t_call(conn, N10_SEL_CLOCK, in, 2, out, 5, NULL, 0) != 0) {
		return;
	}
	if (out[0] < T_TOP && out[2] == 0u) {
		uint64_t set[5] = { 0 };

		in[0] = N10_CLK_SET;
		in[1] = T_TOP;
		if (n10t_call(conn, N10_SEL_CLOCK, in, 2, set, 5, NULL, 0) == 0) {
			memcpy(out, set, sizeof(out));
		}
	}
	if (out[0] != *last && *lines < 8u) {
		*last = (uint32_t)out[0];
		(*lines)++;
		say(conn, "N723C khz=%u t=%u fail=%u", *last, (uint32_t)(n10t_now_ms() / 1000u), (uint32_t)out[2]);
	}
}

static void
sw_run(uint32_t conn, const struct tbuf *b)
{
	struct sw_st s = { 0 }, s2 = { 0 };
	uint32_t pm = 0, blocks = 0;
	uint32_t khz = 0, khz_lines = 0;        /* v723: the last level seen in LIVE */
	int bb, sb, ok = 0, shadow = 0, load = 0, back;

	if (t_good != SW_NEED) {
		sw_missing(conn);
		return;
	}
	if (t_new != 15u) {     /* v690: without a CI scene run, C38 and C40 test the constant-buffer path, v691: C42 the kept buffers and the trim */
		say(conn, "N681S refused new=%x missing:%s%s%s%s", t_new, (t_new & 1u) != 0 ? "" : " C38", (t_new & 2u) != 0 ? "" : " C40",
		    (t_new & 4u) != 0 ? "" : " C42", (t_new & 8u) != 0 ? "" : " C48");
		return;
	}
	/* S20: the restart alone, state OFF; the picture of S21 is the home after a restart, as the one it is compared with */
	bb = n10t_pid("backboardd");
	sb = n10t_pid("SpringBoard");
	ok = bb > 0;
	if (ok) {
		n10t_kill(bb);
		ok = sw_new_pid("backboardd", bb) != 0 && sw_stable(conn, b, 0u, sw_a);
	}
	const int sbn = n10t_pid("SpringBoard");

	say(conn, "N681S20 ok=%d sb=%d", ok, sbn > 0 && sbn != sb ? 1 : 0);     /* a new SpringBoard is reported, not needed */
	if (!ok) {
		return;
	}
	if (sw_op(conn, SW_STATUS, 0, &s) != 0 || (s.req & SW_REQ_DONE) != 0) {
		say(conn, "N722A off why=done");
		return;
	}
	/* v692 (gpu-port 109.2): a shadow that stopped by memory (bad(2), (5) or (10), no new fault) is armed once more */
	for (uint32_t turn = 0; turn < 2u; turn++) {
		const int64_t at_arm = faults();

		load = shadow = 0;
		/* S21: shadow */
		ok = 0;
		{
			say(conn, "N722A t=%u arm", (uint32_t)(n10t_now_ms() / 1000u));
			shadow = sw_arm(conn, 0u, &s);
			say(conn, "N722A t=%u shadow client=%d", (uint32_t)(n10t_now_ms() / 1000u), shadow);
			const uint64_t opened = n10t_now_ms();

			ok = shadow == 1 && sw_stable(conn, b, 1u, sw_b) && sw_same(sw_a, sw_b, &pm, &blocks);
			while (ok && n10t_now_ms() - opened < SW_SHADOW_MS) {
				n10t_sleep_ms(1000);
			}
			ok = ok && sw_wait_state(conn, 2u, 0u, &s);
		}
		if (sw_op(conn, SW_STATUS, 0, &s) == 0 && shadow == 1 && sw_gone(&s)) {
			shadow = 2;             /* no second arm in this boot: S22, S23 and S25 need a passed S21 */
		}
		say(conn, "N681S21 ok=%d client=%d bad=%u/1000 blocks=%u state=%u why=%u held=%u kb=%u/%u imp=%u/%u", ok, shadow, pm, blocks, s.state,
		    s.reason, s.held, (uint32_t)(s.bytes >> 10), (uint32_t)(s.high >> 10), s.ref >> 8, s.ref & 0xffu);
		if (!ok && shadow) {
			n10t_save("a", sw_a, sizeof(sw_a));
			n10t_save("b", sw_b, sizeof(sw_b));
		}
		/* S22 (v722: at least 12 s): at most 50 s, until the memory of the last 10 s is at rest (v688, gpu-port 93.3) */
		if (ok) {
			const int64_t before = faults();

			uint64_t past[6] = { 0 };               /* 10 s of samples */
			uint64_t slow_at = 0;                   /* v689 (97.2): when the count of slow buffers last went up */
			uint32_t slow_n = s.slow & 0xffffu;
			int got = 0;

			for (uint32_t i = 0; i < 25u; i++) {
				n10t_sleep_ms(2000);
				got = sw_op(conn, SW_STATUS, 0, &s2) == 0;
				if (!got || s2.state != 2u) {
					break;
				}
				past[i % 6u] = s2.bytes;
				if ((s2.slow & 0xffffu) != slow_n) {
					slow_n = s2.slow & 0xffffu;
					slow_at = n10t_now_ms();
				}
				if (i >= 5u && s2.bytes <= past[(i + 1u) % 6u] + (4u << 20) && (slow_at == 0 || n10t_now_ms() - slow_at >= 10000u)) {
					break;
				}
			}
			/* v689 (97.2, 97.4): refused items (not of the display's size) only make it LIMITED */
			load = got && s2.state == 2u && faults() == before && s2.own <= (208u << 10) && s2.surf <= (112u << 10) && s2.disp == 0u &&
			    (slow_at == 0 || n10t_now_ms() - slow_at >= 10000u);
			say(conn, "N681S22 ok=%d state=%u why=%u held=%u ref=%u disp=%u slow=%u/%u imp=%u%s", load, s2.state, s2.reason, s2.held, s2.ref >> 8, s2.disp,
			    s2.slow & 0xffffu, s2.slow >> 16, s2.ref & 0xffu, load && (s2.ref >> 8) != 0u ? " LIMITED" : "");
			say(conn, "N689S22 own=%u parked=%u high=%u surf=%u kb0=%u", s2.own, sw_parked(&s2), (uint32_t)(s2.high >> 10), s2.surf, (uint32_t)(s.bytes >> 10));
		}
		if (turn != 0u || load || !shadow || sw_op(conn, SW_STATUS, 0, &s) != 0 || s.state != 0u ||
		    (s.reason != 0x204u && s.reason != 0x504u && s.reason != 0xa04u) || faults() != at_arm) {
			break;
		}
		say(conn, "N692S again why=%u", s.reason);
		n10t_sleep_ms(15000);
	}
	/* S23: live (v722: not asked for any more) */
	if (sw_op(conn, SW_STATUS, 0, &s) == 0) {
		if (!load || (t_good & SW_S1_S5) != SW_S1_S5 || t_live != SW_LIVE_NEED || t_new != 15u) {   /* v690: C38 and C40; v691: C42; v696: C48 */
			say(conn, "N681S23 refused shadow=%d good=%x live=%x new=%x", load, t_good, t_live, t_new);
		} else {
			const uint32_t shown = s.shown;

			const uint64_t from = n10t_now_ms();
			int live = sw_op(conn, SW_LIVE, 0, &s) == 0;
			say(conn, "N722A t=%u live=%d", (uint32_t)(from / 1000u), live);
			for (uint32_t i = 0; live && i < 5u; i++) {             /* v687: 10 s at rest */
				n10t_sleep_ms(2000);
				live = sw_op(conn, SW_STATUS, 0, &s) == 0 && s.state == 3u;
				if (live) {
					sw_clk(conn, &khz, &khz_lines);
				}
			}
			const int eq = live && sw_stable(conn, b, 0u, sw_c) && sw_shot(conn, b, 1u, sw_b) && sw_same(sw_c, sw_b, &pm, &blocks);

			/* v722: LIVE stays; only the status is read (it also renews the kernel's limit), so no comparison while things move */
			if (live) {
				const uint64_t hold = n10t_now_ms();

				uint64_t st[N10_STATS];
				uint64_t l0[10], l1[10];                /* v699: flips and CPU copies of the hold, apart; v701: [5] = why L2 ended */
				int s26 = 0, s27 = 0;
				struct sw_def def = { 0, 0 };

				sw_l2(conn, 3u, l0);
				/* v693 (114.1): a tripped storm guard ends interrupt mode: LIVE figures then count as LIMITED */
				sw_mode2 = sw_mode2 || (stats(conn, st) == 0 && st[N10_STAT_STORM] != 0u);
				say(conn, "N681S23 hold equal=%d%s", eq, sw_mode2 ? " MODE2 LIMITED" : "");
				int marked = 1;

				while (live && (s.req & SW_REQ_DONE) == 0) {
					n10t_sleep_ms(n10t_now_ms() - hold < N722_MARK_MS ? 2000u : 5000u);
					live = sw_op(conn, SW_STATUS, 0, &s) == 0 && s.state == 3u;
					if (live) {
						sw_clk(conn, &khz, &khz_lines);
						if (N709_DEFAULTS) {
							sw_defaults(conn, s.req, eq, &def, &s26, &s27);
						}
						sw_l2_asked(conn, s.req, &s26, &s27);
						if (marked && n10t_now_ms() - hold >= N722_MARK_MS) {
							(void)n10t_flag(2);
							marked = 0;
						}
					}
				}
				sw_l2(conn, 3u, l1);
				const char why[5] = { (char)l1[5], (char)(l1[5] >> 8), (char)(l1[5] >> 16), (char)(l1[5] >> 24), 0 };

				say(conn, "N699S23 on=%u dead=%u flips=%llu cpu=%llu why=%s", (uint32_t)l1[0] & 1u, (uint32_t)l1[0] >> 1,
				    (unsigned long long)(l1[1] - l0[1]), (unsigned long long)(l1[2] - l0[2]), l1[5] != 0 ? why : "-");
				if (s27) {                              /* v703 (160.3): three or more compares with L3, and the order of the pictures */
					const uint32_t n27 = (uint32_t)l1[9] & 0xffffu, bad27 = (uint32_t)(l1[9] >> 16) & 0xffffu;

					say(conn, "N703S27 ok=%d n=%u bad=%u shown=%u lost=%llu order=%llu off=%u", n27 >= 3u && bad27 == 0u && l1[8] == 0u,      /* v733: lost is only reported */
					    n27, bad27, (uint32_t)(l1[9] >> 32), (unsigned long long)l1[7], (unsigned long long)l1[8], (uint32_t)l1[6] >> 1);
				}
				if (s26) {                              /* v699 (134.3): the GPU's copy against the CPU conversion */
					say(conn, "N699S26 ok=%d n=%llu bad=%llu", l1[3] == 3u && l1[4] == 0u, (unsigned long long)l1[3], (unsigned long long)l1[4]);
					sw_l2(conn, 0u, l1);
				}
				if (!live) {
					say(conn, "N681S23 left state=%u why=%u", s.state, s.reason);
				}
			}
			const int good = live && eq && s.shown > shown;        /* v688 (93.3): with a refused surface only LIMITED */

			say(conn, "N681S23 ok=%d state=%u why=%u shown=+%u equal=%d done=%u imp=%u ref=%u%s slow=%u/%u", good && (s.ref >> 8) == 0, s.state,
			    s.reason, s.shown - shown, eq, (s.req & SW_REQ_DONE) != 0 ? 1u : 0u, s.ref & 0xffu, s.ref >> 8, good && (s.ref >> 8) != 0 ? " LIMITED" : "",
			    s.slow & 0xffffu, s.slow >> 16);
			say(conn, "N689S23 own=%u parked=%u high=%u surf=%u", s.own, sw_parked(&s), (uint32_t)(s.high >> 10), s.surf);
		}
	}
	/* S24: the way back */
	bb = n10t_pid("backboardd");
	back = sw_op(conn, SW_STATUS, 0, &s) == 0;
	if (back && s.state != 0u) {
		back = sw_op(conn, SW_OFF, 0, &s) == 0 && sw_new_pid("backboardd", bb) != 0;
	}
	back = back && sw_stable(conn, b, 0u, sw_c) && sw_same(sw_a, sw_c, &pm, &blocks) && sw_wait_state(conn, 0u, 0u, &s);
	say(conn, "N681S24 ok=%d state=%u why=%u bad=%u/1000 blocks=%u", back, s.state, s.reason, pm, blocks);
}

/*
 * v722 (gpu-port 242.2): stays in software after "gpu done" or when the marker of a start that did not end is there (then the marker goes, so the
 * next boot tries again). Else waits until SpringBoard has had the same pid for 10 s and the SoC is below N722_COOL_C, without a limit.
 */
static int
sw_ready(uint32_t conn)
{
	struct sw_st s = { 0 };
	const uint64_t in[2] = { N10_CLK_QUERY, 0 };
	uint64_t out[5], since = 0;
	int sb = 0;

	for (;;) {
		if (sw_op(conn, SW_STATUS, 0, &s) != 0) {
			return 0;
		}
		if ((s.req & SW_REQ_DONE) != 0 || n10t_flag(0)) {
			say(conn, "N722A off why=%s", (s.req & SW_REQ_DONE) != 0 ? "done" : "mark");
			(void)n10t_flag(2);
			return 0;
		}
		const int now = n10t_pid("SpringBoard");

		if (now <= 0 || now != sb) {
			sb = now;
			since = n10t_now_ms();
		}
		memset(out, 0, sizeof(out));
		if (sb > 0 && n10t_now_ms() - since >= 10000u && n10t_call(conn, N10_SEL_CLOCK, in, 2, out, 5, NULL, 0) == 0 && out[3] < N722_COOL_C) {
			return 1;
		}
		n10t_sleep_ms(2000);
	}
}

static void
sw_tests(uint64_t want)
{
	struct sw_st s = { 0 };
	struct tbuf b;
	const uint32_t conn = n10t_open();      /* v682 (71.4): one connection for the wait: the GPU is powered once at most */

	if (conn == 0) {
		return;
	}
	if (sw_ready(conn)) {
		uint64_t got = 0;

		/* v690 (101.5): the G3D level (156 MHz, "gpu clk" in live) needs the clock mode; refused while any buffer lives, so before ours */
		sw_mode2 = n10t_call(conn, N10_SEL_MODE, &want, 1, &got, 1, NULL, 0) != 0 || got != 3u;   /* v693 (114.1) */
		if (sw_mode2 || got != want) {
			say(conn, "N681S mode=%u want=%u", (uint32_t)got, (uint32_t)want);
		}
		if (!buf_new(conn, sizeof(sw_a), VA_SHOT, &b)) {
			say(conn, "N681S no buffer");
		} else {
			const uint64_t h = b.h;

			say(conn, "N722A t=%u start mark=%d", (uint32_t)(n10t_now_ms() / 1000u), n10t_flag(1));
			sw_run(conn, &b);
			(void)n10t_flag(2);     /* the helper is alive: not a hang */
			if (sw_op(conn, SW_STATUS, 0, &s) == 0 && s.state != 0u) {
				(void)sw_op(conn, SW_OFF, 0, &s);
			}
			(void)n10t_call(conn, N10_SEL_BO_FREE, &h, 1, NULL, 0, NULL, 0);
			say(conn, "N681S end state=%u why=%u", s.state, s.reason);
		}
		(void)mode(conn, 0);
	}
	n10t_close(conn);
}

/* "n10bthelper gpu": waits for the service, takes the run token of this boot, runs the ladders */
int
n10gpu_test(void)
{
	uint64_t t0 = n10t_now_ms(), token = 0, p3 = 0, want = 0;
	uint32_t conn, first = 1, rep, ran = 0, planned = 0;

	for (;;) {
		conn = n10t_open();
		if (conn != 0) {
			break;
		}
		if (n10t_now_ms() - t0 >= 420000u) {
			say(0, "N668T t=0/1 nosvc");
			return 1;
		}
		n10t_sleep_ms(2000);
	}
	if (param(conn, N10_PARAM_TOKEN, &token) != 0 || token != 1u) {
		n10t_close(conn);
		return 0;
	}
	(void)param(conn, N10_PARAM_POST3, &p3);
	n10t_close(conn);
	n10t_mark(20);
	/* one T round, the best the second POST allows; the service keeps its mode */
	if ((p3 & POST_IRQ) == POST_IRQ && (p3 & POST_CLOCK) != 0) {
		want = N10_MODE_IRQ | N10_MODE_CLOCK;
		first = 3;
	} else if ((p3 & POST_IRQ) == POST_IRQ) {
		want = N10_MODE_IRQ;
		first = 2;
	}
	/* v674 (design 43.7): each part whatever the one before did. v680 (62.1): the second T round, the D repeats and M are not run */
	rep = N722_TESTS ? n10gpu_d_scenes() : 0u;
	if (N722_TESTS) {
		settle(want);
		round_t(first, want);
		settle(want);
		(void)ladder("gpud", 'D', 1u, rep, 0u, 60000u);
		settle(want);
		t_parts(want, &ran, &planned);
		settle(want);
	} else {                /* v722 (243.1): T, D, C52 and C54 passed in v716..v720, their code is unchanged: carried, not run */
		carried();
		t_l3 = 3u;
	}
	n10t_mark(21);
	conn = n10t_open();
	if (conn != 0) {
		uint64_t st[N10_STATS];

		(void)mode(conn, 0);
		(void)stats(conn, st);
		say(conn, "N668T end v=690 jobs=%u flt=%u/%u rst=%u pw=%u ran=%u planned=%u", (uint32_t)st[N10_STAT_DONE], (uint32_t)st[N10_STAT_JOBFAULT],
		    (uint32_t)st[N10_STAT_MMUFAULT], (uint32_t)st[N10_STAT_RESETS], (uint32_t)st[N10_STAT_POWER], ran, planned);
		n10t_close(conn);
	} else {
		say(0, "N668T end v=690 open");
	}
	sw_tests(want);
	return 0;
}

#ifndef N10T_HOST
/* ---- the device transport (IOKit: the SDK has the library, not the headers) and ladder P ---- */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <spawn.h>
#include <sys/sysctl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(mach_port_t service, task_port_t task, uint32_t type, mach_port_t *connect);
extern kern_return_t IOServiceClose(mach_port_t connect);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connect, uint32_t selector, const uint64_t *in, uint32_t nin, const void *st, size_t stn,
    uint64_t *out, uint32_t *nout, void *ost, size_t *ostn);
extern kern_return_t IOConnectMapMemory64(mach_port_t connect, uint32_t type, task_port_t task, mach_vm_address_t *at, mach_vm_size_t *size, uint32_t options);

uint32_t
n10t_open(void)
{
	mach_port_t s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE)), c = 0;

	if (s == 0) {
		return 0;
	}
	kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &c);

	if (kr != 0) {
		static int said;

		c = 0;
		if (said == 0) {                        /* one line: a refusal (sandbox or gate) is told apart from "no service" */
			said = 1;
			say(0, "N668T open kr=0x%x", (uint32_t)kr);
		}
	}
	(void)IOObjectRelease(s);
	return c;
}

void
n10t_close(uint32_t conn)
{
	(void)IOServiceClose(conn);
}

int
n10t_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout, const void *st, size_t stn)
{
	uint32_t n = nout;

	return IOConnectCallMethod(conn, sel, in, nin, st, stn, out, nout != 0 ? &n : NULL, NULL, NULL) == 0 ? 0 : -1;
}

void *
n10t_map(uint32_t conn, uint32_t handle, uint32_t bytes)
{
	mach_vm_address_t at = 0;
	mach_vm_size_t size = 0;

	if (IOConnectMapMemory64(conn, handle, mach_task_self(), &at, &size, 1u /* kIOMapAnywhere */) != 0 || size < bytes) {
		return NULL;
	}
	return (void *)(uintptr_t)at;
}

uint64_t
n10t_now_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ull;
}

uint64_t
n10t_now_us(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000ull;
}

void
n10t_sleep_ms(uint32_t ms)
{
	(void)usleep(ms * 1000u);
}

void
n10t_print(const char *line, size_t n)
{
	n10e_drain();                           /* in a child descriptor 2 is a pipe: make room first */
	(void)write(2, line, n);                /* one write per line: the kernel copies "N668" lines to its log */
}

void
n10t_mark(uint32_t step)
{
	static int armed;

	if (armed == 0) {
		armed = 1;
		n10e_start(0);                  /* the parent: signals only */
	}
	n10e_step(step);
}

int
n10t_pid(const char *name)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, pid = 0;
	size_t n = 0;
	struct kinfo_proc *p;

	if (sysctl(mib, 3, NULL, &n, NULL, 0) != 0 || (p = malloc(n += 16u * sizeof(*p))) == NULL) {
		return 0;
	}
	if (sysctl(mib, 3, p, &n, NULL, 0) == 0) {
		for (size_t i = 0; i < n / sizeof(*p); i++) {
			if (strncmp(p[i].kp_proc.p_comm, name, sizeof(p[i].kp_proc.p_comm) - 1u) == 0) {
				pid = p[i].kp_proc.p_pid;
			}
		}
	}
	free(p);
	return pid;
}

void
n10t_kill(int pid)
{
	if (pid > 1) {
		(void)kill(pid, SIGKILL);
	}
}

/* v722 (gpu-port 242.3): left behind by a hang or panic during the start; on the data volume */
#define N722_MARK_FILE  "/private/var/root/n722gpu"

int
n10t_flag(int op)
{
	if (op == 0) {
		return access(N722_MARK_FILE, F_OK) == 0;
	}
	if (op == 2) {
		return unlink(N722_MARK_FILE) == 0;
	}
	const int fd = open(N722_MARK_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	if (fd < 0) {
		return 0;
	}
	if (fcntl(fd, F_FULLFSYNC) != 0) {      /* the name has to be on the flash, not only in the journal buffer */
		(void)fsync(fd);
	}
	(void)close(fd);
	return 1;
}

/* a screen shot of a failed comparison, on the device only */
void
n10t_save(const char *name, const void *data, size_t bytes)
{
	char path[48];

	(void)snprintf(path, sizeof(path), "/var/tmp/n681-%.8s.raw", name);
	const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	if (fd >= 0) {
		(void)write(fd, data, bytes);
		(void)close(fd);
	}
}

/* a ladder in a child, so a crash inside a system library does not end the test */
int
n10t_child(const char *const *argv, uint32_t limit_ms, int *code)
{
	char *const envp[] = { "CFLOG_FORCE_STDERR=YES", NULL };
	pid_t pid = 0;
	int st = 0;
	uint32_t i;

	if (posix_spawn(&pid, "/usr/libexec/n10bthelper", NULL, NULL, (char *const *)argv, envp) != 0) {
		return N10T_SPAWN;
	}
	for (i = 0; i < limit_ms / 100u && waitpid(pid, &st, WNOHANG) != pid; i++) {
		n10t_sleep_ms(100);
	}
	if (i == limit_ms / 100u) {
		(void)kill(pid, SIGTERM);       /* the child's handler says where it waits */
		n10t_sleep_ms(1000);
		if (waitpid(pid, &st, WNOHANG) != pid) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
			return N10T_TIMEOUT;
		}
	}
	if (!WIFEXITED(st)) {
		*code = WTERMSIG(st);
		return N10T_SIGNAL;
	}
	*code = WEXITSTATUS(st);
	return N10T_EXIT;
}

/* ---- ladder L (design 28.4): the loader. L1 dlopen, L2 classes, L3 NSBundle, L4 init, L5 Metal's own path ---- */
#define N10_BUNDLE      "/System/Library/Extensions/N10Metal.bundle"
#define N10_DEVNAME     "N10 Mali-G76"

static id
msg0(id o, const char *sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel));
}

static id
msg1(id o, const char *sel, id a)
{
	return ((id (*)(id, SEL, id))objc_msgSend)(o, sel_registerName(sel), a);
}

static uint64_t
msg_u(id o, const char *sel)
{
	return ((uint64_t (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel));
}

static const char *
text_of(id s)
{
	return s != NULL ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String")) : NULL;
}

static int
named(id dev)
{
	const char *c = dev != NULL ? text_of(msg0(dev, "name")) : NULL;

	return c != NULL && strcmp(c, N10_DEVNAME) == 0;
}

static int
under(const char *name, const char *base)
{
	Class c = (Class)objc_getClass(name);

	while (c != NULL && strcmp(class_getName(c), base) != 0) {
		c = class_getSuperclass(c);
	}
	return c != NULL;
}

static int
responds(id dev, const char *sel)
{
	return ((signed char (*)(id, SEL, SEL))objc_msgSend)(dev, sel_registerName("respondsToSelector:"), sel_registerName(sel)) != 0;
}

static int
conforms(id dev, const char *protocol)
{
	return ((signed char (*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("conformsToProtocol:"), (id)objc_getProtocol(protocol)) != 0;
}

/* the 44 methods of 27.4 */
static const char *const need[] = {
	"currentAllocatedSize", "hasUnifiedMemory", "heapBufferSizeAndAlignWithLength:options:", "heapTextureSizeAndAlignWithDescriptor:",
	"isDepth24Stencil8PixelFormatSupported", "isHeadless", "isLowPower", "isRemovable", "maxBufferLength", "maxThreadgroupMemoryLength",
	"maxThreadsPerThreadgroup", "minimumTextureBufferAlignmentForPixelFormat:", "newBufferWithBytes:length:options:",
	"newBufferWithBytesNoCopy:length:options:deallocator:", "newBufferWithLength:options:", "newDepthStencilStateWithDescriptor:", "newFence",
	"newHeapWithDescriptor:", "newIndirectCommandBufferWithDescriptor:maxCommandCount:options:", "newSamplerStateWithDescriptor:",
	"newTextureWithDescriptor:", "newTextureWithDescriptor:iosurface:plane:", "recommendedMaxWorkingSetSize", "registryID",
	"sparseTileSizeWithTextureType:pixelFormat:sampleCount:", "sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:",
	"supportsVertexAmplificationCount:", "dedicatedMemorySize", "doubleFPConfig", "featureProfile", "halfFPConfig", "metalAssertionsEnabled",
	"newBufferWithIOSurface:", "newIndirectArgumentBufferLayoutWithStructType:", "newIndirectCommandBufferWithDescriptor:maxCount:options:",
	"newIndirectComputeCommandEncoderWithBuffer:", "newIndirectRenderCommandEncoderWithBuffer:", "newIntersectionFunctionTableWithDescriptor:",
	"newVisibleFunctionTableWithDescriptor:", "setMetalAssertionsEnabled:", "sharedMemorySize", "singleFPConfig", "supportPriorityBand",
	"supportsSampleCount:"
};
_Static_assert(sizeof(need) / sizeof(need[0]) == 44u, "n669: the 44 methods of 27.4");

int
n10gpu_load(uint32_t start)
{
	uint32_t pass = 0, fail = 0, c = 0, r = 0, fp = 0, mbl = 0, fam = 0, mca = 0, conn;
	unsigned long n = 0;
	Class cls;
	void *h, *metal;
	id dev4 = NULL, dev5 = NULL, list = NULL;

#define L(bit, ok) do { if (ok) { pass |= 1u << (bit); } else { fail |= 1u << (bit); n10e_err(); } } while (0)
	n10e_start(1);
	conn = n10t_open();
	n10e_step(1);                           /* L1 runs in every child */
	metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
	h = dlopen(N10_BUNDLE "/N10Metal", RTLD_NOW);
	n10e_metal(metal);
	if (start <= 1u) {
		if (metal == NULL || h == NULL) {
			const char *e = dlerror();

			say(conn, "N668L l1 %.100s", e != NULL ? e : "?");
		}
		L(0, metal != NULL && h != NULL);
	}
	cls = (Class)objc_getClass("N10MTLDevice");
	if (start <= 2u) {
		n10e_step(2);
		c = (cls != NULL && class_conformsToProtocol(cls, objc_getProtocol("MTLDevice")) ? 1u : 0u) |
		    (cls != NULL && class_conformsToProtocol(cls, objc_getProtocol("MTLDeviceSPI")) ? 2u : 0u);
		L(1, under("N10MTLDevice", "_MTLDevice") && c == 3u && under("N10MTLCommandQueue", "_MTLCommandQueue") &&
		    under("N10MTLCommandBuffer", "_MTLCommandBuffer") && under("N10MTLBuffer", "_MTLResource") && under("N10MTLTexture", "_MTLResource"));
	}
	if (start <= 3u) {
		n10e_step(3);
		id b = msg1((id)objc_getClass("NSBundle"), "bundleWithPath:", (id)CFSTR(N10_BUNDLE));

		L(2, b != NULL && ((signed char (*)(id, SEL))objc_msgSend)(b, sel_registerName("load")) != 0 &&
		    msg1(b, "classNamed:", (id)CFSTR("N10MTLDevice")) == (id)cls && cls != NULL);
	}
	if (start <= 4u) {
		n10e_step(4);
		mach_port_t s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE));

		if (cls != NULL && s != 0) {
			dev4 = msg0((id)cls, "alloc");
			dev4 = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(dev4, sel_registerName("initWithAcceleratorPort:"), s);
		}
		if (s != 0) {
			(void)IOObjectRelease(s);
		}
		if (dev4 != NULL) {
			int devp = 0;

			for (uint32_t i = 0; i < 44u; i++) {
				if (responds(dev4, need[i])) {
					r++;
				} else {
					char b[N10_LOG_MAX];
					int len = snprintf(b, sizeof(b), "N668L no %s", need[i]);

					(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, b, (size_t)(len < (int)sizeof(b) - 1 ? len : (int)sizeof(b) - 1));
				}
			}
			fp = (uint32_t)msg_u(dev4, "featureProfile");
			mbl = (uint32_t)msg_u(dev4, "maxBufferLength");
			devp = conforms(dev4, "MTLDevice") && conforms(dev4, "MTLDeviceSPI");
			L(3, named(dev4) && r == 44u && fp == 1u && mbl == N10_BO_MAX && devp);
		} else {
			L(3, 0);
		}
	}
	{
		n10e_step(5);
		id (*create)(void) = metal != NULL ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
		id (*all)(void) = metal != NULL ? (id (*)(void))dlsym(metal, "MTLCopyAllDevices") : NULL;
		static const uint32_t families[5] = { 1001u, 1002u, 1003u, 3001u, 3002u };
		int ours = 0;

		dev5 = create != NULL ? create() : NULL;
		list = all != NULL ? all() : NULL;
		n = list != NULL ? (unsigned long)msg_u(list, "count") : 0ul;
		if (dev5 != NULL) {
			ours = strcmp(object_getClassName(dev5), "N10MTLDevice") == 0 && named(dev5);
			for (uint32_t i = 0; i < 5u; i++) {
				if (((signed char (*)(id, SEL, long))objc_msgSend)(dev5, sel_registerName("supportsFamily:"), (long)families[i]) != 0) {
					fam |= 1u << i;
				}
			}
			mca = (uint32_t)msg_u(dev5, "maxColorAttachments");
		}
		L(4, ours && fam == 0xbu && mca == 8u);
	}
	say(conn, "N668L l=%x/%x from=%u c=%x r=%u fp=%u mbl=%x n=%lu fam=%x mca=%u", pass, fail, start, c, r, fp, mbl, n, fam, mca);
	n10e_step(15);                          /* teardown: the result is out */
	if (dev4 != NULL) {
		(void)msg0(dev4, "release");
	}
	if (dev5 != NULL) {
		(void)msg0(dev5, "release");
	}
	if (list != NULL) {
		(void)msg0(list, "release");
	}
	if (conn != 0) {
		n10t_close(conn);
	}
#undef L
	return (pass & 0x10u) != 0u ? 0 : 1;
}

static uint64_t
g64le(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, 8);
	return v;
}

static uint32_t
g32le(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

/* v670 (31.7): P3 as a function. A new context per call; module, buffer and context are disposed. */
int
n10gpu_bitcode(const void *bc, size_t len, uint32_t md[3])
{
	static void *(*mkctx)(void);
	static void *(*mkbuf)(const char *, size_t, const char *);
	static int (*parse)(void *, void *, void **);
	static unsigned (*named_md)(void *, const char *);
	static void (*rm_mod)(void *);
	static void (*rm_buf)(void *);
	static void (*rm_ctx)(void *);
	static int tried;
	void *ctx, *buf, *mod = NULL;
	int rc = -1;

	if (tried == 0) {
		void *lib = dlopen("/usr/lib/libLLVM.dylib", RTLD_NOW);

		tried = 1;
		if (lib != NULL) {
			mkctx = (void *(*)(void))dlsym(lib, "LLVMContextCreate");
			mkbuf = (void *(*)(const char *, size_t, const char *))dlsym(lib, "LLVMCreateMemoryBufferWithMemoryRangeCopy");
			parse = (int (*)(void *, void *, void **))dlsym(lib, "LLVMParseBitcodeInContext2");
			named_md = (unsigned (*)(void *, const char *))dlsym(lib, "LLVMGetNamedMetadataNumOperands");
			rm_mod = (void (*)(void *))dlsym(lib, "LLVMDisposeModule");
			rm_buf = (void (*)(void *))dlsym(lib, "LLVMDisposeMemoryBuffer");
			rm_ctx = (void (*)(void *))dlsym(lib, "LLVMContextDispose");
		}
	}
	md[0] = md[1] = md[2] = 0;
	if (mkctx == NULL || mkbuf == NULL || parse == NULL || named_md == NULL || rm_mod == NULL || rm_buf == NULL || rm_ctx == NULL) {
		return -1;
	}
	ctx = mkctx();
	buf = ctx != NULL ? mkbuf(bc, len, "f") : NULL;
	if (buf != NULL && parse(ctx, buf, &mod) == 0 && mod != NULL) {
		md[0] = named_md(mod, "air.vertex");
		md[1] = named_md(mod, "air.fragment");
		md[2] = named_md(mod, "air.kernel");
		rc = 0;
	}
	if (mod != NULL) {
		rm_mod(mod);
	}
	if (buf != NULL) {
		rm_buf(buf);
	}
	if (ctx != NULL) {
		rm_ctx(ctx);
	}
	return rc;
}

/* "n10bthelper gpup": P1 the LLVM C functions, P2 QuartzCore's metallib, P3 parse the first function's bitcode. Bits 0..2 = P1..P3. */
int
n10gpu_probe_llvm(void)
{
	typedef void *(*ctx_fn)(void);
	typedef void *(*buf_fn)(const char *, size_t, const char *);
	typedef int (*parse_fn)(void *, void *, void **);
	typedef void *(*first_fn)(void *);
	typedef void *(*next_fn)(void *);
	typedef unsigned (*md_fn)(void *, const char *);
	void *lib = dlopen("/usr/lib/libLLVM.dylib", RTLD_NOW);
	ctx_fn mkctx = NULL;
	buf_fn mkbuf = NULL;
	parse_fn parse = NULL;
	first_fn first = NULL;
	next_fn next = NULL;
	md_fn md = NULL;
	const uint8_t *d = MAP_FAILED;
	uint32_t pass = 0, fail = 0, count = 0, funcs = 0, vmd = 0, fmd = 0;
	uint64_t fl = 0, bc = 0, size = 0, off = 0, len = 0;
	struct stat sb;
	int fd;

	if (lib != NULL) {
		mkctx = (ctx_fn)dlsym(lib, "LLVMContextCreate");
		mkbuf = (buf_fn)dlsym(lib, "LLVMCreateMemoryBufferWithMemoryRangeCopy");
		parse = (parse_fn)dlsym(lib, "LLVMParseBitcodeInContext2");
		first = (first_fn)dlsym(lib, "LLVMGetFirstFunction");
		next = (next_fn)dlsym(lib, "LLVMGetNextFunction");
		md = (md_fn)dlsym(lib, "LLVMGetNamedMetadataNumOperands");
	}
	if (mkctx != NULL && mkbuf != NULL && parse != NULL && first != NULL && next != NULL && md != NULL) {
		pass |= 1u;
	} else {
		fail |= 1u;
		say(0, "N668T p1 lib=%u", lib != NULL);
	}
	fd = open("/System/Library/Frameworks/QuartzCore.framework/default.metallib", O_RDONLY);
	if (fd >= 0 && fstat(fd, &sb) == 0 && sb.st_size > 0x100) {
		size = (uint64_t)sb.st_size;
		d = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
	}
	if (d != MAP_FAILED && memcmp(d, "MTLB", 4) == 0) {
		fl = g64le(d + 0x18);
		bc = g64le(d + 0x48);
		if (fl + 8u <= size) {
			uint64_t at = fl + 4u, sz, e, end;

			count = g32le(d + fl);
			/* the first entry: tags of 4 characters, a 16 bit length, the data */
			sz = g32le(d + at);
			e = at + 4u;
			end = at + sz <= size ? at + sz : size;
			while (e + 6u <= end && memcmp(d + e, "ENDT", 4) != 0) {
				uint32_t tl = (uint32_t)d[e + 4] | (uint32_t)d[e + 5] << 8;

				if (e + 6u + tl > end) {
					break;
				}
				if (memcmp(d + e, "OFFT", 4) == 0 && tl >= 24u) {
					off = g64le(d + e + 6u + 16u);
				} else if (memcmp(d + e, "MDSZ", 4) == 0 && tl >= 8u) {
					len = g64le(d + e + 6u);
				}
				e += 6u + tl;
			}
		}
	}
	if (count == 141u) {
		pass |= 2u;
	} else {
		fail |= 2u;
		say(0, "N668T p2 n=%u size=%u", count, (uint32_t)size);
	}
	if ((pass & 1u) != 0 && len != 0 && bc < size && off < size - bc && len <= size - bc - off) {
		void *ctx = mkctx(), *buf = mkbuf((const char *)d + bc + off, (size_t)len, "f0"), *mod = NULL;

		if (ctx != NULL && buf != NULL && parse(ctx, buf, &mod) == 0 && mod != NULL) {
			for (void *f = first(mod); f != NULL && funcs < 1000u; f = next(f)) {
				funcs++;
			}
			vmd = md(mod, "air.vertex");
			fmd = md(mod, "air.fragment");
			pass |= 4u;
		}
	}
	if ((pass & 4u) == 0) {
		fail |= 4u;
	}
	say(0, "N668T p3 len=%u funcs=%u vmd=%u fmd=%u", (uint32_t)len, funcs, vmd, fmd);
	say(0, "N668T p=%x/%x", pass, fail);
	return 0;
}
#endif /* N10T_HOST */
