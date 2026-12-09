/*
 * macrdna_discover.h — Zero-dependency C11/C++ discovery helper for macrdna.
 *
 * SPDX-License-Identifier: MIT
 *
 * Locates an installed macrdna prefix, daemon socket, Vulkan ICD, ROCm sysroot,
 * and runtime dylibs without shelling out or linking against macrdna internals.
 *
 * Resolution order:
 *   1. Environment overrides (MACRDNA_HOME, MACRDNA_SOCKET, MACRDNA_HIP_LIB,
 *      MACRDNA_HSA_LIB, MACRDNA_ROCM_PATH, VK_DRIVER_FILES, VK_ICD_FILENAMES)
 *   2. User pointer:   ~/.config/macrdna/sdk.json
 *   3. System pointer: /Library/Application Support/macrdna/sdk.json
 *   4. Well-known prefixes:
 *        /opt/macrdna
 *        /opt/homebrew/opt/macrdna/libexec
 *        /usr/local/opt/macrdna/libexec
 *        ~/.local/macrdna
 */
#ifndef MACRDNA_DISCOVER_H
#define MACRDNA_DISCOVER_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_DISCOVER_PATH_MAX         1024u
#define MACRDNA_DISCOVER_VERSION_MAX      64u
#define MACRDNA_DISCOVER_MAX_CONFIG_BYTES 65536u

enum macrdna_discover_source {
	MACRDNA_DISCOVER_NONE          = 0,
	MACRDNA_DISCOVER_ENV           = 1,
	MACRDNA_DISCOVER_USER_CONFIG   = 2,
	MACRDNA_DISCOVER_SYSTEM_CONFIG = 3,
	MACRDNA_DISCOVER_WELL_KNOWN    = 4,
};

struct macrdna_discovery {
	enum macrdna_discover_source source;
	char version[MACRDNA_DISCOVER_VERSION_MAX];
	char prefix[MACRDNA_DISCOVER_PATH_MAX];
	char socket_path[MACRDNA_DISCOVER_PATH_MAX];
	char vk_icd[MACRDNA_DISCOVER_PATH_MAX];
	char rocm_path[MACRDNA_DISCOVER_PATH_MAX];
	char hipcc[MACRDNA_DISCOVER_PATH_MAX];
	char vulkan_lib[MACRDNA_DISCOVER_PATH_MAX];
	char hip_lib[MACRDNA_DISCOVER_PATH_MAX];
	char hsa_lib[MACRDNA_DISCOVER_PATH_MAX];
	char drm_lib[MACRDNA_DISCOVER_PATH_MAX];
	char drm_compat_lib[MACRDNA_DISCOVER_PATH_MAX];
	char metal_lib[MACRDNA_DISCOVER_PATH_MAX];
};

struct macrdna_discover_opts {
	/* Override path to ~/.config/macrdna/sdk.json (NULL uses default; "" disables). */
	const char *user_config_path;
	/* Override path to /Library/Application Support/macrdna/sdk.json (NULL uses default; "" disables). */
	const char *system_config_path;
	/* Override well-known prefix list (NULL uses built-in defaults). */
	const char *const *search_prefixes;
	size_t search_prefix_count;
	/* When true, do not consult process environment variables. */
	bool ignore_env;
};

static inline bool macrdna_discover__is_safe_abs_path(const char *p)
{
	if (!p || p[0] != '/')
		return false;
	size_t len = 0;
	const char *seg_start = p + 1;
	for (const char *c = p; *c != '\0'; ++c) {
		++len;
		if (len >= MACRDNA_DISCOVER_PATH_MAX)
			return false;
		if (*c == '/') {
			if ((size_t)(c - seg_start) == 2u &&
			    seg_start[0] == '.' && seg_start[1] == '.')
				return false;
			seg_start = c + 1;
		}
	}
	if (len == 0)
		return false;
	if ((size_t)((p + len) - seg_start) == 2u &&
	    seg_start[0] == '.' && seg_start[1] == '.')
		return false;
	return true;
}

static inline void macrdna_discover__copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_sz)
		n = dst_sz - 1u;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static inline void macrdna_discover__strip_trailing_slashes(char *p)
{
	if (!p)
		return;
	size_t len = strlen(p);
	while (len > 1u && p[len - 1u] == '/') {
		p[len - 1u] = '\0';
		--len;
	}
}

