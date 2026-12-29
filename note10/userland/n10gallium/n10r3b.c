/* R3b (GPU design 54.6 2/3, host only): our own metallib's functions (n10metal/n10c2.metal, bitcode made on a Mac) translated by
 * n10air.c and drawn through n10g.c on softpipe: the draws of the device's parts C2..C7 (n10c_scenes.h) against the same expected
 * pictures, then the two shaders that must be refused with a reason while the process stays usable.
 * usage: n10r3b <dir with <function>.bc> [translate]     translate: build the pipelines only (with N10_R3B=drm: Mali compile, no
 * picture, on the panfrost no-op shim)
 * v690 (gpu-port 101.3), built with -DN10_SCENES as n10gallium_scenes: the same scenes drawn by the panfrost driver over the mock kernel
 * (n10drm.c, n10k_mock.c), which draws nothing, so no pixel is looked at: only "no assertion, no refusal" */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n10g.h"
#include "n10c_scenes.h"
#include "n10drm.h"

#ifdef N10_SCENES
#define PX(bad) ((void)(bad), 0)        /* the mock kernel draws nothing */
#else
#define PX(bad) (bad)
/* what n10drm.c provides on the device; softpipe has no jobs */
uint32_t n10_drm_jobs, n10_drm_last_status = 1;
uint32_t n10_drm_live(void) { return 0; }
uint64_t n10_drm_bytes(void) { return 0; }
#endif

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
    d.colour[0].format = 70;
    d.colour[0].write_mask = 15;
    d.colour[0].src_rgb = d.colour[0].src_alpha = 1;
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
    p.target[0] = target;
    p.load[0] = keep;
    memcpy(p.clear[0], clear, sizeof(p.clear[0]));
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

    if (n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4)) {
        printf("R3b FAIL read %s\n", what);
        failed++;
        return;
    }
    const unsigned bad = cs_bad(scene, px);
    printf("R3b %s px=%u/%u p=%08x/%08x want=%08x/%08x\n", what, CS_SIZE * CS_SIZE - bad, CS_SIZE * CS_SIZE, px[20 * 64 + 20],
           px[44 * 64 + 44], cs_want(scene, 20, 20), cs_want(scene, 44, 44));
    failed += PX(bad != 0);
}

/* v682 (gpu-port 71.6): C22..C27. formats[t] 0 = the pipeline has none; masks[t] = Metal's write mask */
static struct n10g_pipeline_desc tdesc(const char *fs, const uint32_t formats[3], const uint32_t masks[3])
{
    struct n10g_pipeline_desc d = desc("n10c2_vs", fs);

    for (unsigned t = 0; t < 3; t++) {
        d.colour[t].format = formats[t];
        d.colour[t].write_mask = masks[t];
        d.colour[t].src_rgb = d.colour[t].src_alpha = 1;
    }
    return d;
}

static void targets_pass(void *const target[3], const struct n10g_draw *draws, uint32_t n, const char *what)
{
    static const float back[4] = { 0.2f, 0.4f, 0.6f, 1 };
    struct n10g_pass p;

    memset(&p, 0, sizeof(p));
    for (unsigned t = 0; t < 3; t++) {
        p.target[t] = target[t];
        if (t < 2)
            memcpy(p.clear[t], back, sizeof(back));
    }
    p.draws = draws;
    p.ndraws = n;
    if (n10g_pass(&p) || p.refused) {
        printf("R3b FAIL pass %s refused=%u\n", what, p.refused);
        failed++;
    }
}

static void halves(void *target, uint32_t l, uint32_t r, const char *what)
{
    static uint32_t px[CS_SIZE * CS_SIZE];

    if (n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4)) {
        printf("R3b FAIL read %s\n", what);
        failed++;
        return;
    }
    const unsigned bad = cs_halves_bad(px, l, r);
    printf("R3b %s px=%u/%u p=%08x/%08x want=%08x/%08x\n", what, CS_SIZE * CS_SIZE - bad, CS_SIZE * CS_SIZE, px[10 * 64 + 10],
           px[10 * 64 + 50], l, r);
    failed += PX(bad != 0);
}

static const uint32_t two[3] = { 70, 70, 0 }, full[3] = { 15, 15, 0 }, only1[3] = { 0, 15, 0 }, only0[3] = { 15, 0, 0 },
                      three[3] = { 70, 70, 55 }, all[3] = { 15, 15, 15 }, bgra[3] = { 80, 80, 55 };

