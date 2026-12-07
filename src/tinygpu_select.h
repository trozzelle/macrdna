/*
 * macrdna: tinygpu_select.h
 *
 * AMD-safe PCI device selector and TinyGPU.app protocol probe.
 * Zero mac_linuxgpu dependencies; testable offline over AF_UNIX socketpair.
 */
#ifndef MACRDNA_TINYGPU_SELECT_H
#define MACRDNA_TINYGPU_SELECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_PCI_VENDOR_AMD      0x1002u
#define MACRDNA_TINYGPU_MAX_DEVICES 16u

/* TinyGPU.app server.c wire protocol */
enum tinygpu_cmd {
	CMD_PROBE         = 0,
	CMD_MAP_BAR       = 1,
	CMD_MAP_SYSMEM_FD = 2,
	CMD_CFG_READ      = 3,
	CMD_CFG_WRITE     = 4,
	CMD_RESET         = 5,
	CMD_MMIO_READ     = 6,
	CMD_MMIO_WRITE    = 7,
	CMD_MAP_SYSMEM    = 8,
	CMD_SYSMEM_READ   = 9,
	CMD_SYSMEM_WRITE  = 10,
	CMD_RESIZE_BAR    = 11,
};

typedef struct __attribute__((packed)) {
	uint8_t  cmd;
	uint32_t dev_id;
	uint32_t bar;
	uint64_t arg0;
	uint64_t arg1;
	uint64_t arg2;
} tgpu_req_t;

typedef struct __attribute__((packed)) {
	uint8_t  status;
	uint64_t resp0;
	uint64_t resp1;
} tgpu_resp_t;

enum macrdna_device_match_kind {
	MACRDNA_DEV_MATCH_AUTO   = 0,
	MACRDNA_DEV_MATCH_INDEX  = 1,
	MACRDNA_DEV_MATCH_PCI_ID = 2,
};

struct macrdna_device_selector {
	enum macrdna_device_match_kind kind;
	uint32_t dev_index;  /* valid when kind == MACRDNA_DEV_MATCH_INDEX */
	uint16_t device_id;  /* valid when kind == MACRDNA_DEV_MATCH_PCI_ID */
};

struct macrdna_tinygpu_selected {
	uint32_t dev_id;
	uint16_t vendor_id;
	uint16_t device_id;
	uint32_t class_code;
	uint8_t  revision_id;
	bool     multi_device_server;
	uint32_t probed_count;
};

/*
 * Parse "--device" / "$MACRDNA_DEVICE" syntax:
 *   NULL / "" / "auto" -> MACRDNA_DEV_MATCH_AUTO
 *   "index:<N>"        -> MACRDNA_DEV_MATCH_INDEX (0 <= N < MACRDNA_TINYGPU_MAX_DEVICES)
 *   "pci:1002:<XXXX>"  -> MACRDNA_DEV_MATCH_PCI_ID (4-hex AMD device ID)
 * Returns 0 on success or -EINVAL on malformed / non-AMD vendor input.
 */
int macrdna_parse_device_selector(const char *spec, struct macrdna_device_selector *out);

/*
 * Probe TinyGPU server on sock_fd (read-only: CMD_PROBE + CMD_CFG_READ only;
 * NEVER issues CMD_RESET) and select a matching AMD (0x1002) display/compute
 * GPU (PCI base class 0x03).
 *
 * Supports both multi-device TinyGPU servers (CMD_PROBE returns count >= 1)
 * and stock single-device TinyGPU.app (CMD_PROBE returns status=1, resp0=0 ->
 * falls back cleanly to read-only inspection of dev_id=0).
 *
 * Returns 0 on success, -ENODEV if no matching AMD GPU is attached, or -EIO
 * on socket transport failure.
 */
int macrdna_tinygpu_select_amd(int sock_fd,
			       const struct macrdna_device_selector *sel,
			       struct macrdna_tinygpu_selected *out);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_TINYGPU_SELECT_H */
