/*
 * tests/test_macrdna_discover.c — ASan/UBSan offline unit tests for
 * src/macrdna_discover.h.
 */
#include "macrdna_discover.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void mkdir_p(const char *path)
{
	char tmp[1024];
	size_t len = strlen(path);
	assert(len < sizeof(tmp));
	memcpy(tmp, path, len + 1u);
	for (char *p = tmp + 1; *p != '\0'; ++p) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static void write_file(const char *path, const char *content)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	assert(fd >= 0);
	size_t n = strlen(content);
	if (n > 0) {
		ssize_t w = write(fd, content, n);
		assert(w == (ssize_t)n);
	}
	close(fd);
}

static void make_prefix(const char *root, const char *version, bool full_runtimes)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/lib", root);
	mkdir_p(path);
	snprintf(path, sizeof(path), "%s/bin", root);
	mkdir_p(path);
	snprintf(path, sizeof(path), "%s/share/macrdna", root);
	mkdir_p(path);

	snprintf(path, sizeof(path), "%s/lib/libmacrdna_metal.dylib", root);
	write_file(path, "metal");
	snprintf(path, sizeof(path), "%s/share/macrdna/VERSION", root);
	write_file(path, version);

	if (full_runtimes) {
		snprintf(path, sizeof(path), "%s/share/vulkan/icd.d", root);
		mkdir_p(path);
		snprintf(path, sizeof(path), "%s/share/macrdna/rocm-sysroot/opt/rocm-7.0.0", root);
		mkdir_p(path);
		snprintf(path, sizeof(path), "%s/share/vulkan/icd.d/radeon_icd.json", root);
		write_file(path, "{}");
		snprintf(path, sizeof(path), "%s/bin/macrdna-hipcc", root);
		write_file(path, "#!/bin/sh\n");
		snprintf(path, sizeof(path), "%s/lib/libvulkan_radeon.dylib", root);
		write_file(path, "vk");
		snprintf(path, sizeof(path), "%s/lib/libamdhip64.dylib", root);
		write_file(path, "hip");
		snprintf(path, sizeof(path), "%s/lib/libhsa-runtime64.dylib", root);
		write_file(path, "hsa");
		snprintf(path, sizeof(path), "%s/lib/libmlg_drm.dylib", root);
		write_file(path, "drm");
		snprintf(path, sizeof(path), "%s/lib/libdrm_mlg.dylib", root);
		write_file(path, "drm_compat");
	}
}

static void clear_discovery_env(void)
{
	unsetenv("MACRDNA_HOME");
	unsetenv("MACRDNA_SOCKET");
	unsetenv("MACRDNA_HIP_LIB");
	unsetenv("MACRDNA_HSA_LIB");
	unsetenv("MACRDNA_ROCM_PATH");
	unsetenv("VK_DRIVER_FILES");
	unsetenv("VK_ICD_FILENAMES");
}

