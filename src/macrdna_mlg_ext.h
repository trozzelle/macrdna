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
 * Supports MAP_FIXED into caller reservations and superset munmap() teardown.
 *
 * Driver mappings are whole 16 KiB pages in every client, an x86_64 process under Rosetta 2
 * (4 KiB pages) included: lengths round up to 16 KiB, a MAP_FIXED address must be 16 KiB
 * aligned (EINVAL otherwise), and macrdna_mlg_munmap() releases every page of a mapping
 * whatever length it is given. Mappings of BAR windows (MMIO) need the arm64 fault trap and
 * fail with EOPNOTSUPP elsewhere. */
void *macrdna_mlg_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int   macrdna_mlg_munmap(void *addr, size_t length);

/* Like mlg_ioctl(), plus SYNC_IOC_FILE_INFO emulation on driver sync_file fds. */
int   macrdna_mlg_ioctl(int fd, uint32_t linux_cmd, void *arg);

/* Returns 0 when healthy, or the sticky negative Linux wire errno latched on
 * the client transport (for example after a fire-and-forget CS failure). */
int macrdna_mlg_latched_error(void);

/* Submit a pre-encoded mlg_lx_frame via MACRDNA_FLAG_NOREPLY, honoring
 * MACRDNA_NOREPLY_CS=0 and falling back to replying async when a CS wait chunk
 * carries DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT. Returns 0 or negative Linux errno. */
int macrdna_mlg_ioctl_noreply(int fd, uint32_t cmd, const void *frame, size_t frame_bytes);

/* Arm a background watch on the driver sync_file descriptor driver_sync_fd, so that
 * poll()/select()/kqueue() on the peer of wake_write_fd (the read end of a pipe or
 * socketpair) wakes when the GPU fence signals.
 *
 * The fence is imported into a driver syncobj before this returns: a bad
 * driver_sync_fd fails here, and after a 0 return the caller may close
 * driver_sync_fd at once, because the watch keeps its own reference to the fence.
 *
 * When the watch ends the library closes wake_write_fd, so the reader sees:
 *   - fence signaled: one byte (value 1), then EOF
 *   - timeout_ns elapsed first, or the watch could not complete (the driver
 *     restarted or failed): EOF with no byte
 * A caller MUST therefore check read(read_fd, &b, 1) == 1 to tell a signaled fence
 * from a timeout. If the reader closes its end first, the watch is dropped without
 * waiting for the fence.
 *
 * Ownership: wake_write_fd transfers to the library only when this returns 0. The
 * library then writes to it and closes it, and the caller must not use or close it
 * again. On -1 the caller keeps both descriptors, nothing is armed, and errno says
 * why: EINVAL for a negative descriptor or a driver_sync_fd the driver rejects, the
 * fcntl(F_SETNOSIGPIPE) error (EBADF for a closed descriptor) for a wake_write_fd
 * that cannot be used, ENOMEM, or the error of the failed driver call (ENODEV when
 * no driver is running).
 *
 * timeout_ns is relative: 0 looks at the fence once, UINT64_MAX never times out.
 *
 * All watches of a process share one lazily started thread and one blocking driver
 * wait, so any number of watches uses at most one of the driver's MLG_LX_MAX_ASYNC
 * concurrent blocking calls. A fence armed while a wait is in flight joins the next
 * wait. Waits last at most about 25 ms, which is also how promptly a timeout or a
 * closed read end is noticed. */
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
