/* n10mesa_probe (GPU design 31.8 / 35.2, R2a): builds a trivial vertex / fragment shader pair with NIR's builder, compiles
 * it with Mesa's Bifrost compiler for GPU 0x7211 and prints the binaries' sizes and CRC-32s. The vertex shader is compiled
 * with no_idvs false and true. Standard output is deterministic: the native macOS and Linux runs must be equal. */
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

static void compile(const char *name, gl_shader_stage stage, bool no_idvs)
{
    nir_builder b = nir_builder_init_simple_shader(stage, &bifrost_nir_options_v6, "n10 %s", name);
    nir_shader *nir = b.shader;
    nir_variable *out = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "out0");
    if (stage == MESA_SHADER_VERTEX) {
        nir_variable *in = nir_variable_create(nir, nir_var_shader_in, glsl_vec4_type(), "a_pos");
        in->data.location = VERT_ATTRIB_GENERIC0;
        out->data.location = VARYING_SLOT_POS;
        nir_store_var(&b, out, nir_load_var(&b, in), 0xf);
    } else {
        out->data.location = FRAG_RESULT_DATA0;
        nir_store_var(&b, out, nir_imm_vec4(&b, 1.0f, 0.0f, 0.0f, 1.0f), 0xf);
    }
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

    if (!binary.size) {
        fprintf(stderr, "n10mesa_probe: %s gave an empty binary\n", name);
        exit(1);
    }
    printf("M %s idvs=%u bytes=%u crc=%08x\n", name, stage == MESA_SHADER_VERTEX ? (unsigned)info.vs.idvs : 0u,
           binary.size, crc32_of(binary.data, binary.size));
    util_dynarray_fini(&binary);
    ralloc_free(nir);
}

int main(void)
{
    glsl_type_singleton_init_or_ref();
    compile("vs", MESA_SHADER_VERTEX, false);
    compile("vs-noidvs", MESA_SHADER_VERTEX, true);
    compile("fs", MESA_SHADER_FRAGMENT, false);
    glsl_type_singleton_decref();
    return 0;
}
