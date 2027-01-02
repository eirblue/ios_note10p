/* n10drm (GPU design 35.2 / 42, R2b): the part of libdrm that Mesa's panfrost driver calls, on our GPU service
 * (n10_gpu_abi.h). Handles given to Mesa are the kernel's + 1 (GEM's 0 means "none"). v695 (gpu-port 119.3): SUBMIT keeps the job's id
 * and returns; drain waits for all of them in order, at a fence wait and a cache sync of a surface they use. v697 (129.1): a full queue
 * waits for the oldest job only, a wait for a buffer for the jobs up to the last one that uses it. N10_QUEUE_JOBS=0: SUBMIT waits, as before. */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "xf86drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "n10_gpu_abi.h"
#include "n10k.h"

#define WAIT_MS 5000u

/* one entry per kernel handle. No lock: entries are written only by the owner of the handle the kernel gave out. */
static struct { uint64_t va, bytes; void *map; int live; uint32_t surface; } bos[N10_BOS];    /* surface: v679, an imported IOSurface id */
uint32_t n10_drm_jobs, n10_drm_last_status;
uint32_t n10_drm_break_next;        /* v680 (C12): the next job goes to an unmapped address */
/* v679 (GPU design 58.2): a buffer could not be made. It stays: Mesa goes on after a failed allocation, so no job is started after one */
uint32_t n10_drm_nomem;
uint64_t n10_drm_nomem_asked, n10_drm_nomem_live, n10_drm_nomem_parked;
uint32_t n10_drm_creates;
uint64_t n10_drm_map_ns, n10_drm_free_ns;
static unsigned failed_row;          /* v691: failed creates in a row */
static uint64_t last_job;            /* v699: the kernel's number of the last job submitted */
/* v695 (119.3): the unfinished jobs, the buffers they use and the handles freed meanwhile (the kernel refuses BO_FREE until then) */
#define DEAD_MAX 64u
static uint64_t queued[N10_QUEUE];
static uint32_t nqueued, ndead, dead[DEAD_MAX];
static uint64_t last[N10_BOS];              /* v697: the number of the last job that uses the buffer; unfinished while > done */
static uint64_t done;                       /* jobs waited for; queued[i] is job done + 1 + i */
uint64_t n10_drm_qf_n, n10_drm_qf_ns;       /* v697 (129.3): waits because the queue was full */
uint32_t n10_drm_queue_bad;             /* the first bad status since it was last taken */
uint32_t n10_drm_flush_only;            /* a fence wait does not drain (finish_frame inside an open command buffer) */
uint64_t n10_drm_hw_us;                 /* 119.5: GPU time of the done jobs */
uint32_t n10_drm_place, n10_drm_pw_n[N10_PW_N];   /* v728: the waits by place */
uint64_t n10_drm_pw_ns[N10_PW_N];
/* v702 (L3, C52), v703: the numbers (as done counts, from 1) of the last failed jobs, for n10_drm_wait_to */
#define BAD_MAX 64u
static uint64_t bad_job[BAD_MAX];
static uint32_t bad_st[BAD_MAX];                /* v708: their status */
static uint32_t nbad;

/*
 * v689 (gpu-port 97.1): where the time of the library's calls goes: WAIT ns, BO_CREATE ns, buffers made, their bytes, shader compiles, their ns.
 * All calls are serialized by the library's lock.
 */
static uint64_t slow_v[6];
static unsigned comp_depth;
uint64_t n10_drm_maps, n10_drm_map_kb, n10_drm_map_max_ns;
uint32_t n10_comp_tag, n10_comp_draw, n10_comp_listed;
struct n10_comp_rec n10_comp_list[N10_COMP_LIST];

/* v738 (gpu-port 278.5 item 1): the ready buffers: not yet Mesa's, so not in bos */
#define READY_MAX 4u
static pthread_mutex_t ready_lk = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t id, handle, flags; uint64_t size, va; } ready[READY_MAX];     /* id 0 = free */
static uint32_t ready_ids;
uint64_t n10_drm_big_size;
uint32_t n10_drm_big_flags;