static void *texture(uint32_t format, uint32_t w, uint32_t h, const void *data, size_t row)
{
    void *t = n10g_texture(format, w, h, 1);

    if (!t || (data && n10g_write(t, 0, 0, 0, w, h, data, row))) {
        printf("R3b FAIL texture %u\n", format);
        exit(1);
    }
    return t;
}

/* v685 (gpu-port 83.5): C33 (a) to (d) and C34 without surfaces, the calls n10gpuc.m makes through Metal */
static uint32_t level_px[CS33_W * CS33_H];

/* the texels of level k that are wrong; bits < 0: a generated level */
static uint32_t level_bad(void *t, uint32_t format, uint32_t k, int bits)
{
    const uint32_t w = cs33_side(CS33_W, k), h = cs33_side(CS33_H, k), bytes = format == 43 ? 2 : 4;

    memset(level_px, 0x5a, sizeof(level_px));
    if (n10g_read(t, k, 0, 0, w, h, level_px, w * bytes))
        return w * h;
    return bits < 0 ? cs33_mean_bad(level_px, format, w * h) : cs33_colour_bad(level_px, format, w * h, (uint32_t)bits);
}

/* one draw of a full quad into level k of a texture; returns CS_SIZE when the pass failed */
static uint32_t level_pass(void *t, uint32_t k, const struct n10g_draw *one)
{
    struct n10g_pass p;

    memset(&p, 0, sizeof(p));
    p.target[0] = t;
    p.level[0] = k;
    p.draws = one;
    p.ndraws = 1;
    return n10g_pass(&p) || p.refused ? CS_SIZE : 0;
}

static void levels_check(uint32_t format, void *target, void *positions)
{
    const uint32_t bytes = format == 43 ? 2 : 4;
    static uint32_t px[CS_SIZE * CS_SIZE], data[CS33_W * CS33_H];
    static const float zero[4] = { 0, 0, 0, 0 };
    void *t = n10g_texture(format, CS33_W, CS33_H, CS33_LEVELS), *m = n10g_texture(format, CS33_W, CS33_H, CS33_LEVELS),
         *d = n10g_texture(format, CS33_W, CS33_H, CS33_LEVELS);
    struct n10g_pipeline_desc pd = desc("n10c5_vs", "n10c33_fs"), pf = desc("n10c2_vs", "n10c_fs");

    pf.colour[0].format = format;
    void *sample = pipeline(&pd, "c33 sample"), *fill = pipeline(&pf, "c33 fill");
    pd.colour[0].format = format;
    void *down = pipeline(&pd, "c33 down");
    const struct n10g_sampler_desc nearest = { .mip_filter = 1, .lod_max = 16 },
                                   linear = { .min_filter = 1, .mag_filter = 1, .mip_filter = 1, .lod_max = 16 };
    void *snear = n10g_sampler(&nearest), *slinear = n10g_sampler(&linear);
    uint32_t a = 0, b = 0, c = 0, dd = 0, red = 0;
    float lod;

    if (!t || !m || !d || !sample || !fill || !down || !snear || !slinear || n10g_texture(format, CS33_W, CS33_H, CS33_LEVELS + 1)) {
        printf("R3b FAIL c33-%u objects\n", format);
        failed++;
        return;
    }
    /* (a) written by the CPU, sampled by level */
    for (uint32_t k = 0; k < CS33_LEVELS; k++) {
        const uint32_t w = cs33_side(CS33_W, k), h = cs33_side(CS33_H, k);

        cs33_colour(data, format, w * h, k + 1);
        if (n10g_write(t, k, 0, 0, w, h, data, w * bytes))
            a += CS_SIZE;
    }
    for (uint32_t k = 0; k < CS33_LEVELS; k++) {
        struct n10g_draw one = quad(sample, positions, NULL);

        lod = (float)k;
        one.ftex[0] = t;
        one.fsmp[0] = snear;
        one.fbuf[0].bytes = &lod;
        one.fbuf[0].length = sizeof(lod);
        run(target, 0, zero, &one, 1, "c33a");
        if (n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4))
            a += CS_SIZE * CS_SIZE;
        else
            for (uint32_t i = 0; i < CS_SIZE * CS_SIZE; i++)
                a += px[i] != cs33_seen(k + 1);
    }
    /* (b) a pass into each level */
    for (uint32_t k = 0; k < CS33_LEVELS; k++) {
        const uint32_t bits = CS33_LEVELS - k;
        float colour[16];
        struct n10g_draw one = quad(fill, positions, NULL);

        for (unsigned i = 0; i < 16; i++)
            colour[i] = (float)(bits >> (i & 3) & 1);
        one.vbuf[1].bytes = colour;
        one.vbuf[1].length = sizeof(colour);
        b += level_pass(t, k, &one);
        b += level_bad(t, format, k, (int)bits);
        if (k == 1)
            red = format == 43 ? level_px[0] & 0xffffu : level_px[0];
    }
    /* (c) generated levels */
    cs33_pattern(data, format);
    if (n10g_write(m, 0, 0, 0, CS33_W, CS33_H, data, CS33_W * bytes) || n10g_mipmaps(m))
        c += CS_SIZE;
    for (uint32_t k = 1; k < CS33_LEVELS; k++)
        c += level_bad(m, format, k, -1);
    /* (d) level k drawn from level k - 1 of the same texture */
    if (n10g_write(d, 0, 0, 0, CS33_W, CS33_H, data, CS33_W * bytes))
        dd += CS_SIZE;
    for (uint32_t k = 1; k < CS33_LEVELS; k++) {
        struct n10g_draw one = quad(down, positions, NULL);

        lod = (float)(k - 1);
        one.ftex[0] = d;
        one.fsmp[0] = slinear;
        one.fbuf[0].bytes = &lod;
        one.fbuf[0].length = sizeof(lod);
        dd += level_pass(d, k, &one);
        dd += level_bad(d, format, k, -1);
    }
    printf("R3b c33-%u a=%u b=%u c=%u d=%u red=%08x\n", format, a, b, c, dd, red);
    failed += PX(a || b || c || dd || (format == 43 && red != 0xfc00));
    n10g_release(t);
    n10g_release(m);
    n10g_release(d);
}

