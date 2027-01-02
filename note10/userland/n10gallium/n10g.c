/* v676 / v678 (GPU design 50, 54): n10mesa.dylib's interface for the device (n10g.h): part B (n10gallium_draw.c's scenes) and the
 * persistent buffers, textures, samplers, pipelines and passes that N10Metal uses. Built with -DN10_DEVICE; with -DN10_HOSTSW too, the
 * host check n10r3b.c runs the same code over softpipe (or panfrost on the no-op shim with N10_R3B=drm). */
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#include <dispatch/dispatch.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "n10g.h"

static n10g_say_fn sayer;

static void die(int line)
{
    char text[64];

    snprintf(text, sizeof(text), "N678G die line=%d", line);
    if (sayer)
        sayer(text);
    else
        fprintf(stderr, "%s\n", text);     /* v679: descriptor 2 reaches the ring in every child */
    _exit(80);
}
#define CHECK(x) do { if (!(x)) die(__LINE__); } while (0)

#include "n10gallium_draw.c"
#include "n10_gpu_abi.h"
#include "n10air.h"
#include "n10drm.h"             /* the libdrm stand-in (n10drm.c); over real libdrm the host check defines what is used */
#include "util/format/u_format.h"
#include "compiler/nir/nir_serialize.h"
#include "util/u_gen_mipmap.h"
#include "util/blob.h"
#ifndef N10_HOSTSW
#include "n10k.h"
#include "frontend/winsys_handle.h"
#include "drm-uapi/drm_fourcc.h"
#endif
#ifdef N10_HOSTSW
#include "gallium/drivers/softpipe/sp_public.h"
#include "gallium/winsys/sw/null/null_sw_winsys.h"
#endif


static struct pipe_screen *gpu;
static uint64_t pass_ns, sync_ns;       /* v680: time in passes (without the cache work) and in the surfaces' cache work */
static void flush_later(void);         /* v692 (109.3) */
struct texture;
static void drop_later(struct texture *t);   /* v703 (160.1) */
static int reserve_left(uint64_t need);        /* v692 (109.1) */
/* v689 (gpu-port 97.1), the calling thread's own: lock wait ns, then what n10_drm_slow counts during its calls */
static __thread uint64_t mine[7];
/* v738 (gpu-port 278.5 items 7-9): the calls by kind. Per thread: the CPU time of the worker for its own calls, its time in calls by kind */
enum { KD_BUFFER, KD_TEXTURE, KD_WRITE, KD_READ, KD_RELEASE, KD_PIPELINE, KD_PASS, KD_OTHER, KD_N };
static __thread uint64_t own_wcpu;
static uint64_t kind_ns[KD_N];                      /* v739 (279.8 item 6): of all threads; atomic adds */
#define KIND_ADD(k, ns) ((void)__atomic_add_fetch(&kind_ns[k], (ns), __ATOMIC_RELAXED))
static __thread unsigned copy_kind = KD_WRITE;     /* of the copy calls in progress */
#ifndef N10_HOSTSW
static unsigned kind_of(void *(*fn)(void *));
static int part_of(void *(*fn)(void *), const void *arg);
/* per window, who held the library's lock and for how long */
static struct { pthread_mutex_t lk; uint64_t ns[KD_N], longest; uint32_t n[KD_N], kind; } hold = { .lk = PTHREAD_MUTEX_INITIALIZER };
static uint32_t window_now(int *lockfree);
static int lockfree_on(void);
static int fast3_on(void);                          /* v739 (279.8 item 5): "gpu fast3": the texture cache and the surface sync */
/* v739 (item 7), per window: small textures from the cache and new, and the surface syncs */
static struct { uint64_t hit_n, hit_ns, miss_n, miss_ns, sync_n, wait_ns, clean_ns, big_n, big_miss, c4_n, imp_n, imp_again; } st3;
/* v740 (280.6 item 4): the holds of "other" (leave, finish, rest) and of texture (surface import, view, full-screen, rest) */
static struct { uint64_t ns[7]; uint32_t n[7]; } part;
#define ST3(f, v) ((void)__atomic_add_fetch(&st3.f, (v), __ATOMIC_RELAXED))
static void tc_flush(void);
#endif
#ifndef N10_HOSTSW
static uint64_t now_ns(void);
#endif
static int test_fault;                  /* v680 (C12, host test): the next pass gets a wanted fault */
/* v691 (gpu-port 105.6): totals since the process started, in the order of n10g.h; times in ns */
static uint64_t counted[N10G_COUNTS];
#ifdef N10_HOSTSW
#define T_NS() ((uint64_t)0)
#else
#define T_NS() now_ns()
#endif
static struct pipe_context *gctx;
static int failed_before;

static void note(const char *text)
{
    if (sayer)
        sayer(text);
    else
        fprintf(stderr, "%s\n", text);
}

#ifndef N10_HOSTSW
/* GPU design 58.2 (v692: 109.1): before a pass the stand-in must have 16 free handles and 256 KiB, else the pass fails before the first Mesa call */
static int no_room(void)
{
    static int said;
    char text[96];
    uint32_t live = n10_drm_live();

#ifndef N10_HOSTSW
    /* v691 (105.1): the buffers Mesa keeps count too; they are given back before a pass is refused */
    if (!n10_drm_nomem && !failed_before && (live + 16u > N10_BOS || n10_drm_bytes() + (256u << 10) > N10_CLIENT_MAX)) {
        (void)n10_drm_drain();          /* v695: a free is deferred while a job is queued */
        tc_flush();                     /* v739 */
        n10_bo_evict_all();
        live = n10_drm_live();
    }
#endif
    if (!n10_drm_nomem && !failed_before && live + 16u <= N10_BOS && n10_drm_bytes() + (256u << 10) <= N10_CLIENT_MAX)
        return 0;
    if (!said++) {
        snprintf(text, sizeof(text), "N679G pass refused: %s live=%u asked=%llu kernel live=%llu parked=%llu",
                 failed_before ? "the GPU failed earlier" : n10_drm_nomem ? "no memory" : "no room", live,
                 (unsigned long long)n10_drm_nomem_asked, (unsigned long long)n10_drm_nomem_live,
                 (unsigned long long)n10_drm_nomem_parked);
        note(text);
    }
    return 1;
}
#endif
#ifdef N10_HOSTSW
static int software;                /* softpipe, not panfrost */
#endif

/* v685 (83.4 item 4): the step of up() that failed, once */
static int up_failed(const char *step)
{
    static int said;
    char text[48];

    if (!said++) {
        snprintf(text, sizeof(text), "N681B up step=%s", step);
        note(text);
    }
    return -1;
}

static int up(void)
{
    static const driOptionDescription options[] = {
#include "gallium/drivers/panfrost/driinfo_panfrost.h"
    };
    static driOptionCache info, cache;

    if (gpu)
        return gctx ? 0 : up_failed("context");     /* v680: one screen; a lost context that could not be made again stays lost */
#ifdef N10_HOSTSW
    const char *host = getenv("N10_R3B");
    if (!host || strcmp(host, "drm")) {
        glsl_type_singleton_init_or_ref();
        gpu = softpipe_create_screen(null_sw_create());
        gctx = gpu ? gpu->context_create(gpu, NULL, 0) : NULL;
        software = 1;
        return gctx ? 0 : -1;
    }
    const int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
#else
    const int fd = n10_drm_open();
#endif
    if (fd < 0)
        return up_failed("open");
    /* v691 (gpu-port 105.1): Mesa keeps the pool buffers (n10bocache.py); N10_BOCACHE=0 turns that off, to be measured both ways */
    const char *bocache = getenv("N10_BOCACHE");
    setenv("PAN_MESA_DEBUG", bocache && !strcmp(bocache, "0") ? "linear,noafbc,nocrc,nocache" : "linear,noafbc,nocrc", 1);
    glsl_type_singleton_init_or_ref();
    driParseOptionInfo(&info, options, ARRAY_SIZE(options));
    const struct pipe_screen_config config = { .options = &cache, .options_info = &info };
    gpu = panfrost_create_screen(fd, &config, NULL);
    if (!gpu)
        return up_failed("screen");
    gctx = gpu->context_create(gpu, NULL, 0);
    return gctx ? 0 : up_failed("context");
}

/* ---- every call on the one 8 MiB thread of the library, one at a time (v691, gpu-port 105.3: made once, not per call) ---- */

static struct { pthread_mutex_t lock; pthread_cond_t go, done; void *(*fn)(void *); void *arg; uint64_t start, end, cpu; int up; } work = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, 0, 0, 0 };

static void *worker(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&work.lock);
    for (;;) {
        while (!work.fn)
            pthread_cond_wait(&work.go, &work.lock);
        void *(*fn)(void *) = work.fn;
        void *arg = work.arg;
        pthread_mutex_unlock(&work.lock);
        work.start = T_NS();
#ifndef N10_HOSTSW
        const uint64_t cpu0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
#endif
        fn(arg);
#ifndef N10_HOSTSW
        work.cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - cpu0;
        counted[N10G_NS_WCPU] += work.cpu;                   /* v725 (254 item 3) */
#endif
        work.end = T_NS();
        pthread_mutex_lock(&work.lock);
        work.fn = NULL;
        pthread_cond_signal(&work.done);
    }
    return NULL;
}

static int worker_up(void)
{
    pthread_attr_t attr;
    pthread_t t;

    if (!work.up && !pthread_attr_init(&attr)) {
#ifndef N10_HOSTSW
        /* the thread lives on: not the class of whoever called first */
        (void)pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        work.up = !pthread_attr_setstacksize(&attr, 8u << 20) && !pthread_create(&t, &attr, worker, NULL);
        if (work.up)
            pthread_detach(t);
        pthread_attr_destroy(&attr);
    }
    return work.up;
}

#ifndef N10_HOSTSW
/*
 * v738 (gpu-port 278.5 item 3): with "gpu lockfree on" a call first takes its turn in a first-in first-out mutex, so a row of short calls
 * cannot take the library's lock again and again ahead of a thread that waits. The library's lock alone excludes, so the switch can change
 * at any time.
 */
#ifndef PTHREAD_MUTEX_POLICY_FAIRSHARE_NP
#define PTHREAD_MUTEX_POLICY_FAIRSHARE_NP 1
int pthread_mutexattr_setpolicy_np(pthread_mutexattr_t *, int);
#endif
static pthread_mutex_t turn;
static int turn_made;

static void turn_make(void)
{
    pthread_mutexattr_t a;

    if (pthread_mutexattr_init(&a))
        return;
    turn_made = !pthread_mutexattr_setpolicy_np(&a, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP) && !pthread_mutex_init(&turn, &a);
    pthread_mutexattr_destroy(&a);
}
#endif

static int on_thread(void *(*fn)(void *), void *arg)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    int r = -1;

#ifndef N10_HOSTSW
    const uint64_t w0 = now_ns();
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    const unsigned kind = kind_of(fn);

    (void)pthread_once(&once, turn_make);
    const int fair = turn_made && lockfree_on();

    if (fair)
        pthread_mutex_lock(&turn);
#endif

    pthread_mutex_lock(&lock);
#ifndef N10_HOSTSW
    const uint64_t got = now_ns();

    mine[0] += got - w0;
    uint64_t before[6], after[6];

    n10_drm_slow(before);
#endif
    if (worker_up()) {
        const uint64_t t0 = T_NS();

        pthread_mutex_lock(&work.lock);
        work.fn = fn;
        work.arg = arg;
        pthread_cond_signal(&work.go);
        while (work.fn)
            pthread_cond_wait(&work.done, &work.lock);
        pthread_mutex_unlock(&work.lock);
        counted[N10G_NS_THREAD] += work.start - t0 + (T_NS() - work.end);
        own_wcpu += work.cpu;
        r = 0;
    }
#ifndef N10_HOSTSW
    n10_drm_slow(after);
    for (unsigned i = 0; i < 6u; i++)
        mine[i + 1u] += after[i] - before[i];
    const uint64_t let = now_ns();
#endif
    pthread_mutex_unlock(&lock);
#ifndef N10_HOSTSW
    if (fair)
        pthread_mutex_unlock(&turn);
    KIND_ADD(kind, let - w0);
    const int p = part_of(fn, arg);         /* v740: the part of "other" or of texture */

    pthread_mutex_lock(&hold.lk);
    if (p >= 0) {
        part.n[p]++;
        part.ns[p] += let - got;
    }
    hold.n[kind]++;
    hold.ns[kind] += let - got;
    if (let - got > hold.longest) {
        hold.longest = let - got;
        hold.kind = kind;
    }
    pthread_mutex_unlock(&hold.lk);
#endif
    return r;
}

/* ---- part B ---- */

struct probe_call { n10g_say_fn say; int part, result; };

static int probe_scene(struct probe_call *c, enum scene scene, unsigned frames, uint32_t (*pixels)[SIZE * SIZE])
{
    char line[112];
    const uint32_t before = n10_drm_jobs, live = n10_drm_live();
    unsigned right = 0, first = 0;

    snprintf(line, sizeof(line), "N678G2 %s start", names[scene]);
    c->say(line);
    n10_drm_last_status = N10_ST_DONE;
    draw(gctx, scene, frames, pixels);
    for (unsigned f = 0; f < frames; f++) {
        const unsigned bad = scene < REF_SCENES ? wrong(reference(names[scene]), pixels[f]) : wrong_extra(scene, pixels[f]);
        right += bad == 0;
        if (!f)
            first = bad;
    }
    snprintf(line, sizeof(line), "N678G2 %s st=%u jobs=%u ok=%u/%u px=%u/%u bo=%u->%u", names[scene], n10_drm_last_status,
             n10_drm_jobs - before, right, frames, SIZE * SIZE - first, SIZE * SIZE, live, n10_drm_live());
    c->say(line);
    failed_before = n10_drm_last_status != N10_ST_DONE;
#ifndef N10_HOSTSW
    (void)n10_drm_take();
#endif
    /* + 1: the context's shader pool may start a new slab */
    return right != frames || failed_before || n10_drm_live() > live + 1;
}

static void *probe_run(void *arg)
{
    struct probe_call *c = arg;
    static uint32_t pixels[REPEATS][SIZE * SIZE];
    char line[48];
    int fails = 0;

    sayer = c->say;
    if (up()) {
        c->say("N678G2 open fail");
        return NULL;
    }
    if (c->part >= 0 && c->part < SCENES) {
        fails = probe_scene(c, c->part, 1, pixels);
    } else if (c->part == SCENES) {
        /* the context's own buffers are made by the first frame */
        fails = probe_scene(c, S_TRI, 1, pixels);
        if (!failed_before)
            fails += probe_scene(c, S_TRI, REPEATS, pixels);
        if (!failed_before)
            fails += probe_scene(c, S_TEX, REPEATS, pixels);
    } else {
        return NULL;
    }
    snprintf(line, sizeof(line), "N678G2 part %d fail=%d", c->part, fails);
    c->say(line);
    c->result = fails;
    return NULL;
}

__attribute__((visibility("default"))) int n10g_probe(int part, n10g_say_fn say)
{
    struct probe_call c = { say, part, -1 };

    return on_thread(probe_run, &c) ? -1 : c.result;
}

/* ---- the persistent objects ---- */

enum { K_BUFFER = 0x4e31, K_TEXTURE, K_SAMPLER, K_PIPELINE };

/* v680 (design 62.2): every object starts with this, so the states of a lost context can be dropped */
struct head { uint32_t kind; struct head *next, *prev; };
static struct head objects = { 0, &objects, &objects };

static void listed(void *o)
{
    struct head *h = o;

    h->next = objects.next;
    h->prev = &objects;
    objects.next->prev = h;
    objects.next = h;
}

static void unlisted(void *o)
{
    struct head *h = o;

    h->prev->next = h->next;
    h->next->prev = h->prev;
}

struct buffer { uint32_t kind; struct head *next, *prev; struct pipe_resource *r; struct pipe_transfer *t; uint8_t *map; size_t bytes; };
struct texture {
    uint32_t kind; struct head *next, *prev;
    uint32_t width, height, bpp;
    uint32_t surface;                   /* v679: the stand-in's handle of an imported IOSurface, else 0 */
    uint32_t format;                    /* v682: MTLPixelFormat */
    uint32_t levels;                    /* v685: mip levels of the resource */
    uint32_t depth;                     /* v689 (gpu-port 97.3): a 3D texture's depth, else 0 */
    uint32_t synced, seeded, seed;      /* v692: drawn into by us and synced since, with the surface's seed of that draw */
    uint32_t drawn, mine, cleaned;      /* v693 (114.3): LIVE period of our last draw, the same once synced, command buffer of the last clean */
    uint32_t used, copying;             /* v738: a pass, blit or view has had it; copies that run outside the lock */
    uint32_t viewed, keep;              /* v739: a view shares the resource; its bytes if it may be kept on release, else 0 */
    void *cpu;                          /* v739: a surface's memory in this process, if the library may clean it */
    uint32_t dirty;                     /* v740: kept memory of an earlier texture: cleared before any use but a pass's own clear */
    struct pipe_resource *r;
    struct pipe_sampler_view *view;
};
struct sampler { uint32_t kind; struct head *next, *prev; void *cso; struct n10g_sampler_desc desc; };
struct pipeline {
    uint32_t kind; struct head *next, *prev;
    void *vs, *fs, *blend, *ve;
    uint32_t hash[2];                   /* v735: of each stage's serialized shader */
    /* v680: what makes the four states and the constant samplers again in a new context */
    void *ir[2];                        /* the serialized NIR of both stages */
    size_t ir_len[2];
    const struct nir_shader_compiler_options *options[2];
    struct pipe_vertex_element elements[N10G_SLOTS];
    struct pipe_blend_state blend_desc;
    uint32_t formats[N10G_TARGETS];     /* v682: MTLPixelFormat per colour attachment, 0 = none */
    struct n10g_sampler_desc constant_desc[2][N10G_SLOTS];
    uint32_t constants[2];
    uint32_t ubos[2], textures[2];      /* per stage: the buffers read as constants; texture and sampler slots */
    uint32_t need[2][N10G_SLOTS];       /* v691 (105.2): the bytes of each that the shader can read, 0 = a computed offset */
    uint32_t three[2];                  /* v689: the units sampled as 3D */
    void *constant[2][N10G_SLOTS];      /* v679: the shader's constant samplers by unit */
    uint8_t constant_texture[2][N10G_SLOTS];
    uint32_t nvb, vb_metal[N10G_SLOTS]; /* vertex buffer slot -> Metal buffer index */
    uint32_t nattr;
    struct { uint32_t slot, offset, stride, size, step, rate; } attr[N10G_SLOTS];
};