uint32_t n10_drm_ready_make(uint64_t size, uint32_t flags)
{
    uint64_t in[3] = { size, flags, 0 }, out[2] = { 0, 0 };
    uint32_t id = 0;

    if (n10k_call(N10_SEL_BO_CREATE, in, 3, out, 2) || out[0] >= N10_BOS)
        return 0;                               /* the ordinary create asks again and reports */
    pthread_mutex_lock(&ready_lk);
    for (unsigned i = 0; i < READY_MAX && !id; i++)
        if (!ready[i].id) {
            ready_ids += !(ready_ids + 1u);     /* never 0 */
            ready[i].id = id = ++ready_ids;
            ready[i].handle = (uint32_t)out[0];
            ready[i].flags = flags;
            ready[i].size = size;
            ready[i].va = out[1];
        }
    pthread_mutex_unlock(&ready_lk);
    if (!id) {                                  /* no place: never used by a job, so the kernel takes it back */
        uint64_t h = out[0];

        (void)n10k_call(N10_SEL_BO_FREE, &h, 1, NULL, 0);
    }
    return id;
}

/* a ready buffer of exactly this size and flags: 1 = taken */
static int ready_take(uint64_t size, uint32_t flags, uint64_t out[2])
{
    int got = 0;

    pthread_mutex_lock(&ready_lk);
    for (unsigned i = 0; i < READY_MAX && !got; i++)
        if (ready[i].id && ready[i].size == size && ready[i].flags == flags) {
            out[0] = ready[i].handle;
            out[1] = ready[i].va;
            ready[i].id = 0;
            got = 1;
        }
    pthread_mutex_unlock(&ready_lk);
    return got;
}

static uint64_t ready_bytes(void)
{
    uint64_t n = 0;

    pthread_mutex_lock(&ready_lk);
    for (unsigned i = 0; i < READY_MAX; i++)
        n += ready[i].id ? ready[i].size : 0;
    pthread_mutex_unlock(&ready_lk);
    return n;
}

static uint64_t slow_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void n10_drm_slow(uint64_t out[6])
{
    memcpy(out, slow_v, sizeof(slow_v));
}

/* around a shader compile (the pipeline's and, patched into panfrost_shader_get, the one at a draw); only the outer one counts */
unsigned long long n10_comp_begin(void)
{
    return comp_depth++ ? 0 : slow_ns();
}

void n10_comp_end(unsigned long long *from)
{
    comp_depth--;
    if (*from) {
        const uint64_t ns = slow_ns() - *from;

        slow_v[4]++;
        slow_v[5] += ns;
        if (n10_comp_listed < N10_COMP_LIST) {
            n10_comp_list[n10_comp_listed] = (struct n10_comp_rec){ n10_comp_tag, n10_comp_draw, (uint32_t)(ns / 1000u) };
            n10_comp_listed++;
        }
    }
}

#define SURF_FD     0x4e310000u     /* design 58.5: the "fd" of an imported surface, its id in the low half */
static uint32_t pending;            /* the handle + 1 of the import in progress; calls are serialized by the library's lock */
static int consumed;
int n10_drm_import_final;

static int err(int e)
{
    errno = e;
    return -1;
}

int n10_drm_open(void)
{
    if (n10k_open())
        return -1;
    return open("/dev/null", O_RDWR | O_CLOEXEC);       /* only a number to own and close */
}

/* Mesa's handle -> table index, or -1 */
static int idx(uint32_t handle)
{
    return handle >= 1 && handle <= N10_BOS && bos[handle - 1].live ? (int)handle - 1 : -1;
}

static int reg(uint32_t offset, uint64_t *v)
{
    uint64_t id = offset;

    return n10k_call(N10_SEL_PARAM, &id, 1, v, 1);
}

