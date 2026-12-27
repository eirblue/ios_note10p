/* R3b (GPU design 54.6 2/3, host only): our own metallib's functions (n10metal/n10c2.metal, bitcode made on a Mac) translated by
 * n10air.c and drawn through n10g.c on softpipe: the draws of the device's parts C2..C7 (n10c_scenes.h) against the same expected
 * pictures, then the two shaders that must be refused with a reason while the process stays usable.
 * usage: n10r3b <dir with <function>.bc> [translate]     translate: build the pipelines only (with N10_R3B=drm: Mali compile, no
 * picture, on the panfrost no-op shim) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n10g.h"
#include "n10c_scenes.h"

/* what n10drm.c provides on the device; softpipe has no jobs */
uint32_t n10_drm_jobs, n10_drm_last_status = 1;
uint32_t n10_drm_live(void);
uint64_t n10_drm_bytes(void);
uint32_t n10_drm_live(void) { return 0; }
uint64_t n10_drm_bytes(void) { return 0; }

static const char *dir;
static unsigned failed;

static void say(const char *s)
{
    puts(s);
}

static void *load(const char *name, size_t *len)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s.bc", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("R3b FAIL no %s\n", path);
        exit(1);
    }
    static char data[1 << 20];
    *len = fread(data, 1, sizeof(data), f);
    fclose(f);
    void *copy = malloc(*len);
    memcpy(copy, data, *len);
    return copy;
}

static struct n10g_pipeline_desc desc(const char *vs, const char *fs)
{
    struct n10g_pipeline_desc d;

    memset(&d, 0, sizeof(d));
    d.vbc = load(vs, &d.vlen);
    d.fbc = load(fs, &d.flen);
    d.format = 70;
    d.write_mask = 15;
    d.src_rgb = d.src_alpha = 1;
    return d;
}

static void *pipeline(const struct n10g_pipeline_desc *d, const char *what)
{
    char why[160] = "";
    void *p = n10g_pipeline(d, why, sizeof(why));

    if (!p) {
        printf("R3b FAIL pipeline %s: %s\n", what, why);
        failed++;
    }
    return p;
}

static void *buffer(const void *data, size_t bytes)
{
    void *map, *o = n10g_buffer(bytes, &map);

    if (!o) {
        puts("R3b FAIL buffer");
        exit(1);
    }
    memcpy(map, data, bytes);
    return o;
}

static struct n10g_draw quad(void *pipe, void *positions, void *colors)
{
    struct n10g_draw d;

    memset(&d, 0, sizeof(d));
    d.pipeline = pipe;
    d.primitive = 4;            /* triangle strip */
    d.count = 4;
    d.instances = 1;
    d.vbuf[0].buffer = positions;
    d.vbuf[1].buffer = colors;
    return d;
}

static void run(void *target, uint32_t keep, const float *clear, const struct n10g_draw *draws, uint32_t n, const char *what)
{
    struct n10g_pass p;

    memset(&p, 0, sizeof(p));
    p.target = target;
    p.load = keep;
    memcpy(p.clear, clear, sizeof(p.clear));
    p.draws = draws;
    p.ndraws = n;
    if (n10g_pass(&p) || p.refused) {
        printf("R3b FAIL pass %s refused=%u\n", what, p.refused);
        failed++;
    }
}

static void judge(void *target, enum cs_scene scene, const char *what)
{
    static uint32_t px[CS_SIZE * CS_SIZE];

    if (n10g_read(target, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4)) {
        printf("R3b FAIL read %s\n", what);
        failed++;
        return;
    }
    const unsigned bad = cs_bad(scene, px);
    printf("R3b %s px=%u/%u p=%08x/%08x want=%08x/%08x\n", what, CS_SIZE * CS_SIZE - bad, CS_SIZE * CS_SIZE, px[20 * 64 + 20],
           px[44 * 64 + 44], cs_want(scene, 20, 20), cs_want(scene, 44, 44));
    failed += bad != 0;
}

