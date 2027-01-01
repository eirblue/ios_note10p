/*
 * v723 (gpu-port 246.1 item 2): a surface that is drawn into and whose row is not a multiple of 64 bytes (the linear render target needs that):
 * a library texture of our own, filled from the surface before the pass and read back into it after the pass, with the surface's own row.
 * One plane, 4 bytes a pixel, render target without shader write. Plain C: n10_back_test.c runs it on the PC.
 */
#include <stddef.h>
#include <stdint.h>

static inline int
n10_back_wanted(uint32_t usage, size_t planes, size_t bpp, size_t width, size_t row)
{
	return (usage & 6u) == 4u && planes == 0u && bpp == 4u && row % 64u != 0u && row >= width * bpp;
}

/* the surface's rows into the texture (n10g_write) */
static inline int
n10_back_fill(int (*write)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, size_t), void *texture, const void *base,
    size_t width, size_t height, size_t row)
{
	return write(texture, 0u, 0u, 0u, (uint32_t)width, (uint32_t)height, base, row);
}

/* the texture back into the surface (n10g_read writes width * 4 bytes of each row: the bytes after them stay) */
static inline int
n10_back_store(int (*read)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, size_t), void *texture, void *base,
    size_t width, size_t height, size_t row)
{
	return read(texture, 0u, 0u, 0u, (uint32_t)width, (uint32_t)height, base, row);
}
