/*
 * v670 (GPU design 31.6): ladder D, the replay of Mesa's job chains. Plain C over the transport of n10gputest.h, so it builds for the host test too.
 * The only file that includes n10_gpu_caps.h.
 * v671 (GPU design 34.6): three passes. Child "n10bthelper gpud <first>"; steps 1-19 are the variants of pass A, step 19 + i is scene i of pass B
 * (header order); pass C is the repeat. A shadow copy of the scene's buffers shows what every job wrote; the kernel's tune word and counters are used.
 * v673 (GPU design 38.6): "gpud <first> <last>", S = 33 scenes. Steps 1..S the scenes (counters off), S+1..S+3 the repeats, S+4..S+6 quiet passes
 * over all scenes, S+7..S+17 the controls, S+18 eight power cycles. No power (BO_CREATE of a scene's first buffer refused twice): the child stops.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10gputest.h"
#include "n10_gpu_caps.h"

uint32_t
n10gpu_d_scenes(void)
{
	return N10_CAP_SCENES;
}

static uint32_t
d_mode(uint32_t conn)
{
	uint64_t id = N10_PARAM_MODE, v = 0;

	(void)n10t_call(conn, N10_SEL_PARAM, &id, 1, &v, 1, NULL, 0);
	return (uint32_t)v;
}

#if N10_CAP_SCENES == 0

int
n10gpu_d(uint32_t first, uint32_t last)
{
	uint32_t conn = n10t_open();

	(void)first;
	(void)last;
	n10g_say(conn, "N668D sum m=%x n=0 ok=0 bad=0 skip=0 fl=0 first=- jobs=0 ms=0", conn != 0 ? d_mode(conn) : 0u);
	if (conn != 0) {
		n10t_close(conn);
	}
	return 0;
}

#else

#define PREMAP          0x200000u
#define PREMAP_GROWN    0x1000000u
#define WAIT_MS         3000u
#define FILLPX          0x5a5a5a5au
#define HP_BYTES        0x10000u
#define PICTURE         4096u           /* pixels of a scene that has a reference */
#define NOT_RUN         9u
#define US_CAP          999999u
#define SHADOW_MAX      0x400000u       /* copy of the mappings; a scene above this runs without the scan */
#define RUNS            6u
#define RUN_WORDS       12u
#define RUN_PRINT       3u
#define HWORDS          12u
#define REF_WORDS       64u
#define DETAIL_MAX      120u
#define DUMP_BYTES      8192u
#define DUMP_BLOCK      64u             /* words */
#define CNT_CAP         99999u

/* result buffer only */
#define D_LOG(conn, ...) do { \
		char b_[N10_LOG_MAX]; \
		int n_ = snprintf(b_, sizeof(b_), __VA_ARGS__); \
		if (n_ > 0 && (conn) != 0) { \
			(void)n10t_call((conn), N10_SEL_LOG, NULL, 0, NULL, 0, b_, (size_t)(n_ < (int)sizeof(b_) - 1 ? n_ : (int)sizeof(b_) - 1)); \
		} \
	} while (0)

struct dbuf {
	uint64_t va;
	uint32_t bytes, mapped;         /* captured size; what was created and mapped */
	uint8_t *p;
};
static struct dbuf db[N10_BOS];
static uint32_t ndb, d_jobs, d_exp[PICTURE];
/* the service's mode as read with the last scene's buffers alive: without a buffer the GPU may be off and the read says 0 */
static uint32_t d_cur, d_first;

struct res {
	uint32_t pass, fail, st[2], code, fa, px, total, bad, bad_at, us[2], fl, hp, worst, left, timeout, faulted, grow;
	int bo, pe;
	uint32_t hw, ow;
};

struct run {
	uint64_t va;
	uint32_t changed, len, w[RUN_WORDS];
};

/* one job of the scene now open */
struct jrec {
	uint32_t ran, slot, st, i1, us, h0, nrun, more, tw, cnt;
	uint64_t jc, fa;
	struct run run[RUNS];
	uint32_t c1[11], c2[8];
};

static struct {
	struct jrec j[2];
	uint32_t hn, hoff[HWORDS], hval[HWORDS];        /* non-zero words of the heap after the first job */
	uint64_t ov;                                    /* output run after the first job: address, changed words, its words */
	uint32_t ow, on, ov_w[REF_WORDS];
} sc;

static uint8_t *d_copy, *d_shadow[N10_BOS], d_seg[N10_BOS];
static uint64_t ref_va, d_cores;
static uint32_t ref_n, ref_w[REF_WORDS];
static uint32_t d_blocks, d_l2, d_detail_lines, d_tune_now;
static uint32_t d_step, d_nopower, d_stop;     /* v673: the step in progress; a refused first buffer; power refused twice */
static const uint8_t *d_dump;
static char d_pict[64][65], d_pict_name[8];

/* the mapped bytes of [va, va + n), when one buffer contains all of them */
static uint8_t *
d_at(uint64_t va, uint64_t n)
{
	for (uint32_t i = 0; i < ndb; i++) {
		if (db[i].p != NULL && va >= db[i].va && n <= db[i].mapped && va - db[i].va <= db[i].mapped - n) {
			return db[i].p + (va - db[i].va);
		}
	}
	return NULL;
}

static void
d_put(uint8_t *p, uint32_t v)
{
	*(volatile uint32_t *)(void *)p = v;
}

static uint32_t
d_get(const uint8_t *p)
{
	return *(const volatile uint32_t *)(const void *)p;
}

/* 1 = every buffer of the scene exists at its own address and is mapped */
static int
d_open(uint32_t conn, const struct n10_cap_scene *s, uint32_t premap)
{
	ndb = 0;
	if (s->nbo > N10_BOS) {
		return 0;
	}
	for (uint32_t i = 0; i < s->nbo; i++) {
		const struct n10_cap_bo *b = &n10_cap_bos[s->bo0 + i];
		uint32_t len = (b->flags & N10_CAP_HEAP) != 0 && b->bytes > premap ? premap : b->bytes;
		uint64_t in[3] = { len, b->flags & N10_BO_NOEXEC, b->va }, out[2] = { 0, 0 };

		if (n10t_call(conn, N10_SEL_BO_CREATE, in, 3, out, 2, NULL, 0) != 0) {
			d_nopower = i == 0 ? 1u : 0u;           /* the first buffer is what powers the GPU */
			return 0;
		}
		if (out[1] != b->va) {
			return 0;
		}
		db[i].va = b->va;
		db[i].bytes = b->bytes;
		db[i].mapped = len;
		db[i].p = n10t_map(conn, (uint32_t)out[0], len);
		if (db[i].p == NULL) {
			return 0;
		}
		ndb = i + 1u;
	}
	return 1;
}