static void copies_check(void)
{
    static uint32_t px[64 * 64];
    void *s = n10g_texture(80, 64, 64, 3), *d = n10g_texture(80, 64, 64, 3), *other = n10g_texture(70, 64, 64, 1);
    uint32_t bad = 0;

    if (!s || !d || !other) {
        puts("R3b FAIL c34 objects");
        failed++;
        return;
    }
    cs34_fill(px, 64, 64, 1);
    bad += n10g_write(s, 0, 0, 0, 64, 64, px, 256) != 0;
    cs34_fill(px, 32, 32, 2);
    bad += n10g_write(s, 1, 0, 0, 32, 32, px, 128) != 0;
    cs34_fill(px, 64, 64, 3);
    bad += n10g_write(d, 0, 0, 0, 64, 64, px, 256) != 0;
    cs34_fill(px, 16, 16, 4);
    bad += n10g_write(d, 2, 0, 0, 16, 16, px, 64) != 0;
    bad += n10g_copy(s, 1, 4, 6, 20, 10, d, 0, 30, 40) != 0;
    bad += n10g_copy(s, 0, 10, 12, 8, 8, d, 2, 4, 4) != 0;
    /* refused: two formats, outside the level */
    bad += n10g_copy(s, 0, 0, 0, 8, 8, other, 0, 0, 0) != -1;
    bad += n10g_copy(s, 0, 0, 0, 8, 8, d, 2, 12, 0) != -1;
    bad += n10g_read(d, 0, 0, 0, 64, 64, px, 256) != 0;
    bad += PX(cs34_bad(px, 64, 64, 30, 40, 20, 10, 4, 6, 2, 3));
    bad += n10g_read(d, 2, 0, 0, 16, 16, px, 64) != 0;
    bad += PX(cs34_bad(px, 16, 16, 4, 4, 8, 8, 10, 12, 1, 4));
    printf("R3b c34 bad=%u\n", bad);
    failed += bad != 0;
    n10g_release(s);
    n10g_release(d);
    n10g_release(other);
}

