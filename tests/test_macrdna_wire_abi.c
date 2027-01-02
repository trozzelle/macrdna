/*
 * Cross-architecture ABI pin for everything an x86_64 (Rosetta 2) client shares with the native
 * arm64 macrdnad: the Wire v2 payloads, the Linux-file RPC frames and display ops of
 * rt/lx_abi.h, and the Linux DRM, amdgpu and sync_file UAPI structs and ioctl numbers that
 * libmlg_drm relays.
 *
 * Every size, alignment, field offset and ioctl number below is a golden value checked with
 * _Static_assert, so compiling this file for -arch arm64 and for -arch x86_64 proves that both
 * match the table, and so each other, without running either. main() dumps the same table:
 * where Rosetta 2 can run the x86_64 binary the Makefile diffs the two dumps as well.
 *
 * A changed value is a wire or UAPI break. Update the table only after reviewing that break.
 */
#include "macrdna_wire.h"
#include "mlg_uapi.h"

#include <linux/sync_file.h>
#include <rt/lx_abi.h>

#include <stddef.h>
#include <stdio.h>

/* Wire v2 payloads (macrdna_wire.h) */
#define ABI_WIRE_TYPES(T)                                                                          \
	T(struct macrdna_msg_hdr, 24, 4)                                                           \
	T(struct macrdna_slab_bundle_hdr, 8, 4)                                                    \
	T(struct macrdna_slab_desc, 16, 8)                                                         \
	T(struct macrdna_mmap_extent, 24, 8)                                                       \
	T(struct macrdna_lx_identity_resp, 16, 2)                                                  \
	T(struct macrdna_lx_open_req, 8, 4)                                                        \
	T(struct macrdna_lx_open_resp, 8, 4)                                                       \
	T(struct macrdna_lx_close_req, 8, 4)                                                       \
	T(struct macrdna_lx_ioctl_req, 8, 4)                                                       \
	T(struct macrdna_lx_ioctl_resp, 8, 8)                                                      \
	T(struct macrdna_lx_mmap_req, 32, 8)                                                       \
	T(struct macrdna_lx_mmap_resp, 32, 8)                                                      \
	T(struct macrdna_lx_mmap_commit_req, 16, 8)                                                \
	T(struct macrdna_lx_munmap_req, 8, 8)                                                      \
	T(struct macrdna_lx_bar_rw_req, 32, 8)                                                     \
	T(struct macrdna_lx_bar_rw_resp, 8, 8)                                                     \
	T(struct macrdna_lx_kfd_topology_resp, 8, 4)                                               \
	T(struct macrdna_sysfs_entry_hdr, 4, 2)                                                    \
	T(struct macrdna_telemetry_resp, 376, 8)                                                   \
	T(struct macrdna_power_range_u32, 12, 4)                                                   \
	T(struct macrdna_power_fan_curve_point, 4, 2)                                              \
	T(struct macrdna_power_state_resp, 440, 8)                                                 \
	T(struct macrdna_power_set_req, 80, 4)                                                     \
	T(struct macrdna_hsa_info_resp, 528, 8)                                                    \
	T(struct macrdna_hsa_set_window_req, 16, 8)                                                \
	T(struct macrdna_hsa_mem_usage_resp, 48, 8)                                                \
	T(struct macrdna_hsa_bo_alloc_req, 24, 8)                                                  \
	T(struct macrdna_hsa_bo_alloc_resp, 32, 8)                                                 \
	T(struct macrdna_hsa_bo_free_req, 8, 8)                                                    \
	T(struct macrdna_hsa_bo_read_req, 24, 8)                                                   \
	T(struct macrdna_hsa_bo_write_req, 24, 8)                                                  \
	T(struct macrdna_hsa_bo_copy_req, 40, 8)                                                   \
	T(struct macrdna_hsa_code_sync_req, 8, 4)                                                  \
	T(struct macrdna_hsa_queue_create_req, 24, 8)                                              \
	T(struct macrdna_hsa_queue_create_resp, 8, 8)                                              \
	T(struct macrdna_hsa_queue_kick_req, 16, 8)                                                \
	T(struct macrdna_hsa_queue_service_req, 8, 8)                                              \
	T(struct macrdna_hsa_queue_service_resp, 24, 8)                                            \
	T(struct macrdna_hsa_queue_destroy_req, 8, 8)                                              \
	T(struct macrdna_hsa_event_create_resp, 16, 8)                                             \
	T(struct macrdna_hsa_event_id_req, 8, 4)                                                   \
	T(struct macrdna_hsa_event_wait_req, 272, 4)                                               \
	T(struct macrdna_hsa_event_wait_resp, 8, 4)                                                \
	T(struct macrdna_hsa_fault_resp, 16, 8)                                                    \
	T(struct macrdna_hsa_bar_enable_resp, 40, 8)                                               \
	T(struct macrdna_hsa_bo_map_cpu_req, 8, 8)                                                 \
	T(struct macrdna_hsa_bo_map_cpu_resp, 8, 4)

