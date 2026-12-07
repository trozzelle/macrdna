/*
 * macrdna CLI: tests/test_macrdna_cli.cpp
 *
 * Offline unit tests for macrdna CLI paths, doctor, runtime catalog,
 * SDK env/prefix formatting, app recipe lifecycle, GPU device spec parsing,
 * and launchd plist rendering.
 */
#include "cli/macrdna_app.h"
#include "cli/macrdna_doctor.h"
#include "cli/macrdna_gpu_state.h"
#include "cli/macrdna_paths.h"
#include "cli/macrdna_runtime.h"
#include "cli/macrdna_sdk.h"
#include "cli/macrdna_service.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace macrdna::cli;

static int g_failures = 0;

#define CHECK(cond, fmt, ...)                                                        \
	do {                                                                         \
		if (!(cond)) {                                                       \
			std::fprintf(stderr, "FAIL %s:%d: " fmt "\n", __FILE__,      \
				     __LINE__, ##__VA_ARGS__);                       \
			g_failures++;                                                \
		}                                                                    \
	} while (0)

static void test_paths_and_sdk_env()
{
	char tmpl[] = "/tmp/macrdna_sdk_test.XXXXXX";
	char *dir = ::mkdtemp(tmpl);
	CHECK(dir != nullptr, "mkdtemp failed");
	if (!dir)
		return;
	fs::path root(dir);
	fs::create_directories(root / "bin");
	fs::create_directories(root / "libexec/macrdna");

	InstallPaths p = resolve_install_paths_from_exe((root / "bin/macrdna").string());
	CHECK(p.mode == LayoutMode::Installed, "bin/macrdna should resolve Installed layout");
	CHECK(p.root == root.string(), "prefix root mismatch: %s", p.root.c_str());

	std::string env = format_sdk_env_sh(p);
	CHECK(env.find("export MACRDNA_HOME='" + root.string() + "'") != std::string::npos,
	      "sdk env missing MACRDNA_HOME");
	CHECK(env.find("export PKG_CONFIG_PATH='" + root.string() + "/lib/pkgconfig'") != std::string::npos,
	      "sdk env missing PKG_CONFIG_PATH");
	CHECK(env.find("export CMAKE_PREFIX_PATH='" + root.string() + "'") != std::string::npos,
	      "sdk env missing CMAKE_PREFIX_PATH");
	CHECK(env.find("export MACRDNA_SOCKET=") != std::string::npos,
	      "sdk env missing MACRDNA_SOCKET");
	fs::remove_all(root);
}

static void test_runtime_catalog()
{
	CHECK(is_known_runtime("tinygpu"), "tinygpu must be known");
	CHECK(is_known_runtime("hip"), "hip must be known");
	CHECK(is_known_runtime("radv"), "radv must be known");
	CHECK(is_known_runtime("hsa"), "hsa must be known");
	CHECK(is_known_runtime("firmware-all"), "firmware-all must be known");
	CHECK(!is_known_runtime("llama-vulkan"), "llama belongs under macrdna app, not runtime");
	CHECK(!is_known_runtime("dock-agent"), "dock-agent not part of macrdna runtime");
}

static void test_gpu_device_amd_and_both()
{
	uint32_t mask = 0;
	std::string err;
	CHECK(parse_gpu_device_spec("amd", mask, err) == 0 && mask == kGpuDevR9700,
	      "amd spec failed: %s", err.c_str());
	CHECK(parse_gpu_device_spec("metal", mask, err) == 0 && mask == kGpuDevMetal,
	      "metal spec failed: %s", err.c_str());
	CHECK(parse_gpu_device_spec("both", mask, err) == 0 && mask == kGpuDevBoth,
	      "both spec failed: %s", err.c_str());
	CHECK(parse_gpu_device_spec("all", mask, err) == 0 && mask == kGpuDevBoth,
	      "all spec failed: %s", err.c_str());
	CHECK(parse_gpu_device_spec("metal,amd", mask, err) == 0 && mask == kGpuDevBoth,
	      "metal,amd spec failed: %s", err.c_str());
	CHECK(parse_gpu_device_spec("bogus", mask, err) != 0, "bogus device must fail");
}

static void test_app_lifecycle_isolation()
{
	char tmpl[] = "/tmp/macrdna_app_test.XXXXXX";
	char *dir = ::mkdtemp(tmpl);
	CHECK(dir != nullptr, "mkdtemp failed");
	if (!dir)
		return;

	fs::path root(dir);
	fs::create_directories(root / "bin");
	fs::create_directories(root / "lib");
	fs::create_directories(root / "libexec/macrdna/recipes/llama");
	fs::create_directories(root / "apps/llama/bin");

	/* Sentinel SDK file that app remove must never touch */
	{
		std::ofstream f(root / "lib/libmacrdna_metal.dylib");
		f << "sentinel";
	}

	InstallPaths p = resolve_install_paths_from_exe((root / "bin/macrdna").string());
	CHECK(is_known_app_recipe("llama"), "llama known");
	CHECK(is_known_app_recipe("sd"), "sd known");
	CHECK(is_known_app_recipe("loom"), "loom known");
	CHECK(!is_known_app_recipe("unknown"), "unknown rejected");

	CHECK(!is_app_installed(p, "llama"), "llama not installed before sentinel bin");
	CHECK(cmd_app(p, {"run", "llama"}) == 1, "missing app run should fail fast with exit 1");

	/* Create fake executable llama-bench */
	fs::path bench = root / "apps/llama/bin/llama-bench";
	{
		std::ofstream f(bench);
		f << "#!/bin/sh\nexit 0\n";
	}
	::chmod(bench.c_str(), 0755);
	CHECK(is_app_installed(p, "llama"), "llama detected when llama-bench is executable");
	CHECK(find_app_recipe_dir(p, "llama") == (root / "libexec/macrdna/recipes/llama").string(),
	      "recipe dir located under libexec");

	std::string err;
	CHECK(remove_app_from_prefix(p, "llama", &err) == 0, "remove failed: %s", err.c_str());
	CHECK(!is_app_installed(p, "llama"), "llama removed");
	CHECK(fs::exists(root / "lib/libmacrdna_metal.dylib"),
	      "SDK dylib must remain untouched after app remove");

	fs::remove_all(root);
}

static void test_service_plist_render()
{
	InstallPaths p = resolve_install_paths_from_exe("/Users/example/.local/macrdna/bin/macrdna");
	ServiceInstallConfig cfg;
	std::string xml = render_macrdnad_plist(p, cfg, "/Users/example/Library/Logs/macrdna");
	CHECK(xml.find("com.macrdna.macrdnad") != std::string::npos, "plist missing label");
	CHECK(xml.find("macrdnad") != std::string::npos, "plist missing daemon path");
	CHECK(xml.find("/tmp/macrdnad.sock") != std::string::npos, "plist missing socket");
}

int main()
{
	test_paths_and_sdk_env();
	test_runtime_catalog();
	test_gpu_device_amd_and_both();
	test_app_lifecycle_isolation();
	test_service_plist_render();

	if (g_failures == 0) {
		std::printf("ALL MACRDNA CLI OFFLINE TESTS PASSED (5/5 suites)\n");
		return 0;
	}
	std::fprintf(stderr, "MACRDNA CLI TESTS FAILED (%d failures)\n", g_failures);
	return 1;
}
