/*
 * v680 (GPU design 62.6, gate 1): the flow of n10gpu_test on a stand-in transport. A K that fails must not stop C, S and X; a child that
 * ends with 80 leaves its line; the time budget names what it left out; the speed parts start after "gpu shadow" or at the quiet time.
 * v689 (gpu-port 97.2): a refused surface of the display's size fails S22 (scenario 8); other refusals make it LIMITED (10, 12) and S23 too; a slow
 * buffer in the last 10 s fails S22 (11).
 * v695 (gpu-port 119.7.3): C47, C43, C48 and C42 run; C38, C40 and X9 are carried.
 * v696 (gpu-port 124.2): a failed C48 (scenario 2) refuses the arm.
 * v697 (gpu-port 129.4): C48 and C42 run; C47 and C43 are not run again.
 * v706 (gpu-port 173.3): C52 and C54 run; C48, C42, C49 are carried and S25 is not run (scenarios 2 and 17 went with them).
 * v722 (gpu-port 242, 243): the ladders are carried; the GPU mode starts by itself: home, cool, picture, marker, arm, LIVE with no time limit,
 * "gpu done" -> S24. The picture of S21 is taken after a restart of backboardd (S20; scenario 10: the first home differs).
 * v723 (gpu-port 246): in LIVE the helper asks for 433 MHz and again after the level dropped (scenario 8), not after a failed change
 * (scenario 11); S25 is dropped.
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
static int flag, flag_writes;                   /* v722: the start marker */
static uint64_t hot_until, armed_ms, lived_ms, done_after, live_fault_after;
static uint32_t clk_lvl, clk_fail, clk_top, clk_sets, clk_dropped;
/* the service, gpu-port 101.4: no mode change while any buffer lives; a level is applied only while the GPU is on (a job since the last close) */
static uint32_t conns, opened, live[4096], mode_now, gpu_on;