static uint8_t *
d_target(const struct n10_cap_scene *s)
{
	return d_at(s->target, (uint64_t)s->stride * (s->h - 1u) + s->w * 4u);
}

/* zero every mapping, copy the segments (never into the heap), fill the target's rows */
static int
d_load(const struct n10_cap_scene *s)
{
	uint8_t *t;

	for (uint32_t i = 0; i < ndb; i++) {
		for (uint32_t at = 0; at + 4u <= db[i].mapped; at += 4u) {
			d_put(db[i].p + at, 0u);
		}
	}
	for (uint32_t i = 0; i < s->nseg; i++) {
		const struct n10_cap_seg *g = &n10_cap_segs[s->seg0 + i];
		uint8_t *to = d_at(g->va, g->bytes);

		if (to == NULL || (g->va & 3u) != 0 ||
		    (s->heap != 0xffffu && g->va >= db[s->heap].va && g->va - db[s->heap].va < db[s->heap].bytes)) {
			return 0;
		}
		for (uint32_t at = 0; at + 4u <= g->bytes; at += 4u) {
			uint32_t v;

			memcpy(&v, n10_cap_data + g->off + at, 4);
			d_put(to + at, v);
		}
	}
	t = d_target(s);
	if (t == NULL) {
		return 0;
	}
	for (uint32_t y = 0; y < s->h; y++) {
		for (uint32_t x = 0; x < s->w; x++) {
			d_put(t + (size_t)y * s->stride + x * 4u, FILLPX);
		}
	}
	return 1;
}

/* which buffers got a segment (the others hold what the jobs write) */
static void
d_marks(const struct n10_cap_scene *s)
{
	memset(d_seg, 0, sizeof(d_seg));
	for (uint32_t i = 0; i < s->nseg; i++) {
		for (uint32_t k = 0; k < ndb; k++) {
			if (n10_cap_segs[s->seg0 + i].va >= db[k].va && n10_cap_segs[s->seg0 + i].va - db[k].va < db[k].bytes) {
				d_seg[k] = 1;
			}
		}
	}
}

static void
d_copy_in(void)
{
	for (uint32_t i = 0; i < ndb; i++) {
		for (uint32_t at = 0; d_shadow[i] != NULL && at + 4u <= db[i].mapped; at += 4u) {
			uint32_t v = d_get(db[i].p + at);

			memcpy(d_shadow[i] + at, &v, 4);
		}
	}
}

/* a copy of every mapping but the heap, after the last CPU write */
static void
d_shadow_make(const struct n10_cap_scene *s)
{
	uint64_t total = 0, at = 0;

	memset(d_shadow, 0, sizeof(d_shadow));
	for (uint32_t i = 0; i < ndb; i++) {
		total += i != s->heap ? db[i].mapped : 0u;
	}
	free(d_copy);
	d_copy = total != 0 && total <= SHADOW_MAX ? malloc((size_t)total) : NULL;
	for (uint32_t i = 0; d_copy != NULL && i < ndb; i++) {
		if (i != s->heap) {
			d_shadow[i] = d_copy + at;
			at += db[i].mapped;
		}
	}
	d_copy_in();
}

static void
d_run_end(struct jrec *j, uint32_t i, uint32_t first, uint32_t last, uint32_t changed)
{
	uint64_t va = db[i].va + first;

	if (j->nrun < RUNS) {
		struct run *q = &j->run[j->nrun++];

		q->va = va;
		q->changed = changed;
		q->len = (last - first) / 4u + 1u;
		for (uint32_t w = 0; w < RUN_WORDS; w++) {
			q->w[w] = first + 4u * w + 4u <= db[i].mapped ? d_get(db[i].p + first + 4u * w) : 0u;
		}
	} else {
		j->more++;
	}
	/* the output run: the lowest run of the first job in a buffer without a segment */
	if (j == &sc.j[0] && !d_seg[i] && (sc.ow == 0 || va < sc.ov)) {
		sc.ov = va;
		sc.ow = changed;
		sc.on = (last - first) / 4u + 1u;
		sc.on = sc.on > REF_WORDS ? REF_WORDS : sc.on;
		for (uint32_t w = 0; w < sc.on; w++) {
			sc.ov_w[w] = d_get(db[i].p + first + 4u * w);
		}
	}
}

/* what the job wrote: runs of changed words (a run ends before four unchanged words), words changed in the target; the copy follows */
static void
d_scan(const struct n10_cap_scene *s, struct jrec *j)
{
	const uint8_t *t = d_target(s);

	for (uint32_t i = 0; i < ndb; i++) {
		uint32_t first = 0, last = 0, changed = 0;
		int target;

		if (d_shadow[i] == NULL) {
			continue;
		}
		target = t != NULL && t >= db[i].p && t < db[i].p + db[i].mapped;
		for (uint32_t at = 0; at + 4u <= db[i].mapped; at += 4u) {
			uint32_t v = d_get(db[i].p + at), old;

			memcpy(&old, d_shadow[i] + at, 4);
			if (v != old) {
				memcpy(d_shadow[i] + at, &v, 4);
				if (j == NULL) {
					continue;
				}
				if (target) {
					j->tw++;
					continue;
				}
				first = changed == 0 ? at : first;
				last = at;
				changed++;
			} else if (changed != 0 && at - last >= 16u) {
				d_run_end(j, i, first, last, changed);
				changed = 0;
			}
		}
		if (changed != 0) {
			d_run_end(j, i, first, last, changed);
		}
	}
}

static void
d_heap_words(const struct n10_cap_scene *s)
{
	if (s->heap == 0xffffu || s->heap >= ndb) {
		return;
	}
	for (uint32_t at = 0; at + 4u <= HP_BYTES && at + 4u <= db[s->heap].mapped; at += 4u) {
		uint32_t v = d_get(db[s->heap].p + at);

		if (v != 0) {
			if (sc.hn < HWORDS) {
				sc.hoff[sc.hn] = at;
				sc.hval[sc.hn] = v;
			}
			sc.hn++;
		}
	}
}

static uint32_t
d_cap99(uint64_t v)
{
	return v > CNT_CAP ? CNT_CAP : (uint32_t)v;
}

