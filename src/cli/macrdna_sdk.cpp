/*
 * macrdna CLI: src/cli/macrdna_sdk.cpp
 */
#include "cli/macrdna_sdk.h"
#include "cli/json.h"
#include "cli/macrdna_daemon_check.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace macrdna::cli {
namespace {

constexpr size_t      kMaxSmallJsonBytes    = 65536u;
constexpr size_t      kMaxPathLen           = 1024u;
constexpr const char *kDefaultVkApiVersion  = "1.4.335";
constexpr const char *kUserSdkRel           = "/.config/macrdna/sdk.json";
constexpr const char *kUserIcdRel           = "/.local/share/vulkan/icd.d/macrdna_radeon_icd.json";
constexpr const char *kSystemSdkJsonDefault = "/Library/Application Support/macrdna/sdk.json";

std::string sh_quote(const std::string &s)
{
	std::string out;
	out.reserve(s.size() + 2u);
	out.push_back('\'');
	for (char c : s) {
		if (c == '\'')
			out += "'\\''";
		else
			out.push_back(c);
	}
	out.push_back('\'');
	return out;
}

std::string strip_trailing_slashes(std::string s)
{
	while (s.size() > 1u && s.back() == '/')
		s.pop_back();
	return s;
}

bool is_safe_abs_path(const std::string &p)
{
	if (p.empty() || p[0] != '/' || p.size() >= kMaxPathLen)
		return false;
	if (p.find('\0') != std::string::npos)
		return false;
	if (p == "/.." || p.find("/../") != std::string::npos)
		return false;
	if (p.size() >= 3u && p.compare(p.size() - 3u, 3u, "/..") == 0)
		return false;
	return true;
}

bool stat_is_file(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool stat_is_dir(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string canonical_or_norm(const std::string &path)
{
	if (path.empty())
		return {};
	char resolved[PATH_MAX];
	if (::realpath(path.c_str(), resolved) != nullptr)
		return strip_trailing_slashes(std::string(resolved));
	return strip_trailing_slashes(path);
}

bool paths_match(const std::string &a, const std::string &b)
{
	if (a.empty() || b.empty())
		return false;
	const std::string na = strip_trailing_slashes(a);
	const std::string nb = strip_trailing_slashes(b);
	if (na == nb)
		return true;
	return canonical_or_norm(na) == canonical_or_norm(nb);
}

std::string parent_dir(const std::string &path)
{
	std::string p = strip_trailing_slashes(path);
	if (p.empty() || p == "/")
		return "/";
	size_t slash = p.rfind('/');
	if (slash == std::string::npos)
		return ".";
	if (slash == 0u)
		return "/";
	return p.substr(0u, slash);
}

int mkdir_p_dir(const std::string &dir, mode_t mode)
{
	if (!is_safe_abs_path(dir))
		return -EINVAL;
	std::string cur;
	cur.reserve(dir.size());
	size_t i = 0u;
	while (i < dir.size()) {
		size_t next = dir.find('/', i + 1u);
		if (next == std::string::npos)
			next = dir.size();
		cur = dir.substr(0u, next);
		if (!cur.empty() && cur != "/") {
			struct stat st{};
			if (::stat(cur.c_str(), &st) == 0) {
				if (!S_ISDIR(st.st_mode))
					return -ENOTDIR;
			} else if (::mkdir(cur.c_str(), mode) != 0 && errno != EEXIST) {
				return -errno;
			}
		}
		i = next;
	}
	return 0;
}

int read_small_regular_file(const std::string &path, std::string &out)
{
	out.clear();
	if (!is_safe_abs_path(path))
		return -EINVAL;
	int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	struct stat st{};
	if (::fstat(fd, &st) != 0) {
		int e = errno;
		::close(fd);
		return -e;
	}
	if (!S_ISREG(st.st_mode)) {
		::close(fd);
		return -EINVAL;
	}
	if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxSmallJsonBytes) {
		::close(fd);
		return -EFBIG;
	}
	out.reserve(static_cast<size_t>(st.st_size));
	char buf[4096];
	for (;;) {
		ssize_t n = ::read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			::close(fd);
			out.clear();
			return -e;
		}
		if (n == 0)
			break;
		if (out.size() + static_cast<size_t>(n) > kMaxSmallJsonBytes) {
			::close(fd);
			out.clear();
			return -EFBIG;
		}
		out.append(buf, static_cast<size_t>(n));
	}
	::close(fd);
	return 0;
}

int write_file_atomic_nofollow(const std::string &dest,
			       const std::string &content,
			       std::string *err)
{
	if (!is_safe_abs_path(dest)) {
		if (err)
			*err = "unsafe destination path: " + dest;
		return -EINVAL;
	}

	struct stat st{};
	if (::lstat(dest.c_str(), &st) == 0) {
		if (S_ISLNK(st.st_mode)) {
			if (err)
				*err = "refusing to overwrite symlink: " + dest;
			return -ELOOP;
		}
		if (!S_ISREG(st.st_mode)) {
			if (err)
				*err = "refusing to overwrite non-regular file: " + dest;
			return -EINVAL;
		}
	} else if (errno != ENOENT) {
		int e = errno;
		if (err)
			*err = "lstat failed for " + dest + ": " + std::strerror(e);
		return -e;
	}

	const std::string dir = parent_dir(dest);
	int mk_rc = mkdir_p_dir(dir, 0755);
	if (mk_rc != 0) {
		if (err)
			*err = "failed to create directory " + dir + ": " + std::strerror(-mk_rc);
		return mk_rc;
	}

	static std::atomic<uint64_t> g_tmp_seq{0};
	std::string tmp;
	int fd = -1;
	for (int attempt = 0; attempt < 16; ++attempt) {
		const uint64_t seq = g_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
		tmp = dest + ".tmp." + std::to_string(static_cast<unsigned long>(::getpid())) +
		      "." + std::to_string(seq);
		fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
		if (fd >= 0)
			break;
		if (errno != EEXIST) {
			int e = errno;
			if (err)
				*err = "failed to create temp file " + tmp + ": " + std::strerror(e);
			return -e;
		}
	}
	if (fd < 0) {
		if (err)
			*err = "failed to allocate unique temp file for " + dest;
		return -EEXIST;
	}

	size_t off = 0u;
	while (off < content.size()) {
		ssize_t n = ::write(fd, content.data() + off, content.size() - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			::close(fd);
			::unlink(tmp.c_str());
			if (err)
				*err = "write failed for " + tmp + ": " + std::strerror(e);
			return -e;
		}
		off += static_cast<size_t>(n);
	}
	if (::close(fd) != 0) {
		int e = errno;
		::unlink(tmp.c_str());
		if (err)
			*err = "close failed for " + tmp + ": " + std::strerror(e);
		return -e;
	}

	/* Re-check destination before rename so we never replace a symlink. */
	if (::lstat(dest.c_str(), &st) == 0 && (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode))) {
		::unlink(tmp.c_str());
		if (err)
			*err = "refusing to overwrite symlink or non-regular file: " + dest;
		return S_ISLNK(st.st_mode) ? -ELOOP : -EINVAL;
	}