static void test_priority_order(const char *tmp)
{
	clear_discovery_env();

	char p_env[1024], p_user[1024], p_sys[1024], p_wk[1024];
	char user_cfg[1024], sys_cfg[1024], json[2048];
	snprintf(p_env, sizeof(p_env), "%s/prio/env", tmp);
	snprintf(p_user, sizeof(p_user), "%s/prio/user", tmp);
	snprintf(p_sys, sizeof(p_sys), "%s/prio/sys", tmp);
	snprintf(p_wk, sizeof(p_wk), "%s/prio/wk", tmp);
	make_prefix(p_env, "0.2.0-env\n", true);
	make_prefix(p_user, "0.2.0-user\n", true);
	make_prefix(p_sys, "0.2.0-sys\n", true);
	make_prefix(p_wk, "0.2.0-wk\n", true);

	snprintf(user_cfg, sizeof(user_cfg), "%s/prio/user_sdk.json", tmp);
	snprintf(sys_cfg, sizeof(sys_cfg), "%s/prio/sys_sdk.json", tmp);
	snprintf(json, sizeof(json),
		 "{\n  \"schema_version\": 1,\n  \"version\": \"0.2.0-u\",\n"
		 "  \"future_extension_field_with_a_very_long_key_name_exceeding_sixty_four_bytes_total\": [1, true, null],\n"
		 "  \"prefix\": \"%s\",\n  \"socket\": \"/tmp/user.sock\",\n"
		 "  \"libs\": { \"prefix\": \"/should/be/ignored\" }\n}\n",
		 p_user);
	write_file(user_cfg, json);

	snprintf(json, sizeof(json),
		 "{\"schema_version\":1,\"version\":\"0.2.0-s\",\"prefix\":\"%s\",\"socket\":\"/tmp/sys.sock\"}",
		 p_sys);
	write_file(sys_cfg, json);

	const char *wk_list[1] = { p_wk };
	struct macrdna_discover_opts opts = {
		.user_config_path = user_cfg,
		.system_config_path = sys_cfg,
		.search_prefixes = wk_list,
		.search_prefix_count = 1,
		.ignore_env = false,
	};
	struct macrdna_discovery d;

	/* 1. ENV beats USER_CONFIG */
	setenv("MACRDNA_HOME", p_env, 1);
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.source == MACRDNA_DISCOVER_ENV);
	assert(strcmp(d.prefix, p_env) == 0);
	assert(strcmp(d.version, "0.2.0-env") == 0);
	assert(strcmp(d.socket_path, "/tmp/macrdnad.sock") == 0);
	unsetenv("MACRDNA_HOME");

	/* 2. USER_CONFIG beats SYSTEM_CONFIG (and ignores nested libs.prefix) */
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.source == MACRDNA_DISCOVER_USER_CONFIG);
	assert(strcmp(d.prefix, p_user) == 0);
	assert(strcmp(d.version, "0.2.0-u") == 0);
	assert(strcmp(d.socket_path, "/tmp/user.sock") == 0);

	/* 3. SYSTEM_CONFIG beats WELL_KNOWN */
	opts.user_config_path = "";
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.source == MACRDNA_DISCOVER_SYSTEM_CONFIG);
	assert(strcmp(d.prefix, p_sys) == 0);
	assert(strcmp(d.version, "0.2.0-s") == 0);
	assert(strcmp(d.socket_path, "/tmp/sys.sock") == 0);

	/* 4. WELL_KNOWN fallback */
	opts.system_config_path = "";
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.source == MACRDNA_DISCOVER_WELL_KNOWN);
	assert(strcmp(d.prefix, p_wk) == 0);
	assert(strcmp(d.version, "0.2.0-wk") == 0);

	/* 5. Nothing available -> -ENOENT */
	const char *empty_list[1] = { "/nonexistent/macrdna/prefix" };
	opts.search_prefixes = empty_list;
	assert(macrdna_discover_ex(&opts, &d) == -ENOENT);
	assert(d.source == MACRDNA_DISCOVER_NONE);
	assert(macrdna_discover_ex(&opts, NULL) == -EINVAL);

	printf("PASS: test_priority_order\n");
}