static inline bool macrdna_discover__path_exists(const char *p, bool require_dir)
{
	if (!macrdna_discover__is_safe_abs_path(p))
		return false;
	struct stat st;
	if (stat(p, &st) != 0)
		return false;
	return require_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
}

static inline bool macrdna_discover__join_path(char *dst, size_t dst_sz,
					       const char *base, const char *rel)
{
	if (!dst || dst_sz == 0 || !base || !rel)
		return false;
	int n = snprintf(dst, dst_sz, "%s/%s", base, rel);
	return n > 0 && (size_t)n < dst_sz;
}

static inline bool macrdna_discover__is_valid_prefix(const char *prefix)
{
	if (!macrdna_discover__is_safe_abs_path(prefix))
		return false;
	char norm[MACRDNA_DISCOVER_PATH_MAX];
	macrdna_discover__copy_str(norm, sizeof(norm), prefix);
	macrdna_discover__strip_trailing_slashes(norm);

	char probe[MACRDNA_DISCOVER_PATH_MAX];
	if (macrdna_discover__join_path(probe, sizeof(probe), norm,
					"lib/libmacrdna_metal.dylib") &&
	    macrdna_discover__path_exists(probe, false))
		return true;
	if (macrdna_discover__join_path(probe, sizeof(probe), norm, "bin/macrdna") &&
	    macrdna_discover__path_exists(probe, false))
		return true;
	return false;
}

static inline bool macrdna_discover__read_small_file(const char *path,
						     char *buf, size_t cap,
						     size_t *out_len)
{
	if (!macrdna_discover__is_safe_abs_path(path) || !buf || cap < 2u)
		return false;

	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;

	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size <= 0 || (uint64_t)st.st_size >= (uint64_t)cap) {
		close(fd);
		return false;
	}

	size_t total = 0;
	while (total < cap - 1u) {
		ssize_t r = read(fd, buf + total, (cap - 1u) - total);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		if (r == 0)
			break;
		total += (size_t)r;
	}
	if (total == cap - 1u) {
		char extra = 0;
		ssize_t r = read(fd, &extra, 1);
		if (r != 0) {
			close(fd);
			return false;
		}
	}
	close(fd);
	buf[total] = '\0';
	if (out_len)
		*out_len = total;
	return total > 0;
}

static inline const char *macrdna_discover__skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	return p;
}

static inline int macrdna_discover__hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

static inline bool macrdna_discover__json_read_string_ex(const char *p, const char *end,
							 char *out, size_t out_sz,
							 bool allow_trunc, bool *truncated_out,
							 const char **next_out)
{
	if (truncated_out)
		*truncated_out = false;
	if (p >= end || *p != '"')
		return false;
	++p;
	size_t w = 0;
	while (p < end) {
		unsigned char ch = (unsigned char)*p++;
		if (ch == '"') {
			if (out && out_sz > 0)
				out[w] = '\0';
			*next_out = p;
			return true;
		}
		if (ch < 0x20u)
			return false;
		char decoded = (char)ch;
		bool emit = true;
		if (ch == '\\') {
			if (p >= end)
				return false;
			char esc = *p++;
			switch (esc) {
			case '"':  decoded = '"'; break;
			case '\\': decoded = '\\'; break;
			case '/':  decoded = '/'; break;
			case 'b':  decoded = '\b'; break;
			case 'f':  decoded = '\f'; break;
			case 'n':  decoded = '\n'; break;
			case 'r':  decoded = '\r'; break;
			case 't':  decoded = '\t'; break;
			case 'u': {
				if (end - p < 4)
					return false;
				int d0 = macrdna_discover__hex_val(p[0]);
				int d1 = macrdna_discover__hex_val(p[1]);
				int d2 = macrdna_discover__hex_val(p[2]);
				int d3 = macrdna_discover__hex_val(p[3]);
				if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0)
					return false;
				unsigned cp = (unsigned)((d0 << 12) | (d1 << 8) | (d2 << 4) | d3);
				p += 4;
				if (cp == 0u)
					return false; /* reject embedded NUL */
				if (out && !allow_trunc && cp >= 0x80u)
					return false;
				if (cp < 0x80u) {
					decoded = (char)cp;
				} else {
					emit = false;
					if (truncated_out)
						*truncated_out = true;
				}
				break;
			}
			default:
				return false;
			}
		}
		if (out && emit) {
			if (w + 1u < out_sz) {
				out[w++] = decoded;
			} else if (allow_trunc) {
				if (truncated_out)
					*truncated_out = true;
			} else {
				return false;
			}
		}
	}
	return false;
}

