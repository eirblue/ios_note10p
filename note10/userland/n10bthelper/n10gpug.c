/*
 * v676 / v678 (GPU design 50, 54.3), "n10bthelper gpug <part>": part B, one part per process. Mesa's gallium driver in n10mesa.dylib
 * draws the part (0..5 the scenes of the list, 6 computed texture coordinates, 7 two textures, 8 the repeats) and compares every
 * picture; the library prints its lines.
 * v680 (design 62.1): part 9 = parts 0..8 one after another in one process (one context).
 */
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10g.h"
#include "n10gputest.h"

#define N10MESA_PATH    "/System/Library/Extensions/N10Metal.bundle/n10mesa.dylib"

static uint32_t g_conn;

static void
g_line(const char *s)
{
	size_t n = strlen(s);

	if (g_conn != 0 && n != 0) {
		(void)n10t_call(g_conn, N10_SEL_LOG, NULL, 0, NULL, 0, s, n < N10_LOG_MAX - 1u ? n : N10_LOG_MAX - 1u);
	}
}

int
n10gpu_g(uint32_t part)
{
	int (*probe)(int part, n10g_say_fn say) = NULL;
	uint64_t t0 = n10t_now_ms();
	int rc = -1;
	void *lib;

	n10e_start(1);
	g_conn = n10t_open();
	n10e_step(1);
	g_line("N678G2 open");
	lib = dlopen(N10MESA_PATH, RTLD_NOW);
	if (lib != NULL) {
		void (*set_say)(n10g_say_fn say) = NULL;

		*(void **)&probe = dlsym(lib, "n10g_probe");
		*(void **)&set_say = dlsym(lib, "n10g_set_say");
		if (set_say != NULL) {
			set_say(g_line);
		}
	}
	if (probe != NULL) {
		n10e_step(2);
		rc = 0;
		for (uint32_t p = part == 9u ? 0u : part; p <= (part == 9u ? 8u : part); p++) {
			const int r = probe((int)p, g_line);

			rc = r != 0 ? r : rc;
		}
	}
	n10g_say(g_conn, "N678G2 done p=%u dl=%u rc=%d ms=%u", part, probe != NULL ? 1u : 0u, rc, (uint32_t)(n10t_now_ms() - t0));
	n10e_step(3);
	if (g_conn != 0) {
		n10t_close(g_conn);
	}
	return 0;                       /* a fault is seen by the parent in the service's counters */
}
