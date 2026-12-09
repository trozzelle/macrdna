/*
 * macrdna CLI: src/cli/macrdna_main.cpp
 *
 * Unified native C++20 entrypoint (`macrdna <command> [args...]`) for the
 * zero-SIP AMD RDNA userspace driver, multi-runtime SDK, and opt-in app recipes.
 */

#include "cli/json.h"
#include "cli/macrdna_app.h"
#include "cli/macrdna_daemon_check.h"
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

void print_usage()
{
	std::printf(
		"macrdna — zero-SIP userspace AMD RDNA driver, multi-runtime SDK & app recipes for macOS\n"
		"\n"
		"Usage: macrdna <command> [args...]\n"
		"\n"
		"Daemon, Hardware & Operations:\n"
		"  setup   [options]              Guided first-run setup (TinyGPU.app, GPU check, service)\n"
		"  uninstall [options]            Remove macrdna cleanly (.pkg, Homebrew guidance, or prefix)\n"
		"  daemon  [flags...]             Run macrdnad userspace GPU daemon in foreground\n"
		"  status  [flags...]             Show live GPU sensors, VRAM, DART & clients (alias: stat)\n"
		"  doctor  [--json]               Verify SIP, TinyGPU.app, PCIe/TB5, firmware, macrdnad, and prefix\n"
		"  power   [show|set|reset] ...   View or set GPU power cap and OverDrive fan/acoustic limits\n"
		"  gpu     <status|run|submit|...> Schedule Metal & AMD GPU workloads (FIFO + auto-yield)\n"
		"  service <install|status|...>   Manage macOS launchd LaunchAgents\n"
		"  logs    [service] [-n N] [-f]  View LaunchAgent logs under ~/Library/Logs/macrdna\n"
		"\n"
		"Runtimes & SDK:\n"
		"  runtime <list|install|remove>  Manage runtimes (tinygpu, hip, radv, hsa, firmware-all)\n"
		"  hipcc   [args...]              Compile AMDGPU HSACO kernels locally via LLVM + ROCm sysroot\n"
		"  exec    <vulkan|hip|hsa> -- <cmd...>\n"
		"                                 Run an external command with macrdna runtime env configured\n"
		"  sdk     <prefix|env|info|register|unregister>\n"
		"                                 Inspect SDK paths/status or manage Vulkan & sdk.json discovery\n"
		"\n"
		"Opt-In App Recipes:\n"
		"  app     <list|install|run|serve|bench|remove> <llama|sd|loom> [args...]\n"
		"                                 Install and run isolated apps on top of the SDK prefix\n"
		"\n"
		"Info:\n"
		"  version [--json]               Print version, build ID, install prefix, and installed runtimes\n"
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

int cmd_exec(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		std::printf("Usage: macrdna exec <vulkan|hip|hsa|drm> -- <command> [args...]\n");
		return 0;
	}
	const std::string &rt = args[0];
	size_t cmd_idx = 1u;
	if (cmd_idx < args.size() && args[cmd_idx] == "--")
		++cmd_idx;
	if (cmd_idx >= args.size()) {
		std::fprintf(stderr, "macrdna exec: missing command after '%s'\n", rt.c_str());
		return 2;
	}

	::setenv("MACRDNA_SOCKET", default_socket_path().c_str(), 0);
	::setenv("MACRDNA_HOME", paths.root.c_str(), 0);

	if (rt == "vulkan") {
		std::string icd = find_vulkan_icd(paths);
		if (icd.empty()) {
			std::fprintf(stderr,
				     "macrdna exec vulkan: Mesa RADV ICD not found.\n"
				     "Install it with: macrdna runtime install radv\n");
			return 1;
		}
		::setenv("VK_ICD_FILENAMES", icd.c_str(), 0);
		::setenv("VK_DRIVER_FILES", icd.c_str(), 0);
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

	std::fprintf(stderr, "macrdna: unknown command '%s' (run `macrdna --help`)\n", cmd.c_str());
	return 2;
}

} /* namespace macrdna::cli */

int main(int argc, char **argv)
{
	return macrdna::cli::run_cli(argc, argv);
}