/* the dump of the job just ended: block 0 job manager, 1 tiler, one per L2 slice, one per core number (design 34.4) */
static void
d_counters(struct jrec *j)
{
	static const uint8_t ti[9] = { 6, 11, 12, 13, 14, 21, 37, 26, 27 }, sw[7] = { 5, 6, 11, 23, 24, 46, 47 };
	uint64_t sum[7] = { 0 };
	uint32_t co = 0;

	if (d_dump == NULL) {
		return;
	}
	j->c1[0] = d_cap99(d_get(d_dump + 4u * (j->slot != 0 ? 16u : 8u)));
	j->c1[1] = d_cap99(d_get(d_dump + 4u * (j->slot != 0 ? 17u : 9u)));
	for (uint32_t i = 0; i < 9u; i++) {
		j->c1[2 + i] = d_cap99(d_get(d_dump + 4u * (DUMP_BLOCK + ti[i])));
	}
	for (uint32_t core = 0; core < d_blocks - 2u - d_l2; core++) {
		const uint8_t *b = d_dump + 4u * DUMP_BLOCK * (2u + d_l2 + core);

		if (!(d_cores >> core & 1u)) {
			continue;
		}
		for (uint32_t i = 0; i < 7u; i++) {
			sum[i] += d_get(b + 4u * sw[i]);
		}
		co |= d_get(b + 4u * 26u) != 0 ? 1u << (core & 31u) : 0u;
	}
	for (uint32_t i = 0; i < 7u; i++) {
		j->c2[i] = d_cap99(sum[i]);
	}
	j->c2[7] = co;
	j->cnt = 1;
}

/* a dump buffer on the scene's connection and PERF on its address; no counters when anything is refused */
static void
d_perf(uint32_t conn)
{
	uint64_t id, v = 0, lo = 0, hi = 0, in[3] = { DUMP_BYTES, N10_BO_NOEXEC, 0 }, out[2] = { 0, 0 }, on = 0;
	const uint8_t *p;
	uint32_t top = 0;

	d_dump = NULL;
	if (d_blocks == 0) {
		id = 0x010u;                            /* MEM_FEATURES: L2 slices in bits 11:8, plus one */
		if (n10t_call(conn, N10_SEL_PARAM, &id, 1, &v, 1, NULL, 0) != 0) {
			return;
		}
		id = 0x100u;
		(void)n10t_call(conn, N10_SEL_PARAM, &id, 1, &lo, 1, NULL, 0);
		id = 0x104u;
		(void)n10t_call(conn, N10_SEL_PARAM, &id, 1, &hi, 1, NULL, 0);
		d_cores = (lo & 0xffffffffu) | hi << 32;
		while (top < 64u && d_cores >> top != 0) {
			top++;
		}
		d_l2 = ((uint32_t)v >> 8 & 0xfu) + 1u;
		d_blocks = 2u + d_l2 + top;
	}
	if (d_blocks * DUMP_BLOCK * 4u > DUMP_BYTES) {
		return;
	}
	if (n10t_call(conn, N10_SEL_BO_CREATE, in, 3, out, 2, NULL, 0) != 0) {
		return;
	}
	p = n10t_map(conn, (uint32_t)out[0], DUMP_BYTES);
	if (p != NULL && n10t_call(conn, N10_SEL_PERF, &out[1], 1, &on, 1, NULL, 0) == 0 && on == 1u) {
		d_dump = p;
	}
}

