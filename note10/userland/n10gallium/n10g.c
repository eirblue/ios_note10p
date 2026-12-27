/* v676 (GPU design 50): n10mesa.dylib's interface for the device (n10g.h). Part B is n10gallium_draw.c's scenes on the GPU; parts C1 and
 * C2 are n10g_render and n10g_pipeline. Built with -DN10_DEVICE. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "n10g.h"

static n10g_say_fn sayer;

static void die(int line)
{
    char text[64];

    snprintf(text, sizeof(text), "N676G die line=%d", line);
    if (sayer)
        sayer(text);
    _exit(80);
}
#define CHECK(x) do { if (!(x)) die(__LINE__); } while (0)

#include "n10gallium_draw.c"
#include "n10_gpu_abi.h"

struct nir_shader *n10air_nir(const void *bc, size_t len, struct pipe_screen *screen, char *why, size_t cap);
void n10air_survey(const void *bc, size_t len, const char *name, n10g_say_fn say);

static struct pipe_screen *gpu;
static struct pipe_context *gctx;
static int failed_before;

static int up(void)
{
    static const driOptionDescription options[] = {
#include "gallium/drivers/panfrost/driinfo_panfrost.h"
    };
    static driOptionCache info, cache;

    if (gctx)
        return 0;
    const int fd = n10_drm_open();
    if (fd < 0)
        return -1;
    setenv("PAN_MESA_DEBUG", "linear,noafbc,nocrc,nocache", 1);
    glsl_type_singleton_init_or_ref();
    driParseOptionInfo(&info, options, ARRAY_SIZE(options));
    const struct pipe_screen_config config = { .options = &cache, .options_info = &info };
    gpu = panfrost_create_screen(fd, &config, NULL);
    if (!gpu)
        return -1;
    gctx = gpu->context_create(gpu, NULL, 0);
    return gctx ? 0 : -1;
}

/* ---- every call on its own 8 MiB thread, one at a time ---- */

static int on_thread(void *(*fn)(void *), void *arg)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_attr_t attr;
    pthread_t t;
    int r = -1;

    pthread_mutex_lock(&lock);
    if (!pthread_attr_init(&attr)) {
        if (!pthread_attr_setstacksize(&attr, 8u << 20) && !pthread_create(&t, &attr, fn, arg)) {
            pthread_join(t, NULL);
            r = 0;
        }
        pthread_attr_destroy(&attr);
    }
    pthread_mutex_unlock(&lock);
    return r;
}

/* ---- part B ---- */

struct probe_call { n10g_say_fn say; int result; };

static void *probe_run(void *arg)
{
    struct probe_call *c = arg;
    static uint32_t pixels[REPEATS][SIZE * SIZE];
    char line[112];
    int fails = 0, i;

    sayer = c->say;
    if (up()) {
        c->say("N676G2 open fail");
        c->result = -1;
        return NULL;
    }
    for (i = 0; i < SCENES && !failed_before; i++) {
        const struct n10_cap_scene *s = reference(names[i]);
        const uint32_t before = n10_drm_jobs;

        snprintf(line, sizeof(line), "N676G2 %s start", names[i]);
        c->say(line);
        draw(gctx, i, 1, pixels);
        const unsigned bad = wrong(s, pixels[0]);
        snprintf(line, sizeof(line), "N676G2 %s st=%u jobs=%u/%u px=%u/%u bo=%u", names[i], n10_drm_last_status, n10_drm_jobs - before,
                 s->njob, SIZE * SIZE - bad, SIZE * SIZE, n10_drm_live());
        c->say(line);
        fails += bad != 0 || n10_drm_last_status != N10_ST_DONE;
        failed_before = n10_drm_last_status != N10_ST_DONE;        /* stop after the first GPU fault or job timeout */
    }
    if (!failed_before) {
        const struct n10_cap_scene *s = reference("tri");
        const uint32_t before = n10_drm_jobs, live = n10_drm_live();
        unsigned right = 0;

        draw(gctx, S_TRI, REPEATS, pixels);
        for (unsigned f = 0; f < REPEATS; f++)
            right += wrong(s, pixels[f]) == 0;
        snprintf(line, sizeof(line), "N676G2 rep st=%u ok=%u/%u jobs=%u bo=%u->%u", n10_drm_last_status, right, REPEATS,
                 n10_drm_jobs - before, live, n10_drm_live());
        c->say(line);
        failed_before = n10_drm_last_status != N10_ST_DONE;
        fails += right != REPEATS || failed_before || n10_drm_live() > live + 1;
    }
    snprintf(line, sizeof(line), "N676G2 sum fail=%d run=%d/%d", fails, i, SCENES);
    c->say(line);
    c->result = fails;
    return NULL;
}

__attribute__((visibility("default"))) int n10g_probe(n10g_say_fn say)
{
    struct probe_call c = { say, -1 };

    return on_thread(probe_run, &c) ? -1 : c.result;
}

/* ---- the translator's two entries ---- */

struct pipe_call { const void *vbc, *fbc; size_t vlen, flen; char *why; size_t cap; void *result; };
struct n10g_pipe { void *vs, *fs; };

