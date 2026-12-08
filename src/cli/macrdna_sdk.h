/*
 * macrdna CLI: src/cli/macrdna_sdk.h
 *
 * SDK discovery and system registration (`macrdna sdk prefix|env|info|register|unregister`)
 * for downstream C/C++/Rust/Python/CMake/pkg-config/Vulkan/HIP/HSA consumers.
 */
#ifndef MACRDNA_CLI_SDK_H
#define MACRDNA_CLI_SDK_H

#include "cli/macrdna_paths.h"
#include "macrdna_wire.h"

#include <string>
#include <vector>

namespace macrdna::cli {

struct SdkRegistrationEnv {
	std::string              home_dir;
	std::vector<std::string> system_icd_dirs;
	std::string              system_sdk_json;
};

struct SdkRegisterOptions {
	bool no_vulkan = false;
	bool force     = false;
	bool all       = false;
	bool json      = false;
};

struct SdkRegisterResult {
	int         exit_code                  = 0;
	bool        sdk_json_written           = false;
	bool        user_icd_written           = false;
	bool        duplicate_icd_skipped      = false;
	bool        removed_redundant_user_icd = false;
	bool        sdk_json_removed           = false;
	bool        user_icd_removed           = false;
	std::string sdk_json_path;
	std::string user_icd_path;
	std::string system_icd_path;
	std::string message;
};

struct SdkDiscoveryStatus {
	std::string user_sdk_json;
	std::string system_sdk_json;
	std::string user_icd;
	std::string system_icd;
	bool        user_icd_matches_prefix   = false;
	bool        system_icd_matches_prefix = false;
	bool        duplicate_icd             = false;
	bool        sdk_json_matches_prefix   = false;
};

SdkRegistrationEnv make_default_sdk_registration_env();

SdkDiscoveryStatus inspect_sdk_discovery(const InstallPaths &paths,
					 const SdkRegistrationEnv &env);

SdkRegisterResult register_sdk(const InstallPaths &paths,
			       const SdkRegisterOptions &opts,
			       const SdkRegistrationEnv &env);

SdkRegisterResult unregister_sdk(const InstallPaths &paths,
				 const SdkRegisterOptions &opts,
				 const SdkRegistrationEnv &env);

int refresh_sdk_registration_if_present(const InstallPaths &paths,
					const SdkRegistrationEnv &env);

std::string format_sdk_info_json(const InstallPaths &paths,
				 const SdkRegistrationEnv &env,
				 const struct macrdna_telemetry_resp *live_telem,
				 const std::string &socket_override = {});

std::string format_sdk_info_human(const InstallPaths &paths,
				  const SdkRegistrationEnv &env,
				  const struct macrdna_telemetry_resp *live_telem,
				  const std::string &socket_override = {});

/* Format shell export lines for PKG_CONFIG_PATH, CMAKE_PREFIX_PATH, VK_ICD_FILENAMES, ROCM_PATH, etc. */
std::string format_sdk_env_sh(const InstallPaths &paths);

/* CLI handler: `macrdna sdk <prefix|env|info|register|unregister>` */
int cmd_sdk(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_SDK_H */