static enum pipe_format format_of(uint32_t mtl, uint32_t *bpp)
{
    static const struct { uint32_t mtl; enum pipe_format pipe; uint32_t bpp; } t[] = {
        { 70, PIPE_FORMAT_R8G8B8A8_UNORM, 4 }, { 80, PIPE_FORMAT_B8G8R8A8_UNORM, 4 }, { 81, PIPE_FORMAT_B8G8R8A8_SRGB, 4 },
        { 115, PIPE_FORMAT_R16G16B16A16_FLOAT, 8 }, { 10, PIPE_FORMAT_R8_UNORM, 1 }, { 30, PIPE_FORMAT_R8G8_UNORM, 2 },
        { 55, PIPE_FORMAT_R32_FLOAT, 4 },       /* v682 (71.2 item 4): our own textures only */
        { 1, PIPE_FORMAT_A8_UNORM, 1 }, { 71, PIPE_FORMAT_R8G8B8A8_SRGB, 4 },       /* v684 (79.1 item 4) */
        { 43, PIPE_FORMAT_B5G5R5A1_UNORM, 2 },     /* v685 (83.2): our own textures only */
        { 23, PIPE_FORMAT_R16_UINT, 2 }, { 25, PIPE_FORMAT_R16_FLOAT, 2 }, { 105, PIPE_FORMAT_R32G32_FLOAT, 8 },     /* v687 (88.1): our own */
    };

    for (unsigned i = 0; i < ARRAY_SIZE(t); i++)
        if (t[i].mtl == mtl) {
            *bpp = t[i].bpp;
            return t[i].pipe;
        }
    return PIPE_FORMAT_NONE;
}

static struct pipe_resource *buffer_resource(size_t bytes, unsigned flags)
{
    struct pipe_resource t;

    memset(&t, 0, sizeof(t));
    t.target = PIPE_BUFFER;
    t.format = PIPE_FORMAT_R8_UNORM;
    t.width0 = (unsigned)bytes;
    t.height0 = 1;
    t.depth0 = 1;
    t.array_size = 1;
    t.bind = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_CONSTANT_BUFFER;
    t.flags = flags;
    return gpu->resource_create(gpu, &t);
}

/* the pipe format of a texture object: its own, which in a view is not the resource's (v684) */
static enum pipe_format object_format(const struct texture *t)
{
    uint32_t bpp = 0;

    return format_of(t->format, &bpp);
}

struct make_call {
    size_t bytes;
    uint32_t format, width, height, levels;
    const struct texture *of;           /* v684: the texture a view is of */
    const struct n10g_sampler_desc *sampler;
    void *result;
    uint32_t ready;                     /* v738: the buffer made before the lock, and its size */
    uint64_t ready_size;
};

#ifndef N10_HOSTSW
/* v738 (gpu-port 278.5 item 1): what Mesa asked for last time for a kind (format 0 = a buffer of "width" bytes) */
#define N10_READY_MIN   (256u << 10)
static struct { pthread_mutex_t lk; unsigned next; struct { uint32_t format, width, height, levels, flags; uint64_t size; } k[32]; }
    kinds = { .lk = PTHREAD_MUTEX_INITIALIZER };

static int kind_at(uint32_t format, uint32_t width, uint32_t height, uint32_t levels)
{
    for (unsigned i = 0; i < ARRAY_SIZE(kinds.k); i++)
        if (kinds.k[i].size && kinds.k[i].format == format && kinds.k[i].width == width && kinds.k[i].height == height &&
            kinds.k[i].levels == levels)
            return (int)i;
    return -1;
}

static void kind_seen(uint32_t format, uint32_t width, uint32_t height, uint32_t levels)
{
    if (n10_drm_big_size < N10_READY_MIN)
        return;
    pthread_mutex_lock(&kinds.lk);
    int i = kind_at(format, width, height, levels);

    if (i < 0)
        i = (int)(kinds.next++ % ARRAY_SIZE(kinds.k));
    kinds.k[i].format = format;
    kinds.k[i].width = width;
    kinds.k[i].height = height;
    kinds.k[i].levels = levels;
    kinds.k[i].flags = n10_drm_big_flags;
    kinds.k[i].size = n10_drm_big_size;
    pthread_mutex_unlock(&kinds.lk);
}

/* on the calling thread, without the library's lock */
static void ready_for(struct make_call *c, unsigned kind, uint32_t format, uint32_t width, uint32_t height, uint32_t levels)
{
    uint64_t size = 0;
    uint32_t flags = 0;

    if (!lockfree_on())
        return;
    pthread_mutex_lock(&kinds.lk);
    const int i = kind_at(format, width, height, levels);

    if (i >= 0) {
        size = kinds.k[i].size;
        flags = kinds.k[i].flags;
    }
    pthread_mutex_unlock(&kinds.lk);
    if (!size)
        return;
    const uint64_t t0 = now_ns();

    c->ready = n10_drm_ready_make(size, flags);
    c->ready_size = c->ready ? size : 0;
    KIND_ADD(kind, now_ns() - t0);
}
#endif

/* the limit check counts the ready buffer already */
static uint64_t still_needed(const struct make_call *c, uint64_t need)
{
    return need > c->ready_size ? need - c->ready_size : 0;
}

static void buffer_make(void *arg)
{
    struct make_call *c = arg;
    struct buffer *o;
    struct pipe_box box;

    if (!c->bytes || c->bytes > N10_BO_MAX || up() || !reserve_left(still_needed(c, c->bytes)) ||
        !(o = calloc(1, sizeof(*o))))
        return;
    o->kind = K_BUFFER;
    o->bytes = c->bytes;
#ifndef N10_HOSTSW
    n10_drm_big_size = 0;
#endif
    o->r = buffer_resource(c->bytes, PIPE_RESOURCE_FLAG_MAP_PERSISTENT | PIPE_RESOURCE_FLAG_MAP_COHERENT);
    if (o->r) {
        u_box_1d(0, (int)c->bytes, &box);
        o->map = gctx->buffer_map(gctx, o->r, 0,
                                  PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT | PIPE_MAP_UNSYNCHRONIZED,
                                  &box, &o->t);
    }
    if (!o->map) {
        pipe_resource_reference(&o->r, NULL);
        free(o);
        return;
    }
#ifdef N10_HOSTSW
    memset(o->map, 0, c->bytes);
#else
    /* v738 (item 4): the kernel gives a new buffer zeroed, and these never come from Mesa's cache */
    kind_seen(0, (uint32_t)c->bytes, 0, 0);
#endif
    listed(o);
    c->result = o;
}

static void *buffer_run(void *arg)
{
    buffer_make(arg);
#ifndef N10_HOSTSW
    n10_drm_ready_drop(((struct make_call *)arg)->ready);
#endif
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_buffer(size_t bytes, void **contents)
{
    struct make_call c = { .bytes = bytes };

    *contents = NULL;
#ifndef N10_HOSTSW
    if (bytes >= N10_READY_MIN && bytes <= N10_BO_MAX)
        ready_for(&c, KD_BUFFER, 0, (uint32_t)bytes, 0, 0);
#endif
    if (on_thread(buffer_run, &c) || !c.result)
        return NULL;
    *contents = ((struct buffer *)c.result)->map;
    return c.result;
}

/* v682 (gpu-port 71.3): N10_MRT=0 = v680: only colour target 0 is bound, stores to the others are dropped, nothing is refused */
static uint32_t targets_used(void)
{
    const char *s = getenv("N10_MRT");

    return s && !strcmp(s, "0") ? 1u : N10G_TARGETS;
}

/* v692 (gpu-port 109.1 item 3): a new buffer or texture leaves 8 MiB of the client's limit for the passes, else it is refused */
static int reserve_left(uint64_t need)
{
#ifndef N10_HOSTSW
    if (n10_drm_bytes() + need + (8u << 20) > N10_CLIENT_MAX) {
        (void)n10_drm_drain();
        tc_flush();                             /* v739 */
        n10_bo_evict_all();
        return n10_drm_bytes() + need + (8u << 20) <= N10_CLIENT_MAX;
    }
#else
    (void)need;
#endif
    return 1;
}

#ifndef N10_HOSTSW
static uint32_t front_now, low_now, keepbig_now = 1u, op19_ok;  /* v740: from op 19 place 255 */
static int keepbig_on(void);
/*
 * v740 (gpu-port 280.6 items 1, 2): full-screen textures (8 MB or more, one level, ours, no surface, no view) are kept too: 3 at most, for
 * 6 s, and without the CPU's clear. What is taken again is "dirty": the next pass that draws into it clears it on the GPU whatever its load
 * action says, and every other first use (sampled, copied, mapped, viewed) clears it first; so no byte of the old texture is ever read.
 * Only in the process op 19 answers (backboardd), which also says when memory is low: then, and after 6 s, they go back.
 */
#define TC_BIG_ONE  (8u << 20)
#define TC_BIG_N    3u
#define TC_BIG_NS   6000000000ull
/*
 * v739 (gpu-port 279.8 item 1): a released texture of up to 256 KB (ours, never a surface, no view of it) keeps its resource, with its
 * buffer and mapping, for the next one of the same format, size and levels: no kernel call for either. It is given out again only when every
 * job submitted before its release has been waited for, and every level is cleared first. 8 MB at most, the oldest go. All on the worker.
 */
#define TC_ONE  (256u << 10)
#define TC_ALL  (8u << 20)
#define TC_N    256u
static struct { struct pipe_resource *r; uint32_t format, width, height, levels, bytes; uint64_t mark, at, until; } tc[TC_N];
static uint64_t tc_bytes, tc_clock;         /* tc_bytes: of the small ones */
static uint32_t tc_big;
static int tc_armed;

static uint32_t tc_size(uint32_t width, uint32_t height, uint32_t bpp, uint32_t levels)
{
    const uint64_t n = (uint64_t)width * (height ? height : 1u) * bpp * (levels > 1u ? 4u : 3u) / 3u;

    return n && n <= TC_ONE ? (uint32_t)n : 0u;
}

static uint32_t tc_big_size(uint32_t width, uint32_t height, uint32_t bpp, uint32_t levels)
{
    const uint64_t n = (uint64_t)width * height * bpp;

    return levels == 1u && n >= TC_BIG_ONE && n < 0x40000000u ? (uint32_t)n : 0u;
}

/* off the list; the caller has the reference or drops it */
static void tc_count_off(unsigned i)
{
    if (tc[i].bytes >= TC_BIG_ONE)
        tc_big--;
    else
        tc_bytes -= tc[i].bytes;
}

static void tc_drop(unsigned i)
{
    tc_count_off(i);
    pipe_resource_reference(&tc[i].r, NULL);
}

/* the oldest kept one of the class (0 small, 1 full-screen, -1 any) goes: 1, none kept: 0 */
static int tc_oldest(int big)
{
    int old = -1;

    for (unsigned i = 0; i < TC_N; i++)
        if (tc[i].r && (big < 0 || (tc[i].bytes >= TC_BIG_ONE) == big) && (old < 0 || tc[i].at < tc[old].at))
            old = (int)i;
    if (old >= 0)
        tc_drop((unsigned)old);
    return old >= 0;
}

static void tc_flush(void)
{
    while (tc_oldest(-1))
        ;
}

/* the full-screen ones that are too old, or all of them when memory is low or the switch is off */
static void tc_age(uint64_t now)
{
    const int all = __atomic_load_n(&low_now, __ATOMIC_RELAXED) || !keepbig_on();

    for (unsigned i = 0; tc_big && i < TC_N; i++)
        if (tc[i].r && tc[i].bytes >= TC_BIG_ONE && (all || now >= tc[i].until))
            tc_drop(i);
}

static void tc_tick(void *unused);

static void *tc_tick_run(void *arg)
{
    tc_age(now_ns());
    if (!tc_big)
        tc_armed = 0;
    *(int *)arg = tc_armed;
    return NULL;
}

/* once a second while a full-screen one is kept (the process may be idle) */
static void tc_arm(void)
{
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 1000000000), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, tc_tick);
}

static void tc_tick(void *unused)
{
    int more = 1;

    (void)unused;
    (void)window_now(NULL);
    if (on_thread(tc_tick_run, &more) || more)
        tc_arm();
}

/* takes the released texture's reference */
static void tc_put(struct texture *o)
{
    int at = -1;
    const int big = o->keep >= TC_BIG_ONE;

    if (big) {
        tc_age(now_ns());
        if (!keepbig_on() || __atomic_load_n(&low_now, __ATOMIC_RELAXED))
            return;
    }
    while (big ? tc_big >= TC_BIG_N && tc_oldest(1) : tc_bytes + o->keep > TC_ALL && tc_oldest(0))
        ;
    for (unsigned i = 0; i < TC_N && at < 0; i++)
        if (!tc[i].r)
            at = (int)i;
    if (at < 0) {
        (void)tc_oldest(-1);
        for (unsigned i = 0; i < TC_N && at < 0; i++)
            if (!tc[i].r)
                at = (int)i;
    }
    if (at < 0)
        return;                         /* the caller drops its reference */
    tc[at].r = o->r;
    o->r = NULL;
    tc[at].format = o->format;
    tc[at].width = o->width;
    tc[at].height = o->height;
    tc[at].levels = o->levels;
    tc[at].bytes = o->keep;
    tc[at].mark = n10_drm_mark();
    tc[at].at = ++tc_clock;
    if (big) {
        tc[at].until = now_ns() + TC_BIG_NS;
        tc_big++;
        if (!tc_armed) {
            tc_armed = 1;
            tc_arm();
        }
    } else {
        tc_bytes += o->keep;
    }
}

static int tc_clear(struct pipe_resource *r, uint32_t bpp)
{
    for (unsigned level = 0; level <= r->last_level; level++) {
        const uint32_t w = u_minify(r->width0, level), h = u_minify(r->height0, level);
        struct pipe_transfer *transfer = NULL;
        struct pipe_box box;

        u_box_2d(0, 0, (int)w, (int)h, &box);
        uint8_t *map = gctx->texture_map(gctx, r, level, PIPE_MAP_WRITE, &box, &transfer);

        if (!map)
            return 0;
        for (uint32_t y = 0; y < h; y++)
            memset(map + (size_t)y * transfer->stride, 0, (size_t)w * bpp);
        gctx->texture_unmap(gctx, transfer);
    }
    return 1;
}

/* a hint for n10g_texture, read without the lock: 1 = a full-screen one of this kind is kept */
static int tc_has(uint32_t format, uint32_t width, uint32_t height)
{
    for (unsigned i = 0; i < TC_N; i++)
        if (tc[i].r && tc[i].bytes >= TC_BIG_ONE && tc[i].format == format && tc[i].width == width && tc[i].height == height)
            return 1;
    return 0;
}

/* before any use of a texture but a pass's own clear: 1 = no old byte is left in it */
static int undirty(struct texture *t)
{
    if (t && t->kind == K_TEXTURE && t->dirty) {
        if (!tc_clear(t->r, t->bpp))
            return 0;
        t->dirty = 0;
    }
    return 1;
}

/* a kept resource of this kind, or NULL; "height" as the texture object has it (a 1D one: 1). A small one is cleared, a full-screen one
 * is handed out as it is and "*dirty" set */
static struct pipe_resource *tc_take(uint32_t format, uint32_t width, uint32_t height, uint32_t levels, uint32_t bpp, uint32_t *dirty)
{
    for (unsigned i = 0; i < TC_N; i++)
        if (tc[i].r && tc[i].format == format && tc[i].width == width && tc[i].height == height && tc[i].levels == levels &&
            tc[i].mark <= n10_drm_done()) {
            struct pipe_resource *r = tc[i].r;

            tc_count_off(i);
            tc[i].r = NULL;
            if (tc[i].bytes >= TC_BIG_ONE) {
                *dirty = 1;
                return r;
            }
            if (tc_clear(r, bpp))
                return r;
            pipe_resource_reference(&r, NULL);
            return NULL;
        }
    return NULL;
}
#else
#define undirty(t) 1
#endif

static struct texture *texture_new(uint32_t format, uint32_t width, uint32_t height, uint32_t levels)
{
    struct texture *o;
    struct pipe_resource t;
    uint32_t bpp = 0;
    const enum pipe_format f = format_of(format, &bpp);
    const int one = !height;            /* v687 (88.1): 1D: a 2D texture of one row, never a render target */

    if (one)
        height = 1;
    if (one && levels != 1)
        return NULL;

    if (f == PIPE_FORMAT_NONE || !width || !height || width > 4096 || height > 4096 || !levels ||
        levels > util_logbase2(MAX2(width, height)) + 1 || !(o = calloc(1, sizeof(*o))))
        return NULL;
    memset(&t, 0, sizeof(t));
    t.target = PIPE_TEXTURE_2D;
    t.format = f;
    t.width0 = width;
    t.height0 = height;
    t.depth0 = 1;
    t.array_size = 1;
    t.last_level = levels - 1;
    t.bind = PIPE_BIND_SAMPLER_VIEW | (one ? 0 : PIPE_BIND_RENDER_TARGET) | PIPE_BIND_LINEAR;
    o->kind = K_TEXTURE;
    o->levels = levels;
    o->width = width;
    o->height = height;
    o->bpp = bpp;
    o->format = format;
#ifndef N10_HOSTSW
    const uint64_t t0 = now_ns();

    o->keep = fast3_on() ? tc_size(width, one ? 0 : height, bpp, levels) : 0u;
    if (!o->keep && !one && keepbig_on())
        o->keep = tc_big_size(width, height, bpp, levels);
    if (tc_big)
        tc_age(t0);
    if (o->keep && !one)                                    /* a 1D one has other bind flags: not kept */
        o->r = tc_take(format, width, height, levels, bpp, &o->dirty);
    else
        o->keep = 0;
    if (o->r) {
        listed(o);
        if (o->keep >= TC_BIG_ONE) {
            ST3(big_n, 1u);
        } else {
            ST3(hit_n, 1u);
            ST3(hit_ns, now_ns() - t0);
        }
        return o;
    }
#endif
    o->r = gpu->resource_create(gpu, &t);
#ifndef N10_HOSTSW
    if (!o->r && (tc_bytes || tc_big)) {                                /* the kept ones may hold what is missing */
        tc_flush();
        o->r = gpu->resource_create(gpu, &t);
    }
    if (o->keep >= TC_BIG_ONE) {
        ST3(big_miss, 1u);
    } else if (o->keep) {
        ST3(miss_n, 1u);
        ST3(miss_ns, now_ns() - t0);
    }
#endif
    if (!o->r) {
        free(o);
        return NULL;
    }
    listed(o);
    return o;
}

