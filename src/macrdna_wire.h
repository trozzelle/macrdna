/*
 * macrdna Stage 1b: macrdna_wire.h
 *
 * Deepened C11 macrdna Wire v2 module: framed little-endian binary RPC over
 * AF_UNIX SOCK_STREAM between macrdnad and macOS clients (libmlg_drm,
 * libhsa-runtime64, macrdna-stat, and offline socketpair tests).
 *
 * Zero mac_linuxgpu or tinygpu_bridge header dependencies.
 *
 * Framing invariant for SCM_RIGHTS alignment on SOCK_STREAM:
 *   - Every message begins with one header sendmsg()/recvmsg() of exactly
 *     sizeof(struct macrdna_msg_hdr) bytes; any SCM_RIGHTS fds are attached
 *     exclusively to that header sendmsg().
 *   - Whenever (hdr.flags & MACRDNA_FLAG_HAS_SLAB_FDS) is set on a reply,
 *     the wire payload begins with the uniform Wire v2 Slab Bundle prefix:
 *       struct macrdna_slab_bundle_hdr  bundle;
 *       struct macrdna_slab_desc        descs[bundle.nslab_fds]; // 1:1 with SCM_RIGHTS fds
 *       uint8_t                        op_payload[...];         // stripped view delivered to callers
 *   - Immediately after the Slab Bundle prefix (or at byte 0 when no slabs are
 *     attached), the op-specific payload bytes follow.
 */
#ifndef MACRDNA_WIRE_H
#define MACRDNA_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_WIRE_MAGIC        0x4D52444Eu /* "MRDN" */
#define MACRDNA_WIRE_VERSION      2u
#define MACRDNA_DEFAULT_SOCK_PATH "/tmp/macrdnad.sock"
#define MACRDNA_LOCK_PATH_ENV     "MACRDNA_LOCK_PATH"
/* Last-resort lockfile location when neither MACRDNA_LOCK_PATH nor HOME is set; %u is the user id. */
#define MACRDNA_LOCK_FALLBACK_FMT "/tmp/macrdnad-%u.lock"
#define MACRDNA_MAX_WIRE_SLABS    24u
#define MACRDNA_MAX_MMAP_EXTENTS  4096u
#define MACRDNA_MAX_PAYLOAD_BYTES (20u * 1024u * 1024u)

/* Header flags */
#define MACRDNA_FLAG_ASYNC        (1u << 0)
#define MACRDNA_FLAG_NOREPLY      (1u << 1)
#define MACRDNA_FLAG_HAS_SLAB_FDS (1u << 2)
#define MACRDNA_FLAG_ERR_LATCHED  (1u << 3)

/* Wire extent backing values (matches RT_LX_RANGE_CPU / RT_LX_RANGE_BAR) */
#define MACRDNA_RANGE_CPU         1u
#define MACRDNA_RANGE_BAR         2u

/* Canonical Linux asm-generic wire errno magnitudes (wire status is 0 or -MACRDNA_LX_*) */
#define MACRDNA_LX_EPERM          1
#define MACRDNA_LX_ENOENT         2
#define MACRDNA_LX_ESRCH          3
#define MACRDNA_LX_EINTR          4
#define MACRDNA_LX_EIO            5
#define MACRDNA_LX_ENXIO          6
#define MACRDNA_LX_E2BIG          7
#define MACRDNA_LX_ENOEXEC        8
#define MACRDNA_LX_EBADF          9
#define MACRDNA_LX_ECHILD         10
#define MACRDNA_LX_EAGAIN         11
#define MACRDNA_LX_ENOMEM         12
#define MACRDNA_LX_EACCES         13
#define MACRDNA_LX_EFAULT         14
#define MACRDNA_LX_EBUSY          16
#define MACRDNA_LX_EEXIST         17
#define MACRDNA_LX_EXDEV          18
#define MACRDNA_LX_ENODEV         19
#define MACRDNA_LX_ENOTDIR        20
#define MACRDNA_LX_EISDIR         21
#define MACRDNA_LX_EINVAL         22
#define MACRDNA_LX_ENFILE         23
#define MACRDNA_LX_EMFILE         24
#define MACRDNA_LX_ENOTTY         25
#define MACRDNA_LX_EFBIG          27
#define MACRDNA_LX_ENOSPC         28
#define MACRDNA_LX_ESPIPE         29
#define MACRDNA_LX_EROFS          30
#define MACRDNA_LX_EMLINK         31
#define MACRDNA_LX_EPIPE          32
#define MACRDNA_LX_EDOM           33
#define MACRDNA_LX_ERANGE         34
#define MACRDNA_LX_EDEADLK        35
#define MACRDNA_LX_ENAMETOOLONG   36
#define MACRDNA_LX_ENOSYS         38
#define MACRDNA_LX_ETIME          62
#define MACRDNA_LX_EPROTO         71
#define MACRDNA_LX_EOVERFLOW      75
#define MACRDNA_LX_ENOTSOCK       88
#define MACRDNA_LX_EMSGSIZE       90
#define MACRDNA_LX_EOPNOTSUPP     95
#define MACRDNA_LX_ECONNABORTED   103
#define MACRDNA_LX_ECONNRESET     104
#define MACRDNA_LX_ENOBUFS        105
#define MACRDNA_LX_ESHUTDOWN      108
#define MACRDNA_LX_ETIMEDOUT      110
#define MACRDNA_LX_ECONNREFUSED   111
#define MACRDNA_LX_EALREADY       114
#define MACRDNA_LX_EINPROGRESS    115
#define MACRDNA_LX_EDQUOT         122
#define MACRDNA_LX_ECANCELED      125

#if defined(__cplusplus) && __cplusplus >= 201103L
#define MACRDNA_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__cplusplus)
#define MACRDNA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
#define MACRDNA_STATIC_ASSERT(cond, msg)
#endif

enum macrdna_op {
	MACRDNA_OP_PING              = 0,