/* GET_PARAM from the GPU's own registers, which the kernel read at its self test */
static int get_param(struct drm_panfrost_get_param *g)
{
    static const struct { uint32_t param, offset; } map[] = {
#define R(n, o) { DRM_PANFROST_PARAM_##n, o }
        R(SHADER_PRESENT, 0x100), R(TILER_PRESENT, 0x110), R(L2_PRESENT, 0x120), R(STACK_PRESENT, 0xe00), R(AS_PRESENT, 0x18),
        R(JS_PRESENT, 0x1c), R(L2_FEATURES, 0x4), R(CORE_FEATURES, 0x8), R(TILER_FEATURES, 0xc), R(MEM_FEATURES, 0x10),
        R(MMU_FEATURES, 0x14), R(THREAD_FEATURES, 0xac), R(MAX_THREADS, 0xa0), R(THREAD_MAX_WORKGROUP_SZ, 0xa4),
        R(THREAD_MAX_BARRIER_SZ, 0xa8), R(THREAD_TLS_ALLOC, 0x310), R(COHERENCY_FEATURES, 0x300), R(TEXTURE_FEATURES0, 0xb0),
        R(TEXTURE_FEATURES1, 0xb4), R(TEXTURE_FEATURES2, 0xb8), R(TEXTURE_FEATURES3, 0xbc), R(JS_FEATURES0, 0xc0),
        R(JS_FEATURES1, 0xc4), R(JS_FEATURES2, 0xc8),
#undef R
    };
    uint64_t v = 0;

    if (g->param == DRM_PANFROST_PARAM_GPU_PROD_ID || g->param == DRM_PANFROST_PARAM_GPU_REVISION) {
        if (reg(0, &v))
            return err(EIO);
        g->value = g->param == DRM_PANFROST_PARAM_GPU_PROD_ID ? v >> 16 : v & 0xffff;
        return 0;
    }
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].param == g->param) {
            if (reg(map[i].offset, &v))
                return err(EIO);
            g->value = v;
            return 0;
        }
    if (g->param >= DRM_PANFROST_PARAM_JS_FEATURES3 && g->param <= DRM_PANFROST_PARAM_JS_FEATURES15)
        g->value = 0;
    else if (g->param == DRM_PANFROST_PARAM_NR_CORE_GROUPS)
        g->value = 1;
    else if (g->param == DRM_PANFROST_PARAM_AFBC_FEATURES)
        g->value = 0;
    else
        return err(EINVAL);
    return 0;
}

static int create_bo(struct drm_panfrost_create_bo *c)
{
    /* the heap flag has no meaning here: our buffers are backed in full */
    uint64_t in[3] = { c->size, c->flags & PANFROST_BO_NOEXEC ? N10_BO_NOEXEC : 0, 0 }, out[2] = { 0, 0 };

    const uint64_t t0 = slow_ns();
    int failed = !ready_take(c->size, (uint32_t)in[1], out) && (n10k_call(N10_SEL_BO_CREATE, in, 3, out, 2) || out[0] >= N10_BOS);

    if (!failed && c->size > n10_drm_big_size) {
        n10_drm_big_size = c->size;
        n10_drm_big_flags = (uint32_t)in[1];
    }

    if (failed && nqueued) {            /* v695: handles and bytes freed meanwhile come back */
        (void)n10_drm_drain();
        failed = n10k_call(N10_SEL_BO_CREATE, in, 3, out, 2) || out[0] >= N10_BOS;
    }

    slow_v[1] += slow_ns() - t0;
    if (failed) {
        uint64_t st[N10_STATS] = { 0 };

        (void)n10k_call(N10_SEL_STATS, NULL, 0, st, N10_STATS);
        /* v691 (gpu-port 105.1): after the first failure Mesa gives its kept buffers back and asks again; the second in a row counts */
        if (++failed_row >= 2u)
            n10_drm_nomem = 1;
        n10_drm_nomem_asked = c->size;
        n10_drm_nomem_live = st[N10_STAT_LIVE];
        n10_drm_nomem_parked = st[N10_STAT_PARKED];
        return err(ENOMEM);
    }
    failed_row = 0;
    n10_drm_creates++;
    slow_v[2]++;
    slow_v[3] += c->size;
    bos[out[0]].va = out[1];
    bos[out[0]].bytes = c->size;
    bos[out[0]].map = NULL;
    bos[out[0]].surface = 0;
    bos[out[0]].live = 1;
    c->handle = (uint32_t)out[0] + 1;
    c->offset = out[1];
    return 0;
}