static inline bool macrdna_discover__json_read_string(const char *p, const char *end,
						      char *out, size_t out_sz,
						      const char **next_out)
{
	return macrdna_discover__json_read_string_ex(p, end, out, out_sz,
						     false, NULL, next_out);
}

static inline bool macrdna_discover__json_skip_value(const char *p, const char *end,
						     int depth, const char **next_out)
{
	if (depth > 16)
		return false;
	p = macrdna_discover__skip_ws(p, end);
	if (p >= end)
		return false;

	if (*p == '"')
		return macrdna_discover__json_read_string(p, end, NULL, 0, next_out);

	if (*p == '{') {
		++p;
		p = macrdna_discover__skip_ws(p, end);
		if (p < end && *p == '}') {
			*next_out = p + 1;
			return true;
		}
		for (;;) {
			p = macrdna_discover__skip_ws(p, end);
			if (!macrdna_discover__json_read_string(p, end, NULL, 0, &p))
				return false;
			p = macrdna_discover__skip_ws(p, end);
			if (p >= end || *p != ':')
				return false;
			++p;
			if (!macrdna_discover__json_skip_value(p, end, depth + 1, &p))
				return false;
			p = macrdna_discover__skip_ws(p, end);
			if (p >= end)
				return false;
			if (*p == '}') {
				*next_out = p + 1;
				return true;
			}
			if (*p != ',')
				return false;
			++p;
		}
	}

	if (*p == '[') {
		++p;
		p = macrdna_discover__skip_ws(p, end);
		if (p < end && *p == ']') {
			*next_out = p + 1;
			return true;
		}
		for (;;) {
			if (!macrdna_discover__json_skip_value(p, end, depth + 1, &p))
				return false;
			p = macrdna_discover__skip_ws(p, end);
			if (p >= end)
				return false;
			if (*p == ']') {
				*next_out = p + 1;
				return true;
			}
			if (*p != ',')
				return false;
			++p;
		}
	}

	if ((end - p) >= 4 && memcmp(p, "true", 4) == 0) {
		*next_out = p + 4;
		return true;
	}
	if ((end - p) >= 5 && memcmp(p, "false", 5) == 0) {
		*next_out = p + 5;
		return true;
	}
	if ((end - p) >= 4 && memcmp(p, "null", 4) == 0) {
		*next_out = p + 4;
		return true;
	}

	if (*p == '-' || (*p >= '0' && *p <= '9')) {
		if (*p == '-')
			++p;
		if (p >= end || *p < '0' || *p > '9')
			return false;
		while (p < end && *p >= '0' && *p <= '9')
			++p;
		if (p < end && *p == '.') {
			++p;
			if (p >= end || *p < '0' || *p > '9')
				return false;
			while (p < end && *p >= '0' && *p <= '9')
				++p;
		}
		if (p < end && (*p == 'e' || *p == 'E')) {
			++p;
			if (p < end && (*p == '+' || *p == '-'))
				++p;
			if (p >= end || *p < '0' || *p > '9')
				return false;
			while (p < end && *p >= '0' && *p <= '9')
				++p;
		}
		*next_out = p;
		return true;
	}
	return false;
}