	/* Path 1: Linux-file DRM/KFD (rt/lx_files.h / libmlg_drm) */
	MACRDNA_OP_LX_IDENTITY       = 1,
	MACRDNA_OP_LX_OPEN           = 2,
	MACRDNA_OP_LX_CLOSE          = 3,
	MACRDNA_OP_LX_IOCTL          = 4,
	MACRDNA_OP_LX_MMAP           = 5,
	MACRDNA_OP_LX_MMAP_COMMIT    = 6,
	MACRDNA_OP_LX_MUNMAP         = 7,
	MACRDNA_OP_LX_BAR_RW         = 8,
	MACRDNA_OP_LX_KFD_TOPOLOGY   = 9,

	/* Daemon telemetry & introspection (AMDGPU_INFO + bridge stats + clients) */
	MACRDNA_OP_TELEMETRY         = 0x10,
	MACRDNA_OP_POWER_GET         = 0x11,
	MACRDNA_OP_POWER_SET         = 0x12,


	/* Display & scanout control (Milestone 1) */
	MACRDNA_OP_LX_SCANOUT        = 0x20,
	MACRDNA_OP_DISPLAY_CTRL      = 0x21,
	MACRDNA_OP_DISPLAY_SURFACE_ALLOC = 0x22,
	MACRDNA_OP_DISPLAY_SURFACE_FREE  = 0x23,
	MACRDNA_OP_DISPLAY_PRESENT       = 0x24,
	/* Path 2: Native Compute / HSA (rt/kfd_session.h / libhsa-runtime64) */
	MACRDNA_OP_HSA_INFO          = 0x100,
	MACRDNA_OP_HSA_SET_WINDOW    = 0x101,
	MACRDNA_OP_HSA_MEM_USAGE     = 0x102,
	MACRDNA_OP_HSA_BO_ALLOC      = 0x103, /* VRAM (private) or GTT (window, returns extents + slabs) */
	MACRDNA_OP_HSA_BO_FREE       = 0x104,
	MACRDNA_OP_HSA_BO_READ       = 0x105,
	MACRDNA_OP_HSA_BO_WRITE      = 0x106,
	MACRDNA_OP_HSA_BO_COPY       = 0x107,
	MACRDNA_OP_HSA_CODE_SYNC     = 0x108,
	MACRDNA_OP_HSA_QUEUE_CREATE  = 0x109,
	MACRDNA_OP_HSA_QUEUE_KICK    = 0x10A,
	MACRDNA_OP_HSA_QUEUE_SERVICE = 0x10B,
	MACRDNA_OP_HSA_QUEUE_DESTROY = 0x10C,
	MACRDNA_OP_HSA_EVENT_CREATE  = 0x10D,
	MACRDNA_OP_HSA_EVENT_DESTROY = 0x10E,
	MACRDNA_OP_HSA_EVENT_SET     = 0x10F,
	MACRDNA_OP_HSA_EVENT_WAIT    = 0x110,
	MACRDNA_OP_HSA_FAULT_QUERY   = 0x111,
	MACRDNA_OP_HSA_BAR_ENABLE    = 0x112,
	MACRDNA_OP_HSA_BO_MAP_CPU    = 0x113,

	/* Reserved for Stage 2 (IOSurface zero-copy) */
	MACRDNA_OP_IMPORT_IOSURF     = 0x200,
};

struct macrdna_msg_hdr {
	uint32_t magic;
	uint16_t version;
	uint16_t op;
	uint32_t flags;
	uint32_t req_id;
	uint32_t payload_len;
	int32_t  status; /* reply: 0 or negated Linux errno (-MACRDNA_LX_*) */
};

struct macrdna_slab_bundle_hdr {
	uint32_t nslab_fds; /* 1..MACRDNA_MAX_WIRE_SLABS */
	uint32_t reserved;  /* 0 */
};

struct macrdna_slab_desc {
	uint32_t slab_id;
	uint32_t reserved;
	uint64_t slab_size;
};

struct macrdna_mmap_extent {
	uint32_t backing;     /* MACRDNA_RANGE_CPU (1) or MACRDNA_RANGE_BAR (2) */
	uint32_t slab_or_bar; /* slab_id for CPU, bar index for BAR */
	uint64_t offset;      /* byte offset in slab shm_fd or in BAR */
	uint64_t bytes;
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_msg_hdr) == 24,
		     "macrdna_msg_hdr must be 24 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_slab_bundle_hdr) == 8,
		     "macrdna_slab_bundle_hdr must be 8 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_slab_desc) == 16,
		     "macrdna_slab_desc must be 16 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_mmap_extent) == 24,
		     "macrdna_mmap_extent must be 24 bytes");

/* ------------------------------------------------------------------------- */
/* Path 1: Linux-file DRM/KFD payloads                                       */
/* ------------------------------------------------------------------------- */

struct macrdna_lx_identity_resp {
	uint16_t domain;
	uint8_t  bus;
	uint8_t  dev;
	uint8_t  func;
	uint8_t  revision_id;
	uint16_t vendor_id;
	uint16_t device_id;
	uint16_t subvendor_id;
	uint16_t subdevice_id;
	uint16_t reserved;
};

struct macrdna_lx_open_req {
	uint32_t dev;
	uint32_t linux_flags;
};

struct macrdna_lx_open_resp {
	int32_t  fd;
	uint32_t reserved;
};

struct macrdna_lx_close_req {
	int32_t  fd;
	uint32_t reserved;
};

/* Followed immediately by frame_bytes of mlg_lx_frame */
struct macrdna_lx_ioctl_req {
	int32_t  fd;
	uint32_t cmd;
};

/* Followed immediately by reply_bytes of mlg_lx_reply */
struct macrdna_lx_ioctl_resp {
	int64_t  result;
};

struct macrdna_lx_mmap_req {
	int32_t  fd;
	uint32_t prot;
	uint32_t flags;
	uint32_t reserved;
	uint64_t offset;
	uint64_t length;
};

/*
 * Wire v2 LX_MMAP op-specific reply payload (after uniform Slab Bundle strip):
 *   struct macrdna_lx_mmap_resp
 *   struct macrdna_mmap_extent[nextents]
 */
struct macrdna_lx_mmap_resp {
	uint64_t handle;    /* rt_lx_map_info.type */
	uint64_t length;
	uint32_t backing;
	uint32_t cache;
	uint32_t reserved;  /* 0 (was nslab_fds in Wire v1) */
	uint32_t nextents;
};

