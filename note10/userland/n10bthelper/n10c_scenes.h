/* v678 (GPU design 54.3 C): the data of the Metal parts and the pictures they must make, shared by the device (n10gpuc.m, Metal calls)
 * and the host check (n10gallium/n10r3b.c, the same draws through n10g.h on softpipe). 64 x 64, row 0 = the first row in memory, pixels
 * as little-endian RGBA8 words. All values are our own. */
#ifndef N10C_SCENES_H
#define N10C_SCENES_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define CS_SIZE 64u
#define CS_DATA static const __attribute__((unused))
enum cs_scene { CS_INDEXED, CS_BLEND, CS_NEAREST, CS_LINEAR, CS_RAMP, CS_HALF, CS_LOAD, CS_SAMPLERS, CS_SCENES };

struct cs_vertex { float pos[4]; uint8_t color[4]; };          /* stride 20 */

/* C3: a quad over NDC -0.5..0.5 (pixels 16..47), cut at x = 40 by the scissor */
CS_DATA struct cs_vertex cs_corner[4] = {
    { { -0.5f, -0.5f, 0, 1 }, { 255, 128, 0, 255 } }, { { 0.5f, -0.5f, 0, 1 }, { 255, 128, 0, 255 } },
    { { -0.5f, 0.5f, 0, 1 }, { 255, 128, 0, 255 } }, { { 0.5f, 0.5f, 0, 1 }, { 255, 128, 0, 255 } },
};
CS_DATA uint16_t cs_index16[6] = { 0, 1, 2, 2, 1, 3 };
CS_DATA uint32_t cs_index32[6] = { 0, 1, 2, 2, 1, 3 };

/* triangle strips of four float4 positions */
CS_DATA float cs_middle[16] = { -0.5f, -0.5f, 0, 1, 0.5f, -0.5f, 0, 1, -0.5f, 0.5f, 0, 1, 0.5f, 0.5f, 0, 1 };
CS_DATA float cs_full[16] = { -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1 };
CS_DATA float cs_left[16] = { -1, -1, 0, 1, 0, -1, 0, 1, -1, 1, 0, 1, 0, 1, 0, 1 };
CS_DATA float cs_right[16] = { 0, -1, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1 };
CS_DATA float cs_red[16] = { 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1 };
CS_DATA float cs_green[16] = { 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1 };
/* C4: premultiplied colours with alpha 128/255 */
#define CS_A (64.0f / 255.0f)
#define CS_H (128.0f / 255.0f)
CS_DATA float cs_glass_red[16] = { CS_A, 0, 0, CS_H, CS_A, 0, 0, CS_H, CS_A, 0, 0, CS_H, CS_A, 0, 0, CS_H };
CS_DATA float cs_glass_green[16] = { 0, CS_A, 0, CS_H, 0, CS_A, 0, CS_H, 0, CS_A, 0, CS_H, 0, CS_A, 0, CS_H };

static inline uint32_t cs_rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
    return r | g << 8 | b << 16 | (uint32_t)a << 24;
}

/* 4 x 4: texel (i, j) = (60i, 60j, 30(i + j), 255), stored as RGBA8 or BGRA8 */
static inline void cs_texels4(uint8_t out[64], int bgra)
{
    for (unsigned j = 0; j < 4; j++)
        for (unsigned i = 0; i < 4; i++) {
            uint8_t *p = out + (j * 4 + i) * 4;
            p[bgra ? 2 : 0] = (uint8_t)(60 * i);
            p[1] = (uint8_t)(60 * j);
            p[bgra ? 0 : 2] = (uint8_t)(30 * (i + j));
            p[3] = 255;
        }
}

/* 2 x 2 for linear filtering: red, green / blue, white */
CS_DATA uint8_t cs_texels2[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };

/* a half float of v (0 or a normal number up to 1) */
static inline uint16_t cs_half(float v)
{
    uint32_t u;
    memcpy(&u, &v, 4);
    if (v <= 0.0f)
        return 0;
    u += 0x1000u;                       /* round to the nearest */
    return (uint16_t)((((u >> 23) - 112u) << 10) | ((u >> 13) & 0x3ffu));
}

/* 256 x 1 RGBA16Float: red = i / 255 */
static inline void cs_ramp(uint16_t out[256 * 4])
{
    for (unsigned i = 0; i < 256; i++) {
        out[4 * i] = cs_half((float)i / 255.0f);
        out[4 * i + 1] = 0;
        out[4 * i + 2] = 0;
        out[4 * i + 3] = cs_half(1.0f);
    }
}

