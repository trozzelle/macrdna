/*
 * macrdna CLI: src/cli/macrdna_main.cpp
 *
 * Unified native C++20 entrypoint (`macrdna <command> [args...]`) for the
 * zero-SIP AMD RDNA userspace driver, multi-runtime SDK, and opt-in app recipes.
 */

#include "cli/json.h"
#include "cli/macrdna_app.h"
#include "cli/macrdna_daemon_check.h"
#include "cli/macrdna_display.h"
#include "cli/macrdna_doctor.h"
#include "cli/macrdna_gpu.h"
#include "cli/macrdna_hipcc.h"
#include "cli/macrdna_paths.h"
#include "cli/macrdna_power.h"
#include "cli/macrdna_runtime.h"
#include "cli/macrdna_sdk.h"
#include "cli/macrdna_service.h"
#include "cli/macrdna_setup.h"
#include "cli/macrdna_uninstall.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef MACRDNA_VERSION
#define MACRDNA_VERSION "0.1.0"
#endif
#ifndef MACRDNA_BUILD_ID
#define MACRDNA_BUILD_ID "unknown"
#endif

namespace macrdna::cli {
namespace {

bool is_readable_regular_file(const std::string &p)
{
	struct stat st;
	return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
	       ::access(p.c_str(), R_OK) == 0;
}

/*
 * SDK prefix that `macrdna runtime install` / `macrdna app install` target when
 * running from a source tree: $MACRDNA_HOME, else $HOME/.local/macrdna.
 * Empty when neither is available.
 */
std::string target_sdk_prefix()
{
	const char *home_override = std::getenv("MACRDNA_HOME");
	if (home_override && home_override[0] != '\0')
		return home_override;
	const char *home = std::getenv("HOME");
	if (home && home[0] != '\0')
		return std::string(home) + "/.local/macrdna";
	return {};
}

void print_usage()
{
	std::printf(
		"macrdna — zero-SIP userspace AMD RDNA driver, multi-runtime SDK & app recipes for "
		"macOS\n"
		"\n"
		"Usage: macrdna <command> [args...]\n"
		"\n"
		"Daemon, Hardware & Operations:\n"
		"  setup   [options]              Guided first-run setup (TinyGPU.app, GPU check, "
		"service)\n"
		"  uninstall [options]            Remove macrdna cleanly (.pkg, Homebrew guidance, "
		"or prefix)\n"
		"  daemon  [flags...]             Run macrdnad userspace GPU daemon in foreground\n"
		"  status  [flags...]             Show live GPU sensors, VRAM, DART & clients "
		"(alias: stat)\n"
		"  doctor  [--json]               Verify SIP, TinyGPU.app, PCIe/TB5, firmware, "
		"macrdnad, and prefix\n"
		"  power   [show|set|reset] ...   View or set GPU power cap and OverDrive "
		"fan/acoustic limits\n"
		"  display <status|probe|...>     Inspect or drive monitors attached to the AMD "
		"GPU\n"
		"  gpu     <status|run|submit|...> Schedule Metal & AMD GPU workloads (FIFO + "
		"auto-yield)\n"
		"  service <install|status|...>   Manage macOS launchd LaunchAgents\n"
		"  logs    [service] [-n N] [-f]  View LaunchAgent logs under "
		"~/Library/Logs/macrdna\n"
		"\n"
		"Runtimes & SDK:\n"
		"  runtime <list|install|remove>  Manage runtimes (tinygpu, hip, radv, hsa, "
		"firmware-all)\n"
		"  hipcc   [args...]              Compile AMDGPU HSACO kernels locally via LLVM + "
		"ROCm sysroot\n"
		"  exec    <vulkan|hip|hsa> -- <cmd...>\n"
		"                                 Run an external command with macrdna runtime env "
		"configured\n"
		"  sdk     <prefix|env|info|register|unregister>\n"
		"                                 Inspect SDK paths/status or manage Vulkan & "
		"sdk.json discovery\n"
		"\n"
		"Opt-In App Recipes:\n"
		"  app     <list|install|run|serve|bench|remove> <llama|sd|loom|gaming> [args...]\n"
		"                                 Install and run isolated apps on top of the SDK "
		"prefix\n"
		"  gaming  <install|bottle|run|bench> [args...]\n"
		"                                 Shortcut for the gaming recipe (install, "
		"CrossOver bottles, run, bench)\n"
		"\n"
		"Info:\n"
		"  version [--json]               Print version, build ID, install prefix, and "
		"installed runtimes\n"
		"\n"
		"Run `macrdna <command> --help` for command-specific options.\n");
}

int exec_binary(const std::string &bin_path, const std::vector<std::string> &args)
{
	if (::access(bin_path.c_str(), X_OK) != 0) {
		std::fprintf(stderr, "macrdna: executable not found or not executable: %s\n",
			     bin_path.c_str());
		return 127;
	}
	std::vector<char *> cargv;
	cargv.reserve(args.size() + 2u);
	cargv.push_back(const_cast<char *>(bin_path.c_str()));
	for (const auto &a : args)
		cargv.push_back(const_cast<char *>(a.c_str()));
	cargv.push_back(nullptr);
	::execv(bin_path.c_str(), cargv.data());
	std::fprintf(stderr, "macrdna: failed to exec %s: %s\n",
		     bin_path.c_str(), std::strerror(errno));
	return 127;
}

void print_exec_usage()
{
	std::printf(
		"Usage: macrdna exec <vulkan|hip|hsa|drm> [options] -- <command> [args...]\n"
		"\n"
		"Vulkan options (before --):\n"
		"  --output <DP-1|auto>   Present directly on an AMD GPU display connector "
		"(MLG_WSI_OUTPUT)\n"
		"  --mode <fullscreen|windowed>\n"
		"                         Force direct-scanout presentation mode (MLG_WSI_MODE)\n");
}

int cmd_exec(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_exec_usage();
		return 0;
	}
	const std::string &rt = args[0];
	std::string wsi_output;
	std::string wsi_mode;
	size_t cmd_idx = 1u;
	while (cmd_idx < args.size()) {
		if (args[cmd_idx] == "--") {
			++cmd_idx;
			break;
		}
		if (args[cmd_idx] == "-h" || args[cmd_idx] == "--help") {
			print_exec_usage();
			return 0;
		}
		if (rt == "vulkan" && args[cmd_idx] == "--output") {
			if (cmd_idx + 1u >= args.size()) {
				std::fprintf(stderr, "macrdna exec vulkan: --output requires a "
				                     "connector name\n");
				return 2;
			}
			const std::string &conn = args[cmd_idx + 1u];
			if (conn.empty() || conn[0] == '-') {
				std::fprintf(stderr,
				             "macrdna exec vulkan: --output requires a connector "
				             "name (got '%s')\n",
				             conn.c_str());
				return 2;
			}
			if (conn.size() >= MACRDNA_SCANOUT_NAME_BYTES) {
				std::fprintf(stderr,
				             "macrdna exec vulkan: --output connector name is too "
				             "long (max %u characters)\n",
				             MACRDNA_SCANOUT_NAME_BYTES - 1u);
				return 2;
			}
			wsi_output = conn;
			cmd_idx += 2u;
			continue;
		}
		if (rt == "vulkan" && args[cmd_idx] == "--mode") {
			if (cmd_idx + 1u >= args.size()) {
				std::fprintf(stderr, "macrdna exec vulkan: --mode requires "
				                     "fullscreen or windowed\n");
				return 2;
			}
			wsi_mode = args[cmd_idx + 1u];
			if (wsi_mode != "fullscreen" && wsi_mode != "windowed") {
				std::fprintf(stderr,
				             "macrdna exec vulkan: invalid --mode '%s' (expected "
				             "fullscreen or windowed)\n",
				             wsi_mode.c_str());
				return 2;
			}
			cmd_idx += 2u;
			continue;
		}
		if (!args[cmd_idx].empty() && args[cmd_idx][0] == '-') {
			std::fprintf(stderr,
			             "macrdna exec %s: unknown option '%s' (run `macrdna exec "
			             "--help`)\n",
			             rt.c_str(), args[cmd_idx].c_str());
			return 2;
		}
		break;
	}
	if (cmd_idx >= args.size()) {
		std::fprintf(stderr, "macrdna exec: missing command after '%s'\n", rt.c_str());
		return 2;
	}