struct macrdna_lx_mmap_commit_req {
	uint64_t handle;
	uint64_t client_va;
};

struct macrdna_lx_munmap_req {
	uint64_t handle;
};

struct macrdna_lx_bar_rw_req {
	uint32_t bar;
	uint32_t width;    /* 1, 2, 4, or 8 */
	uint32_t is_write; /* 0 = read, 1 = write */
	uint32_t reserved;
	uint64_t offset;
	uint64_t value;
};

struct macrdna_lx_bar_rw_resp {
	uint64_t value;
};

/*
 * LX_KFD_TOPOLOGY reply payload layout:
 *   struct macrdna_lx_kfd_topology_resp
 *   repeated nfiles times:
 *     struct macrdna_sysfs_entry_hdr
 *     char path[path_len]   (relative to sysfs root, NUL-free)
 *     char data[data_len]   (UTF-8/ASCII attribute file contents)
 */
struct macrdna_lx_kfd_topology_resp {
	uint32_t nfiles;
	uint32_t gpu_id;
};

struct macrdna_sysfs_entry_hdr {
	uint16_t path_len;
	uint16_t data_len;
};

/* ------------------------------------------------------------------------- */
/* Daemon telemetry payload (MACRDNA_OP_TELEMETRY)                            */
/* ------------------------------------------------------------------------- */

#define MACRDNA_SENSOR_TEMP_VALID   (1u << 0)
#define MACRDNA_SENSOR_LOAD_VALID   (1u << 1)
#define MACRDNA_SENSOR_POWER_VALID  (1u << 2)
#define MACRDNA_SENSOR_SCLK_VALID   (1u << 3)
#define MACRDNA_SENSOR_MCLK_VALID   (1u << 4)
#define MACRDNA_SENSOR_VDDGFX_VALID (1u << 5)
#define MACRDNA_SENSOR_MEM_VALID    (1u << 6)
#define MACRDNA_SENSOR_POWER_CAP_VALID (1u << 7)
#define MACRDNA_SENSOR_FAN_VALID       (1u << 8)
#define MACRDNA_SENSOR_DISPLAY_ENABLED (1u << 9)

struct macrdna_telemetry_resp {
	uint16_t vendor_id;
	uint16_t device_id;
	uint8_t  revision_id;
	uint8_t  reserved0[3];
	uint32_t sensor_valid_mask;
	uint32_t active_clients;     /* connected GPU clients (excluding self) */
	uint64_t uptime_ms;
	int32_t  gpu_temp_mc;        /* millidegrees Celsius (e.g. 42000 = 42.0 C) */
	uint32_t gpu_load_pct;       /* 0..100 */
	uint32_t gpu_power_w;        /* Watts (average or input power) */
	uint32_t gfx_sclk_mhz;
	uint32_t gfx_mclk_mhz;
	uint32_t vddgfx_mv;
	uint64_t vram_total_bytes;
	uint64_t vram_usable_bytes;
	uint64_t vram_used_bytes;
	uint64_t vis_vram_total_bytes;
	uint64_t vis_vram_used_bytes;
	uint64_t gtt_total_bytes;
	uint64_t gtt_used_bytes;
	uint64_t dart_pool_bytes;
	uint64_t dart_used_bytes;
	uint64_t dart_peak_bytes;
	uint64_t dart_alloc_count;
	uint64_t dart_free_count;
	uint64_t irq_handled_count;
	char     product_name[64];
	char     client_names[128];  /* comma-separated active client comms */
	uint16_t power_cap_w;         /* active sustained PPT limit (W) */
	uint16_t power_cap_default_w; /* stock VBIOS sustained PPT limit (W) */
	uint16_t fan_rpm;             /* current fan speed (RPM) */
	uint8_t  fan_pwm_pct;         /* current fan PWM duty (0..100%) */
	uint8_t  reserved_tail_pad;
	uint32_t gfx_target_version;  /* KFD gfx_target_version (e.g. 120001 -> gfx1201) */
	uint32_t reserved_tail0;
	uint64_t reserved_tail[2];
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_telemetry_resp) == 376,
		     "macrdna_telemetry_resp size must be 376 bytes");

/* ------------------------------------------------------------------------- */
/* Daemon power & acoustic management payloads (MACRDNA_OP_POWER_GET / SET)   */
/* ------------------------------------------------------------------------- */

#define MACRDNA_POWER_MAX_FAN_CURVE_POINTS 5u

/* Hardware capability bits (macrdna_power_state_resp.caps_mask) */
#define MACRDNA_POWER_CAP_POWER_LIMIT      (1u << 0)
#define MACRDNA_POWER_CAP_POWER_NOW        (1u << 1)
#define MACRDNA_POWER_CAP_FAN_RPM          (1u << 2)
#define MACRDNA_POWER_CAP_FAN_PWM          (1u << 3)
#define MACRDNA_POWER_CAP_OVERDRIVE        (1u << 4)
#define MACRDNA_POWER_CAP_ACOUSTIC_LIMIT   (1u << 5)
#define MACRDNA_POWER_CAP_ACOUSTIC_TARGET  (1u << 6)
#define MACRDNA_POWER_CAP_FAN_TARGET_TEMP  (1u << 7)
#define MACRDNA_POWER_CAP_FAN_MIN_PWM      (1u << 8)
#define MACRDNA_POWER_CAP_ZERO_RPM         (1u << 9)
#define MACRDNA_POWER_CAP_FAN_CURVE        (1u << 10)

/* Controllable field bits (set_mask / reset_mask / persisted_mask) */
#define MACRDNA_POWER_FIELD_POWER_LIMIT     (1u << 0)
#define MACRDNA_POWER_FIELD_ACOUSTIC_LIMIT  (1u << 1)
#define MACRDNA_POWER_FIELD_ACOUSTIC_TARGET (1u << 2)
#define MACRDNA_POWER_FIELD_FAN_TARGET_TEMP (1u << 3)
#define MACRDNA_POWER_FIELD_FAN_MIN_PWM     (1u << 4)
#define MACRDNA_POWER_FIELD_ZERO_RPM        (1u << 5)
#define MACRDNA_POWER_FIELD_FAN_CURVE       (1u << 6)
#define MACRDNA_POWER_FIELD_ALL_FAN         (MACRDNA_POWER_FIELD_ACOUSTIC_LIMIT | \
					    MACRDNA_POWER_FIELD_ACOUSTIC_TARGET | \
					    MACRDNA_POWER_FIELD_FAN_TARGET_TEMP | \
					    MACRDNA_POWER_FIELD_FAN_MIN_PWM | \
					    MACRDNA_POWER_FIELD_ZERO_RPM | \
					    MACRDNA_POWER_FIELD_FAN_CURVE)
