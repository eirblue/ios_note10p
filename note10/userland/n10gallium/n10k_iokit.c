/* n10k on the device: IOKit (the SDK has the library, not the headers; as n10metal/N10Transport.c). One connection. */
#include <mach/mach.h>
#include <CoreFoundation/CoreFoundation.h>
#include "n10_gpu_abi.h"
#include "n10k.h"

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(mach_port_t service, task_port_t task, uint32_t type, mach_port_t *connect);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connect, uint32_t selector, const uint64_t *in, uint32_t nin, const void *st, size_t stn,
    uint64_t *out, uint32_t *nout, void *ost, size_t *ostn);
extern kern_return_t IOConnectMapMemory64(mach_port_t connect, uint32_t type, task_port_t task, mach_vm_address_t *at, mach_vm_size_t *size, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(mach_port_t connect, uint32_t type, task_port_t task, mach_vm_address_t at);

static mach_port_t conn;
static uint32_t opens;

/* v685 (gpu-port 83.1): the bundle's connection; the kernel admits one per process */
int n10k_adopt(uint32_t c)
{
    if (!conn)
        conn = c;
    return conn == c ? 0 : -1;
}

uint32_t n10k_opens(void)
{
    return opens;
}

int n10k_open(void)
{
    if (conn)
        return 0;
    mach_port_t s = IOServiceGetMatchingService(0, IOServiceMatching(N10_GPU_SERVICE)), c = 0;

    if (!s)
        return -1;
    kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &c);

    (void)IOObjectRelease(s);
    if (kr)
        return -1;
    conn = c;
    opens++;
    return 0;
}

int n10k_call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
    uint32_t n = nout;

    const kern_return_t kr = IOConnectCallMethod(conn, sel, in, nin, NULL, 0, out, nout ? &n : NULL, NULL, NULL);

    return !kr ? 0 : kr == (kern_return_t)0xe00002e8 ? -2 : -1;     /* v724: -2 = kIOReturnOverrun, too large for good */
}

/* the memory type of a mapping is the buffer's handle */
void *n10k_map(uint32_t handle, uint64_t bytes)
{
    mach_vm_address_t at = 0;
    mach_vm_size_t size = 0;

    if (IOConnectMapMemory64(conn, handle, mach_task_self(), &at, &size, 1u /* kIOMapAnywhere */))
        return NULL;
    if (size < bytes) {
        (void)IOConnectUnmapMemory64(conn, handle, mach_task_self(), at);
        return NULL;
    }
    return (void *)(uintptr_t)at;
}

void n10k_unmap(uint32_t handle, void *p)
{
    (void)IOConnectUnmapMemory64(conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)p);
}