static inline bool macrdna_discover__parse_sdk_json(const char *path,
						    char *prefix_out, size_t prefix_sz,
						    char *socket_out, size_t socket_sz,
						    char *version_out, size_t version_sz)
{
	char *buf = (char *)malloc(MACRDNA_DISCOVER_MAX_CONFIG_BYTES + 1u);
	if (!buf)
		return false;

	size_t len = 0;
	if (!macrdna_discover__read_small_file(path, buf,
					       MACRDNA_DISCOVER_MAX_CONFIG_BYTES + 1u,
					       &len)) {
		free(buf);
		return false;
	}

	prefix_out[0] = '\0';
	socket_out[0] = '\0';
	version_out[0] = '\0';

	const char *p = buf;
	const char *end = buf + len;
	p = macrdna_discover__skip_ws(p, end);
	if (p >= end || *p != '{') {
		free(buf);
		return false;
	}
	++p;
	p = macrdna_discover__skip_ws(p, end);
	bool ok = false;
	if (p < end && *p == '}') {
		++p;
		p = macrdna_discover__skip_ws(p, end);
		ok = (p == end);
	} else {
		for (;;) {
			char key[64];
			bool key_trunc = false;
			p = macrdna_discover__skip_ws(p, end);
			if (!macrdna_discover__json_read_string_ex(p, end, key, sizeof(key),
								   true, &key_trunc, &p))
				break;
			p = macrdna_discover__skip_ws(p, end);
			if (p >= end || *p != ':')
				break;
			++p;
			p = macrdna_discover__skip_ws(p, end);
			if (p >= end)
				break;

			if (!key_trunc && strcmp(key, "prefix") == 0 && *p == '"') {
				if (!macrdna_discover__json_read_string(p, end, prefix_out,
									prefix_sz, &p))
					break;
			} else if (!key_trunc && strcmp(key, "socket") == 0 && *p == '"') {
				if (!macrdna_discover__json_read_string(p, end, socket_out,
									socket_sz, &p))
					break;
			} else if (!key_trunc && strcmp(key, "version") == 0 && *p == '"') {
				if (!macrdna_discover__json_read_string(p, end, version_out,
									version_sz, &p))
					break;
			} else {
				if (!macrdna_discover__json_skip_value(p, end, 0, &p))
					break;
			}

			p = macrdna_discover__skip_ws(p, end);
			if (p >= end)
				break;
			if (*p == '}') {
				++p;
				p = macrdna_discover__skip_ws(p, end);
				ok = (p == end);
				break;
			}
			if (*p != ',')
				break;
			++p;
		}
	}

	free(buf);
	if (!ok || prefix_out[0] == '\0')
		return false;
	if (!macrdna_discover__is_valid_prefix(prefix_out))
		return false;
	if (socket_out[0] != '\0' && !macrdna_discover__is_safe_abs_path(socket_out))
		socket_out[0] = '\0';
	return true;
}

static inline void macrdna_discover__set_if_exists(char *dst, size_t dst_sz,
						   const char *prefix, const char *rel,
						   bool require_dir)
{
	char tmp[MACRDNA_DISCOVER_PATH_MAX];
	if (macrdna_discover__join_path(tmp, sizeof(tmp), prefix, rel) &&
	    macrdna_discover__path_exists(tmp, require_dir))
		macrdna_discover__copy_str(dst, dst_sz, tmp);
}

static inline void macrdna_discover__read_version_file(const char *prefix,
						       char *version_out,
						       size_t version_sz)
{
	char vpath[MACRDNA_DISCOVER_PATH_MAX];
	if (!macrdna_discover__join_path(vpath, sizeof(vpath), prefix, "share/macrdna/VERSION"))
		return;
	char buf[MACRDNA_DISCOVER_VERSION_MAX];
	size_t n = 0;
	if (!macrdna_discover__read_small_file(vpath, buf, sizeof(buf), &n))
		return;
	while (n > 0 && (buf[n - 1u] == '\n' || buf[n - 1u] == '\r' ||
			 buf[n - 1u] == ' ' || buf[n - 1u] == '\t'))
		buf[--n] = '\0';
	if (n > 0)
		macrdna_discover__copy_str(version_out, version_sz, buf);
}

static inline void macrdna_discover__populate(struct macrdna_discovery *out,
					      const char *prefix,
					      const char *cfg_socket,
					      const char *cfg_version,
					      enum macrdna_discover_source src)
{
	memset(out, 0, sizeof(*out));
	out->source = src;
	macrdna_discover__copy_str(out->prefix, sizeof(out->prefix), prefix);
	macrdna_discover__strip_trailing_slashes(out->prefix);

	if (cfg_socket && macrdna_discover__is_safe_abs_path(cfg_socket))
		macrdna_discover__copy_str(out->socket_path, sizeof(out->socket_path), cfg_socket);
	else
		macrdna_discover__copy_str(out->socket_path, sizeof(out->socket_path),
					   "/tmp/macrdnad.sock");

	if (cfg_version && cfg_version[0] != '\0')
		macrdna_discover__copy_str(out->version, sizeof(out->version), cfg_version);
	else
		macrdna_discover__read_version_file(out->prefix, out->version,
						    sizeof(out->version));