/* v689 (gpu-port 97.5): C38 (a), (b) and (c) over softpipe, the calls n10gpuc.m makes through Metal */
static void volume_check(void *target, void *positions)
{
    static uint32_t bytes[16 * 16 * 16], px[CS_SIZE * CS_SIZE];
    static uint16_t halves[16 * 16 * 16 * 4];
    static const float zero[4] = { 1, 0, 0, 1 };
    struct n10g_pipeline_desc pd = desc("n10c5_vs", "n10c38_fs");
    void *sample = pipeline(&pd, "c38");
    void *a = n10g_texture3(80, 16, 16, 16), *b = n10g_texture3(115, 16, 16, 32), *flat = texture(70, 16, 16, NULL, 0);
    const struct n10g_sampler_desc nearest = { .lod_max = 16 }, linear = { .min_filter = 1, .mag_filter = 1, .lod_max = 16 },
                                   wrap = { .r = 2, .lod_max = 16 };
    void *snear = n10g_sampler(&nearest), *slinear = n10g_sampler(&linear), *swrap = n10g_sampler(&wrap);

    if (!sample || !a || !b || !flat || !snear || !slinear || !swrap || n10g_texture3(80, 65, 1, 1)) {
        puts("R3b FAIL c38 objects");
        failed++;
        return;
    }
    for (uint32_t i = 0; i < 16 * 16 * 16; i++)
        bytes[i] = cs38_bgra(cs38_texel(i & 15, i >> 4 & 15, i >> 8));
    if (n10g_write3(a, 0, 0, 0, 16, 16, 16, bytes, 64, 1024))
        failed++;
    for (uint32_t half = 0; half < 2; half++) {
        for (uint32_t i = 0; i < 16 * 16 * 16; i++) {
            const uint32_t v = cs38_texel(i & 15, i >> 4 & 15, (i >> 8) + 16 * half);
            for (uint32_t c = 0; c < 4; c++)
                halves[i * 4 + c] = cs38_half(v >> (8 * c) & 0xff);
        }
        if (n10g_write3(b, 0, 0, 16 * half, 16, 16, 16, halves, 128, 2048))
            failed++;
    }
    const struct { void *t, *s; float z; unsigned d; int linear, repeat, black; } k[] = {
        { a, snear, 5.5f / 16, 16, 0, 0, 0 }, { a, slinear, 6.0f / 16, 16, 1, 0, 0 }, { b, slinear, 16.0f / 32, 32, 1, 0, 0 },
        { b, snear, 20.5f / 32, 32, 0, 0, 0 }, { NULL, snear, 0.5f, 16, 0, 0, 1 }, { flat, snear, 0.5f, 16, 0, 0, 1 },
        { a, swrap, 1.0f + 2.5f / 16, 16, 0, 1, 0 }, { a, snear, 1.0f + 2.5f / 16, 16, 0, 0, 0 } };
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        struct n10g_draw one = quad(sample, positions, NULL);
        float z = k[i].z;

        one.ftex[0] = k[i].t;
        one.fsmp[0] = k[i].s;
        one.fbuf[0].bytes = &z;
        one.fbuf[0].length = sizeof(z);
        run(target, 0, zero, &one, 1, "c38");
        const unsigned bad = n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4)
                                 ? CS_SIZE * CS_SIZE
                                 : cs38_bad(px, k[i].d, z, k[i].linear, k[i].repeat, k[i].black);
        printf("R3b c38-%u bad=%u\n", i, bad);
        failed += PX(bad != 0);
    }
}

/* v690 C40 (gpu-port 101.3), the calls n10gpuc.m makes through Metal: both stages read words of buffer 0 from a buffer at offset 0 and 256,
 * from bytes, from a buffer too short for the fragment's words, and from a buffer the CPU changed between two passes */
static void c40_check(void *target, void *positions)
{
    static const uint32_t w[5][4] = { { 11, 23, 37, 53 }, { 61, 73, 87, 103 }, { 111, 123, 137, 153 }, { 161, 173, 187, 203 },
                                      { 211, 223, 237, 253 } };
    static uint32_t px[CS_SIZE * CS_SIZE];
    struct n10g_pipeline_desc pd = desc("n10c40_vs", "n10c40_fs");
    void *p = pipeline(&pd, "c40"), *map = NULL, *u = n10g_buffer(512, &map), *brief = buffer(w[3], 8);
    const struct { unsigned word, offset; int bytes, brief; } k[] = { { 0, 0, 0, 0 }, { 1, 256, 0, 0 }, { 2, 0, 1, 0 }, { 3, 0, 0, 1 },
                                                                     { 0, 0, 0, 0 }, { 4, 0, 0, 0 } };

    if (!p || !u) {
        puts("R3b FAIL c40 objects");
        failed++;
        return;
    }
    memset(map, 0, 512);
    memcpy(map, w[0], 16);
    memcpy((uint8_t *)map + 256, w[1], 16);
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        struct n10g_draw d = quad(p, NULL, NULL);
        unsigned bad = 0;

        if (k[i].word == 4)
            memcpy(map, w[4], 16);                  /* the CPU writes between the two passes */
        d.vbuf[1].buffer = positions;
        for (unsigned s = 0; s < 2; s++) {
            struct n10g_bind *b = s ? &d.fbuf[0] : &d.vbuf[0];

            if (k[i].bytes) {
                b->bytes = w[2];
                b->length = 16;
            } else {
                b->buffer = k[i].brief ? brief : u;
                b->offset = k[i].offset;
            }
        }
        run(target, 0, (const float[4]){ 0, 0, 1, 1 }, &d, 1, "c40");
        const uint32_t *q = w[k[i].word];
        const uint32_t want = q[0] | q[1] << 8 | (k[i].brief ? 0 : q[2] << 16 | q[3] << 24);

        if (n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4))
            bad = CS_SIZE * CS_SIZE;
        else
            for (unsigned j = 0; j < CS_SIZE * CS_SIZE; j++)
                bad += px[j] != want;
        printf("R3b c40-%u bad=%u p=%08x want=%08x\n", i, bad, px[0], want);
        failed += PX(bad != 0);
    }
    n10g_release(u);
    n10g_release(brief);
}