	/* Capture caller's MACRDNA_HOME / ~/.local/macrdna target before defaulting MACRDNA_HOME. */
	const std::string target_prefix =
		(paths.mode == LayoutMode::InTree) ? target_sdk_prefix() : std::string{};

	::setenv("MACRDNA_SOCKET", default_socket_path().c_str(), 0);
	::setenv("MACRDNA_HOME", paths.root.c_str(), 0);

	if (rt == "vulkan") {
		std::string icd = find_vulkan_icd(paths);
		if (icd.empty() && !target_prefix.empty() &&
		    is_readable_regular_file(target_prefix + "/share/vulkan/icd.d/radeon_icd.json"))
			icd = target_prefix + "/share/vulkan/icd.d/radeon_icd.json";
		if (icd.empty()) {
			std::fprintf(stderr,
				     "macrdna exec vulkan: Mesa RADV ICD not found.\n"
				     "Install it with: macrdna runtime install radv\n");
			return 1;
		}
		::setenv("VK_ICD_FILENAMES", icd.c_str(), 0);
		::setenv("VK_DRIVER_FILES", icd.c_str(), 0);
		if (!wsi_output.empty())
			::setenv("MLG_WSI_OUTPUT", wsi_output.c_str(), 1);
		if (!wsi_mode.empty())
			::setenv("MLG_WSI_MODE", wsi_mode.c_str(), 1);
		/*
		 * Point SDL2/SDL3 apps at the Khronos Vulkan loader so bundled MoltenVK is
		 * bypassed. Prefer the universal arm64 + x86_64 loader staged by the gaming
		 * recipe so Rosetta 2 and Wine x86_64 processes load the same library.
		 */
		if (!std::getenv("SDL_VULKAN_LIBRARY")) {
			std::vector<std::string> loader_candidates;
			auto add_loader_dir = [&](const std::string &dir, const char *rel) {
				if (!dir.empty())
					loader_candidates.push_back(dir + rel);
			};
			add_loader_dir(paths.root, "/apps/gaming/lib/libvulkan.1.dylib");
			add_loader_dir(paths.lib_dir, "/libvulkan.1.dylib");
			if (!target_prefix.empty()) {
				add_loader_dir(target_prefix, "/apps/gaming/lib/libvulkan.1.dylib");
				add_loader_dir(target_prefix, "/lib/libvulkan.1.dylib");
			}
			loader_candidates.push_back("/opt/homebrew/lib/libvulkan.1.dylib");
			loader_candidates.push_back("/usr/local/lib/libvulkan.1.dylib");
			for (const std::string &cand : loader_candidates) {
				if (is_readable_regular_file(cand)) {
					::setenv("SDL_VULKAN_LIBRARY", cand.c_str(), 0);
					break;
				}
			}
		}
	} else if (rt == "hip") {
		std::string hip = find_hip_library(paths);
		if (hip.empty()) {
			std::fprintf(stderr,
				     "macrdna exec hip: libamdhip64.dylib not found.\n"
				     "Install it with: macrdna runtime install hip\n");
			return 1;
		}
		::setenv("MACRDNA_HIP_LIB", hip.c_str(), 0);
		if (!paths.rocm_sysroot.empty())
			::setenv("ROCM_PATH", paths.rocm_sysroot.c_str(), 0);
	} else if (rt == "hsa") {
		std::string hsa = find_hsa_library(paths);
		if (hsa.empty()) {
			std::fprintf(stderr,
				     "macrdna exec hsa: libhsa-runtime64.dylib not found.\n"
				     "Install it with: macrdna runtime install hsa\n");
			return 1;
		}
		::setenv("MACRDNA_HSA_LIB", hsa.c_str(), 0);
	} else if (rt == "drm") {
		/* Path 1 DRM/KFD transport (libmlg_drm + libdrm_mlg); no optional runtime required. */
	} else {
		std::fprintf(stderr, "macrdna exec: unknown runtime '%s' (expected vulkan, hip, hsa, or drm)\n",
			     rt.c_str());
		return 2;
	}

