/*
 * macrdna: test_tinygpu_bridge_select.c
 *
 * Offline unit tests for AMD-safe TinyGPU device selection before CMD_RESET.
 */
#include "tinygpu_select.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond, fmt, ...)                                                        \
	do {                                                                         \
		if (!(cond)) {                                                       \
			fprintf(stderr, "FAIL %s:%d: " fmt "\n", __FILE__, __LINE__, \
				##__VA_ARGS__);                                      \
			g_failures++;                                                \
		}                                                                    \
	} while (0)

struct mock_pci_dev {
	uint16_t vendor_id;
	uint16_t device_id;
	uint32_t class_code;
	uint8_t  revision_id;
};

struct mock_server_cfg {
	int                  fd;
	bool                 supports_probe;
	const char          *startup_error;
	size_t               ndevs;
	struct mock_pci_dev  devs[8];
	atomic_int           reset_calls;
	atomic_int           cfg_write_calls;
	atomic_int           map_bar_calls;
};

static int send_exact(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	for (size_t off = 0; off < len; ) {
		ssize_t n = send(fd, p + off, len - off, 0);
		if (n <= 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static int recv_exact(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	for (size_t off = 0; off < len; ) {
		ssize_t n = recv(fd, p + off, len - off, 0);
		if (n <= 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static void *mock_server_thread(void *arg)
{
	struct mock_server_cfg *cfg = (struct mock_server_cfg *)arg;
	tgpu_req_t req;
	while (recv_exact(cfg->fd, &req, sizeof(req)) == 0) {
		tgpu_resp_t resp = {0};
		if (cfg->startup_error) {
			size_t n = strlen(cfg->startup_error);
			resp.status = 1;
			resp.resp0 = n;
			send_exact(cfg->fd, &resp, sizeof(resp));
			send_exact(cfg->fd, cfg->startup_error, n);
			break;
		}
		switch (req.cmd) {
		case CMD_PROBE:
			if (cfg->supports_probe) {
				resp.status = 0;
				resp.resp0 = cfg->ndevs;
			} else {
				resp.status = 1;
				resp.resp0 = 0;
			}
			break;
		case CMD_CFG_READ:
			if (req.dev_id >= cfg->ndevs) {
				resp.status = 1;
			} else if (req.arg0 == 0x00 && req.arg1 == 4) {
				const struct mock_pci_dev *d = &cfg->devs[req.dev_id];
				resp.status = 0;
				resp.resp0 = ((uint32_t)d->device_id << 16) | d->vendor_id;
			} else if (req.arg0 == 0x08 && req.arg1 == 4) {
				const struct mock_pci_dev *d = &cfg->devs[req.dev_id];
				resp.status = 0;
				resp.resp0 = (d->class_code << 8) | d->revision_id;
			} else {
				resp.status = 1;
			}
			break;
		case CMD_RESET:
			atomic_fetch_add(&cfg->reset_calls, 1);
			resp.status = 0;
			break;
		case CMD_CFG_WRITE:
			atomic_fetch_add(&cfg->cfg_write_calls, 1);
			resp.status = 0;
			break;
		case CMD_MAP_BAR:
			atomic_fetch_add(&cfg->map_bar_calls, 1);
			resp.status = 0;
			break;
		default:
			resp.status = 1;
			break;
		}
		if (send_exact(cfg->fd, &resp, sizeof(resp)) != 0)
			break;
	}
	return NULL;
}

static int run_select(struct mock_server_cfg *srv,
		      const struct macrdna_device_selector *sel,
		      struct macrdna_tinygpu_selected *out)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return -errno;
	srv->fd = sv[1];
	atomic_store(&srv->reset_calls, 0);
	atomic_store(&srv->cfg_write_calls, 0);
	atomic_store(&srv->map_bar_calls, 0);

	pthread_t thr;
	pthread_create(&thr, NULL, mock_server_thread, srv);
	int rc = macrdna_tinygpu_select_amd(sv[0], sel, out);
	shutdown(sv[0], SHUT_RDWR);
	close(sv[0]);
	pthread_join(thr, NULL);
	close(sv[1]);

	CHECK(atomic_load(&srv->reset_calls) == 0, "selection must never call CMD_RESET");
	CHECK(atomic_load(&srv->cfg_write_calls) == 0, "selection must never call CMD_CFG_WRITE");
	CHECK(atomic_load(&srv->map_bar_calls) == 0, "selection must never call CMD_MAP_BAR");
	return rc;
}

static void test_selector_parsing(void)
{
	struct macrdna_device_selector sel;
	CHECK(macrdna_parse_device_selector(NULL, &sel) == 0 && sel.kind == MACRDNA_DEV_MATCH_AUTO,
	      "NULL -> auto");
	CHECK(macrdna_parse_device_selector("", &sel) == 0 && sel.kind == MACRDNA_DEV_MATCH_AUTO,
	      "empty -> auto");
	CHECK(macrdna_parse_device_selector("auto", &sel) == 0 && sel.kind == MACRDNA_DEV_MATCH_AUTO,
	      "auto -> auto");
	CHECK(macrdna_parse_device_selector("index:1", &sel) == 0 &&
		  sel.kind == MACRDNA_DEV_MATCH_INDEX && sel.dev_index == 1u,
	      "index:1");
	CHECK(macrdna_parse_device_selector("pci:1002:7551", &sel) == 0 &&
		  sel.kind == MACRDNA_DEV_MATCH_PCI_ID && sel.device_id == 0x7551u,
	      "pci:1002:7551");
	CHECK(macrdna_parse_device_selector("pci:1002:744C", &sel) == 0 &&
		  sel.kind == MACRDNA_DEV_MATCH_PCI_ID && sel.device_id == 0x744Cu,
	      "uppercase hex accepted");

	/* Reject non-AMD, bare numbers, out-of-range indices, malformed strings */
	CHECK(macrdna_parse_device_selector("pci:10de:2204", &sel) == -EINVAL,
	      "non-AMD vendor rejected");
	CHECK(macrdna_parse_device_selector("pci:1002:0000", &sel) == -EINVAL,
	      "zero device_id rejected");
	CHECK(macrdna_parse_device_selector("7551", &sel) == -EINVAL,
	      "ambiguous bare hex rejected");
	CHECK(macrdna_parse_device_selector("0", &sel) == -EINVAL,
	      "ambiguous bare decimal rejected");
	CHECK(macrdna_parse_device_selector("index:-1", &sel) == -EINVAL,
	      "negative index rejected");
	CHECK(macrdna_parse_device_selector("index:16", &sel) == -EINVAL,
	      "out-of-range index rejected");
	CHECK(macrdna_parse_device_selector("index:1x", &sel) == -EINVAL,
	      "trailing junk rejected");
}

static void test_multi_dock_nvidia_and_amd(void)
{
	struct mock_server_cfg srv = {
		.supports_probe = true,
		.ndevs = 3,
		.devs = {
			{ .vendor_id = 0x10de, .device_id = 0x2204, .class_code = 0x030000, .revision_id = 0xa1 },
			{ .vendor_id = 0x1002, .device_id = 0xab40, .class_code = 0x040300, .revision_id = 0x00 },
			{ .vendor_id = 0x1002, .device_id = 0x7551, .class_code = 0x030000, .revision_id = 0xc0 },
		},
	};
	struct macrdna_tinygpu_selected out;
	struct macrdna_device_selector sel;

	/* auto skips RTX 3090 (0) and AMD HDMI audio (1), selects R9700 (2) */
	CHECK(macrdna_parse_device_selector("auto", &sel) == 0, "parse auto");
	CHECK(run_select(&srv, &sel, &out) == 0, "auto selects AMD GPU");
	CHECK(out.dev_id == 2u && out.vendor_id == 0x1002u && out.device_id == 0x7551u &&
		  out.multi_device_server && out.probed_count == 3u,
	      "expected dev_id=2 1002:7551, got dev_id=%u %04x:%04x",
	      out.dev_id, out.vendor_id, out.device_id);

	/* index:0 points to NVIDIA -> rejected without reset */
	CHECK(macrdna_parse_device_selector("index:0", &sel) == 0, "parse index:0");
	CHECK(run_select(&srv, &sel, &out) == -ENODEV, "index:0 NVIDIA rejected");

	/* index:1 points to AMD audio function -> rejected without reset */
	CHECK(macrdna_parse_device_selector("index:1", &sel) == 0, "parse index:1");
	CHECK(run_select(&srv, &sel, &out) == -ENODEV, "index:1 AMD audio rejected");

	/* pci:1002:7551 matches dev_id=2; pci:1002:744c returns -ENODEV */
	CHECK(macrdna_parse_device_selector("pci:1002:7551", &sel) == 0, "parse pci 7551");
	CHECK(run_select(&srv, &sel, &out) == 0 && out.dev_id == 2u, "pci match R9700");
	CHECK(macrdna_parse_device_selector("pci:1002:744c", &sel) == 0, "parse pci 744c");
	CHECK(run_select(&srv, &sel, &out) == -ENODEV, "absent AMD PCI ID rejected");
}

static void test_dual_amd_selection(void)
{
	struct mock_server_cfg srv = {
		.supports_probe = true,
		.ndevs = 2,
		.devs = {
			{ .vendor_id = 0x1002, .device_id = 0x744c, .class_code = 0x030000, .revision_id = 0xc8 },
			{ .vendor_id = 0x1002, .device_id = 0x7551, .class_code = 0x030000, .revision_id = 0xc0 },
		},
	};
	struct macrdna_tinygpu_selected out;
	struct macrdna_device_selector sel;

	CHECK(macrdna_parse_device_selector("pci:1002:7551", &sel) == 0, "parse pci R9700");
	CHECK(run_select(&srv, &sel, &out) == 0 && out.dev_id == 1u && out.device_id == 0x7551u,
	      "dual-AMD pci select picks second card");

	CHECK(macrdna_parse_device_selector("index:0", &sel) == 0, "parse index:0");
	CHECK(run_select(&srv, &sel, &out) == 0 && out.dev_id == 0u && out.device_id == 0x744cu,
	      "dual-AMD index:0 picks 7900 XTX");
}

static void test_stock_single_device_fallback(void)
{
	/* Stock TinyGPU.app server.c returns status=1, resp0=0 on CMD_PROBE */
	struct mock_server_cfg srv_amd = {
		.supports_probe = false,
		.ndevs = 1,
		.devs = {
			{ .vendor_id = 0x1002, .device_id = 0x7551, .class_code = 0x030000, .revision_id = 0xc0 },
		},
	};
	struct macrdna_tinygpu_selected out;
	CHECK(run_select(&srv_amd, NULL, &out) == 0 && out.dev_id == 0u &&
		  !out.multi_device_server && out.device_id == 0x7551u,
	      "stock single-device AMD fallback succeeds");

	struct mock_server_cfg srv_nv = {
		.supports_probe = false,
		.ndevs = 1,
		.devs = {
			{ .vendor_id = 0x10de, .device_id = 0x2204, .class_code = 0x030000, .revision_id = 0xa1 },
		},
	};
	CHECK(run_select(&srv_nv, NULL, &out) == -ENODEV,
	      "stock single-device NVIDIA rejected without CMD_RESET");

	struct mock_server_cfg srv_err = {
		.supports_probe = false,
		.startup_error = "Driver not available.",
	};
	CHECK(run_select(&srv_err, NULL, &out) == -ENODEV,
	      "driver-unavailable error message handled cleanly");
}

int main(void)
{
	test_selector_parsing();
	test_multi_dock_nvidia_and_amd();
	test_dual_amd_selection();
	test_stock_single_device_fallback();

	if (g_failures == 0) {
		printf("ALL TINYGPU BRIDGE SELECT TESTS PASSED (4/4 suites)\n");
		return 0;
	}
	fprintf(stderr, "TINYGPU BRIDGE SELECT TESTS FAILED (%d failures)\n", g_failures);
	return 1;
}