	macrdna_discover__set_if_exists(out->vk_icd, sizeof(out->vk_icd),
					out->prefix, "share/vulkan/icd.d/radeon_icd.json", false);
	macrdna_discover__set_if_exists(out->rocm_path, sizeof(out->rocm_path),
					out->prefix, "share/macrdna/rocm-sysroot/opt/rocm-7.0.0",
					true);
	macrdna_discover__set_if_exists(out->hipcc, sizeof(out->hipcc),
					out->prefix, "bin/macrdna-hipcc", false);
	macrdna_discover__set_if_exists(out->vulkan_lib, sizeof(out->vulkan_lib),
					out->prefix, "lib/libvulkan_radeon.dylib", false);
	macrdna_discover__set_if_exists(out->hip_lib, sizeof(out->hip_lib),
					out->prefix, "lib/libamdhip64.dylib", false);
	macrdna_discover__set_if_exists(out->hsa_lib, sizeof(out->hsa_lib),
					out->prefix, "lib/libhsa-runtime64.dylib", false);
	macrdna_discover__set_if_exists(out->drm_lib, sizeof(out->drm_lib),
					out->prefix, "lib/libmlg_drm.dylib", false);
	macrdna_discover__set_if_exists(out->drm_compat_lib, sizeof(out->drm_compat_lib),
					out->prefix, "lib/libdrm_mlg.dylib", false);
	macrdna_discover__set_if_exists(out->metal_lib, sizeof(out->metal_lib),
					out->prefix, "lib/libmacrdna_metal.dylib", false);
}

static inline void macrdna_discover__apply_vk_env(char *dst, size_t dst_sz, const char *val)
{
	if (!val || !val[0])
		return;
	const char *p = val;
	while (*p != '\0') {
		const char *colon = strchr(p, ':');
		size_t seg_len = colon ? (size_t)(colon - p) : strlen(p);
		if (seg_len > 0 && seg_len < MACRDNA_DISCOVER_PATH_MAX) {
			char cand[MACRDNA_DISCOVER_PATH_MAX];
			memcpy(cand, p, seg_len);
			cand[seg_len] = '\0';
			if (macrdna_discover__path_exists(cand, false)) {
				macrdna_discover__copy_str(dst, dst_sz, cand);
				return;
			}
		}
		if (!colon)
			break;
		p = colon + 1;
	}
}

static inline void macrdna_discover__apply_env_overrides(struct macrdna_discovery *out)
{
	const char *v = getenv("MACRDNA_SOCKET");
	if (v && macrdna_discover__is_safe_abs_path(v))
		macrdna_discover__copy_str(out->socket_path, sizeof(out->socket_path), v);

	v = getenv("MACRDNA_HIP_LIB");
	if (v && macrdna_discover__path_exists(v, false))
		macrdna_discover__copy_str(out->hip_lib, sizeof(out->hip_lib), v);

	v = getenv("MACRDNA_HSA_LIB");
	if (v && macrdna_discover__path_exists(v, false))
		macrdna_discover__copy_str(out->hsa_lib, sizeof(out->hsa_lib), v);

	v = getenv("MACRDNA_ROCM_PATH");
	if (v && macrdna_discover__path_exists(v, true))
		macrdna_discover__copy_str(out->rocm_path, sizeof(out->rocm_path), v);

	const char *vk = getenv("VK_DRIVER_FILES");
	if (vk && vk[0] != '\0') {
		macrdna_discover__apply_vk_env(out->vk_icd, sizeof(out->vk_icd), vk);
	} else {
		vk = getenv("VK_ICD_FILENAMES");
		if (vk && vk[0] != '\0')
			macrdna_discover__apply_vk_env(out->vk_icd, sizeof(out->vk_icd), vk);
	}
}