static inline uint32_t cs_byte(float v)
{
    return (uint32_t)(v <= 0.0f ? 0.0f : v >= 1.0f ? 255.0f : v * 255.0f + 0.5f);
}

static inline uint32_t cs_want(enum cs_scene scene, unsigned x, unsigned y)
{
    const uint32_t blue = 0xffff0000u;
    const int middle = x >= 16 && x < 48 && y >= 16 && y < 48;

    switch (scene) {
    case CS_INDEXED:
        return middle && x < 40 ? cs_rgba(255, 128, 0, 255) : blue;
    case CS_BLEND:                      /* over (51, 102, 153): red everywhere in the quad, then green where x < 32 */
        return !middle ? cs_rgba(51, 102, 153, 255) : x < 32 ? cs_rgba(45, 89, 38, 255) : cs_rgba(89, 51, 76, 255);
    case CS_NEAREST:
        return cs_rgba(60 * (x / 16), 60 * (y / 16), 30 * (x / 16 + y / 16), 255);
    case CS_LINEAR: {
        const float s = ((float)x + 0.5f) / 32.0f - 0.5f, t = ((float)y + 0.5f) / 32.0f - 0.5f;
        const float fx = s < 0 ? 0 : s > 1 ? 1 : s, fy = t < 0 ? 0 : t > 1 ? 1 : t;
        uint32_t out = 0;
        for (unsigned c = 0; c < 4; c++) {
            const float top = (1 - fx) * cs_texels2[c] + fx * cs_texels2[4 + c];
            const float bottom = (1 - fx) * cs_texels2[8 + c] + fx * cs_texels2[12 + c];
            out |= cs_byte(((1 - fy) * top + fy * bottom) / 255.0f) << (8 * c);
        }
        return out;
    }
    case CS_RAMP:
        return cs_rgba(4 * x + 2 > 255 ? 255 : 4 * x + 2, 0, 0, 255);
    case CS_HALF: {
        const float px = ((float)x + 0.5f) / 64.0f, py = ((float)y + 0.5f) / 64.0f;
        const float cr = 60.0f * (x / 16) / 255.0f, cg = 60.0f * (y / 16) / 255.0f;
        const float r = x < 32 ? (px + cr) / 2.0f : 2.0f * py - 0.5f;
        const float g = y < 16 ? 0.25f : y < 32 ? 0.5f : y < 48 ? cg : 0.75f;
        return cs_rgba(cs_byte(r), cs_byte(g), cs_byte(0.125f), 255);
    }
    case CS_LOAD:                       /* C7: red drew the left half, green (the same buffer, changed) the right */
        return x < 32 ? cs_rgba(64, 64, 191, 255) : cs_rgba(64, 191, 64, 255);
    case CS_SAMPLERS: {                 /* C6b: cs_texels2 over uv -0.5..1.5 in each quarter */
        const int repeat = x >= 32, linear = y >= 32;
        const float s = 2.0f * (((float)(x % 32) + 0.5f) / 16.0f - 0.5f) - (linear ? 0.5f : 0.0f);
        const float t = 2.0f * (((float)(y % 32) + 0.5f) / 16.0f - 0.5f) - (linear ? 0.5f : 0.0f);
        const int i = (int)floorf(s), j = (int)floorf(t);
        const float fx = linear ? s - (float)i : 0.0f, fy = linear ? t - (float)j : 0.0f;
        const int i0 = repeat ? (i & 1) : i < 0 ? 0 : i > 1 ? 1 : i, i1 = repeat ? ((i + 1) & 1) : i + 1 < 0 ? 0 : i + 1 > 1 ? 1 : i + 1;
        const int j0 = repeat ? (j & 1) : j < 0 ? 0 : j > 1 ? 1 : j, j1 = repeat ? ((j + 1) & 1) : j + 1 < 0 ? 0 : j + 1 > 1 ? 1 : j + 1;
        uint32_t out = 0;
        for (unsigned c = 0; c < 4; c++) {
            const float top = (1 - fx) * cs_texels2[j0 * 8 + i0 * 4 + c] + fx * cs_texels2[j0 * 8 + i1 * 4 + c];
            const float bottom = (1 - fx) * cs_texels2[j1 * 8 + i0 * 4 + c] + fx * cs_texels2[j1 * 8 + i1 * 4 + c];
            out |= cs_byte(((1 - fy) * top + fy * bottom) / 255.0f) << (8 * c);
        }
        return out;
    }
    default:
        return 0;
    }
}

static inline unsigned cs_tolerance(enum cs_scene scene)
{
    return scene == CS_HALF || scene == CS_SAMPLERS ? 2u : scene == CS_INDEXED ? 0u : 1u;
}

