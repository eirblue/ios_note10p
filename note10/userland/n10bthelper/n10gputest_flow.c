/*
 * v680 (GPU design 62.6, gate 1): the flow of n10gpu_test on a stand-in transport. A K that fails must not stop C, S and X; a child that
 * ends with 80 leaves its line; the time budget names what it left out; the speed parts start in the quiet time.
 * cc -DN10T_HOST -I ../n10gallium n10gputest.c n10gputest_flow.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10gputest.h"

static uint64_t now_ms, child_ms;
static char text[1 << 17], children[4096];
static size_t ntext;
static uint32_t scenario, first_speed_ms;
static int bad;

#define CHECK(c) do { if (!(c)) { bad++; printf("FAIL scenario %u line %d\n", scenario, __LINE__); } } while (0)

uint32_t n10t_open(void) { return 1; }
void n10t_close(uint32_t conn) { (void)conn; }
uint64_t n10t_now_ms(void) { return now_ms; }
uint64_t n10t_now_us(void) { return now_ms * 1000u; }
void n10t_sleep_ms(uint32_t ms) { now_ms += ms; }
void n10t_print(const char *line, size_t n) { (void)line; (void)n; }
void n10t_mark(uint32_t step) { (void)step; }
uint32_t n10gpu_d_scenes(void) { return 1; }

void *
n10t_map(uint32_t conn, uint32_t handle, uint32_t bytes)
{
	(void)conn;
	(void)handle;
	return calloc(1, bytes);
}

int
n10t_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout, const void *st, size_t stn)
{
	(void)conn;
	(void)nin;
	if (sel == N10_SEL_LOG && ntext + stn + 1u < sizeof(text)) {
		memcpy(text + ntext, st, stn);
		ntext += stn;
		text[ntext++] = '\n';
	}
	if (out != NULL) {
		memset(out, 0, nout * sizeof(out[0]));
	}
	if (sel == N10_SEL_PARAM && in[0] == N10_PARAM_TOKEN) {
		out[0] = 1;
	}
	return 0;
}

int
n10t_child(const char *const *argv, uint32_t limit_ms, int *code)
{
	const char *num = argv[2] != NULL && strcmp(argv[1], "gpux") == 0 ? argv[3] : argv[2];
	char name[32];

	(void)limit_ms;
	*code = 0;
	if (strcmp(argv[1], "gpud") == 0) {
		return N10T_EXIT;
	}
	(void)snprintf(name, sizeof(name), " %s:%s", argv[1], num);
	strncat(children, name, sizeof(children) - strlen(children) - 1u);
	if (first_speed_ms == 0 && strcmp(name, " gpuc:9") == 0) {
		first_speed_ms = (uint32_t)now_ms;
	}
	now_ms += child_ms;
	if (scenario == 1 && strcmp(argv[1], "gpuc") == 0 && atoi(num) >= 11 && atoi(num) <= 13) {
		*code = 1;
	}
	if (scenario == 2 && strcmp(name, " gpuc:3") == 0) {
		*code = 80;
	}
	return N10T_EXIT;
}

int
main(void)
{
	for (scenario = 1; scenario <= 3; scenario++) {
		now_ms = 60000;
		child_ms = scenario == 3 ? 9000 : 500;
		ntext = 0;
		memset(text, 0, sizeof(text));
		children[0] = 0;
		first_speed_ms = 0;
		CHECK(n10gpu_test() == 0);
		CHECK(strstr(children, " gpuc:9 gpuc:15 gpuc:19 gpux:9") != NULL);
		CHECK(first_speed_ms >= 275000u);
		if (scenario == 1) {
			CHECK(strstr(text, "part=K11 rc=1") != NULL);
			CHECK(strstr(children, " gpuc:2 ") != NULL && strstr(children, " gpuc:16 ") != NULL && strstr(children, " gpux:4") != NULL);
			CHECK(strstr(children, " gpug:9") != NULL && strstr(text, "ran=30 planned=30") != NULL);
		} else if (scenario == 2) {
			CHECK(strstr(text, "part=C3 rc=80") != NULL && strstr(children, " gpuc:4") != NULL);
		} else {
			CHECK(strstr(text, "N668T left (time): S16 ") != NULL && strstr(text, " X8") != NULL);
			CHECK(strstr(children, " gpug:9") == NULL && strstr(text, "G9") != NULL);
		}
		if (bad != 0) {
			printf("%s\n%s\n", children, text);
			break;
		}
	}
	printf("gputest flow: %d fail\n", bad);
	return bad != 0;
}