#define ABI_WIRE_FIELDS(F)                                                                         \
	F(struct macrdna_msg_hdr, magic, 0)                                                        \
	F(struct macrdna_msg_hdr, version, 4)                                                      \
	F(struct macrdna_msg_hdr, op, 6)                                                           \
	F(struct macrdna_msg_hdr, flags, 8)                                                        \
	F(struct macrdna_msg_hdr, req_id, 12)                                                      \
	F(struct macrdna_msg_hdr, payload_len, 16)                                                 \
	F(struct macrdna_msg_hdr, status, 20)                                                      \
	F(struct macrdna_slab_bundle_hdr, nslab_fds, 0)                                            \
	F(struct macrdna_slab_bundle_hdr, reserved, 4)                                             \
	F(struct macrdna_slab_desc, slab_id, 0)                                                    \
	F(struct macrdna_slab_desc, reserved, 4)                                                   \
	F(struct macrdna_slab_desc, slab_size, 8)                                                  \
	F(struct macrdna_mmap_extent, backing, 0)                                                  \
	F(struct macrdna_mmap_extent, slab_or_bar, 4)                                              \
	F(struct macrdna_mmap_extent, offset, 8)                                                   \
	F(struct macrdna_mmap_extent, bytes, 16)                                                   \
	F(struct macrdna_lx_identity_resp, domain, 0)                                              \
	F(struct macrdna_lx_identity_resp, bus, 2)                                                 \
	F(struct macrdna_lx_identity_resp, dev, 3)                                                 \
	F(struct macrdna_lx_identity_resp, func, 4)                                                \
	F(struct macrdna_lx_identity_resp, revision_id, 5)                                         \
	F(struct macrdna_lx_identity_resp, vendor_id, 6)                                           \
	F(struct macrdna_lx_identity_resp, device_id, 8)                                           \
	F(struct macrdna_lx_identity_resp, subvendor_id, 10)                                       \
	F(struct macrdna_lx_identity_resp, subdevice_id, 12)                                       \
	F(struct macrdna_lx_identity_resp, reserved, 14)                                           \
	F(struct macrdna_lx_open_req, dev, 0)                                                      \
	F(struct macrdna_lx_open_req, linux_flags, 4)                                              \
	F(struct macrdna_lx_open_resp, fd, 0)                                                      \
	F(struct macrdna_lx_open_resp, reserved, 4)                                                \
	F(struct macrdna_lx_close_req, fd, 0)                                                      \
	F(struct macrdna_lx_close_req, reserved, 4)                                                \
	F(struct macrdna_lx_ioctl_req, fd, 0)                                                      \
	F(struct macrdna_lx_ioctl_req, cmd, 4)                                                     \
	F(struct macrdna_lx_ioctl_resp, result, 0)                                                 \
	F(struct macrdna_lx_mmap_req, fd, 0)                                                       \
	F(struct macrdna_lx_mmap_req, prot, 4)                                                     \
	F(struct macrdna_lx_mmap_req, flags, 8)                                                    \
	F(struct macrdna_lx_mmap_req, reserved, 12)                                                \
	F(struct macrdna_lx_mmap_req, offset, 16)                                                  \
	F(struct macrdna_lx_mmap_req, length, 24)                                                  \
	F(struct macrdna_lx_mmap_resp, handle, 0)                                                  \
	F(struct macrdna_lx_mmap_resp, length, 8)                                                  \
	F(struct macrdna_lx_mmap_resp, backing, 16)                                                \
	F(struct macrdna_lx_mmap_resp, cache, 20)                                                  \
	F(struct macrdna_lx_mmap_resp, reserved, 24)                                               \
	F(struct macrdna_lx_mmap_resp, nextents, 28)                                               \
	F(struct macrdna_lx_mmap_commit_req, handle, 0)                                            \
	F(struct macrdna_lx_mmap_commit_req, client_va, 8)                                         \
	F(struct macrdna_lx_munmap_req, handle, 0)                                                 \
	F(struct macrdna_lx_bar_rw_req, bar, 0)                                                    \
	F(struct macrdna_lx_bar_rw_req, width, 4)                                                  \
	F(struct macrdna_lx_bar_rw_req, is_write, 8)                                               \
	F(struct macrdna_lx_bar_rw_req, reserved, 12)                                              \
	F(struct macrdna_lx_bar_rw_req, offset, 16)                                                \
	F(struct macrdna_lx_bar_rw_req, value, 24)                                                 \
	F(struct macrdna_lx_bar_rw_resp, value, 0)                                                 \
	F(struct macrdna_lx_kfd_topology_resp, nfiles, 0)                                          \
	F(struct macrdna_lx_kfd_topology_resp, gpu_id, 4)                                          \
	F(struct macrdna_sysfs_entry_hdr, path_len, 0)                                             \
	F(struct macrdna_sysfs_entry_hdr, data_len, 2)                                             \
	F(struct macrdna_telemetry_resp, vendor_id, 0)                                             \
	F(struct macrdna_telemetry_resp, device_id, 2)                                             \
	F(struct macrdna_telemetry_resp, revision_id, 4)                                           \
	F(struct macrdna_telemetry_resp, reserved0, 5)                                             \
	F(struct macrdna_telemetry_resp, sensor_valid_mask, 8)                                     \
	F(struct macrdna_telemetry_resp, active_clients, 12)                                       \
	F(struct macrdna_telemetry_resp, uptime_ms, 16)                                            \
	F(struct macrdna_telemetry_resp, gpu_temp_mc, 24)                                          \
	F(struct macrdna_telemetry_resp, gpu_load_pct, 28)                                         \
	F(struct macrdna_telemetry_resp, gpu_power_w, 32)                                          \
	F(struct macrdna_telemetry_resp, gfx_sclk_mhz, 36)                                         \
	F(struct macrdna_telemetry_resp, gfx_mclk_mhz, 40)                                         \
	F(struct macrdna_telemetry_resp, vddgfx_mv, 44)                                            \
	F(struct macrdna_telemetry_resp, vram_total_bytes, 48)                                     \
	F(struct macrdna_telemetry_resp, vram_usable_bytes, 56)                                    \
	F(struct macrdna_telemetry_resp, vram_used_bytes, 64)                                      \
	F(struct macrdna_telemetry_resp, vis_vram_total_bytes, 72)                                 \
	F(struct macrdna_telemetry_resp, vis_vram_used_bytes, 80)                                  \
	F(struct macrdna_telemetry_resp, gtt_total_bytes, 88)                                      \
	F(struct macrdna_telemetry_resp, gtt_used_bytes, 96)                                       \
	F(struct macrdna_telemetry_resp, dart_pool_bytes, 104)                                     \
	F(struct macrdna_telemetry_resp, dart_used_bytes, 112)                                     \
	F(struct macrdna_telemetry_resp, dart_peak_bytes, 120)                                     \
	F(struct macrdna_telemetry_resp, dart_alloc_count, 128)                                    \
	F(struct macrdna_telemetry_resp, dart_free_count, 136)                                     \
	F(struct macrdna_telemetry_resp, irq_handled_count, 144)                                   \
	F(struct macrdna_telemetry_resp, product_name, 152)                                        \
	F(struct macrdna_telemetry_resp, client_names, 216)                                        \
	F(struct macrdna_telemetry_resp, power_cap_w, 344)                                         \
	F(struct macrdna_telemetry_resp, power_cap_default_w, 346)                                 \
	F(struct macrdna_telemetry_resp, fan_rpm, 348)                                             \
	F(struct macrdna_telemetry_resp, fan_pwm_pct, 350)                                         \
	F(struct macrdna_telemetry_resp, reserved_tail_pad, 351)                                   \
	F(struct macrdna_telemetry_resp, gfx_target_version, 352)                                  \
	F(struct macrdna_telemetry_resp, reserved_tail0, 356)                                      \
	F(struct macrdna_telemetry_resp, reserved_tail, 360)                                       \
	F(struct macrdna_power_range_u32, current, 0)                                              \
	F(struct macrdna_power_range_u32, min, 4)                                                  \
	F(struct macrdna_power_range_u32, max, 8)                                                  \
	F(struct macrdna_power_fan_curve_point, temp_c, 0)                                         \
	F(struct macrdna_power_fan_curve_point, pwm_pct, 2)                                        \
	F(struct macrdna_power_state_resp, caps_mask, 0)                                           \
	F(struct macrdna_power_state_resp, source_mask, 4)                                         \
	F(struct macrdna_power_state_resp, persisted_mask, 8)                                      \
	F(struct macrdna_power_state_resp, persist_err, 12)                                        \
	F(struct macrdna_power_state_resp, power_now_w, 16)                                        \
	F(struct macrdna_power_state_resp, power_limit_current_w, 20)                              \
	F(struct macrdna_power_state_resp, power_limit_default_w, 24)                              \
	F(struct macrdna_power_state_resp, power_limit_min_w, 28)                                  \
	F(struct macrdna_power_state_resp, power_limit_max_w, 32)                                  \
	F(struct macrdna_power_state_resp, fan_rpm, 36)                                            \
	F(struct macrdna_power_state_resp, fan_pwm_pct, 40)                                        \
	F(struct macrdna_power_state_resp, fan_pwm_raw, 44)                                        \
	F(struct macrdna_power_state_resp, acoustic_limit_rpm, 48)                                 \
	F(struct macrdna_power_state_resp, acoustic_target_rpm, 60)                                \
	F(struct macrdna_power_state_resp, fan_target_temp_c, 72)                                  \
	F(struct macrdna_power_state_resp, fan_min_pwm_pct, 84)                                    \
	F(struct macrdna_power_state_resp, zero_rpm_enable, 96)                                    \
	F(struct macrdna_power_state_resp, fan_curve_count, 108)                                   \
	F(struct macrdna_power_state_resp, fan_curve_temp_min, 112)                                \
	F(struct macrdna_power_state_resp, fan_curve_temp_max, 116)                                \
	F(struct macrdna_power_state_resp, fan_curve_pwm_min, 120)                                 \
	F(struct macrdna_power_state_resp, fan_curve_pwm_max, 124)                                 \
	F(struct macrdna_power_state_resp, reserved0, 128)                                         \
	F(struct macrdna_power_state_resp, fan_curve, 132)                                         \
	F(struct macrdna_power_state_resp, config_path, 152)                                       \
	F(struct macrdna_power_state_resp, reserved_tail, 408)                                     \
	F(struct macrdna_power_set_req, set_mask, 0)                                               \
	F(struct macrdna_power_set_req, reset_mask, 4)                                             \
	F(struct macrdna_power_set_req, flags, 8)                                                  \
	F(struct macrdna_power_set_req, power_limit_w, 12)                                         \
	F(struct macrdna_power_set_req, acoustic_limit_rpm, 16)                                    \
	F(struct macrdna_power_set_req, acoustic_target_rpm, 20)                                   \
	F(struct macrdna_power_set_req, fan_target_temp_c, 24)                                     \
	F(struct macrdna_power_set_req, fan_min_pwm_pct, 28)                                       \
	F(struct macrdna_power_set_req, zero_rpm_enable, 32)                                       \
	F(struct macrdna_power_set_req, fan_curve_count, 36)                                       \
	F(struct macrdna_power_set_req, fan_curve, 40)                                             \
	F(struct macrdna_power_set_req, reserved, 60)                                              \
	F(struct macrdna_hsa_info_resp, registry_id, 0)                                            \
	F(struct macrdna_hsa_info_resp, vendor_id, 8)                                              \
	F(struct macrdna_hsa_info_resp, device_id, 12)                                             \
	F(struct macrdna_hsa_info_resp, revision_id, 16)                                           \
	F(struct macrdna_hsa_info_resp, bdf, 20)                                                   \
	F(struct macrdna_hsa_info_resp, domain, 24)                                                \
	F(struct macrdna_hsa_info_resp, gfx_major, 28)                                             \
	F(struct macrdna_hsa_info_resp, gfx_minor, 32)                                             \
	F(struct macrdna_hsa_info_resp, gfx_revision, 36)                                          \
	F(struct macrdna_hsa_info_resp, gfx_target_version, 40)                                    \
	F(struct macrdna_hsa_info_resp, compute_units, 44)                                         \
	F(struct macrdna_hsa_info_resp, shader_engines, 48)                                        \
	F(struct macrdna_hsa_info_resp, arrays_per_engine, 52)                                     \
	F(struct macrdna_hsa_info_resp, wavefront_size, 56)                                        \
	F(struct macrdna_hsa_info_resp, simd_per_cu, 60)                                           \
	F(struct macrdna_hsa_info_resp, max_waves_per_simd, 64)                                    \
	F(struct macrdna_hsa_info_resp, group_segment_bytes, 68)                                   \
	F(struct macrdna_hsa_info_resp, private_segment_bytes, 72)                                 \
	F(struct macrdna_hsa_info_resp, scratch_slots_per_cu, 76)                                  \
	F(struct macrdna_hsa_info_resp, queue_slots, 80)                                           \
	F(struct macrdna_hsa_info_resp, queue_min_packets, 84)                                     \
	F(struct macrdna_hsa_info_resp, queue_max_packets, 88)                                     \
	F(struct macrdna_hsa_info_resp, max_clock_mhz, 92)                                         \
	F(struct macrdna_hsa_info_resp, xnack, 96)                                                 \
	F(struct macrdna_hsa_info_resp, sramecc, 100)                                              \
	F(struct macrdna_hsa_info_resp, xcc_count, 104)                                            \
	F(struct macrdna_hsa_info_resp, reserved0, 108)                                            \
	F(struct macrdna_hsa_info_resp, timestamp_frequency, 112)                                  \
	F(struct macrdna_hsa_info_resp, l1_bytes, 120)                                             \
	F(struct macrdna_hsa_info_resp, l2_bytes, 128)                                             \
	F(struct macrdna_hsa_info_resp, l3_bytes, 136)                                             \
	F(struct macrdna_hsa_info_resp, total_vram, 144)                                           \
	F(struct macrdna_hsa_info_resp, usable_vram, 152)                                          \
	F(struct macrdna_hsa_info_resp, visible_vram, 160)                                         \
	F(struct macrdna_hsa_info_resp, offered_window_bytes, 168)                                 \
	F(struct macrdna_hsa_info_resp, gpuvm_base, 176)                                           \
	F(struct macrdna_hsa_info_resp, gpuvm_limit, 184)                                          \
	F(struct macrdna_hsa_info_resp, max_copy_bytes, 192)                                       \
	F(struct macrdna_hsa_info_resp, product_name, 200)                                         \
	F(struct macrdna_hsa_info_resp, has_device_spec, 264)                                      \
	F(struct macrdna_hsa_info_resp, reserved1, 268)                                            \
	F(struct macrdna_hsa_info_resp, device_spec_words, 272)                                    \
	F(struct macrdna_hsa_set_window_req, base, 0)                                              \
	F(struct macrdna_hsa_set_window_req, size, 8)                                              \
	F(struct macrdna_hsa_mem_usage_resp, total_bytes, 0)                                       \
	F(struct macrdna_hsa_mem_usage_resp, usable_bytes, 8)                                      \
	F(struct macrdna_hsa_mem_usage_resp, used_bytes, 16)                                       \
	F(struct macrdna_hsa_mem_usage_resp, free_bytes, 24)                                       \
	F(struct macrdna_hsa_mem_usage_resp, gtt_pool_bytes, 32)                                   \
	F(struct macrdna_hsa_mem_usage_resp, gtt_used_bytes, 40)                                   \
	F(struct macrdna_hsa_bo_alloc_req, size, 0)                                                \
	F(struct macrdna_hsa_bo_alloc_req, alignment, 8)                                           \
	F(struct macrdna_hsa_bo_alloc_req, domain, 16)                                             \
	F(struct macrdna_hsa_bo_alloc_req, reserved, 20)                                           \
	F(struct macrdna_hsa_bo_alloc_resp, handle, 0)                                             \
	F(struct macrdna_hsa_bo_alloc_resp, gpu_va, 8)                                             \
	F(struct macrdna_hsa_bo_alloc_resp, size, 16)                                              \
	F(struct macrdna_hsa_bo_alloc_resp, reserved, 24)                                          \
	F(struct macrdna_hsa_bo_alloc_resp, nextents, 28)                                          \
	F(struct macrdna_hsa_bo_free_req, handle, 0)                                               \
	F(struct macrdna_hsa_bo_read_req, handle, 0)                                               \
	F(struct macrdna_hsa_bo_read_req, offset, 8)                                               \
	F(struct macrdna_hsa_bo_read_req, size, 16)                                                \
	F(struct macrdna_hsa_bo_write_req, handle, 0)                                              \
	F(struct macrdna_hsa_bo_write_req, offset, 8)                                              \
	F(struct macrdna_hsa_bo_write_req, size, 16)                                               \
	F(struct macrdna_hsa_bo_copy_req, src_handle, 0)                                           \
	F(struct macrdna_hsa_bo_copy_req, src_offset, 8)                                           \
	F(struct macrdna_hsa_bo_copy_req, dst_handle, 16)                                          \
	F(struct macrdna_hsa_bo_copy_req, dst_offset, 24)                                          \
	F(struct macrdna_hsa_bo_copy_req, size, 32)                                                \
	F(struct macrdna_hsa_code_sync_req, timeout_us, 0)                                         \
	F(struct macrdna_hsa_code_sync_req, reserved, 4)                                           \
	F(struct macrdna_hsa_queue_create_req, ring_handle, 0)                                     \
	F(struct macrdna_hsa_queue_create_req, metadata_handle, 8)                                 \
	F(struct macrdna_hsa_queue_create_req, packets, 16)                                        \
	F(struct macrdna_hsa_queue_create_req, reserved, 20)                                       \
	F(struct macrdna_hsa_queue_create_resp, queue_handle, 0)                                   \
	F(struct macrdna_hsa_queue_kick_req, queue_handle, 0)                                      \
	F(struct macrdna_hsa_queue_kick_req, packet_index, 8)                                      \
	F(struct macrdna_hsa_queue_service_req, queue_handle, 0)                                   \
	F(struct macrdna_hsa_queue_service_resp, inactive_value, 0)                                \
	F(struct macrdna_hsa_queue_service_resp, fault_flags, 8)                                   \
	F(struct macrdna_hsa_queue_service_resp, reserved, 12)                                     \
	F(struct macrdna_hsa_queue_service_resp, fault_va, 16)                                     \
	F(struct macrdna_hsa_queue_destroy_req, queue_handle, 0)                                   \
	F(struct macrdna_hsa_event_create_resp, id, 0)                                             \
	F(struct macrdna_hsa_event_create_resp, trigger, 4)                                        \
	F(struct macrdna_hsa_event_create_resp, mailbox_va, 8)                                     \
	F(struct macrdna_hsa_event_id_req, id, 0)                                                  \
	F(struct macrdna_hsa_event_id_req, reserved, 4)                                            \
	F(struct macrdna_hsa_event_wait_req, count, 0)                                             \
	F(struct macrdna_hsa_event_wait_req, all, 4)                                               \
	F(struct macrdna_hsa_event_wait_req, timeout_ms, 8)                                        \
	F(struct macrdna_hsa_event_wait_req, reserved, 12)                                         \
	F(struct macrdna_hsa_event_wait_req, ids, 16)                                              \
	F(struct macrdna_hsa_event_wait_resp, result, 0)                                           \
	F(struct macrdna_hsa_event_wait_resp, reserved, 4)                                         \
	F(struct macrdna_hsa_fault_resp, faulted, 0)                                               \
	F(struct macrdna_hsa_fault_resp, reason_flags, 4)                                          \
	F(struct macrdna_hsa_fault_resp, fault_va, 8)                                              \
	F(struct macrdna_hsa_bar_enable_resp, bar, 0)                                              \
	F(struct macrdna_hsa_bar_enable_resp, mem_flush, 4)                                        \
	F(struct macrdna_hsa_bar_enable_resp, reg_flush, 8)                                        \
	F(struct macrdna_hsa_bar_enable_resp, reserved, 12)                                        \
	F(struct macrdna_hsa_bar_enable_resp, bar_offset, 16)                                      \
	F(struct macrdna_hsa_bar_enable_resp, bytes, 24)                                           \
	F(struct macrdna_hsa_bar_enable_resp, visible_vram, 32)                                    \
	F(struct macrdna_hsa_bo_map_cpu_req, handle, 0)                                            \
	F(struct macrdna_hsa_bo_map_cpu_resp, nextents, 0)                                         \
	F(struct macrdna_hsa_bo_map_cpu_resp, reserved, 4)

