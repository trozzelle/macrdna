/*
 * macrdna CLI: src/cli/macrdna_app.cpp
 */
#include "cli/macrdna_app.h"
#include "cli/json.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace macrdna::cli {
namespace {

bool file_executable(const std::string &p)
{
	return !p.empty() && ::access(p.c_str(), X_OK) == 0;
}

bool dir_exists(const std::string &p)
{
	struct stat st {};
	return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void print_app_usage()
{
	std::printf(
		"Usage: macrdna app <subcommand> [app] [args...]\n"
		"\n"
		"Subcommands:\n"
		"  list [--json]                List available opt-in recipes and install status\n"
		"  install <app> [flags...]     Build & install recipe into <prefix>/apps/<app>/\n"
		"  run     <app> [args...]      Run an installed recipe app via macrdna exec\n"
		"  serve   <app> [args...]      Start an installed recipe server (llama, loom)\n"
		"  bench   <app> [args...]      Run recipe benchmark (llama)\n"
		"  remove  <app>                Remove <prefix>/apps/<app>/ without touching SDK\n"
		"\n"
		"Known apps: llama, sd, loom, gaming\n");
}

int exec_script(const std::string &script, const std::vector<std::string> &argv_args)
{
	if (!file_executable(script)) {
		std::fprintf(stderr, "macrdna app: recipe script not found or not executable: %s\n",
			     script.c_str());
		return 127;
	}
	std::vector<char *> cargv;
	cargv.reserve(argv_args.size() + 2u);
	cargv.push_back(const_cast<char *>(script.c_str()));
	for (const auto &a : argv_args)
		cargv.push_back(const_cast<char *>(a.c_str()));
	cargv.push_back(nullptr);
	::execv(script.c_str(), cargv.data());
	std::fprintf(stderr, "macrdna app: failed to exec %s: %s\n",
		     script.c_str(), std::strerror(errno));
	return 127;
}

} /* namespace */

const std::vector<AppRecipeInfo> &known_app_recipes()
{
	static const std::vector<AppRecipeInfo> kApps = {
		{"llama", "llama.cpp over Mesa RADV Vulkan (with optional Vulkan0,MTL0 split)",
	         "llama-bench"},
		{"sd", "stable-diffusion.cpp over Mesa RADV Vulkan", "sd-cli"},
		{"loom", "ROCm/hrx-system loom-serve & amdf-info over libmlg_drm", "amdf-info"},
		{"gaming",
	         "DXVK + vkd3d-proton launcher for CrossOver/Wine (Rosetta 2 & arm64 WoW64)",
	         "macrdna-wine"},
	};
	return kApps;
}

bool is_known_app_recipe(const std::string &name)
{
	for (const auto &a : known_app_recipes()) {
		if (name == a.name)
			return true;
	}
	return false;
}

std::string find_app_recipe_dir(const InstallPaths &paths, const std::string &app_name)
{
	if (!is_known_app_recipe(app_name))
		return "";
	std::string installed = paths.libexec_dir + "/recipes/" + app_name;
	if (dir_exists(installed))
		return installed;
	std::string in_tree = paths.root + "/recipes/" + app_name;
	if (dir_exists(in_tree))
		return in_tree;
	InstallManifest m;
	if (!paths.manifest_path.empty() && load_install_manifest(paths.manifest_path, m) == 0 &&
	    !m.source_root.empty()) {
		std::string from_src = m.source_root + "/recipes/" + app_name;
		if (dir_exists(from_src))
			return from_src;
	}
	return "";
}

bool is_app_installed(const InstallPaths &paths, const std::string &app_name)
{
	for (const auto &a : known_app_recipes()) {
		if (app_name == a.name) {
			std::string bin = paths.root + "/apps/" + app_name + "/bin/" + a.sentinel_bin;
			return file_executable(bin);
		}
	}
	return false;
}

int remove_app_from_prefix(const InstallPaths &paths, const std::string &app_name, std::string *err)
{
	if (!is_known_app_recipe(app_name)) {
		if (err)
			*err = "unknown app recipe: '" + app_name + "'";
		return -EINVAL;
	}
	std::string app_dir = paths.root + "/apps/" + app_name;
	std::error_code ec;
	if (!fs::exists(app_dir, ec)) {
		return 0;
	}
	fs::remove_all(app_dir, ec);
	if (ec) {
		if (err)
			*err = "failed to remove " + app_dir + ": " + ec.message();
		return -EIO;
	}
	return 0;
}

int cmd_app(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_app_usage();
		return 0;
	}