#define MACRDNA_POWER_FIELD_ALL             (MACRDNA_POWER_FIELD_POWER_LIMIT | \
					    MACRDNA_POWER_FIELD_ALL_FAN)

/* Active configuration source bits (macrdna_power_state_resp.source_mask) */
#define MACRDNA_POWER_SRC_BOOT_DEFAULT      (1u << 0)
#define MACRDNA_POWER_SRC_SAVED_CONFIG      (1u << 1)
#define MACRDNA_POWER_SRC_CLI_OVERRIDE      (1u << 2)
#define MACRDNA_POWER_SRC_LIVE_RPC          (1u << 3)

/* POWER_SET request flags */
#define MACRDNA_POWER_SET_FLAG_PERSIST            (1u << 0)
#define MACRDNA_POWER_SET_FLAG_ALLOW_OVER_DEFAULT (1u << 1)

struct macrdna_power_range_u32 {
	uint32_t current;
	uint32_t min;
	uint32_t max;
};

struct macrdna_power_fan_curve_point {
	uint16_t temp_c;
	uint16_t pwm_pct;
};

struct macrdna_power_state_resp {
	uint32_t caps_mask;
	uint32_t source_mask;
	uint32_t persisted_mask;
	int32_t  persist_err;            /* 0 or -MACRDNA_LX_* if save failed */
	uint32_t power_now_w;
	uint32_t power_limit_current_w;
	uint32_t power_limit_default_w;
	uint32_t power_limit_min_w;
	uint32_t power_limit_max_w;
	uint32_t fan_rpm;
	uint32_t fan_pwm_pct;            /* 0..100 */
	uint32_t fan_pwm_raw;            /* 0..255 */
	struct macrdna_power_range_u32 acoustic_limit_rpm;
	struct macrdna_power_range_u32 acoustic_target_rpm;
	struct macrdna_power_range_u32 fan_target_temp_c;
	struct macrdna_power_range_u32 fan_min_pwm_pct;
	struct macrdna_power_range_u32 zero_rpm_enable;
	uint32_t fan_curve_count;        /* 0..5 */
	uint32_t fan_curve_temp_min;
	uint32_t fan_curve_temp_max;
	uint32_t fan_curve_pwm_min;
	uint32_t fan_curve_pwm_max;
	uint32_t reserved0;
	struct macrdna_power_fan_curve_point fan_curve[MACRDNA_POWER_MAX_FAN_CURVE_POINTS];
	char     config_path[256];       /* NUL-terminated active power.json path, or "" */
	uint64_t reserved_tail[4];
};

struct macrdna_power_set_req {
	uint32_t set_mask;
	uint32_t reset_mask;
	uint32_t flags;
	uint32_t power_limit_w;
	uint32_t acoustic_limit_rpm;
	uint32_t acoustic_target_rpm;
	uint32_t fan_target_temp_c;
	uint32_t fan_min_pwm_pct;
	uint32_t zero_rpm_enable;
	uint32_t fan_curve_count;
	struct macrdna_power_fan_curve_point fan_curve[MACRDNA_POWER_MAX_FAN_CURVE_POINTS];
	uint32_t reserved[5];
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_power_range_u32) == 12,
		     "macrdna_power_range_u32 must be 12 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_power_fan_curve_point) == 4,
		     "macrdna_power_fan_curve_point must be 4 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_power_state_resp) == 440,
		     "macrdna_power_state_resp must be 440 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_power_set_req) == 80,
		     "macrdna_power_set_req must be 80 bytes");

/* ------------------------------------------------------------------------- */
/* Path 2: Native Compute / HSA payloads                                     */
/* ------------------------------------------------------------------------- */

#define MACRDNA_HSA_DOMAIN_GTT           1u
#define MACRDNA_HSA_DOMAIN_VRAM          2u
#define MACRDNA_HSA_DOMAIN_VRAM_HOSTABLE 3u

struct macrdna_hsa_info_resp {
	uint64_t registry_id;
	uint32_t vendor_id;
	uint32_t device_id;
	uint32_t revision_id;
	uint32_t bdf;
	uint32_t domain;
	uint32_t gfx_major;
	uint32_t gfx_minor;
	uint32_t gfx_revision;
	uint32_t gfx_target_version;
	uint32_t compute_units;
	uint32_t shader_engines;
	uint32_t arrays_per_engine;
	uint32_t wavefront_size;
	uint32_t simd_per_cu;
	uint32_t max_waves_per_simd;
	uint32_t group_segment_bytes;
	uint32_t private_segment_bytes;
	uint32_t scratch_slots_per_cu;
	uint32_t queue_slots;
	uint32_t queue_min_packets;
	uint32_t queue_max_packets;
	uint32_t max_clock_mhz;
	uint32_t xnack;
	uint32_t sramecc;
	uint32_t xcc_count;
	uint32_t reserved0;
	uint64_t timestamp_frequency;
	uint64_t l1_bytes;
	uint64_t l2_bytes;
	uint64_t l3_bytes;
	uint64_t total_vram;
	uint64_t usable_vram;
	uint64_t visible_vram;
	uint64_t offered_window_bytes;
	uint64_t gpuvm_base;
	uint64_t gpuvm_limit;
	uint64_t max_copy_bytes;
	char     product_name[64];
	/* Encoded mlg_device_spec words (32 x uint64_t matching HSA tag 8) */
	uint32_t has_device_spec;
	uint32_t reserved1;
	uint64_t device_spec_words[32];
};

struct macrdna_hsa_set_window_req {
	uint64_t base;
	uint64_t size;
};

