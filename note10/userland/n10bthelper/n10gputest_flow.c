/*
 * v680 (GPU design 62.6, gate 1): the flow of n10gpu_test on a stand-in transport. A K that fails must not stop C, S and X; a child that
 * ends with 80 leaves its line; the time budget names what it left out; the speed parts start after "gpu shadow" or at the quiet time.
 * v689 (gpu-port 97.2): a refused surface of the display's size fails S22 (scenario 8); other refusals make it LIMITED (10, 12) and S23 too; a slow
 * buffer in the last 10 s fails S22 (11).
 * v695 (gpu-port 119.7.3): C47, C43, C48 and C42 run; C38, C40 and X9 are carried.
 * v696 (gpu-port 124.2): a failed C48 (scenario 2) refuses the arm.
 * v697 (gpu-port 129.4): C48 and C42 run; C47 and C43 are not run again.
 * v706 (gpu-port 173.3): C52 and C54 run; C48, C42, C49 are carried and S25 is not run (scenarios 2 and 17 went with them).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "n10_gpu_abi.h"
#include "n10gputest.h"

static uint64_t now_ms, child_ms;
static char text[1 << 17], children[4096];
static size_t ntext;
static uint32_t scenario;
static int bad;
/* the stand-in kernel switch (selector 13) and processes, v681 */
static uint32_t sw_why, sw_state, sw_req, sw_bbpid, sw_sbpid, sw_kills, sw_arms, sw_lives, sw_fault;
static uint64_t sw_fault_at;
static uint64_t sw_stop_at;                     /* v692: a shadow that stops itself */
static uint32_t sw_stops;
static uint32_t sw_jobfaults;                   /* v692: N10_STAT_JOBFAULT */
static uint32_t sw_ref, sw_shadow_reads, sw_disp, sw_slow;
static uint32_t f_l2, f_l3, f_s26, f_s27, f_l2ons, f_l3ons;     /* v709: selector 13 op 13 */
static void *sw_buf;
static uint32_t clk_lvl, clk_fail, clk_top;
/* the service, gpu-port 101.4: no mode change while any buffer lives; a level is applied only while the GPU is on (a job since the last close) */
static uint32_t conns, opened, live[4096], mode_now, gpu_on;

void n10t_kill(int pid)
{
	if (pid == (int)sw_bbpid) {
		sw_bbpid += 2u;
		sw_sbpid += 2u;
		sw_kills++;
		if (sw_state == 1u && scenario == 9) {
			sw_state = 0;                   /* v684: the new one opens its client and dies before anyone looks */
			sw_why = 2u;
		} else if (sw_state == 1u) {
			sw_state = 2u;                  /* the new one opens its client */
			sw_fault_at = sw_fault ? now_ms + 8000u : 0u;
		} else if (sw_state > 1u) {
			sw_state = 0;                   /* a death ends it */
		}
	}
}
int n10t_pid(const char *name) { return (int)(strcmp(name, "backboardd") == 0 ? sw_bbpid : sw_sbpid); }
void n10t_save(const char *name, const void *data, size_t bytes) { (void)name; (void)data; (void)bytes; }

#define CHECK(c) do { if (!(c)) { bad++; printf("FAIL scenario %u line %d\n", scenario, __LINE__); } } while (0)

uint32_t n10t_open(void) { opened++; conns = conns % 4095u + 1u; live[conns] = 0; return conns; }
void
n10t_close(uint32_t conn)
{
	live[conn] = 0;
	if (opened != 0u && --opened == 0u) {
		gpu_on = 0;
		clk_lvl = 156000u;
	}
}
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
	void *p = calloc(1, bytes);

	if (bytes == 282u * 609u * 4u) {
		sw_buf = p;
	}
	return p;
}