/* waits for the oldest n queued jobs in submit order; with none left it gives back the handles freed meanwhile; 0 = all were waited for */
static int wait_oldest(uint32_t n)
{
    int lost = 0;
    const uint64_t w0 = n ? slow_ns() : 0;

    for (uint32_t i = 0; i < n; i++) {
        uint64_t wait[2] = { queued[i], WAIT_MS }, r[4] = { N10_ST_PENDING, 0, 0, 0 };
        const uint64_t t0 = slow_ns();
        const int failed = n10k_call(N10_SEL_WAIT, wait, 2, r, 4);
        const uint32_t st = failed ? N10_ST_TIMEOUT : (uint32_t)r[0];

        slow_v[0] += slow_ns() - t0;
        lost |= failed;
        if (st != N10_ST_DONE) {
            bad_st[nbad % BAD_MAX] = st;
            bad_job[nbad++ % BAD_MAX] = done + i + 1;
        }
        if (st == N10_ST_DONE)
            n10_drm_hw_us += (uint32_t)r[2];
        else if (!n10_drm_queue_bad)
            n10_drm_queue_bad = st;
        n10_drm_last_status = n10_drm_queue_bad ? n10_drm_queue_bad : st;   /* a later good job does not clear it */
    }
    if (n) {
        n10_drm_pw_ns[n10_drm_place] += slow_ns() - w0;
        n10_drm_pw_n[n10_drm_place]++;
    }
    done += n;
    nqueued -= n;
    memmove(queued, queued + n, nqueued * sizeof(queued[0]));
    if (nqueued)
        return lost ? -1 : 0;       /* the kernel refuses BO_FREE while a job is unfinished */
    for (uint32_t i = 0; i < ndead; i++) {
        uint64_t in = dead[i];

        (void)n10k_call(N10_SEL_BO_FREE, &in, 1, NULL, 0);
    }
    ndead = 0;
    return lost ? -1 : 0;
}

void n10_drm_wait_maps(const void *a, const void *b)
{
    uint64_t need = done;

    for (uint32_t i = 0; i < N10_BOS; i++) {
        const uint8_t *m = bos[i].map;

        if (bos[i].live && m && (((const uint8_t *)a >= m && (const uint8_t *)a < m + bos[i].bytes) ||
                                 ((const uint8_t *)b >= m && (const uint8_t *)b < m + bos[i].bytes)) && last[i] > need)
            need = last[i];
    }
    if (need > done) {
        n10_drm_place = N10_PW_BLIT;
        (void)wait_oldest((uint32_t)(need - done));
        n10_drm_place = N10_PW_OTHER;
    }
}

int n10_drm_drain(void)
{
    return wait_oldest(nqueued);
}

/* v702: the count of jobs submitted so far; wait_to takes two of these as the bounds of one frame */
uint64_t n10_drm_mark(void)
{
    return done + nqueued;
}

/* v702: waits for the jobs up to mark; -1 = one of the jobs after from and up to mark failed (its status is taken with it) */
int n10_drm_wait_to(uint64_t from, uint64_t mark)
{
    if (mark > done)
        (void)wait_oldest(mark - done < nqueued ? (uint32_t)(mark - done) : nqueued);
    int bad = 0;

    for (uint32_t i = 0; i < BAD_MAX; i++)
        bad |= bad_job[i] > from && bad_job[i] <= mark;
    if (bad)
        n10_drm_queue_bad = 0;
    return bad ? -1 : 0;
}