struct macrdna_hsa_mem_usage_resp {
	uint64_t total_bytes;
	uint64_t usable_bytes;
	uint64_t used_bytes;
	uint64_t free_bytes;
	uint64_t gtt_pool_bytes;
	uint64_t gtt_used_bytes;
};

struct macrdna_hsa_bo_alloc_req {
	uint64_t size;
	uint64_t alignment;
	uint32_t domain;   /* MACRDNA_HSA_DOMAIN_GTT, _VRAM, or _VRAM_HOSTABLE */
	uint32_t reserved;
};

/*
 * Wire v2 HSA_BO_ALLOC op-specific reply payload (after uniform Slab Bundle strip):
 *   struct macrdna_hsa_bo_alloc_resp
 *   struct macrdna_mmap_extent[nextents]  (GTT only)
 */
struct macrdna_hsa_bo_alloc_resp {
	uint64_t handle;
	uint64_t gpu_va;
	uint64_t size;
	uint32_t reserved; /* 0 (was nslab_fds in Wire v1) */
	uint32_t nextents;
};

struct macrdna_hsa_bo_free_req {
	uint64_t handle;
};

struct macrdna_hsa_bo_read_req {
	uint64_t handle;
	uint64_t offset;
	uint64_t size;
};

/* Followed immediately by `size` payload bytes */
struct macrdna_hsa_bo_write_req {
	uint64_t handle;
	uint64_t offset;
	uint64_t size;
};

struct macrdna_hsa_bo_copy_req {
	uint64_t src_handle;
	uint64_t src_offset;
	uint64_t dst_handle;
	uint64_t dst_offset;
	uint64_t size;
};

struct macrdna_hsa_code_sync_req {
	uint32_t timeout_us;
	uint32_t reserved;
};

struct macrdna_hsa_queue_create_req {
	uint64_t ring_handle;
	uint64_t metadata_handle;
	uint32_t packets;
	uint32_t reserved;
};

struct macrdna_hsa_queue_create_resp {
	uint64_t queue_handle;
};

struct macrdna_hsa_queue_kick_req {
	uint64_t queue_handle;
	uint64_t packet_index;
};

struct macrdna_hsa_queue_service_req {
	uint64_t queue_handle;
};

struct macrdna_hsa_queue_service_resp {
	uint64_t inactive_value;
	uint32_t fault_flags;
	uint32_t reserved;
	uint64_t fault_va;
};

struct macrdna_hsa_queue_destroy_req {
	uint64_t queue_handle;
};

struct macrdna_hsa_event_create_resp {
	uint32_t id;
	uint32_t trigger;
	uint64_t mailbox_va;
};

struct macrdna_hsa_event_id_req {
	uint32_t id;
	uint32_t reserved;
};

struct macrdna_hsa_event_wait_req {
	uint32_t count;
	uint32_t all;
	uint32_t timeout_ms;
	uint32_t reserved;
	uint32_t ids[64];
};

struct macrdna_hsa_event_wait_resp {
	uint32_t result; /* 0 = complete, 1 = timeout, 2 = fail */
	uint32_t reserved;
};

struct macrdna_hsa_fault_resp {
	uint32_t faulted;
	uint32_t reason_flags;
	uint64_t fault_va;
};

struct macrdna_hsa_bar_enable_resp {
	uint32_t bar;
	uint32_t mem_flush;
	uint32_t reg_flush;
	uint32_t reserved;
	uint64_t bar_offset;
	uint64_t bytes;
	uint64_t visible_vram;
};

struct macrdna_hsa_bo_map_cpu_req {
	uint64_t handle;
};

/* Followed immediately by struct macrdna_mmap_extent[nextents] */
struct macrdna_hsa_bo_map_cpu_resp {
	uint32_t nextents;
	uint32_t reserved;
};

/* ------------------------------------------------------------------------- */
/* Display & scanout payloads (MACRDNA_OP_LX_SCANOUT / DISPLAY_CTRL)         */
/* ------------------------------------------------------------------------- */

#define MACRDNA_SCANOUT_NAME_BYTES         32u
#define MACRDNA_DISPLAY_CONNECTORS_MAX     8u
#define MACRDNA_DISPLAY_MODES_MAX          56u
#define MACRDNA_DISPLAY_MONITOR_NAME_BYTES 14u

#define MACRDNA_DISPLAY_MODE_PREFERRED     (1u << 0)
#define MACRDNA_DISPLAY_MODE_INTERLACE     (1u << 1)

enum macrdna_display_subop {
	MACRDNA_DISP_STATUS       = 1,
	MACRDNA_DISP_PROBE        = 2,
	MACRDNA_DISP_MODES        = 3,
	MACRDNA_DISP_MONITOR      = 4,
	MACRDNA_DISP_OUTPUT_ON    = 5,
	MACRDNA_DISP_OUTPUT_OFF   = 6,
	MACRDNA_DISP_SHOW_PATTERN = 7,
	MACRDNA_DISP_STATS        = 8,
};

/* Exact wire mirror of struct mlg_lx_scanout (104 bytes) */
struct macrdna_lx_scanout_req {
	uint32_t version;
	uint32_t op;
	int32_t  fd;
	uint32_t layer;
	uint32_t fb_id;
	uint32_t syncobj;
	uint32_t src_x, src_y, src_w, src_h;
	int32_t  dst_x, dst_y;
	uint32_t dst_w, dst_h;
	char     connector[MACRDNA_SCANOUT_NAME_BYTES];
	uint64_t reserved[2];
};

/* Exact wire mirror of struct mlg_lx_scanout_state (120 bytes) */
struct macrdna_lx_scanout_state {
	uint32_t version;
	int32_t  error;
	uint32_t output;
	uint32_t attached;
	uint32_t connector_id, crtc_id, primary_plane_id, overlay_plane_id;
	uint32_t width, height, refresh_mhz;
	uint32_t layer;
	uint64_t presents;
	uint64_t flips;
	uint64_t desktop_held;
	char     connector[MACRDNA_SCANOUT_NAME_BYTES];
	uint64_t reserved[2];
};

