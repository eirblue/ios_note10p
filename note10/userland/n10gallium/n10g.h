/* v676 / v678 (GPU design 50, 54.1): the C interface of n10mesa.dylib that N10Metal and n10bthelper use (Mesa's panfrost gallium driver
 * over our GPU service, and the AIR translator). Persistent buffers, textures, samplers and pipelines that live in Mesa; a pass is one
 * render pass with all its draws. Every call runs on its own 8 MiB thread, one at a time. Formats, factors, filters and the other numbers
 * are Metal's. */
#ifndef N10G_H
#define N10G_H

#include <stddef.h>
#include <stdint.h>

#define N10G_SLOTS 16u              /* buffers, textures and samplers per stage, vertex attributes */
#define N10G_TARGETS 3u             /* v682 (gpu-port 71.2): colour attachments 0..2 */

typedef void (*n10g_say_fn)(const char *line);

/* v738 (gpu-port 278.5 items 8, 9), totals in ns: [0] the library thread's CPU time for the calling thread's calls; [1..8] the time in the
 * library of all threads (v739, 279.8 item 6) by kind: buffer, texture, write, read, release, pipeline, pass, other */
void n10g_kinds(uint64_t out[9]);

/* v739 (gpu-port 279.8 item 3): where this process has the memory of a surface texture (IOSurfaceGetBaseAddress) and its allocation size;
 * the surface must stay referenced until the texture is released. The library may then clean its CPU cache itself. */
void n10g_surface_memory(void *texture, void *base, size_t alloc);

/* v740 (gpu-port 280.6 item 4): the process of the front app's surfaces as the kernel last saw it (backboardd only), 0 = none */
uint32_t n10g_front(void);

/* mapped persistent and coherent; *contents stays valid until release */
void *n10g_buffer(size_t bytes, void **contents);
/* 2D with 1..floor(log2(max side))+1 levels; format = MTLPixelFormat 70, 71, 80, 81, 115, 55, 10, 1, 30, 43, 23, 25 or 105; height 0 = 1D (one level) */
void *n10g_texture(uint32_t format, uint32_t width, uint32_t height, uint32_t levels);
/* v689 (gpu-port 97.3): 3D, one level, read only, sides 1..64, formats 70, 71, 80, 81, 115; write3: image = bytes per slice (0 allowed for one) */
void *n10g_texture3(uint32_t format, uint32_t width, uint32_t height, uint32_t depth);
int n10g_write3(void *texture, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth, const void *data, size_t row,
    size_t image);
/* v689 (gpu-port 97.1), the calling thread's totals: lock ns, WAIT ns, BO_CREATE ns, buffers, bytes, compiles, compile ns */
void n10g_slow(uint64_t out[7]);
/* v684 (gpu-port 79.1 item 4): the same memory with another format (the same one, 80/81, 70/71, 10/1), else NULL; n10g_release frees it */
void *n10g_view(void *texture, uint32_t format);
/* v679 (design 58.5): a texture over the memory of the IOSurface with this id, mapped in this process; formats 70, 80, 81, 115. n10g_write and
 * n10g_read refuse it: the CPU uses IOSurfaceLock. A pass cleans the caches around the GPU's use. */
void *n10g_surface(uint32_t surface, uint32_t format, uint32_t width, uint32_t height);
/* one level; its size is max(1, width >> level) x max(1, height >> level) */
int n10g_write(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *data, size_t row);  /* 0 = done */
int n10g_read(void *texture, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *data, size_t row);
/* v685 (gpu-port 83.3): run at once, outside a pass; 0 = done, -1 = refused, -2 = the GPU failed. All levels from level 0; a copy
 * needs one format on both sides. */
int n10g_mipmaps(void *texture);
int n10g_copy(void *source, uint32_t source_level, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, void *target, uint32_t target_level,
    uint32_t dx, uint32_t dy);
/* v685 (83.1): use this IOUserClient connection, before any other call; -1 = the library has another one already */
int n10g_connect(uint32_t connection);
uint32_t n10g_opens(void);              /* the connections the library opened itself */