/* SUBMIT and WAIT: the slot status; 255 = refused; a wait that still reports "pending" counts as a time-out */
static uint32_t
d_submit(uint32_t conn, const struct n10_cap_job *j, uint64_t r[4], uint32_t *us)
{
	uint64_t in[2] = { j->jc, j->slot }, id = 0, w[2], t0 = n10t_now_us();
	uint32_t st = 255u;

	memset(r, 0, 4 * sizeof(r[0]));
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (n10t_call(conn, N10_SEL_SUBMIT, in, 2, &id, 1, NULL, 0) == 0) {
		d_jobs++;
		w[0] = id;
		w[1] = WAIT_MS;
		if (n10t_call(conn, N10_SEL_WAIT, w, 2, r, 4, NULL, 0) == 0) {
			st = r[0] == N10_ST_PENDING ? N10_ST_TIMEOUT : (uint32_t)r[0];
		}
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	t0 = n10t_now_us() - t0;
	*us = t0 > US_CAP ? US_CAP : (uint32_t)t0;
	return st;
}

static int
d_match(uint32_t a, uint32_t b, uint32_t tol, uint32_t *worst)
{
	int ok = 1;

	for (int i = 0; i < 32; i += 8) {
		int d = (int)((a >> i) & 0xffu) - (int)((b >> i) & 0xffu);
		uint32_t m = (uint32_t)(d < 0 ? -d : d);

		if (worst != NULL && m > *worst) {
			*worst = m;
		}
		ok &= m <= tol;
	}
	return ok;
}

static uint32_t
d_crc(const struct n10_cap_scene *s, const uint8_t *t)
{
	uint32_t c = 0xffffffffu;

	for (uint32_t y = 0; y < s->h; y++) {
		for (uint32_t x = 0; x < s->w; x++) {
			c ^= d_get(t + (size_t)y * s->stride + x * 4u);
			for (int i = 0; i < 32; i++) {
				c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
			}
		}
	}
	return ~c;
}

/* the target against the reference, rows in order or reversed; returns the matching pixels */
static uint32_t
d_count(const struct n10_cap_scene *s, const uint8_t *t, int reversed, struct res *r)
{
	uint32_t good = 0, seen = 0;

	for (uint32_t y = 0; y < s->h; y++) {
		for (uint32_t x = 0; x < s->w; x++) {
			uint32_t got = d_get(t + (size_t)y * s->stride + x * 4u);
			uint32_t want = d_exp[(reversed ? s->h - 1u - y : y) * s->w + x];

			if (d_match(got, want, s->tol, reversed ? NULL : &r->worst)) {
				good++;
			} else if (!reversed && seen == 0) {
				seen = 1;
				r->bad = got;
				r->bad_at = y * s->w + x;
			}
		}
	}
	return good;
}

/* 1 = the picture is the reference */
static int
d_picture(const struct n10_cap_scene *s, struct res *r)
{
	const uint8_t *t = d_target(s);
	uint32_t n = (uint32_t)s->w * s->h, at = 0;

	for (uint32_t i = 0; i < n; i++) {
		r->left += d_get(t + (size_t)(i / s->w) * s->stride + (i % s->w) * 4u) == FILLPX ? 1u : 0u;
	}
	if (s->nref == 0) {
		uint32_t crc = d_crc(s, t);

		if (crc == s->crc) {
			return 1;
		}
		r->bad = crc;
		r->bad_at = s->crc;
		return 0;
	}
	if (n > PICTURE) {
		return 0;
	}
	for (uint32_t i = 0; i < s->nref && at < n; i++) {
		for (uint32_t k = 0; k < n10_cap_ref[s->ref0 + 2u * i] && at < n; k++) {
			d_exp[at++] = n10_cap_ref[s->ref0 + 2u * i + 1u];
		}
	}
	if (at != n) {
		return 0;
	}
	r->total = n;
	r->px = d_count(s, t, 0, r);
	if (r->px == n) {
		return 1;
	}
	if (d_count(s, t, 1, r) == n) {
		r->fl = 1;
		r->px = n;
		r->bad = 0;
		r->bad_at = 0;
		return 1;
	}
	return 0;
}

static uint32_t
d_hp(const struct n10_cap_scene *s)
{
	uint32_t n = 0;

	if (s->heap == 0xffffu || s->heap >= ndb) {
		return 0;
	}
	for (uint32_t i = 0; i < HP_BYTES && i < db[s->heap].mapped; i++) {
		n += ((const volatile uint8_t *)db[s->heap].p)[i] != 0 ? 1u : 0u;
	}
	return n;
}

/* feed / written before: the reference words at the reference address (and into the copy, so no run shows them) */
static void
d_ref_write(void)
{
	for (uint32_t i = 0; i < ndb; i++) {
		if (!d_seg[i] && ref_va >= db[i].va && 4ull * ref_n <= db[i].mapped && ref_va - db[i].va <= db[i].mapped - 4ull * ref_n) {
			for (uint32_t w = 0; w < ref_n; w++) {
				d_put(db[i].p + (ref_va - db[i].va) + 4u * w, ref_w[w]);
			}
			if (d_shadow[i] != NULL) {
				memcpy(d_shadow[i] + (ref_va - db[i].va), ref_w, 4u * ref_n);
			}
			return;
		}
	}
}

/* 1 = the reference words fit into a buffer of this scene that has no segment */
static int
d_ref_fits(void)
{
	if (ref_n == 0) {
		return 0;
	}
	for (uint32_t i = 0; i < ndb; i++) {
		if (!d_seg[i] && ref_va >= db[i].va && 4ull * ref_n <= db[i].mapped && ref_va - db[i].va <= db[i].mapped - 4ull * ref_n) {
			return 1;
		}
	}
	return 0;
}

/* before job 1 again: zero the heap, the segments again, the target refilled; buffers without a segment stay */
static void
d_again(const struct n10_cap_scene *s)
{
	uint8_t *t = d_target(s);

	if (s->heap != 0xffffu && s->heap < ndb) {
		for (uint32_t at = 0; at + 4u <= db[s->heap].mapped; at += 4u) {
			d_put(db[s->heap].p + at, 0u);
		}
	}
	for (uint32_t i = 0; i < s->nseg; i++) {
		const struct n10_cap_seg *g = &n10_cap_segs[s->seg0 + i];
		uint8_t *to = d_at(g->va, g->bytes);

		for (uint32_t at = 0; to != NULL && at + 4u <= g->bytes; at += 4u) {
			uint32_t v;

			memcpy(&v, n10_cap_data + g->off + at, 4);
			d_put(to + at, v);
		}
	}
	for (uint32_t y = 0; t != NULL && y < s->h; y++) {
		for (uint32_t x = 0; x < s->w; x++) {
			d_put(t + (size_t)y * s->stride + x * 4u, FILLPX);
		}
	}
}

/* one job with its record; 1 = it ended well */
static int
d_one(uint32_t conn, const struct n10_cap_scene *s, uint32_t i, uint32_t premap, struct res *r, struct jrec *rec)
{
	const struct n10_cap_job *j = &n10_cap_jobs[s->job0 + i];
	uint64_t w[4];
	uint32_t us = 0, st = d_submit(conn, j, w, &us);
	const uint8_t *h = d_at(j->jc, 4);

	r->st[i != 0] = st;
	r->us[i != 0] = us;
	if (j->slot == 1u) {
		r->hp = d_hp(s);
	}
	if (rec != NULL) {
		rec->ran = 1;
		rec->slot = j->slot;
		rec->st = st;
		rec->jc = j->jc;
		rec->i1 = (uint32_t)w[1];
		rec->fa = w[2] | w[3] << 32;
		rec->us = us;
		rec->h0 = h != NULL ? d_get(h) : 0u;
		if (st == N10_ST_DONE) {
			d_counters(rec);
		}
	}
	if (st == N10_ST_DONE) {
		return 1;
	}
	r->code = (uint32_t)w[1];
	r->fa = (uint32_t)w[2];
	r->timeout = st == N10_ST_TIMEOUT;
	r->faulted = 1;
	if (st == N10_ST_MMU_FAULT) {
		uint64_t fa = w[2] | w[3] << 32;

		for (uint32_t k = 0; k < ndb; k++) {
			if (fa >= db[k].va && fa - db[k].va < db[k].bytes) {
				r->bo = (int)k;
				r->grow = k == s->heap && fa - db[k].va >= premap && fa - db[k].va < PREMAP_GROWN && premap < PREMAP_GROWN;
			}
		}
	}
	return 0;
}

/* the jobs of a loaded scene, then the picture. how: 'p' plain, 'f' feed, 'w' written before, 'a' again; scan 0: the repeat */
static void
d_jobs_and_picture(uint32_t conn, const struct n10_cap_scene *s, uint32_t premap, char how, int scan, struct res *r)
{
	uint32_t i;

	memset(&sc, 0, sizeof(sc));
	memset(d_shadow, 0, sizeof(d_shadow));
	if (how == 'w') {
		d_ref_write();
	}
	if (scan) {
		d_shadow_make(s);
	}
	for (i = 0; i < s->njob; i++) {
		struct jrec *rec = scan && i < 2u ? &sc.j[i] : NULL;
		uint32_t bit = i == 0 ? 1u : 2u;
		int done = d_one(conn, s, i, premap, r, rec);

		if (rec != NULL) {
			d_scan(s, rec);
			if (i == 0) {
				d_heap_words(s);
			}
		}
		if (done && i == 0 && how == 'f') {
			d_ref_write();
		}
		if (done && i == 0 && how == 'a') {
			d_again(s);
			d_copy_in();
			done = d_one(conn, s, 0, premap, r, NULL);
			d_scan(s, NULL);
		}
		if (done) {
			r->pass |= 1u << bit;
			continue;
		}
		r->pass &= ~(1u << bit);
		r->fail |= 1u << bit;
		if (i == 0 && s->njob > 1u) {
			r->st[1] = NOT_RUN;
		}
		break;
	}
	if (i == s->njob && s->njob != 0) {
		r->pass &= ~8u;
		if (d_picture(s, r)) {
			r->pass |= 8u;
		} else {
			r->fail |= 8u;
		}
	}
	r->hw = sc.hn;
	r->ow = sc.ow > 9999u ? 9999u : sc.ow;
	r->pe = -1;
	if (ref_n != 0 && sc.ow != 0 && strcmp(s->name, "tri") == 0) {
		r->pe = sc.ov == ref_va && sc.on == ref_n && memcmp(sc.ov_w, ref_w, 4u * ref_n) == 0;
	}
}

/* a scene of the cells family: one character per 8 x 8 cell, '.' = all 64 pixels right, else the wrong ones (at most f) */
static void
d_map(uint32_t out, const struct n10_cap_scene *s, const struct res *r)
{
	const uint8_t *t = d_target(s);
	char m[72];
	uint32_t at = 0;

	if (strncmp(s->name, "cells", 5) != 0 || s->w != 64u || s->h != 64u || s->nref == 0 || t == NULL || r->total != 4096u) {
		return;
	}
	for (uint32_t cy = 8u; cy-- != 0;) {
		for (uint32_t cx = 0; cx < 8u; cx++) {
			uint32_t wrong = 0;

			for (uint32_t y = 8u * cy; y < 8u * cy + 8u; y++) {
				for (uint32_t x = 8u * cx; x < 8u * cx + 8u; x++) {
					wrong += d_match(d_get(t + (size_t)y * s->stride + x * 4u), d_exp[(r->fl ? 63u - y : y) * 64u + x], s->tol, NULL) ? 0u : 1u;
				}
			}
			m[at++] = wrong == 0 ? '.' : "0123456789abcdef"[wrong > 15u ? 15u : wrong];
		}
		if (cy != 0) {
			m[at++] = '/';
		}
	}
	m[at] = 0;
	D_LOG(out, "N668D map %.7s %s", s->name, m);
}

/* the picture text of a failed 64 x 64 scene (tri, else the first) is kept and printed once, after pass B */
static void
d_keep_picture(const struct n10_cap_scene *s)
{
	const uint8_t *t = d_target(s);

	if (s->w != 64u || s->h != 64u || t == NULL || (d_pict_name[0] != 0 && strcmp(s->name, "tri") != 0)) {
		return;
	}
	memcpy(d_pict_name, s->name, sizeof(d_pict_name));
	for (uint32_t y = 0; y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			uint32_t p = d_get(t + (size_t)y * s->stride + x * 4u);
			uint32_t red = (p >> (s->swap ? 16 : 0)) & 0xffu, green = (p >> 8) & 0xffu, blue = (p >> (s->swap ? 0 : 16)) & 0xffu;

			d_pict[y][x] = (char)('0' + (red >> 7) * 4u + (green >> 7) * 2u + (blue >> 7));
		}
	}
}

