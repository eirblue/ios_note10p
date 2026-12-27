/*
 * v676 (GPU design 50), "n10bthelper gpug": part B. Mesa's gallium driver in n10mesa.dylib draws part B's list on the GPU and compares
 * every picture with the reference tables; the library prints one line per scene as it goes and stops after the first GPU fault.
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
n10gpu_g(void)
{
	int (*probe)(n10g_say_fn say) = NULL;
	uint64_t t0 = n10t_now_ms();
	int rc = -1;
	void *lib;

	n10e_start(1);
	g_conn = n10t_open();
	n10e_step(1);
	g_line("N676G2 open");
	lib = dlopen(N10MESA_PATH, RTLD_NOW);
	if (lib != NULL) {
		*(void **)&probe = dlsym(lib, "n10g_probe");
	}
	if (probe != NULL) {
		n10e_step(2);
		rc = probe(g_line);
	}
	n10g_say(g_conn, "N676G2 done dl=%u rc=%d ms=%u", probe != NULL ? 1u : 0u, rc, (uint32_t)(n10t_now_ms() - t0));
	n10e_step(3);
	if (g_conn != 0) {
		n10t_close(g_conn);
	}
	return 0;
}