/* v682 (gpu-port 71.6): C22..C27, colour targets 0..2. RGBA8 words */
#define CS_T_RED   0xff0000ffu
#define CS_T_CYAN  0xffffff00u
#define CS_T_CLEAR 0xff996633u              /* (0.2, 0.4, 0.6, 1) */
/* C24: (cover, 1 - cover, 0, 1); cover is 0.4 in the left half, 0.2 in the right */
#define CS_T_COVER_L 0xff009966u
#define CS_T_COVER_R 0xff00cc33u
/* C29 (v683): targets 0 and 1 are BGRA8, so these are in B, G, R, A order: coverage 0.4 left, 0.2 right */
#define CS_T29_A_L 0xff669900u
#define CS_T29_A_R 0xff33cc00u
#define CS_T29_B_L 0xff006699u
#define CS_T29_B_R 0xff0033ccu

/* pixels not within 1 of l (x < 32) or r (the rest) */
static inline unsigned cs_halves_bad(const uint32_t *px, uint32_t l, uint32_t r)
{
    unsigned bad = 0;

    for (unsigned y = 0; y < CS_SIZE; y++)
        for (unsigned x = 0; x < CS_SIZE; x++) {
            const uint32_t got = px[y * CS_SIZE + x], want = x < 32 ? l : r;
            for (unsigned c = 0; c < 32; c += 8) {
                const int d = (int)(got >> c & 0xff) - (int)(want >> c & 0xff);
                if (d > 1 || d < -1) {
                    bad++;
                    break;
                }
            }
        }
    return bad;
}

/* pixels of the picture that are not within the tolerance */
static inline unsigned cs_bad(enum cs_scene scene, const uint32_t *px)
{
    const int tol = (int)cs_tolerance(scene);
    unsigned bad = 0;

    for (unsigned y = 0; y < CS_SIZE; y++)
        for (unsigned x = 0; x < CS_SIZE; x++) {
            const uint32_t got = px[y * CS_SIZE + x], want = cs_want(scene, x, y);
            for (unsigned c = 0; c < 32; c += 8) {
                const int d = (int)(got >> c & 0xff) - (int)(want >> c & 0xff);
                if (d > tol || -d > tol) {
                    bad++;
                    break;
                }
            }
        }
    return bad;
}
/*
 * v685 (gpu-port 83.5): C33 mip levels and C34 copies, for formats 80 (BGRA8) and 43 (BGR5A1). A texture of CS33_W x CS33_H with all
 * CS33_LEVELS levels. A level colour is 4 bits: R, G, B, A, each nothing or full. The pattern has four colours in every 2 x 2 block, so
 * every generated level is their mean (127.5, and 15.5 of 31, per colour; alpha full).
 */
#define CS33_W          776u
#define CS33_H          24u
#define CS33_LEVELS     10u

static inline uint32_t cs33_side(uint32_t side, uint32_t level)
{
    return side >> level ? side >> level : 1u;
}

/* one texel as the format stores it, from 0..255 (80) or 0..31 (43) */
static inline void cs33_put(void *data, uint32_t format, uint32_t i, unsigned r, unsigned g, unsigned b, unsigned a)
{
    if (format == 43u)
        ((uint16_t *)data)[i] = (uint16_t)(b | g << 5 | r << 10 | (a ? 0x8000u : 0u));
    else
        ((uint32_t *)data)[i] = cs_rgba(b, g, r, a);        /* BGRA bytes */
}

static inline void cs33_colour(void *data, uint32_t format, uint32_t n, uint32_t bits)
{
    const unsigned full = format == 43u ? 31u : 255u;

    for (uint32_t i = 0; i < n; i++)
        cs33_put(data, format, i, bits & 1u ? full : 0, bits & 2u ? full : 0, bits & 4u ? full : 0, bits & 8u ? full : 0);
}

/* the texels that are not that colour */
static inline uint32_t cs33_colour_bad(const void *data, uint32_t format, uint32_t n, uint32_t bits)
{
    uint32_t want = 0, bad = 0;

    cs33_colour(&want, format, 1, bits);
    for (uint32_t i = 0; i < n; i++)
        bad += format == 43u ? ((const uint16_t *)data)[i] != *(const uint16_t *)(const void *)&want : ((const uint32_t *)data)[i] != want;
    return bad;
}

/* what a draw that samples such a level puts into an RGBA8 target */
static inline uint32_t cs33_seen(uint32_t bits)
{
    return cs_rgba(bits & 1u ? 255 : 0, bits & 2u ? 255 : 0, bits & 4u ? 255 : 0, bits & 8u ? 255 : 0);
}