static void *compile(gl_shader_stage stage, const void *bc, size_t len, char *why, size_t cap)
{
    struct nir_shader *nir = n10air_nir(bc, len, gpu, why, cap);

    if (!nir)
        return NULL;
    if (nir->info.stage != stage) {
        snprintf(why, cap, "wrong stage");
        return NULL;
    }
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir->info.first_ubo_is_default_ubo = true;     /* panfrost asserts it; block 0 (Metal buffer 0) is the pushable one */
    struct pipe_shader_state state;
    memset(&state, 0, sizeof(state));
    state.type = PIPE_SHADER_IR_NIR;
    state.ir.nir = nir;                 /* the driver owns it */
    void *cso = stage == MESA_SHADER_VERTEX ? gctx->create_vs_state(gctx, &state) : gctx->create_fs_state(gctx, &state);
    if (!cso)
        snprintf(why, cap, "driver refused");
    return cso;
}

static void *pipeline_run(void *arg)
{
    struct pipe_call *c = arg;

    if (up()) {
        snprintf(c->why, c->cap, "no GPU");
        return NULL;
    }
    void *vs = compile(MESA_SHADER_VERTEX, c->vbc, c->vlen, c->why, c->cap);
    void *fs = vs ? compile(MESA_SHADER_FRAGMENT, c->fbc, c->flen, c->why, c->cap) : NULL;
    if (!fs)
        return NULL;
    struct n10g_pipe *p = calloc(1, sizeof(*p));
    if (p) {
        p->vs = vs;
        p->fs = fs;
    }
    c->result = p;
    return NULL;
}

__attribute__((visibility("default"))) void *n10g_pipeline(const void *vbc, size_t vlen, const void *fbc, size_t flen, char *why, size_t cap)
{
    struct pipe_call c = { vbc, fbc, vlen, flen, why, cap, NULL };

    if (cap)
        why[0] = 0;
    return on_thread(pipeline_run, &c) ? NULL : c.result;
}

struct survey_call { const void *bc; size_t len; const char *name; n10g_say_fn say; };

static void *survey_run(void *arg)
{
    struct survey_call *c = arg;

    n10air_survey(c->bc, c->len, c->name, c->say);
    return NULL;
}

__attribute__((visibility("default"))) void n10g_survey(const void *bc, size_t len, const char *name, n10g_say_fn say)
{
    struct survey_call c = { bc, len, name, say };

    (void)on_thread(survey_run, &c);
}

/* ---- render: clear or load, one triangle list, read back ---- */

struct render_call { struct n10g_draw *d; int result; };

static void bind_constants(gl_shader_stage stage, unsigned slot, struct pipe_resource *r, uint32_t bytes)
{
    struct pipe_constant_buffer cb;

    memset(&cb, 0, sizeof(cb));
    cb.buffer = r;
    cb.buffer_size = bytes;
    gctx->set_constant_buffer(gctx, stage, slot, false, r ? &cb : NULL);
}