struct n10g_sampler_desc {
    uint32_t min_filter, mag_filter, mip_filter;        /* MTLSamplerMinMagFilter / MipFilter */
    uint32_t s, t, r;                                   /* MTLSamplerAddressMode */
    uint32_t unnormalized;
    float lod_min, lod_max;
};
void *n10g_sampler(const struct n10g_sampler_desc *d);

struct n10g_attribute { uint32_t location, format, offset, buffer, stride, step, rate; };    /* format = MTLVertexFormat */
/* v682: one colour attachment of a pipeline; format 0 = none */
struct n10g_colour { uint32_t format, write_mask, blend, rgb_op, alpha_op, src_rgb, dst_rgb, src_alpha, dst_alpha; };
struct n10g_pipeline_desc {
    const void *vbc, *fbc;                              /* AIR bitcode */
    size_t vlen, flen;
    struct n10g_colour colour[N10G_TARGETS];            /* by attachment */
    uint32_t nattr;                                     /* the vertex descriptor */
    struct n10g_attribute attr[N10G_SLOTS];
};
void *n10g_pipeline(const struct n10g_pipeline_desc *d, char *why, size_t cap);

void n10g_release(void *object);                        /* any of the four */

/* a buffer object, or bytes copied by the caller (setVertexBytes); both NULL = nothing bound */
struct n10g_bind { void *buffer; const void *bytes; uint32_t offset, length; };

struct n10g_draw {
    void *pipeline;
    uint32_t primitive, start, count, instances, base_instance;       /* MTLPrimitiveType; indexed: count indices */
    int32_t base_vertex;
    void *index;                                        /* buffer object, NULL = not indexed */
    uint32_t index_size, index_offset;                  /* 2 or 4; bytes */
    struct n10g_bind vbuf[N10G_SLOTS], fbuf[N10G_SLOTS];        /* by Metal index */
    void *vtex[N10G_SLOTS], *ftex[N10G_SLOTS], *vsmp[N10G_SLOTS], *fsmp[N10G_SLOTS];
    uint32_t has_viewport, has_scissor;
    float viewport[6];                                  /* x, y, width, height, znear, zfar */
    uint32_t scissor[4];                                /* x, y, width, height */
};

struct n10g_pass {
    void *target[N10G_TARGETS];                         /* texture objects by attachment, NULL = none; all of one size */
    uint32_t load[N10G_TARGETS];                        /* 0 = clear to clear[], 1 = keep the content */
    float clear[N10G_TARGETS][4];
    uint32_t level[N10G_TARGETS];                       /* v685: the level drawn into; the pass has that level's size */
    const struct n10g_draw *draws;
    uint32_t ndraws;
    uint32_t jobs, status, refused;                     /* out: GPU jobs, the last job's status (1 = done), draws not made */
    /* v692 (gpu-port 109.3): surface textures of this pass and their IOSurfaceGetSeed; 0 = none, then every one is cleaned before the pass */
    const void *const *seeded;
    const uint32_t *seeds;
    uint32_t nseeds;
    uint32_t live;                      /* v693 (gpu-port 114.3): number of the running LIVE period, 0 = not live */
};
/* v692 (109.3): around a command buffer: the surfaces drawn into are made visible to the CPU once, by n10g_end (or by a failed pass) */
void n10g_begin(void);
int n10g_end(void);              /* v695: -1 = a job of the command buffer failed */
/* v695 (gpu-port 119.3): waits for the queued jobs; a bad status stays for the next pass or end */
void n10g_drain(void);
void n10g_wait_buffers(const void *a, const void *b);                              /* v729 */
/* v693 (114.3): our code took a CPU lock on this surface texture, so it is cleaned again; and C47 (e): the LIVE rule forced on, any size */
void n10g_locked(void *texture);
void n10g_test_live(uint32_t on);
/* v699 (gpu-port 134, L2; C49): the whole of source into target (both of the display's size) in the panel's byte order: 0 = as it is,
 * 1 = red and blue swapped, 2 = swapped and alpha 255 (the kernel's modes); no filter. 0 = done */
