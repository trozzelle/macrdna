/*
 * macrdna CLI: src/cli/macrdna_uninstall.h
 *
 * Safe, install-method-aware uninstaller (`macrdna uninstall`) for macOS .pkg
 * (/opt/macrdna + /etc/paths.d/macrdna), user-prefix (~/.local/macrdna), and
 * Homebrew installations. Never auto-removes TinyGPU.app (DriverKit extension).
 */
#ifndef MACRDNA_CLI_UNINSTALL_H
#define MACRDNA_CLI_UNINSTALL_H

#include "cli/macrdna_paths.h"
#include "cli/macrdna_sdk.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace macrdna::cli {

enum class InstallOrigin : uint8_t {
	InTree   = 0,
	Homebrew = 1,
	MacosPkg = 2,
	Prefix   = 3,
};

struct UninstallOptions {
	bool assume_yes = false;
	bool purge      = false;
	bool dry_run    = false;
	bool show_help  = false;
};

struct UninstallHooks {
	std::function<bool()> is_stdin_tty;
	std::function<bool(const std::string &prompt, bool default_yes)> confirm;
	std::function<bool(const std::string &path)> path_exists;
	std::function<bool(const std::string &path)> is_dir_writable;
	std::function<bool(const std::string &pkg_id)> pkg_receipt_exists;
	std::function<int(const InstallPaths &paths)> uninstall_service;
	std::function<int(const std::vector<std::string> &argv)> run_cmd;
	std::function<int(const std::string &path)> remove_path_tree;
	std::function<int(const std::string &link_path)> unlink_file;
	std::function<std::string(const std::string &link_path)> read_symlink;
	std::function<std::string()> home_dir;
	std::function<uint32_t()> effective_uid;
	std::function<bool()> is_under_sudo;
	std::function<SdkRegistrationEnv()> sdk_env;
	std::function<std::vector<std::string>(const std::string &prefix)> collect_pkg_registrations;
	FILE *out = stdout;
	FILE *err = stderr;
};

struct UninstallResult {
	int           exit_code         = 0;
	InstallOrigin origin            = InstallOrigin::Prefix;
	bool          service_removed   = false;
	bool          prefix_removed    = false;
	bool          pkg_forgotten     = false;
	bool          user_data_purged  = false;
	bool          registrations_removed = false;
};

/* Parse CLI flags for `macrdna uninstall`. Returns 0 on success or -EINVAL on bad args. */
int parse_uninstall_args(const std::vector<std::string> &args,
			 UninstallOptions &opts,
			 std::string &err);

/* Classify installation origin from resolved paths and optional pkgutil receipt check. */
InstallOrigin detect_install_origin(const InstallPaths &paths,
				    const UninstallHooks &hooks);

/* Returns true iff `prefix` is a safe dedicated macrdna prefix (never /, /opt, /usr, $HOME, etc.). */
bool is_safe_uninstall_prefix(const std::string &prefix, const std::string &home);
/* Collect owned .pkg system discovery registrations (Vulkan ICD, pkg-config, CMake, sdk.json). */
std::vector<std::string> collect_owned_pkg_registrations(const std::string &prefix,
							 const std::string &sys_root = {});


UninstallHooks make_default_uninstall_hooks();

UninstallResult run_uninstall(const InstallPaths &paths,
			      const UninstallOptions &opts,
			      const UninstallHooks &hooks);

int cmd_uninstall(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_UNINSTALL_H */
