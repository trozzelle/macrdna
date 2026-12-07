/*
 * macrdna CLI: src/cli/macrdna_runtime.h
 *
 * Post-install optional runtime manager (hip, hsa, radv, llama-vulkan,
 * loom-serve, dock-agent) tracked in <prefix>/share/macrdna/install.json, plus
 * tinygpu (pinned, signature-verified Apple-signed TinyGPU.app download, detected
 * from the app bundle rather than the manifest).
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

/* Remove files tracked under runtime `name` in manifest (refuses unsafe paths). */
int remove_runtime_from_prefix(const std::string &prefix,
			       const std::string &manifest_path,
			       const std::string &name,
			       std::string *err = nullptr);

/* CLI handler: `macrdna runtime <list|install|remove> ...` */
int cmd_runtime(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_RUNTIME_H */