struct macrdna_lx_scanout_resp {
	int64_t                         driver_result;
	struct macrdna_lx_scanout_state state;
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_lx_scanout_req) == 104,
		     "macrdna_lx_scanout_req must be 104 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_lx_scanout_state) == 120,
		     "macrdna_lx_scanout_state must be 120 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_lx_scanout_resp) == 128,
		     "macrdna_lx_scanout_resp must be 128 bytes");

struct macrdna_display_ctrl_req {
	uint32_t subop;        /* enum macrdna_display_subop */
	uint32_t width;        /* OUTPUT_ON: 0 = connector preferred mode */
	uint32_t height;       /* OUTPUT_ON: 0 = connector preferred mode */
	uint32_t refresh_mhz;  /* OUTPUT_ON: 0 = connector preferred refresh */
	uint32_t pattern;      /* SHOW_PATTERN: 0=bars, 1=white, 2=gradient */
	uint32_t reserved0;
	char     connector[MACRDNA_SCANOUT_NAME_BYTES]; /* "" or "auto" for auto */
	uint64_t reserved1;
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_ctrl_req) == 64,
		     "macrdna_display_ctrl_req must be 64 bytes");

struct macrdna_display_connector_wire {
	char     name[MACRDNA_SCANOUT_NAME_BYTES];
	uint32_t id;
	uint32_t status; /* 1=connected, 2=disconnected, 3=unknown */
	uint32_t modes;
	uint32_t edid_bytes;
	uint32_t preferred_width;
	uint32_t preferred_height;
	uint32_t preferred_refresh;
	uint32_t lit;
	uint32_t lit_width;
	uint32_t lit_height;
	uint32_t lit_refresh;
	uint32_t crtc;
};

struct macrdna_display_report_wire {
	uint32_t version;
	uint32_t connectors;
	uint32_t showing;
	uint32_t pattern;
	uint32_t fb_width;
	uint32_t fb_height;
	uint32_t fb_pitch;
	uint32_t crtcs;
	uint64_t fb_gpu_addr;
	uint64_t fill_ns;
	uint64_t commit_ns;
	int32_t  probe_status;
	int32_t  commit_status;
	int32_t  restore_status;
	uint32_t hotplug_epoch;
	struct macrdna_display_connector_wire connector[MACRDNA_DISPLAY_CONNECTORS_MAX];
};

struct macrdna_display_mode_wire {
	uint16_t width;
	uint16_t height;
	uint32_t refresh_mhz;
	uint32_t clock_khz;
	uint32_t flags; /* MACRDNA_DISPLAY_MODE_* */
};

struct macrdna_display_modes_wire {
	uint32_t version;
	uint32_t status;
	uint32_t count;
	uint32_t total;
	uint32_t width_mm;
	uint32_t height_mm;
	struct macrdna_display_mode_wire mode[MACRDNA_DISPLAY_MODES_MAX];
};

struct macrdna_display_monitor_wire {
	uint32_t status;
	uint32_t width_mm;
	uint32_t height_mm;
	char     name[MACRDNA_DISPLAY_MONITOR_NAME_BYTES];
	char     pad[6];
};

struct macrdna_display_stats_wire {
	uint32_t version;
	uint32_t engines;
	uint64_t frames_received;
	uint64_t frames_flipped;
	uint64_t frames_replaced;
	uint64_t copy_jobs;
	uint64_t bytes;
	uint64_t copy_submit_ns;
	uint64_t copy_gpu_ns;
	uint64_t latency_ns;
	uint64_t latency_max_ns;
	uint64_t last_bytes;
	uint64_t last_copy_gpu_ns;
	uint64_t last_latency_ns;
	int32_t  error;
	uint32_t full_frames;
	uint64_t aperture_ops;
	uint64_t vram_bytes;
	uint64_t moved_rows;
	uint64_t moves_dropped;
};

struct macrdna_display_ctrl_resp {
	uint32_t subop;
	uint32_t reserved;
	union {
		struct macrdna_display_report_wire  report;
		struct macrdna_display_modes_wire   modes;
		struct macrdna_display_monitor_wire monitor;
		struct macrdna_display_stats_wire   stats;
	} u;
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_connector_wire) == 80,
		     "macrdna_display_connector_wire must be 80 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_mode_wire) == 16,
		     "macrdna_display_mode_wire must be 16 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_monitor_wire) == 32,
		     "macrdna_display_monitor_wire must be 32 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_stats_wire) == 144,
		     "macrdna_display_stats_wire must be 144 bytes");

#define MACRDNA_DISPLAY_MAX_RECTS 64u
#define MACRDNA_DISPLAY_MAX_MOVES 32u

struct macrdna_display_surface_alloc_req {
	uint32_t width;
	uint32_t height;
	uint32_t stride;   /* 0 = auto 256-byte aligned (width * 4) */
	uint32_t reserved;
};

/* Followed immediately by struct macrdna_mmap_extent[nextents] (plus Slab Bundle FD) */
struct macrdna_display_surface_alloc_resp {
	uint32_t surface_id;
	uint32_t stride;
	uint64_t size;
	uint32_t nextents;
	uint32_t reserved;
};

struct macrdna_display_surface_free_req {
	uint32_t surface_id;
	uint32_t reserved;
};

struct macrdna_display_rect_wire {
	uint32_t x, y, width, height;
};

struct macrdna_display_move_wire {
	uint32_t x, y, width, height;
	uint32_t src_y;
	uint32_t reserved;
};

/* Followed by rect[rect_count] then move[move_count] */
struct macrdna_display_present_req {
	uint32_t surface_id;
	uint32_t rect_count;
	uint32_t move_count;
	uint32_t reserved;
	uint64_t capture_ns;
};

MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_surface_alloc_req) == 16,
		     "macrdna_display_surface_alloc_req must be 16 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_surface_alloc_resp) == 24,
		     "macrdna_display_surface_alloc_resp must be 24 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_surface_free_req) == 8,
		     "macrdna_display_surface_free_req must be 8 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_rect_wire) == 16,
		     "macrdna_display_rect_wire must be 16 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_move_wire) == 24,
		     "macrdna_display_move_wire must be 24 bytes");
MACRDNA_STATIC_ASSERT(sizeof(struct macrdna_display_present_req) == 24,
		     "macrdna_display_present_req must be 24 bytes");

