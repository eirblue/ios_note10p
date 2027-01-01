/*
 * v668: the entry points of n10gputest.c and its transport (IOKit on the device, the model in the host test).
 * v669 (GPU design 28.3 - 28.7): ladders L (restart by step), X (n10gpux.m) and F, evidence in every child.
 * v670 (GPU design 31): ladder D (n10gpud.c) and step X7.
 */
#ifndef N10GPUTEST_H
#define N10GPUTEST_H

#include <stddef.h>
#include <stdint.h>

int n10gpu_test(void);                  /* "n10bthelper gpu" */
int n10gpu_probe_llvm(void);            /* "n10bthelper gpup" (not run by the test since v669) */
int n10gpu_load(uint32_t start);        /* "n10bthelper gpul <start>" (ladder L); 0 = L5 passed */
int n10gpu_x(uint32_t start, uint32_t last, uint32_t how, uint32_t stubs);      /* "n10bthelper gpux <start> <last> <how> [stubs]" (n10gpux.m) */
int n10gpu_m(void);                     /* "n10bthelper gpum" (v674, n10gpum.c) */
int n10gpu_g(uint32_t part);            /* "n10bthelper gpug <0..8>" (v678, design 54.3 B; n10gpug.c) */
int n10gpu_c(uint32_t part);            /* "n10bthelper gpuc <2..19>" (v678, design 54.3 C; n10gpuc.m; 2 = C1 and C2; v679: 11..13 = K) */

int n10gpu_d(uint32_t first, uint32_t last);    /* "n10bthelper gpud <first> <last>" (ladder D, n10gpud.c; v673: design 38.6) */
uint32_t n10gpu_d_scenes(void);
int n10gpu_bitcode(const void *bc, size_t len, uint32_t md[3]); /* 0 = parsed; md = air.vertex / fragment / kernel operands (device only) */

uint32_t n10t_open(void);               /* 0 = no service or refused */
void n10t_close(uint32_t conn);
int n10t_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout, const void *st, size_t stn);
void *n10t_map(uint32_t conn, uint32_t handle, uint32_t bytes);
uint64_t n10t_now_ms(void);
uint64_t n10t_now_us(void);
void n10t_sleep_ms(uint32_t ms);
void n10t_print(const char *line, size_t n);
void n10t_mark(uint32_t step);          /* the step in progress, for the evidence of a death */

/* how a ladder child ended; code = exit code or signal */
enum { N10T_EXIT, N10T_SIGNAL, N10T_TIMEOUT, N10T_SPAWN };
int n10t_child(const char *const *argv, uint32_t limit_ms, int *code);


/* v681 (design 67.1 item 5, 67.4) */
void n10t_see(const char *line);        /* a result line: its "ok=" counts for the child's exit code */
int n10t_verdict(int rc);
int n10t_pid(const char *name);         /* 0 = no such process */
void n10t_kill(int pid);                /* SIGKILL */
int n10t_flag(int op);                  /* v722: the start marker: 0 = is it there, 1 = write it, 2 = remove it; 1 = yes / done */
void n10t_save(const char *name, const void *data, size_t bytes);

void n10g_say(uint32_t conn, const char *fmt, ...);     /* one tool line: the ring (fd 2) and, with a connection, the result buffer */

/* evidence (n10gpux.m, device only) */
void n10e_start(int pipe_fd2);          /* signal handlers; 1: also the descriptor 2 pipe and the exception handler */
void n10e_step(uint32_t s);
void n10e_drain(void);
void n10e_err(void);                    /* the kept text of descriptor 2 as N668E err lines */
void n10e_metal(void *metal);           /* Metal's failure reports */

/* v690 (gpu-port 101.2): X9 passes when every frame was drawn, none was skipped and no job or MMU fault came; no time limit */
static inline int
x9_ok(uint32_t drawn, uint32_t frames, uint32_t skip, uint32_t faults)
{
	return drawn == frames && skip == 0u && faults == 0u;
}

#endif