static void *texture(uint32_t format, uint32_t w, uint32_t h, const void *data, size_t row)
{
    void *t = n10g_texture(format, w, h);

    if (!t || (data && n10g_write(t, 0, 0, w, h, data, row))) {
        printf("R3b FAIL texture %u\n", format);
        exit(1);
    }
    return t;
}

int main(int argc, char **argv)
{
    static const float blue[4] = { 0, 0, 1, 1 }, back[4] = { 0.2f, 0.4f, 0.6f, 1 };

    if (argc < 2)
        return 2;
    dir = argv[1];

    struct n10g_pipeline_desc d2 = desc("n10c2_vs", "n10c2_fs"), d3 = desc("n10c3_vs", "n10c_fs"), d4 = desc("n10c2_vs", "n10c_fs"),
                              d5 = desc("n10c5_vs", "n10c5_fs"), d6 = desc("n10c5_vs", "n10c6_fs"), d6b = desc("n10c5_vs", "n10c6b_fs");
    d3.nattr = 2;
    d3.attr[0] = (struct n10g_attribute){ 0, 31, 0, 0, 20, 1, 1 };     /* float4 */
    d3.attr[1] = (struct n10g_attribute){ 1, 9, 16, 0, 20, 1, 1 };     /* uchar4 normalized */
    d4.blend = 1;
    d4.dst_rgb = d4.dst_alpha = 5;                                      /* one, one minus source alpha */
    void *p2 = pipeline(&d2, "c2"), *p3 = pipeline(&d3, "c3"), *p4 = pipeline(&d4, "c4"), *p5 = pipeline(&d5, "c5"),
         *p6 = pipeline(&d6, "c6"), *p6b = pipeline(&d6b, "c6b");

    if (argc > 2) {
        printf("R3b sum fail=%u\n", failed);
        return failed != 0;
    }
    void *target = texture(70, CS_SIZE, CS_SIZE, NULL, 0);
    if (failed)
        goto refused;

    /* C3 */
    void *corner = buffer(cs_corner, sizeof(cs_corner));
    for (unsigned size = 2; size <= 4; size += 2) {
        void *index = buffer(size == 2 ? (const void *)cs_index16 : (const void *)cs_index32, 6 * size);
        struct n10g_draw d = quad(p3, corner, NULL);
        d.primitive = 3;
        d.count = 6;
        d.index = index;
        d.index_size = size;
        d.has_scissor = 1;
        d.scissor[2] = 40;
        d.scissor[3] = 64;
        run(target, 0, blue, &d, 1, "c3");
        judge(target, CS_INDEXED, size == 2 ? "c3-16" : "c3-32");
        n10g_release(index);
    }

    /* C4 */
    void *middle = buffer(cs_middle, sizeof(cs_middle)), *glass_red = buffer(cs_glass_red, sizeof(cs_glass_red));
    void *glass_green = buffer(cs_glass_green, sizeof(cs_glass_green));
    struct n10g_draw two[2] = { quad(p4, middle, glass_red), quad(p4, middle, glass_green) };
    two[1].has_scissor = 1;
    two[1].scissor[2] = 32;
    two[1].scissor[3] = 64;
    run(target, 0, back, two, 2, "c4");
    judge(target, CS_BLEND, "c4");

    /* C5 */
    void *full = buffer(cs_full, sizeof(cs_full));
    const struct n10g_sampler_desc near = { .lod_max = 16 }, linear = { .min_filter = 1, .mag_filter = 1, .lod_max = 16 };
    void *snear = n10g_sampler(&near), *slinear = n10g_sampler(&linear);
    uint8_t rgba[64], bgra[64];
    static uint16_t ramp[256 * 4];
    cs_texels4(rgba, 0);
    cs_texels4(bgra, 1);
    cs_ramp(ramp);
    void *t4 = texture(70, 4, 4, rgba, 16), *t2 = texture(70, 2, 2, cs_texels2, 8), *t4b = texture(80, 4, 4, bgra, 16),
         *t256 = texture(115, 256, 1, ramp, 256 * 8);
    const struct { void *t, *s; enum cs_scene scene; const char *what; } c5[] = {
        { t4, snear, CS_NEAREST, "c5-nearest" }, { t2, slinear, CS_LINEAR, "c5-linear" }, { t4b, snear, CS_NEAREST, "c5-bgra" },
        { t256, slinear, CS_RAMP, "c5-half" },
    };
    for (unsigned i = 0; i < 4; i++) {
        struct n10g_draw d = quad(p5, full, NULL);
        d.ftex[0] = c5[i].t;
        d.fsmp[0] = c5[i].s;
        run(target, 0, blue, &d, 1, c5[i].what);
        judge(target, c5[i].scene, c5[i].what);
    }

    /* C6 */
    struct n10g_draw six = quad(p6, full, NULL);
    six.ftex[0] = t4;
    six.fsmp[0] = snear;
    run(target, 0, blue, &six, 1, "c6");
    judge(target, CS_HALF, "c6");

    /* C6b: four constant samplers */
    struct n10g_draw sixb = quad(p6b, full, NULL);
    sixb.ftex[0] = t2;
    run(target, 0, blue, &sixb, 1, "c6b");
    judge(target, CS_SAMPLERS, "c6b");

    /* C7: the buffer changed between two passes, the second keeps the content and takes its positions as bytes */
    void *colors;
    void *changing = n10g_buffer(sizeof(cs_red), &colors), *left = buffer(cs_left, sizeof(cs_left));
    memcpy(colors, cs_red, sizeof(cs_red));
    struct n10g_draw first = quad(p2, left, changing), second = quad(p2, NULL, changing);
    run(target, 0, blue, &first, 1, "c7a");
    memcpy(colors, cs_green, sizeof(cs_green));
    second.vbuf[0].bytes = cs_right;
    second.vbuf[0].length = sizeof(cs_right);
    run(target, 1, blue, &second, 1, "c7b");
    judge(target, CS_LOAD, "c7");

    /* v680 (design 62.2 / 62.6): a failed pass loses the context; objects made before it draw right in the new one */
    for (unsigned k = 0; k < 4; k++) {
        struct n10g_pass lost = { .target = target, .draws = &sixb, .ndraws = 1 };
        n10g_test_fault();
        if (!n10g_pass(&lost)) {
            puts("R3b FAIL the wanted fault passed");
            failed++;
        }
        if (k == 3) {                               /* the fourth is one more than the rebuild limit: it stays failed */
            struct n10g_pass dead = { .target = target, .draws = &sixb, .ndraws = 1 };
            if (!n10g_pass(&dead)) {
                puts("R3b FAIL a pass after the rebuild limit");
                failed++;
            }
            break;
        }
        run(target, 0, blue, &sixb, 1, "c6b again");
        judge(target, CS_SAMPLERS, "c6b again");
        struct n10g_draw five = quad(p5, full, NULL);
        five.ftex[0] = t2;
        five.fsmp[0] = slinear;
        run(target, 0, blue, &five, 1, "c5 again");
        judge(target, CS_LINEAR, "c5 again");
    }

refused:;
    const char *const bad[2] = { "n10c_loop_fs", "n10c_bits_fs" };
    for (unsigned i = 0; i < 2; i++) {
        const struct n10g_pipeline_desc d = desc("n10c2_vs", bad[i]);
        char why[160] = "";
        const void *p = n10g_pipeline(&d, why, sizeof(why));
        printf("R3b refuse %s: %s\n", bad[i], p ? "ACCEPTED" : why);
        failed += p != NULL || !why[0];
    }
    /* still usable */
    if (!pipeline(&d2, "c2 again"))
        failed++;
    size_t len;
    void *bc = load("n10c6_fs", &len);
    n10g_survey(bc, len, "n10c6", say);
    printf("R3b sum fail=%u\n", failed);
    return failed != 0;
}