/* Linux-file RPC frames and display ops (rt/lx_abi.h) */
#define ABI_LX_TYPES(T)                                                                            \
	T(struct mlg_lx_frame, 64, 8)                                                              \
	T(struct mlg_lx_segment, 24, 8)                                                            \
	T(struct mlg_lx_reply, 24, 8)                                                              \
	T(struct mlg_lx_scanout, 104, 8)                                                           \
	T(struct mlg_lx_scanout_state, 120, 8)

#define ABI_LX_FIELDS(F)                                                                           \
	F(struct mlg_lx_frame, magic, 0)                                                           \
	F(struct mlg_lx_frame, version, 4)                                                         \
	F(struct mlg_lx_frame, header_bytes, 6)                                                    \
	F(struct mlg_lx_frame, total_bytes, 8)                                                     \
	F(struct mlg_lx_frame, cmd, 12)                                                            \
	F(struct mlg_lx_frame, arg, 16)                                                            \
	F(struct mlg_lx_frame, nsegs, 24)                                                          \
	F(struct mlg_lx_frame, flags, 28)                                                          \
	F(struct mlg_lx_frame, timeout_va, 32)                                                     \
	F(struct mlg_lx_frame, timeout_ns, 40)                                                     \
	F(struct mlg_lx_frame, reserved, 48)                                                       \
	F(struct mlg_lx_segment, va, 0)                                                            \
	F(struct mlg_lx_segment, size, 8)                                                          \
	F(struct mlg_lx_segment, dir, 12)                                                          \
	F(struct mlg_lx_segment, data_offset, 16)                                                  \
	F(struct mlg_lx_segment, reserved, 20)                                                     \
	F(struct mlg_lx_reply, magic, 0)                                                           \
	F(struct mlg_lx_reply, version, 4)                                                         \
	F(struct mlg_lx_reply, header_bytes, 6)                                                    \
	F(struct mlg_lx_reply, total_bytes, 8)                                                     \
	F(struct mlg_lx_reply, out_segments, 12)                                                   \
	F(struct mlg_lx_reply, result, 16)                                                         \
	F(struct mlg_lx_scanout, version, 0)                                                       \
	F(struct mlg_lx_scanout, op, 4)                                                            \
	F(struct mlg_lx_scanout, fd, 8)                                                            \
	F(struct mlg_lx_scanout, layer, 12)                                                        \
	F(struct mlg_lx_scanout, fb_id, 16)                                                        \
	F(struct mlg_lx_scanout, syncobj, 20)                                                      \
	F(struct mlg_lx_scanout, src_x, 24)                                                        \
	F(struct mlg_lx_scanout, dst_x, 40)                                                        \
	F(struct mlg_lx_scanout, dst_w, 48)                                                        \
	F(struct mlg_lx_scanout, connector, 56)                                                    \
	F(struct mlg_lx_scanout, reserved, 88)                                                     \
	F(struct mlg_lx_scanout_state, version, 0)                                                 \
	F(struct mlg_lx_scanout_state, error, 4)                                                   \
	F(struct mlg_lx_scanout_state, output, 8)                                                  \
	F(struct mlg_lx_scanout_state, attached, 12)                                               \
	F(struct mlg_lx_scanout_state, connector_id, 16)                                           \
	F(struct mlg_lx_scanout_state, width, 32)                                                  \
	F(struct mlg_lx_scanout_state, layer, 44)                                                  \
	F(struct mlg_lx_scanout_state, presents, 48)                                               \
	F(struct mlg_lx_scanout_state, flips, 56)                                                  \
	F(struct mlg_lx_scanout_state, desktop_held, 64)                                           \
	F(struct mlg_lx_scanout_state, connector, 72)                                              \
	F(struct mlg_lx_scanout_state, reserved, 104)

