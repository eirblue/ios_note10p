// v669 (GPU design 28.2): the bundle's IOKit transport (the SDK has the library, not the headers). The host test replaces this file.
#include <mach/mach.h>
#include <os/lock.h>
#include <stddef.h>
#include <stdint.h>

extern kern_return_t IOServiceOpen(mach_port_t service, task_port_t task, uint32_t type, mach_port_t *connect);
extern kern_return_t IOServiceClose(mach_port_t connect);
extern kern_return_t IOConnectCallMethod(mach_port_t connect, uint32_t selector, const uint64_t *in, uint32_t nin, const void *st, size_t stn,
    uint64_t *out, uint32_t *nout, void *ost, size_t *ostn);
extern kern_return_t IOConnectMapMemory64(mach_port_t connect, uint32_t type, task_port_t task, mach_vm_address_t *at, mach_vm_size_t *size, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(mach_port_t connect, uint32_t type, task_port_t task, mach_vm_address_t at);

// an unmap needs the memory type (the handle) of the address
#define N10_MAPS 512u
static struct { void *p; uint32_t conn, handle; } maps[N10_MAPS];
static os_unfair_lock maps_lock = OS_UNFAIR_LOCK_INIT;

// v695 (gpu-port 119.1): a line for the kernel's result text
void n10m_log(uint32_t conn, uint32_t sel, const char *text, size_t len)
{
	(void)IOConnectCallMethod(conn, sel, NULL, 0, text, len, NULL, NULL, NULL, NULL);
}

int n10m_open(mach_port_t service, uint32_t *conn)
{
	mach_port_t c = 0;

	*conn = 0;
	if (IOServiceOpen(service, mach_task_self(), 0, &c) != 0) {
		return -1;
	}
	*conn = c;
	return 0;
}

void n10m_close(uint32_t conn)
{
	os_unfair_lock_lock(&maps_lock);
	for (uint32_t i = 0; i < N10_MAPS; i++) {
		if (maps[i].conn == conn) {
			maps[i].p = NULL;
			maps[i].conn = 0;
		}
	}
	os_unfair_lock_unlock(&maps_lock);
	(void)IOServiceClose(conn);
}

int n10m_call(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	uint32_t n = nout;

	return IOConnectCallMethod(conn, sel, in, nin, NULL, 0, out, nout != 0 ? &n : NULL, NULL, NULL) == 0 ? 0 : -1;
}

void *n10m_map(uint32_t conn, uint32_t handle, uint64_t bytes)
{
	mach_vm_address_t at = 0;
	mach_vm_size_t size = 0;
	uint32_t i;

	if (IOConnectMapMemory64(conn, handle, mach_task_self(), &at, &size, 1u /* kIOMapAnywhere */) != 0) {
		return NULL;
	}
	os_unfair_lock_lock(&maps_lock);
	for (i = 0; i < N10_MAPS && maps[i].p != NULL; i++) {
	}
	if (i < N10_MAPS && size >= bytes) {
		maps[i].p = (void *)(uintptr_t)at;
		maps[i].conn = conn;
		maps[i].handle = handle;
	}
	os_unfair_lock_unlock(&maps_lock);
	if (i == N10_MAPS || size < bytes) {
		(void)IOConnectUnmapMemory64(conn, handle, mach_task_self(), at);
		return NULL;
	}
	return (void *)(uintptr_t)at;
}

void n10m_unmap(uint32_t conn, void *p)
{
	uint32_t handle = 0;
	int found = 0;

	os_unfair_lock_lock(&maps_lock);
	for (uint32_t i = 0; i < N10_MAPS; i++) {
		if (maps[i].p == p && maps[i].conn == conn) {
			handle = maps[i].handle;
			maps[i].p = NULL;
			maps[i].conn = 0;
			found = 1;
			break;
		}
	}
	os_unfair_lock_unlock(&maps_lock);
	if (found) {
		(void)IOConnectUnmapMemory64(conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)p);
	}
}
