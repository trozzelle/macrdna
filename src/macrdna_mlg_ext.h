/*
 * macrdna Stage 1b.3 (Track 3a): macrdna_mlg_ext.h
 *
 * macrdna-specific extensions exported by libmlg_drm.dylib for libamdf/macos:
 *   - Placed MAP_FIXED mappings into a caller's PROT_NONE host reservation
 *     (for KFD GTT BOs, BAR2 doorbells, and BAR5 HDP flush pages)
 *   - Materializing macrdnad's live KFD + DRM sysfs tree into a temp directory
 *     consumed verbatim by libamdf/src/gpu/umd/kfd/topology.c
 */
#ifndef MACRDNA_MLG_EXT_H
#define MACRDNA_MLG_EXT_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Drop-in mmap/munmap wrappers for KFD/DRM + anonymous PROT_NONE reservations.
 * Supports MAP_FIXED into caller reservations and superset munmap() teardown. */
void *macrdna_mlg_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int   macrdna_mlg_munmap(void *addr, size_t length);

/* Like mlg_ioctl(), plus SYNC_IOC_FILE_INFO emulation on driver sync_file fds. */
int   macrdna_mlg_ioctl(int fd, uint32_t linux_cmd, void *arg);

/* Arm a non-blocking background waiter on a driver sync_file fd: writes 1 byte
 * to wake_write_fd (taking ownership and closing wake_write_fd on completion)
 * once the GPU fence signals so POSIX poll()/select()/kqueue() on the peer fd wakes. */
int   macrdna_mlg_sync_file_watch(int driver_sync_fd, int wake_write_fd, uint64_t timeout_ns);

/* Fetch MACRDNA_OP_LX_KFD_TOPOLOGY from macrdnad and materialize a temp sysfs
 * tree under /tmp/macrdna-sysfs-XXXXXX (written into dir_out). Returns 0 on
 * success, -1 with errno set on failure. */
int   macrdna_mlg_materialize_kfd_sysfs(char *dir_out, size_t dir_cap, uint32_t *gpu_id_out);
void  macrdna_mlg_cleanup_kfd_sysfs(const char *dir);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_MLG_EXT_H */
