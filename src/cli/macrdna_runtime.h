/*
 * macrdna CLI: src/cli/macrdna_runtime.h
 *
 * Post-install optional runtime manager (hip, hsa, radv, firmware-all, tinygpu)
 * tracked in <prefix>/share/macrdna/install.json, plus self-contained installers
 * for tinygpu (pinned, signature-verified Apple-signed TinyGPU.app download) and
 * firmware-all (pinned linux-firmware amdgpu/ microcode in user data dir).
 */
#ifndef MACRDNA_CLI_RUNTIME_H
#define MACRDNA_CLI_RUNTIME_H

#include "cli/macrdna_paths.h"

#include <string>
#include <vector>

namespace macrdna::cli {

struct RuntimeCatalogEntry {
	const char *name;
	const char *description;
	const char *brew_deps;
};

/* Catalog of optional compatibility stacks managed by `macrdna runtime`. */
const std::vector<RuntimeCatalogEntry> &known_optional_runtimes();

/* Returns true iff `name` is one of the known optional runtimes. */
bool is_known_runtime(const std::string &name);

/* Format runtime status list as JSON or human-readable text. */
std::string format_runtime_list_json(const InstallPaths &paths, const InstallManifest *manifest);
std::string format_runtime_list_text(const InstallPaths &paths, const InstallManifest *manifest);

/* User-level amdgpu firmware directory ($XDG_DATA_HOME/macrdna/firmware/amdgpu or
 * $HOME/.local/share/macrdna/firmware/amdgpu), or "" if neither env var is absolute. */
std::string user_firmware_dir();

/* Returns true iff user-installed firmware-all metadata + amdgpu/ directory exist. */
bool user_firmware_all_installed(std::string *version_out = nullptr,
                                 size_t *file_count_out = nullptr);

struct FirmwareLockEntry {
	const char *rel_path;
	const char *sha256;
	uint64_t size_bytes;
};

/* Verify regular files under repo_root against expected SHA-256 + byte size entries. */
int verify_firmware_lock_entries(const std::string &repo_root, const FirmwareLockEntry *entries,
                                 size_t entry_count, std::string *err = nullptr);

/* Atomically stage regular .bin files + WHENCE + LICENSE.amdgpu from src_repo_root
 * into dest_fw_root/amdgpu and write dest_fw_root/firmware-all.json. */
int stage_firmware_amdgpu_dir(const std::string &src_repo_root, const std::string &dest_fw_root,
                              const std::string &version, const std::string &commit,
                              size_t *bin_count_out = nullptr, std::string *err = nullptr);

/* Remove user-installed firmware-all (~/.local/share/macrdna/firmware/amdgpu + metadata).
 * Returns 0 on success, -ENOENT if not installed, or negative errno on failure. */
int remove_user_firmware_all(std::string *err = nullptr);

/* Remove files tracked under runtime `name` in manifest (refuses unsafe paths). */
int remove_runtime_from_prefix(const std::string &prefix,
			       const std::string &manifest_path,
			       const std::string &name,
			       std::string *err = nullptr);

/* CLI handler: `macrdna runtime <list|install|remove> ...` */
int cmd_runtime(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_RUNTIME_H */
