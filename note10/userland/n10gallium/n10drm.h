/* n10drm.h (GPU design 101.6): everything n10drm.c shares with n10g.c and the patched Mesa files; included by the definer and by every user.
 * xf86drm.h includes it for Mesa. The host check (n10r3b.c, real libdrm) defines the few counters it needs itself. */
#ifndef N10DRM_H
#define N10DRM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* patched into Mesa by build.sh instead of os_mmap / os_munmap / lseek on the DRM descriptor */
void *n10_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, uint64_t offset);
int n10_drm_unmap(void *addr, size_t length);
long long n10_drm_lseek(int fd, long long offset, int whence);

/* ours: connects to the GPU service and returns the descriptor the screen owns, or -1 */
int n10_drm_open(void);
extern uint32_t n10_drm_jobs, n10_drm_last_status;      /* for the probe's lines */
/* v695 (gpu-port 119.3): the job queue */
int n10_drm_drain(void);
void n10_drm_wait_maps(const void *a, const void *b);   /* v729: the jobs that use the buffers mapped there */
uint32_t n10_drm_take(void);
uint32_t n10_drm_bad_after(uint64_t from);           /* v708: did a job after "from" fail; its status */
uint32_t n10_drm_queued(void);
uint64_t n10_drm_mark(void);                            /* v702 (L3) */
int n10_drm_wait_to(uint64_t from, uint64_t mark);
extern uint32_t n10_drm_queue_bad, n10_drm_flush_only;
/* v728 (gpu-port 262 item 2): where the caller waits for the GPU; n10drm.c sums the ns and the count of the waits by place */
enum { N10_PW_OTHER, N10_PW_DRAIN, N10_PW_WRITE, N10_PW_READ, N10_PW_END, N10_PW_END2, N10_PW_MAP, N10_PW_FULL, N10_PW_BLIT, N10_PW_N };
extern uint32_t n10_drm_place, n10_drm_pw_n[N10_PW_N];
extern uint64_t n10_drm_pw_ns[N10_PW_N];
extern uint64_t n10_drm_hw_us;                           /* 119.5 */
uint32_t n10_drm_live(void);                             /* buffers this process holds */
uint64_t n10_drm_bytes(void);                            /* their sizes */
/* v679 (GPU design 58.2 / 58.5) */
extern uint32_t n10_drm_nomem;
extern uint64_t n10_drm_nomem_asked, n10_drm_nomem_live, n10_drm_nomem_parked;
extern uint32_t n10_drm_break_next;                      /* v680 (C12): the next job goes to an unmapped address */
int n10_drm_import(uint32_t surface, uint32_t *handle, uint32_t *bpr, uint64_t *bytes, int *fd);
void n10_drm_import_end(uint32_t handle);
extern int n10_drm_import_final;   /* v724: the last import was refused for its size: no second try */
/* v699 (gpu-port 134, L2): a half of the panel buffer, made by the kernel in this client, as an import of Mesa's (ends with import_end) */
int n10_drm_adopt(uint32_t h, uint64_t va, uint64_t bytes, uint32_t *handle, int *fd);
uint32_t n10_drm_surface_id(uint32_t handle);
uint64_t n10_drm_last_job(void);                        /* the kernel's number of the last job submitted */
int n10_drm_surf_sync(uint32_t handle, uint32_t dir);
extern uint32_t n10_drm_creates;
/* v739 (gpu-port 279.8 items 2, 3): waits for the queued jobs that use the surface of this handle, up to the last of them only (all: the
 * whole queue, as before v739, and only when one of them uses it). Then the CPU may clean the surface; N10_SURF_CLEANED on surf_sync says it
 * has, and the kernel leaves its own cache loop out. surf_bytes: the length that loop covers, from the surface's base. */
#define N10_SURF_CLEANED    4u
void n10_drm_surf_wait(uint32_t handle, int all);
uint64_t n10_drm_surf_bytes(uint32_t handle);
uint64_t n10_drm_done(void);                            /* jobs waited for: a mark of n10_drm_mark() at or below it is finished */
/* v738 (gpu-port 278.5 item 1): a kernel buffer made by a thread that does not hold the library's lock. make: 0 = none; the next
 * CREATE_BO of exactly this size and flags takes it. drop (with the lock): frees it if it was not taken. */
uint32_t n10_drm_ready_make(uint64_t size, uint32_t flags);
void n10_drm_ready_drop(uint32_t id);
/* the largest CREATE_BO since the caller put 0 here */
extern uint64_t n10_drm_big_size;
extern uint32_t n10_drm_big_flags;
/* v691 (gpu-port 105.6): ns spent mapping, and unmapping and freeing, buffers */
extern uint64_t n10_drm_map_ns, n10_drm_free_ns, n10_drm_qf_n, n10_drm_qf_ns;
/* v691 (105.1): gives the buffers Mesa keeps back; defined by n10bocache.py in pan_bo.c (the device build only) */
void n10_bo_evict_all(void);
int n10_drm_kstats(uint64_t *s);

/* v689 (gpu-port 97.1): the times of the library's calls; also used by the patched panfrost_shader_get */
void n10_drm_slow(uint64_t out[6]);
unsigned long long n10_comp_begin(void);
void n10_comp_end(unsigned long long *from);
/* v735 (gpu-port 275.7): buffers mapped and their KiB; and which shaders are compiled: the tag the caller set before (a hash
 * of the shader; at a draw, of the bound pipeline's fragment shader) with the time taken */
#define N10_COMP_LIST 40u
extern uint64_t n10_drm_maps, n10_drm_map_kb, n10_drm_map_max_ns;      /* v736: the longest map call since n10g_begin */
extern uint32_t n10_comp_tag, n10_comp_draw, n10_comp_listed;
extern struct n10_comp_rec { uint32_t tag, draw, us; } n10_comp_list[N10_COMP_LIST];

#ifdef __cplusplus
}
#endif
#endif