static void *texture_run(void *arg)
{
    struct make_call *c = arg;

    uint32_t bpp = 0;

    (void)format_of(c->format, &bpp);
    /* mip levels add at most a third */
    if (!up() && reserve_left(still_needed(c, (uint64_t)c->width * (c->height ? c->height : 1u) * bpp * (c->levels > 1u ? 4u : 3u) / 3u))) {
#ifndef N10_HOSTSW
        n10_drm_big_size = 0;
#endif
        c->result = texture_new(c->format, c->width, c->height, c->levels);
#ifndef N10_HOSTSW
        if (c->result)
            kind_seen(c->format, c->width, c->height, c->levels);
#endif
    }
#ifndef N10_HOSTSW
    n10_drm_ready_drop(c->ready);
#endif
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_texture(uint32_t format, uint32_t width, uint32_t height, uint32_t levels)
{
    struct make_call c = { .format = format, .width = width, .height = height, .levels = levels };

#ifndef N10_HOSTSW
    uint32_t bpp = 0;

    (void)format_of(format, &bpp);
    if ((!fast3_on() || !tc_size(width, height, bpp, levels)) &&
        !(levels == 1u && keepbig_on() && tc_has(format, width, height)))
        ready_for(&c, KD_TEXTURE, format, width, height, levels);
#endif
    return on_thread(texture_run, &c) ? NULL : c.result;
}

/* v689 (gpu-port 97.3): a 3D texture: one level, read only, each side 1..64, formats 70, 71, 80, 81, 115 */
static struct texture *texture3_new(uint32_t format, uint32_t width, uint32_t height, uint32_t depth)
{
    struct pipe_resource t;
    struct texture *o;
    uint32_t bpp = 0;
    const enum pipe_format f = format_of(format, &bpp);

    if ((format != 70 && format != 71 && format != 80 && format != 81 && format != 115) || !width || !height || !depth || width > 64 ||
        height > 64 || depth > 64 || !(o = calloc(1, sizeof(*o))))
        return NULL;
    memset(&t, 0, sizeof(t));
    t.target = PIPE_TEXTURE_3D;
    t.format = f;
    t.width0 = width;
    t.height0 = height;
    t.depth0 = depth;
    t.array_size = 1;
    t.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR;
    o->kind = K_TEXTURE;
    o->levels = 1;
    o->width = width;
    o->height = height;
    o->depth = depth;
    o->bpp = bpp;
    o->format = format;
    o->r = gpu->resource_create(gpu, &t);
    if (!o->r) {
        free(o);
        return NULL;
    }
    listed(o);
    return o;
}

struct make3_call { uint32_t format, width, height, depth; void *result; };

static void *texture3_run(void *arg)
{
    struct make3_call *c = arg;

    if (!up() && reserve_left((uint64_t)c->width * c->height * c->depth * 4u))
        c->result = texture3_new(c->format, c->width, c->height, c->depth);
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_texture3(uint32_t format, uint32_t width, uint32_t height, uint32_t depth)
{
    struct make3_call c = { format, width, height, depth, NULL };

    return on_thread(texture3_run, &c) ? NULL : c.result;
}

struct copy3_call { struct texture *t; uint32_t x, y, z, w, h, d; const void *data; size_t row, image; int result; };

static void *copy3_run(void *arg)
{
    struct copy3_call *c = arg;
    struct texture *t = c->t;
    struct pipe_box box;

    if (!t || t->kind != K_TEXTURE || !t->depth || !c->data || !c->w || !c->h || !c->d || c->x >= t->width || c->w > t->width - c->x ||
        c->y >= t->height || c->h > t->height - c->y || c->z >= t->depth || c->d > t->depth - c->z || c->row < (size_t)c->w * t->bpp)
        return NULL;
    if (!c->image && c->d == 1)                             /* bytesPerImage 0 is allowed for one slice only */
        c->image = c->row * c->h;
    if (c->image < c->row * c->h)
        return NULL;
    u_box_3d(c->x, c->y, c->z, c->w, c->h, c->d, &box);
    gctx->texture_subdata(gctx, t->r, 0, PIPE_MAP_WRITE, &box, c->data, c->row, c->image);
    c->result = 0;
    return NULL;
}

__attribute__((visibility("default"))) int n10g_write3(void *texture, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth,
                                                       const void *data, size_t row, size_t image)
{
    struct copy3_call c = { texture, x, y, z, w, h, depth, data, row, image, -1 };

    return on_thread(copy3_run, &c) ? -1 : c.result;
}

/*
 * v684 (gpu-port 79.1 item 4): a second texture object over the same resource with its own format: the same one, 80/81, 70/71 or 10/1. It holds a
 * reference to the resource; releasing it leaves the first object alone.
 */
static void *view_run(void *arg)
{
    struct make_call *c = arg;
    const struct texture *t = c->of;
    struct texture *o;
    static const uint32_t pairs[][2] = { { 80, 81 }, { 70, 71 }, { 10, 1 } };
    int ok;

    if (!t || t->kind != K_TEXTURE || t->depth || up())     /* v689: no views of 3D textures */
        return NULL;
    ok = c->format == t->format;
    for (unsigned i = 0; i < ARRAY_SIZE(pairs); i++)
        ok |= (t->format == pairs[i][0] && c->format == pairs[i][1]) || (t->format == pairs[i][1] && c->format == pairs[i][0]);
    if (!ok || !(o = calloc(1, sizeof(*o))))
        return NULL;
    if (!undirty((struct texture *)t)) {    /* v740 */
        free(o);
        return NULL;
    }
    o->kind = K_TEXTURE;
    o->width = t->width;
    o->height = t->height;
    o->bpp = t->bpp;
    o->levels = t->levels;
    o->surface = t->surface;
    o->format = c->format;
    pipe_resource_reference(&o->r, t->r);
    ((struct texture *)t)->used = o->used = 1;      /* v738: two objects of one resource: neither is written outside the lock */
    ((struct texture *)t)->viewed = o->viewed = 1;
    listed(o);
    c->result = o;
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_view(void *texture, uint32_t format)
{
    struct make_call c = { .format = format, .of = texture };

    return on_thread(view_run, &c) ? NULL : c.result;
}

struct copy_call { struct texture *t; uint32_t level, x, y, w, h; void *data; size_t row; int write, result; };

/* the region lies inside the level */
static int inside(const struct texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (level >= t->levels || !w || !h)
        return 0;
    const uint32_t lw = u_minify(t->width, level), lh = u_minify(t->height, level);

    return x < lw && y < lh && w <= lw - x && h <= lh - y;
}

#ifndef N10_HOSTSW
/* v724 (250.3 item 1): the rows of a large read-back on 4 threads (the mapping is write-combined: each read is slow alone) */
struct rows_call { uint8_t *to; const uint8_t *from; size_t to_row, from_row, len; uint32_t h; };

static void rows_run(void *arg, size_t k)
{
    const struct rows_call *r = arg;

    for (uint32_t y = (uint32_t)(k * r->h / 4u); y < (uint32_t)((k + 1u) * r->h / 4u); y++)
        memcpy(r->to + (size_t)y * r->to_row, r->from + (size_t)y * r->from_row, r->len);
}
#endif

static void *copy_run(void *arg)
{
    struct copy_call *c = arg;
    struct texture *t = c->t;
    struct pipe_box box;

    if (t && t->kind == K_TEXTURE && t->height == 1 && c->h == 1 && !c->row)
        c->row = (size_t)c->w * t->bpp;                     /* v687 (88.1): bytesPerRow 0 is legal for one row */
    if (!t || t->kind != K_TEXTURE || t->surface || t->depth || !c->data || !inside(t, c->level, c->x, c->y, c->w, c->h) ||
        c->row < (size_t)c->w * t->bpp)
        return NULL;
#ifndef N10_HOSTSW
    /* v695 (119.3): the CPU reads and writes what queued jobs use. v728 (gpu-port 262 item 1b): not for a write of the whole texture:
     * the map discards, and Mesa writes into another buffer while a job uses the old one (n10spare.py) */
    n10_drm_place = c->write ? N10_PW_WRITE : N10_PW_READ;
    if (t->copying || !(c->write && t->levels == 1u && !c->level && !c->x && !c->y && c->w == t->width && c->h == t->height))
        (void)n10_drm_drain();
#endif
#ifndef N10_HOSTSW
    if (c->write && t->levels == 1u && !c->level && !c->x && !c->y && c->w == t->width && c->h == t->height)
        t->dirty = 0;                   /* v740: every byte is written */
#endif
    if (!undirty(t))
        return NULL;
    u_box_2d(c->x, c->y, c->w, c->h, &box);
    if (c->write) {
        gctx->texture_subdata(gctx, t->r, c->level, PIPE_MAP_WRITE, &box, c->data, c->row, 0);
    } else {
        struct pipe_transfer *transfer = NULL;
        const uint8_t *map = gctx->texture_map(gctx, t->r, c->level, PIPE_MAP_READ, &box, &transfer);     /* v727 (gpu-port 260 item 5): direct */
        if (!map)
            return NULL;
#ifndef N10_HOSTSW
        struct rows_call r = { c->data, map, c->row, transfer->stride, (size_t)c->w * t->bpp, c->h };

        if ((size_t)c->h * r.len >= 1u << 20) {
            dispatch_apply_f(4u, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &r, rows_run);
        } else
#endif
        for (uint32_t y = 0; y < c->h; y++)
            memcpy((uint8_t *)c->data + (size_t)y * c->row, map + (size_t)y * transfer->stride, (size_t)c->w * t->bpp);
        gctx->texture_unmap(gctx, transfer);
    }
    c->result = 0;
    return NULL;
}

static void *copy_placed(void *arg)
{
    void *r = copy_run(arg);

#ifndef N10_HOSTSW
    n10_drm_place = N10_PW_OTHER;
#endif
    return r;
}

#ifndef N10_HOSTSW
/*
 * v738 (gpu-port 278.5 item 2): a large write into a texture that no pass, blit or view has had, and every read-back: the library's lock
 * is held only to map and to unmap; the rows are copied on the calling thread. The resource is referenced meanwhile, so the mapping stays.
 * A context made again meanwhile has taken the transfer: the copy then ends in an error.
 */
#define N10_UNLOCKED_MIN    (64u << 10)
struct map_call {
    struct texture *t;
    uint32_t level, x, y, w, h;
    size_t row;
    int write, result;                  /* 1 = the locked way */
    uint64_t job, mark, waited;         /* a read: the jobs submitted so far */
    struct pipe_transfer *tr;
    struct pipe_resource *held;
    uint8_t *map;
    size_t stride, len;
    struct map_call *next;
};
static struct map_call *maps_open;      /* the worker's */

static void *mark_run(void *arg)
{
    struct map_call *c = arg;

    c->mark = n10_drm_mark();
    c->job = n10_drm_queued() ? n10_drm_last_job() : 0;
    return NULL;
}

static void *map_run(void *arg)
{
    struct map_call *c = arg;
    struct texture *t = c->t;
    struct pipe_box box;

    if (!t || t->kind != K_TEXTURE)
        return NULL;
    if (t->height == 1 && c->h == 1 && !c->row)
        c->row = (size_t)c->w * t->bpp;
    if (!gctx || t->surface || t->depth || t->dirty || (c->write && t->used) || !inside(t, c->level, c->x, c->y, c->w, c->h) ||
        c->row < (size_t)c->w * t->bpp)
        return NULL;                    /* the locked way refuses or does it */
    n10_drm_place = c->write ? N10_PW_WRITE : N10_PW_READ;
    if (!c->write) {
        if (c->job) {
            n10_drm_pw_ns[N10_PW_READ] += c->waited;
            n10_drm_pw_n[N10_PW_READ]++;
        }
        (void)n10_drm_wait_to(c->mark, c->mark);        /* an empty range: a failed job stays for the pass that reports it */
    }
    u_box_2d(c->x, c->y, c->w, c->h, &box);
    c->map = gctx->texture_map(gctx, t->r, c->level, c->write ? PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE : PIPE_MAP_READ, &box, &c->tr);
    n10_drm_place = N10_PW_OTHER;
    if (!c->map) {
        c->result = -1;
        return NULL;
    }
    c->stride = c->tr->stride;
    c->len = (size_t)c->w * t->bpp;
    pipe_resource_reference(&c->held, t->r);
    t->copying++;
    c->next = maps_open;
    maps_open = c;
    c->result = 0;
    return NULL;
}

static void *unmap_run(void *arg)
{
    struct map_call *c = arg;

    for (struct map_call **p = &maps_open; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    if (c->tr)
        gctx->texture_unmap(gctx, c->tr);
    else
        c->result = -1;                 /* the context was lost meanwhile */
    pipe_resource_reference(&c->held, NULL);
    c->t->copying--;
    return NULL;
}

/* 0 = done, -1 = failed, 1 = take the locked way */
static int copy_unlocked(struct map_call *c, void *data)
{
    const unsigned kind = c->write ? KD_WRITE : KD_READ;

    copy_kind = kind;
    if (!c->write) {
        if (on_thread(mark_run, c))
            return 1;
        if (c->job) {
            uint64_t in[2] = { c->job, 5000 }, out[4] = { 0 };
            const uint64_t t0 = now_ns();

            (void)n10k_call(N10_SEL_WAIT, in, 2, out, 4);
            c->waited = now_ns() - t0;
            KIND_ADD(kind, c->waited);
        }
    }
    c->result = 1;
    if (on_thread(map_run, c))
        return 1;
    if (c->result)
        return c->result;
    const uint64_t t0 = now_ns();
    struct rows_call r = { c->write ? c->map : data, c->write ? (const uint8_t *)data : c->map, c->write ? c->stride : c->row,
                           c->write ? c->row : c->stride, c->len, c->h };

    if (!c->write && (size_t)c->h * c->len >= 1u << 20) {
        dispatch_apply_f(4u, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &r, rows_run);
    } else {
        for (uint32_t y = 0; y < c->h; y++)
            memcpy(r.to + (size_t)y * r.to_row, r.from + (size_t)y * r.from_row, r.len);
    }
    KIND_ADD(kind, now_ns() - t0);
    return on_thread(unmap_run, c) ? -1 : c->result;
}
#endif

__attribute__((visibility("default"))) int n10g_write(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                      const void *data, size_t row)
{
    struct copy_call c = { texture, level, x, y, w, h, (void *)data, row, 1, -1 };

#ifndef N10_HOSTSW
    const struct texture *t = texture;

    if (data && t && t->kind == K_TEXTURE && (uint64_t)w * h * t->bpp >= N10_UNLOCKED_MIN && lockfree_on()) {
        struct map_call m = { .t = texture, .level = level, .x = x, .y = y, .w = w, .h = h, .row = row, .write = 1 };
        const int r = copy_unlocked(&m, (void *)data);

        if (r <= 0)
            return r;
    }
#endif

    copy_kind = KD_WRITE;
    return on_thread(copy_placed, &c) ? -1 : c.result;
}

__attribute__((visibility("default"))) int n10g_read(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                     void *data, size_t row)
{
    struct copy_call c = { texture, level, x, y, w, h, data, row, 0, -1 };

#ifndef N10_HOSTSW
    if (data && texture && lockfree_on()) {
        struct map_call m = { .t = texture, .level = level, .x = x, .y = y, .w = w, .h = h, .row = row };
        const int r = copy_unlocked(&m, data);

        if (r <= 0)
            return r;
    }
#endif

    copy_kind = KD_READ;
    return on_thread(copy_placed, &c) ? -1 : c.result;
}

static unsigned wrap_of(uint32_t mode)
{
    static const unsigned t[] = { PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE, PIPE_TEX_WRAP_REPEAT,
                                  PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_WRAP_CLAMP_TO_BORDER, PIPE_TEX_WRAP_CLAMP_TO_BORDER };

    return mode < ARRAY_SIZE(t) ? t[mode] : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
}

static void *sampler_cso(const struct n10g_sampler_desc *d)
{
    struct pipe_sampler_state s;

    memset(&s, 0, sizeof(s));
    s.wrap_s = wrap_of(d->s);
    s.wrap_t = wrap_of(d->t);
    s.wrap_r = wrap_of(d->r);
    s.min_img_filter = d->min_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    s.mag_img_filter = d->mag_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    s.min_mip_filter = d->mip_filter == 2 ? PIPE_TEX_MIPFILTER_LINEAR : d->mip_filter == 1 ? PIPE_TEX_MIPFILTER_NEAREST
                                                                                           : PIPE_TEX_MIPFILTER_NONE;
    s.unnormalized_coords = d->unnormalized != 0;
    s.min_lod = d->lod_min;
    s.max_lod = d->lod_max > 16.0f ? 16.0f : d->lod_max;
    return gctx->create_sampler_state(gctx, &s);
}

static void *sampler_run(void *arg)
{
    struct make_call *c = arg;
    struct sampler *o;

    if (up() || !(o = calloc(1, sizeof(*o))))
        return NULL;
    o->kind = K_SAMPLER;
    o->desc = *c->sampler;
    o->cso = sampler_cso(c->sampler);
    if (!o->cso) {
        free(o);
        return NULL;
    }
    listed(o);
    c->result = o;
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_sampler(const struct n10g_sampler_desc *d)
{
    struct make_call c = { .sampler = d };

    return on_thread(sampler_run, &c) ? NULL : c.result;
}

/* ---- pipelines ---- */

static enum pipe_format vertex_format(uint32_t mtl)
{
    static const enum pipe_format t[] = {
        [7] = PIPE_FORMAT_R8G8_UNORM, [8] = PIPE_FORMAT_R8G8B8_UNORM, [9] = PIPE_FORMAT_R8G8B8A8_UNORM,
        [10] = PIPE_FORMAT_R8G8_SNORM, [11] = PIPE_FORMAT_R8G8B8_SNORM, [12] = PIPE_FORMAT_R8G8B8A8_SNORM,
        [19] = PIPE_FORMAT_R16G16_UNORM, [20] = PIPE_FORMAT_R16G16B16_UNORM, [21] = PIPE_FORMAT_R16G16B16A16_UNORM,
        [22] = PIPE_FORMAT_R16G16_SNORM, [23] = PIPE_FORMAT_R16G16B16_SNORM, [24] = PIPE_FORMAT_R16G16B16A16_SNORM,
        [25] = PIPE_FORMAT_R16G16_FLOAT, [26] = PIPE_FORMAT_R16G16B16_FLOAT, [27] = PIPE_FORMAT_R16G16B16A16_FLOAT,
        [28] = PIPE_FORMAT_R32_FLOAT, [29] = PIPE_FORMAT_R32G32_FLOAT, [30] = PIPE_FORMAT_R32G32B32_FLOAT,
        [31] = PIPE_FORMAT_R32G32B32A32_FLOAT, [42] = PIPE_FORMAT_B8G8R8A8_UNORM,
    };

    return mtl < ARRAY_SIZE(t) ? t[mtl] : PIPE_FORMAT_NONE;       /* gaps are 0 = PIPE_FORMAT_NONE */
}

/* the buffers a translated shader reads: every load_ubo has a constant block */
static uint32_t ubo_mask(nir_shader *nir)
{
    uint32_t mask = 0;

    nir_foreach_function_impl(impl, nir)
        nir_foreach_block(block, impl)
            nir_foreach_instr(instr, block)
                if (instr->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
                    if (i->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(i->src[0]))
                        mask |= 1u << nir_src_as_uint(i->src[0]);
                }
    return mask;
}

/* v691 (gpu-port 105.2): the end of the highest constant each block is read at; a block with a computed offset gets 0. The offsets are folded
 * on a copy, the shader handed to the driver stays as it was. */
static void ubo_need(const nir_shader *nir, uint32_t need[N10G_SLOTS])
{
    nir_shader *copy = nir_shader_clone(NULL, nir);
    uint32_t computed = 0;

    (void)nir_opt_constant_folding(copy);
    memset(need, 0, N10G_SLOTS * sizeof(need[0]));
    nir_foreach_function_impl(impl, copy)
        nir_foreach_block(block, impl)
            nir_foreach_instr(instr, block)
                if (instr->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
                    if (i->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(i->src[0]) || nir_src_as_uint(i->src[0]) >= N10G_SLOTS)
                        continue;
                    const unsigned at = nir_src_as_uint(i->src[0]);
                    const uint64_t end = nir_src_is_const(i->src[1])
                                             ? nir_src_as_uint(i->src[1]) + (uint64_t)i->def.num_components * i->def.bit_size / 8u : 65536u;
                    if (!nir_src_is_const(i->src[1]))
                        computed |= 1u << at;
                    need[at] = MAX2(need[at], (uint32_t)((MIN2(end, 65536u) + 15u) & ~15u));
                }
    for (unsigned at = 0; at < N10G_SLOTS; at++)
        if (computed >> at & 1u)
            need[at] = 0;
    ralloc_free(copy);
}

#ifdef N10_HOSTSW
/* softpipe takes the position as an input, as the GL front end would give it. The translator emits the load_frag_coord
 * intrinsic (what panfrost takes); nir_lower_sysvals_to_varyings only moves system value variables and leaves it, and
 * softpipe then reads zero. */
static bool position_input(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    nir_variable **pos = data;

    if (in->intrinsic != nir_intrinsic_load_frag_coord)
        return false;
    if (!*pos) {
        *pos = nir_variable_create(b->shader, nir_var_shader_in, glsl_vec4_type(), "pos");
        (*pos)->data.location = VARYING_SLOT_POS;
        (*pos)->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_load_var(b, *pos));
    /* Metal's position and the Mali's: row 0 at the top. nir_to_tgsi takes the unset default as lower left and softpipe
     * then counts y from the bottom. */
    b->shader->info.fs.origin_upper_left = true;
    b->shader->info.fs.pixel_center_integer = true;  /* v679: integers, as the Mali gives them; the translator adds 0.5 */
    return true;
}
#endif

struct pipe_call { const struct n10g_pipeline_desc *d; char *why; size_t cap; void *result; };

/* one vertex attribute of the shader: its element at the input's place */
static int attribute(struct pipe_call *c, struct pipeline *p, struct pipe_vertex_element *ve, unsigned location, unsigned at)
{
    const struct n10g_pipeline_desc *d = c->d;
    unsigned i = 0, slot = 0;

    while (i < d->nattr && i < N10G_SLOTS && d->attr[i].location != location)
        i++;
    if (i == d->nattr || i == N10G_SLOTS) {
        snprintf(c->why, c->cap, "attribute %u not in the vertex descriptor", location);
        return -1;
    }
    const struct n10g_attribute *a = &d->attr[i];
    const enum pipe_format f = vertex_format(a->format);
    if (f == PIPE_FORMAT_NONE || a->buffer >= N10G_SLOTS || a->step > 2 || a->stride > 2048 || at >= N10G_SLOTS) {
        snprintf(c->why, c->cap, "attribute %u: format %u step %u stride %u", location, a->format, a->step, a->stride);
        return -1;
    }
    while (slot < p->nvb && p->vb_metal[slot] != a->buffer)
        slot++;
    if (slot == p->nvb)
        p->vb_metal[p->nvb++] = a->buffer;
    ve[at].src_format = f;
    ve[at].src_offset = a->offset;
    ve[at].vertex_buffer_index = slot;
    ve[at].src_stride = a->step ? a->stride : 0;
    ve[at].instance_divisor = a->step == 2 ? (a->rate ? a->rate : 1) : 0;
    p->attr[at].slot = slot;
    p->attr[at].offset = a->offset;
    p->attr[at].stride = ve[at].src_stride;
    p->attr[at].size = util_format_get_blocksize(f);
    p->attr[at].step = a->step;
    p->attr[at].rate = ve[at].instance_divisor;
    p->nattr = MAX2(p->nattr, at + 1);
    return 0;
}

static void *compile(struct pipe_call *c, struct pipeline *p, gl_shader_stage stage, struct n10air_link *link)
{
    const struct n10g_pipeline_desc *d = c->d;
    const int f = stage == MESA_SHADER_FRAGMENT;
    char why[96] = "";

    nir_shader *nir = n10air_nir(f ? d->fbc : d->vbc, f ? d->flen : d->vlen, gpu, link, why, sizeof(why));
    if (!nir) {
        snprintf(c->why, c->cap, "%s: %s", f ? "fragment" : "vertex", why);
        return NULL;
    }
    if (nir->info.stage != stage) {
        snprintf(c->why, c->cap, "wrong stage");
        ralloc_free(nir);
        return NULL;
    }
#ifdef N10_HOSTSW
    if (f && software) {
        nir_variable *pos = NULL;
        if (nir_shader_intrinsics_pass(nir, position_input, nir_metadata_control_flow, &pos))
            nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, stage);
    }
#endif
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir->info.first_ubo_is_default_ubo = true;     /* panfrost asserts it; block 0 (Metal buffer 0) is the pushable one */
    p->textures[f] = n10_textures_used(nir);
    p->three[f] = n10air_units3();
    const struct n10air_samplers *cs = n10air_constexpr();
    for (unsigned i = 0; i < cs->n; i++) {
        static const unsigned mode[] = { 0, 0, 2 };         /* 1 clamp to edge, 2 repeat -> MTLSamplerAddressMode 0, 2 */
        const struct n10air_sampler *x = &cs->smp[i];
        const struct n10g_sampler_desc sd = { .min_filter = x->min, .mag_filter = x->mag, .s = mode[x->s], .t = mode[x->t],
                                              .r = mode[x->r], .lod_max = 16.0f };
        p->constant_texture[f][x->unit] = x->texture;
        p->constant_desc[f][x->unit] = sd;
        p->constants[f] |= 1u << x->unit;
        if (!(p->constant[f][x->unit] = sampler_cso(&sd))) {
            snprintf(c->why, c->cap, "constant sampler refused by the driver");
            ralloc_free(nir);
            return NULL;
        }
    }
    p->ubos[f] = ubo_mask(nir);
    ubo_need(nir, p->need[f]);
    if (!f) {
        struct pipe_vertex_element ve[N10G_SLOTS];
        memset(ve, 0, sizeof(ve));
        nir_foreach_shader_in_variable(v, nir)
            if (attribute(c, p, ve, v->data.location - VERT_ATTRIB_GENERIC0, v->data.driver_location)) {
                ralloc_free(nir);
                return NULL;
            }
        memcpy(p->elements, ve, sizeof(ve));
        p->ve = gctx->create_vertex_elements_state(gctx, p->nattr, ve);
    }
    struct blob blob;
    blob_init(&blob);
    nir_serialize(&blob, nir, false);
    CHECK(!blob.out_of_memory);
    p->ir[f] = blob.data;
#ifndef N10_HOSTSW
    p->hash[f] = 2166136261u;                   /* v735: FNV-1a of the serialized shader, for N735S */
    for (size_t i = 0; i < blob.size; i++)
        p->hash[f] = (p->hash[f] ^ ((const uint8_t *)blob.data)[i]) * 16777619u;
#endif
    p->ir_len[f] = blob.size;
    p->options[f] = nir->options;
    struct pipe_shader_state state;
    memset(&state, 0, sizeof(state));
    state.type = PIPE_SHADER_IR_NIR;
    state.ir.nir = nir;                 /* the driver owns it */
#ifndef N10_HOSTSW
    n10_comp_tag = p->hash[f];
    n10_comp_draw = 0;
    unsigned long long from = n10_comp_begin();
#endif
    void *cso = f ? gctx->create_fs_state(gctx, &state) : gctx->create_vs_state(gctx, &state);
#ifndef N10_HOSTSW
    n10_comp_end(&from);
#endif
    if (!cso)
        snprintf(c->why, c->cap, "driver refused");
    return cso;
}

static int blend_of(struct pipe_call *c, struct pipeline *p)
{
    static const unsigned factors[] = {
        PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE, PIPE_BLENDFACTOR_SRC_COLOR, PIPE_BLENDFACTOR_INV_SRC_COLOR,
        PIPE_BLENDFACTOR_SRC_ALPHA, PIPE_BLENDFACTOR_INV_SRC_ALPHA, PIPE_BLENDFACTOR_DST_COLOR, PIPE_BLENDFACTOR_INV_DST_COLOR,
        PIPE_BLENDFACTOR_DST_ALPHA, PIPE_BLENDFACTOR_INV_DST_ALPHA, PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE,
    };
    static const unsigned ops[] = { PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT, PIPE_BLEND_MIN, PIPE_BLEND_MAX };
    struct pipe_blend_state blend;

    memset(&blend, 0, sizeof(blend));
    blend.independent_blend_enable = 1;                 /* v682: one state per colour attachment */
    for (unsigned t = 0; t < N10G_TARGETS; t++) {
        const struct n10g_colour *d = &c->d->colour[t];

        if (!p->formats[t])
            continue;                                   /* colormask 0: the attachment keeps its content */
        blend.max_rt = t;       /* v683 (75.1): panfrost fills only targets 0..max_rt; above it the store is dropped */
        blend.rt[t].colormask = (d->write_mask & 8 ? PIPE_MASK_R : 0) | (d->write_mask & 4 ? PIPE_MASK_G : 0) |
                                (d->write_mask & 2 ? PIPE_MASK_B : 0) | (d->write_mask & 1 ? PIPE_MASK_A : 0);
        if (!d->blend)
            continue;
        if (d->rgb_op >= ARRAY_SIZE(ops) || d->alpha_op >= ARRAY_SIZE(ops) || d->src_rgb >= ARRAY_SIZE(factors) ||
            d->dst_rgb >= ARRAY_SIZE(factors) || d->src_alpha >= ARRAY_SIZE(factors) || d->dst_alpha >= ARRAY_SIZE(factors)) {
            snprintf(c->why, c->cap, "blend %u %u/%u %u %u/%u", d->rgb_op, d->src_rgb, d->dst_rgb, d->alpha_op, d->src_alpha,
                     d->dst_alpha);
            return -1;
        }
        const int rgb_one = d->rgb_op >= 3, alpha_one = d->alpha_op >= 3;       /* min and max ignore the factors */
        blend.rt[t].blend_enable = 1;
        blend.rt[t].rgb_func = ops[d->rgb_op];
        blend.rt[t].alpha_func = ops[d->alpha_op];
        blend.rt[t].rgb_src_factor = rgb_one ? PIPE_BLENDFACTOR_ONE : factors[d->src_rgb];
        blend.rt[t].rgb_dst_factor = rgb_one ? PIPE_BLENDFACTOR_ONE : factors[d->dst_rgb];
        blend.rt[t].alpha_src_factor = alpha_one ? PIPE_BLENDFACTOR_ONE : factors[d->src_alpha];
        blend.rt[t].alpha_dst_factor = alpha_one ? PIPE_BLENDFACTOR_ONE : factors[d->dst_alpha];
    }
    p->blend_desc = blend;
    p->blend = gctx->create_blend_state(gctx, &blend);
    return p->blend ? 0 : -1;
}

/* v680: the states of the current context; NULL afterwards */
static void pipeline_drop(struct pipeline *p)
{
    if (p->vs)
        gctx->delete_vs_state(gctx, p->vs);
    if (p->fs)
        gctx->delete_fs_state(gctx, p->fs);
    if (p->ve)
        gctx->delete_vertex_elements_state(gctx, p->ve);
    if (p->blend)
        gctx->delete_blend_state(gctx, p->blend);
    for (unsigned s = 0; s < 2; s++)
        for (unsigned i = 0; i < N10G_SLOTS; i++)
            if (p->constant[s][i])
                gctx->delete_sampler_state(gctx, p->constant[s][i]);
    p->vs = p->fs = p->ve = p->blend = NULL;
    memset(p->constant, 0, sizeof(p->constant));
}

static void pipeline_free(struct pipeline *p)
{
    if (gctx)
        pipeline_drop(p);
    free(p->ir[0]);
    free(p->ir[1]);
    free(p);
}

static void *shader_again(const struct pipeline *p, int f)
{
    struct blob_reader r;
    struct pipe_shader_state state;

    blob_reader_init(&r, p->ir[f], p->ir_len[f]);
    memset(&state, 0, sizeof(state));
    state.type = PIPE_SHADER_IR_NIR;
    state.ir.nir = nir_deserialize(NULL, p->options[f], &r);
    CHECK(state.ir.nir);
#ifndef N10_HOSTSW
    n10_comp_tag = p->hash[f];
    n10_comp_draw = 0;
#endif
    return f ? gctx->create_fs_state(gctx, &state) : gctx->create_vs_state(gctx, &state);
}

/* v680 (design 62.2): a pipeline made before the context was lost gets its states again at its first use; 1 = all there */
static int pipeline_built(struct pipeline *p)
{
    if (p->vs && p->fs && p->ve && p->blend)
        return 1;
    if (!p->vs)
        p->vs = shader_again(p, 0);
    if (!p->fs)
        p->fs = shader_again(p, 1);
    if (!p->ve)
        p->ve = gctx->create_vertex_elements_state(gctx, p->nattr, p->elements);
    if (!p->blend)
        p->blend = gctx->create_blend_state(gctx, &p->blend_desc);
    for (unsigned s = 0; s < 2; s++)
        for (unsigned i = 0; i < N10G_SLOTS; i++)
            if ((p->constants[s] >> i & 1) && !p->constant[s][i] && !(p->constant[s][i] = sampler_cso(&p->constant_desc[s][i])))
                return 0;
    return p->vs && p->fs && p->ve && p->blend;
}

static void *pipeline_run(void *arg)
{
    struct pipe_call *c = arg;
    static struct n10air_link link;
    struct pipeline *p;
    uint32_t bpp;

    if (up()) {
        snprintf(c->why, c->cap, "no GPU");
        return NULL;
    }
    const uint32_t used = targets_used();
    uint32_t targets = 0;

    for (unsigned t = 0; t < used; t++) {
        const uint32_t f = c->d->colour[t].format;

        if (!f)
            continue;
        if (format_of(f, &bpp) == PIPE_FORMAT_NONE) {
            snprintf(c->why, c->cap, "colour format %u", f);
            return NULL;
        }
        targets |= 1u << t;
    }
    if (!targets) {
        snprintf(c->why, c->cap, "no colour format");
        return NULL;
    }
    if (!(p = calloc(1, sizeof(*p))))
        return NULL;
    p->kind = K_PIPELINE;
    for (unsigned t = 0; t < N10G_TARGETS; t++)
        p->formats[t] = targets >> t & 1 ? c->d->colour[t].format : 0;
    link.n = 0;
    link.targets = targets;
    link.unread = 0;
    p->vs = compile(c, p, MESA_SHADER_VERTEX, &link);
    p->fs = p->vs ? compile(c, p, MESA_SHADER_FRAGMENT, &link) : NULL;
    if (!p->fs || blend_of(c, p)) {
        pipeline_free(p);
        return NULL;
    }
    static int noted;
    if (link.unread && !noted) {
        noted = 1;
        note("N682G a target without a format is read: zero");
    }
    listed(p);
    c->result = p;
    return NULL;
}

#ifdef N10_HOSTSW
unsigned n10g_max_rt(const void *pipeline)          /* v683 (75.3): the host check only */
{
    return pipeline ? ((const struct pipeline *)pipeline)->blend_desc.max_rt : ~0u;
}
#endif

__attribute__((visibility("default"))) void *n10g_pipeline(const struct n10g_pipeline_desc *d, char *why, size_t cap)
{
    struct pipe_call c = { d, why, cap, NULL };

    if (cap)
        why[0] = 0;
    return on_thread(pipeline_run, &c) ? NULL : c.result;
}

/* ---- release ---- */

static void *release_run(void *arg)
{
    switch (*(const uint32_t *)arg) {
    case K_BUFFER: {
        struct buffer *o = arg;
        if (o->t)
            gctx->buffer_unmap(gctx, o->t);
        pipe_resource_reference(&o->r, NULL);
        break;
    }
    case K_TEXTURE: {
        struct texture *o = arg;
        if (o->surface)
            drop_later(o);              /* v692: the list holds no released texture; v703: the others stay */
        pipe_sampler_view_reference(&o->view, NULL);
#ifndef N10_HOSTSW
        if (o->keep && !o->viewed && o->r && (o->keep >= TC_BIG_ONE ? keepbig_on() : fast3_on()))
            tc_put(o);
#endif
        pipe_resource_reference(&o->r, NULL);
        break;
    }
    case K_SAMPLER:
        if (((struct sampler *)arg)->cso)
            gctx->delete_sampler_state(gctx, ((struct sampler *)arg)->cso);
        break;
    case K_PIPELINE:
        unlisted(arg);
        *(uint32_t *)arg = 0;
        pipeline_free(arg);
        return NULL;
    default:
        return NULL;
    }
    unlisted(arg);
    *(uint32_t *)arg = 0;
    free(arg);
    return NULL;
}

__attribute__((visibility("default"))) void n10g_release(void *object)
{
    if (object)
        (void)on_thread(release_run, object);
}

/* ---- a pass ---- */

struct pass_state {
    struct texture *target[N10G_TARGETS];       /* v682: the pass's attachments, NULL = none */
    uint32_t level[N10G_TARGETS];
    uint32_t width, height, used;               /* used = 1: N10_MRT=0 */
    struct texture *blank;              /* bound where a shader has a texture slot and the draw has none */
    struct texture *blank3;             /* v689: the same for a 3D unit, 1 x 1 x 1 */
    void *plain;                        /* the same for samplers */
    void *copy[2][N10G_SLOTS];          /* constants copied for this draw */
};

static struct pass_state ps;

static struct pipe_sampler_view *view_of(struct texture *t)
{
    if (!undirty(t))                    /* v740: no view = nothing to read */
        return NULL;
    if (!t->view) {
        struct pipe_sampler_view v;
        u_sampler_view_default_template(&v, t->r, object_format(t));
        t->view = gctx->create_sampler_view(gctx, t->r, &v);
    }
    return t->view;
}

static int is_target(const struct texture *t)
{
    for (unsigned i = 0; i < N10G_TARGETS; i++)         /* v684: a view of a target is the target's memory */
        if (ps.target[i] && t->r == ps.target[i]->r && t->levels == 1)     /* v685 (83.2): another level may be sampled */
            return 1;
    return 0;
}

/* stage s (0 vertex, 1 fragment): constants, textures and samplers of one draw; 0 = done */
static int bind_stage(const struct pipeline *p, const struct n10g_draw *d, int s)
{
    const gl_shader_stage stage = s ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX;
    const struct n10g_bind *bind = s ? d->fbuf : d->vbuf;
    const uint64_t t0 = T_NS();
    static int trim = -1;

    if (trim < 0) {
        const char *e = getenv("N10_TRIM");
        trim = !e || strcmp(e, "0");
    }
    for (unsigned i = 0; i < N10G_SLOTS; i++) {
        struct pipe_constant_buffer cb;
        memset(&cb, 0, sizeof(cb));
        free(ps.copy[s][i]);
        ps.copy[s][i] = NULL;
        if (p->ubos[s] >> i & 1) {
            const struct buffer *o = bind[i].buffer;
            const uint8_t *from = bind[i].bytes;
            size_t len = bind[i].length;
            if (o) {
                if (o->kind != K_BUFFER || bind[i].offset >= o->bytes)
                    return -1;
                len = o->bytes - bind[i].offset;
                from = o->map + bind[i].offset;
            }
            if (!from || !len)
                return -1;              /* a buffer the shader reads is not bound */
            len = MIN2(len, 65536);
            cb.buffer_size = (unsigned)len;
            if (o && !(bind[i].offset & 15)) {
                cb.buffer = o->r;
                cb.buffer_offset = bind[i].offset;
            } else {
                /* v691 (105.2): only what the shader can read is copied; a computed offset (need 0) stays as it was */
                if (trim && p->need[s][i])
                    len = MIN2(len, p->need[s][i]);
                cb.buffer_size = (unsigned)len;
                counted[N10G_UB]++;
                counted[N10G_UB_BYTES] += len;
                counted[N10G_UB_COMPUTED] += !p->need[s][i];
                if (!(ps.copy[s][i] = calloc(1, (len + 15) & ~(size_t)15)))
                    return -1;
                memcpy(ps.copy[s][i], from, len);
                cb.user_buffer = ps.copy[s][i];
            }
        }
        gctx->set_constant_buffer(gctx, stage, i, false, cb.buffer_size ? &cb : NULL);
    }
    counted[N10G_NS_UBO] += T_NS() - t0;

    if (p->textures[s]) {
        const uint64_t tx0 = T_NS();        /* v707 */
        struct pipe_sampler_view *views[N10G_SLOTS];
        void *samplers[N10G_SLOTS];
        const unsigned n = p->textures[s];
        for (unsigned i = 0; i < n; i++) {
            struct texture *t = s ? d->ftex[i] : d->vtex[i];
            const struct sampler *m = s ? d->fsmp[i] : d->vsmp[i];
            if (!t && p->constant[s][i])            /* v679: softpipe samples the unit's own texture */
                t = s ? d->ftex[p->constant_texture[s][i]] : d->vtex[p->constant_texture[s][i]];
            const int three = p->three[s] >> i & 1;
            if (t && t->kind == K_TEXTURE)
                t->used = 1;                                    /* v738 */
            if (!t)
                t = three ? ps.blank3 : ps.blank;
            else if (t->kind == K_TEXTURE && (t->depth != 0) != three)     /* v689: the dimension is part of the instruction */
                t = three ? ps.blank3 : ps.blank;
            if (t->kind != K_TEXTURE || is_target(t) || (m && m->kind != K_SAMPLER) || !(views[i] = view_of(t)))
                return -1;
            if (m && m->kind == K_SAMPLER && !m->cso)        /* v680: made again after a lost context */
                ((struct sampler *)(s ? d->fsmp[i] : d->vsmp[i]))->cso = sampler_cso(&m->desc);
            samplers[i] = p->constant[s][i] ? p->constant[s][i] : m ? m->cso : ps.plain;
        }
        gctx->set_sampler_views(gctx, stage, 0, n, 0, false, views);
        gctx->bind_sampler_states(gctx, stage, 0, n, samplers);
        counted[N10G_NS_TEX] += T_NS() - tx0;
    }
    return 0;
}

/* 1 = drawn (or nothing to draw), 0 = refused */
static int one_draw(const struct n10g_draw *d)
{
    static const enum mesa_prim prims[] = { MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_STRIP, MESA_PRIM_TRIANGLES,
                                            MESA_PRIM_TRIANGLE_STRIP };
    struct pipeline *p = d->pipeline;
    const struct { uint32_t width, height; } size = { ps.width, ps.height }, *target = &size;

    if (!p || p->kind != K_PIPELINE || d->primitive >= ARRAY_SIZE(prims) || !pipeline_built(p))
        return 0;
    /* v682 (71.2 item 9): a pipeline made for another format of an attachment is not drawn */
    for (unsigned t = 0; ps.used > 1 && t < N10G_TARGETS; t++)
        if (p->formats[t] && ps.target[t] && ps.target[t]->format != p->formats[t])
            return 0;
    if (!d->count || !d->instances)
        return 1;
    if (d->count > 1u << 22 || d->instances > 1u << 16 || d->start > 1u << 22 || d->base_instance > 1u << 16)
        return 0;

    struct pipe_scissor_state sc = { 0, 0, target->width, target->height };
    if (d->has_scissor) {
        const uint32_t x = MIN2(d->scissor[0], target->width), y = MIN2(d->scissor[1], target->height);
        sc.minx = x;
        sc.miny = y;
        sc.maxx = x + MIN2(d->scissor[2], target->width - x);
        sc.maxy = y + MIN2(d->scissor[3], target->height - y);
        if (sc.minx >= sc.maxx || sc.miny >= sc.maxy)
            return 1;
    }

    struct pipe_draw_info info;
    struct pipe_draw_start_count_bias dc;
    memset(&info, 0, sizeof(info));
    memset(&dc, 0, sizeof(dc));
    info.mode = prims[d->primitive];
    info.instance_count = d->instances;
    info.start_instance = d->base_instance;
    dc.start = d->start;
    dc.count = d->count;

    /* the highest vertex that will be fetched */
    int64_t top = (int64_t)d->start + d->count - 1;
    if (d->index) {
        const struct buffer *ib = d->index;
        const uint32_t size = d->index_size;
        if (ib->kind != K_BUFFER || (size != 2 && size != 4) || d->index_offset % size ||
            d->index_offset + (uint64_t)d->count * size > ib->bytes)
            return 0;
        const int restart = d->primitive == 2 || d->primitive == 4;
        const uint32_t cut = size == 2 ? 0xffffu : 0xffffffffu;
        uint32_t low = ~0u, high = 0;
        const uint64_t t0 = T_NS();
        for (uint32_t k = 0; k < d->count;) {       /* v691 (105.3): the buffer is write combined: read it in pieces */
            uint8_t piece[256];
            const uint32_t m = MIN2(d->count - k, (uint32_t)sizeof(piece) / size);

            memcpy(piece, ib->map + d->index_offset + (size_t)k * size, (size_t)m * size);
            for (uint32_t j = 0; j < m; j++) {
                uint32_t v = 0;
                memcpy(&v, piece + j * size, size);
                if (restart && v == cut)
                    continue;
                low = MIN2(low, v);
                high = MAX2(high, v);
            }
            k += m;
        }
        counted[N10G_NS_INDEX] += T_NS() - t0;
        if (low > high)
            return 1;
        if (high > 1u << 22 || (int64_t)low + d->base_vertex < 0)
            return 0;
        top = (int64_t)high + d->base_vertex;
        info.index_size = size;
        info.index.resource = ib->r;
        info.index_bounds_valid = true;
        info.min_index = low;
        info.max_index = high;
        info.primitive_restart = restart;
        info.restart_index = cut;
        dc.start = d->index_offset / size;
        dc.index_bias = d->base_vertex;
    }

    /* every attribute fetch stays inside its buffer: outside it the GPU would fault */
    struct pipe_resource *temporary[N10G_SLOTS] = { NULL };
    struct pipe_vertex_buffer vb[N10G_SLOTS];
    size_t have[N10G_SLOTS];
    memset(vb, 0, sizeof(vb));
    for (unsigned i = 0; i < p->nvb; i++) {
        const struct n10g_bind *b = &d->vbuf[p->vb_metal[i]];
        const struct buffer *o = b->buffer;
        if (o) {
            if (o->kind != K_BUFFER || b->offset >= o->bytes)
                return 0;
            have[i] = o->bytes - b->offset;
        } else if (b->bytes && b->length && b->length <= 65536) {
            have[i] = b->length;
        } else {
            return 0;
        }
    }
    for (unsigned i = 0; i < p->nattr; i++) {
        const uint64_t last = p->attr[i].step == 0 ? 0 : p->attr[i].step == 1 ? (uint64_t)top
                              : d->base_instance + (d->instances - 1) / p->attr[i].rate;
        if (p->attr[i].size && last * p->attr[i].stride + p->attr[i].offset + p->attr[i].size > have[p->attr[i].slot])
            return 0;
    }

    if (bind_stage(p, d, 0) || bind_stage(p, d, 1))
        return 0;

    for (unsigned i = 0; i < p->nvb; i++) {
        const struct n10g_bind *b = &d->vbuf[p->vb_metal[i]];
        const struct buffer *o = b->buffer;
        if (o) {
            pipe_resource_reference(&vb[i].buffer.resource, o->r);      /* the driver takes the reference */
            vb[i].buffer_offset = b->offset;
        } else {
            counted[N10G_TMP]++;
            temporary[i] = buffer_resource(b->length, 0);
            CHECK(temporary[i]);
            pipe_buffer_write(gctx, temporary[i], 0, b->length, b->bytes);
            pipe_resource_reference(&vb[i].buffer.resource, temporary[i]);
        }
    }
    const uint64_t st0 = T_NS();            /* v707 */
    gctx->set_vertex_buffers(gctx, p->nvb, p->nvb ? vb : NULL);
    gctx->bind_vertex_elements_state(gctx, p->ve);
    gctx->bind_blend_state(gctx, p->blend);
    gctx->bind_vs_state(gctx, p->vs);
    gctx->bind_fs_state(gctx, p->fs);
#ifndef N10_HOSTSW
    n10_comp_tag = p->hash[1];              /* v735: a compile at this draw is listed under it */
    n10_comp_draw = 1;
#endif

    float w = target->width, h = target->height, x = 0, y = 0, near = 0, far = 1;
    if (d->has_viewport) {
        x = d->viewport[0];
        y = d->viewport[1];
        w = d->viewport[2];
        h = d->viewport[3];
        near = d->viewport[4];
        far = d->viewport[5];
    }
    struct pipe_viewport_state vp;
    memset(&vp, 0, sizeof(vp));
    vp.scale[0] = w / 2.0f;
    vp.translate[0] = x + w / 2.0f;
    vp.scale[1] = -h / 2.0f;                /* Metal: y up in clip space, row 0 at the top */
    vp.translate[1] = y + h / 2.0f;
    vp.scale[2] = far - near;
    vp.translate[2] = near;
    vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
    vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
    vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
    vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
    gctx->set_viewport_states(gctx, 0, 1, &vp);
    gctx->set_scissor_states(gctx, 0, 1, &sc);
    const uint64_t dv0 = T_NS();
    counted[N10G_NS_STATE] += dv0 - st0;
    gctx->draw_vbo(gctx, &info, 0, NULL, &dc, 1);
    counted[N10G_NS_VBO] += T_NS() - dv0;
    counted[N10G_DRAW]++;

    for (unsigned i = 0; i < p->nvb; i++)
        pipe_resource_reference(&temporary[i], NULL);
    return 1;
}

static void unbind(void)
{
    static void *none[N10G_SLOTS];

    for (int s = 0; s < 2; s++) {
        const gl_shader_stage stage = s ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX;
        for (unsigned i = 0; i < N10G_SLOTS; i++) {
            gctx->set_constant_buffer(gctx, stage, i, false, NULL);
            free(ps.copy[s][i]);
            ps.copy[s][i] = NULL;
        }
        gctx->set_sampler_views(gctx, stage, 0, 0, N10G_SLOTS, false, NULL);
        gctx->bind_sampler_states(gctx, stage, 0, N10G_SLOTS, none);
    }
    gctx->set_vertex_buffers(gctx, 0, NULL);
    gctx->bind_vs_state(gctx, NULL);
    gctx->bind_fs_state(gctx, NULL);
    gctx->bind_vertex_elements_state(gctx, NULL);
    gctx->bind_blend_state(gctx, NULL);
}

/*
 * v680 (design 62.2): after a failed pass the context is destroyed and a new one made on the same screen, at most three times in a
 * process. Buffers and textures belong to the screen and survive; a buffer's persistent pointer is the resource's own memory and does
 * not move when its transfer goes. Views, samplers and pipeline states are made again at their next use.
 */
static unsigned rebuilds;

static void context_again(void)
{
    char text[96];

#ifndef N10_HOSTSW
    (void)n10_drm_drain();              /* v695 (119.3): no job of the old context is left queued */
#endif
    flush_later();                      /* v692 (109.3): an error path empties the list with the sync done */
#ifndef N10_HOSTSW
    (void)n10_drm_take();
#endif

    if (rebuilds >= 3) {
        snprintf(text, sizeof(text), "N680G context lost: rebuild limit");
    } else {
        rebuilds++;
        counted[N10G_REBUILD] = rebuilds;
        for (struct head *h = objects.next; h != &objects; h = h->next) {
            if (h->kind == K_BUFFER && ((struct buffer *)h)->t) {
                gctx->buffer_unmap(gctx, ((struct buffer *)h)->t);
                ((struct buffer *)h)->t = NULL;
            } else if (h->kind == K_TEXTURE) {
                pipe_sampler_view_reference(&((struct texture *)h)->view, NULL);
            } else if (h->kind == K_SAMPLER && ((struct sampler *)h)->cso) {
                gctx->delete_sampler_state(gctx, ((struct sampler *)h)->cso);
                ((struct sampler *)h)->cso = NULL;
            } else if (h->kind == K_PIPELINE) {
                pipeline_drop((struct pipeline *)h);
            }
        }
#ifndef N10_HOSTSW
        for (struct map_call *m = maps_open; m; m = m->next)        /* v738: before the context that owns the transfers goes */
            if (m->tr) {
                gctx->texture_unmap(gctx, m->tr);
                m->tr = NULL;
            }
#endif
        if (ps.plain)
            gctx->delete_sampler_state(gctx, ps.plain);
        ps.plain = NULL;
        if (ps.blank)
            (void)release_run(ps.blank);
        ps.blank = NULL;
        if (ps.blank3)
            (void)release_run(ps.blank3);
        ps.blank3 = NULL;
        gctx->destroy(gctx);
#ifndef N10_HOSTSW
        tc_flush();                     /* v739: after the releases above */
        n10_bo_evict_all();             /* v691: no busy check in the stand-in: after a lost job the new context takes no kept buffer */
        n10_drm_nomem = 0;              /* before the create: a failed allocation inside it must stay seen */
#endif
        gctx = gpu->context_create(gpu, NULL, 0);
#ifndef N10_HOSTSW
        if (gctx && n10_drm_nomem)
            gctx = NULL;                /* made without all its memory: a failed rebuild (not destroyed: it may be half made) */
#endif
        if (gctx)
            failed_before = 0;
        snprintf(text, sizeof(text), "N680G context %s n=%u", gctx ? "made again" : "lost: no new one", rebuilds);
    }
    if (sayer)
        sayer(text);
    else
        fprintf(stderr, "%s\n", text);
}

struct pass_call { struct n10g_pass *p; int result; };

/*
 * v692 (gpu-port 109.3): between n10g_begin and n10g_end a surface the GPU drew into is synced for the CPU once, at the end. The list and the
 * textures' flags belong to the worker thread. N10_SYNC=0: every pass syncs before and after, as before.
 */
static struct {
    uint32_t open, n, gen;            /* v693: gen counts n10g_begin and n10g_end */
    struct texture *t[64];
    uint64_t mark[64];                /* v740: not 0: left behind by a command buffer, synced when its jobs up to here have ended */
} later;
static uint32_t live_forced;           /* v693: C47 (e) */

#ifndef N10_HOSTSW
/*
 * v739 (gpu-port 279.8 items 2, 3). With "gpu fast3" the wait is for the jobs up to the last one that uses the surface, and a surface of
 * 1 MB or more is cleaned here by address on 4 threads (DC CIVAC reaches every CPU's caches; each thread ends with its own DSB SY, and the
 * caller comes back only when all have: every line is done before the next job is submitted). The kernel then only keeps its books.
 * Off: as before, the whole queue and the kernel's loop.
 */
#define N10_CLEAN_MIN   (1u << 20)
#ifdef __aarch64__
struct clean_call { uintptr_t base; size_t lines; };           /* of 64 bytes, the line of every core of this CPU */

static void clean_run(void *arg, size_t k)
{
    const struct clean_call *c = arg;

    for (size_t i = c->lines * k / 4u, end = c->lines * (k + 1u) / 4u; i < end; i++)
        __asm__ volatile("dc civac, %0" : : "r"(c->base + i * 64u) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}
#endif

static void surf_sync(struct texture *t, uint32_t dir)
{
    const int fast = fast3_on();
    const uint64_t t0 = now_ns();

    n10_drm_surf_wait(t->surface, !fast);
    const uint64_t t1 = now_ns();

#ifdef __aarch64__
    const uint64_t bytes = fast && t->cpu ? n10_drm_surf_bytes(t->surface) : 0;

    if (bytes >= N10_CLEAN_MIN) {
        struct clean_call c = { (uintptr_t)t->cpu, (size_t)(bytes / 64u) };

        ST3(c4_n, 1u);
        __asm__ volatile("dsb sy" : : : "memory");
        dispatch_apply_f(4u, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &c, clean_run);
        dir |= N10_SURF_CLEANED;
    }
#endif
    (void)n10_drm_surf_sync(t->surface, dir);
    ST3(sync_n, 1u);
    ST3(wait_ns, t1 - t0);
    ST3(clean_ns, now_ns() - t1);
}

static int old_sync(void)
{
    static int old = -1;

    if (old < 0) {
        const char *e = getenv("N10_SYNC");
        old = e && !strcmp(e, "0");
    }
    return old;
}

static void after_sync(struct texture *t)
{
    surf_sync(t, N10_SURF_AFTER_GPU);                          /* v695: waits for a queued job that uses the surface */
    t->synced = n10_drm_queue_bad ? 0 : t->seeded;            /* v695: seeded and drawn count only after good jobs */
    t->mine = n10_drm_queue_bad ? 0 : t->drawn;
}
#endif

#ifndef N10_HOSTSW
static void later_off(uint32_t i)
{
    later.n--;
    later.t[i] = later.t[later.n];
    later.mark[i] = later.mark[later.n];
}
#endif

static void flush_later(void)
{
#ifndef N10_HOSTSW
    if (later.n) {
        const uint64_t t0 = now_ns();

        for (uint32_t i = 0; i < later.n; i++)
            after_sync(later.t[i]);
        later.n = 0;
        sync_ns += now_ns() - t0;
    }
#endif
}

/* v703 (gpu-port 160.1): a released surface texture is synced and taken off the list alone (a display surface drawn before stays, and
 * its copy is still asked for) */
static void drop_later(struct texture *t)
{
#ifndef N10_HOSTSW
    for (uint32_t i = 0; i < later.n; i++)
        if (later.t[i] == t) {
            t->cpu = NULL;              /* v739: a released texture: the kernel's own loop, which holds the memory */
            after_sync(t);
            later_off(i);
            return;
        }
#else
    (void)t;
#endif
}

#ifndef N10_HOSTSW
/* the GPU has drawn into this surface; seeded and seed are set by the caller */
static void after_gpu(struct texture *t)
{
    t->synced = 0;
    t->mine = 0;
    if (!old_sync() && __atomic_load_n(&later.open, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < later.n; i++)
            if (later.t[i] == t) {
                later.mark[i] = 0;      /* v740: this command buffer's again */
                return;
            }
        if (later.n < 64u) {
            later.mark[later.n] = 0;
            later.t[later.n++] = t;
            return;
        }
    }
    const uint64_t t0 = now_ns();

    after_sync(t);
    sync_ns += now_ns() - t0;
}

static int seed_of(const struct n10g_pass *p, const void *texture, uint32_t *seed)
{
    for (uint32_t i = 0; i < p->nseeds; i++)
        if (p->seeded[i] == texture) {
            *seed = p->seeds[i];
            return 1;
        }
    return 0;
}
#endif

struct wait_call { const void *a, *b; };

static void *wait_run(void *arg)
{
#ifndef N10_HOSTSW
    const struct wait_call *c = arg;

    n10_drm_wait_maps(c->a, c->b);
#else
    (void)arg;
#endif
    return NULL;
}

/* v729 (gpu-port 266 item 2): before a CPU copy between two buffers: only the jobs that use them */
__attribute__((visibility("default"))) void n10g_wait_buffers(const void *a, const void *b)
{
    struct wait_call c = { a, b };

    (void)on_thread(wait_run, &c);
}

static void *drain_run(void *arg)
{
    (void)arg;
#ifndef N10_HOSTSW
    if (n10_drm_place == N10_PW_OTHER)
        n10_drm_place = N10_PW_DRAIN;
    (void)n10_drm_drain();
    if (n10_drm_place == N10_PW_DRAIN)
        n10_drm_place = N10_PW_OTHER;
#endif
    flush_later();
    return NULL;
}

#ifndef N10_HOSTSW
static void scanout(void);              /* v699: with the blit code */
/* v703 (160.2): the last grant allowed the queued copy (op 15); this command buffer's copy was taken that way; scanout() already ran */
static uint32_t l3_live, l3_taken;
static int l3_scanned;
static uint64_t l3_prev;                /* the jobs up to here belong to earlier command buffers */

static void *end_run(void *arg)
{
    if (!l3_scanned)
        scanout();
    l3_scanned = 0;
#ifndef N10_HOSTSW
    n10_drm_place = later.n ? N10_PW_END2 : N10_PW_END;     /* v728: a second drawn surface is left behind */
#endif
    (void)drain_run(NULL);
#ifndef N10_HOSTSW
    n10_drm_place = N10_PW_OTHER;
#endif
    const uint64_t from = l3_prev;
    l3_prev = n10_drm_mark();
    (void)n10_drm_take();
    if (n10_drm_bad_after(from)) {      /* v708: this buffer's jobs only */
        *(int *)arg = 1;
        failed_before = 1;
        context_again();
    }
    return NULL;
}

/* inside n10g_begin/n10g_end a pass's fence wait only flushes: the next pass's jobs are queued behind */
static void finish_queued(void)
{
    n10_drm_flush_only = __atomic_load_n(&later.open, __ATOMIC_ACQUIRE) ? 1u : 0u;
    finish_frame(gctx);
    n10_drm_flush_only = 0;
}
#else
#define finish_queued() finish_frame(gctx)
#endif

/* v703: 1 = the kernel takes queued copies ("gpu l3 on"): the queue ends its command buffers with n10g_end_later */
__attribute__((visibility("default"))) uint32_t n10g_l3(void)
{
#ifndef N10_HOSTSW
    return __atomic_load_n(&l3_live, __ATOMIC_ACQUIRE);
#else
    return 0;
#endif
}

#ifndef N10_HOSTSW
/* v703 (160.4): a command buffer over 50 ms: what was made meanwhile (buffers, shader compiles). 24 lines per process.
 * v734 (gpu-port 273.1 3): from 20 ms while an "fps on" window runs (op 19 place 255 asks for its number), 16 lines a window; map calls apart */
static __thread uint64_t cb_t0, cb_slow[6], cb_map, cb_maps, cb_map_kb;

/* v738: op 19 place 255: out[0] = the "fps on" window, out[1] = the switches: low 2 bits "gpu lockfree" (2 = off), bit 2 "gpu fast3"
 * off; v740: bit 3 free memory low, bit 4 "gpu keepbig" off; out[2] = the front app's pid. Asked at most every 50 ms. */
static uint32_t win_now, lockfree_now = 1u, fast3_now = 1u;

static uint32_t window_now(int *lockfree)
{
    static uint64_t asked;
    const uint64_t now = now_ns();

    if (now - __atomic_load_n(&asked, __ATOMIC_RELAXED) >= 50000000u) {
        uint64_t in[2] = { 19, 255 }, out[10] = { 0 };

        __atomic_store_n(&asked, now, __ATOMIC_RELAXED);
        if (!n10k_call(N10_SEL_SWITCH, in, 2, out, 10)) {
            __atomic_store_n(&win_now, (uint32_t)out[0], __ATOMIC_RELAXED);
            __atomic_store_n(&lockfree_now, (out[1] & 3u) == 2u ? 0u : 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&fast3_now, out[1] & 4u ? 0u : 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&low_now, out[1] & 8u ? 1u : 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&keepbig_now, out[1] & 16u ? 0u : 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&front_now, (uint32_t)out[2], __ATOMIC_RELAXED);
            __atomic_store_n(&op19_ok, 1u, __ATOMIC_RELAXED);
        }
    }
    if (lockfree)
        *lockfree = (int)__atomic_load_n(&lockfree_now, __ATOMIC_RELAXED);
    return __atomic_load_n(&win_now, __ATOMIC_RELAXED);
}

static int lockfree_on(void)
{
    int on = 1;

    (void)window_now(&on);
    return on;
}

static int fast3_on(void)
{
    (void)window_now(NULL);
    return (int)__atomic_load_n(&fast3_now, __ATOMIC_RELAXED);
}

static int keepbig_on(void)
{
    (void)window_now(NULL);
    return __atomic_load_n(&op19_ok, __ATOMIC_RELAXED) && __atomic_load_n(&keepbig_now, __ATOMIC_RELAXED);
}

/* v738 (gpu-port 278.5 item 7): when a window has ended, who held the library's lock in it: calls and time in 0.1 ms by kind
 * (buffer, texture, write, read, release, pipeline, pass, other), and the longest hold with its kind */
static void hold_line(void)
{
    static uint32_t window;
    const uint32_t w = window_now(NULL);
    uint64_t ns[KD_N], longest;
    uint32_t n[KD_N], kind, was, pn[7];
    uint64_t pns[7];
    char text[160];

    pthread_mutex_lock(&hold.lk);
    was = window;
    if (w == was) {
        pthread_mutex_unlock(&hold.lk);
        return;
    }
    window = w;
    if (!was)
        memset(&st3, 0, sizeof(st3));
    memcpy(ns, hold.ns, sizeof(ns));
    memcpy(n, hold.n, sizeof(n));
    longest = hold.longest;
    kind = hold.kind;
    memset(hold.ns, 0, sizeof(hold.ns));
    memset(hold.n, 0, sizeof(hold.n));
    hold.longest = 0;
    memcpy(pns, part.ns, sizeof(pns));
    memcpy(pn, part.n, sizeof(pn));
    memset(&part, 0, sizeof(part));
    pthread_mutex_unlock(&hold.lk);
    if (!was)
        return;
#define M(i) (uint32_t)(ns[i] / 100000u)
    snprintf(text, sizeof(text), "N738H w=%u n=%u,%u,%u,%u,%u,%u,%u,%u t=%u,%u,%u,%u,%u,%u,%u,%u max=%u/%u", was, n[0], n[1], n[2], n[3], n[4],
             n[5], n[6], n[7], M(0), M(1), M(2), M(3), M(4), M(5), M(6), M(7), (uint32_t)(longest / 100000u), kind);
#undef M
    note(text);
    /* v739 (item 7): small textures from the cache and new (count/time), surface syncs (count/wait/clean); times in 0.1 ms */
#define X(f) (unsigned long long)__atomic_exchange_n(&st3.f, 0u, __ATOMIC_RELAXED)
    const unsigned long long hn = X(hit_n), ht = X(hit_ns), mn = X(miss_n), mt = X(miss_ns), sn = X(sync_n), wt = X(wait_ns), ct = X(clean_ns);

    const unsigned long long bh = X(big_n), bm = X(big_miss), c4 = X(c4_n), in = X(imp_n), ia = X(imp_again);

    snprintf(text, sizeof(text), "N739C w=%u hit=%llu/%llu miss=%llu/%llu sync=%llu/%llu/%llu c4=%llu imp=%llu/%llu big=%llu/%llu", was, hn,
             ht / 100000u, mn, mt / 100000u, sn, wt / 100000u, ct / 100000u, c4, in, ia, bh, bm);
#undef X
    note(text);
    /* count/0.1 ms: o= leave, finish, rest; t= surface import, view, full-screen, rest */
#define P(i) pn[i], (uint32_t)(pns[i] / 100000u)
    snprintf(text, sizeof(text), "N740H w=%u o=%u/%u,%u/%u,%u/%u t=%u/%u,%u/%u,%u/%u,%u/%u", was, P(0), P(1), P(2), P(3), P(4), P(5), P(6));
#undef P
    note(text);
}

/* v729 (gpu-port 266 item 3): the waits for the GPU by place, as totals (op 19, backboardd only); the kernel prints them per fps window */
static void waits_line(void)
{
#ifndef N10_HOSTSW
    static uint32_t sent[N10_PW_N];
    static int refused;

    for (uint32_t i = 0; i < N10_PW_N && !__atomic_load_n(&refused, __ATOMIC_RELAXED); i++) {
        const uint64_t ms = n10_drm_pw_ns[i] / 1000000u;
        const uint32_t k = n10_drm_pw_n[i];
        uint64_t in[2] = { 19, i | (uint64_t)k << 8 | ms << 40 }, out[10] = { 0 };

        if (k == sent[i])
            continue;
        sent[i] = k;
        if (n10k_call(N10_SEL_SWITCH, in, 2, out, 10))
            __atomic_store_n(&refused, 1, __ATOMIC_RELAXED);
    }
#endif
}

static void cb_end(void)
{
    static uint32_t lines, window, in_window;
    const uint64_t us = (now_ns() - cb_t0) / 1000u;
    uint64_t s[6];
    char text[160];

    hold_line();
    waits_line();
    /* v735 (gpu-port 275.7 item 5): the shaders compiled so far in this process, each once (hash only; d = at a draw) */
    static uint32_t comp_said;
    for (uint32_t i = comp_said; i < n10_comp_listed; i++) {
        snprintf(text, sizeof(text), "N735S i=%u %c h=%08x us=%u", i, n10_comp_list[i].draw ? 'd' : 'c', n10_comp_list[i].tag,
                 n10_comp_list[i].us);
        note(text);
    }
    comp_said = n10_comp_listed;
    if (!cb_t0 || us < 20000u)
        return;
    uint64_t in[2] = { 19, 255 }, out[10] = { 0 };
    const uint32_t w = n10k_call(N10_SEL_SWITCH, in, 2, out, 10) ? 0u : (uint32_t)out[0];    /* refused: not backboardd */
    if (w) {
        if (__atomic_exchange_n(&window, w, __ATOMIC_RELAXED) != w)
            __atomic_store_n(&in_window, 0u, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&in_window, 1u, __ATOMIC_RELAXED) > 16u)
            return;
    } else {
        if (us < 50000u || __atomic_load_n(&lines, __ATOMIC_RELAXED) >= 24u)
            return;
        (void)__atomic_add_fetch(&lines, 1u, __ATOMIC_RELAXED);
    }
    n10_drm_slow(s);
    snprintf(text, sizeof(text), "N703U cb us=%llu wait=%llu bo=%llu/%llu/%lluk comp=%llu/%llu map=%llu/%llu/%lluk/%lluus",
             (unsigned long long)us,
             (unsigned long long)((s[0] - cb_slow[0]) / 1000u), (unsigned long long)(s[2] - cb_slow[2]),
             (unsigned long long)((s[1] - cb_slow[1]) / 1000u), (unsigned long long)((s[3] - cb_slow[3]) / 1024u),
             (unsigned long long)(s[4] - cb_slow[4]), (unsigned long long)((s[5] - cb_slow[5]) / 1000u),
             (unsigned long long)((n10_drm_map_ns - cb_map) / 1000000u), (unsigned long long)(n10_drm_maps - cb_maps),
             (unsigned long long)(n10_drm_map_kb - cb_map_kb), (unsigned long long)(n10_drm_map_max_ns / 1000u));
    note(text);
}
#endif

__attribute__((visibility("default"))) void n10g_begin(void)
{
#ifndef N10_HOSTSW
    cb_t0 = now_ns();
    n10_drm_slow(cb_slow);
    cb_map = n10_drm_map_ns;
    cb_maps = n10_drm_maps;
    cb_map_kb = n10_drm_map_kb;
    n10_drm_map_max_ns = 0;
#endif
    (void)__atomic_add_fetch(&later.gen, 1u, __ATOMIC_ACQ_REL);
    (void)__atomic_add_fetch(&later.open, 1u, __ATOMIC_ACQ_REL);
}

/* v695 (119.3): waits for the queued jobs and syncs what they drew; the first bad status stays for the pass or the end that reports it */
__attribute__((visibility("default"))) void n10g_drain(void)
{
    (void)on_thread(drain_run, &later);
}

/* 0 = every job of this command buffer ended well */
__attribute__((visibility("default"))) int n10g_end(void)
{
    int bad = 0;

    (void)__atomic_add_fetch(&later.gen, 1u, __ATOMIC_ACQ_REL);
    (void)__atomic_sub_fetch(&later.open, 1u, __ATOMIC_ACQ_REL);
#ifndef N10_HOSTSW
    if (__atomic_load_n(&later.n, __ATOMIC_ACQUIRE) || n10_drm_queued() || n10_drm_queue_bad || n10_drm_bad_after(l3_prev))
        (void)on_thread(end_run, &bad);
    cb_end();
#endif
    return bad ? -1 : 0;
}

struct later_call { uint64_t from, mark; uint32_t job; int result; };

#ifndef N10_HOSTSW
/* v702 (L3): on the worker thread; a frame with a drawn surface (later.n) ends here as in n10g_end */
static void *leave_run(void *arg)
{
    struct later_call *c = arg;
    const uint32_t l3 = __atomic_load_n(&l3_live, __ATOMIC_ACQUIRE);

    l3_taken = 0;
    l3_scanned = 0;
    if (l3) {
        scanout();                      /* v703: the copy is queued behind the frame */
        l3_scanned = 1;
    }
    /* v703 (160.2 item 6): with L3 live a buffer without a granted queued copy ends here */
    if ((!later.n || l3) && n10_drm_queued() && !n10_drm_bad_after(l3_prev) && (!l3 || l3_taken)) {
        l3_scanned = 0;
        c->from = l3_prev;
        c->mark = l3_prev = n10_drm_mark();
        c->job = (uint32_t)n10_drm_last_job();
        c->result = 1;
        for (uint32_t i = 0; i < later.n; i++)  /* v740 (280.6 item 3): finish_run syncs them, after the wait without the lock */
            if (!later.mark[i])
                later.mark[i] = c->mark;
    } else {
        int bad = 0;

        (void)end_run(&bad);
        c->result = bad ? -1 : 0;
    }
    return NULL;
}

static void *finish_run(void *arg)
{
    struct later_call *c = arg;

    c->result = n10_drm_wait_to(c->from, c->mark);
    for (uint32_t i = 0; i < later.n;) {
        struct texture *t = later.t[i];

        if (!later.mark[i] || later.mark[i] > c->mark) {
            i++;
            continue;
        }
        later_off(i);
        after_sync(t);
        if (c->result)
            t->synced = t->mine = 0;        /* seeded and drawn count only after good jobs */
    }
    if (c->result) {
        failed_before = 1;
        context_again();
    }
    return NULL;
}
#endif

__attribute__((visibility("default"))) int n10g_end_later(uint64_t *from, uint64_t *mark, uint32_t *job)
{
    struct later_call c = { .result = -1 };

    (void)__atomic_add_fetch(&later.gen, 1u, __ATOMIC_ACQ_REL);
    (void)__atomic_sub_fetch(&later.open, 1u, __ATOMIC_ACQ_REL);
#ifndef N10_HOSTSW
    if (on_thread(leave_run, &c))
        c.result = -1;
    cb_end();
#else
    c.result = 0;
#endif
    *from = c.from;
    *mark = c.mark;
    *job = c.job;
    return c.result;
}

__attribute__((visibility("default"))) int n10g_wait_job(uint32_t job, uint32_t ms)
{
#ifndef N10_HOSTSW
    uint64_t in[2] = { job, ms }, out[4] = { N10_ST_PENDING, 0, 0, 0 };

    if (n10k_call(N10_SEL_WAIT, in, 2, out, 4))     /* not under the library's lock: the next frame is built meanwhile */
        return -1;
    return out[0] == N10_ST_PENDING ? 1 : 0;
#else
    (void)job;
    (void)ms;
    return 0;
#endif
}

__attribute__((visibility("default"))) int n10g_finish(uint64_t from, uint64_t mark)
{
    struct later_call c = { .from = from, .mark = mark, .result = 0 };

#ifndef N10_HOSTSW
    if (on_thread(finish_run, &c))
        c.result = -1;
#endif
    return c.result;
}

__attribute__((visibility("default"))) void n10g_locked(void *texture)
{
    struct texture *t = texture;

    if (t && t->kind == K_TEXTURE)
        __atomic_store_n(&t->mine, 0u, __ATOMIC_RELEASE);
}

__attribute__((visibility("default"))) void n10g_test_live(uint32_t on)
{
    __atomic_store_n(&live_forced, on, __ATOMIC_RELEASE);
}

#ifndef N10_HOSTSW
/* v679 (design 58.5): CPU caches of the pass's surfaces: the target and every sampled one, before the GPU reads or writes */
static void sync_one(const void *texture, uint32_t dir)
{
    struct texture *t = (struct texture *)texture;

    if (t && t->kind == K_TEXTURE && t->surface)
        surf_sync(t, dir);
}

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/*
 * v693 (114.3): nothing to clean when the surface was drawn earlier in this command buffer, was cleaned earlier in it, or, in LIVE, is a target of
 * the display's size that we drew and synced in this LIVE period (there only the GPU writes it). N10_SYNC=0 cleans every time.
 */
static int no_clean(const struct n10g_pass *p, struct texture *t, int target, uint32_t live)
{
    uint32_t seed = 0;

    if (old_sync())
        return 0;
    /* v692 (109.3): we drew it last, synced it, and no CPU lock has written since */
    if (t->synced && seed_of(p, t, &seed) && seed == t->seed)
        return 1;
    if (target && live && __atomic_load_n(&t->mine, __ATOMIC_ACQUIRE) == live && (live == ~0u || (t->width == 1125u && t->height == 2436u)))
        return 1;
    if (!__atomic_load_n(&later.open, __ATOMIC_ACQUIRE))
        return 0;
    for (uint32_t i = 0; i < later.n; i++)
        if (later.t[i] == t)
            return 1;
    return t->cleaned == __atomic_load_n(&later.gen, __ATOMIC_ACQUIRE);
}

/* v691 (105.3): once per surface and pass, not for every texture slot of every draw */
static void sync_once(const struct n10g_pass *p, const void *texture, uint32_t dir, int target, uint32_t live, uint32_t done[64], unsigned *n)
{
    struct texture *t = (struct texture *)texture;

    if (!t || t->kind != K_TEXTURE || !t->surface)
        return;
    for (unsigned i = 0; i < *n; i++)
        if (done[i] == t->surface)
            return;
    if (*n < 64u)
        done[(*n)++] = t->surface;
    if (target)
        t->drawn = live;
    if (no_clean(p, t, target, live)) {
        counted[N10G_SKIP]++;
        return;
    }
    sync_one(t, dir);
    t->cleaned = __atomic_load_n(&later.gen, __ATOMIC_ACQUIRE);
}

static void sync_surfaces(const struct n10g_pass *p, uint32_t dir)
{
    const uint64_t t0 = now_ns();
    const uint32_t forced = __atomic_load_n(&live_forced, __ATOMIC_ACQUIRE), live = forced ? ~0u : p->live;
    uint32_t done[64];
    unsigned n = 0;

    for (unsigned t = 0; t < N10G_TARGETS; t++)
        sync_once(p, ps.target[t], dir, 1, live, done, &n);
    for (uint32_t i = 0; i < p->ndraws; i++)
        for (unsigned s = 0; s < N10G_SLOTS; s++) {
            sync_once(p, p->draws[i].vtex[s], dir, 0, live, done, &n);
            sync_once(p, p->draws[i].ftex[s], dir, 0, live, done, &n);
        }
    sync_ns += now_ns() - t0;
}

/* ---- v679 (design 58.5): a texture over an IOSurface's memory ---- */

static uint32_t refused_stage;          /* v695 (119.1) */

static void *surface_run(void *arg)
{
    struct make_call *c = arg;
    struct texture *o;
    struct pipe_resource t;
    struct winsys_handle wh;
    uint32_t bpp = 0, handle = 0, bpr = 0;
    uint64_t bytes = 0;
    int fd = -1;
    char text[96];
    const enum pipe_format f = format_of(c->format, &bpp);

    {                                       /* v740 (280.6 item 4): the same IOSurface again in this window (64 ids) */
        static uint32_t ids[64], next, window;
        const uint32_t w = window_now(NULL);
        unsigned i = 0;

        if (w != window) {
            window = w;
            memset(ids, 0, sizeof(ids));
        }
        while (i < 64u && ids[i] != (uint32_t)c->bytes)
            i++;
        ST3(imp_n, 1u);
        if (i < 64u)
            ST3(imp_again, 1u);
        else
            ids[next++ % 64u] = (uint32_t)c->bytes;
    }
    refused_stage = 2;
    if ((c->format != 70 && c->format != 80 && c->format != 81 && c->format != 115) || !c->width || !c->height ||
        c->width > 4096 || c->height > 4096 || up() || !(o = calloc(1, sizeof(*o))))
        return NULL;
    if (n10_drm_import((uint32_t)c->bytes, &handle, &bpr, &bytes, &fd)) {
        note("N679G surface import refused by the kernel");
        refused_stage = 3;
        free(o);
        return NULL;
    }
    /* a linear render target of this GPU needs a stride of a multiple of 64 */
    if ((bpr & 63u) || bpr < c->width * bpp || (uint64_t)bpr * c->height > bytes) {
        snprintf(text, sizeof(text), "N679G surface refused: row=%u bytes=%llu for %ux%u", bpr, (unsigned long long)bytes, c->width, c->height);
        note(text);
    } else {
        memset(&t, 0, sizeof(t));
        t.target = PIPE_TEXTURE_2D;
        t.format = f;
        t.width0 = c->width;
        t.height0 = c->height;
        t.depth0 = 1;
        t.array_size = 1;
        t.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR | PIPE_BIND_SHARED;
        memset(&wh, 0, sizeof(wh));
        wh.type = WINSYS_HANDLE_TYPE_FD;
        wh.handle = (unsigned)fd;
        wh.stride = bpr;
        wh.modifier = DRM_FORMAT_MOD_LINEAR;
        o->r = gpu->resource_from_handle(gpu, &t, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    }
    n10_drm_import_end(handle);
    if (!o->r) {
        free(o);
        return NULL;
    }
    o->kind = K_TEXTURE;
    o->width = c->width;
    o->height = c->height;
    o->bpp = bpp;
    o->levels = 1;
    o->format = c->format;
    o->surface = handle;
    listed(o);              /* v681: n10g_release takes it off the list */
    c->result = o;
    return NULL;
}

/* v695 (119.1): once more with every kept buffer given back */
static void *surface_again(void *arg)
{
    struct make_call *c = arg;

    (void)n10_drm_drain();
    tc_flush();
    n10_bo_evict_all();
    (void)surface_run(c);
    note(c->result ? "N695B import retry ok=1" : "N695B import retry ok=0");
    return NULL;
}
#endif

__attribute__((visibility("default"))) uint32_t n10g_refusal(void)
{
#ifdef N10_HOSTSW
    return 2;
#else
    return refused_stage;
#endif
}

__attribute__((visibility("default"))) void *n10g_surface(uint32_t surface, uint32_t format, uint32_t width, uint32_t height)
{
#ifdef N10_HOSTSW
    (void)surface; (void)format; (void)width; (void)height;
    return NULL;
#else
    struct make_call c = { .bytes = surface, .format = format, .width = width, .height = height };
    static uint32_t large[16], nlarge;      /* v724 (250.1 item 5): ids refused for their size: not asked again, nothing drained */

    for (uint32_t i = 0; i < 16u; i++)
        if (surface && __atomic_load_n(&large[i], __ATOMIC_RELAXED) == surface) {
            refused_stage = 3;
            return NULL;
        }
    n10_drm_import_final = 0;
    if (on_thread(surface_run, &c))
        return NULL;
    if (!c.result && n10_drm_import_final) {
        __atomic_store_n(&large[__atomic_fetch_add(&nlarge, 1u, __ATOMIC_RELAXED) % 16u], surface, __ATOMIC_RELAXED);
        return NULL;
    }
    if (!c.result && on_thread(surface_again, &c))
        return NULL;
    return c.result;
#endif
}

static void *pass_run(void *arg)
{
    struct pass_call *c = arg;
    struct n10g_pass *p = c->p;
    static const struct n10g_sampler_desc plain = { .s = 0, .lod_max = 16.0f };

#ifdef N10_HOSTSW
    if (failed_before || up())
        return NULL;
#else
    if (up() || no_room())
        return NULL;
#endif
    const int wanted = test_fault == 1;         /* v692: n10g_test_fault called twice = the second pass from now */
    if (test_fault)
        test_fault--;
#ifndef N10_HOSTSW
    if (wanted)
        n10_drm_break_next = 1;             /* v680 (C12): the pass's fragment job is sent to an unmapped address */
#endif
    /* v682 (71.2 item 3): the attachments of the pass, one size for all */
    ps.used = targets_used();
    ps.width = ps.height = 0;
    uint32_t count = 0;                                 /* highest attachment of the pass or of a pipeline, + 1 */
    for (unsigned t = 0; t < N10G_TARGETS; t++) {
        ps.target[t] = t < ps.used ? p->target[t] : NULL;
        if (!ps.target[t])
            continue;
        if (ps.target[t]->kind != K_TEXTURE || ps.target[t]->depth)     /* v689: no drawing into a 3D texture */
            return NULL;
        ps.target[t]->used = 1;                                 /* v738 */
        ps.level[t] = p->level[t];
        if (ps.level[t] >= ps.target[t]->levels) {
            note("N685G pass refused: a level outside the texture");
            return NULL;
        }
        const uint32_t w = u_minify(ps.target[t]->width, ps.level[t]), h = u_minify(ps.target[t]->height, ps.level[t]);

        if (ps.width && (w != ps.width || h != ps.height)) {
            note("N682G pass refused: attachments of two sizes");
            return NULL;
        }
        ps.width = w;
        ps.height = h;
        count = t + 1;
    }
    if (!ps.width)
        return NULL;
    for (uint32_t i = 0; i < p->ndraws; i++) {
        const struct pipeline *q = p->draws[i].pipeline;

        for (unsigned t = count; q && q->kind == K_PIPELINE && t < ps.used; t++)
            if (q->formats[t])
                count = t + 1;
    }
    if (!ps.blank) {
        static const uint32_t black[2] = { 0, 0 };
        struct pipe_box box;
        ps.blank = texture_new(70, 1, 1, 1);
        ps.plain = sampler_cso(&plain);
        CHECK(ps.blank && ps.plain);
        u_box_2d(0, 0, 1, 1, &box);
        gctx->texture_subdata(gctx, ps.blank->r, 0, PIPE_MAP_WRITE, &box, black, 4, 0);
    }
    if (!ps.blank3) {                       /* v689 (97.3 item 3) */
        static const uint32_t black3 = 0;
        struct pipe_box box;
        ps.blank3 = texture3_new(70, 1, 1, 1);
        CHECK(ps.blank3);
        u_box_3d(0, 0, 0, 1, 1, 1, &box);
        gctx->texture_subdata(gctx, ps.blank3->r, 0, PIPE_MAP_WRITE, &box, &black3, 4, 4);
    }

    const uint64_t pc0 = T_NS();            /* v707 */
    struct pipe_surface *colour[N10G_TARGETS] = { NULL };
    struct pipe_framebuffer_state fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = ps.width;
    fb.height = ps.height;
    fb.nr_cbufs = count;
    for (unsigned t = 0; t < count; t++) {
        struct pipe_surface st;

        if (!ps.target[t])
            continue;
        memset(&st, 0, sizeof(st));
        st.format = object_format(ps.target[t]);
        st.u.tex.level = ps.level[t];
        colour[t] = gctx->create_surface(gctx, ps.target[t]->r, &st);
        CHECK(colour[t]);
        fb.cbufs[t] = colour[t];
    }
    gctx->set_framebuffer_state(gctx, &fb);

    struct pipe_depth_stencil_alpha_state dsa;
    struct pipe_rasterizer_state raster;
    memset(&dsa, 0, sizeof(dsa));
    memset(&raster, 0, sizeof(raster));
    raster.half_pixel_center = 1;
    raster.bottom_edge_rule = 1;
    raster.depth_clip_near = 1;
    raster.depth_clip_far = 1;
    raster.clip_halfz = 1;                      /* Metal's clip space: z from 0 to 1 */
    raster.cull_face = PIPE_FACE_NONE;
    raster.scissor = 1;
    raster.point_size = 1.0f;
    raster.line_width = 1.0f;
    void *dsa_cso = gctx->create_depth_stencil_alpha_state(gctx, &dsa);
    void *raster_cso = gctx->create_rasterizer_state(gctx, &raster);
    gctx->bind_depth_stencil_alpha_state(gctx, dsa_cso);
    gctx->bind_rasterizer_state(gctx, raster_cso);
    gctx->set_sample_mask(gctx, ~0u);

    const uint32_t before = n10_drm_jobs;
#ifndef N10_HOSTSW
    const uint64_t mark0 = n10_drm_mark();  /* v708: jobs before this pass */
#endif
    n10_drm_last_status = N10_ST_DONE;
#ifndef N10_HOSTSW
    sync_surfaces(p, N10_SURF_BEFORE_GPU);
    const uint64_t t0 = now_ns();
#endif
    uint32_t wiped = 0;                 /* v740: dirty targets this pass clears */
    for (unsigned t = 0; t < count; t++)
        if (ps.target[t] && (!p->load[t] || ps.target[t]->dirty)) {
            union pipe_color_union back = { .f = { 0, 0, 0, 0 } };

            if (!p->load[t])
                back = (union pipe_color_union){ .f = { p->clear[t][0], p->clear[t][1], p->clear[t][2], p->clear[t][3] } };
            gctx->clear(gctx, PIPE_CLEAR_COLOR0 << t, NULL, &back, 1.0, 0);
            if (ps.target[t]->dirty)
                wiped |= 1u << t;
            ps.target[t]->dirty = 0;
        }
    counted[N10G_NS_PCHG] += T_NS() - pc0;
    for (uint32_t i = 0; i < p->ndraws; i++)
        p->refused += !one_draw(&p->draws[i]);
    const uint64_t pc1 = T_NS();
    finish_queued();
    p->jobs = n10_drm_jobs - before;
    counted[N10G_PASS]++;
    counted[N10G_JOB] += p->jobs;
    p->status = n10_drm_last_status;
#ifndef N10_HOSTSW
    {   /* v708 (185.1): a job of this command buffer (or of this pass outside one) failed, not the status another buffer left */
        const uint32_t bad = n10_drm_bad_after(__atomic_load_n(&later.open, __ATOMIC_ACQUIRE) ? l3_prev : mark0);

        p->status = bad ? bad : N10_ST_DONE;
    }
#endif
#ifdef N10_HOSTSW
    if (wanted)                             /* the host has no job to break */
        p->status = ~0u;
#else
    (void)wanted;
#endif
    failed_before = p->status != N10_ST_DONE;
    for (unsigned t = 0; wiped && t < count; t++)
        if (failed_before && (wiped >> t & 1u))
            ps.target[t]->dirty = 1;    /* v740: the clear may not have run */
#ifndef N10_HOSTSW
    pass_ns += now_ns() - t0;
    for (unsigned t = 0; t < N10G_TARGETS; t++)
        if (ps.target[t] && ps.target[t]->surface) {
            struct texture *s = ps.target[t];

            s->seeded = (uint32_t)seed_of(p, s, &s->seed);
            after_gpu(s);
        }
    if (!__atomic_load_n(&later.open, __ATOMIC_ACQUIRE))
        (void)n10_drm_take();
    if (no_room() && n10_drm_nomem) {   /* an allocation failed inside this pass: whatever was drawn is not the picture */
        failed_before = 1;
        p->status = ~0u;
    }
#endif

    unbind();
    gctx->bind_depth_stencil_alpha_state(gctx, NULL);
    gctx->bind_rasterizer_state(gctx, NULL);
    gctx->delete_depth_stencil_alpha_state(gctx, dsa_cso);
    gctx->delete_rasterizer_state(gctx, raster_cso);
    memset(&fb, 0, sizeof(fb));
    gctx->set_framebuffer_state(gctx, &fb);
    counted[N10G_NS_PCHG] += T_NS() - pc1;
    for (unsigned t = 0; t < N10G_TARGETS; t++)
        pipe_surface_reference(&colour[t], NULL);
    c->result = failed_before ? -1 : 0;
    if (failed_before) {
        context_again();
#ifndef N10_HOSTSW
        l3_prev = n10_drm_mark();       /* v708: reported by this pass: not again at the end */
#endif
    }
#ifndef N10_HOSTSW
    else if (!__atomic_load_n(&later.open, __ATOMIC_ACQUIRE)) {
        l3_prev = n10_drm_mark();
    }
#endif
    return NULL;
}

__attribute__((visibility("default"))) int n10g_pass(struct n10g_pass *p)
{
    struct pass_call c = { p, -1 };

    p->jobs = 0;
    p->status = ~0u;
    p->refused = 0;
    return on_thread(pass_run, &c) ? -1 : c.result;
}

/* ---- v685 (gpu-port 83.3): mip levels and copies, on the GPU, outside a pass ---- */

struct blit_call {
    struct texture *source, *target;
    uint32_t slevel, sx, sy, w, h, dlevel, dx, dy;
    int mipmaps, result;
    uint32_t scan;                      /* v699: 0 = a copy, else the panel byte order + 1 */
};

static void *blit_run(void *arg)
{
#ifndef N10_HOSTSW
    const uint64_t mark0 = n10_drm_mark();  /* v708: jobs before this blit */
#endif
    struct blit_call *c = arg;
    struct texture *s = c->source, *d = c->target;

    if (!d || d->kind != K_TEXTURE || d->depth || (s && s->kind == K_TEXTURE && s->depth))
        return NULL;
    if (c->mipmaps) {
        if (d->levels == 1) {
            c->result = 0;
            return NULL;
        }
        s = d;
    } else if (!s || s->kind != K_TEXTURE || (c->scan ? s->bpp != 4u || d->bpp != 4u : s->r->format != d->r->format) ||
               !inside(s, c->slevel, c->sx, c->sy, c->w, c->h) ||
               !inside(d, c->dlevel, c->dx, c->dy, c->w, c->h)) {
        note("N685G copy refused: formats or region");
        return NULL;
    }
    c->result = -2;
    s->used = d->used = 1;                                      /* v738 */
#ifdef N10_HOSTSW
    if (failed_before || up())
        return NULL;
#else
    if (up() || no_room())
        return NULL;
#endif
    n10_drm_last_status = N10_ST_DONE;
    if (!undirty(s) || !undirty(d))     /* v740 */
        return NULL;
#ifndef N10_HOSTSW
    if (!c->scan || d->surface) {       /* v699: the panel copy's source was just drawn by the GPU: no CPU line to clean */
        sync_one(s, N10_SURF_BEFORE_GPU);
        sync_one(d, N10_SURF_BEFORE_GPU);
    }
#endif
    int made = 1;

    if (c->mipmaps) {
        const enum pipe_format f = object_format(d);

        if (!gctx->generate_mipmap || !gctx->generate_mipmap(gctx, d->r, f, 0, d->levels - 1, 0, 0))
            made = util_gen_mipmap(gctx, d->r, f, 0, d->levels - 1, 0, 0, PIPE_TEX_FILTER_LINEAR);
    } else {
        struct pipe_blit_info b;

        memset(&b, 0, sizeof(b));
        b.src.resource = s->r;
        b.src.level = c->slevel;
        b.src.format = s->r->format;
        u_box_2d((int)c->sx, (int)c->sy, (int)c->w, (int)c->h, &b.src.box);
        b.dst.resource = d->r;
        b.dst.level = c->dlevel;
        b.dst.format = d->r->format;
        u_box_2d((int)c->dx, (int)c->dy, (int)c->w, (int)c->h, &b.dst.box);
        if (c->scan) {      /* v699: read as BGRA (BGRX reads alpha 1), written in the panel's order */
            b.src.format = c->scan == 3u ? PIPE_FORMAT_B8G8R8X8_UNORM : PIPE_FORMAT_B8G8R8A8_UNORM;
            b.dst.format = c->scan == 1u ? PIPE_FORMAT_B8G8R8A8_UNORM : PIPE_FORMAT_R8G8B8A8_UNORM;
        }
        b.mask = PIPE_MASK_RGBA;
        b.filter = PIPE_TEX_FILTER_NEAREST;
        gctx->blit(gctx, &b);
    }
    finish_queued();
#ifndef N10_HOSTSW
    failed_before = n10_drm_bad_after(__atomic_load_n(&later.open, __ATOMIC_ACQUIRE) ? l3_prev : mark0) != 0;    /* v708 */
#else
    failed_before = n10_drm_last_status != N10_ST_DONE;
#endif
#ifndef N10_HOSTSW
    if (d->surface) {
        d->seeded = 0;
        d->drawn = 0;                   /* v693: a blit keeps no LIVE rule */
        after_gpu(d);
    }
    if (no_room() && n10_drm_nomem)
        failed_before = 1;
#endif
    if (failed_before) {
        context_again();
#ifndef N10_HOSTSW
        l3_prev = n10_drm_mark();
#endif
        return NULL;
    }
#ifndef N10_HOSTSW
    if (!__atomic_load_n(&later.open, __ATOMIC_ACQUIRE)) {
        (void)n10_drm_take();
        l3_prev = n10_drm_mark();
    }
#endif
    c->result = made ? 0 : -1;
    return NULL;
}

/* v695 (119.4): the first six different blits */
static void blit_note(const struct blit_call *c, uint32_t jobs, uint64_t ns)
{
    static uint64_t seen[6];
    const struct texture *d = c->target;
    char text[96];

    if (!d || d->kind != K_TEXTURE)
        return;
    const uint64_t key = 1ull | (uint64_t)(c->mipmaps != 0) << 1 | (uint64_t)d->width << 8 | (uint64_t)d->height << 24 |
                         (uint64_t)d->levels << 40;
    for (unsigned i = 0; i < 6u; i++) {
        if (seen[i] == key)
            return;
        if (!seen[i]) {
            seen[i] = key;
            snprintf(text, sizeof(text), "N695B blit kind=%s %ux%u levels=%u jobs=%u us=%llu", c->mipmaps ? "mips" : "copy", d->width,
                     d->height, d->levels, jobs, (unsigned long long)(ns / 1000u));
            note(text);
            return;
        }
    }
}

static void *blit_timed(void *arg)
{
    const uint64_t t0 = T_NS();
    const uint32_t before = n10_drm_jobs;
#ifndef N10_HOSTSW
    static uint32_t mips, said;
    const struct blit_call *c = arg;
    const int alone = c->mipmaps && mips++ % 16u == 0u && said < 12u;     /* v702 (155.5): every 16th, with the queue empty around it */

    if (alone)
        (void)n10_drm_drain();
    const uint64_t hw0 = n10_drm_hw_us;
#endif

    (void)blit_run(arg);
#ifndef N10_HOSTSW
    if (alone) {
        char text[96];

        (void)n10_drm_drain();
        said++;
        snprintf(text, sizeof(text), "N702M mips n=%u jobs=%u hw=%llu us=%llu", mips, n10_drm_jobs - before,
                 (unsigned long long)(n10_drm_hw_us - hw0), (unsigned long long)((T_NS() - t0) / 1000u));
        note(text);
    }
#endif
    counted[N10G_BLIT]++;
    counted[N10G_JOB] += n10_drm_jobs - before;
    counted[N10G_NS_BLIT] += T_NS() - t0;
    blit_note(arg, n10_drm_jobs - before, T_NS() - t0);
    return NULL;
}

__attribute__((visibility("default"))) int n10g_mipmaps(void *texture)
{
    struct blit_call c = { .target = texture, .mipmaps = 1, .result = -1 };

    return on_thread(blit_timed, &c) ? -2 : c.result;
}

__attribute__((visibility("default"))) int n10g_copy(void *source, uint32_t source_level, uint32_t sx, uint32_t sy, uint32_t w,
                                                     uint32_t h, void *target, uint32_t target_level, uint32_t dx, uint32_t dy)
{
    struct blit_call c = { source, target, source_level, sx, sy, w, h, target_level, dx, dy, 0, -1 };

    return on_thread(blit_timed, &c) ? -2 : c.result;
}

__attribute__((visibility("default"))) int n10g_scan(void *source, void *target, uint32_t mode)
{
    struct blit_call c = { .source = source, .target = target, .w = 1125, .h = 2436, .result = -1, .scan = mode + 1u };

    return mode > 2u || on_thread(blit_timed, &c) ? -2 : c.result;
}

#ifndef N10_HOSTSW
/*
 * v699 (gpu-port 129.2 / 134, L2), in n10g_end on the worker thread: a drawn surface of the display's size goes into the half of the panel
 * buffer the kernel gives (selector 13 op 11; it gives one only in LIVE with "gpu l2 on" and for a surface that was swapped), in the same job
 * queue. After the job has ended the copy is reported (op 12: surface, half, job); if the kernel takes it, the surface's sync for the CPU is
 * left out (the kernel syncs before it reads).
 */
/* v708 (gpu-port 185.1 item 3): the time in the kernel calls of scanout() */
static int sc_call(uint64_t in[2], uint64_t out[10])
{
    const uint64_t t0 = T_NS();
    const int r = n10k_call(N10_SEL_SWITCH, in, 2, out, 10);

    counted[N10G_NS_SCOP] += T_NS() - t0;
    return r;
}

static void scanout_do(void)
{
    static struct texture half[3];              /* v733: the three panel buffers: made once, never released */

    if (n10_drm_bad_after(l3_prev))
        return;
    for (uint32_t i = 0; i < later.n; i++) {
        struct texture *t = later.t[i];
        uint64_t in[2] = { 11, 0 }, out[10] = { 0 };

        if (later.mark[i] || t->width != 1125u || t->height != 2436u || t->bpp != 4u)   /* v740: an earlier buffer's is not shown */
            continue;
        const uint32_t id = n10_drm_surface_id(t->surface);

        in[0] = 11;
        in[1] = id;
        if (sc_call(in, out) || !out[0] || out[0] > 3u || out[5] != 4544u)       /* v733: the kernel's row length */
            continue;
        const uint32_t f = (uint32_t)out[0] - 1u, mode = (uint32_t)out[3];
        const uint32_t l3 = out[4] != 0u;       /* v703 */

        __atomic_store_n(&l3_live, l3, __ATOMIC_RELEASE);
        struct texture *d = &half[f];

        if (!d->r && mode <= 2u) {
            struct pipe_resource r;
            struct winsys_handle wh;
            uint32_t handle = 0;
            int fd = -1;

            if (!n10_drm_adopt((uint32_t)out[1], out[2], 2703ull * 4096u, &handle, &fd)) {
                memset(&r, 0, sizeof(r));
                r.target = PIPE_TEXTURE_2D;
                r.format = mode ? PIPE_FORMAT_R8G8B8A8_UNORM : PIPE_FORMAT_B8G8R8A8_UNORM;
                r.width0 = 1125;
                r.height0 = 2436;
                r.depth0 = 1;
                r.array_size = 1;
                r.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR | PIPE_BIND_SHARED;
                memset(&wh, 0, sizeof(wh));
                wh.type = WINSYS_HANDLE_TYPE_FD;
                wh.handle = (unsigned)fd;
                wh.stride = 4544u;
                wh.modifier = DRM_FORMAT_MOD_LINEAR;
                d->r = gpu->resource_from_handle(gpu, &r, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
                n10_drm_import_end(handle);
                d->kind = K_TEXTURE;
                d->width = 1125;
                d->height = 2436;
                d->bpp = 4;
                d->levels = 1;
            }
        }
        struct blit_call c = { .source = t, .target = d, .w = 1125, .h = 2436, .result = -1, .scan = mode + 1u };

        if (d->r && mode <= 2u) {
            (void)__atomic_add_fetch(&later.open, 1u, __ATOMIC_ACQ_REL);   /* the fence only flushes; end_run takes the status */
            (void)blit_run(&c);
            (void)__atomic_sub_fetch(&later.open, 1u, __ATOMIC_ACQ_REL);
        }
        if (l3 && d->r && mode <= 2u && c.result == 0 && !n10_drm_bad_after(l3_prev)) {
            /* v703 (160.2 item 2): the job stays queued; the kernel waits for it before the flip and syncs before it reads */
            in[0] = 15;
            in[1] = id | f << 16 | n10_drm_last_job() << 32;
            if (!sc_call(in, out) && out[0]) {
                if (later.n && later.t[i] == t) {
                    later_off(i);
                    t->synced = t->seeded;
                    t->mine = t->drawn;
                }
                l3_taken = 1;
                break;
            }
        }
        (void)n10_drm_drain();
        in[0] = 12;
        in[1] = id | f << 16 | (c.result == 0 && !n10_drm_bad_after(l3_prev) ? n10_drm_last_job() : 0) << 32;
        if (!sc_call(in, out) && out[0] && later.n && later.t[i] == t) {
            later_off(i);                       /* no sync: as after_sync without the call */
            t->synced = t->seeded;
            t->mine = t->drawn;
        }
        break;
    }
}

static void scanout(void)
{
    const uint64_t t0 = T_NS(), op0 = counted[N10G_NS_SCOP];
    uint64_t s0[6], s1[6];

    n10_drm_slow(s0);
    scanout_do();
    n10_drm_slow(s1);
    /* without its GPU waits, buffer creates and shader compiles: "emit" has those taken out already */
    counted[N10G_NS_SC] += T_NS() - t0 - (counted[N10G_NS_SCOP] - op0) - (s1[0] - s0[0]) - (s1[1] - s0[1]) - (s1[5] - s0[5]);
}
#endif

__attribute__((visibility("default"))) int n10g_connect(uint32_t connection)
{
#ifdef N10_HOSTSW
    (void)connection;
    return 0;
#else
    return n10k_adopt(connection);
#endif
}

__attribute__((visibility("default"))) uint32_t n10g_opens(void)
{
#ifdef N10_HOSTSW
    return 0;
#else
    return n10k_opens();
#endif
}

__attribute__((visibility("default"))) void n10g_test_fault(void)
{
    if (test_fault < 2)
        test_fault++;
}

__attribute__((visibility("default"))) void n10g_set_say(n10g_say_fn say)
{
    sayer = say;
}

__attribute__((visibility("default"))) void n10g_surface_memory(void *texture, void *base, size_t alloc)
{
#ifdef N10_HOSTSW
    (void)texture; (void)base; (void)alloc;
#else
    struct texture *t = texture;            /* just made: no other thread has it */

    /* the kernel cleans the allocation rounded up to pages, from the surface's base: only exactly that is done here */
    if (t && t->kind == K_TEXTURE && t->surface && base && !((uintptr_t)base & 4095u) &&
        n10_drm_surf_bytes(t->surface) == (((uint64_t)alloc + 4095u) & ~4095ull))
        t->cpu = base;
#endif
}

__attribute__((visibility("default"))) uint32_t n10g_front(void)
{
#ifdef N10_HOSTSW
    return 0;
#else
    (void)window_now(NULL);
    return __atomic_load_n(&front_now, __ATOMIC_RELAXED);
#endif
}

__attribute__((visibility("default"))) void n10g_kinds(uint64_t out[9])
{
    out[0] = own_wcpu;
    for (unsigned i = 0; i < KD_N; i++)
        out[i + 1u] = __atomic_load_n(&kind_ns[i], __ATOMIC_RELAXED);
}

/* v689 (gpu-port 97.1), the calling thread's totals since it started: lock ns, WAIT ns, BO_CREATE ns, buffers, bytes, compiles, compile ns */
__attribute__((visibility("default"))) void n10g_slow(uint64_t out[7])
{
    memcpy(out, mine, sizeof(mine));
}

__attribute__((visibility("default"))) void n10g_counts(uint64_t out[N10G_COUNTS])
{
    memcpy(out, counted, sizeof(counted));
#ifndef N10_HOSTSW
    out[N10G_NS_MAP] = n10_drm_map_ns;
    out[N10G_NS_FREE] = n10_drm_free_ns;
    out[N10G_US_HW] = n10_drm_hw_us;       /* v695 (119.5) */
    out[N10G_QF] = n10_drm_qf_n;           /* v697 (129.3): waits for a full queue */
    out[N10G_NS_QF] = n10_drm_qf_ns;
#endif
}

__attribute__((visibility("default"))) void n10g_times(uint64_t out[2])
{
    out[0] = pass_ns;
    out[1] = sync_ns;
}

__attribute__((visibility("default"))) int n10g_kstats(uint64_t out[4])
{
#ifdef N10_HOSTSW
    memset(out, 0, 4 * sizeof(out[0]));
    return -1;
#else
    uint64_t s[N10_STATS] = { 0 };
    const int r = n10_drm_kstats(s);

    out[0] = s[N10_STAT_LIVE];
    out[1] = s[N10_STAT_PARKED];
    out[2] = s[N10_STAT_TABLES];
    out[3] = n10_drm_creates;
    return r;
#endif
}

__attribute__((visibility("default"))) void n10g_stats(uint32_t *buffers, uint64_t *bytes)
{
    *buffers = n10_drm_live();
    *bytes = n10_drm_bytes();
}

struct survey_call { const void *bc; size_t len; const char *name; n10g_say_fn say; };

static void *survey_run(void *arg)
{
    struct survey_call *c = arg;
    static struct n10air_link link;

    if (up())
        c->say("N678S no GPU");
    else
        n10air_survey(c->bc, c->len, c->name, gpu, &link, c->say);
    return NULL;
}

__attribute__((visibility("default"))) void n10g_survey(const void *bc, size_t len, const char *name, n10g_say_fn say)
{
    struct survey_call c = { bc, len, name, say };

    (void)on_thread(survey_run, &c);
}

#ifndef N10_HOSTSW
/* v738: the kind of a call, for the holder and the time totals */
static unsigned kind_of(void *(*fn)(void *))
{
    if (fn == buffer_run)
        return KD_BUFFER;
    if (fn == texture_run || fn == texture3_run || fn == view_run || fn == surface_run || fn == surface_again)
        return KD_TEXTURE;
    if (fn == copy3_run)
        return KD_WRITE;
    if (fn == copy_placed)
        return copy_kind;
    if (fn == mark_run || fn == map_run || fn == unmap_run)
        return copy_kind;
    if (fn == release_run)
        return KD_RELEASE;
    if (fn == pipeline_run || fn == sampler_run)
        return KD_PIPELINE;
    if (fn == pass_run || fn == blit_timed)
        return KD_PASS;
    return KD_OTHER;
}

/* v740: 0 leave, 1 finish, 2 other rest, 3 surface import, 4 view, 5 full-screen texture, 6 texture rest, -1 none of these */
static int part_of(void *(*fn)(void *), const void *arg)
{
    const unsigned kind = kind_of(fn);

    if (kind == KD_OTHER)
        return fn == leave_run ? 0 : fn == finish_run ? 1 : 2;
    if (kind != KD_TEXTURE)
        return -1;
    if (fn == surface_run || fn == surface_again)
        return 3;
    if (fn == view_run)
        return 4;
    if (fn == texture_run) {
        const struct make_call *m = arg;
        uint32_t bpp = 0;

        (void)format_of(m->format, &bpp);
        if ((uint64_t)m->width * m->height * bpp >= TC_BIG_ONE)
            return 5;
    }
    return 6;
}
#endif