	if (::rename(tmp.c_str(), dest.c_str()) != 0) {
		int e = errno;
		::unlink(tmp.c_str());
		if (err)
			*err = "rename failed for " + dest + ": " + std::strerror(e);
		return -e;
	}
	return 0;
}

int parse_icd_library_path(const std::string &icd_path, std::string &lib_out)
{
	lib_out.clear();
	std::string raw;
	int rc = read_small_regular_file(icd_path, raw);
	if (rc != 0)
		return rc;
	JsonValue root;
	if (json_parse(raw, root) != 0 || !root.is_object())
		return -EINVAL;
	const JsonValue *icd = root.find("ICD");
	if (!icd || !icd->is_object())
		return -EINVAL;
	const JsonValue *lp = icd->find("library_path");
	if (!lp || !lp->is_string() || !is_safe_abs_path(lp->as_string()))
		return -EINVAL;
	lib_out = lp->as_string();
	return 0;
}

int parse_sdk_json_prefix(const std::string &sdk_path,
			  std::string &prefix_out,
			  bool &has_schema_version)
{
	prefix_out.clear();
	has_schema_version = false;
	std::string raw;
	int rc = read_small_regular_file(sdk_path, raw);
	if (rc != 0)
		return rc;
	JsonValue root;
	if (json_parse(raw, root) != 0 || !root.is_object())
		return -EINVAL;
	const JsonValue *sv = root.find("schema_version");
	if (sv && sv->is_int() && sv->as_int() >= 1)
		has_schema_version = true;
	const JsonValue *pref = root.find("prefix");
	if (!pref || !pref->is_string() || !is_safe_abs_path(pref->as_string()))
		return -EINVAL;
	prefix_out = strip_trailing_slashes(pref->as_string());
	return 0;
}

bool is_valid_api_version(const std::string &s)
{
	if (s.empty() || s.size() > 32u)
		return false;
	bool has_digit = false;
	for (char c : s) {
		if (std::isdigit(static_cast<unsigned char>(c))) {
			has_digit = true;
		} else if (c != '.') {
			return false;
		}
	}
	return has_digit && s.front() != '.' && s.back() != '.';
}