static inline void cs33_pattern(void *data, uint32_t format)
{
    const unsigned full = format == 43u ? 31u : 255u;

    for (uint32_t y = 0; y < CS33_H; y++)
        for (uint32_t x = 0; x < CS33_W; x++)
            cs33_put(data, format, y * CS33_W + x, x & 1u ? full : 0, y & 1u ? full : 0, (x ^ y) & 1u ? full : 0, full);
}

/* the texels of a generated level that are not the mean: within 2 of 255, within one step of 31 */
static inline uint32_t cs33_mean_bad(const void *data, uint32_t format, uint32_t n)
{
    uint32_t bad = 0;

    for (uint32_t i = 0; i < n; i++) {
        if (format == 43u) {
            const uint32_t v = ((const uint16_t *)data)[i];
            int off = (v & 0x8000u) == 0;

            for (unsigned c = 0; c < 15; c += 5)
                off |= (v >> c & 31u) < 15u || (v >> c & 31u) > 16u;
            bad += off != 0;
        } else {
            const uint32_t v = ((const uint32_t *)data)[i];
            int off = v >> 24 < 253u;

            for (unsigned c = 0; c < 24; c += 8)
                off |= (v >> c & 255u) < 126u || (v >> c & 255u) > 130u;
            bad += off != 0;
        }
    }
    return bad;
}

/* C34: a word that names its place, for a 4 byte format */
static inline uint32_t cs34_word(uint32_t x, uint32_t y, uint32_t seed)
{
    return 0xff000000u | seed << 16 | y << 8 | x;
}

static inline void cs34_fill(uint32_t *px, uint32_t w, uint32_t h, uint32_t seed)
{
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            px[y * w + x] = cs34_word(x, y, seed);
}

/* the texels of a w x h picture that are wrong: inside the copied rectangle the source's words from (sx, sy), outside its own */
static inline uint32_t cs34_bad(const uint32_t *px, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy, uint32_t cw, uint32_t ch,
                                uint32_t sx, uint32_t sy, uint32_t source_seed, uint32_t own_seed)
{
    uint32_t bad = 0;

    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const int in = x >= dx && x < dx + cw && y >= dy && y < dy + ch;

            bad += px[y * w + x] != (in ? cs34_word(sx + x - dx, sy + y - dy, source_seed) : cs34_word(x, y, own_seed));
        }
    return bad;
}

/*
 * v689 C38 (gpu-port 97.5): a 3D texture of 16 x 16 x d (d <= 32), sampled into a 64 x 64 target at depth z: texel (x, y, k) is (x*8+4, y*8+4, k*8+4, 255)
 */
static inline uint32_t cs38_texel(unsigned x, unsigned y, unsigned k)
{
    return (x * 8u + 4u) | (y * 8u + 4u) << 8 | (k * 8u + 4u) << 16 | 0xff000000u;
}

/* the RGBA8 word as a BGRA one */
static inline uint32_t cs38_bgra(uint32_t v)
{
    return (v & 0xff00ff00u) | (v & 0xffu) << 16 | (v >> 16 & 0xffu);
}

/* k / 255 as a half float (0 or in the normal range) */
static inline uint16_t cs38_half(unsigned k)
{
    union { float f; uint32_t u; } v = { (float)k / 255.0f };

    return (uint16_t)(k == 0u ? 0u : (((v.u >> 23) - 112u) << 10) | (v.u >> 13 & 0x3ffu));
}

/* one channel: 0 = x, 1 = y, 2 = k; nearest or trilinear; repeat in the depth, else clamp (x and y always clamp) */
static inline uint32_t cs38_want(unsigned px, unsigned py, unsigned d, float z, int linear, int repeat)
{
    const float at[3] = { (px + 0.5f) / 64.0f * 16.0f, (py + 0.5f) / 64.0f * 16.0f, z * (float)d };
    const int size[3] = { 16, 16, (int)d };
    uint32_t out = 0xff000000u;

    for (unsigned c = 0; c < 3u; c++) {
        float t = at[c] - (linear ? 0.5f : 0.0f), f;
        int i = (int)t, j;

        if ((float)i > t)
            i--;
        f = linear ? t - (float)i : 0.0f;
        j = i + 1;
        if (c == 2u && repeat) {
            i = ((i % size[c]) + size[c]) % size[c];
            j = ((j % size[c]) + size[c]) % size[c];
        } else {
            i = i < 0 ? 0 : i >= size[c] ? size[c] - 1 : i;
            j = j < 0 ? 0 : j >= size[c] ? size[c] - 1 : j;
        }
        out |= (uint32_t)((i * 8 + 4) * (1.0f - f) + (j * 8 + 4) * f + 0.5f) << (8u * c);
    }
    return out;
}