/* v708 (gpu-port 185.1): the status of the first waited job after "from" that failed, 0 = none; a command buffer's failures stay its own, also
 * when another buffer's end took the queue's status */
uint32_t n10_drm_bad_after(uint64_t from)
{
    uint64_t first = 0;
    uint32_t st = 0;

    for (uint32_t i = 0; i < BAD_MAX; i++)
        if (bad_job[i] > from && (!first || bad_job[i] < first)) {
            first = bad_job[i];
            st = bad_st[i];
        }
    return st;
}

/* the first bad status of the jobs drained since the last call, 0 = none */
uint32_t n10_drm_take(void)
{
    const uint32_t bad = n10_drm_queue_bad;

    n10_drm_queue_bad = 0;
    return bad;
}

uint32_t n10_drm_queued(void)
{
    return nqueued;
}

static int queue_on(void)
{
    const char *e = getenv("N10_QUEUE_JOBS");

    return !e || strcmp(e, "0");
}

static int submit(const struct drm_panfrost_submit *s)
{
    uint64_t in[2] = { s->jc, s->requirements & PANFROST_JD_REQ_FS ? 0 : 1 }, id = 0;

    if (n10_drm_nomem)
        return err(ENOMEM);
    if (n10_drm_break_next && (s->requirements & PANFROST_JD_REQ_FS)) {
        n10_drm_break_next = 0;             /* v680 (C12): a wanted fault */
        in[0] = 0xF0000000ull;
    }
    if (nqueued == N10_QUEUE) {
        const uint64_t t0 = slow_ns();

        const uint32_t was = n10_drm_place;

        n10_drm_place = N10_PW_FULL;
        (void)wait_oldest(1);
        n10_drm_place = was;
        n10_drm_qf_n++;
        n10_drm_qf_ns += slow_ns() - t0;
    }
    if (n10k_call(N10_SEL_SUBMIT, in, 2, &id, 1))
        return err(EIO);
    n10_drm_jobs++;
    last_job = id;
    queued[nqueued++] = id;
    const uint32_t *handles = (const uint32_t *)(uintptr_t)s->bo_handles;
    if (!handles || !s->bo_handle_count)
        for (uint32_t i = 0; i < N10_BOS; i++)
            last[i] = done + nqueued;
    for (uint32_t i = 0; handles && i < s->bo_handle_count; i++)
        if (handles[i] >= 1 && handles[i] <= N10_BOS)
            last[handles[i] - 1] = done + nqueued;
    if (queue_on())
        return 0;
    return n10_drm_drain() || n10_drm_take() ? err(EIO) : 0;
}

/* this connection's N10_SEL_STATS */
int n10_drm_kstats(uint64_t *s)
{
    return n10k_call(N10_SEL_STATS, NULL, 0, s, N10_STATS);
}

uint32_t n10_drm_live(void)
{
    uint32_t n = 0;

    for (unsigned i = 0; i < N10_BOS; i++)
        n += bos[i].live != 0;
    return n;
}

uint64_t n10_drm_bytes(void)
{
    uint64_t n = ready_bytes();

    for (unsigned i = 0; i < N10_BOS; i++)
        n += bos[i].live && !bos[i].surface ? bos[i].bytes : 0;     /* v688 (design 93.1): surfaces have their own kernel limit */
    return n;
}

int drmCloseBufferHandle(int fd, uint32_t handle)
{
    int i = idx(handle);
    uint64_t in = (uint64_t)i;

    (void)fd;
    if (i < 0)
        return err(EINVAL);
    const uint64_t t0 = slow_ns();
    if (bos[i].map)
        n10k_unmap((uint32_t)i, bos[i].map);
    if (pending == handle)
        pending = 0;
    bos[i].map = NULL;
    bos[i].live = 0;        /* before the kernel call: after it the handle may be given out again */
    if (nqueued) {          /* v695 (119.3): freed after the drain; the slot stays taken */
        dead[ndead++] = (uint32_t)i;
        if (ndead == DEAD_MAX)
            (void)n10_drm_drain();
        n10_drm_free_ns += slow_ns() - t0;
        return 0;
    }
    const int failed = n10k_call(N10_SEL_BO_FREE, &in, 1, NULL, 0) != 0;
    n10_drm_free_ns += slow_ns() - t0;
    return failed ? err(EIO) : 0;
}