	if (paths.mode == LayoutMode::Installed) {
		const char *prev = std::getenv("DYLD_LIBRARY_PATH");
		std::string val = paths.lib_dir;
		if (prev && prev[0] != '\0')
			val += std::string(":") + prev;
		::setenv("DYLD_LIBRARY_PATH", val.c_str(), 1);
	}

	std::vector<char *> cargv;
	cargv.reserve(args.size() - cmd_idx + 1u);
	for (size_t i = cmd_idx; i < args.size(); ++i)
		cargv.push_back(const_cast<char *>(args[i].c_str()));
	cargv.push_back(nullptr);
	::execvp(cargv[0], cargv.data());
	std::fprintf(stderr, "macrdna exec: failed to exec %s: %s\n",
		     cargv[0], std::strerror(errno));
	return 127;
}

void print_gaming_usage(std::FILE *out)
{
	std::fprintf(out, "Usage: macrdna gaming <command> [args...]\n"
	                  "\n"
	                  "Commands:\n"
	                  "  install [args...]                         Install the gaming recipe "
	                  "(same as: macrdna app install gaming)\n"
	                  "  bottle <list|status|enable|disable> ...   Manage CrossOver bottles "
	                  "for RADV Vulkan games\n"
	                  "  run [args...]                             Run a command with the "
	                  "gaming environment (same as: macrdna app run gaming)\n"
	                  "  bench [args...]                           Run unattended gaming "
	                  "benchmark or compare reports\n"
	                  "\n"
	                  "Run `macrdna gaming <command> --help` for command-specific options.\n");
}

int cmd_gaming(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
		print_gaming_usage(stdout);
		return 0;
	}
	const std::string &sub = args[0];
	std::vector<std::string> rest(args.begin() + 1, args.end());
	if (sub == "install" || sub == "run") {
		std::vector<std::string> app_args = {sub, "gaming"};
		app_args.insert(app_args.end(), rest.begin(), rest.end());
		return cmd_app(paths, app_args);
	}
	if (sub == "bottle") {
		const std::string recipe_dir = find_app_recipe_dir(paths, "gaming");
		if (recipe_dir.empty()) {
			std::fprintf(stderr,
			             "macrdna gaming: gaming recipe directory not found under %s\n",
			             paths.root.c_str());
			return 1;
		}
		const std::string script = recipe_dir + "/bottle.sh";
		if (::access(script.c_str(), R_OK) != 0) {
			std::fprintf(stderr, "macrdna gaming: bottle helper not found: %s\n",
			             script.c_str());
			return 1;
		}
		std::vector<std::string> bash_args = {script};
		if (paths.mode == LayoutMode::Installed) {
			::setenv("MACRDNA_HOME", paths.root.c_str(), 0);
			bash_args.push_back("--prefix");
			bash_args.push_back(paths.root);
		}
		bash_args.insert(bash_args.end(), rest.begin(), rest.end());
		return exec_binary("/bin/bash", bash_args);
	}
	if (sub == "bench") {
		std::string prefix =
			(paths.mode == LayoutMode::Installed) ? paths.root : target_sdk_prefix();
		if (prefix.empty()) {
			std::fprintf(stderr, "macrdna gaming bench: cannot determine SDK prefix\n");
			return 1;
		}
		const std::string bench_py = prefix + "/apps/gaming/bench/bench.py";
		if (!is_readable_regular_file(bench_py)) {
			std::fprintf(stderr,
			             "macrdna gaming bench: benchmark harness not found at %s\n"
			             "Install it first with: macrdna app install gaming\n",
			             bench_py.c_str());
			return 1;
		}
		::setenv("MACRDNA_HOME", prefix.c_str(), 0);
		const char *py_bin = std::getenv("MACRDNA_PYTHON");
		if (!py_bin || py_bin[0] == '\0')
			py_bin = "python3";
		std::vector<char *> cargv;
		cargv.reserve(rest.size() + 6u);
		cargv.push_back(const_cast<char *>(py_bin));
		cargv.push_back(const_cast<char *>("-B"));
		cargv.push_back(const_cast<char *>(bench_py.c_str()));
		cargv.push_back(const_cast<char *>("--prefix"));
		cargv.push_back(const_cast<char *>(prefix.c_str()));
		for (const auto &a : rest)
			cargv.push_back(const_cast<char *>(a.c_str()));
		cargv.push_back(nullptr);
		::execvp(py_bin, cargv.data());
		std::fprintf(stderr, "macrdna gaming bench: failed to exec %s: %s\n", py_bin,
		             std::strerror(errno));
		return 127;
	}
	std::fprintf(stderr, "macrdna gaming: unknown command '%s'\n", sub.c_str());
	print_gaming_usage(stderr);
	return 2;
}

