/* R2c (GPU design 50.4 / 43.6): Mesa's gallium driver DRAWS part B's list (clear, tri, vary, tex, blend, depth: the geometry and
 * colours of n10gpucap/n10scene.c), with NIR shaders from the builder. Host only. One source, three uses:
 *   n10gallium_draw sw <dir>      softpipe; every picture against the reference tables of n10_gpu_caps.h; writes <dir>/<scene>.ref, .meta
 *   n10gallium_draw drm <scene>   panfrost on a DRM node (the no-op shim with n10cap.so): the command stream is captured
 *   n10gallium_draw n10           panfrost over the libdrm stand-in and the mock kernel: jobs per scene, buffer count and size
 * The first two are the Linux build; the last one is built with N10_STANDIN. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "util/u_draw.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/xmlconfig.h"
#include "gallium/drivers/panfrost/pan_public.h"
#if !defined(N10_STANDIN) && !defined(N10_DEVICE)
#include "gallium/drivers/softpipe/sp_public.h"
#include "gallium/winsys/sw/null/null_sw_winsys.h"
#endif
#include "n10_gpu_caps.h"

#define SIZE 64
#define REPEATS 16

#ifndef CHECK
#define CHECK(x) do { if (!(x)) { printf("G2 FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#endif

/* the first REF_SCENES have reference tables; v678 (54.3 B7) adds computed texture coordinates and two textures in one shader */
enum scene { S_CLEAR, S_TRI, S_VARY, S_TEX, S_BLEND, S_DEPTH, REF_SCENES, S_TEX2 = REF_SCENES, S_TWOTEX, SCENES };
static const char *const names[SCENES] = { "clear", "tri", "vary", "tex", "blend", "depth", "tex2", "two" };