static void *render_run(void *arg)
{
    struct render_call *c = arg;
    struct n10g_draw *d = c->d;

    if (failed_before || up() || !d->pixels || !d->width || !d->height || d->width > 1024 || d->height > 1024 || d->stride < d->width * 4)
        return NULL;

    struct pipe_context *ctx = gctx;
    struct pipe_resource *cbuf[2][N10G_SLOTS] = { { NULL } };
    struct pipe_resource *target;
    struct pipe_resource t;
    memset(&t, 0, sizeof(t));
    t.target = PIPE_TEXTURE_2D;
    t.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    t.width0 = d->width;
    t.height0 = d->height;
    t.depth0 = 1;
    t.array_size = 1;
    t.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR;
    target = gpu->resource_create(gpu, &t);
    CHECK(target);

    struct pipe_surface st, *colour;
    memset(&st, 0, sizeof(st));
    st.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    colour = ctx->create_surface(ctx, target, &st);
    CHECK(colour);
    struct pipe_framebuffer_state fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = d->width;
    fb.height = d->height;
    fb.nr_cbufs = 1;
    fb.cbufs[0] = colour;
    ctx->set_framebuffer_state(ctx, &fb);

    struct pipe_blend_state blend;
    struct pipe_depth_stencil_alpha_state dsa;
    struct pipe_rasterizer_state raster;
    memset(&blend, 0, sizeof(blend));
    blend.rt[0].colormask = PIPE_MASK_RGBA;
    memset(&dsa, 0, sizeof(dsa));
    memset(&raster, 0, sizeof(raster));
    raster.half_pixel_center = 1;
    raster.bottom_edge_rule = 1;
    raster.depth_clip_near = 1;
    raster.depth_clip_far = 1;
    raster.clip_halfz = 1;                      /* Metal's clip space: z from 0 to 1 */
    raster.cull_face = PIPE_FACE_NONE;
    raster.point_size = 1.0f;
    raster.line_width = 1.0f;
    void *blend_cso = ctx->create_blend_state(ctx, &blend);
    void *dsa_cso = ctx->create_depth_stencil_alpha_state(ctx, &dsa);
    void *raster_cso = ctx->create_rasterizer_state(ctx, &raster);
    ctx->bind_blend_state(ctx, blend_cso);
    ctx->bind_depth_stencil_alpha_state(ctx, dsa_cso);
    ctx->bind_rasterizer_state(ctx, raster_cso);
    ctx->set_sample_mask(ctx, ~0u);

    struct pipe_viewport_state vp;
    memset(&vp, 0, sizeof(vp));
    vp.scale[0] = vp.translate[0] = d->width / 2.0f;
    vp.scale[1] = -(float)d->height / 2.0f;     /* Metal: y up in clip space, row 0 at the top */
    vp.translate[1] = d->height / 2.0f;
    vp.scale[2] = 1.0f;
    vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
    vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
    vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
    vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
    ctx->set_viewport_states(ctx, 0, 1, &vp);

    struct pipe_box box;
    u_box_2d(0, 0, d->width, d->height, &box);
    if (d->load) {
        ctx->texture_subdata(ctx, target, 0, PIPE_MAP_WRITE, &box, d->pixels, d->stride, 0);
    } else {
        const union pipe_color_union back = { .f = { d->clear[0], d->clear[1], d->clear[2], d->clear[3] } };
        ctx->clear(ctx, PIPE_CLEAR_COLOR0, NULL, &back, 1.0, 0);
    }

    void *ve_cso = NULL;
    const struct n10g_pipe *p = d->pipeline;
    const uint32_t before = n10_drm_jobs;
    n10_drm_last_status = N10_ST_DONE;
    if (p && d->count) {
        struct pipe_vertex_element ve[1];
        memset(ve, 0, sizeof(ve));
        ve_cso = ctx->create_vertex_elements_state(ctx, 0, ve);  /* vertices come from the buffers by vertex_id */
        ctx->bind_vertex_elements_state(ctx, ve_cso);
        for (unsigned s = 0; s < 2; s++)
            for (unsigned i = 0; i < N10G_SLOTS; i++) {
                const void *data = s ? d->fbuf[i].data : d->vbuf[i].data;
                const uint32_t bytes = s ? d->fbuf[i].bytes : d->vbuf[i].bytes;
                if (!data || !bytes || bytes > 4u << 20)
                    continue;
                cbuf[s][i] = pipe_buffer_create(gpu, PIPE_BIND_CONSTANT_BUFFER, PIPE_USAGE_DEFAULT, bytes);
                CHECK(cbuf[s][i]);
                pipe_buffer_write(ctx, cbuf[s][i], 0, bytes, data);
                bind_constants(s ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX, i, cbuf[s][i], bytes);
            }
        ctx->bind_vs_state(ctx, p->vs);
        ctx->bind_fs_state(ctx, p->fs);
        util_draw_arrays(ctx, MESA_PRIM_TRIANGLES, d->start, d->count);
    }
    finish_frame(ctx);

    struct pipe_transfer *transfer = NULL;
    const uint8_t *map = ctx->texture_map(ctx, target, 0, PIPE_MAP_READ, &box, &transfer);
    CHECK(map);
    for (unsigned y = 0; y < d->height; y++)
        memcpy((uint8_t *)d->pixels + (size_t)y * d->stride, map + (size_t)y * transfer->stride, d->width * 4);
    ctx->texture_unmap(ctx, transfer);
    d->jobs = n10_drm_jobs - before;
    d->status = n10_drm_last_status;
    failed_before = d->status != N10_ST_DONE;

    for (unsigned s = 0; s < 2; s++)
        for (unsigned i = 0; i < N10G_SLOTS; i++)
            if (cbuf[s][i]) {
                bind_constants(s ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX, i, NULL, 0);
                pipe_resource_reference(&cbuf[s][i], NULL);
            }
    ctx->bind_vs_state(ctx, NULL);
    ctx->bind_fs_state(ctx, NULL);
    if (ve_cso) {
        ctx->bind_vertex_elements_state(ctx, NULL);
        ctx->delete_vertex_elements_state(ctx, ve_cso);
    }
    ctx->bind_blend_state(ctx, NULL);
    ctx->bind_depth_stencil_alpha_state(ctx, NULL);
    ctx->bind_rasterizer_state(ctx, NULL);
    ctx->delete_blend_state(ctx, blend_cso);
    ctx->delete_depth_stencil_alpha_state(ctx, dsa_cso);
    ctx->delete_rasterizer_state(ctx, raster_cso);
    memset(&fb, 0, sizeof(fb));
    ctx->set_framebuffer_state(ctx, &fb);
    pipe_surface_reference(&colour, NULL);
    pipe_resource_reference(&target, NULL);
    c->result = d->status == N10_ST_DONE ? 0 : -1;
    return NULL;
}

__attribute__((visibility("default"))) int n10g_render(struct n10g_draw *d)
{
    struct render_call c = { d, -1 };

    d->jobs = 0;
    d->status = ~0u;
    return on_thread(render_run, &c) ? -1 : c.result;
}