static void test_env_asset_overrides(const char *tmp)
{
	clear_discovery_env();

	char p_base[1024], ov_dir[1024];
	char ov_hip[1024], ov_hsa[1024], ov_rocm[1024], ov_vk1[1024], ov_vk2[1024];
	snprintf(p_base, sizeof(p_base), "%s/envov/base", tmp);
	snprintf(ov_dir, sizeof(ov_dir), "%s/envov/ov", tmp);
	make_prefix(p_base, "0.2.0\n", true);
	mkdir_p(ov_dir);

	snprintf(ov_hip, sizeof(ov_hip), "%s/custom_hip.dylib", ov_dir);
	snprintf(ov_hsa, sizeof(ov_hsa), "%s/custom_hsa.dylib", ov_dir);
	snprintf(ov_rocm, sizeof(ov_rocm), "%s/custom_rocm", ov_dir);
	snprintf(ov_vk1, sizeof(ov_vk1), "%s/driver_files.json", ov_dir);
	snprintf(ov_vk2, sizeof(ov_vk2), "%s/icd_filenames.json", ov_dir);
	write_file(ov_hip, "hip");
	write_file(ov_hsa, "hsa");
	mkdir_p(ov_rocm);
	write_file(ov_vk1, "{}");
	write_file(ov_vk2, "{}");

	setenv("MACRDNA_HOME", p_base, 1);
	setenv("MACRDNA_SOCKET", "/tmp/custom-macrdnad.sock", 1);
	setenv("MACRDNA_HIP_LIB", ov_hip, 1);
	setenv("MACRDNA_HSA_LIB", ov_hsa, 1);
	setenv("MACRDNA_ROCM_PATH", ov_rocm, 1);
	setenv("VK_ICD_FILENAMES", ov_vk2, 1);

	struct macrdna_discover_opts opts = {
		.user_config_path = "",
		.system_config_path = "",
		.search_prefixes = NULL,
		.search_prefix_count = 0,
		.ignore_env = false,
	};
	struct macrdna_discovery d;
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(strcmp(d.socket_path, "/tmp/custom-macrdnad.sock") == 0);
	assert(strcmp(d.hip_lib, ov_hip) == 0);
	assert(strcmp(d.hsa_lib, ov_hsa) == 0);
	assert(strcmp(d.rocm_path, ov_rocm) == 0);
	assert(strcmp(d.vk_icd, ov_vk2) == 0);

	/* VK_DRIVER_FILES takes precedence over VK_ICD_FILENAMES and supports ':' lists */
	char vk_list[2048];
	snprintf(vk_list, sizeof(vk_list), "/nonexistent/a.json:%s", ov_vk1);
	setenv("VK_DRIVER_FILES", vk_list, 1);
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(strcmp(d.vk_icd, ov_vk1) == 0);

	/* Unsafe traversal socket override is ignored */
	setenv("MACRDNA_SOCKET", "/tmp/../etc/passwd", 1);
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(strcmp(d.socket_path, "/tmp/macrdnad.sock") == 0);

	/* ignore_env suppresses overrides and MACRDNA_HOME */
	const char *wk[1] = { p_base };
	opts.search_prefixes = wk;
	opts.search_prefix_count = 1;
	opts.ignore_env = true;
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.source == MACRDNA_DISCOVER_WELL_KNOWN);
	assert(strcmp(d.hip_lib, ov_hip) != 0);

	clear_discovery_env();
	printf("PASS: test_env_asset_overrides\n");
}