int cmd_version(const InstallPaths &paths, const std::vector<std::string> &args)
{
	bool want_json = false;
	for (const auto &a : args) {
		if (a == "--json")
			want_json = true;
	}
	std::string ver = read_macrdna_version(paths);
	if (ver.empty())
		ver = MACRDNA_VERSION;
	if (want_json) {
		JsonValue::Object root;
		root["version"] = JsonValue(ver);
		root["build_id"] = JsonValue(std::string(MACRDNA_BUILD_ID));
		root["prefix"] = JsonValue(paths.root);
		root["layout"] = JsonValue(paths.mode == LayoutMode::Installed ? "installed" : "in-tree");
		std::printf("%s\n", json_stringify(JsonValue(std::move(root))).c_str());
		return 0;
	}
	std::printf("macrdna %s (build %s)\n  prefix: %s (%s)\n",
		    ver.c_str(), MACRDNA_BUILD_ID, paths.root.c_str(),
		    paths.mode == LayoutMode::Installed ? "installed" : "in-tree");
	return 0;
}

} /* namespace */

int run_cli(int argc, char **argv)
{
	InstallPaths paths = resolve_current_install_paths();
	if (argc < 2) {
		print_usage();
		return 0;
	}
	std::string cmd = argv[1];
	std::vector<std::string> args;
	for (int i = 2; i < argc; ++i)
		args.emplace_back(argv[i]);

	if (cmd == "-h" || cmd == "--help" || cmd == "help") {
		print_usage();
		return 0;
	}
	if (cmd == "-V" || cmd == "--version" || cmd == "version")
		return cmd_version(paths, args);
	if (cmd == "setup")
		return cmd_setup(paths, args);
	if (cmd == "uninstall")
		return cmd_uninstall(paths, args);
	if (cmd == "daemon")
		return exec_binary(find_libexec_binary(paths, "macrdnad"), args);
	if (cmd == "status" || cmd == "stat") {
		std::string stat_bin = (paths.mode == LayoutMode::Installed)
					   ? (paths.bin_dir + "/macrdna-stat")
					   : find_libexec_binary(paths, "macrdna-stat");
		std::string sock = default_socket_path();
		bool interactive_only = true;
		for (size_t i = 0u; i < args.size(); ++i) {
			if (args[i] == "--socket" && i + 1u < args.size()) {
				sock = args[++i];
			} else {
				interactive_only = false;
				break;
			}
		}
		if (interactive_only) {
			struct macrdna_telemetry_resp resp = {};
			int rc = probe_macrdnad(sock, &resp);
			if (rc != 0) {
				std::string msg = describe_daemon_offline(sock, rc);
				std::fwrite(msg.data(), 1u, msg.size(), stderr);
				return 1;
			}
		}
		return exec_binary(stat_bin, args);
	}
	if (cmd == "doctor")
		return cmd_doctor(paths, args);
	if (cmd == "power")
		return cmd_power(paths, args);
	if (cmd == "display")
		return cmd_display(paths, args);
	if (cmd == "service")
		return cmd_service(paths, args);
	if (cmd == "logs")
		return cmd_logs(paths, args);
	if (cmd == "gpu")
		return cmd_gpu(paths, args);
	if (cmd == "runtime")
		return cmd_runtime(paths, args);
	if (cmd == "hipcc")
		return cmd_hipcc(paths, args);
	if (cmd == "exec")
		return cmd_exec(paths, args);
	if (cmd == "sdk")
		return cmd_sdk(paths, args);
	if (cmd == "app")
		return cmd_app(paths, args);
	if (cmd == "gaming")
		return cmd_gaming(paths, args);

	std::fprintf(stderr, "macrdna: unknown command '%s' (run `macrdna --help`)\n", cmd.c_str());
	return 2;
}

} /* namespace macrdna::cli */

int main(int argc, char **argv)
{
	return macrdna::cli::run_cli(argc, argv);
}