std::string read_staged_icd_api_version(const std::string &staged_icd_path)
{
	std::string raw;
	if (read_small_regular_file(staged_icd_path, raw) != 0)
		return kDefaultVkApiVersion;
	JsonValue root;
	if (json_parse(raw, root) != 0 || !root.is_object())
		return kDefaultVkApiVersion;
	const JsonValue *icd = root.find("ICD");
	if (!icd || !icd->is_object())
		return kDefaultVkApiVersion;
	const JsonValue *ver = icd->find("api_version");
	if (ver && ver->is_string() && is_valid_api_version(ver->as_string()))
		return ver->as_string();
	return kDefaultVkApiVersion;
}

struct PrefixAssets {
	std::string prefix;
	std::string version;
	std::string socket;
	std::string vk_icd;
	std::string rocm_path;
	std::string hipcc;
	std::string pkgconfig_dir;
	std::string cmake_dir;
	std::string lib_vulkan;
	std::string lib_hip;
	std::string lib_hsa;
	std::string lib_drm;
	std::string lib_drm_compat;
	std::string lib_metal;
};

PrefixAssets collect_prefix_assets(const InstallPaths &stable)
{
	PrefixAssets a;
	a.prefix  = strip_trailing_slashes(stable.root);
	a.version = read_macrdna_version(stable);
	a.socket  = default_socket_path();

	auto check_file = [](const std::string &p) -> std::string {
		return stat_is_file(p) ? p : std::string{};
	};
	auto check_dir = [](const std::string &p) -> std::string {
		return stat_is_dir(p) ? p : std::string{};
	};

	if (stable.mode == LayoutMode::Installed) {
		a.vk_icd         = check_file(a.prefix + "/share/vulkan/icd.d/radeon_icd.json");
		a.rocm_path      = check_dir(a.prefix + "/share/macrdna/rocm-sysroot/opt/rocm-7.0.0");
		a.hipcc          = check_file(a.prefix + "/bin/macrdna-hipcc");
		a.pkgconfig_dir  = check_dir(a.prefix + "/lib/pkgconfig");
		a.cmake_dir      = check_dir(a.prefix + "/lib/cmake/macrdna");
		a.lib_vulkan     = check_file(a.prefix + "/lib/libvulkan_radeon.dylib");
		a.lib_hip        = check_file(a.prefix + "/lib/libamdhip64.dylib");
		a.lib_hsa        = check_file(a.prefix + "/lib/libhsa-runtime64.dylib");
		a.lib_drm        = check_file(a.prefix + "/lib/libmlg_drm.dylib");
		a.lib_drm_compat = check_file(a.prefix + "/lib/libdrm_mlg.dylib");
		a.lib_metal      = check_file(a.prefix + "/lib/libmacrdna_metal.dylib");
	} else {
		a.vk_icd         = check_file(stable.vulkan_icd);
		a.rocm_path      = check_dir(stable.rocm_sysroot);
		a.hipcc          = check_file(a.prefix + "/scripts/macrdna-hipcc");
		a.pkgconfig_dir  = check_dir(a.prefix + "/build/libdrm-mlg/lib/pkgconfig");
		a.lib_vulkan     = check_file(a.prefix + "/build/radv/lib/libvulkan_radeon.dylib");
		a.lib_hip        = check_file(a.prefix + "/build/hip/libamdhip64.dylib");
		a.lib_hsa        = check_file(a.prefix + "/build/hsa/libhsa-runtime64.dylib");
		a.lib_drm        = check_file(a.prefix + "/build/libdrm-mlg/lib/libmlg_drm.dylib");
		a.lib_drm_compat = check_file(a.prefix + "/build/libdrm-mlg/lib/libdrm_mlg.dylib");
		a.lib_metal      = check_file(a.prefix + "/build/metal/libmacrdna_metal.dylib");
	}
	return a;
}

JsonValue build_sdk_json_object(const PrefixAssets &a)
{
	JsonValue root = JsonValue::make_object();
	root["schema_version"] = static_cast<int64_t>(1);
	root["version"]        = a.version;
	root["prefix"]         = a.prefix;
	root["socket"]         = a.socket;
	if (!a.vk_icd.empty())
		root["vk_icd"] = a.vk_icd;
	if (!a.rocm_path.empty())
		root["rocm_path"] = a.rocm_path;
	if (!a.hipcc.empty())
		root["hipcc"] = a.hipcc;
	if (!a.pkgconfig_dir.empty())
		root["pkgconfig_dir"] = a.pkgconfig_dir;
	if (!a.cmake_dir.empty())
		root["cmake_dir"] = a.cmake_dir;

	JsonValue libs = JsonValue::make_object();
	if (!a.lib_vulkan.empty())
		libs["vulkan"] = a.lib_vulkan;
	if (!a.lib_hip.empty())
		libs["hip"] = a.lib_hip;
	if (!a.lib_hsa.empty())
		libs["hsa"] = a.lib_hsa;
	if (!a.lib_drm.empty())
		libs["drm"] = a.lib_drm;
	if (!a.lib_drm_compat.empty())
		libs["drm_compat"] = a.lib_drm_compat;
	if (!a.lib_metal.empty())
		libs["metal"] = a.lib_metal;
	root["libs"] = std::move(libs);
	return root;
}