static const float T0[] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
static const float T1[] = { -0.25f, -0.5f, 0.75f, -0.5f, 0.25f, 0.5f };
static const float Q[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
static const float COLOURS[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };

/* what the two stages pass on: nothing (a constant colour), the colour attribute, or a texture coordinate */
enum look { L_FLAT, L_COLOUR, L_TEXTURE, L_COMPUTED, L_TWO };

/* v678 (53.1): panfrost sizes the texture and sampler tables by textures_used, which nir_shader_gather_info leaves empty for texture
 * instructions with plain indices. Returns the number of slots. */
static unsigned n10_textures_used(nir_shader *nir)
{
    unsigned n = 0;

    nir_foreach_function_impl(impl, nir)
        nir_foreach_block(block, impl)
            nir_foreach_instr(instr, block)
                if (instr->type == nir_instr_type_tex) {
                    const nir_tex_instr *tex = nir_instr_as_tex(instr);
                    n = MAX3(n, tex->texture_index + 1, tex->sampler_index + 1);
                }
    for (unsigned i = 0; i < n; i++) {
        BITSET_SET(nir->info.textures_used, i);
        BITSET_SET(nir->info.samplers_used, i);
    }
    return n;
}

static nir_def *sample_at(nir_builder *b, unsigned unit, nir_def *coord)
{
    nir_variable *s = nir_variable_create(b->shader, nir_var_uniform,
                                          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t");
    s->data.binding = unit;
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->dest_type = nir_type_float32;
    tex->coord_components = 2;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}

static nir_variable *var(nir_builder *b, nir_variable_mode mode, unsigned n, unsigned slot)
{
    nir_variable *v = nir_variable_create(b->shader, mode, glsl_vector_type(GLSL_TYPE_FLOAT, n), "v");
    v->data.location = slot;
    return v;
}

/* constant = the depth of a vertex shader, the colour of a FLAT fragment shader */
static void *shader(struct pipe_context *ctx, gl_shader_stage stage, enum look look, const float *constant)
{
    struct pipe_screen *screen = ctx->screen;
    nir_builder b = nir_builder_init_simple_shader(stage, screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, stage), "n10 draw");
    nir_shader *nir = b.shader;

    if (stage == MESA_SHADER_VERTEX) {
        nir_def *pos = nir_load_var(&b, var(&b, nir_var_shader_in, 2, VERT_ATTRIB_GENERIC0));
        nir_def *x = nir_channel(&b, pos, 0), *y = nir_channel(&b, pos, 1);
        nir_def *out = nir_vec4(&b, x, y, nir_imm_float(&b, constant[0]), nir_imm_float(&b, 1.0f));
        nir_store_var(&b, var(&b, nir_var_shader_out, 4, VARYING_SLOT_POS), out, 0xf);
        if (look != L_FLAT) {
            nir_def *v;
            if (look == L_COLOUR) {
                nir_def *c = nir_load_var(&b, var(&b, nir_var_shader_in, 3, VERT_ATTRIB_GENERIC1));
                v = nir_vec4(&b, nir_channel(&b, c, 0), nir_channel(&b, c, 1), nir_channel(&b, c, 2), nir_imm_float(&b, 1.0f));
            } else {
                v = nir_vec4(&b, nir_fadd_imm(&b, nir_fmul_imm(&b, x, 0.5), 0.5), nir_fadd_imm(&b, nir_fmul_imm(&b, y, 0.5), 0.5),
                             nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
            }
            nir_store_var(&b, var(&b, nir_var_shader_out, 4, VARYING_SLOT_VAR0), v, 0xf);
        }
    } else {
        nir_def *out;
        if (look == L_FLAT) {
            out = nir_imm_vec4(&b, constant[0], constant[1], constant[2], constant[3]);
        } else {
            nir_variable *in = var(&b, nir_var_shader_in, 4, VARYING_SLOT_VAR0);
            in->data.interpolation = INTERP_MODE_SMOOTH;
            out = nir_load_var(&b, in);
        }
        if (look == L_TEXTURE) {
            out = sample_at(&b, 0, nir_trim_vector(&b, out, 2));
        } else if (look == L_COMPUTED) {
            out = sample_at(&b, 0, nir_fadd_imm(&b, nir_fmul_imm(&b, nir_trim_vector(&b, out, 2), 0.5), 0.25));
        } else if (look == L_TWO) {
            nir_def *coord = nir_trim_vector(&b, out, 2);
            nir_def *t0 = sample_at(&b, 0, coord), *t1 = sample_at(&b, 1, coord);
            out = nir_vec4(&b, nir_channel(&b, t0, 0), nir_channel(&b, t0, 1), nir_channel(&b, t1, 2), nir_channel(&b, t1, 3));
        }
        nir_store_var(&b, var(&b, nir_var_shader_out, 4, FRAG_RESULT_DATA0), out, 0xf);
    }
    nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, stage);
    nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, stage);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    (void)n10_textures_used(nir);
    /* what the GL state tracker sets after lowering uniforms: block 0, if any, is the pushable one (panfrost asserts it) */
    nir->info.first_ubo_is_default_ubo = true;

    struct pipe_shader_state state;
    memset(&state, 0, sizeof(state));
    state.type = PIPE_SHADER_IR_NIR;
    state.ir.nir = nir;                 /* the driver owns it */
    void *cso = stage == MESA_SHADER_VERTEX ? ctx->create_vs_state(ctx, &state) : ctx->create_fs_state(ctx, &state);
    CHECK(cso);
    return cso;
}

static struct pipe_resource *texture(struct pipe_screen *screen, enum pipe_format format, unsigned size, unsigned bind)
{
    struct pipe_resource t;
    memset(&t, 0, sizeof(t));
    t.target = PIPE_TEXTURE_2D;
    t.format = format;
    t.width0 = size;
    t.height0 = size;
    t.depth0 = 1;
    t.array_size = 1;
    t.bind = bind;
    struct pipe_resource *r = screen->resource_create(screen, &t);
    CHECK(r);
    return r;
}

static struct pipe_resource *vertices(struct pipe_context *ctx, const float *data, unsigned bytes)
{
    struct pipe_resource *r = pipe_buffer_create(ctx->screen, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_DEFAULT, bytes);
    CHECK(r);
    pipe_buffer_write(ctx, r, 0, bytes, data);
    return r;
}

/* buffer 0: positions (2 floats), buffer 1: colours (3 floats) */
static void bind_vertices(struct pipe_context *ctx, struct pipe_resource *pos, struct pipe_resource *col)
{
    struct pipe_vertex_buffer vb[2];
    memset(vb, 0, sizeof(vb));
    pipe_resource_reference(&vb[0].buffer.resource, pos);       /* the driver takes the references */
    pipe_resource_reference(&vb[1].buffer.resource, col);
    ctx->set_vertex_buffers(ctx, col ? 2 : 1, vb);
}

