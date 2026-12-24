/* v668: the entry points of n10gputest.c and its transport (IOKit on the device, the model in the host test) */
#ifndef N10GPUTEST_H
#define N10GPUTEST_H

#include <stddef.h>
#include <stdint.h>

int n10gpu_test(void);                  /* "n10bthelper gpu" */
int n10gpu_probe_llvm(void);            /* "n10bthelper gpup" */
int n10gpu_load(void);                  /* "n10bthelper gpul" (ladder L) */

uint32_t n10t_open(void);               /* 0 = no service or refused */
void n10t_close(uint32_t conn);
int n10t_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout, const void *st, size_t stn);
void *n10t_map(uint32_t conn, uint32_t handle, uint32_t bytes);
uint64_t n10t_now_ms(void);
void n10t_sleep_ms(uint32_t ms);
void n10t_print(const char *line, size_t n);
void n10t_child_p(void);
void n10t_child_l(void);

#endif
