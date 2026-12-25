/*
 * v669 (GPU design 28.6): a clear-only fragment job for Mali-G76 (the v7 layouts of Mesa's genxml), built in one zeroed page.
 * Shared by the tool (ladder F) and the bundle (render pass with a clear).
 */
#ifndef N10_GPU_FRAG_H
#define N10_GPU_FRAG_H

#include <stdint.h>

#define N10_FR_JOB      0x000u          /* fragment job: header 32 bytes, payload 32 bytes */
#define N10_FR_FBD      0x080u          /* framebuffer: parameters 64 bytes, padding 64 bytes */
#define N10_FR_RT       0x100u          /* render target 0, 64 bytes: must follow the framebuffer directly */
#define N10_FR_SAMPLES  0x200u          /* sample positions, 256 bytes */
#define N10_FR_BYTES    0x300u
#define N10_FR_TYPE     9u              /* job type: fragment */
#define N10_FR_MAX      2048u           /* width and height limit of this build */

/*
 * page: the descriptor page (CPU), va: its GPU address. target: GPU address of pixel (0, 0); RGBA8, linear, stride bytes per row.
 * rgba: R in bits 7:0, G 15:8, B 23:16, A 31:24 (the byte order of the pixels in memory). Returns the job's GPU address.
 */
static inline uint64_t
n10_frag_clear(uint32_t *page, uint64_t va, uint64_t target, uint32_t stride, uint32_t w, uint32_t h, uint32_t rgba)
{
	uint32_t *j = page + N10_FR_JOB / 4u, *f = page + N10_FR_FBD / 4u, *r = page + N10_FR_RT / 4u, *s = page + N10_FR_SAMPLES / 4u;
	uint64_t fbd = va + N10_FR_FBD, smp = va + N10_FR_SAMPLES;

	for (uint32_t i = 0; i < N10_FR_BYTES / 4u; i++) {
		page[i] = 0;
	}
	j[4] = 1u << 16 | N10_FR_TYPE << 1 | 1u;                /* index 1, type, 64 bit descriptor */
	j[9] = ((w - 1u) >> 4) | ((h - 1u) >> 4) << 16;         /* last tile x, y; the first tile (0, 0) is j[8] */
	j[10] = (uint32_t)fbd | 1u;                             /* tag: multi-target layout, no ZS/CRC extension, 1 target */
	j[11] = (uint32_t)(fbd >> 32);
	f[4] = (uint32_t)smp;
	f[5] = (uint32_t)(smp >> 32);
	f[8] = (w - 1u) | (h - 1u) << 16;                       /* width - 1, height - 1 */
	f[10] = (w - 1u) | (h - 1u) << 16;                      /* bound max x, y (bound min 0, 0 in f[9]) */
	f[11] = 0x01001080u;                                    /* 1 sample, tie-break 2, tile 16 x 16, 1 target, colour buffer 1024 bytes */
	f[12] = 0x00010000u;                                    /* Z internal format D24, nothing else */
	r[0] = 0x04000000u;                                     /* internal format R8G8B8A8 */
	r[1] = 0x86888299u;                                     /* write, writeback R8G8B8A8, linear, dither, swizzle RGBA, clean pixel write */
	r[8] = (uint32_t)target;
	r[9] = (uint32_t)(target >> 32);
	r[10] = stride;
	r[12] = r[13] = r[14] = r[15] = rgba;
	s[0] = 0x00800080u;                                     /* sample 0 at the pixel centre (128, 128) */
	s[32] = 0x00800080u;                                    /* origin */
	return va + N10_FR_JOB;
}

#endif /* N10_GPU_FRAG_H */