std::string format_vulkan_icd_json(const std::string &api_version,
				   const std::string &library_path)
{
	JsonValue icd = JsonValue::make_object();
	icd["api_version"]  = api_version;
	icd["library_path"] = library_path;

	JsonValue root = JsonValue::make_object();
	root["file_format_version"] = std::string("1.0.0");
	root["ICD"]                 = std::move(icd);

	JsonDumpsOptions opts;
	opts.indent = 4;
	return json_dumps_python(root, opts) + "\n";
}

std::string expected_prefix_vk_lib(const InstallPaths &stable)
{
	const std::string pref = strip_trailing_slashes(stable.root);
	if (stable.mode == LayoutMode::Installed)
		return pref + "/lib/libvulkan_radeon.dylib";
	return pref + "/build/radv/lib/libvulkan_radeon.dylib";
}

bool ends_with(const std::string &s, const std::string &suffix)
{
	return s.size() >= suffix.size() &&
	       s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void print_sdk_usage()
{
	std::printf(
		"Usage: macrdna sdk <prefix|env|info|register|unregister> [options]\n"
		"\n"
		"Subcommands:\n"
		"  prefix                        Print the resolved macrdna installation prefix\n"
		"  env                           Print POSIX shell exports for pkg-config, CMake, Vulkan, HIP/HSA, and ROCm\n"
		"  info [--json] [--socket PATH] Print resolved SDK paths, discovery registration status, and daemon status\n"
		"  register [--no-vulkan] [--force]\n"
		"                                Write ~/.config/macrdna/sdk.json and user Vulkan ICD manifest\n"
		"  unregister [--all]            Remove user sdk.json and Vulkan ICD manifest owned by this prefix\n");
}

} /* namespace */

SdkRegistrationEnv make_default_sdk_registration_env()
{
	SdkRegistrationEnv env;
	const char *home = std::getenv("HOME");
	if (home && home[0] != '\0')
		env.home_dir = strip_trailing_slashes(std::string(home));
	env.system_icd_dirs = {
		"/usr/local/share/vulkan/icd.d",
		"/opt/homebrew/share/vulkan/icd.d",
	};
	env.system_sdk_json = kSystemSdkJsonDefault;
	return env;
}

SdkDiscoveryStatus inspect_sdk_discovery(const InstallPaths &paths,
					 const SdkRegistrationEnv &env)
{
	SdkDiscoveryStatus st;
	const InstallPaths stable = resolve_stable_service_paths(paths);
	const std::string pref = strip_trailing_slashes(stable.root);
	const std::string want_vk = expected_prefix_vk_lib(stable);

	bool user_sdk_valid = false;
	bool user_sdk_matches = false;
	if (is_safe_abs_path(env.home_dir)) {
		const std::string user_sdk = strip_trailing_slashes(env.home_dir) + kUserSdkRel;
		std::string parsed_pref;
		bool has_sv = false;
		if (parse_sdk_json_prefix(user_sdk, parsed_pref, has_sv) == 0) {
			st.user_sdk_json = user_sdk;
			user_sdk_valid = true;
			user_sdk_matches = paths_match(parsed_pref, pref);
		}
	}

	bool sys_sdk_matches = false;
	if (is_safe_abs_path(env.system_sdk_json)) {
		std::string parsed_pref;
		bool has_sv = false;
		if (parse_sdk_json_prefix(env.system_sdk_json, parsed_pref, has_sv) == 0) {
			st.system_sdk_json = env.system_sdk_json;
			sys_sdk_matches = paths_match(parsed_pref, pref);
		}
	}

	/* User sdk.json overrides system sdk.json in macrdna_discover.h. */
	st.sdk_json_matches_prefix = user_sdk_valid ? user_sdk_matches : sys_sdk_matches;

	std::string user_icd_lib;
	if (is_safe_abs_path(env.home_dir)) {
		const std::string user_icd = strip_trailing_slashes(env.home_dir) + kUserIcdRel;
		if (parse_icd_library_path(user_icd, user_icd_lib) == 0) {
			st.user_icd = user_icd;
			st.user_icd_matches_prefix = paths_match(user_icd_lib, want_vk);
		}
	}

	for (const auto &dir : env.system_icd_dirs) {
		if (!is_safe_abs_path(dir))
			continue;
		const std::string cand = strip_trailing_slashes(dir) + "/macrdna_radeon_icd.json";
		std::string sys_lib;
		if (parse_icd_library_path(cand, sys_lib) != 0)
			continue;
		const bool matches_pref = paths_match(sys_lib, want_vk);
		if (st.system_icd.empty() || matches_pref)
			st.system_icd = cand;
		if (matches_pref)
			st.system_icd_matches_prefix = true;
		if (!user_icd_lib.empty() && paths_match(user_icd_lib, sys_lib))
			st.duplicate_icd = true;
	}

	return st;
}

