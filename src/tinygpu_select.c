/*
 * macrdna: tinygpu_select.c
 *
 * AMD-safe multi-device selector over TinyGPU.app's Unix socket protocol.
 */
#include "tinygpu_select.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int send_all_fd(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	for (size_t off = 0; off < len; ) {
		ssize_t n = send(fd, p + off, len - off, 0);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -EIO;
		}
		off += (size_t)n;
	}
	return 0;
}

static int recv_all_fd(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	for (size_t off = 0; off < len; ) {
		ssize_t n = recv(fd, p + off, len - off, 0);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -EIO;
		}
		off += (size_t)n;
	}
	return 0;
}

static int raw_rpc(int fd, const tgpu_req_t *req, tgpu_resp_t *resp)
{
	if (send_all_fd(fd, req, sizeof(*req)) != 0)
		return -EIO;
	if (recv_all_fd(fd, resp, sizeof(*resp)) != 0)
		return -EIO;
	return 0;
}

static int read_cfg32(int fd, uint32_t dev_id, uint64_t offset, uint32_t *out)
{
	tgpu_req_t req = {
		.cmd = CMD_CFG_READ,
		.dev_id = dev_id,
		.arg0 = offset,
		.arg1 = 4,
	};
	tgpu_resp_t resp = {0};
	int rc = raw_rpc(fd, &req, &resp);
	if (rc != 0)
		return rc;
	if (resp.status != 0)
		return -ENODEV;
	*out = (uint32_t)resp.resp0;
	return 0;
}

static bool parse_hex_u16(const char *s, size_t len, uint16_t *out)
{
	if (len != 4u)
		return false;
	uint32_t val = 0;
	for (size_t i = 0; i < 4u; i++) {
		unsigned char c = (unsigned char)s[i];
		uint32_t nib;
		if (c >= '0' && c <= '9')
			nib = (uint32_t)(c - '0');
		else if (c >= 'a' && c <= 'f')
			nib = 10u + (uint32_t)(c - 'a');
		else if (c >= 'A' && c <= 'F')
			nib = 10u + (uint32_t)(c - 'A');
		else
			return false;
		val = (val << 4) | nib;
	}
	*out = (uint16_t)val;
	return true;
}

int macrdna_parse_device_selector(const char *spec, struct macrdna_device_selector *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (!spec || spec[0] == '\0' || strcmp(spec, "auto") == 0) {
		out->kind = MACRDNA_DEV_MATCH_AUTO;
		return 0;
	}

	if (strncmp(spec, "index:", 6) == 0) {
		const char *p = spec + 6;
		if (!p[0] || !isdigit((unsigned char)p[0]))
			return -EINVAL;
		char *end = NULL;
		errno = 0;
		unsigned long idx = strtoul(p, &end, 10);
		if (errno != 0 || !end || *end != '\0' || idx >= MACRDNA_TINYGPU_MAX_DEVICES)
			return -EINVAL;
		out->kind = MACRDNA_DEV_MATCH_INDEX;
		out->dev_index = (uint32_t)idx;
		return 0;
	}

	if (strncmp(spec, "pci:", 4) == 0) {
		const char *p = spec + 4;
		if (strlen(p) != 9u || p[4] != ':')
			return -EINVAL;
		uint16_t vendor = 0, dev = 0;
		if (!parse_hex_u16(p, 4u, &vendor) || !parse_hex_u16(p + 5, 4u, &dev))
			return -EINVAL;
		if (vendor != MACRDNA_PCI_VENDOR_AMD || dev == 0u)
			return -EINVAL;
		out->kind = MACRDNA_DEV_MATCH_PCI_ID;
		out->device_id = dev;
		return 0;
	}

	return -EINVAL;
}

static bool is_amd_gpu_class(uint16_t vendor_id, uint32_t class_code)
{
	if (vendor_id != MACRDNA_PCI_VENDOR_AMD)
		return false;
	/* PCI base class 0x03 = Display Controller (0x0300 VGA, 0x0380 Display/Compute) */
	return ((class_code >> 16) & 0xFFu) == 0x03u;
}