/* 64 lines of 64 characters, the target's last row first */
static void
d_print_picture(uint32_t out)
{
	if (d_pict_name[0] == 0 || out == 0) {
		return;
	}
	D_LOG(out, "N668D %.7s picture", d_pict_name);
	for (uint32_t y = 64u; y-- != 0;) {
		(void)n10t_call(out, N10_SEL_LOG, NULL, 0, NULL, 0, d_pict[y], 64);
	}
}

/* 1 = one more detail line fits the budget */
static int
d_room(uint32_t out)
{
	if (d_detail_lines == DETAIL_MAX) {
		D_LOG(out, "N668D detail cut");
	}
	return d_detail_lines++ < DETAIL_MAX;
}

/* the scan and the counters of the scene: full = both jobs with runs and heap words, else n and counters of the first job */
static void
d_detail(uint32_t out, const char *tag, int full)
{
	for (uint32_t k = 0; k < (full ? 2u : 1u); k++) {
		const struct jrec *j = &sc.j[k];
		uint32_t runs = j->nrun + j->more;

		if (!j->ran) {
			continue;
		}
		if (d_room(out)) {
			D_LOG(out, "N668D %.7s j%u n runs=%u more=%u tw=%u hw=%u", tag, k, runs, runs > RUN_PRINT ? runs - RUN_PRINT : 0u, j->tw,
			    k == 0 ? sc.hn : 0u);
		}
		for (uint32_t i = 0; full && i < j->nrun && i < RUN_PRINT; i++) {
			const struct run *q = &j->run[i];

			if (d_room(out)) {
				D_LOG(out, "N668D %.7s j%u r%u %llx+%u %08x %08x %08x %08x %08x %08x %08x %08x", tag, k, i, (unsigned long long)q->va, q->changed,
				    q->w[0], q->w[1], q->w[2], q->w[3], q->w[4], q->w[5], q->w[6], q->w[7]);
			}
			if (q->len > 8u && d_room(out)) {
				D_LOG(out, "N668D %.7s j%u r%u .. %08x %08x %08x %08x", tag, k, i, q->w[8], q->w[9], q->w[10], q->w[11]);
			}
		}
		for (uint32_t at = 0; full && k == 0 && at < HWORDS && at < sc.hn; at += 6u) {
			char b[N10_LOG_MAX];
			int n = snprintf(b, sizeof(b), "N668D %.7s j%u h", tag, k);

			for (uint32_t i = at; i < at + 6u && i < HWORDS && i < sc.hn && n > 0 && n < (int)sizeof(b); i++) {
				n += snprintf(b + n, sizeof(b) - (size_t)n, " %x:%08x", sc.hoff[i], sc.hval[i]);
			}
			if (d_room(out)) {
				D_LOG(out, "%s", b);
			}
		}
		if (j->cnt) {
			if (d_room(out)) {
				D_LOG(out, "N668D %.7s j%u c1 jm=%u/%u ti=%u/%u/%u/%u/%u psr=%u vsr=%u vc=%u/%u", tag, k, j->c1[0], j->c1[1], j->c1[2], j->c1[3],
				    j->c1[4], j->c1[5], j->c1[6], j->c1[7], j->c1[8], j->c1[9], j->c1[10]);
			}
			if (d_room(out)) {
				D_LOG(out, "N668D %.7s j%u c2 fr=%u/%u/%u ct=%u/%u lw=%u/%u co=%x", tag, k, j->c2[0], j->c2[1], j->c2[2], j->c2[3], j->c2[4],
				    j->c2[5], j->c2[6], j->c2[7]);
			}
		}
	}
}

