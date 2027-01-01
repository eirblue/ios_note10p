/*
 * v723 (gpu-port 246.1 item 4): host test of n10_back.h. The stand-in texture copies rows as n10g_write / n10g_read do (width * 4 bytes of each
 * row); "draw" changes every pixel of the texture. clang -Wall -Werror n10_back_test.c && ./a.out
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "n10_back.h"

struct tex { uint32_t w, h; uint8_t *p; };
static int bad;

#define CHECK(c) do { if (!(c)) { bad++; printf("FAIL line %d\n", __LINE__); } } while (0)

static int
tex_write(void *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *data, size_t row)
{
	struct tex *o = t;

	(void)level; (void)x; (void)y;
	CHECK(w == o->w && h == o->h);
	for (uint32_t i = 0; i < h; i++) {
		memcpy(o->p + (size_t)i * w * 4u, (const uint8_t *)data + i * row, (size_t)w * 4u);
	}
	return 0;
}

static int
tex_read(void *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *data, size_t row)
{
	struct tex *o = t;

	(void)level; (void)x; (void)y;
	CHECK(w == o->w && h == o->h);
	for (uint32_t i = 0; i < h; i++) {
		memcpy((uint8_t *)data + i * row, o->p + (size_t)i * w * 4u, (size_t)w * 4u);
	}
	return 0;
}

static void
surface(size_t w, size_t h, size_t row)
{
	uint8_t *s = malloc(row * h), *was = malloc(row * h);
	struct tex t = { (uint32_t)w, (uint32_t)h, malloc(w * h * 4u) };

	CHECK(n10_back_wanted(5u, 0u, 4u, w, row) && s != NULL && was != NULL && t.p != NULL);
	for (size_t i = 0; i < row * h; i++) {
		s[i] = (uint8_t)(i * 7u + i / row);
	}
	memcpy(was, s, row * h);
	CHECK(n10_back_fill(tex_write, &t, s, w, h, row) == 0);
	CHECK(memcmp(s, was, row * h) == 0);
	for (size_t i = 0; i < w * h * 4u; i++) {               /* the draw */
		t.p[i] ^= 0x5au;
	}
	CHECK(n10_back_store(tex_read, &t, s, w, h, row) == 0);
	for (size_t y = 0; y < h; y++) {
		for (size_t x = 0; x < row; x++) {
			const uint8_t want = x < w * 4u ? (uint8_t)(was[y * row + x] ^ 0x5au) : was[y * row + x];

			if (s[y * row + x] != want) {
				CHECK(!"row");
				y = h - 1u;
				break;
			}
		}
	}
	printf("surface %zux%zu row=%zu spare=%zu checked\n", w, h, row, row - w * 4u);
	free(s); free(was); free(t.p);
}

int
main(void)
{
	surface(1125u, 2436u, 4512u);
	surface(375u, 812u, 1504u);
	CHECK(!n10_back_wanted(5u, 0u, 4u, 1125u, 4608u));      /* a multiple of 64: the direct way */
	CHECK(!n10_back_wanted(1u, 0u, 4u, 1125u, 4512u));      /* read only: the v688 copy */
	CHECK(!n10_back_wanted(7u, 0u, 4u, 1125u, 4512u));      /* shader write */
	CHECK(!n10_back_wanted(5u, 2u, 4u, 1125u, 4512u));
	CHECK(!n10_back_wanted(5u, 0u, 8u, 100u, 808u));
	CHECK(!n10_back_wanted(5u, 0u, 4u, 1125u, 4496u));      /* a row shorter than the pixels */
	printf("back test: %d fail\n", bad);
	return bad != 0;
}