SdkRegisterResult register_sdk(const InstallPaths &paths,
			       const SdkRegisterOptions &opts,
			       const SdkRegistrationEnv &env)
{
	SdkRegisterResult res;
	if (paths.mode == LayoutMode::InTree && !opts.force) {
		res.exit_code = 1;
		res.message   = "refusing to register in-tree source checkout without --force";
		return res;
	}
	if (!is_safe_abs_path(env.home_dir)) {
		res.exit_code = 1;
		res.message   = "HOME directory is unset or invalid";
		return res;
	}

	const InstallPaths stable = resolve_stable_service_paths(paths);
	const PrefixAssets assets = collect_prefix_assets(stable);
	if (!is_safe_abs_path(assets.prefix)) {
		res.exit_code = 1;
		res.message   = "resolved prefix path is invalid: " + assets.prefix;
		return res;
	}

	const std::string home = strip_trailing_slashes(env.home_dir);
	res.sdk_json_path = home + kUserSdkRel;
	res.user_icd_path = home + kUserIcdRel;

	JsonDumpsOptions dump_opts;
	dump_opts.indent = 2;
	const std::string sdk_json_text = json_dumps_python(build_sdk_json_object(assets), dump_opts) + "\n";

	std::string write_err;
	int rc = write_file_atomic_nofollow(res.sdk_json_path, sdk_json_text, &write_err);
	if (rc != 0) {
		res.exit_code = 1;
		res.message   = write_err;
		return res;
	}
	res.sdk_json_written = true;

	if (opts.no_vulkan) {
		res.exit_code = 0;
		res.message   = "registered " + res.sdk_json_path + " (Vulkan ICD registration skipped via --no-vulkan)";
		return res;
	}

	const std::string expected_vk = expected_prefix_vk_lib(stable);
	if (assets.lib_vulkan.empty()) {
		/* RADV is not installed in this prefix; clean up any stale user ICD pointing to it. */
		std::string existing_lib;
		if (parse_icd_library_path(res.user_icd_path, existing_lib) == 0 &&
		    paths_match(existing_lib, expected_vk)) {
			if (::unlink(res.user_icd_path.c_str()) == 0)
				res.user_icd_removed = true;
		}
		res.exit_code = 0;
		res.message   = "registered " + res.sdk_json_path + " (RADV not installed; no Vulkan ICD written)";
		return res;
	}

	/* Duplicate Vulkan ICD check against system icd.d directories. */
	std::string matching_sys_icd;
	for (const auto &dir : env.system_icd_dirs) {
		if (!is_safe_abs_path(dir))
			continue;
		const std::string cand = strip_trailing_slashes(dir) + "/macrdna_radeon_icd.json";
		std::string sys_lib;
		if (parse_icd_library_path(cand, sys_lib) == 0 &&
		    paths_match(sys_lib, assets.lib_vulkan)) {
			matching_sys_icd = cand;
			break;
		}
	}

	if (!matching_sys_icd.empty() && !opts.force) {
		res.duplicate_icd_skipped = true;
		res.system_icd_path       = matching_sys_icd;

		/* Remove redundant user ICD if it points to the same canonical library. */
		std::string existing_user_lib;
		if (parse_icd_library_path(res.user_icd_path, existing_user_lib) == 0 &&
		    paths_match(existing_user_lib, assets.lib_vulkan)) {
			if (::unlink(res.user_icd_path.c_str()) == 0)
				res.removed_redundant_user_icd = true;
		}
		res.exit_code = 0;
		res.message   = "registered " + res.sdk_json_path + "; Vulkan ICD already registered at " +
				matching_sys_icd;
		return res;
	}

	const std::string api_ver = read_staged_icd_api_version(assets.vk_icd);
	const std::string icd_text = format_vulkan_icd_json(api_ver, assets.lib_vulkan);
	rc = write_file_atomic_nofollow(res.user_icd_path, icd_text, &write_err);
	if (rc != 0) {
		res.exit_code = 1;
		res.message   = write_err;
		return res;
	}
	res.user_icd_written = true;
	res.exit_code        = 0;
	res.message          = "registered " + res.sdk_json_path + " and " + res.user_icd_path;
	return res;
}