int n10g_scan(void *source, void *target, uint32_t mode);
/* 0 = done; returns at once when the GPU failed earlier in this process */
int n10g_pass(struct n10g_pass *p);

/* v691 (gpu-port 105.6): totals since the process started: passes, draws, blits, GPU jobs, buffers made for set...Bytes vertex data, constant
 * copies, those with a computed offset, their bytes; then ns in the thread handover, map, unmap and free, index scan, constants, blits */
enum { N10G_PASS, N10G_DRAW, N10G_BLIT, N10G_JOB, N10G_TMP, N10G_UB, N10G_UB_COMPUTED, N10G_UB_BYTES, N10G_NS_THREAD, N10G_NS_MAP,
       N10G_NS_FREE, N10G_NS_INDEX, N10G_NS_UBO, N10G_NS_BLIT, N10G_SKIP, N10G_US_HW, N10G_QF, N10G_NS_QF,
       /* v707 (gpu-port 178.2): parts of the draw time: binds and shaders; draw_vbo; textures and samplers; vertex and constant copies;
        * pass set-up and end (framebuffer, flush; may hold cache sync time) */
       N10G_NS_STATE, N10G_NS_VBO, N10G_NS_TEX, N10G_NS_PCHG,
       /* v708 (185.1): scanout: its kernel calls op 11 / 12 / 15, and the rest of it; context rebuilds so far (a count, not a time) */
       N10G_NS_SCOP, N10G_NS_SC, N10G_REBUILD, N10G_NS_WCPU, N10G_COUNTS };  /* v692: surface cleans left out */
void n10g_counts(uint64_t out[N10G_COUNTS]);
/* v695 (gpu-port 119.1): where the last n10g_surface that returned NULL was refused: 2 = library, 3 = kernel */
uint32_t n10g_refusal(void);

/*
 * v702 (gpu-port 144.3 item 2, userland part; C52 only): n10g_end without the wait. 1 = the jobs stay queued: n10g_wait_job(job) waits without
 * the library's lock, then n10g_finish(from, mark) takes the frame's result (0, or -1 = one of its jobs failed). 0 / -1 = it ended as n10g_end
 * does (a drawn surface needs the synchronous end). n10g_wait_job: 0 = ended, 1 = still running after ms, -1 = the call failed.
 */
int n10g_end_later(uint64_t *from, uint64_t *mark, uint32_t *job);
uint32_t n10g_l3(void);   /* v703: 1 = the kernel takes queued display copies */
int n10g_wait_job(uint32_t job, uint32_t ms);
int n10g_finish(uint64_t from, uint64_t mark);
/* v680 (C12, host test): the next pass ends with a fault; v692: called twice, the pass after the next one */
void n10g_test_fault(void);
/* v680 (design 62.1): where die() and notes go */
void n10g_set_say(n10g_say_fn say);
/* v680 (design 62.3): nanoseconds spent in passes and in the surfaces' cache work since the process started */
void n10g_times(uint64_t out[2]);
void n10g_stats(uint32_t *buffers, uint64_t *bytes);    /* GPU buffers this process holds */
/* v679: the kernel's counts for the library's connection (live, parked handles, table pages) and the buffers made so far; 0 = done */
int n10g_kstats(uint64_t out[4]);

/* part B, one part per process: 0..5 the gallium scenes, 6 tex2, 7 two textures, 8 the repeats; returns the failures */
int n10g_probe(int part, n10g_say_fn say);
/* one function of a pipeline: what it needs from the translator (vertex first, so the names link) */
void n10g_survey(const void *bc, size_t len, const char *name, n10g_say_fn say);
/* v683: the pipeline's blend state max_rt; built into the host check only */
unsigned n10g_max_rt(const void *pipeline);

#endif