	const std::string &sub = args[0];
	if (sub == "list") {
		bool want_json = false;
		for (size_t i = 1u; i < args.size(); ++i) {
			if (args[i] == "--json")
				want_json = true;
			else if (args[i] == "-h" || args[i] == "--help") {
				print_app_usage();
				return 0;
			}
		}
		if (want_json) {
			JsonValue::Array arr;
			for (const auto &a : known_app_recipes()) {
				JsonValue::Object obj;
				obj["name"] = JsonValue(std::string(a.name));
				obj["description"] = JsonValue(std::string(a.description));
				obj["installed"] = JsonValue(is_app_installed(paths, a.name));
				obj["recipe_dir"] = JsonValue(find_app_recipe_dir(paths, a.name));
				arr.push_back(JsonValue(std::move(obj)));
			}
			JsonValue::Object root;
			root["prefix"] = JsonValue(paths.root);
			root["apps"] = JsonValue(std::move(arr));
			std::printf("%s\n", json_stringify(JsonValue(std::move(root))).c_str());
			return 0;
		}
		std::printf("Opt-in app recipes (prefix: %s):\n", paths.root.c_str());
		for (const auto &a : known_app_recipes()) {
			bool inst = is_app_installed(paths, a.name);
			std::printf("  %-8s %-15s %s\n", a.name, inst ? "[installed]" : "[not installed]",
				    a.description);
		}
		return 0;
	}

	if (args.size() < 2u) {
		std::fprintf(stderr,
		             "macrdna app %s: missing <app> name (expected llama, sd, loom, or "
		             "gaming)\n",
		             sub.c_str());
		return 2;
	}
	const std::string &app = args[1];
	if (!is_known_app_recipe(app)) {
		std::fprintf(
			stderr,
			"macrdna app: unknown app '%s' (expected llama, sd, loom, or gaming)\n",
			app.c_str());
		return 2;
	}

	if (sub == "remove") {
		std::string err;
		int rc = remove_app_from_prefix(paths, app, &err);
		if (rc != 0) {
			std::fprintf(stderr, "macrdna app remove: %s\n", err.c_str());
			return 1;
		}
		std::printf("Removed app '%s' from %s/apps/%s\n", app.c_str(), paths.root.c_str(), app.c_str());
		return 0;
	}

	std::string recipe_dir = find_app_recipe_dir(paths, app);
	if (recipe_dir.empty()) {
		std::fprintf(stderr, "macrdna app: recipe directory for '%s' not found under %s\n",
			     app.c_str(), paths.root.c_str());
		return 1;
	}

	if (sub == "install") {
		std::vector<std::string> pass;
		pass.push_back("--prefix");
		pass.push_back(paths.root);
		for (size_t i = 2u; i < args.size(); ++i)
			pass.push_back(args[i]);
		return exec_script(recipe_dir + "/install.sh", pass);
	}

	if (sub == "bench" && app != "llama") {
		std::fprintf(stderr, "macrdna app bench: '%s' does not provide a bench subcommand (supported: llama)\n",
			     app.c_str());
		return 2;
	}
	if (sub == "serve" && app == "gaming") {
		std::fprintf(stderr, "macrdna app serve: 'gaming' does not provide a serve "
		                     "subcommand (use: macrdna app run gaming)\n");
		return 2;
	}
	if (sub == "run" || sub == "serve" || sub == "bench") {
		bool asking_help = false;
		for (size_t i = 2u; i < args.size(); ++i) {
			if (args[i] == "-h" || args[i] == "--help") {
				asking_help = true;
				break;
			}
			if (args[i] == "--")
				break;
		}
		if (!asking_help && !is_app_installed(paths, app)) {
			std::fprintf(stderr,
				     "macrdna app %s: '%s' is not installed in %s/apps/%s.\n"
				     "Install it first with: macrdna app install %s\n",
				     sub.c_str(), app.c_str(), paths.root.c_str(), app.c_str(), app.c_str());
			return 1;
		}
		std::vector<std::string> pass;
		pass.push_back(sub);
		for (size_t i = 2u; i < args.size(); ++i) {
			if (i == 2u && args[i] == "--")
				continue;
			pass.push_back(args[i]);
		}
		::setenv("MACRDNA_HOME", paths.root.c_str(), 0);
		return exec_script(recipe_dir + "/run.sh", pass);
	}

	std::fprintf(stderr, "macrdna app: unknown subcommand '%s'\n", sub.c_str());
	return 2;
}

} /* namespace macrdna::cli */
