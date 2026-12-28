/* n10: what the libdrm stand-in needs from the kernel. n10k_iokit.c on the device, n10k_mock.c on the host. */
#ifndef N10K_H
#define N10K_H
#include <stddef.h>
#include <stdint.h>

int n10k_open(void);                                                            /* 0 = connected */
int n10k_adopt(uint32_t connection);                                            /* 0 = this one is used, -1 = another is */
uint32_t n10k_opens(void);                                                      /* connections opened here */
int n10k_call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout);    /* 0 = success */
void *n10k_map(uint32_t handle, uint64_t bytes);                                /* NULL = failed */
void n10k_unmap(uint32_t handle, void *p);
#endif