/* ------------------------------------------------------------------------- */
/* macrdna Wire Module Interface: Codec & Inline-16 Extent Coalescer (5)      */
/* ------------------------------------------------------------------------- */

enum macrdna_errno_dir {
	MACRDNA_ERRNO_HOST_TO_WIRE = 0, /* Darwin host errno -> Linux wire errno (sign-preserving) */
	MACRDNA_ERRNO_WIRE_TO_HOST = 1, /* Linux wire errno -> Darwin host errno (sign-preserving) */
};

/* Adapter decoupling macrdna Wire from DART Slab Pool / tinygpu_bridge */
struct macrdna_slab_ops {
	void *ctx;
	int (*va_to_slab)(void *ctx, const void *va,
			  uint32_t *slab_id_out, uint64_t *slab_off_out,
			  uint64_t *slab_rem_out);
	int (*slab_fd)(void *ctx, uint32_t slab_id, size_t *slab_size_out);
};

#define MACRDNA_EXTENTS_INLINE_CAP 16u

/* Stack-allocatable extent coalescer: zero heap alloc for <= 16 coalesced extents. */
struct macrdna_extents {
	struct macrdna_mmap_extent    *items;
	uint32_t                      count;
	uint32_t                      slab_mask;
	int32_t                       err; /* sticky first negative Linux wire errno */
	/* Private fields owned by macrdna Wire implementation */
	uint32_t                      cap_;
	const struct macrdna_slab_ops *slab_ops_;
	struct macrdna_mmap_extent     inline_buf_[MACRDNA_EXTENTS_INLINE_CAP];
};

/* 1. Bidirectional sign-preserving Darwin <-> Linux errno translation (INT32_MIN-safe). */
int32_t macrdna_wire_errno(int32_t err, enum macrdna_errno_dir dir);

/* 2. Thread-safe, INT32_MIN-safe formatter for Linux wire status (0, <0, or >0). */
const char *macrdna_wire_strerror(int32_t wire_status, char *buf, size_t bufsz);

/* 3-5. Extent coalescer lifecycle & range push (coalesces before capacity check). */
void    macrdna_extents_init(struct macrdna_extents *ext, const struct macrdna_slab_ops *slab_ops);
int32_t macrdna_extents_add(struct macrdna_extents *ext, uint32_t backing, uint32_t bar,
			   uint64_t addr_or_off, uint64_t bytes);
void    macrdna_extents_destroy(struct macrdna_extents *ext);

/* ------------------------------------------------------------------------- */
/* macrdna Wire Module Interface: Daemon Peer Seam (3)                        */
/* ------------------------------------------------------------------------- */

struct macrdna_peer; /* opaque per-connection daemon handle */

struct macrdna_peer_callbacks {
	/* Optional; called on serving thread after peer init and before first recv. */
	void (*on_open)(struct macrdna_peer *peer, void *user_ctx);

	/* Required; called per validated request frame. payload is owned by macrdna Wire
	 * and valid only for the duration of on_request (NULL if hdr->payload_len == 0). */
	void (*on_request)(struct macrdna_peer *peer,
			   const struct macrdna_msg_hdr *hdr,
			   const uint8_t *payload,
			   void *user_ctx);

	/* Optional; called after peer is marked closed + shutdown(fd, SHUT_RDWR), BEFORE
	 * closing fd or destroying write_lock. Safe window to join async workers. */
	void (*on_disconnect)(struct macrdna_peer *peer, int32_t reason, void *user_ctx);
};

struct macrdna_reply_spec {
	uint16_t    op;
	uint32_t    req_id;
	uint32_t    flags;     /* extra flags; MACRDNA_FLAG_HAS_SLAB_FDS managed internally */
	int32_t     status;    /* 0 or negated Linux wire errno (-MACRDNA_LX_*) */
	const void *part0;     /* optional fixed op response struct */
	uint32_t    part0_len;
	const void *part1;     /* optional variable tail (extents[], ioctl reply, BO bytes) */
	uint32_t    part1_len;
	uint32_t    slab_mask; /* bitmask of CPU slab IDs referenced by this reply (0 if none) */
};

/* 6. Own accepted/socketpair fd, run framed recv loop with reusable scratch buffer,
 *    enforce two-phase teardown via on_disconnect, then close fd and release peer. */
int32_t macrdna_peer_serve(int fd,
			  const struct macrdna_slab_ops *slab_ops,
			  const struct macrdna_peer_callbacks *cb,
			  void *user_ctx);

/* 7. Thread-safe serialized scatter-gather reply with lazy sent_slabs_mask diffing,
 *    Wire v2 Slab Bundle prefixing, and SCM_RIGHTS delivery. Zero bytes written on
 *    pre-send slab/bounds error. */
int32_t macrdna_peer_reply(struct macrdna_peer *peer, const struct macrdna_reply_spec *spec);

/* 7b. Convenience wrapper around macrdna_peer_reply() for single-part replies without slabs. */
int32_t macrdna_peer_reply_simple(struct macrdna_peer *peer, uint16_t op,
				 uint32_t req_id, int32_t status,
				 const void *payload, uint32_t payload_len);

/* 8. Thread-safe, idempotent cancellation (marks closed + shutdown(fd, SHUT_RDWR)). */
void macrdna_peer_shutdown(struct macrdna_peer *peer);

/* ------------------------------------------------------------------------- */
/* macrdna Wire Module Interface: Client Seam (7)                             */
/* ------------------------------------------------------------------------- */

struct macrdna_client; /* opaque client session handle */

#define MACRDNA_CLIENT_SYNC_ONLY (1u << 0) /* no reader thread; single-threaded sync I/O */
#define MACRDNA_CLIENT_ADOPT_FD  (1u << 1) /* adopt opts->adopted_fd instead of dialing */

struct macrdna_client_opts {
	const char *sock_path;      /* NULL/empty -> $MACRDNA_SOCKET or MACRDNA_DEFAULT_SOCK_PATH */
	int         adopted_fd;     /* used only when flags & MACRDNA_CLIENT_ADOPT_FD */
	uint32_t    flags;          /* MACRDNA_CLIENT_* bitmask */
	uint32_t    timeout_ms;     /* > 0: SO_RCVTIMEO/SO_SNDTIMEO (sync) or per-call wait/SO_SNDTIMEO (async); both return -MACRDNA_LX_ETIMEDOUT */
	uint32_t    sock_buf_bytes; /* 0: 4 MiB (async) or OS default (sync) */
};

