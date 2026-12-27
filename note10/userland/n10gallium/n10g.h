/* v676 (GPU design 50): the C interface of n10mesa.dylib that N10Metal and n10bthelper use (Mesa's panfrost gallium driver over our GPU
 * service, and the AIR translator). Every call runs on its own 8 MiB thread, one at a time. */
#ifndef N10G_H
#define N10G_H

#include <stddef.h>
#include <stdint.h>

#define N10G_SLOTS 4u

typedef void (*n10g_say_fn)(const char *line);

struct n10g_draw {
    uint32_t width, height, stride;             /* the target: RGBA8 rows at pixels, row 0 = the top */
    void *pixels;
    uint32_t load;                              /* 0 = start from clear[], 1 = from the pixels */
    float clear[4];
    void *pipeline;                             /* NULL = no draw */
    struct { const void *data; uint32_t bytes; } vbuf[N10G_SLOTS], fbuf[N10G_SLOTS];    /* by Metal buffer index */
    uint32_t start, count;                      /* a triangle list */
    uint32_t jobs, status;                      /* out: GPU jobs of this call, the last job's status (1 = done) */
};

/* 0 = done; each returns at once when the GPU failed earlier in this process */
int n10g_probe(n10g_say_fn say);                /* part B: the gallium scenes against the reference tables; returns the failures */
void *n10g_pipeline(const void *vbc, size_t vlen, const void *fbc, size_t flen, char *why, size_t cap);
int n10g_render(struct n10g_draw *d);
void n10g_survey(const void *bc, size_t len, const char *name, n10g_say_fn say);        /* what a function needs from the translator */
#endif