static void finish_frame(struct pipe_context *ctx)
{
    struct pipe_fence_handle *fence = NULL;
    ctx->flush(ctx, &fence, 0);
    if (fence) {
        CHECK(ctx->screen->fence_finish(ctx->screen, NULL, fence, UINT64_MAX));
        ctx->screen->fence_reference(ctx->screen, &fence, NULL);
    }
}

/* draws the scene `frames` times with the same objects; pixels[frames][SIZE * SIZE], row 0 = the first row in memory */
static void draw(struct pipe_context *ctx, enum scene scene, unsigned frames, uint32_t (*pixels)[SIZE * SIZE])
{
    struct pipe_screen *screen = ctx->screen;
    struct pipe_resource *target = texture(screen, PIPE_FORMAT_R8G8B8A8_UNORM, SIZE, PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR);
    struct pipe_resource *depth = NULL, *ramp[2] = { NULL, NULL }, *pos[2] = { NULL, NULL }, *col = NULL;
    struct pipe_sampler_view *view[2] = { NULL, NULL };
    void *sampler = NULL, *vs[2] = { NULL, NULL }, *fs[2] = { NULL, NULL };
    const enum look look = scene == S_VARY ? L_COLOUR : scene == S_TEX ? L_TEXTURE : scene == S_TEX2 ? L_COMPUTED
                           : scene == S_TWOTEX ? L_TWO : L_FLAT;
    const int textured = look == L_TEXTURE || look == L_COMPUTED || look == L_TWO;
    const unsigned units = !textured ? 0 : look == L_TWO ? 2 : 1;
    const unsigned draws = scene == S_CLEAR ? 0 : scene == S_DEPTH ? 2 : 1;

    struct pipe_surface st, *colour, *zs = NULL;
    memset(&st, 0, sizeof(st));
    st.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    colour = ctx->create_surface(ctx, target, &st);
    CHECK(colour);
    if (scene == S_DEPTH) {
        depth = texture(screen, PIPE_FORMAT_Z16_UNORM, SIZE, PIPE_BIND_DEPTH_STENCIL);
        st.format = PIPE_FORMAT_Z16_UNORM;
        zs = ctx->create_surface(ctx, depth, &st);
        CHECK(zs);
    }
    struct pipe_framebuffer_state fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = fb.height = SIZE;
    fb.nr_cbufs = 1;
    fb.cbufs[0] = colour;
    fb.zsbuf = zs;
    ctx->set_framebuffer_state(ctx, &fb);

    struct pipe_blend_state blend;
    memset(&blend, 0, sizeof(blend));
    blend.rt[0].colormask = PIPE_MASK_RGBA;
    if (scene == S_BLEND) {
        blend.rt[0].blend_enable = 1;
        blend.rt[0].rgb_func = blend.rt[0].alpha_func = PIPE_BLEND_ADD;
        blend.rt[0].rgb_src_factor = blend.rt[0].alpha_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA;
        blend.rt[0].rgb_dst_factor = blend.rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
    }
    struct pipe_depth_stencil_alpha_state dsa;
    memset(&dsa, 0, sizeof(dsa));
    if (scene == S_DEPTH) {
        dsa.depth_enabled = 1;
        dsa.depth_writemask = 1;
        dsa.depth_func = PIPE_FUNC_LESS;
    }
    struct pipe_rasterizer_state raster;
    memset(&raster, 0, sizeof(raster));
    raster.half_pixel_center = 1;
    raster.bottom_edge_rule = 1;
    raster.depth_clip_near = 1;
    raster.depth_clip_far = 1;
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
    vp.scale[0] = vp.scale[1] = SIZE / 2.0f;
    vp.scale[2] = 0.5f;
    vp.translate[0] = vp.translate[1] = SIZE / 2.0f;
    vp.translate[2] = 0.5f;
    vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
    vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
    vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
    vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
    ctx->set_viewport_states(ctx, 0, 1, &vp);

    struct pipe_vertex_element ve[2];
    memset(ve, 0, sizeof(ve));
    ve[0].src_format = PIPE_FORMAT_R32G32_FLOAT;
    ve[0].src_stride = 8;
    ve[1].src_format = PIPE_FORMAT_R32G32B32_FLOAT;
    ve[1].src_stride = 12;
    ve[1].vertex_buffer_index = 1;
    void *ve_cso = NULL;

    if (draws) {
        static const float z0[] = { 0.0f }, znear[] = { -0.5f }, zfar[] = { 0.5f };
        static const float red[] = { 1, 0, 0, 1 }, green[] = { 0, 1, 0, 1 }, half[] = { 1, 0, 0, 0.5f };

        ve_cso = ctx->create_vertex_elements_state(ctx, scene == S_VARY ? 2 : 1, ve);
        ctx->bind_vertex_elements_state(ctx, ve_cso);
        pos[0] = textured ? vertices(ctx, Q, sizeof(Q)) : vertices(ctx, T0, sizeof(T0));
        if (scene == S_VARY)
            col = vertices(ctx, COLOURS, sizeof(COLOURS));
        vs[0] = shader(ctx, MESA_SHADER_VERTEX, look, scene == S_DEPTH ? znear : z0);
        fs[0] = shader(ctx, MESA_SHADER_FRAGMENT, look, scene == S_DEPTH ? green : scene == S_BLEND ? half : red);
        if (scene == S_DEPTH) {
            pos[1] = vertices(ctx, T1, sizeof(T1));
            vs[1] = shader(ctx, MESA_SHADER_VERTEX, look, zfar);
            fs[1] = shader(ctx, MESA_SHADER_FRAGMENT, look, red);
        }
    }
    if (units) {
        /* 16 x 16, nearest, clamped. Unit 0: texel (x, y) = (16x, 16y, 255 - 16x, 255); unit 1: (0, 0, 16x, 255 - 16y) */
        static uint8_t texels[2][16 * 16 * 4];
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) {
                const uint8_t first[4] = { x * 16, y * 16, 255 - x * 16, 255 }, second[4] = { 0, 0, x * 16, 255 - y * 16 };
                memcpy(texels[0] + (y * 16 + x) * 4, first, 4);
                memcpy(texels[1] + (y * 16 + x) * 4, second, 4);
            }
        struct pipe_box box;
        u_box_2d(0, 0, 16, 16, &box);
        for (unsigned u = 0; u < units; u++) {
            ramp[u] = texture(screen, PIPE_FORMAT_R8G8B8A8_UNORM, 16, PIPE_BIND_SAMPLER_VIEW);
            ctx->texture_subdata(ctx, ramp[u], 0, PIPE_MAP_WRITE, &box, texels[u], 16 * 4, 0);
            struct pipe_sampler_view vt;
            u_sampler_view_default_template(&vt, ramp[u], ramp[u]->format);
            view[u] = ctx->create_sampler_view(ctx, ramp[u], &vt);
            CHECK(view[u]);
        }
        ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, units, 0, false, view);
        struct pipe_sampler_state s;
        memset(&s, 0, sizeof(s));
        s.wrap_s = s.wrap_t = s.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        s.min_img_filter = s.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
        s.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
        sampler = ctx->create_sampler_state(ctx, &s);
        void *both[2] = { sampler, sampler };
        ctx->bind_sampler_states(ctx, MESA_SHADER_FRAGMENT, 0, units, both);
    }

    for (unsigned f = 0; f < frames; f++) {
        const union pipe_color_union back = { .f = { 0, 0, 1, 1 } };
        const union pipe_color_union clear = { .f = { 0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 1 } };
        ctx->clear(ctx, PIPE_CLEAR_COLOR0 | (zs ? PIPE_CLEAR_DEPTH : 0), NULL, scene == S_CLEAR ? &clear : &back, 1.0, 0);
        for (unsigned d = 0; d < draws; d++) {
            ctx->bind_vs_state(ctx, vs[d]);
            ctx->bind_fs_state(ctx, fs[d]);
            bind_vertices(ctx, pos[d], col);
            util_draw_arrays(ctx, textured ? MESA_PRIM_TRIANGLE_STRIP : MESA_PRIM_TRIANGLES, 0, textured ? 4 : 3);
        }
        finish_frame(ctx);

        struct pipe_box box;
        struct pipe_transfer *transfer = NULL;
        u_box_2d(0, 0, SIZE, SIZE, &box);
        const uint8_t *map = ctx->texture_map(ctx, target, 0, PIPE_MAP_READ, &box, &transfer);
        CHECK(map);
        for (unsigned y = 0; y < SIZE; y++)
            memcpy(pixels[f] + y * SIZE, map + y * transfer->stride, SIZE * 4);
        ctx->texture_unmap(ctx, transfer);
    }

    /* unbind before delete (softpipe asserts it) */
    ctx->set_vertex_buffers(ctx, 0, NULL);
    ctx->bind_vs_state(ctx, NULL);
    ctx->bind_fs_state(ctx, NULL);
    for (unsigned i = 0; i < 2; i++) {
        if (vs[i])
            ctx->delete_vs_state(ctx, vs[i]);
        if (fs[i])
            ctx->delete_fs_state(ctx, fs[i]);
        pipe_resource_reference(&pos[i], NULL);
    }
    if (ve_cso) {
        ctx->bind_vertex_elements_state(ctx, NULL);
        ctx->delete_vertex_elements_state(ctx, ve_cso);
    }
    if (sampler) {
        void *none[2] = { NULL, NULL };
        ctx->bind_sampler_states(ctx, MESA_SHADER_FRAGMENT, 0, units, none);
        ctx->delete_sampler_state(ctx, sampler);
        ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, 0, units, false, NULL);
        for (unsigned u = 0; u < units; u++)
            pipe_sampler_view_reference(&view[u], NULL);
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
    pipe_surface_reference(&zs, NULL);
    pipe_resource_reference(&col, NULL);
    pipe_resource_reference(&ramp[0], NULL);
    pipe_resource_reference(&ramp[1], NULL);
    pipe_resource_reference(&depth, NULL);
    pipe_resource_reference(&target, NULL);
}