/*
 * The scene's connection and buffers. No power (design 38.6): close, 300 ms, once more; refused again: the child stops. The connection stays in
 * *conn, also after a failure; d_done closes it.
 */
static int
d_power(uint32_t *conn, const struct n10_cap_scene *s, uint32_t premap)
{
	for (int again = 0;; again = 1) {
		ndb = 0;
		d_nopower = 0;
		*conn = n10t_open();
		if (*conn != 0 && d_open(*conn, s, premap)) {
			return 1;
		}
		if (!d_nopower) {
			return 0;
		}
		if (again) {
			d_stop = 1;
			n10g_say(*conn, "N668D stop power step=%u", d_step);
			return 0;
		}
		n10t_close(*conn);
		n10t_sleep_ms(300);
	}
}

/*
 * A scene on its own connection: opened, loaded and run; 0 = it could not be set up (r->pass says whether it was loaded). The connection stays
 * in *conn for the lines that read the buffers; d_done closes it.
 */
static int
d_run(uint32_t *conn, const struct n10_cap_scene *s, uint32_t premap, char how, int counters, int scan, struct res *r)
{
	memset(r, 0, sizeof(*r));
	r->bo = -1;
	r->pe = -1;
	d_cur = 0;
	d_dump = NULL;
	memset(&sc, 0, sizeof(sc));
	if (!d_power(conn, s, premap) || !d_load(s)) {
		r->fail = 1u;
		return 0;
	}
	r->pass = 1u;
	d_cur = d_mode(*conn);
	d_first = d_first != 0 ? d_first : d_cur;
	d_marks(s);
	if ((how == 'f' || how == 'w') && !d_ref_fits()) {
		return 0;
	}
	if (counters) {
		d_perf(*conn);
	}
	d_jobs_and_picture(*conn, s, premap, how, scan, r);
	return 1;
}

static void
d_done(uint32_t conn)
{
	d_dump = NULL;
	if (conn != 0) {
		n10t_close(conn);
	}
	ndb = 0;
}

/* pass B: one scene with the lines of v670; the first three failed scenes get the buffer and job lines and the full detail */
static void
d_line(char b[N10_LOG_MAX], const struct n10_cap_scene *s, const struct res *r)
{
	(void)snprintf(b, N10_LOG_MAX, "N668D %.7s m=%x d=%x/%x st=%u/%u c=%x fa=%x bo=%d px=%u/%u bad=%x@%x us=%u/%u", s->name, d_cur, r->pass, r->fail,
	    r->st[0], r->st[1], r->code, r->fa, r->bo, r->px, r->total, r->bad, r->bad_at, r->us[0], r->us[1]);
}

static void
d_scene(uint32_t out, const struct n10_cap_scene *s, uint32_t premap, uint32_t *ringed, uint32_t *detailed, struct res *r)
{
	uint32_t conn = 0, bytes = 0;
	const uint8_t *t;
	char b[N10_LOG_MAX];
	int bad, full;

	(void)d_run(&conn, s, premap, 'p', 0, 1, r);
	if (d_stop) {
		d_done(conn);
		return;
	}
	bad = !(r->fail == 0 && (r->pass & 8u) != 0);
	full = bad && !r->grow && *detailed < 3u && r->pass != 0;
	if (full) {
		(*detailed)++;
		for (uint32_t i = 0; i < ndb; i++) {
			bytes += db[i].mapped;
		}
		D_LOG(out, "N668D %.7s bufs=%u bytes=%u pre=%x", s->name, ndb, bytes, premap);
		for (uint32_t k = 0; k < 2u; k++) {
			const struct jrec *j = &sc.j[k];

			if (j->ran) {
				D_LOG(out, "N668D %.7s j%u jc=%llx sl=%u st=%u i=%x fa=%llx us=%u h0=%x", s->name, k, (unsigned long long)j->jc, j->slot, j->st,
				    j->i1, (unsigned long long)j->fa, j->us, j->h0);
			}
		}
	}
	t = r->pass != 0 ? d_target(s) : NULL;
	if (t != NULL && bad) {
		D_LOG(out, "N668D %.7s hp=%u worst=%u fl=%u crc=%08x/%08x left=%u px=%08x %08x %08x %08x", s->name, r->hp, r->worst, r->fl, d_crc(s, t),
		    s->crc, r->left, d_get(t), d_get(t + 4), d_get(t + 8), d_get(t + 12));
		d_map(out, s, r);
		if (bad && !r->grow) {
			d_keep_picture(s);
		}
	}
	d_line(b, s, r);
	if (bad && !r->grow && *ringed < 8u) {
		(*ringed)++;
		n10g_say(out, "%s", b);
	} else {
		/* v680 (review B1): a passed scene is one short line (the D ladder has passed since v675) */
		if (bad) {
			D_LOG(out, "%s", b);
		} else {
			D_LOG(out, "N668D %.7s ok", s->name);
		}
	}
	if (full) {
		d_detail(out, s->name, 1);
	}
	d_done(conn);
}

/* 16 more runs of a passed scene on one connection */
static void
d_repeat(uint32_t out, const struct n10_cap_scene *s, uint32_t premap)
{
	uint32_t conn = 0, ok = 0, lo[2] = { US_CAP, US_CAP }, hi[2] = { 0, 0 };

	if (d_power(&conn, s, premap)) {
		for (uint32_t n = 0; n < 16u; n++) {
			struct res r;

			memset(&r, 0, sizeof(r));
			r.bo = -1;
			if (!d_load(s)) {
				continue;
			}
			d_jobs_and_picture(conn, s, premap, 'p', 0, &r);
			ok += r.fail == 0 && (r.pass & 8u) != 0 ? 1u : 0u;
			for (uint32_t k = 0; k < 2u && k < s->njob; k++) {
				lo[k] = r.us[k] < lo[k] ? r.us[k] : lo[k];
				hi[k] = r.us[k] > hi[k] ? r.us[k] : hi[k];
			}
		}
	}
	if (d_stop) {
		d_done(conn);
		return;
	}
	n10g_say(out, "N668D rep %.7s m=%x n=16 ok=%u us=%u-%u/%u-%u", s->name, d_first, ok, hi[0] != 0 ? lo[0] : 0u, hi[0], hi[1] != 0 ? lo[1] : 0u, hi[1]);
	d_done(conn);
}

static uint32_t
d_set_mode(uint32_t out, uint64_t want)
{
	uint64_t got = 0;

	/* no buffer is alive on any connection: reopen the line connection and set the mode there */
	if (out != 0) {
		n10t_close(out);
	}
	out = n10t_open();
	if (out != 0) {
		(void)n10t_call(out, N10_SEL_MODE, &want, 1, &got, 1, NULL, 0);
	}
	return out;
}