/* pixels of a 64 x 64 picture further than 1 from cs38_want (or, black != 0, not all zero) */
static inline unsigned cs38_bad(const uint32_t *px, unsigned d, float z, int linear, int repeat, int black)
{
    unsigned bad = 0;

    for (unsigned y = 0; y < 64u; y++)
        for (unsigned x = 0; x < 64u; x++) {
            const uint32_t got = px[y * 64u + x], want = black ? 0u : cs38_want(x, y, d, z, linear, repeat);

            for (unsigned c = 0; c < 32u; c += 8u) {
                const int e = (int)(got >> c & 0xffu) - (int)(want >> c & 0xffu);

                if (e > 1 || e < -1) {
                    bad++;
                    break;
                }
            }
        }
    return bad;
}

/* v688 C36 (gpu-port 93.4): the bytes of a copied surface and what a 1:1 nearest sample of it must give as an RGBA8 word */
static inline uint8_t cs36_byte(unsigned x, unsigned y, unsigned c, unsigned seed)
{
    return (uint8_t)(x * 7u + y * 13u + c * 31u + seed);
}

static inline void cs36_fill(uint8_t *base, size_t row, unsigned w, unsigned h, unsigned bpp, unsigned seed)
{
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            for (unsigned c = 0; c < bpp; c++)
                base[y * row + x * bpp + c] = c == 3u ? 255u : cs36_byte(x, y, c, seed);
}

/* bpp 1: R8, 2: RG8, 4: BGRA8 */
static inline uint32_t cs36_want(unsigned bpp, unsigned x, unsigned y, unsigned seed)
{
    const uint32_t b0 = cs36_byte(x, y, 0, seed), b1 = cs36_byte(x, y, 1, seed), b2 = cs36_byte(x, y, 2, seed);

    return bpp == 4u ? b2 | b1 << 8 | b0 << 16 | 0xff000000u : bpp == 2u ? b0 | b1 << 8 | 0xff000000u : b0 | 0xff000000u;
}

/* v691 C43 (gpu-port 105.4): loops. Constants: rounds, inner rounds, stop sum, shader (0 count, 1 texture sum with an early exit, 2 loop in a
 * loop, 3 two values that swap). Case 3 is case 0 with no round. v693: 4 a vector read and 5 a vector written at an index from the loop. */
#define CS43_CASES      7u
CS_DATA uint32_t cs43_u[CS43_CASES][4] = { { 37, 0, 0, 0 }, { 16, 0, 120, 1 }, { 5, 7, 0, 2 }, { 0, 0, 0, 0 }, { 5, 0, 0, 3 },
    { 13, 1, 0, 4 }, { 11, 0, 0, 5 } };

/* the 16 x 1 texture of shader 1: red = 3 * i + 1 */
static inline void cs43_texels(uint32_t px[16])
{
    for (unsigned i = 0; i < 16; i++)
        px[i] = 0xff000000u | (3 * i + 1);
}

/* the one colour case i must give */
static inline uint32_t cs43_want(unsigned i)
{
    const uint32_t *u = cs43_u[i];
    uint32_t x = 1, a = 10, b = 200, sum = 0, k = 0;

    switch (u[3]) {
    case 0:
        for (; k < u[0]; k++)
            x = (x * 5 + k) & 255;
        break;
    case 1:
        for (; k < u[0]; k++) {
            sum += 3 * k + 1;
            if (sum > u[2])
                break;
        }
        return 0xff000000u | (sum & 255) | (k & 255) << 8;
    case 4: {
        const uint32_t v[4] = { u[0] + 2, u[0] * 5, 77, 201 };
        for (; k < u[0]; k++)
            sum = (sum * 3 + v[(k + u[1]) & 3]) & 255;
        return 0xff000000u | sum;
    }
    case 5: {
        uint32_t v[4] = { 1, 2, 3, 4 };
        for (; k < u[0]; k++)
            v[k & 3] = (v[(k + 1) & 3] + k) & 255;
        return v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24;
    }
    case 2:
        for (; k < u[0]; k++)
            for (uint32_t j = 0; j < u[1]; j++)
                x = (x * 3 + j + k) & 255;
        break;
    default:
        for (; k < u[0]; k++) {
            const uint32_t old = a;
            a = b;
            b = old + 1;
        }
        return 0xff000000u | (a & 255) | (b & 255) << 8;
    }
    return 0xff000000u | x;
}

#endif
