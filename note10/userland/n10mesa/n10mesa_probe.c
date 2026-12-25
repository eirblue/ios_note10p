/* n10mesa_probe (GPU design 31.8 / 35.2, R2a): builds a trivial vertex / fragment shader pair with NIR's builder, compiles
 * it with Mesa's Bifrost compiler for GPU 0x7211 and prints the binaries' sizes and CRC-32s. The vertex shader is compiled
 * with no_idvs false and true. Standard output is deterministic: the native macOS and Linux runs must be equal.
 * v674 (GPU design 43.3): n10mesa_probe_run() writes the lines into a buffer, adds a textured fragment shader, a varying pair and a
 * shader with 64 live vec4 (register spill), and compiles everything twice in one process. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/bifrost_compile.h"

#define GPU_ID 0x7211

static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* the driver's part for the viewport system values: a 64 x 64 viewport */
static bool viewport(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_viewport_scale && intr->intrinsic != nir_intrinsic_load_viewport_offset)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, nir_imm_vec3(b, 32.0f, 32.0f, 0.5f));
    nir_instr_remove(&intr->instr);
    return true;
}

struct sink {
    char *out;
    size_t cap, len;
};

enum kind { PLAIN, TEX, VARY, BLEND };

#define LIVE 64

static void body(nir_builder *b, nir_shader *nir, nir_variable *out, gl_shader_stage stage, enum kind kind)
{
    const struct glsl_type *v4 = glsl_vec4_type();
    nir_variable *in = NULL, *var = NULL;

    if (stage == MESA_SHADER_VERTEX) {
        in = nir_variable_create(nir, nir_var_shader_in, v4, "a_pos");
        in->data.location = VERT_ATTRIB_GENERIC0;
        out->data.location = VARYING_SLOT_POS;
        nir_store_var(b, out, nir_load_var(b, in), 0xf);
        if (kind == VARY) {
            nir_variable *a = nir_variable_create(nir, nir_var_shader_in, v4, "a_col");
            a->data.location = VERT_ATTRIB_GENERIC1;
            var = nir_variable_create(nir, nir_var_shader_out, v4, "v_col");
            var->data.location = VARYING_SLOT_VAR0;
            var->data.interpolation = INTERP_MODE_SMOOTH;
            nir_store_var(b, var, nir_load_var(b, a), 0xf);
        }
        return;
    }
    out->data.location = FRAG_RESULT_DATA0;
    if (kind == PLAIN) {
        nir_store_var(b, out, nir_imm_vec4(b, 1.0f, 0.0f, 0.0f, 1.0f), 0xf);
        return;
    }
    var = nir_variable_create(nir, nir_var_shader_in, v4, "v_col");
    var->data.location = VARYING_SLOT_VAR0;
    var->data.interpolation = INTERP_MODE_SMOOTH;
    nir_def *c = nir_load_var(b, var);
    if (kind == VARY) {
        nir_store_var(b, out, c, 0xf);
    } else if (kind == TEX) {
        nir_tex_instr *tex = nir_tex_instr_create(nir, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->dest_type = nir_type_float32;
        tex->coord_components = 2;
        tex->texture_index = 0;
        tex->sampler_index = 0;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, c, 2));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(b, &tex->instr);
        nir_store_var(b, out, &tex->def, 0xf);
    } else {
        nir_def *v[LIVE];
        for (int i = 0; i < LIVE; i++)
            v[i] = nir_fmul(b, c, nir_fadd_imm(b, c, 0.25 * i));
        nir_def *sum = v[LIVE - 1];
        for (int i = LIVE - 2; i >= 0; i--)
            sum = nir_fadd(b, nir_fmul(b, sum, v[i]), v[i]);
        nir_store_var(b, out, sum, 0xf);
    }
}

static int compile(struct sink *s, const char *name, gl_shader_stage stage, bool no_idvs, enum kind kind)
{
    nir_builder b = nir_builder_init_simple_shader(stage, &bifrost_nir_options_v6, "n10 %s", name);
    nir_shader *nir = b.shader;
    nir_variable *out = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "out0");
    body(&b, nir, out, stage, kind);
    nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, stage);
    nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, stage);

    bifrost_preprocess_nir(nir, GPU_ID);
    nir_shader_intrinsics_pass(nir, viewport, nir_metadata_control_flow, NULL);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    struct panfrost_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = GPU_ID;
    inputs.no_idvs = no_idvs;
    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    info.stage = stage;
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);
    bifrost_compile_shader_nir(nir, &inputs, &binary, &info);

    int rc = binary.size ? 0 : 1;
    if (!rc) {
        int n = snprintf(s->out + s->len, s->cap - s->len, "M %s idvs=%u bytes=%u crc=%08x\n", name,
                         stage == MESA_SHADER_VERTEX ? (unsigned)info.vs.idvs : 0u, binary.size,
                         crc32_of(binary.data, binary.size));
        if (n < 0 || (size_t)n >= s->cap - s->len)
            rc = 2;
        else
            s->len += (size_t)n;
    }
    util_dynarray_fini(&binary);
    ralloc_free(nir);
    return rc;
}

/* two rounds of seven lines; 0 = every shader compiled and fitted the buffer */
int n10mesa_probe_run(char *out, size_t cap);    /* Mesa builds with -Werror=missing-prototypes */
__attribute__((visibility("default"))) int n10mesa_probe_run(char *out, size_t cap)
{
    struct sink s = { out, cap, 0 };
    int rc = 0;

    if (!cap)
        return 2;
    out[0] = 0;
    glsl_type_singleton_init_or_ref();
    for (int round = 0; round < 2; round++) {
        rc |= compile(&s, "vs", MESA_SHADER_VERTEX, false, PLAIN);
        rc |= compile(&s, "vs-noidvs", MESA_SHADER_VERTEX, true, PLAIN);
        rc |= compile(&s, "fs", MESA_SHADER_FRAGMENT, false, PLAIN);
        rc |= compile(&s, "tex", MESA_SHADER_FRAGMENT, false, TEX);
        rc |= compile(&s, "vary-vs", MESA_SHADER_VERTEX, false, VARY);
        rc |= compile(&s, "vary-fs", MESA_SHADER_FRAGMENT, false, VARY);
        rc |= compile(&s, "blend", MESA_SHADER_FRAGMENT, false, BLEND);
    }
    glsl_type_singleton_decref();
    return rc;
}

int main(void)
{
    static char out[2048];
    int rc = n10mesa_probe_run(out, sizeof(out));

    fputs(out, stdout);
    return rc;
}