static const struct n10_cap_scene *reference(const char *name)
{
    for (unsigned i = 0; i < N10_CAP_SCENES; i++)
        if (!strcmp(n10_cap_scenes[i].name, name))
            return &n10_cap_scenes[i];
    printf("G2 FAIL no reference %s\n", name);
    exit(1);
}

#ifndef N10_STANDIN
/* pixels of the picture that are not within the tolerance of the reference (the same judgement as the device's) */
static unsigned wrong(const struct n10_cap_scene *s, const uint32_t *pixels)
{
    unsigned at = 0, bad = 0;
    for (unsigned i = 0; i < s->nref; i++)
        for (uint32_t k = 0; k < n10_cap_ref[s->ref0 + 2 * i] && at < SIZE * SIZE; k++, at++) {
            const uint32_t want = n10_cap_ref[s->ref0 + 2 * i + 1];
            for (int c = 0; c < 32; c += 8) {
                int d = (int)(pixels[at] >> c & 0xff) - (int)(want >> c & 0xff);
                if (d > s->tol || -d > s->tol) {
                    bad++;
                    break;
                }
            }
        }
    return bad + (SIZE * SIZE - at);
}

/* tex2 and two textures: the expected pixel is computed (row 0 is y = -1 here) */
static unsigned wrong_extra(enum scene scene, const uint32_t *pixels)
{
    unsigned bad = 0;
    for (unsigned y = 0; y < SIZE; y++)
        for (unsigned x = 0; x < SIZE; x++) {
            const unsigned tx = scene == S_TEX2 ? 4 + (x >> 3) : x >> 2, ty = scene == S_TEX2 ? 4 + (y >> 3) : y >> 2;
            const uint32_t blue = scene == S_TEX2 ? 255 - 16 * tx : 16 * tx, alpha = scene == S_TEX2 ? 255 : 255 - 16 * ty;
            const uint32_t want = 16 * tx | 16 * ty << 8 | blue << 16 | alpha << 24;
            for (int c = 0; c < 32; c += 8) {
                int d = (int)(pixels[y * SIZE + x] >> c & 0xff) - (int)(want >> c & 0xff);
                if (d > 1 || -d > 1) {
                    bad++;
                    break;
                }
            }
        }
    return bad;
}

