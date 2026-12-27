/* n10: stand-in for libdrm's xf86drm.h (GPU design 35.2 / 42). build.sh copies it into Mesa's include/; the functions are
 * in n10drm.c, on top of our kernel GPU service. The types are those of Mesa's util/libdrm.h; its static stubs of the
 * functions are renamed away, so a file may include both headers in either order. */
#ifndef N10_XF86DRM_H
#define N10_XF86DRM_H

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "drm-uapi/drm.h"
#include "util/libdrm.h"

#define drmGetVersion n10_drmGetVersion
#define drmFreeVersion n10_drmFreeVersion

#ifdef __cplusplus
extern "C" {
#endif

int drmIoctl(int fd, unsigned long request, void *arg);
drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr v);
int drmCloseBufferHandle(int fd, uint32_t handle);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                           uint32_t *first_signaled);
int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point, uint32_t flags);

/* patched into Mesa by build.sh instead of os_mmap / os_munmap on the DRM descriptor */
void *n10_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, uint64_t offset);
int n10_drm_unmap(void *addr, size_t length);

/* ours: connects to the GPU service and returns the descriptor the screen owns, or -1 */
int n10_drm_open(void);
extern uint32_t n10_drm_jobs, n10_drm_last_status;      /* for the probe's lines */
uint32_t n10_drm_live(void);                             /* buffers this process holds */
uint64_t n10_drm_bytes(void);                            /* their sizes */
/* v679 (GPU design 58.2 / 58.5) */
extern uint32_t n10_drm_nomem;
extern uint64_t n10_drm_nomem_asked, n10_drm_nomem_live, n10_drm_nomem_parked;
long long n10_drm_lseek(int fd, long long offset, int whence);
int n10_drm_import(uint32_t surface, uint32_t *handle, uint32_t *bpr, uint64_t *bytes, int *fd);
void n10_drm_import_end(uint32_t handle);
int n10_drm_surf_sync(uint32_t handle, uint32_t dir);
extern uint32_t n10_drm_creates;
int n10_drm_kstats(uint64_t *s);

#ifdef __cplusplus
}
#endif
#endif