void n10_drm_ready_drop(uint32_t id)
{
    uint64_t h = N10_BOS;

    pthread_mutex_lock(&ready_lk);
    for (unsigned i = 0; id && i < READY_MAX; i++)
        if (ready[i].id == id) {
            h = ready[i].handle;
            ready[i].id = 0;
        }
    pthread_mutex_unlock(&ready_lk);
    if (h >= N10_BOS)
        return;
    if (nqueued) {                              /* as drmCloseBufferHandle: the kernel refuses BO_FREE while a job is queued */
        dead[ndead++] = (uint32_t)h;
        if (ndead == DEAD_MAX)
            (void)n10_drm_drain();
        return;
    }
    (void)n10k_call(N10_SEL_BO_FREE, &h, 1, NULL, 0);
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    int i;

    switch (request) {
    case DRM_IOCTL_PANFROST_GET_PARAM:
        return get_param(arg);
    case DRM_IOCTL_PANFROST_CREATE_BO:
        return create_bo(arg);
    case DRM_IOCTL_PANFROST_SUBMIT:
        return submit(arg);
    case DRM_IOCTL_PANFROST_MMAP_BO: {
        struct drm_panfrost_mmap_bo *m = arg;

        if (idx(m->handle) < 0)
            return err(EINVAL);
        m->offset = (uint64_t)m->handle << 32;          /* not a file offset: n10_drm_mmap reads the handle back */
        return 0;
    }
    case DRM_IOCTL_PANFROST_GET_BO_OFFSET: {
        struct drm_panfrost_get_bo_offset *g = arg;

        if ((i = idx(g->handle)) < 0)
            return err(EINVAL);
        g->offset = bos[i].va;
        return 0;
    }
    case DRM_IOCTL_PANFROST_WAIT_BO: {
        const struct drm_panfrost_wait_bo *w = arg;

        if ((i = idx(w->handle)) < 0)
            return err(EINVAL);
        if (last[i] <= done)
            return 0;
        if (!w->timeout_ns)                             /* v695: Mesa's cache asks before it reuses a buffer */
            return err(ETIMEDOUT);
        const uint32_t was = n10_drm_place;

        if (was == N10_PW_OTHER)
            n10_drm_place = N10_PW_MAP;         /* v728: Mesa maps a busy buffer */
        const int failed = wait_oldest((uint32_t)(last[i] - done));

        n10_drm_place = was;
        return failed ? err(EIO) : 0;
    }
    case DRM_IOCTL_PANFROST_MADVISE: {
        struct drm_panfrost_madvise *m = arg;

        if (idx(m->handle) < 0)
            return err(EINVAL);
        m->retained = 1;                                /* buffers are never purged */
        return 0;
    }
    case DRM_IOCTL_GEM_CLOSE:
        return drmCloseBufferHandle(fd, ((struct drm_gem_close *)arg)->handle);
    default:
        return err(ENOSYS);
    }
}

void *n10_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, uint64_t offset)
{
    int i = idx((uint32_t)(offset >> 32));

    (void)addr;
    (void)prot;
    (void)flags;
    (void)fd;
    /* Mesa maps whole buffers, once */
    /* v679: a surface is reached through IOSurface only */
    if (i < 0 || (uint32_t)offset || length > bos[i].bytes || bos[i].map || bos[i].surface) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    const uint64_t t0 = slow_ns();
    bos[i].map = n10k_map((uint32_t)i, bos[i].bytes);
    const uint64_t took = slow_ns() - t0;
    n10_drm_map_ns += took;
    n10_drm_map_max_ns = took > n10_drm_map_max_ns ? took : n10_drm_map_max_ns;
    n10_drm_maps++;
    n10_drm_map_kb += bos[i].bytes / 1024u;
    if (!bos[i].map) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return bos[i].map;
}