int
n10t_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout, const void *st, size_t stn)
{
	if (sel == N10_SEL_LOG && ntext + stn + 1u < sizeof(text)) {
		memcpy(text + ntext, st, stn);
		ntext += stn;
		text[ntext++] = '\n';
	}
	if (out != NULL) {
		memset(out, 0, nout * sizeof(out[0]));
	}
	if (sel == N10_SEL_BO_CREATE) {
		live[conn]++;
	}
	if (sel == N10_SEL_BO_FREE && live[conn] != 0u) {
		live[conn]--;
	}
	if (sel == N10_SEL_SUBMIT) {
		gpu_on = 1;
	}
	if (sel == N10_SEL_MODE) {
		uint32_t busy = 0;

		for (uint32_t i = 0; i < 4096u; i++) {
			busy |= live[i];
		}
		if (busy == 0u) {
			mode_now = (uint32_t)in[0];
		}
		out[0] = mode_now;
	}
	if (sel == N10_SEL_STATS && out != NULL && nout > N10_STAT_JOBFAULT) {
		out[N10_STAT_JOBFAULT] = sw_jobfaults;
	}
	if (sel == N10_SEL_SWITCH && in[0] == 13u) {
		const uint32_t a = (uint32_t)in[1];

		CHECK(sw_state == 3 && nout == 10u);
		if (a <= 1u) {
			f_l2 = a;
			f_l3 = a != 0u ? f_l3 : 0u;
			f_l2ons += a;
		} else if (a == 2u) {
			f_s26 = 3u;
		} else if (a == 4u && f_l2 != 0u) {
			f_l3 = 1u;
			f_s27 = 3u;
			f_l3ons++;
		} else if (a == 5u) {
			f_l3 = 0u;
		}
		memset(out, 0, 10u * sizeof(*out));
		out[0] = f_l2;
		out[3] = f_s26;
		out[6] = f_l3;
		out[9] = f_s27;
		return 0;
	}
	if (sel == N10_SEL_SWITCH) {
		if (sw_fault_at != 0u && now_ms >= sw_fault_at) {
			sw_state = 0;
			sw_fault_at = 0;
			sw_bbpid += 2u;
		}
		if (sw_stop_at != 0u && now_ms >= sw_stop_at && sw_state == 2u) {
			sw_state = 0;
			sw_stop_at = 0;
			sw_why = scenario == 19 ? 0x904u : 0x204u;
			sw_req = 0;                     /* the kernel clears the requests */
			sw_bbpid += 2u;
			sw_stops++;
			sw_jobfaults += scenario == 20;
		}
		if (in[0] == 1) {
			sw_stop_at = scenario == 18 || ((scenario == 16 || scenario == 19 || scenario == 20) && sw_stops == 0u) ? now_ms + 25000u : 0u;
			CHECK(sw_state == 0 && (uint32_t)in[1] == sw_bbpid);
			CHECK((mode_now & N10_MODE_CLOCK) != 0u);        /* the switch runs with the clock mode */
			sw_state = 1;
			sw_why = 0;
			sw_fault = (uint32_t)(in[1] >> 32);
			sw_arms++;
		} else if (in[0] == 2) {
			CHECK(sw_state == 2);
			sw_state = 3;
			sw_lives++;
		} else if (in[0] == 5) {
			memset(sw_buf, 0x40, 282u * 609u * 4u);
		} else if (in[0] == 6 && sw_state != 0) {
			sw_state = 0;
			sw_fault_at = 0;
			sw_bbpid += 2u;
		}
		out[0] = sw_state;
		out[1] = sw_why;
		out[3] = sw_state == 3 ? now_ms : 0;
		out[6] = sw_req;
		if (scenario == 8 && sw_state == 2u && ++sw_shadow_reads > 3u) {
			sw_ref = 5u | 1u << 8;          /* a refused surface of the display's size while S22 samples */
			sw_disp = 1u;
		}
		if (scenario == 10 && sw_state == 3u) {
			sw_ref = 2u << 8;               /* refused in LIVE */
		}
		if (scenario == 12 && sw_state == 2u && ++sw_shadow_reads > 3u) {
			sw_ref = 3u << 8;               /* refused textures or pipelines in SHADOW */
		}
		if (scenario == 11 && sw_state == 2u) {
			sw_slow = (uint32_t)(now_ms / 1000u) & 0xffffu;         /* slow buffers all the time */
		}
		CHECK(nout == 10u);
		out[7] = sw_ref;                /* low half: backboardd's */
		out[8] = 1000u | (uint64_t)2000u << 32;
		out[9] = sw_slow | (uint64_t)sw_disp << 32;
	}
	if (sel == N10_SEL_CLOCK) {
		CHECK(nin == 2u && nout == 5u);
		if (in[0] == N10_CLK_SET) {
			if (gpu_on != 0u && (mode_now & N10_MODE_CLOCK) != 0u) {
				clk_lvl = (uint32_t)in[1];
			}
		} else if (in[0] == N10_CLK_TOP) {
			clk_top = (uint32_t)in[1];
		}
		out[0] = clk_lvl;
		out[1] = clk_lvl;
		out[2] = clk_fail;
		out[3] = 40u;
		out[4] = clk_top;
	}
	if (sel == N10_SEL_BO_CREATE && out != NULL) {
		out[0] = 9;
		out[1] = in[2];
	}
	if (sel == N10_SEL_PARAM && in[0] == N10_PARAM_TOKEN) {
		out[0] = 1;
	}
	if (sel == N10_SEL_PARAM && in[0] == N10_PARAM_POST3) {
		out[0] = 1u << 14 | 1u << 17 | 1u << 16;            /* the interrupt and clock parts of the second POST */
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
	gpu_on |= opened != 0u;            /* the child's jobs: the GPU stays on if this process holds a connection */
	if (strcmp(argv[1], "gpud") == 0) {
		return N10T_EXIT;
	}
	(void)snprintf(name, sizeof(name), " %s:%s", argv[1], num);
	strncat(children, name, sizeof(children) - strlen(children) - 1u);
	now_ms += child_ms;
	if (scenario == 1 && strcmp(argv[1], "gpuc") == 0 && atoi(num) == 42) {
		*code = 1;
	}
	if (scenario == 2 && strcmp(name, " gpuc:48") == 0) {
		*code = 80;
	}
	if (strcmp(name, " gpux:12") == 0) {
		*code = 128 + 12;
	}
	if (scenario == 17 && strcmp(name, " gpuc:42") == 0) {
		*code = 1;
	}
	return N10T_EXIT;
}

int
main(void)
{
	for (scenario = 1; scenario <= 20; scenario++) {
		if (scenario == 2 || scenario == 17 || scenario == 5 || scenario == 7 || (scenario >= 13 && scenario <= 15)) {
			continue;       /* v695: the X9, C38 and C40 cases went with those parts (carried) */
		}
		clk_lvl = 156000u;
		clk_fail = clk_top = 0;
		opened = mode_now = gpu_on = 0;
		memset(live, 0, sizeof(live));
		now_ms = 60000;
		child_ms = scenario == 3 ? 160000 : 500;       /* v697: one part over the budget */
		sw_ref = sw_shadow_reads = sw_disp = sw_slow = 0;
		sw_why = sw_state = sw_kills = sw_arms = sw_lives = sw_fault = 0;
		sw_fault_at = 0;
		sw_stop_at = 0;
		sw_stops = 0;
		sw_jobfaults = 0;
		f_l2 = f_l3 = f_s26 = f_s27 = f_l2ons = f_l3ons = 0;
		sw_bbpid = 100;
		sw_sbpid = 101;
		sw_req = scenario == 4 || scenario == 5 || scenario == 7 || scenario == 9 || scenario == 13 || scenario == 14 ? 1u :
		    scenario == 6 || scenario == 10 || scenario == 12 ? 11u : scenario == 2 || scenario == 8 || scenario == 11 || scenario == 15 || scenario >= 16 ? 3u : 0u;
		ntext = 0;
		memset(text, 0, sizeof(text));
		children[0] = 0;
		CHECK(n10gpu_test() == 0);
		CHECK(strstr(children, " gpux:9") == NULL && strstr(children, " gpuc:38") == NULL && strstr(children, " gpuc:40") == NULL);
		if (scenario == 1) {
			CHECK(strstr(children, " gpuc:52 gpuc:54") != NULL && strstr(children, " gpuc:48") == NULL && strstr(text, "ran=2 planned=2") != NULL);
			CHECK(clk_top == 433000u && clk_lvl == 156000u);
		} else if (scenario == 3) {
			CHECK(strstr(text, "N668T left (time): C54") != NULL);
			CHECK(strstr(children, " gpug:9") == NULL);
		} else if (scenario == 16) {                            /* v692: a stop by memory arms again once, the live request is kept */
			CHECK(strstr(text, "N681S22 ok=0 state=0 why=516") != NULL && strstr(text, "N692S again why=516") != NULL);
			CHECK(strstr(text, "N681S22 ok=1") != NULL && sw_lives == 1 && sw_stops == 1);
			CHECK(strstr(text, "N709D l2=on") != NULL && strstr(text, "N709D l3=on") != NULL && strstr(text, "N703S27 ok=1") != NULL);
			CHECK(f_l2ons == 1u && f_l3ons == 1u);
		} else if (scenario == 18) {                            /* v692: the second stop is final */
			CHECK(strstr(text, "N692S again why=516") != NULL && sw_stops == 2 && sw_arms == 2 && sw_lives == 0);
			CHECK(strstr(text, "N681S23 refused") != NULL && strstr(text, "N681S25") == NULL);
		} else if (scenario == 19) {                            /* v692: not after bad(9) */
			CHECK(strstr(text, "N692S again") == NULL && sw_stops == 1 && sw_arms == 1 && sw_lives == 0);
		} else if (scenario == 20) {                            /* v692: a stop by memory with a new fault does not arm again */
			CHECK(strstr(text, "N681S22 ok=0 state=0 why=516") != NULL && strstr(text, "N692S again") == NULL);
			CHECK(sw_stops == 1 && sw_arms == 1 && sw_lives == 0);
		} else if (scenario == 9) {                             /* the client opened and was gone: said, and no second arm */
			CHECK(strstr(text, "N681S21 ok=0 client=2") != NULL && strstr(text, "why=2") != NULL && strstr(text, "N681S24 ok=1") != NULL);
			CHECK(strstr(text, "N681S25") == NULL && sw_arms == 1);
		} else if (scenario == 6) {                             /* v687: live in the same boot, ended by "gpu done" */
			CHECK(strstr(text, "N681S23 hold equal=1") != NULL && strstr(text, "done=1") != NULL && strstr(text, "N681S24 ok=1") != NULL);
			CHECK(strstr(text, "N681S25") == NULL && sw_arms == 1 && sw_state == 0 && sw_lives == 1);
		} else if (scenario == 10) {                            /* v688: refused surfaces in LIVE: it goes on, S23 is LIMITED */
			CHECK(strstr(text, "N681S22 ok=1") != NULL && strstr(text, "N681S23 ok=0") != NULL && strstr(text, "ref=2 LIMITED") != NULL);
		} else if (scenario == 12) {                            /* v689: refusals in shadow: S22 LIMITED, live runs, S23 LIMITED */
			CHECK(strstr(text, "N681S22 ok=1") != NULL && strstr(text, "ref=3 disp=0") != NULL && strstr(text, "imp=0 LIMITED") != NULL);
			CHECK(strstr(text, "N681S23 ok=0") != NULL && strstr(text, "ref=3 LIMITED") != NULL && sw_lives == 1 && strstr(text, "N689S23 own=1000") != NULL);
		} else if (scenario == 11) {                            /* v689: slow buffers in the last 10 s: S22 fails */
			CHECK(strstr(text, "N681S22 ok=0") != NULL && strstr(text, "N681S23 refused") != NULL && sw_lives == 0);
		} else if (scenario == 8) {                             /* v688: a refused import in shadow: S22 fails, live is refused */
			CHECK(strstr(text, "N681S21 ok=1") != NULL && strstr(text, "N681S22 ok=0") != NULL && strstr(text, "ref=1 disp=1") != NULL);
			CHECK(strstr(text, "N681S23 refused") != NULL && sw_lives == 0 && strstr(text, "N681S25") == NULL);
		} else {                                                /* 4: shadow only */
			CHECK(strstr(text, "N681S20 ok=1") != NULL && strstr(text, "N681S21 ok=1") != NULL && strstr(text, "N681S22 ok=1") != NULL);
			CHECK(strstr(text, "own=1000 parked=0 high=0 surf=2000") != NULL);
			CHECK(strstr(text, "N681S24 ok=1") != NULL && strstr(text, "N681S25") == NULL && strstr(text, "N681S end state=0") != NULL);
			CHECK(sw_arms == 1 && sw_state == 0 && sw_lives == 0);
			CHECK(strstr(text, "N681S23") == NULL);
		}
		if (scenario == 1 || scenario == 3) {
			CHECK(strstr(text, "N681S not requested") != NULL && sw_arms == 0 && sw_kills == 0);
		}
		if (bad != 0) {
			printf("%s\n%s\n", children, text);
			break;
		}
	}
	printf("gputest flow: %d fail\n", bad);
	return bad != 0;
}