/* Linux DRM, amdgpu and sync_file UAPI as libmlg_drm and macrdnad use it */
#define ABI_UAPI_TYPES(T)                                                                          \
	T(struct drm_version, 64, 8)                                                               \
	T(struct drm_unique, 16, 8)                                                                \
	T(struct drm_get_cap, 16, 8)                                                               \
	T(struct drm_set_client_cap, 16, 8)                                                        \
	T(struct drm_gem_close, 8, 4)                                                              \
	T(struct drm_prime_handle, 12, 4)                                                          \
	T(struct drm_syncobj_create, 8, 4)                                                         \
	T(struct drm_syncobj_destroy, 8, 4)                                                        \
	T(struct drm_syncobj_handle, 24, 8)                                                        \
	T(struct drm_syncobj_wait, 40, 8)                                                          \
	T(struct drm_syncobj_timeline_wait, 48, 8)                                                 \
	T(struct drm_syncobj_array, 16, 8)                                                         \
	T(struct drm_syncobj_timeline_array, 24, 8)                                                \
	T(struct drm_syncobj_transfer, 32, 8)                                                      \
	T(struct drm_amdgpu_gem_create_in, 32, 8)                                                  \
	T(struct drm_amdgpu_gem_create_out, 8, 4)                                                  \
	T(struct drm_amdgpu_bo_list_entry, 8, 4)                                                   \
	T(struct drm_amdgpu_bo_list_in, 24, 8)                                                     \
	T(struct drm_amdgpu_bo_list_out, 8, 4)                                                     \
	T(struct drm_amdgpu_ctx_in, 16, 4)                                                         \
	T(struct drm_amdgpu_vm_in, 8, 4)                                                           \
	T(struct drm_amdgpu_vm_out, 8, 8)                                                          \
	T(struct drm_amdgpu_gem_mmap_in, 8, 4)                                                     \
	T(struct drm_amdgpu_gem_mmap_out, 8, 8)                                                    \
	T(struct drm_amdgpu_gem_wait_idle_in, 16, 8)                                               \
	T(struct drm_amdgpu_gem_wait_idle_out, 8, 4)                                               \
	T(struct drm_amdgpu_cs_chunk, 16, 8)                                                       \
	T(struct drm_amdgpu_cs_in, 24, 8)                                                          \
	T(struct drm_amdgpu_cs_out, 8, 8)                                                          \
	T(struct drm_amdgpu_cs_chunk_ib, 32, 8)                                                    \
	T(struct drm_amdgpu_cs_chunk_dep, 24, 8)                                                   \
	T(struct drm_amdgpu_cs_chunk_fence, 8, 4)                                                  \
	T(struct drm_amdgpu_cs_chunk_syncobj, 16, 8)                                               \
	T(struct drm_amdgpu_fence, 24, 8)                                                          \
	T(struct drm_amdgpu_wait_cs_in, 32, 8)                                                     \
	T(struct drm_amdgpu_wait_cs_out, 8, 8)                                                     \
	T(struct drm_amdgpu_wait_fences_in, 24, 8)                                                 \
	T(struct drm_amdgpu_wait_fences_out, 8, 4)                                                 \
	T(struct drm_amdgpu_gem_va, 64, 8)                                                         \
	T(struct drm_amdgpu_gem_op, 24, 8)                                                         \
	T(struct drm_amdgpu_heap_info, 32, 8)                                                      \
	T(struct drm_amdgpu_memory_info, 96, 8)                                                    \
	T(struct drm_amdgpu_info_vram_gtt, 24, 8)                                                  \
	T(struct drm_amdgpu_info_hw_ip, 40, 8)                                                     \
	T(struct drm_amdgpu_gem_userptr, 24, 8)                                                    \
	T(struct drm_amdgpu_info, 32, 8)                                                           \
	T(union drm_amdgpu_gem_create, 32, 8)                                                      \
	T(union drm_amdgpu_bo_list, 24, 8)                                                         \
	T(union drm_amdgpu_ctx, 16, 8)                                                             \
	T(union drm_amdgpu_vm, 8, 8)                                                               \
	T(union drm_amdgpu_gem_mmap, 8, 8)                                                         \
	T(union drm_amdgpu_gem_wait_idle, 16, 8)                                                   \
	T(union drm_amdgpu_cs, 24, 8)                                                              \
	T(union drm_amdgpu_wait_cs, 32, 8)                                                         \
	T(union drm_amdgpu_wait_fences, 24, 8)                                                     \
	T(union drm_amdgpu_fence_to_handle, 32, 8)                                                 \
	T(struct sync_merge_data, 48, 4)                                                           \
	T(struct sync_fence_info, 80, 8)                                                           \
	T(struct sync_file_info, 56, 8)                                                            \
	T(struct sync_set_deadline, 16, 8)