static void test_malformed_and_unsafe_configs_skipped(const char *tmp)
{
	clear_discovery_env();

	char p_good[1024], p_fallback[1024], dir[1024];
	snprintf(dir, sizeof(dir), "%s/unsafe", tmp);
	snprintf(p_good, sizeof(p_good), "%s/good", dir);
	snprintf(p_fallback, sizeof(p_fallback), "%s/fallback", dir);
	make_prefix(p_good, "0.2.0\n", false);
	make_prefix(p_fallback, "0.2.0-fb\n", false);

	char valid_target[1024], symlink_cfg[1024], big_cfg[1024], corrupt_cfg[1024];
	char trav_cfg[1024], stale_cfg[1024], json[2048];
	snprintf(valid_target, sizeof(valid_target), "%s/valid_target.json", dir);
	snprintf(symlink_cfg, sizeof(symlink_cfg), "%s/symlink.json", dir);
	snprintf(big_cfg, sizeof(big_cfg), "%s/big.json", dir);
	snprintf(corrupt_cfg, sizeof(corrupt_cfg), "%s/corrupt.json", dir);
	snprintf(trav_cfg, sizeof(trav_cfg), "%s/traversal.json", dir);
	snprintf(stale_cfg, sizeof(stale_cfg), "%s/stale.json", dir);

	snprintf(json, sizeof(json), "{\"prefix\":\"%s\"}", p_good);
	write_file(valid_target, json);
	assert(symlink(valid_target, symlink_cfg) == 0);

	/* Oversized (> 64 KiB) */
	int fd = open(big_cfg, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	assert(fd >= 0);
	char pad[1024];
	memset(pad, ' ', sizeof(pad));
	assert(write(fd, "{\"prefix\":\"", 11) == 11);
	assert(write(fd, p_good, strlen(p_good)) == (ssize_t)strlen(p_good));
	assert(write(fd, "\"", 1) == 1);
	for (int i = 0; i < 66; ++i)
		assert(write(fd, pad, sizeof(pad)) == (ssize_t)sizeof(pad));
	assert(write(fd, "}", 1) == 1);
	close(fd);

	/* Corrupt JSON */
	snprintf(json, sizeof(json), "{\"prefix\":\"%s\", BROKEN", p_good);
	write_file(corrupt_cfg, json);

	/* Traversal path */
	snprintf(json, sizeof(json), "{\"prefix\":\"%s/../good\"}", p_good);
	write_file(trav_cfg, json);

	/* Stale nonexistent prefix */
	write_file(stale_cfg, "{\"prefix\":\"/nonexistent/macrdna/deleted\"}");

	const char *bad_cfgs[5] = {
		symlink_cfg, big_cfg, corrupt_cfg, trav_cfg, stale_cfg
	};
	const char *wk[1] = { p_fallback };

	for (size_t i = 0; i < 5; ++i) {
		struct macrdna_discover_opts opts = {
			.user_config_path = bad_cfgs[i],
			.system_config_path = "",
			.search_prefixes = wk,
			.search_prefix_count = 1,
			.ignore_env = true,
		};
		struct macrdna_discovery d;
		assert(macrdna_discover_ex(&opts, &d) == 0);
		assert(d.source == MACRDNA_DISCOVER_WELL_KNOWN);
		assert(strcmp(d.prefix, p_fallback) == 0);
	}

	printf("PASS: test_malformed_and_unsafe_configs_skipped\n");
}

static void test_absent_optional_runtimes(const char *tmp)
{
	clear_discovery_env();

	char p_min[1024];
	snprintf(p_min, sizeof(p_min), "%s/minimal", tmp);
	make_prefix(p_min, "0.2.0\n", false);

	const char *wk[1] = { p_min };
	struct macrdna_discover_opts opts = {
		.user_config_path = "",
		.system_config_path = "",
		.search_prefixes = wk,
		.search_prefix_count = 1,
		.ignore_env = true,
	};
	struct macrdna_discovery d;
	assert(macrdna_discover_ex(&opts, &d) == 0);
	assert(d.metal_lib[0] != '\0');
	assert(d.vulkan_lib[0] == '\0');
	assert(d.hip_lib[0] == '\0');
	assert(d.hsa_lib[0] == '\0');
	assert(d.vk_icd[0] == '\0');
	assert(d.rocm_path[0] == '\0');
	assert(d.hipcc[0] == '\0');
	assert(d.drm_lib[0] == '\0');
	assert(d.drm_compat_lib[0] == '\0');

	printf("PASS: test_absent_optional_runtimes\n");
}

static void test_daemon_online_probe(const char *tmp)
{
	char sock_path[104];
	snprintf(sock_path, sizeof(sock_path), "%s/d.sock", tmp);
	(void)unlink(sock_path);

	assert(!macrdna_discover_daemon_online(sock_path));
	assert(!macrdna_discover_daemon_online("relative/path.sock"));
	assert(!macrdna_discover_daemon_online("/tmp/../bad.sock"));

	int srv = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(srv >= 0);
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	assert(strlen(sock_path) < sizeof(addr.sun_path));
	memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1u);
	assert(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	assert(listen(srv, 4) == 0);

	assert(macrdna_discover_daemon_online(sock_path));

	close(srv);
	unlink(sock_path);
	assert(!macrdna_discover_daemon_online(sock_path));

	printf("PASS: test_daemon_online_probe\n");
}

int main(void)
{
	char tmp_tmpl[] = "/tmp/macrdna-disc-XXXXXX";
	char *tmp = mkdtemp(tmp_tmpl);
	assert(tmp != NULL);

	test_priority_order(tmp);
	test_env_asset_overrides(tmp);
	test_malformed_and_unsafe_configs_skipped(tmp);
	test_absent_optional_runtimes(tmp);
	test_daemon_online_probe(tmp);

	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
	(void)system(cmd);

	printf("ALL MACRDNA DISCOVER TESTS PASSED\n");
	return 0;
}