static inline int macrdna_discover_ex(const struct macrdna_discover_opts *opts,
				      struct macrdna_discovery *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	bool ignore_env = opts ? opts->ignore_env : false;
	bool found = false;

	/* Tier 1: MACRDNA_HOME environment variable */
	if (!ignore_env) {
		const char *env_home = getenv("MACRDNA_HOME");
		if (env_home && macrdna_discover__is_valid_prefix(env_home)) {
			macrdna_discover__populate(out, env_home, NULL, NULL,
						   MACRDNA_DISCOVER_ENV);
			found = true;
		}
	}

	char cfg_prefix[MACRDNA_DISCOVER_PATH_MAX];
	char cfg_socket[MACRDNA_DISCOVER_PATH_MAX];
	char cfg_version[MACRDNA_DISCOVER_VERSION_MAX];

	/* Tier 2: User sdk.json (~/.config/macrdna/sdk.json) */
	if (!found) {
		char default_user_cfg[MACRDNA_DISCOVER_PATH_MAX];
		const char *user_cfg = opts ? opts->user_config_path : NULL;
		if (!user_cfg) {
			const char *home = getenv("HOME");
			if (home && macrdna_discover__is_safe_abs_path(home) &&
			    macrdna_discover__join_path(default_user_cfg,
							sizeof(default_user_cfg),
							home, ".config/macrdna/sdk.json"))
				user_cfg = default_user_cfg;
		}
		if (user_cfg && user_cfg[0] != '\0' &&
		    macrdna_discover__parse_sdk_json(user_cfg,
						     cfg_prefix, sizeof(cfg_prefix),
						     cfg_socket, sizeof(cfg_socket),
						     cfg_version, sizeof(cfg_version))) {
			macrdna_discover__populate(out, cfg_prefix, cfg_socket, cfg_version,
						   MACRDNA_DISCOVER_USER_CONFIG);
			found = true;
		}
	}

	/* Tier 3: System sdk.json (/Library/Application Support/macrdna/sdk.json) */
	if (!found) {
		const char *sys_cfg = opts ? opts->system_config_path : NULL;
		if (!sys_cfg)
			sys_cfg = "/Library/Application Support/macrdna/sdk.json";
		if (sys_cfg[0] != '\0' &&
		    macrdna_discover__parse_sdk_json(sys_cfg,
						     cfg_prefix, sizeof(cfg_prefix),
						     cfg_socket, sizeof(cfg_socket),
						     cfg_version, sizeof(cfg_version))) {
			macrdna_discover__populate(out, cfg_prefix, cfg_socket, cfg_version,
						   MACRDNA_DISCOVER_SYSTEM_CONFIG);
			found = true;
		}
	}

	/* Tier 4: Well-known prefixes */
	if (!found) {
		if (opts && opts->search_prefixes) {
			for (size_t i = 0; i < opts->search_prefix_count; ++i) {
				const char *cand = opts->search_prefixes[i];
				if (cand && macrdna_discover__is_valid_prefix(cand)) {
					macrdna_discover__populate(out, cand, NULL, NULL,
								   MACRDNA_DISCOVER_WELL_KNOWN);
					found = true;
					break;
				}
			}
		} else {
			char user_local[MACRDNA_DISCOVER_PATH_MAX];
			const char *home = getenv("HOME");
			const char *defaults[4];
			size_t n_defaults = 0;
			defaults[n_defaults++] = "/opt/macrdna";
			defaults[n_defaults++] = "/opt/homebrew/opt/macrdna/libexec";
			defaults[n_defaults++] = "/usr/local/opt/macrdna/libexec";
			if (home && macrdna_discover__is_safe_abs_path(home) &&
			    macrdna_discover__join_path(user_local, sizeof(user_local),
							home, ".local/macrdna"))
				defaults[n_defaults++] = user_local;

			for (size_t i = 0; i < n_defaults; ++i) {
				if (macrdna_discover__is_valid_prefix(defaults[i])) {
					macrdna_discover__populate(out, defaults[i], NULL, NULL,
								   MACRDNA_DISCOVER_WELL_KNOWN);
					found = true;
					break;
				}
			}
		}
	}

	if (!found)
		return -ENOENT;

	if (!ignore_env)
		macrdna_discover__apply_env_overrides(out);
	return 0;
}

static inline int macrdna_discover(struct macrdna_discovery *out)
{
	return macrdna_discover_ex(NULL, out);
}

static inline bool macrdna_discover_daemon_online(const char *socket_path)
{
	const char *sock = (socket_path && socket_path[0] != '\0')
				   ? socket_path
				   : "/tmp/macrdnad.sock";
	if (!macrdna_discover__is_safe_abs_path(sock))
		return false;

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	size_t slen = strlen(sock);
	if (slen >= sizeof(addr.sun_path))
		return false;

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	int flags = fcntl(fd, F_GETFD, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, sock, slen + 1u);

	int rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
	int saved = errno;
	close(fd);
	return rc == 0 || saved == EINPROGRESS || saved == EAGAIN;
}

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_DISCOVER_H */
