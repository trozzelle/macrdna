/*
 * macrdna CLI: src/cli/macrdna_sdk.h
 *
 * SDK discovery helper (`macrdna sdk prefix|env`) for downstream C/C++/CMake/
 * pkg-config/Vulkan/HIP consumers.
 */
#ifndef MACRDNA_CLI_SDK_H
#define MACRDNA_CLI_SDK_H

#include "cli/macrdna_paths.h"

#include <string>
#include <vector>

namespace macrdna::cli {

/* Format shell export lines for PKG_CONFIG_PATH, CMAKE_PREFIX_PATH, VK_ICD_FILENAMES, ROCM_PATH, etc. */
std::string format_sdk_env_sh(const InstallPaths &paths);

/* CLI handler: `macrdna sdk <prefix|env>` */
int cmd_sdk(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_SDK_H */