#define ABI_UAPI_FIELDS(F)                                                                         \
	F(struct drm_version, version_major, 0)                                                    \
	F(struct drm_version, version_minor, 4)                                                    \
	F(struct drm_version, version_patchlevel, 8)                                               \
	F(struct drm_version, name_len, 16)                                                        \
	F(struct drm_version, name, 24)                                                            \
	F(struct drm_version, date_len, 32)                                                        \
	F(struct drm_version, date, 40)                                                            \
	F(struct drm_version, desc_len, 48)                                                        \
	F(struct drm_version, desc, 56)                                                            \
	F(struct drm_unique, unique_len, 0)                                                        \
	F(struct drm_unique, unique, 8)                                                            \
	F(struct drm_get_cap, capability, 0)                                                       \
	F(struct drm_get_cap, value, 8)                                                            \
	F(struct drm_set_client_cap, capability, 0)                                                \
	F(struct drm_set_client_cap, value, 8)                                                     \
	F(struct drm_gem_close, handle, 0)                                                         \
	F(struct drm_gem_close, pad, 4)                                                            \
	F(struct drm_prime_handle, handle, 0)                                                      \
	F(struct drm_prime_handle, flags, 4)                                                       \
	F(struct drm_prime_handle, fd, 8)                                                          \
	F(struct drm_syncobj_create, handle, 0)                                                    \
	F(struct drm_syncobj_create, flags, 4)                                                     \
	F(struct drm_syncobj_destroy, handle, 0)                                                   \
	F(struct drm_syncobj_destroy, pad, 4)                                                      \
	F(struct drm_syncobj_handle, handle, 0)                                                    \
	F(struct drm_syncobj_handle, flags, 4)                                                     \
	F(struct drm_syncobj_handle, fd, 8)                                                        \
	F(struct drm_syncobj_handle, pad, 12)                                                      \
	F(struct drm_syncobj_handle, point, 16)                                                    \
	F(struct drm_syncobj_wait, handles, 0)                                                     \
	F(struct drm_syncobj_wait, timeout_nsec, 8)                                                \
	F(struct drm_syncobj_wait, count_handles, 16)                                              \
	F(struct drm_syncobj_wait, flags, 20)                                                      \
	F(struct drm_syncobj_wait, first_signaled, 24)                                             \
	F(struct drm_syncobj_wait, pad, 28)                                                        \
	F(struct drm_syncobj_wait, deadline_nsec, 32)                                              \
	F(struct drm_syncobj_timeline_wait, handles, 0)                                            \
	F(struct drm_syncobj_timeline_wait, points, 8)                                             \
	F(struct drm_syncobj_timeline_wait, timeout_nsec, 16)                                      \
	F(struct drm_syncobj_timeline_wait, count_handles, 24)                                     \
	F(struct drm_syncobj_timeline_wait, flags, 28)                                             \
	F(struct drm_syncobj_timeline_wait, first_signaled, 32)                                    \
	F(struct drm_syncobj_timeline_wait, pad, 36)                                               \
	F(struct drm_syncobj_timeline_wait, deadline_nsec, 40)                                     \
	F(struct drm_syncobj_array, handles, 0)                                                    \
	F(struct drm_syncobj_array, count_handles, 8)                                              \
	F(struct drm_syncobj_array, pad, 12)                                                       \
	F(struct drm_syncobj_timeline_array, handles, 0)                                           \
	F(struct drm_syncobj_timeline_array, points, 8)                                            \
	F(struct drm_syncobj_timeline_array, count_handles, 16)                                    \
	F(struct drm_syncobj_timeline_array, flags, 20)                                            \
	F(struct drm_syncobj_transfer, src_handle, 0)                                              \
	F(struct drm_syncobj_transfer, dst_handle, 4)                                              \
	F(struct drm_syncobj_transfer, src_point, 8)                                               \
	F(struct drm_syncobj_transfer, dst_point, 16)                                              \
	F(struct drm_syncobj_transfer, flags, 24)                                                  \
	F(struct drm_syncobj_transfer, pad, 28)                                                    \
	F(struct drm_amdgpu_gem_create_in, bo_size, 0)                                             \
	F(struct drm_amdgpu_gem_create_in, alignment, 8)                                           \
	F(struct drm_amdgpu_gem_create_in, domains, 16)                                            \
	F(struct drm_amdgpu_gem_create_in, domain_flags, 24)                                       \
	F(struct drm_amdgpu_gem_create_out, handle, 0)                                             \
	F(struct drm_amdgpu_gem_create_out, _pad, 4)                                               \
	F(struct drm_amdgpu_bo_list_entry, bo_handle, 0)                                           \
	F(struct drm_amdgpu_bo_list_entry, bo_priority, 4)                                         \
	F(struct drm_amdgpu_bo_list_in, operation, 0)                                              \
	F(struct drm_amdgpu_bo_list_in, list_handle, 4)                                            \
	F(struct drm_amdgpu_bo_list_in, bo_number, 8)                                              \
	F(struct drm_amdgpu_bo_list_in, bo_info_size, 12)                                          \
	F(struct drm_amdgpu_bo_list_in, bo_info_ptr, 16)                                           \
	F(struct drm_amdgpu_bo_list_out, list_handle, 0)                                           \
	F(struct drm_amdgpu_bo_list_out, _pad, 4)                                                  \
	F(struct drm_amdgpu_ctx_in, op, 0)                                                         \
	F(struct drm_amdgpu_ctx_in, flags, 4)                                                      \
	F(struct drm_amdgpu_ctx_in, ctx_id, 8)                                                     \
	F(struct drm_amdgpu_ctx_in, priority, 12)                                                  \
	F(struct drm_amdgpu_vm_in, op, 0)                                                          \
	F(struct drm_amdgpu_vm_in, flags, 4)                                                       \
	F(struct drm_amdgpu_vm_out, flags, 0)                                                      \
	F(struct drm_amdgpu_gem_mmap_in, handle, 0)                                                \
	F(struct drm_amdgpu_gem_mmap_in, _pad, 4)                                                  \
	F(struct drm_amdgpu_gem_mmap_out, addr_ptr, 0)                                             \
	F(struct drm_amdgpu_gem_wait_idle_in, handle, 0)                                           \
	F(struct drm_amdgpu_gem_wait_idle_in, flags, 4)                                            \
	F(struct drm_amdgpu_gem_wait_idle_in, timeout, 8)                                          \
	F(struct drm_amdgpu_gem_wait_idle_out, status, 0)                                          \
	F(struct drm_amdgpu_gem_wait_idle_out, domain, 4)                                          \
	F(struct drm_amdgpu_cs_chunk, chunk_id, 0)                                                 \
	F(struct drm_amdgpu_cs_chunk, length_dw, 4)                                                \
	F(struct drm_amdgpu_cs_chunk, chunk_data, 8)                                               \
	F(struct drm_amdgpu_cs_in, ctx_id, 0)                                                      \
	F(struct drm_amdgpu_cs_in, bo_list_handle, 4)                                              \
	F(struct drm_amdgpu_cs_in, num_chunks, 8)                                                  \
	F(struct drm_amdgpu_cs_in, flags, 12)                                                      \
	F(struct drm_amdgpu_cs_in, chunks, 16)                                                     \
	F(struct drm_amdgpu_cs_out, handle, 0)                                                     \
	F(struct drm_amdgpu_cs_chunk_ib, _pad, 0)                                                  \
	F(struct drm_amdgpu_cs_chunk_ib, flags, 4)                                                 \
	F(struct drm_amdgpu_cs_chunk_ib, va_start, 8)                                              \
	F(struct drm_amdgpu_cs_chunk_ib, ib_bytes, 16)                                             \
	F(struct drm_amdgpu_cs_chunk_ib, ip_type, 20)                                              \
	F(struct drm_amdgpu_cs_chunk_ib, ip_instance, 24)                                          \
	F(struct drm_amdgpu_cs_chunk_ib, ring, 28)                                                 \
	F(struct drm_amdgpu_cs_chunk_dep, ip_type, 0)                                              \
	F(struct drm_amdgpu_cs_chunk_dep, ip_instance, 4)                                          \
	F(struct drm_amdgpu_cs_chunk_dep, ring, 8)                                                 \
	F(struct drm_amdgpu_cs_chunk_dep, ctx_id, 12)                                              \
	F(struct drm_amdgpu_cs_chunk_dep, handle, 16)                                              \
	F(struct drm_amdgpu_cs_chunk_fence, handle, 0)                                             \
	F(struct drm_amdgpu_cs_chunk_fence, offset, 4)                                             \
	F(struct drm_amdgpu_cs_chunk_syncobj, handle, 0)                                           \
	F(struct drm_amdgpu_cs_chunk_syncobj, flags, 4)                                            \
	F(struct drm_amdgpu_cs_chunk_syncobj, point, 8)                                            \
	F(struct drm_amdgpu_fence, ctx_id, 0)                                                      \
	F(struct drm_amdgpu_fence, ip_type, 4)                                                     \
	F(struct drm_amdgpu_fence, ip_instance, 8)                                                 \
	F(struct drm_amdgpu_fence, ring, 12)                                                       \
	F(struct drm_amdgpu_fence, seq_no, 16)                                                     \
	F(struct drm_amdgpu_wait_cs_in, handle, 0)                                                 \
	F(struct drm_amdgpu_wait_cs_in, timeout, 8)                                                \
	F(struct drm_amdgpu_wait_cs_in, ip_type, 16)                                               \
	F(struct drm_amdgpu_wait_cs_in, ip_instance, 20)                                           \
	F(struct drm_amdgpu_wait_cs_in, ring, 24)                                                  \
	F(struct drm_amdgpu_wait_cs_in, ctx_id, 28)                                                \
	F(struct drm_amdgpu_wait_cs_out, status, 0)                                                \
	F(struct drm_amdgpu_wait_fences_in, fences, 0)                                             \
	F(struct drm_amdgpu_wait_fences_in, fence_count, 8)                                        \
	F(struct drm_amdgpu_wait_fences_in, wait_all, 12)                                          \
	F(struct drm_amdgpu_wait_fences_in, timeout_ns, 16)                                        \
	F(struct drm_amdgpu_wait_fences_out, status, 0)                                            \
	F(struct drm_amdgpu_wait_fences_out, first_signaled, 4)                                    \
	F(struct drm_amdgpu_gem_va, handle, 0)                                                     \
	F(struct drm_amdgpu_gem_va, _pad, 4)                                                       \
	F(struct drm_amdgpu_gem_va, operation, 8)                                                  \
	F(struct drm_amdgpu_gem_va, flags, 12)                                                     \
	F(struct drm_amdgpu_gem_va, va_address, 16)                                                \
	F(struct drm_amdgpu_gem_va, offset_in_bo, 24)                                              \
	F(struct drm_amdgpu_gem_va, map_size, 32)                                                  \
	F(struct drm_amdgpu_gem_va, vm_timeline_point, 40)                                         \
	F(struct drm_amdgpu_gem_va, vm_timeline_syncobj_out, 48)                                   \
	F(struct drm_amdgpu_gem_va, num_syncobj_handles, 52)                                       \
	F(struct drm_amdgpu_gem_va, input_fence_syncobj_handles, 56)                               \
	F(struct drm_amdgpu_gem_op, handle, 0)                                                     \
	F(struct drm_amdgpu_gem_op, op, 4)                                                         \
	F(struct drm_amdgpu_gem_op, value, 8)                                                      \
	F(struct drm_amdgpu_gem_op, num_entries, 16)                                               \
	F(struct drm_amdgpu_gem_op, padding, 20)                                                   \
	F(struct drm_amdgpu_heap_info, total_heap_size, 0)                                         \
	F(struct drm_amdgpu_heap_info, usable_heap_size, 8)                                        \
	F(struct drm_amdgpu_heap_info, heap_usage, 16)                                             \
	F(struct drm_amdgpu_heap_info, max_allocation, 24)                                         \
	F(struct drm_amdgpu_memory_info, vram, 0)                                                  \
	F(struct drm_amdgpu_memory_info, cpu_accessible_vram, 32)                                  \
	F(struct drm_amdgpu_memory_info, gtt, 64)                                                  \
	F(struct drm_amdgpu_info_vram_gtt, vram_size, 0)                                           \
	F(struct drm_amdgpu_info_vram_gtt, vram_cpu_accessible_size, 8)                            \
	F(struct drm_amdgpu_info_vram_gtt, gtt_size, 16)                                           \
	F(struct drm_amdgpu_info_hw_ip, hw_ip_version_major, 0)                                    \
	F(struct drm_amdgpu_info_hw_ip, hw_ip_version_minor, 4)                                    \
	F(struct drm_amdgpu_info_hw_ip, capabilities_flags, 8)                                     \
	F(struct drm_amdgpu_info_hw_ip, ib_start_alignment, 16)                                    \
	F(struct drm_amdgpu_info_hw_ip, ib_size_alignment, 20)                                     \
	F(struct drm_amdgpu_info_hw_ip, available_rings, 24)                                       \
	F(struct drm_amdgpu_info_hw_ip, ip_discovery_version, 28)                                  \
	F(struct drm_amdgpu_info_hw_ip, userq_num_slots, 32)                                       \
	F(struct drm_amdgpu_gem_userptr, addr, 0)                                                  \
	F(struct drm_amdgpu_gem_userptr, size, 8)                                                  \
	F(struct drm_amdgpu_gem_userptr, flags, 16)                                                \
	F(struct drm_amdgpu_gem_userptr, handle, 20)                                               \
	F(struct drm_amdgpu_info, return_pointer, 0)                                               \
	F(struct drm_amdgpu_info, return_size, 8)                                                  \
	F(struct drm_amdgpu_info, query, 12)                                                       \
	F(struct drm_amdgpu_info, mode_crtc, 16)                                                   \
	F(struct drm_amdgpu_info, query_hw_ip, 16)                                                 \
	F(struct drm_amdgpu_info, read_mmr_reg, 16)                                                \
	F(struct drm_amdgpu_info, query_fw, 16)                                                    \
	F(struct drm_amdgpu_info, vbios_info, 16)                                                  \
	F(struct drm_amdgpu_info, sensor_info, 16)                                                 \
	F(struct drm_amdgpu_info, video_cap, 16)                                                   \
	F(struct sync_merge_data, name, 0)                                                         \
	F(struct sync_merge_data, fd2, 32)                                                         \
	F(struct sync_merge_data, fence, 36)                                                       \
	F(struct sync_merge_data, flags, 40)                                                       \
	F(struct sync_merge_data, pad, 44)                                                         \
	F(struct sync_fence_info, obj_name, 0)                                                     \
	F(struct sync_fence_info, driver_name, 32)                                                 \
	F(struct sync_fence_info, status, 64)                                                      \
	F(struct sync_fence_info, flags, 68)                                                       \
	F(struct sync_fence_info, timestamp_ns, 72)                                                \
	F(struct sync_file_info, name, 0)                                                          \
	F(struct sync_file_info, status, 32)                                                       \
	F(struct sync_file_info, flags, 36)                                                        \
	F(struct sync_file_info, num_fences, 40)                                                   \
	F(struct sync_file_info, pad, 44)                                                          \
	F(struct sync_file_info, sync_fence_info, 48)                                              \
	F(struct sync_set_deadline, deadline_ns, 0)                                                \
	F(struct sync_set_deadline, pad, 8)

