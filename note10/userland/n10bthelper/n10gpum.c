/*
 * v674 (GPU design 43.4), "n10bthelper gpum": Mesa's Bifrost compiler on the device. The library is its own file next to N10Metal
 * (43.2); its probe runs on a thread with an 8 MiB stack. Only the log selector of the service is used.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#include "n10_gpu_abi.h"
#include "n10gputest.h"
#include "n10mesa_expect.h"             /* n10mesa_expect[]: one round of the native probe of the same build */

#define N10MESA_PATH    "/System/Library/Extensions/N10Metal.bundle/n10mesa.dylib"

static int (*mesa_run)(char *out, size_t cap);
static char mesa_out[4096];
static int mesa_rc;

static void *
mesa_thread(void *arg)
{
	(void)arg;
	mesa_rc = mesa_run(mesa_out, sizeof(mesa_out));
	return NULL;
}

/* a buffer line only (not the ring) */
static void
m_log(uint32_t conn, const char *s, size_t n)
{
	if (conn != 0 && n != 0) {
		(void)n10t_call(conn, N10_SEL_LOG, NULL, 0, NULL, 0, s, n < N10_LOG_MAX - 1u ? n : N10_LOG_MAX - 1u);
	}
}

/*
 * The output of the probe against one round of the header: bit 2 = the first round equal, bit 3 = the second round equal.
 * n = lines of the first round, ok = those equal to the header's line, first = the shader of the first that differs.
 */
static uint32_t
m_compare(const char *out, const char *expect, uint32_t *n, uint32_t *ok, char first[9])
{
	const char *p = out, *e = expect;
	uint32_t lines = 0, m = 0;
	size_t whole = strlen(expect);

	*n = *ok = 0;
	(void)strcpy(first, "-");
	while (*e != '\0') {
		size_t want = strcspn(e, "\n"), got = strcspn(p, "\n");

		if (want == got && memcmp(e, p, want) == 0) {
			(*ok)++;
		} else if (first[0] == '-') {
			size_t i;

			for (i = 0; i < 8u && e[2u + i] != ' ' && e[2u + i] != '\0'; i++) {
				first[i] = e[2u + i];
			}
			first[i] = '\0';
		}
		lines++;
		e += want + (e[want] == '\n' ? 1u : 0u);
		p += got + (p[got] == '\n' ? 1u : 0u);
	}
	*n = lines;
	if (lines != 0 && strncmp(out, expect, whole) == 0) {
		m |= 4u;
		if (strcmp(out + whole, expect) == 0) {
			m |= 8u;
		}
	}
	return m;
}

int
n10gpu_m(void)
{
	uint32_t conn, m = 0, n = 0, ok = 0, kb = 0;
	uint64_t t0, t1, t2;
	char first[9] = "-";
	struct stat st;
	pthread_attr_t attr;
	pthread_t th;
	void *lib;

	n10e_start(1);
	conn = n10t_open();
	n10e_step(1);
	m_log(conn, "N668M open", 10);
	if (stat(N10MESA_PATH, &st) == 0) {
		kb = (uint32_t)(st.st_size >> 10);
	}
	t0 = n10t_now_ms();
	lib = dlopen(N10MESA_PATH, RTLD_NOW);
	t1 = t2 = n10t_now_ms();
	if (lib == NULL) {
		const char *why = dlerror();

		n10g_say(conn, "N668M dl %.90s", why != NULL ? why : "?");
	} else {
		m |= 1u;
		n10e_step(2);
		m_log(conn, "N668M sym", 9);
		mesa_run = (int (*)(char *, size_t))dlsym(lib, "n10mesa_probe_run");
	}
	if (mesa_run != NULL) {
		m |= 2u;
		n10e_step(3);
		if (pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, 8u << 20) == 0 && pthread_create(&th, &attr, mesa_thread, NULL) == 0) {
			(void)pthread_join(th, NULL);
		} else {
			mesa_rc = -1;
		}
		t2 = n10t_now_ms();
		mesa_out[sizeof(mesa_out) - 1u] = '\0';
		for (const char *p = mesa_out; *p != '\0';) {
			size_t len = strcspn(p, "\n");

			m_log(conn, p, len);
			p += len + (p[len] == '\n' ? 1u : 0u);
		}
		if (mesa_rc != 0) {
			n10g_say(conn, "N668M rc=%d", mesa_rc);
		}
		m |= m_compare(mesa_out, n10mesa_expect, &n, &ok, first);
	}
	n10g_say(conn, "N668M m=%x/%x n=%u ok=%u first=%.8s kb=%u ms=%u/%u", m, 0xfu ^ m, n, ok, first, kb, (uint32_t)(t1 - t0), (uint32_t)(t2 - t1));
	n10e_step(4);
	if (conn != 0) {
		n10t_close(conn);
	}
	return 0;
}