/*
 * The tune word, with no scene connection open. A change of the group bits needs the next power-on: the line connection is closed and opened again.
 * 0 = the kernel did not take the word.
 */
static int
d_tune(uint32_t *out, uint32_t word, uint64_t *got)
{
	uint64_t in = word;

	*got = 0;
	if (*out == 0 || n10t_call(*out, N10_SEL_TUNE, &in, 1, got, 1, NULL, 0) != 0 || *got != word) {
		return 0;
	}
	if (((word ^ d_tune_now) & 0x3f8000u) != 0) {
		n10t_close(*out);
		*out = n10t_open();
	}
	d_tune_now = word;
	return 1;
}

static uint32_t
d_scene_of(const char *name)
{
	uint32_t k;

	for (k = 0; k < N10_CAP_SCENES && strcmp(n10_cap_scenes[k].name, name) != 0; k++) {
	}
	return k;
}

static uint32_t
d_type(const struct n10_cap_scene *s)
{
	for (uint32_t i = 0; i < s->njob; i++) {
		if (n10_cap_jobs[s->job0 + i].slot == 1u) {
			return n10_cap_jobs[s->job0 + i].type;
		}
	}
	return 0;
}

/* steps S+4..S+6 (design 38.6): every scene under one tune word; one line for the pass, a scene's own line only when it fails */
static void
d_quiet(uint32_t *out, uint32_t step, uint32_t word, int counters)
{
	uint32_t ok = 0, bad = 0, skip = 0, streak = 0, detailed = 0, idvs = 0, idvs_n = 0, no = 0, no_n = 0;
	const char *first_bad = "-";
	uint64_t got = 0;

	if (!d_tune(out, word, &got)) {
		n10g_say(*out, "N668D v%u skip t=%x/%x", step, word, (uint32_t)got);
		return;
	}
	for (uint32_t k = 0; k < N10_CAP_SCENES; k++) {
		const struct n10_cap_scene *s = &n10_cap_scenes[k];
		uint32_t type = d_type(s), premap = PREMAP, conn = 0;
		struct res r;

		idvs_n += type == 10u ? 1u : 0u;
		no_n += type == 5u ? 1u : 0u;
		if (d_stop || streak >= 3u) {
			skip++;
			continue;
		}
		(void)d_run(&conn, s, premap, 'p', counters, counters, &r);
		if (r.grow) {
			d_done(conn);
			premap = PREMAP_GROWN;
			(void)d_run(&conn, s, premap, 'p', counters, counters, &r);
		}
		if (d_stop) {
			d_done(conn);
			skip++;
			continue;
		}
		streak = r.timeout ? streak + 1u : 0u;
		if (r.fail == 0 && (r.pass & 8u) != 0) {
			ok++;
			idvs += type == 10u ? 1u : 0u;
			no += type == 5u ? 1u : 0u;
		} else {
			char b[N10_LOG_MAX];

			bad++;
			if (first_bad[0] == '-') {
				first_bad = s->name;
			}
			d_line(b, s, &r);
			D_LOG(*out, "%s", b);
			if (counters && detailed < 3u && r.pass != 0) {
				detailed++;
				d_detail(*out, s->name, 1);
			}
		}
		d_done(conn);
	}
	n10g_say(*out, "N668D all v%u t=%x cnt=%u ok=%u bad=%u skip=%u first=%.7s idvs=%u/%u no=%u/%u", step, word, counters ? 1u : 0u, ok, bad, skip,
	    first_bad, idvs, idvs_n, no, no_n);
}

#define CONTROLS        11u

/* steps S+7..S+17 (design 38.6): one scene per step, i = 0..10 */
static void
d_control(uint32_t *out, uint32_t step, uint32_t i)
{
	static const struct {
		const char *scene;
		uint32_t tune;
		char how;
	} v[CONTROLS] = {
		{ "trin", 0, 'p' }, { "tri", 0, 'p' }, { "tri", 0, 'w' }, { "tri", 0x200, 'p' }, { "cellsn", 0, 'p' }, { "cells", 0, 'p' },
		{ "tril", 0, 'p' }, { "tri", 0, 'p' }, { "tri", 0x8000, 'p' }, { "tri", 0x8003, 'p' }, { "tri", 0x103, 'p' },
	};
	uint32_t k = d_scene_of(v[i].scene), conn = 0;
	const struct n10_cap_scene *s;
	struct res r;
	uint64_t got = 0;
	int set, ok;

	if (k == N10_CAP_SCENES) {
		n10g_say(*out, "N668D v%u skip", step);
		return;
	}
	s = &n10_cap_scenes[k];
	if (i == CONTROLS - 1u) {                       /* the line connection closed and opened once */
		if (*out != 0) {
			n10t_close(*out);
		}
		*out = n10t_open();
	}
	if (!d_tune(out, v[i].tune, &got)) {
		n10g_say(*out, "N668D v%u skip t=%x/%x", step, v[i].tune, (uint32_t)got);
		return;
	}
	if (i == 7u) {
		*out = d_set_mode(*out, 0);             /* 26 MHz, polling */
	}
	set = d_run(&conn, s, PREMAP, v[i].how, i != CONTROLS - 1u, 1, &r);
	if (d_stop) {
		d_done(conn);
		return;
	}
	if (!set && v[i].how == 'w' && r.pass != 0) {
		n10g_say(*out, "N668D v%u skip ref", step);
	} else {
		char tag[8];

		ok = set && r.fail == 0 && (r.pass & 8u) != 0;
		if (i == 0 && ok && sc.ow != 0) {
			ref_va = sc.ov;
			ref_n = sc.on;
			memcpy(ref_w, sc.ov_w, sizeof(ref_w));
		}
		n10g_say(*out, "N668D v%u t=%x %.7s %c d=%x/%x st=%u/%u px=%u/%u bad=%x@%x pe=%d hw=%u ow=%u us=%u/%u", step, v[i].tune, s->name,
		    v[i].how, r.pass, r.fail, r.st[0], r.st[1], r.px, r.total, r.bad, r.bad_at, r.pe, r.hw, r.ow, r.us[0], r.us[1]);
		if (set) {
			(void)snprintf(tag, sizeof(tag), "v%u", step);
			d_map(*out, s, &r);
			d_detail(*out, tag, (i >= 1u && i <= 3u) || !ok);
		}
	}
	d_done(conn);
	if (i == 7u) {
		*out = d_set_mode(*out, d_first != 0 ? d_first : N10_MODE_IRQ | N10_MODE_CLOCK);
	}
	if (i == CONTROLS - 1u) {                       /* power-off after a one-core job */
		(void)d_tune(out, 0x3u, &got);
		if (*out != 0) {
			n10t_close(*out);
		}
		*out = 0;
	}
}