#ifndef N10_DEVICE
static void save(const char *dir, const char *name, const char *ext, const void *data, size_t bytes)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.%s", dir, name, ext);
    FILE *f = fopen(path, "wb");
    CHECK(f);
    CHECK(fwrite(data, 1, bytes, f) == bytes);
    CHECK(!fclose(f));
}
#endif
#else
extern uint32_t mock_live, mock_peak;
extern uint64_t mock_bytes, mock_peak_bytes;
#endif

#ifndef N10_DEVICE     /* v676: n10g.c includes this file for the scenes and has its own entry */
int main(int argc, char **argv)
{
    static const driOptionDescription options[] = {
#include "gallium/drivers/panfrost/driinfo_panfrost.h"
    };
    static uint32_t pixels[REPEATS][SIZE * SIZE];
    static driOptionCache info, cache;
    struct pipe_screen *screen = NULL;

#ifdef N10_STANDIN
    CHECK(argc == 2 && !strcmp(argv[1], "n10"));
    int fd = n10_drm_open();
#else
    CHECK(argc == 3 && (!strcmp(argv[1], "sw") || !strcmp(argv[1], "drm")));
    const int sw = !strcmp(argv[1], "sw");
    int fd = sw ? -1 : open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (sw)
        screen = softpipe_create_screen(null_sw_create());
#endif
    /* N10_TRACE: panfrost's own decode of what it submits (the CI check of the texture and sampler counts) */
    setenv("PAN_MESA_DEBUG", getenv("N10_TRACE") ? "linear,noafbc,nocrc,nocache,trace" : "linear,noafbc,nocrc,nocache", 1);
    glsl_type_singleton_init_or_ref();
    if (!screen) {
        CHECK(fd >= 0);
        driParseOptionInfo(&info, options, ARRAY_SIZE(options));
        const struct pipe_screen_config config = { .options = &cache, .options_info = &info };
        screen = panfrost_create_screen(fd, &config, NULL);
    }
    CHECK(screen);
    struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
    CHECK(ctx);
    unsigned failed = 0;

#ifdef N10_STANDIN
    /* the mock draws nothing: the number of jobs per frame, their status and the buffers are what can be judged */
    for (int i = 0; i < SCENES; i++) {
        const uint32_t before = n10_drm_jobs;
        draw(ctx, i, 1, pixels);
        /* the two new scenes have no captured reference: as many jobs as tex */
        const uint32_t jobs = n10_drm_jobs - before, want = reference(i < REF_SCENES ? names[i] : "tex")->njob;
        printf("G2 %s st=%u jobs=%u/%u bo=%u kb=%u\n", names[i], n10_drm_last_status, jobs, want, mock_live,
               (unsigned)(mock_bytes >> 10));
        failed += jobs != want || n10_drm_last_status;
    }
    const uint32_t before = n10_drm_jobs, live = mock_live;
    draw(ctx, S_TRI, REPEATS, pixels);
    printf("G2 rep jobs=%u bo=%u->%u\n", n10_drm_jobs - before, live, mock_live);
    /* + 1: the context's shader pool may start a new slab; a leak per frame or per object would be far more */
    failed += n10_drm_jobs - before != REPEATS * reference("tri")->njob || mock_live > live + 1;
#else
    if (sw) {
        /* each scene in its own softpipe context: with one context the textured reference scene failed after the
         * two-texture scene (CI run of 142ecd1) */
        for (int i = 0; i < SCENES; i++) {
            struct pipe_context *one = screen->context_create(screen, NULL, 0);
            CHECK(one);
            draw(one, i, 1, pixels);
            one->destroy(one);
            if (i >= REF_SCENES) {
                const unsigned bad = wrong_extra(i, pixels[0]);
                printf("G2 %s px=%u/%u\n", names[i], SIZE * SIZE - bad, SIZE * SIZE);
                failed += bad != 0;
                continue;
            }
            const struct n10_cap_scene *s = reference(names[i]);
            const unsigned bad = wrong(s, pixels[0]);
            char meta[32];
            const int n = snprintf(meta, sizeof(meta), "%d %d %d 0\n", SIZE, SIZE, s->tol);
            save(argv[2], names[i], "ref", pixels[0], sizeof(pixels[0]));
            save(argv[2], names[i], "meta", meta, n);
            printf("G2 %s px=%u/%u\n", names[i], SIZE * SIZE - bad, SIZE * SIZE);
            failed += bad != 0;
        }
    } else {
        int i = 0;
        while (i < SCENES && strcmp(names[i], argv[2]))
            i++;
        CHECK(i < SCENES);
        draw(ctx, i, 1, pixels);
    }
#endif
    ctx->destroy(ctx);
    screen->destroy(screen);
    glsl_type_singleton_decref();
#ifdef N10_STANDIN
    printf("G2 end bo=%u peak=%u peak_kb=%u\n", mock_live, mock_peak, (unsigned)(mock_peak_bytes >> 10));
    /* the kernel's limits per client (n10_gpu_abi.h: 128 buffers, 32 MiB) and no buffer left */
    failed += mock_live || mock_peak > 128 || mock_peak_bytes > 32u << 20;
#endif
    printf("G2 sum fail=%u\n", failed);
    return failed != 0;
}
#endif