SdkRegisterResult unregister_sdk(const InstallPaths &paths,
				 const SdkRegisterOptions &opts,
				 const SdkRegistrationEnv &env)
{
	SdkRegisterResult res;
	if (!is_safe_abs_path(env.home_dir)) {
		res.exit_code = 1;
		res.message   = "HOME directory is unset or invalid";
		return res;
	}

	const InstallPaths stable = resolve_stable_service_paths(paths);
	const std::string pref = strip_trailing_slashes(stable.root);
	const std::string expected_vk = expected_prefix_vk_lib(stable);
	const std::string home = strip_trailing_slashes(env.home_dir);
	res.sdk_json_path = home + kUserSdkRel;
	res.user_icd_path = home + kUserIcdRel;

	/* 1. Check and remove ~/.config/macrdna/sdk.json if owned. */
	{
		std::string parsed_pref;
		bool has_sv = false;
		int rc = parse_sdk_json_prefix(res.sdk_json_path, parsed_pref, has_sv);
		if (rc == 0) {
			const bool owned = opts.all ? has_sv : paths_match(parsed_pref, pref);
			if (owned) {
				if (::unlink(res.sdk_json_path.c_str()) == 0) {
					res.sdk_json_removed = true;
				} else if (errno != ENOENT) {
					res.exit_code = 1;
					res.message   = "failed to unlink " + res.sdk_json_path + ": " +
							std::strerror(errno);
					return res;
				}
			}
		}
	}

	/* 2. Check and remove ~/.local/share/vulkan/icd.d/macrdna_radeon_icd.json if owned. */
	{
		std::string parsed_lib;
		int rc = parse_icd_library_path(res.user_icd_path, parsed_lib);
		if (rc == 0) {
			const bool is_macrdna_vk = ends_with(parsed_lib, "/lib/libvulkan_radeon.dylib") ||
						   ends_with(parsed_lib, "/build/radv/lib/libvulkan_radeon.dylib");
			const bool owned = opts.all ? is_macrdna_vk : paths_match(parsed_lib, expected_vk);
			if (owned) {
				if (::unlink(res.user_icd_path.c_str()) == 0) {
					res.user_icd_removed = true;
				} else if (errno != ENOENT) {
					res.exit_code = 1;
					res.message   = "failed to unlink " + res.user_icd_path + ": " +
							std::strerror(errno);
					return res;
				}
			}
		}
	}

	res.exit_code = 0;
	if (res.sdk_json_removed || res.user_icd_removed)
		res.message = "removed macrdna user SDK registrations";
	else
		res.message = "no matching macrdna user SDK registrations found";
	return res;
}

int refresh_sdk_registration_if_present(const InstallPaths &paths,
					const SdkRegistrationEnv &env)
{
	if (paths.mode != LayoutMode::Installed || !is_safe_abs_path(env.home_dir))
		return 0;
	const InstallPaths stable = resolve_stable_service_paths(paths);
	const std::string user_sdk = strip_trailing_slashes(env.home_dir) + kUserSdkRel;
	std::string parsed_pref;
	bool has_sv = false;
	if (parse_sdk_json_prefix(user_sdk, parsed_pref, has_sv) != 0)
		return 0;
	if (!paths_match(parsed_pref, stable.root))
		return 0;
	SdkRegisterOptions opts;
	SdkRegisterResult res = register_sdk(stable, opts, env);
	return res.exit_code;
}

std::string format_sdk_info_json(const InstallPaths &paths,
				 const SdkRegistrationEnv &env,
				 const struct macrdna_telemetry_resp *live_telem,
				 const std::string &socket_override)
{
	const InstallPaths stable = resolve_stable_service_paths(paths);
	PrefixAssets assets = collect_prefix_assets(stable);
	if (!socket_override.empty())
		assets.socket = socket_override;
	const SdkDiscoveryStatus ds = inspect_sdk_discovery(stable, env);
	JsonValue root = build_sdk_json_object(assets);

	JsonValue disc = JsonValue::make_object();
	if (!ds.user_sdk_json.empty())
		disc["user_sdk_json"] = ds.user_sdk_json;
	if (!ds.system_sdk_json.empty())
		disc["system_sdk_json"] = ds.system_sdk_json;
	if (!ds.user_icd.empty())
		disc["user_icd"] = ds.user_icd;
	if (!ds.system_icd.empty())
		disc["system_icd"] = ds.system_icd;
	disc["sdk_json_matches_prefix"]   = ds.sdk_json_matches_prefix;
	disc["user_icd_matches_prefix"]   = ds.user_icd_matches_prefix;
	disc["system_icd_matches_prefix"] = ds.system_icd_matches_prefix;
	disc["duplicate_icd"]             = ds.duplicate_icd;
	root["discovery"]                 = std::move(disc);

	JsonValue daemon = JsonValue::make_object();
	daemon["online"] = (live_telem != nullptr);
	daemon["socket"] = assets.socket;
	if (live_telem != nullptr) {
		char name[sizeof(live_telem->product_name)];
		std::memcpy(name, live_telem->product_name, sizeof(name));
		name[sizeof(name) - 1u] = '\0';
		if (name[0] != '\0')
			daemon["product_name"] = std::string(name);
		char gfx_buf[32];
		if (macrdna_format_gfx_target(live_telem->gfx_target_version, gfx_buf, sizeof(gfx_buf)) == 0)
			daemon["gfx_target"] = std::string(gfx_buf);
		daemon["vram_total_bytes"] = static_cast<int64_t>(live_telem->vram_total_bytes);
	}
	root["daemon"] = std::move(daemon);

	JsonDumpsOptions opts;
	opts.indent = 2;
	return json_dumps_python(root, opts) + "\n";
}