int n10_drm_unmap(void *addr, size_t length)
{
    (void)length;
    for (uint32_t i = 0; i < N10_BOS; i++)
        if (bos[i].live && bos[i].map == addr && addr) {
            const uint64_t t0 = slow_ns();
            n10k_unmap(i, addr);
            n10_drm_free_ns += slow_ns() - t0;
            bos[i].map = NULL;
            return 0;
        }
    return err(EINVAL);
}

drmVersionPtr drmGetVersion(int fd)
{
    static char name[] = "panfrost";
    drmVersionPtr v = calloc(1, sizeof(*v));

    (void)fd;
    if (v) {
        v->version_major = 1;
        v->version_minor = 1;           /* from 1.3 on Mesa asks for a timestamp frequency */
        v->name = name;
        v->name_len = 8;
    }
    return v;
}

void drmFreeVersion(drmVersionPtr v)
{
    free(v);
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    (void)fd;
    (void)handle;
    (void)flags;
    (void)prime_fd;
    return err(ENOSYS);                 /* until surfaces (U5) */
}

/* is prime_fd the private number of the surface being imported? */
static int importing(int prime_fd)
{
    return pending && ((uint32_t)prime_fd & 0xffff0000u) == SURF_FD && bos[pending - 1].surface == ((uint32_t)prime_fd & 0xffffu);
}

/* v679 (design 58.5): Mesa asks this (twice) for the fd it was given; only the private pattern of the pending import is known */
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    (void)fd;
    if (!importing(prime_fd))
        return err(ENOSYS);
    *handle = pending;
    consumed = 1;
    return 0;
}

/* pan_kmod asks the size of an imported buffer with lseek (build.sh sends that one call here) */
long long n10_drm_lseek(int fd, long long offset, int whence)
{
    return importing(fd) ? (long long)bos[pending - 1].bytes : (long long)lseek(fd, offset, whence);
}

/*
 * The kernel maps the IOSurface's memory for the GPU; 0 = done: *handle is Mesa's, *bpr the surface's bytes per row, *fd the number to give
 * Mesa. Until n10_drm_import_end the handle is the caller's.
 */
int n10_drm_import(uint32_t surface, uint32_t *handle, uint32_t *bpr, uint64_t *bytes, int *fd)
{
    uint64_t in[2] = { surface, 0 }, out[4] = { 0, 0, 0, 0 };

    const int failed = !surface || surface > 0xffffu ? -1 : n10k_call(N10_SEL_SURF_IMPORT, in, 2, out, 4);

    n10_drm_import_final = failed == -2;
    if (failed || out[0] >= N10_BOS)
        return err(EINVAL);
    bos[out[0]].va = out[1];
    bos[out[0]].bytes = out[3];
    bos[out[0]].map = NULL;
    bos[out[0]].surface = surface;
    bos[out[0]].live = 1;
    pending = (uint32_t)out[0] + 1;
    consumed = 0;
    *handle = pending;
    *bpr = (uint32_t)out[2];
    *bytes = out[3];
    *fd = (int)(SURF_FD | surface);
    return 0;
}

/* v699: no selector: the kernel made the buffer. It counts as a surface, so it is never mapped here */
int n10_drm_adopt(uint32_t h, uint64_t va, uint64_t bytes, uint32_t *handle, int *fd)
{
    if (h >= N10_BOS || bos[h].live)
        return err(EINVAL);
    bos[h].va = va;
    bos[h].bytes = bytes;
    bos[h].map = NULL;
    bos[h].surface = 0xff00u | h;
    bos[h].live = 1;
    pending = h + 1;
    consumed = 0;
    *handle = pending;
    *fd = (int)(SURF_FD | (0xff00u | h));
    return 0;
}

uint32_t n10_drm_surface_id(uint32_t handle)
{
    const int i = idx(handle);

    return i < 0 ? 0 : bos[i].surface;
}