void n10t_kill(int pid)
{
	if (pid == (int)sw_bbpid) {
		sw_bbpid += 2u;
		sw_sbpid += 2u;
		sw_kills++;
		if (sw_state == 1u) {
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
int
n10t_flag(int op)
{
	if (op == 1) {
		flag = 1;
		flag_writes++;
	} else if (op == 2) {
		flag = 0;
		return 1;
	}
	return flag;
}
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

		CHECK((sw_state == 3 || a == 3u || a == 0u) && nout == 10u);   /* v722: read / off also after LIVE ended */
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
		if (sw_state == 3u && done_after != 0u && now_ms >= lived_ms + done_after) {
			sw_req |= 8u;                   /* "gpu done" */
		}
		if (sw_state == 3u && live_fault_after != 0u && now_ms >= lived_ms + live_fault_after) {
			sw_state = 0;
			sw_why = 6u;
			sw_bbpid += 2u;
		}
		if (sw_stop_at != 0u && now_ms >= sw_stop_at && sw_state == 2u) {
			sw_state = 0;
			sw_stop_at = 0;
			sw_why = 0x204u;
			sw_req = 0;                     /* the kernel clears the requests */
			sw_bbpid += 2u;
			sw_stops++;
		}
		if (in[0] == 1) {
			sw_stop_at = scenario == 6 && sw_stops == 0u ? now_ms + 8000u : 0u;
			armed_ms = armed_ms == 0u ? now_ms : armed_ms;
			CHECK(sw_state == 0 && (uint32_t)in[1] == sw_bbpid);
			CHECK((mode_now & N10_MODE_CLOCK) != 0u);        /* the switch runs with the clock mode */
			sw_state = 1;
			sw_why = 0;
			sw_fault = (uint32_t)(in[1] >> 32);
			sw_arms++;
		} else if (in[0] == 2) {
			CHECK(sw_state == 2);
			sw_state = 3;
			gpu_on = 1;                             /* backboardd's jobs */
			sw_lives++;
			lived_ms = now_ms;
		} else if (in[0] == 5) {
			memset(sw_buf, 0x40, 282u * 609u * 4u);
			if (scenario == 10 && sw_kills == 0u) { /* the first home: the widget rows differ from the home after a restart */
				memset((uint8_t *)sw_buf + 282u * 4u * 200u, 0x90, 282u * 4u * 80u);
			}
		} else if (in[0] == 6 && sw_state != 0) {
			sw_state = 0;
			sw_fault_at = 0;
			sw_bbpid += 2u;
		}
		out[0] = sw_state;
		out[1] = sw_why;
		out[3] = sw_state == 3 ? now_ms : 0;
		out[6] = sw_req;
		if (scenario == 9 && sw_state == 2u && ++sw_shadow_reads > 2u) {
			sw_ref = 5u | 1u << 8;          /* a refused surface of the display's size while S22 samples */
			sw_disp = 1u;
		}
		CHECK(nout == 10u);
		out[7] = sw_ref;                /* low half: backboardd's */
		out[8] = 1000u | (uint64_t)2000u << 32;
		out[9] = sw_slow | (uint64_t)sw_disp << 32;
	}
	if (sel == N10_SEL_CLOCK) {
		CHECK(nin == 2u && nout == 5u);
		if (scenario == 8 && sw_state == 3u && clk_dropped == 0u && now_ms >= lived_ms + 100000u) {
			clk_lvl = 156000u;                      /* the kernel's heat rule */
			clk_dropped = 1u;
		}
		if (in[0] == N10_CLK_SET) {
			clk_sets++;
			if (gpu_on != 0u && (mode_now & N10_MODE_CLOCK) != 0u) {
				clk_lvl = (uint32_t)in[1];
			}
		} else if (in[0] == N10_CLK_TOP) {
			clk_top = (uint32_t)in[1];
		}
		out[0] = clk_lvl;
		out[1] = clk_lvl;
		out[2] = clk_fail;
		out[3] = now_ms < hot_until ? 85u : 40u;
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
	for (scenario = 1; scenario <= 11; scenario++) {
		clk_lvl = 156000u;
		clk_fail = scenario == 11;
		clk_top = clk_sets = clk_dropped = 0;
		opened = mode_now = gpu_on = 0;
		memset(live, 0, sizeof(live));
		now_ms = 60000;
		child_ms = 500;
		sw_ref = sw_shadow_reads = sw_disp = sw_slow = 0;
		sw_why = sw_state = sw_kills = sw_arms = sw_lives = sw_fault = 0;
		sw_fault_at = 0;
		sw_stop_at = 0;
		sw_stops = 0;
		sw_jobfaults = 0;
		f_l2 = f_l3 = f_s26 = f_s27 = f_l2ons = f_l3ons = 0;
		sw_bbpid = 100;
		sw_sbpid = 101;
		sw_req = scenario == 4 ? 8u : 0u;
		flag = scenario == 2;
		flag_writes = 0;
		hot_until = scenario == 5 ? 120000u : 0u;
		armed_ms = lived_ms = 0;
		done_after = scenario == 8 ? 400000u : 70000u;
		live_fault_after = scenario == 7 ? 30000u : 0u;
		ntext = 0;
		memset(text, 0, sizeof(text));
		children[0] = 0;
		CHECK(n10gpu_test() == 0);
		CHECK(children[0] == 0);                                /* carried: no part runs */
		CHECK(!flag && sw_state == 0);
		if (scenario == 2 || scenario == 4) {
			CHECK(strstr(text, scenario == 2 ? "N722A off why=mark" : "N722A off why=done") != NULL && sw_arms == 0 && sw_kills == 0 && flag_writes == 0);
		} else if (scenario == 9) {                             /* a refused import in shadow: S22 fails, no LIVE */
			CHECK(strstr(text, "N681S22 ok=0") != NULL && strstr(text, "N681S23 refused") != NULL && sw_lives == 0 && strstr(text, "N681S25") == NULL && clk_sets == 0);
		} else if (scenario == 7) {                             /* the kernel ends LIVE: software, no S25 */
			CHECK(strstr(text, "N681S23 left state=0 why=6") != NULL && strstr(text, "N681S25") == NULL && sw_lives == 1 && flag_writes == 1);
			CHECK(strstr(text, "N723C khz=433000") != NULL && clk_sets == 1u);
		} else {
			CHECK(strstr(text, "N681S20 ok=1") != NULL && strstr(text, "N681S21 ok=1") != NULL && strstr(text, "N681S22 ok=1") != NULL);
			CHECK(strstr(text, "N722A t=") != NULL && strstr(text, "N681S23 hold equal=1") != NULL && strstr(text, "done=1") != NULL);
			CHECK(strstr(text, "N709D l2=on") != NULL && strstr(text, "N709D l3=on") != NULL && strstr(text, "N703S27 ok=1") != NULL);
			CHECK(strstr(text, "N681S24 ok=1") != NULL && strstr(text, "N681S25") == NULL && sw_lives == 1 && flag_writes == 1);
			CHECK(sw_arms == (scenario == 6 ? 2u : 1u) && clk_top == 433000u);
			CHECK(scenario != 11 ? strstr(text, "N723C khz=433000") != NULL : clk_sets == 0u && strstr(text, "N723C khz=156000") != NULL);
			CHECK(clk_sets == (scenario == 11 ? 0u : scenario == 8 ? 2u : 1u));
			CHECK(scenario != 5 || armed_ms >= 120000u);
			CHECK(scenario != 6 || strstr(text, "N692S again why=516") != NULL);
			CHECK(scenario != 8 || now_ms - lived_ms >= 400000u);
		}
		if (bad != 0) {
			printf("%s\n%s\n", children, text);
			break;
		}
	}
	printf("gputest flow: %d fail\n", bad);
	return bad != 0;
}