std::string format_sdk_info_human(const InstallPaths &paths,
				  const SdkRegistrationEnv &env,
				  const struct macrdna_telemetry_resp *live_telem,
				  const std::string &socket_override)
{
	const InstallPaths stable = resolve_stable_service_paths(paths);
	PrefixAssets assets = collect_prefix_assets(stable);
	if (!socket_override.empty())
		assets.socket = socket_override;
	const SdkDiscoveryStatus ds = inspect_sdk_discovery(stable, env);
	std::ostringstream oss;
	oss << "macrdna SDK " << assets.version << "\n";
	oss << "  prefix:        " << assets.prefix << "\n";
	oss << "  socket:        " << assets.socket << "\n";
	if (!assets.pkgconfig_dir.empty())
		oss << "  pkgconfig_dir: " << assets.pkgconfig_dir << "\n";
	if (!assets.cmake_dir.empty())
		oss << "  cmake_dir:     " << assets.cmake_dir << "\n";
	if (!assets.vk_icd.empty())
		oss << "  vk_icd:        " << assets.vk_icd << "\n";
	if (!assets.rocm_path.empty())
		oss << "  rocm_path:     " << assets.rocm_path << "\n";
	if (!assets.hipcc.empty())
		oss << "  hipcc:         " << assets.hipcc << "\n";

	oss << "  libs:\n";
	auto emit_lib = [&](const char *label, const std::string &p) {
		if (!p.empty())
			oss << "    " << label << ": " << p << "\n";
	};
	emit_lib("vulkan", assets.lib_vulkan);
	emit_lib("hip", assets.lib_hip);
	emit_lib("hsa", assets.lib_hsa);
	emit_lib("drm", assets.lib_drm);
	emit_lib("drm_compat", assets.lib_drm_compat);
	emit_lib("metal", assets.lib_metal);

	oss << "  discovery:\n";
	oss << "    user_sdk_json:   " << (ds.user_sdk_json.empty() ? "(none)" : ds.user_sdk_json) << "\n";
	oss << "    system_sdk_json: " << (ds.system_sdk_json.empty() ? "(none)" : ds.system_sdk_json) << "\n";
	oss << "    user_icd:        " << (ds.user_icd.empty() ? "(none)" : ds.user_icd) << "\n";
	oss << "    system_icd:      " << (ds.system_icd.empty() ? "(none)" : ds.system_icd) << "\n";
	if (ds.duplicate_icd)
		oss << "    warning:         duplicate Vulkan ICD detected (run 'macrdna sdk register')\n";

	oss << "  daemon:\n";
	if (live_telem != nullptr) {
		char name[sizeof(live_telem->product_name)];
		std::memcpy(name, live_telem->product_name, sizeof(name));
		name[sizeof(name) - 1u] = '\0';
		char gfx_buf[32];
		const bool has_gfx =
			(macrdna_format_gfx_target(live_telem->gfx_target_version, gfx_buf, sizeof(gfx_buf)) == 0);
		oss << "    status: online (" << (name[0] ? name : "AMD GPU");
		if (has_gfx)
			oss << ", " << gfx_buf;
		oss << ", " << (live_telem->vram_total_bytes / (1024ull * 1024ull * 1024ull)) << " GiB VRAM)\n";
	} else {
		oss << "    status: offline\n";
	}
	return oss.str();
}