/* step S+18: eight open / tri / close cycles, counters in the odd ones; pw = the power-offs the service counted */
static void
d_cycles(uint32_t *out)
{
	uint32_t k = d_scene_of("tri"), ok = 0;
	uint64_t s0[N10_STATS] = { 0 }, s1[N10_STATS] = { 0 }, got = 0;

	if (*out == 0) {
		*out = n10t_open();
	}
	if (k == N10_CAP_SCENES || !d_tune(out, 0x3u, &got)) {
		n10g_say(*out, "N668D pwr skip");
		return;
	}
	(void)n10t_call(*out, N10_SEL_STATS, NULL, 0, s0, N10_STATS, NULL, 0);
	n10t_close(*out);
	*out = 0;
	for (uint32_t c = 1; c <= 2u && !d_stop; c++) {
		uint32_t conn = 0;
		struct res r;

		(void)d_run(&conn, &n10_cap_scenes[k], PREMAP, 'p', (int)(c & 1u), 0, &r);
		ok += r.fail == 0 && (r.pass & 8u) != 0 ? 1u : 0u;
		d_done(conn);
	}
	*out = n10t_open();
	if (*out != 0) {
		(void)n10t_call(*out, N10_SEL_STATS, NULL, 0, s1, N10_STATS, NULL, 0);
	}
	n10g_say(*out, "N668D pwr n=2 ok=%u pw=%u", ok, (uint32_t)(s1[N10_STAT_POWER] - s0[N10_STAT_POWER]));
}

int
n10gpu_d(uint32_t first, uint32_t last)
{
	uint32_t out = n10t_open(), ok = 0, bad = 0, skip = 0, fl = 0, streak = 0, ringed = 0, detailed = 0, tc;
	uint32_t n = N10_CAP_SCENES, k, rep[3] = { N10_CAP_SCENES, N10_CAP_SCENES, N10_CAP_SCENES }, rep_pre[3] = { 0, 0, 0 };
	uint32_t idvs = 0, idvs_n = 0, no = 0, no_n = 0;
	uint32_t from = first != 0 ? first : 1u, to = last != 0 ? last : N10_CAP_SCENES + 18u;
	const char *first_bad = "-";
	uint64_t t0 = n10t_now_ms(), v = 0, id = N10_PARAM_TUNE;

	d_jobs = 0;
	d_first = 0;
	d_blocks = 0;
	d_detail_lines = 0;
	d_pict_name[0] = 0;
	ref_n = 0;
	d_tune_now = 0;
	d_stop = 0;
	if (out != 0 && n10t_call(out, N10_SEL_PARAM, &id, 1, &v, 1, NULL, 0) == 0) {
		d_tune_now = (uint32_t)v;
	}
	tc = d_tune_now;
	for (k = 0; k < n; k++) {
		const struct n10_cap_scene *s = &n10_cap_scenes[k];
		uint32_t premap = PREMAP, type = d_type(s);
		struct res r;

		idvs_n += type == 10u ? 1u : 0u;
		no_n += type == 5u ? 1u : 0u;
		if (k + 1u < from || k + 1u > to) {
			continue;
		}
		if (d_stop || streak >= 3u) {
			skip++;
			continue;
		}
		d_step = k + 1u;
		n10t_mark(d_step);
		d_scene(out, s, premap, &ringed, &detailed, &r);
		if (!d_stop && r.grow) {
			premap = PREMAP_GROWN;
			d_scene(out, s, premap, &ringed, &detailed, &r);
		}
		if (d_stop) {
			skip++;
			continue;
		}
		streak = r.timeout ? streak + 1u : 0u;
		if (r.fail == 0 && (r.pass & 8u) != 0) {
			uint32_t which = strcmp(s->name, "cells") == 0 ? 1u : strcmp(s->name, "big") == 0 ? 2u : 3u;

			ok++;
			fl += r.fl;
			idvs += type == 10u ? 1u : 0u;
			no += type == 5u ? 1u : 0u;
			if (strcmp(s->name, "tri") == 0 || (strcmp(s->name, "trin") == 0 && rep[0] == n)) {
				which = 0;
			}
			if (which < 3u) {
				rep[which] = k;
				rep_pre[which] = premap;
			}
		} else {
			bad++;
			if (first_bad[0] == '-') {
				first_bad = s->name;
			}
		}
	}
	d_print_picture(out);
	for (uint32_t i = 0; i < 3u; i++) {
		uint32_t step = n + 1u + i;

		if (step >= from && step <= to && !d_stop && rep[i] != n) {
			d_step = step;
			n10t_mark(step);
			d_repeat(out, &n10_cap_scenes[rep[i]], rep_pre[i]);
		}
	}
	for (uint32_t i = 0; i < 3u; i++) {
		static const uint32_t word[3] = { 0x2u, 0x7u, 0x3u };
		uint32_t step = n + 4u + i;

		if (step >= from && step <= to && !d_stop) {
			d_step = step;
			n10t_mark(step);
			d_quiet(&out, step, word[i], i == 2u);
		}
	}
	for (uint32_t i = 0; i < CONTROLS; i++) {
		uint32_t step = n + 7u + i;

		if (step >= from && step <= to && !d_stop) {
			d_step = step;
			n10t_mark(step);
			d_control(&out, step, i);
		}
	}
	if (n + 18u >= from && n + 18u <= to && !d_stop) {
		d_step = n + 18u;
		n10t_mark(d_step);
		d_cycles(&out);
	}
	if (out == 0) {
		out = n10t_open();
	}
	if (ok + bad + skip != 0u) {    /* v674 (design 40.2): n = the scenes run by this child */
		n10g_say(out, "N668D sum t=%x m=%x n=%u ok=%u bad=%u skip=%u fl=%u first=%.7s idvs=%u/%u no=%u/%u jobs=%u ms=%u", tc, d_first, ok + bad + skip, ok,
		    bad, skip, fl, first_bad, idvs, idvs_n, no, no_n, d_jobs, (uint32_t)(n10t_now_ms() - t0));
	}
	n10t_mark(to + 1u);
	if (out != 0) {
		n10t_close(out);
	}
	free(d_copy);
	d_copy = NULL;
	return 0;
}

#endif
