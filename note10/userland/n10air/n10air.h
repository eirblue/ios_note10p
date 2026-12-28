/* v678 (GPU design 54.2): the translator as a library (n10air.c built with N10_DEVICE or N10_LIB). */
#ifndef N10AIR_H
#define N10AIR_H

#include <stddef.h>
#include "n10g.h"

#define N10AIR_SLOTS 16u            /* buffers, textures and samplers per stage */
#define N10AIR_VARYINGS 16u
#define N10AIR_TARGETS 3u           /* v682 (gpu-port 71.2): colour targets 0..2 */

struct nir_shader;
/* v679 (GPU design 58.3): the constant samplers of the last translated function; unit = the sampler unit its code uses */
struct n10air_sampler { uint8_t unit, s, t, r, mag, min, texture; };     /* texture: the first one it is used with */
struct n10air_samplers { unsigned n; struct n10air_sampler smp[N10AIR_SLOTS]; };
const struct n10air_samplers *n10air_constexpr(void);
/* v689 (gpu-port 97.3): the units the last translated function samples as 3D (bit n) */
uint32_t n10air_units3(void);
struct pipe_screen;

/* the vertex outputs' names; the fragment inputs take the slot of the same name.
 * v682 (71.2): targets = in, the colour targets the pipeline has a format for (bit n); a store to another one is dropped and a read
 * of another one gives zero (unread, out, bit n). No link = all three. */
struct n10air_link { unsigned n; char name[N10AIR_VARYINGS][128]; uint32_t targets, unread; };

/* NULL = stopped, the reason in why. The NIR is the caller's (ralloc). */
struct nir_shader *n10air_nir(const void *bc, size_t len, struct pipe_screen *screen, struct n10air_link *link, char *why, size_t cap);
void n10air_survey(const void *bc, size_t len, const char *name, struct pipe_screen *screen, struct n10air_link *link, n10g_say_fn say);
#endif