struct macrdna_rpc_req {
	uint16_t    op;
	uint32_t    flags;     /* 0, MACRDNA_FLAG_ASYNC, or MACRDNA_FLAG_NOREPLY */
	const void *part0;     /* optional request head */
	uint32_t    part0_len;
	const void *part1;     /* optional request tail (ioctl frame, BO write data) */
	uint32_t    part1_len;
};

struct macrdna_rpc_reply {
	int32_t  status;      /* OUT: daemon hdr.status (0 or -MACRDNA_LX_*) */
	uint32_t flags;       /* OUT: reply hdr.flags */
	uint32_t payload_len; /* OUT: op-specific payload bytes (Slab Bundle stripped) */
	uint8_t *part0;       /* IN/OUT: caller buffer if part0_cap > 0; else malloc'd (caller free()) */
	uint32_t part0_cap;   /* IN: caller head capacity (0 => heap alloc mode) */
	uint8_t *part1;       /* IN: optional caller tail buffer (used when part0_cap > 0) */
	uint32_t part1_cap;   /* IN: caller tail capacity */
};

#define MACRDNA_MAP_ROLLBACK_UNMAP        0u        /* munmap mapped prefix on partial failure */
#define MACRDNA_MAP_ROLLBACK_RESTORE_NONE (1u << 0) /* restore PROT_NONE over fixed_target on failure */

struct macrdna_map_req {
	void                            *fixed_target; /* NULL = reserve a 16 KiB-aligned VA; non-NULL = MAP_FIXED */
	uint64_t                         length;       /* total byte length (> 0) */
	int                              prot;         /* host POSIX PROT_READ | PROT_WRITE */
	uint32_t                         flags;        /* MACRDNA_MAP_ROLLBACK_* */
	const struct macrdna_mmap_extent *extents;      /* array of MACRDNA_RANGE_CPU extents */
	uint32_t                         nextents;     /* 1..MACRDNA_MAX_MMAP_EXTENTS */
};

/* 9. Connect (or adopt connected fd when MACRDNA_CLIENT_ADOPT_FD is set).
 *    opts == NULL uses defaults (multiplexed async connection to MACRDNA_SOCKET). */
int32_t macrdna_client_open(const struct macrdna_client_opts *opts, struct macrdna_client **out);

/* 10. Full scatter-gather / 2-part-reply / NOREPLY / heap-alloc RPC entry point.
 *     Returns 0 when a valid wire reply arrived (inspect rep->status) or on NOREPLY send;
 *     returns negative Linux wire errno on transport/protocol/buffer-overflow failure. */
int32_t macrdna_client_call_ex(struct macrdna_client *cli,
			      const struct macrdna_rpc_req *req,
			      struct macrdna_rpc_reply *rep);

/* 11. 90% fixed-struct synchronous RPC helper (flags = 0).
 *     Returns 0 on success, or negative Linux wire errno on transport or daemon error. */
int32_t macrdna_client_call(struct macrdna_client *cli, uint16_t op,
			   const void *req, uint32_t req_len,
			   void *resp, uint32_t resp_len);

/* 11b. Zero-malloc BAR MMIO read/write helper over MACRDNA_OP_LX_BAR_RW.
 *      Writes use MACRDNA_FLAG_NOREPLY; returns 0 on success or -1 on failure. */
int     macrdna_client_bar_rw(struct macrdna_client *cli, uint32_t bar,
			     uint64_t offset, uint32_t width,
			     bool is_write, uint64_t *val);

/* 12. One-shot sync RPC (connect -> call -> close) with timeout, no reader thread. */
int32_t macrdna_rpc_once(const char *sock_path, uint32_t timeout_ms, uint16_t op,
			const void *req, uint32_t req_len,
			void *resp, uint32_t resp_len);

/* 13. Pre-validated contiguous CPU slab extent stitching via MAP_SHARED | MAP_FIXED.
 *     An unplaced mapping (fixed_target == NULL) starts on a 16 KiB boundary on every host, also
 *     for an x86_64 process under Rosetta 2 whose own mmap() only aligns to its 4 KiB pages;
 *     release it with munmap(*va_out, length). A placed mapping lands where fixed_target says. */
int32_t macrdna_client_map(struct macrdna_client *cli,
			  const struct macrdna_map_req *req,
			  void **va_out);

/* 13b. Reserve address space for an unplaced mapping: PROT_NONE, length bytes (rounded up to the
 *      host page, as mmap() does) starting on a 16 KiB boundary, with nothing else left mapped
 *      around it. Release it with munmap(*base_out, length).
 *      Returns 0 with *base_out set, -MACRDNA_LX_EINVAL for a zero length or a NULL base_out,
 *      -MACRDNA_LX_ENOMEM when length plus one 16 KiB page overflows size_t, or the negative
 *      Linux wire errno of the failed mmap(). */
int32_t macrdna_client_reserve_va(size_t length, void **base_out);

/* 14. True once the client transport has disconnected or hit a fatal framing error. */
bool macrdna_client_is_gone(const struct macrdna_client *cli);

/* 15. Mark closing, wake waiters with -MACRDNA_LX_ENODEV, shut down socket, join reader thread,
 *     wait for active callers to drain, close cached slab fds, and free client. Safe with NULL. */
void macrdna_client_close(struct macrdna_client *cli);

/* 16. Bind and listen on an AF_UNIX SOCK_STREAM socket with mode 0600 created under a
 *     mutex-serialized temporary process-wide umask(0077) (refuses to unlink existing non-socket
 *     paths or sockets owned by another UID). Returns fd >= 0 or -1 with errno. */
int macrdna_wire_listen_unix(const char *sock_path, int backlog);

/* 17. Format KFD gfx_target_version (e.g. 120001 -> "gfx1201", 110000 -> "gfx1100"). */
int macrdna_format_gfx_target(uint32_t gfx_target_version, char *buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_WIRE_H */