#define ABI_IOCTLS(V)                                                                              \
	V(DRM_IOCTL_VERSION, 0xc0406400u)                                                          \
	V(DRM_IOCTL_GET_UNIQUE, 0xc0106401u)                                                       \
	V(DRM_IOCTL_GET_CAP, 0xc010640cu)                                                          \
	V(DRM_IOCTL_SET_CLIENT_CAP, 0x4010640du)                                                   \
	V(DRM_IOCTL_GEM_CLOSE, 0x40086409u)                                                        \
	V(DRM_IOCTL_PRIME_HANDLE_TO_FD, 0xc00c642du)                                               \
	V(DRM_IOCTL_PRIME_FD_TO_HANDLE, 0xc00c642eu)                                               \
	V(DRM_IOCTL_SYNCOBJ_CREATE, 0xc00864bfu)                                                   \
	V(DRM_IOCTL_SYNCOBJ_DESTROY, 0xc00864c0u)                                                  \
	V(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, 0xc01864c1u)                                             \
	V(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, 0xc01864c2u)                                             \
	V(DRM_IOCTL_SYNCOBJ_WAIT, 0xc02864c3u)                                                     \
	V(DRM_IOCTL_SYNCOBJ_RESET, 0xc01064c4u)                                                    \
	V(DRM_IOCTL_SYNCOBJ_SIGNAL, 0xc01064c5u)                                                   \
	V(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, 0xc03064cau)                                            \
	V(DRM_IOCTL_SYNCOBJ_QUERY, 0xc01864cbu)                                                    \
	V(DRM_IOCTL_SYNCOBJ_TRANSFER, 0xc02064ccu)                                                 \
	V(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, 0xc01864cdu)                                          \
	V(DRM_IOCTL_AMDGPU_GEM_CREATE, 0xc0206440u)                                                \
	V(DRM_IOCTL_AMDGPU_GEM_MMAP, 0xc0086441u)                                                  \
	V(DRM_IOCTL_AMDGPU_CTX, 0xc0106442u)                                                       \
	V(DRM_IOCTL_AMDGPU_BO_LIST, 0xc0186443u)                                                   \
	V(DRM_IOCTL_AMDGPU_CS, 0xc0186444u)                                                        \
	V(DRM_IOCTL_AMDGPU_INFO, 0x40206445u)                                                      \
	V(DRM_IOCTL_AMDGPU_GEM_METADATA, 0xc1206446u)                                              \
	V(DRM_IOCTL_AMDGPU_GEM_WAIT_IDLE, 0xc0106447u)                                             \
	V(DRM_IOCTL_AMDGPU_GEM_VA, 0x40406448u)                                                    \
	V(DRM_IOCTL_AMDGPU_WAIT_CS, 0xc0206449u)                                                   \
	V(DRM_IOCTL_AMDGPU_GEM_OP, 0xc0186450u)                                                    \
	V(DRM_IOCTL_AMDGPU_GEM_USERPTR, 0xc0186451u)                                               \
	V(DRM_IOCTL_AMDGPU_WAIT_FENCES, 0xc0186452u)                                               \
	V(DRM_IOCTL_AMDGPU_VM, 0xc0086453u)                                                        \
	V(DRM_IOCTL_AMDGPU_FENCE_TO_HANDLE, 0xc0206454u)                                           \
	V(SYNC_IOC_MERGE, 0xc0303e03u)                                                             \
	V(SYNC_IOC_FILE_INFO, 0xc0383e04u)                                                         \
	V(SYNC_IOC_SET_DEADLINE, 0x40103e05u)