static const char *const c43_fs[6] = { "n10c43_a_fs", "n10c43_b_fs", "n10c43_c_fs", "n10c43_e_fs", "n10c43_f_fs", "n10c43_g_fs" };

/* v691 C43 (gpu-port 105.4): the loop shaders against the CPU's model, the calls n10gpuc.m makes through Metal */
static void c43_check(void *target, void *positions)
{
    static uint32_t px[CS_SIZE * CS_SIZE], texels[16];
    void *p[6];

    cs43_texels(texels);
    void *t = texture(70, 16, 1, texels, 64);
    const struct n10g_sampler_desc nearest = { .lod_max = 16 };
    void *s = n10g_sampler(&nearest);

    for (unsigned i = 0; i < 6; i++) {
        const struct n10g_pipeline_desc pd = desc("n10c2_vs", c43_fs[i]);
        if (!(p[i] = pipeline(&pd, c43_fs[i])))
            return;
    }
    for (unsigned i = 0; i < CS43_CASES; i++) {
        struct n10g_draw d = quad(p[cs43_u[i][3]], positions, positions);
        unsigned bad = 0;

        d.fbuf[0].bytes = cs43_u[i];
        d.fbuf[0].length = 16;
        d.ftex[0] = t;
        d.fsmp[0] = s;
        run(target, 0, (const float[4]){ 0, 0, 1, 0 }, &d, 1, "c43");
        const uint32_t want = cs43_want(i);
        if (n10g_read(target, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4))
            bad = CS_SIZE * CS_SIZE;
        else
            for (unsigned j = 0; j < CS_SIZE * CS_SIZE; j++)
                bad += px[j] != want;
        printf("R3b c43-%u bad=%u p=%08x want=%08x\n", i, bad, px[0], want);
        failed += PX(bad != 0);
    }
}

#ifdef N10_SCENES
/* the C scenes whose shaders softpipe cannot run (a target read in the shader) or that the host does not judge: one draw each */
static void scenes_more(void *t4, void *nearest)
{
    static const uint32_t cover[3] = { 70, 0, 55 };
    static const uint8_t zero[4096];
    void *blob = buffer(zero, sizeof(zero)), *whole = buffer(cs_full, sizeof(cs_full));
    struct n10g_pipeline_desc list[] = { tdesc("n10c24_read_fs", cover, only0), tdesc("n10c25_fs", two, only0), tdesc("n10c29_fs", bgra, all),
                                         desc("n10c5_vs", "n10c33_fs"), desc("n10c39_vs", "n10c39_fs") };
    const uint32_t *const formats[] = { cover, two, bgra, NULL, NULL };
    static const char *const names[] = { "c24b", "c25", "c29", "c33", "c39" };

    for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        void *p = pipeline(&list[i], names[i]), *target[3] = { NULL, NULL, NULL };

        for (unsigned t = 0; t < 3; t++) {
            const uint32_t format = formats[i] ? formats[i][t] : t ? 0 : 70;

            if (format)
                target[t] = texture(format, CS_SIZE, CS_SIZE, NULL, 0);
        }
        if (!p)
            continue;
        struct n10g_draw d = quad(p, whole, whole);
        for (unsigned s = 0; s < 4; s++) {
            if (s >= 1)
                d.vbuf[s].buffer = blob;
            d.fbuf[s].buffer = blob;
        }
        d.ftex[0] = d.ftex[1] = t4;
        d.fsmp[0] = d.fsmp[1] = nearest;
        targets_pass(target, &d, 1, names[i]);
        for (unsigned t = 0; t < 3; t++)
            if (target[t])
                n10g_release(target[t]);
    }
}
#endif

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
    d4.colour[0].blend = 1;
    d4.colour[0].dst_rgb = d4.colour[0].dst_alpha = 5;                  /* one, one minus source alpha */
    void *p2 = pipeline(&d2, "c2"), *p3 = pipeline(&d3, "c3"), *p4 = pipeline(&d4, "c4"), *p5 = pipeline(&d5, "c5"),
         *p6 = pipeline(&d6, "c6"), *p6b = pipeline(&d6b, "c6b");

    /* v682: the pipelines of C22..C27. 80/80/55 with masks f/0/0 is built, not refused (71.6) */
    const uint32_t cover[3] = { 70, 0, 55 }, none0[3] = { 0, 0, 15 };
    struct n10g_pipeline_desc d22 = tdesc("n10c22_fs", two, full), d23a = tdesc("n10c22_fs", two, only1),
                              d23b = tdesc("n10c22_fs", two, only0), d24a = tdesc("n10c24_add_fs", cover, none0),
                              d26 = tdesc("n10c26_fs", three, all), d27 = tdesc("n10c27_fs", two, full),
                              dbg = tdesc("n10c22_fs", bgra, only0);
    d24a.colour[2].blend = 1;
    d24a.colour[2].src_rgb = d24a.colour[2].src_alpha = 1;
    d24a.colour[2].dst_rgb = d24a.colour[2].dst_alpha = 1;              /* one, one */
    void *p22 = pipeline(&d22, "c22"), *p23a = pipeline(&d23a, "c23a"), *p23b = pipeline(&d23b, "c23b"),
         *p24a = pipeline(&d24a, "c24a"), *p26 = pipeline(&d26, "c26"), *p27 = pipeline(&d27, "c27");
    pipeline(&dbg, "80/80/55");
