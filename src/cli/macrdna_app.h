/*
 * macrdna CLI: src/cli/macrdna_app.h
 *
 * Opt-in application recipe manager (`macrdna app list|install|run|serve|bench|remove`)
 * for isolated apps built strictly on top of the installed macrdna SDK prefix.
 */
#ifndef MACRDNA_CLI_APP_H
#define MACRDNA_CLI_APP_H

#include "cli/macrdna_paths.h"

#include <string>
#include <vector>

namespace macrdna::cli {

struct AppRecipeInfo {
	const char *name;
	const char *description;
	const char *sentinel_bin;
};

const std::vector<AppRecipeInfo> &known_app_recipes();
bool is_known_app_recipe(const std::string &name);

/* Locate recipes/<name> directory (installed libexec/macrdna/recipes or in-tree recipes/). */
std::string find_app_recipe_dir(const InstallPaths &paths, const std::string &app_name);

/* Returns true iff <prefix>/apps/<name>/bin/<sentinel_bin> exists and is executable. */
bool is_app_installed(const InstallPaths &paths, const std::string &app_name);

/* Safely remove <prefix>/apps/<name> without touching any SDK files. */
int remove_app_from_prefix(const InstallPaths &paths, const std::string &app_name, std::string *err = nullptr);

/* CLI handler: `macrdna app <list|install|run|serve|bench|remove> ...` */
int cmd_app(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_APP_H */