#define ABI_TYPES(T) ABI_WIRE_TYPES(T) ABI_LX_TYPES(T) ABI_UAPI_TYPES(T)
#define ABI_FIELDS(F) ABI_WIRE_FIELDS(F) ABI_LX_FIELDS(F) ABI_UAPI_FIELDS(F)

#define ASSERT_TYPE(T, SIZE, ALIGN)                                                                \
	_Static_assert(sizeof(T) == (SIZE), "sizeof(" #T ")");                                     \
	_Static_assert(_Alignof(T) == (ALIGN), "alignof(" #T ")");
#define ASSERT_OFF(T, F, OFF) _Static_assert(offsetof(T, F) == (OFF), "offsetof(" #T ", " #F ")");
#define ASSERT_IOCTL(V, VALUE) _Static_assert((V) == (VALUE), #V);

ABI_TYPES(ASSERT_TYPE)
ABI_FIELDS(ASSERT_OFF)
ABI_IOCTLS(ASSERT_IOCTL)

#define DUMP_TYPE(T, SIZE, ALIGN)                                                                  \
	printf("sizeof(%s)=%zu alignof=%zu\n", #T, sizeof(T), _Alignof(T));
#define DUMP_OFF(T, F, OFF) printf("  %s.%s=%zu\n", #T, #F, offsetof(T, F));
#define DUMP_IOCTL(V, VALUE) printf("%s=0x%08lx\n", #V, (unsigned long)(V));

int main(void)
{
	ABI_TYPES(DUMP_TYPE)
	ABI_FIELDS(DUMP_OFF)
	ABI_IOCTLS(DUMP_IOCTL)
	return 0;
}