uint64_t n10_drm_last_job(void)
{
    return last_job;
}

/* a handle Mesa never took is closed here */
void n10_drm_import_end(uint32_t handle)
{
    const int unused = pending == handle && !consumed;

    pending = 0;
    if (unused)
        (void)drmCloseBufferHandle(-1, handle);
}

uint64_t n10_drm_done(void)
{
    return done;
}

uint64_t n10_drm_surf_bytes(uint32_t handle)
{
    const int i = idx(handle);

    return i < 0 || !bos[i].surface ? 0 : bos[i].bytes;
}

/* v695 (119.3): a queued job may still use this surface, under this handle or another one (a closed one's entry stays until its slot is
 * used again). v739: the jobs are waited for in the order of their submit, up to the last that uses it */
void n10_drm_surf_wait(uint32_t handle, int all)
{
    const int i = idx(handle);
    uint64_t need = done;

    for (uint32_t j = 0; i >= 0 && bos[i].surface && nqueued && j < N10_BOS; j++)
        if (last[j] > need && bos[j].surface == bos[i].surface)
            need = last[j];
    if (need == done)
        return;
    if (all || need - done > nqueued)
        (void)n10_drm_drain();
    else
        (void)wait_oldest((uint32_t)(need - done));
}

/* dir: N10_SURF_BEFORE_GPU or N10_SURF_AFTER_GPU, with N10_SURF_CLEANED or not */
int n10_drm_surf_sync(uint32_t handle, uint32_t dir)
{
    const int i = idx(handle);
    uint64_t in[2] = { (uint64_t)i, dir };

    n10_drm_surf_wait(handle, 0);
    return i < 0 || !bos[i].surface || n10k_call(N10_SEL_SURF_SYNC, in, 2, NULL, 0) ? err(EIO) : 0;
}

/* syncobjs: signalled by the drain in their wait */
static uint32_t next_syncobj;

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
    (void)fd;
    (void)flags;
    *handle = ++next_syncobj;
    return 0;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
    (void)obj_fd;
    return drmSyncobjCreate(fd, 0, handle);
}

static int export_fd(int fd, int *out)
{
    *out = dup(fd);
    return *out < 0 ? -1 : 0;
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
    (void)handle;
    return export_fd(fd, obj_fd);
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
    (void)handle;
    return export_fd(fd, sync_file_fd);
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
    (void)fd;
    (void)handle;
    (void)sync_file_fd;
    return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
    (void)fd;
    (void)handle;
    return 0;
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
    (void)fd;
    (void)handles;
    (void)num_handles;
    (void)timeout_nsec;
    (void)flags;
    if (first_signaled)
        *first_signaled = 0;
    if (!n10_drm_flush_only)
        (void)n10_drm_drain();
    return 0;
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                           uint32_t *first_signaled)
{
    (void)points;
    return drmSyncobjWait(fd, handles, num_handles, timeout_nsec, flags, first_signaled);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
    (void)fd;
    (void)handles;
    (void)handle_count;
    return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
    return drmSyncobjReset(fd, handles, handle_count);
}

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point, uint32_t flags)
{
    (void)fd;
    (void)dst_handle;
    (void)dst_point;
    (void)src_handle;
    (void)src_point;
    (void)flags;
    return 0;
}

/* Mesa builds renderonly.c (display-only devices) only with a real libdrm, but pan_resource.c refers to two of its
 * functions. Our screen is created without a renderonly device, so neither is ever called. */
struct renderonly_scanout *renderonly_create_gpu_import_for_resource(void *resource, void *ro, void *handle);
void renderonly_scanout_destroy(void *scanout, void *ro);

struct renderonly_scanout *renderonly_create_gpu_import_for_resource(void *resource, void *ro, void *handle)
{
    (void)resource;
    (void)ro;
    (void)handle;
    return NULL;
}

void renderonly_scanout_destroy(void *scanout, void *ro)
{
    (void)scanout;
    (void)ro;
}