std::string format_sdk_env_sh(const InstallPaths &paths)
{
	std::string out;
	std::string prefix = paths.root;
	std::string pc_dir = (paths.mode == LayoutMode::Installed)
				 ? (paths.lib_dir + "/pkgconfig")
				 : (paths.root + "/build/libdrm-mlg/lib/pkgconfig");
	std::string vk_icd  = find_vulkan_icd(paths);
	std::string rocm    = paths.rocm_sysroot;
	std::string hip_lib = find_hip_library(paths);
	std::string hsa_lib = find_hsa_library(paths);

	out += "export MACRDNA_HOME=" + sh_quote(prefix) + "\n";
	out += "export MACRDNA_SOCKET=" + sh_quote(default_socket_path()) + "\n";
	out += "export PKG_CONFIG_PATH=" + sh_quote(pc_dir) + "${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}\n";
	out += "export CMAKE_PREFIX_PATH=" + sh_quote(prefix) + "${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}\n";
	if (!vk_icd.empty())
		out += "export VK_ICD_FILENAMES=" + sh_quote(vk_icd) + "\n";
	if (!rocm.empty())
		out += "export ROCM_PATH=" + sh_quote(rocm) + "\n";
	if (!hip_lib.empty())
		out += "export MACRDNA_HIP_LIB=" + sh_quote(hip_lib) + "\n";
	if (!hsa_lib.empty())
		out += "export MACRDNA_HSA_LIB=" + sh_quote(hsa_lib) + "\n";
	return out;
}

int cmd_sdk(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_sdk_usage();
		return 0;
	}
	const std::string &sub = args[0];
	if (sub == "prefix") {
		std::printf("%s\n", paths.root.c_str());
		return 0;
	}
	if (sub == "env") {
		std::string s = format_sdk_env_sh(paths);
		std::fwrite(s.data(), 1u, s.size(), stdout);
		return 0;
	}
	if (sub == "info") {
		bool json_out = false;
		std::string sock = default_socket_path();
		for (size_t i = 1u; i < args.size(); ++i) {
			if (args[i] == "--json") {
				json_out = true;
			} else if (args[i] == "--socket") {
				if (i + 1u >= args.size() || args[i + 1u].empty()) {
					std::fprintf(stderr, "macrdna sdk info: --socket requires a path\n");
					return 2;
				}
				sock = args[++i];
			} else if (args[i] == "-h" || args[i] == "--help") {
				std::printf("Usage: macrdna sdk info [--json] [--socket PATH]\n");
				return 0;
			} else {
				std::fprintf(stderr, "macrdna sdk info: unknown option '%s'\n", args[i].c_str());
				return 2;
			}
		}
		struct macrdna_telemetry_resp telem{};
		const bool live = (probe_macrdnad(sock, &telem, 500) == 0);
		const SdkRegistrationEnv env = make_default_sdk_registration_env();
		std::string out = json_out
					  ? format_sdk_info_json(paths, env, live ? &telem : nullptr, sock)
					  : format_sdk_info_human(paths, env, live ? &telem : nullptr, sock);
		std::fwrite(out.data(), 1u, out.size(), stdout);
		return 0;
	}
	if (sub == "register") {
		SdkRegisterOptions opts;
		for (size_t i = 1u; i < args.size(); ++i) {
			if (args[i] == "--no-vulkan") {
				opts.no_vulkan = true;
			} else if (args[i] == "--force") {
				opts.force = true;
			} else if (args[i] == "-h" || args[i] == "--help") {
				std::printf("Usage: macrdna sdk register [--no-vulkan] [--force]\n");
				return 0;
			} else {
				std::fprintf(stderr, "macrdna sdk register: unknown option '%s'\n", args[i].c_str());
				return 2;
			}
		}
		SdkRegisterResult res = register_sdk(paths, opts, make_default_sdk_registration_env());
		if (res.exit_code != 0) {
			std::fprintf(stderr, "macrdna sdk register: %s\n", res.message.c_str());
			return res.exit_code;
		}
		std::printf("macrdna sdk register: %s\n", res.message.c_str());
		if (res.removed_redundant_user_icd) {
			std::printf("  removed redundant user ICD %s (covered by %s)\n",
				    res.user_icd_path.c_str(), res.system_icd_path.c_str());
		}
		return 0;
	}
	if (sub == "unregister") {
		SdkRegisterOptions opts;
		for (size_t i = 1u; i < args.size(); ++i) {
			if (args[i] == "--all") {
				opts.all = true;
			} else if (args[i] == "-h" || args[i] == "--help") {
				std::printf("Usage: macrdna sdk unregister [--all]\n");
				return 0;
			} else {
				std::fprintf(stderr, "macrdna sdk unregister: unknown option '%s'\n", args[i].c_str());
				return 2;
			}
		}
		SdkRegisterResult res = unregister_sdk(paths, opts, make_default_sdk_registration_env());
		if (res.exit_code != 0) {
			std::fprintf(stderr, "macrdna sdk unregister: %s\n", res.message.c_str());
			return res.exit_code;
		}
		std::printf("macrdna sdk unregister: %s\n", res.message.c_str());
		return 0;
	}

	std::fprintf(stderr,
		     "macrdna sdk: unknown subcommand '%s' (expected prefix, env, info, register, or unregister)\n",
		     sub.c_str());
	return 2;
}

} /* namespace macrdna::cli */
