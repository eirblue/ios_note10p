/*
 * v670 (GPU design 31.6): ladder D, the replay of Mesa's job chains. Child "n10bthelper gpud <first>"; steps are the scene numbers from 1, in the
 * header's order. Plain C over the transport of n10gputest.h, so it builds for the host test too. The only file that includes n10_gpu_caps.h.
 */
#include <stdint.h>
#include <stdio.h>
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
n10gpu_d(uint32_t first)
{
	uint32_t conn = n10t_open();

	(void)first;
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
static uint32_t ndb, d_jobs, d_exp[PICTURE], d_pictured;
/* the service's mode as read with the last scene's buffers alive: without a buffer the GPU may be off and the read says 0 */
static uint32_t d_cur, d_first;

struct res {
	uint32_t pass, fail, st[2], code, fa, px, total, bad, bad_at, us[2], fl, hp, worst, left, timeout, faulted, grow;
	int bo;
};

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

		if (n10t_call(conn, N10_SEL_BO_CREATE, in, 3, out, 2, NULL, 0) != 0 || out[1] != b->va) {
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

/* 64 lines of 64 characters, the target's last row first; 1 = red, green, blue bits of the pixel */
static void
d_text(uint32_t out, const struct n10_cap_scene *s)
{
	const uint8_t *t = d_target(s);
	char line[65];

	if (s->w != 64u || s->h != 64u || t == NULL || out == 0) {
		return;
	}
	D_LOG(out, "N668D %.7s picture", s->name);
	for (uint32_t y = 64u; y-- != 0;) {
		for (uint32_t x = 0; x < 64u; x++) {
			uint32_t p = d_get(t + (size_t)y * s->stride + x * 4u);
			uint32_t red = (p >> (s->swap ? 16 : 0)) & 0xffu, green = (p >> 8) & 0xffu, blue = (p >> (s->swap ? 0 : 16)) & 0xffu;

			line[x] = (char)('0' + (red >> 7) * 4u + (green >> 7) * 2u + (blue >> 7));
		}
		(void)n10t_call(out, N10_SEL_LOG, NULL, 0, NULL, 0, line, 64);
	}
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

/* the jobs of a loaded scene, then the picture */
static void
d_jobs_and_picture(uint32_t out, uint32_t conn, const struct n10_cap_scene *s, uint32_t premap, struct res *r)
{
	uint32_t i;

	for (i = 0; i < s->njob; i++) {
		const struct n10_cap_job *j = &n10_cap_jobs[s->job0 + i];
		uint64_t w[4];
		uint32_t us = 0, st = d_submit(conn, j, w, &us), bit = i == 0 ? 1u : 2u;
		const uint8_t *h = d_at(j->jc, 4);

		r->st[i != 0] = st;
		r->us[i != 0] = us;
		if (j->slot == 1u) {
			r->hp = d_hp(s);
		}
		if (out != 0) {
			D_LOG(out, "N668D %.7s j%u jc=%llx sl=%u st=%u i=%x/%x fa=%x:%x us=%u h0=%x", s->name, i, (unsigned long long)j->jc, j->slot, st,
			    (uint32_t)w[0], (uint32_t)w[1], (uint32_t)w[3], (uint32_t)w[2], us, h != NULL ? d_get(h) : 0u);
		}
		if (st == N10_ST_DONE) {
			r->pass |= 1u << bit;
			continue;
		}
		r->pass &= ~(1u << bit);
		r->fail |= 1u << bit;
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
		if (i == 0 && s->njob > 1u) {
			r->st[1] = NOT_RUN;
		}
		return;
	}
	if (s->njob != 0) {
		r->pass &= ~8u;
		if (d_picture(s, r)) {
			r->pass |= 8u;
		} else {
			r->fail |= 8u;
		}
	}
}

/* one scene on its own connection; "out" takes the result lines and keeps the GPU powered. Prints the scene's line before closing. */
static void
d_scene(uint32_t out, const struct n10_cap_scene *s, uint32_t premap, int ring, struct res *r)
{
	uint32_t conn = n10t_open(), bytes = 0;
	const uint8_t *t;
	char b[N10_LOG_MAX];

	memset(r, 0, sizeof(*r));
	r->bo = -1;
	ndb = 0;
	d_cur = 0;
	if (conn != 0 && d_open(conn, s, premap) && d_load(s)) {
		r->pass = 1u;
		d_cur = d_mode(conn);
		d_first = d_first != 0 ? d_first : d_cur;
		for (uint32_t i = 0; i < ndb; i++) {
			bytes += db[i].mapped;
		}
		D_LOG(out, "N668D %.7s bufs=%u bytes=%u pre=%x", s->name, ndb, bytes, premap);
		d_jobs_and_picture(out, conn, s, premap, r);
		t = d_target(s);
		if (t != NULL) {
			D_LOG(out, "N668D %.7s hp=%u worst=%u fl=%u crc=%08x/%08x left=%u px=%08x %08x %08x %08x", s->name, r->hp, r->worst, r->fl, d_crc(s, t),
			    s->crc, r->left, d_get(t), d_get(t + 4), d_get(t + 8), d_get(t + 12));
		}
	} else {
		r->fail = 1u;
	}
	(void)snprintf(b, sizeof(b), "N668D %.7s m=%x d=%x/%x st=%u/%u c=%x fa=%x bo=%d px=%u/%u bad=%x@%x us=%u/%u", s->name, d_cur, r->pass, r->fail,
	    r->st[0], r->st[1], r->code, r->fa, r->bo, r->px, r->total, r->bad, r->bad_at, r->us[0], r->us[1]);
	if (ring && !r->grow) {
		n10g_say(out, "%s", b);
	} else {
		D_LOG(out, "%s", b);
	}
	if (ring && !r->grow && (r->pass & 1u) != 0) {
		if (strcmp(s->name, "tri") == 0) {
			d_text(out, s);
		} else if (r->fail != 0 && d_pictured == 0 && s->w == 64u) {
			d_pictured = 1;
			d_text(out, s);
		}
	}
	if (conn != 0) {
		n10t_close(conn);
	}
	ndb = 0;
}

/* 16 more runs of a passed scene on one connection */
static void
d_repeat(uint32_t out, const struct n10_cap_scene *s, uint32_t premap)
{
	uint32_t conn = n10t_open(), ok = 0, lo[2] = { US_CAP, US_CAP }, hi[2] = { 0, 0 };

	if (conn != 0 && d_open(conn, s, premap)) {
		for (uint32_t n = 0; n < 16u; n++) {
			struct res r;

			memset(&r, 0, sizeof(r));
			r.bo = -1;
			if (!d_load(s)) {
				continue;
			}
			d_jobs_and_picture(0, conn, s, premap, &r);
			ok += r.fail == 0 && (r.pass & 8u) != 0 ? 1u : 0u;
			for (uint32_t k = 0; k < 2u && k < s->njob; k++) {
				lo[k] = r.us[k] < lo[k] ? r.us[k] : lo[k];
				hi[k] = r.us[k] > hi[k] ? r.us[k] : hi[k];
			}
		}
	}
	n10g_say(out, "N668D rep m=%x n=16 ok=%u us=%u-%u/%u-%u", d_first, ok, hi[0] != 0 ? lo[0] : 0u, hi[0], hi[1] != 0 ? lo[1] : 0u, hi[1]);
	if (conn != 0) {
		n10t_close(conn);
	}
	ndb = 0;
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

int
n10gpu_d(uint32_t first)
{
	uint32_t out = n10t_open(), ok = 0, bad = 0, skip = 0, fl = 0, streak = 0, tri_pre = 0, clear_ok = 0;
	uint32_t n = N10_CAP_SCENES, cure = N10_CAP_SCENES, k, tri = N10_CAP_SCENES;
	const char *first_bad = "-";
	uint64_t t0 = n10t_now_ms();

	d_jobs = 0;
	d_first = 0;
	d_pictured = 0;
	for (k = first != 0 ? first - 1u : 0u; k < n; k++) {
		const struct n10_cap_scene *s = &n10_cap_scenes[k];
		uint32_t premap = PREMAP;
		struct res r;

		if (streak >= 3u) {
			skip++;
			continue;
		}
		n10t_mark(k + 1u);
		d_scene(out, s, premap, 1, &r);
		if (r.grow) {
			premap = PREMAP_GROWN;
			d_scene(out, s, premap, 1, &r);
		}
		streak = r.timeout ? streak + 1u : 0u;
		if (r.fail == 0 && (r.pass & 8u) != 0) {
			ok++;
			fl += r.fl;
			if (strcmp(s->name, "clear") == 0) {
				clear_ok = 1;
			} else if (strcmp(s->name, "tri") == 0) {
				tri = k;
				tri_pre = premap;
			}
		} else {
			bad++;
			if (first_bad[0] == '-') {
				first_bad = s->name;
			}
			if (clear_ok && r.faulted && cure == n) {
				cure = k;
			}
		}
	}
	if (tri != n) {
		n10t_mark(n + 1u);
		d_repeat(out, &n10_cap_scenes[tri], tri_pre);
	}
	if (cure != n && d_first != 0u) {
		struct res r;

		n10t_mark(n + 2u);
		out = d_set_mode(out, 0);
		d_scene(out, &n10_cap_scenes[cure], PREMAP, 1, &r);
		out = d_set_mode(out, d_first);
	}
	n10g_say(out, "N668D sum m=%x n=%u ok=%u bad=%u skip=%u fl=%u first=%.7s jobs=%u ms=%u", d_first, n, ok, bad, skip, fl, first_bad, d_jobs,
	    (uint32_t)(n10t_now_ms() - t0));
	n10t_mark(n + 3u);
	if (out != 0) {
		n10t_close(out);
	}
	return 0;
}

#endif