int macrdna_tinygpu_select_amd(int sock_fd,
			       const struct macrdna_device_selector *sel,
			       struct macrdna_tinygpu_selected *out)
{
	if (sock_fd < 0 || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	struct macrdna_device_selector effective = { .kind = MACRDNA_DEV_MATCH_AUTO };
	if (sel)
		effective = *sel;

	tgpu_req_t probe_req = { .cmd = CMD_PROBE };
	tgpu_resp_t probe_resp = {0};
	int rc = raw_rpc(sock_fd, &probe_req, &probe_resp);
	if (rc != 0)
		return rc;

	uint32_t count = 1u;
	bool multi_dev = false;
	if (probe_resp.status == 0) {
		if (probe_resp.resp0 == 0) {
			fprintf(stderr, "[macrdna] TinyGPU server reported 0 attached PCI devices\n");
			return -ENODEV;
		}
		count = (probe_resp.resp0 > MACRDNA_TINYGPU_MAX_DEVICES)
			    ? MACRDNA_TINYGPU_MAX_DEVICES
			    : (uint32_t)probe_resp.resp0;
		multi_dev = true;
	} else if (probe_resp.resp0 > 0) {
		/* Stock server.c sends an error message string when open_tinygpu() failed. */
		if (probe_resp.resp0 > 4096u) {
			fprintf(stderr, "[macrdna] TinyGPU server sent oversized error length (%llu)\n",
				(unsigned long long)probe_resp.resp0);
			return -EIO;
		}
		size_t total_len = (size_t)probe_resp.resp0;
		size_t msg_len = (total_len > 512u) ? 512u : total_len;
		char msg[513];
		if (recv_all_fd(sock_fd, msg, msg_len) != 0)
			return -EIO;
		msg[msg_len] = '\0';
		size_t rem = total_len - msg_len;
		char drain[256];
		while (rem > 0) {
			size_t chunk = (rem > sizeof(drain)) ? sizeof(drain) : rem;
			if (recv_all_fd(sock_fd, drain, chunk) != 0)
				return -EIO;
			rem -= chunk;
		}
		fprintf(stderr, "[macrdna] TinyGPU server error: %s\n", msg);
		return -ENODEV;
	}

	struct {
		uint32_t dev_id;
		uint16_t vendor_id;
		uint16_t device_id;
		uint32_t class_code;
		uint8_t  revision_id;
		bool     valid;
	} found[MACRDNA_TINYGPU_MAX_DEVICES];
	memset(found, 0, sizeof(found));

	for (uint32_t i = 0; i < count; i++) {
		uint32_t id_reg = 0, class_reg = 0;
		int r0 = read_cfg32(sock_fd, i, 0x00, &id_reg);
		if (r0 == -EIO)
			return -EIO;
		if (r0 != 0)
			continue;
		int r1 = read_cfg32(sock_fd, i, 0x08, &class_reg);
		if (r1 == -EIO)
			return -EIO;
		if (r1 != 0)
			continue;

		found[i].dev_id      = i;
		found[i].vendor_id   = (uint16_t)(id_reg & 0xFFFFu);
		found[i].device_id   = (uint16_t)(id_reg >> 16);
		found[i].revision_id = (uint8_t)(class_reg & 0xFFu);
		found[i].class_code  = class_reg >> 8;
		found[i].valid       = true;
	}

	for (uint32_t i = 0; i < count; i++) {
		if (!found[i].valid)
			continue;
		if (effective.kind == MACRDNA_DEV_MATCH_INDEX && i != effective.dev_index)
			continue;
		if (!is_amd_gpu_class(found[i].vendor_id, found[i].class_code))
			continue;
		if (effective.kind == MACRDNA_DEV_MATCH_PCI_ID &&
		    found[i].device_id != effective.device_id)
			continue;

		out->dev_id              = found[i].dev_id;
		out->vendor_id           = found[i].vendor_id;
		out->device_id           = found[i].device_id;
		out->class_code          = found[i].class_code;
		out->revision_id         = found[i].revision_id;
		out->multi_device_server = multi_dev;
		out->probed_count        = count;
		return 0;
	}

	fprintf(stderr,
		"[macrdna] No matching AMD GPU (vendor 0x1002, display/compute class 0x03) found "
		"(probed %u device(s), no CMD_RESET issued):\n",
		count);
	for (uint32_t i = 0; i < count; i++) {
		if (!found[i].valid)
			continue;
		fprintf(stderr, "  dev_id=%u: PCI %04x:%04x rev 0x%02x class 0x%06x\n",
			found[i].dev_id, found[i].vendor_id, found[i].device_id,
			found[i].revision_id, found[i].class_code);
	}
	return -ENODEV;
}