#ifndef N10_SCENES     /* n10g_max_rt is in the softpipe build only (N10_HOSTSW) */
    /* v683 (75.3): softpipe does not look at max_rt, panfrost does: a target above it gets the blend mode OFF */
    const struct { const void *p; unsigned want; const char *what; } rt[] = { { p22, 1, "c22" }, { p24a, 2, "c24a" }, { p26, 2, "c26" },
                                                                              { p27, 1, "c27" } };
    for (unsigned i = 0; i < 4; i++) {
        const unsigned got = n10g_max_rt(rt[i].p);
        printf("R3b max_rt %s %u want %u\n", rt[i].what, got, rt[i].want);
        failed += got != rt[i].want;
    }
#endif

    if (argc > 2) {
        /* the panfrost compile only: softpipe has no framebuffer fetch */
        struct n10g_pipeline_desc d24b = tdesc("n10c24_read_fs", cover, only0), d25 = tdesc("n10c25_fs", two, only0),
                                  d29 = tdesc("n10c29_fs", bgra, all);
        pipeline(&d24b, "c24b");
        pipeline(&d25, "c25");
        pipeline(&d29, "c29");
        const struct n10g_pipeline_desc d33 = desc("n10c5_vs", "n10c33_fs");
        pipeline(&d33, "c33");
        const struct n10g_pipeline_desc d38 = desc("n10c5_vs", "n10c38_fs"), d39 = desc("n10c39_vs", "n10c39_fs");
        pipeline(&d38, "c38");
        pipeline(&d39, "c39");
        const struct n10g_pipeline_desc d40 = desc("n10c40_vs", "n10c40_fs");
        pipeline(&d40, "c40");
        for (unsigned i = 0; i < 6; i++) {
            const struct n10g_pipeline_desc d43 = desc("n10c2_vs", c43_fs[i]);
            pipeline(&d43, c43_fs[i]);
        }
        printf("R3b sum fail=%u\n", failed);
        return failed != 0;
    }
    void *target = texture(70, CS_SIZE, CS_SIZE, NULL, 0);
    if (failed)
        goto refused;

    levels_check(80, target, buffer(cs_full, sizeof(cs_full)));
    volume_check(target, buffer(cs_full, sizeof(cs_full)));
    c40_check(target, buffer(cs_full, sizeof(cs_full)));
    c43_check(target, buffer(cs_full, sizeof(cs_full)));
    levels_check(43, target, buffer(cs_full, sizeof(cs_full)));
    copies_check();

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

    /* C22..C27 */
    {
        void *red = buffer(cs_red, sizeof(cs_red)), *whole = buffer(cs_full, sizeof(cs_full)), *half = buffer(cs_left, sizeof(cs_left));
        void *a = texture(70, CS_SIZE, CS_SIZE, NULL, 0), *b = texture(70, CS_SIZE, CS_SIZE, NULL, 0),
             *c = texture(55, CS_SIZE, CS_SIZE, NULL, 0);
        void *const ab[3] = { a, b, NULL }, *const ac[3] = { a, NULL, c }, *const just_a[3] = { a, NULL, NULL };
        struct n10g_draw d = quad(p22, whole, red);

        targets_pass(ab, &d, 1, "c22");
        halves(a, CS_T_RED, CS_T_RED, "c22-0");
        halves(b, CS_T_CYAN, CS_T_CYAN, "c22-1");
        d.pipeline = p23a;
        targets_pass(ab, &d, 1, "c23a");
        halves(a, CS_T_CLEAR, CS_T_CLEAR, "c23a-0");
        halves(b, CS_T_CYAN, CS_T_CYAN, "c23a-1");
        d.pipeline = p23b;
        targets_pass(ab, &d, 1, "c23b");
        halves(a, CS_T_RED, CS_T_RED, "c23b-0");
        halves(b, CS_T_CLEAR, CS_T_CLEAR, "c23b-1");
        d.pipeline = p26;
        targets_pass(just_a, &d, 1, "c26");
        halves(a, CS_T_RED, CS_T_RED, "c26");
        d.pipeline = p27;
        targets_pass(ab, &d, 1, "c27");
        halves(a, 0, 0, "c27-0");
        halves(b, 0, 0, "c27-1");
        /* C24's first half: two additive draws into target 2; the value itself is read (softpipe cannot read a target in a shader) */
        struct n10g_draw adds[2] = { quad(p24a, whole, red), quad(p24a, half, red) };
        targets_pass(ac, adds, 2, "c24a");
        static float cv[CS_SIZE * CS_SIZE];
        unsigned bad = 0;
        if (n10g_read(c, 0, 0, 0, CS_SIZE, CS_SIZE, cv, CS_SIZE * 4))
            bad = CS_SIZE * CS_SIZE;
        else
            for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++) {
                const float off = cv[i] - (i % CS_SIZE < 32 ? 0.4f : 0.2f);
                bad += off > 0.001f || off < -0.001f;
            }
        printf("R3b c24-add px=%u/%u\n", CS_SIZE * CS_SIZE - bad, CS_SIZE * CS_SIZE);
        failed += PX(bad != 0);
        /* 71.3: N10_MRT=0 draws target 0 only; target 1 keeps what it had */
        setenv("N10_MRT", "0", 1);
        void *old = pipeline(&d22, "c22 mrt=0");
        d = quad(old, whole, red);
        static uint32_t green[CS_SIZE * CS_SIZE];
        for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++)
            green[i] = 0xff00ff00u;
        if (n10g_write(b, 0, 0, 0, CS_SIZE, CS_SIZE, green, CS_SIZE * 4))
            failed++;
        targets_pass(ab, &d, 1, "mrt0");
        halves(a, CS_T_RED, CS_T_RED, "mrt0-0");
        halves(b, 0xff00ff00u, 0xff00ff00u, "mrt0-1");
        unsetenv("N10_MRT");
    }

    /* v683 (75.3 item 2): a format 70 pipeline is refused for a format 80 target; a format 80 pipeline draws into it (S5) */
    {
        void *red = buffer(cs_red, sizeof(cs_red)), *whole = buffer(cs_full, sizeof(cs_full));
        void *rgba = texture(70, CS_SIZE, CS_SIZE, NULL, 0), *swapped = texture(80, CS_SIZE, CS_SIZE, NULL, 0);
        struct n10g_pipeline_desc d80 = desc("n10c2_vs", "n10c2_fs");
        d80.colour[0].format = 80;
        void *p80 = pipeline(&d80, "c2 format 80");
        struct n10g_draw d = quad(p2, whole, red);
        struct n10g_pass wrong = { .target = { swapped }, .draws = &d, .ndraws = 1 };
        if (n10g_pass(&wrong) || wrong.refused != 1) {
            printf("R3b FAIL format 70 into 80 refused=%u\n", wrong.refused);
            failed++;
        }
        run(rgba, 0, blue, &d, 1, "fmt70");
        d.pipeline = p80;
        run(swapped, 0, blue, &d, 1, "fmt80");
        static uint32_t x70[CS_SIZE * CS_SIZE], x80[CS_SIZE * CS_SIZE];
        unsigned bad = CS_SIZE * CS_SIZE;
        if (!n10g_read(rgba, 0, 0, 0, CS_SIZE, CS_SIZE, x70, CS_SIZE * 4) && !n10g_read(swapped, 0, 0, 0, CS_SIZE, CS_SIZE, x80, CS_SIZE * 4)) {
            bad = 0;
            for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++)
                bad += x80[i] != ((x70[i] & 0xff00ff00u) | (x70[i] & 0xffu) << 16 | (x70[i] >> 16 & 0xffu));
        }
        printf("R3b format80 px=%u/%u p=%08x/%08x\n", CS_SIZE * CS_SIZE - bad, CS_SIZE * CS_SIZE, x70[0], x80[0]);
        failed += PX(bad != 0);
    }

    /* v684 (gpu-port 79.3, C31): draw into 80 and sample through an 81 view; sample format 10 through a format 1 view, also after its parent went */
    {
        static const float colour[16] = { CS_H, 1, 0, 1, CS_H, 1, 0, 1, CS_H, 1, 0, 1, CS_H, 1, 0, 1 };
        static const struct n10g_sampler_desc nearest = { .lod_max = 16.0f };
        static uint8_t ramp8[CS_SIZE * CS_SIZE];
        static uint32_t px[CS_SIZE * CS_SIZE];
        for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++)
            ramp8[i] = (uint8_t)(i % CS_SIZE * 3 + i / CS_SIZE);
        struct n10g_pipeline_desc dd = desc("n10c2_vs", "n10c_fs");
        dd.colour[0].format = 80;
        void *draw80 = pipeline(&dd, "views 80"), *snear = n10g_sampler(&nearest);
        void *col = buffer(colour, sizeof(colour)), *whole = buffer(cs_full, sizeof(cs_full));
        void *bgra8 = texture(80, CS_SIZE, CS_SIZE, NULL, 0), *red8 = texture(10, CS_SIZE, CS_SIZE, ramp8, CS_SIZE);
        void *into = texture(70, CS_SIZE, CS_SIZE, NULL, 0);
        struct n10g_draw d = quad(draw80, whole, col);
        run(bgra8, 0, blue, &d, 1, "views draw");
        void *srgb = n10g_view(bgra8, 81), *alpha = n10g_view(red8, 1), *no = n10g_view(red8, 70);
        unsigned near = 0, exact = 0;
        if (!srgb || !alpha || no || !snear) {
            printf("R3b FAIL views made %d %d %d\n", !!srgb, !!alpha, !!no);
            failed++;
        } else {
            struct n10g_draw five = quad(p5, whole, NULL);
            five.fsmp[0] = snear;
            five.ftex[0] = srgb;
            run(into, 0, blue, &five, 1, "view 81");
            if (!n10g_read(into, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4))
                for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++) {          /* sRGB 128 is linear 55 */
                    const int r = (int)(px[i] & 0xff);
                    near += r >= 54 && r <= 56 && (px[i] & 0xffffff00u) == 0xff00ff00u;
                }
            n10g_release(red8);             /* the view holds the memory */
            five.ftex[0] = alpha;
            run(into, 0, blue, &five, 1, "view 1");
            if (!n10g_read(into, 0, 0, 0, CS_SIZE, CS_SIZE, px, CS_SIZE * 4))
                for (unsigned i = 0; i < CS_SIZE * CS_SIZE; i++)
                    exact += px[i] == cs_rgba(0, 0, 0, ramp8[i]);
        }
        printf("R3b views srgb=%u/%u a8=%u/%u\n", near, CS_SIZE * CS_SIZE, exact, CS_SIZE * CS_SIZE);
        failed += PX(near != CS_SIZE * CS_SIZE || exact != CS_SIZE * CS_SIZE);
    }

    /* v680 (design 62.2 / 62.6): a failed pass loses the context; objects made before it draw right in the new one */
#ifdef N10_SCENES
    scenes_more(t4, snear);
#else
    for (unsigned k = 0; k < 4; k++) {
        struct n10g_pass lost = { .target = { target }, .draws = &sixb, .ndraws = 1 };
        n10g_test_fault();
        if (!n10g_pass(&lost)) {
            puts("R3b FAIL the wanted fault passed");
            failed++;
        }
        if (k == 3) {                               /* the fourth is one more than the rebuild limit: it stays failed */
            struct n10g_pass dead = { .target = { target }, .draws = &sixb, .ndraws = 1 };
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
#endif

refused:;
    const char *const bad[1] = { "n10c_bits_fs" };          /* v691: loops are translated (c43) */
    for (unsigned i = 0; i < 1; i++) {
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
