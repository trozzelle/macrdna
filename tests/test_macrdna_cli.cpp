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
#include "cli/macrdna_setup.h"
#include "cli/macrdna_uninstall.h"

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
	fs::create_directories(root / "libexec/macrdna/recipes/gaming");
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
	CHECK(is_known_app_recipe("gaming"), "gaming known");
	CHECK(!is_known_app_recipe("unknown"), "unknown rejected");

	CHECK(!is_app_installed(p, "llama"), "llama not installed before sentinel bin");
	CHECK(cmd_app(p, {"run", "llama"}) == 1, "missing app run should fail fast with exit 1");
	CHECK(cmd_app(p, {"serve", "gaming"}) == 2, "gaming has no serve subcommand: exit 2");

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

static void test_setup_args_and_flow()
{
	/* 1. Argument parsing */
	{
		SetupOptions opts;
		std::string err;
		CHECK(parse_setup_args({"-y", "--no-service", "--no-wait", "--wait-secs", "45",
					"--socket", "/tmp/custom.sock"},
				       opts, err) == 0,
		      "valid setup args rejected: %s", err.c_str());
		CHECK(opts.assume_yes && opts.skip_service && opts.no_wait &&
		      opts.wait_secs == 45u && opts.socket_path == "/tmp/custom.sock",
		      "setup args parsed incorrectly");
	}
	{
		SetupOptions opts;
		std::string err;
		CHECK(parse_setup_args({"--wait-secs", "99999"}, opts, err) != 0,
		      "out-of-range --wait-secs must fail");
		CHECK(parse_setup_args({"--bogus"}, opts, err) != 0,
		      "unknown setup flag must fail");
		CHECK(parse_setup_args({"--help"}, opts, err) == 0 && opts.show_help,
		      "--help must succeed and set show_help");
	}

	/* Shared mock prefix */
	InstallPaths p = resolve_install_paths_from_exe("/opt/macrdna/bin/macrdna");
	FILE *devnull = std::fopen("/dev/null", "w");
	CHECK(devnull != nullptr, "failed to open /dev/null");
	if (!devnull)
		return;

	auto make_base_hooks = [&](bool &tinygpu_present, bool &dext_active,
				   bool &egpu_present, bool &daemon_live,
				   int &dext_polls) {
		SetupHooks h;
		h.out = devnull;
		h.err = devnull;
		h.is_stdin_tty = []() { return true; };
		h.confirm = [](const std::string &, bool def) { return def; };
		h.sleep_secs = [](uint32_t) {};
		h.doctor_probes.is_arm64 = []() { return true; };
		h.doctor_probes.file_exists = [&tinygpu_present](const std::string &path) {
			if (path.find("TinyGPU") != std::string::npos)
				return tinygpu_present;
			return true;
		};
		h.doctor_probes.run_cmd = [&dext_active, &egpu_present, &dext_polls](
						  const std::vector<std::string> &argv, std::string &out) -> int {
			if (argv.empty())
				return -EINVAL;
			if (argv[0] == "/usr/bin/csrutil") {
				out = "System Integrity Protection status: enabled.\n";
				return 0;
			}
			if (argv[0] == "/usr/bin/codesign") {
				out = "TeamIdentifier=9YG3G8543N\n";
				return 0;
			}
			if (argv[0] == "/usr/bin/systemextensionsctl") {
				++dext_polls;
				if (dext_active)
					out = "*\t*\t9YG3G8543N\torg.tinygrad.tinygpu.driver2 (1.0/1)\t[activated enabled]\n";
				else
					out = "*\t*\t9YG3G8543N\torg.tinygrad.tinygpu.driver2 (1.0/1)\t[activated waiting for user]\n";
				return 0;
			}
			if (argv[0] == "/usr/sbin/ioreg") {
				if (egpu_present)
					out = "    \"compatible\" = <\"pci1002,7551\",\"pciclass,030000\">\n";
				else
					out = "";
				return 0;
			}
			return 0;
		};
		h.doctor_probes.query_daemon = [&daemon_live](const std::string &,
							      struct macrdna_telemetry_resp *resp) -> int {
			if (!daemon_live)
				return -ENOENT;
			if (resp) {
				std::memset(resp, 0, sizeof(*resp));
				std::snprintf(resp->product_name, sizeof(resp->product_name), "Radeon AI PRO R9700");
				resp->sensor_valid_mask = MACRDNA_SENSOR_TEMP_VALID | MACRDNA_SENSOR_MEM_VALID;
				resp->gpu_temp_mc = 42000;
				resp->vram_total_bytes = 32ull * 1024ull * 1024ull * 1024ull;
				resp->vram_used_bytes = 512ull * 1024ull * 1024ull;
			}
			return 0;
		};
		return h;
	};

	/* 2. Full happy path: installs TinyGPU, polls dext until approved, installs service, sees live daemon */
	{
		bool tinygpu_present = false;
		bool dext_active = false;
		bool egpu_present = true;
		bool daemon_live = false;
		int dext_polls = 0;
		int settings_opened = 0;
		int tinygpu_installs = 0;
		int service_installs = 0;
		int sleep_calls = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_tinygpu = [&](const InstallPaths &) {
			++tinygpu_installs;
			tinygpu_present = true;
			return 0;
		};
		h.open_driver_ext_settings = [&]() {
			++settings_opened;
			return 0;
		};
		h.sleep_secs = [&](uint32_t) {
			++sleep_calls;
			if (sleep_calls == 2)
				dext_active = true;
		};
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			daemon_live = true;
			return 0;
		};

		SetupOptions opts;
		opts.assume_yes = true;
		opts.wait_secs = 10u;
		opts.daemon_wait_secs = 3u;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 0, "happy path should exit 0, got %d", r.exit_code);
		CHECK(tinygpu_installs == 1 && r.tinygpu_installed, "TinyGPU should be installed once");
		CHECK(settings_opened == 1 && r.dext_active, "System Settings should open and dext activate");
		CHECK(r.egpu_detected, "eGPU should be detected");
		CHECK(service_installs == 1 && r.service_installed && r.daemon_running,
		      "service should install and daemon become live");
	}

	/* 3. Pending dext with --no-wait exits 1 and skips service install */
	{
		bool tinygpu_present = true;
		bool dext_active = false;
		bool egpu_present = true;
		bool daemon_live = false;
		int dext_polls = 0;
		int activate_calls = 0;
		int service_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.activate_tinygpu_dext = [&](const std::string &) {
			++activate_calls;
			return 4;
		};
		h.open_driver_ext_settings = []() { return 0; };
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			return 0;
		};

		SetupOptions opts;
		opts.assume_yes = true;
		opts.no_wait = true;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1, "unapproved dext must exit 1");
		CHECK(activate_calls == 1, "existing TinyGPU.app should invoke install activation");
		CHECK(!r.dext_active && service_installs == 0, "must not install service before dext is active");
	}

	/* 4. No GPU plugged in + --yes: installs service cleanly and returns 0 */
	{
		bool tinygpu_present = true;
		bool dext_active = true;
		bool egpu_present = false;
		bool daemon_live = false;
		int dext_polls = 0;
		int service_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			return 0;
		};

		SetupOptions opts;
		opts.assume_yes = true;
		opts.daemon_wait_secs = 1u;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 0, "no-eGPU setup with service installed should succeed");
		CHECK(!r.egpu_detected && service_installs == 1 && !r.daemon_running,
		      "no-eGPU flags mismatch");
	}

	/* 5. Unsupported non-arm64 host fails fast before touching TinyGPU */
	{
		bool tinygpu_present = false;
		bool dext_active = false;
		bool egpu_present = false;
		bool daemon_live = false;
		int dext_polls = 0;
		int tinygpu_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.doctor_probes.is_arm64 = []() { return false; };
		h.install_tinygpu = [&](const InstallPaths &) {
			++tinygpu_installs;
			return 0;
		};

		SetupOptions opts;
		opts.assume_yes = true;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1 && tinygpu_installs == 0, "non-arm64 must fail fast");
	}

	/* 6. Relative MACRDNA_TINYGPU_APP is rejected as InvalidEnv before install */
	{
		const char *prev_env = std::getenv("MACRDNA_TINYGPU_APP");
		std::string saved = prev_env ? prev_env : "";
		::setenv("MACRDNA_TINYGPU_APP", "relative/TinyGPU.app", 1);

		bool tinygpu_present = false;
		bool dext_active = false;
		bool egpu_present = false;
		bool daemon_live = false;
		int dext_polls = 0;
		int tinygpu_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_tinygpu = [&](const InstallPaths &) {
			++tinygpu_installs;
			return 0;
		};
		SetupOptions opts;
		opts.assume_yes = true;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1 && tinygpu_installs == 0,
		      "relative MACRDNA_TINYGPU_APP must fail without calling install_tinygpu");

		if (prev_env)
			::setenv("MACRDNA_TINYGPU_APP", saved.c_str(), 1);
		else
			::unsetenv("MACRDNA_TINYGPU_APP");
	}

	/* 7. Bad TeamIdentifier fails cleanly without invoking install_tinygpu */
	{
		bool tinygpu_present = true;
		bool dext_active = true;
		bool egpu_present = true;
		bool daemon_live = false;
		int dext_polls = 0;
		int tinygpu_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		auto base_cmd = h.doctor_probes.run_cmd;
		h.doctor_probes.run_cmd = [base_cmd](const std::vector<std::string> &argv, std::string &out) -> int {
			if (!argv.empty() && argv[0] == "/usr/bin/codesign") {
				/* Also verify '--' separator is passed before app path */
				bool has_sep = false;
				for (const auto &a : argv) {
					if (a == "--")
						has_sep = true;
				}
				CHECK(has_sep, "codesign call must include '--' separator");
				out = "TeamIdentifier=WRONGTEAM0\n";
				return 0;
			}
			return base_cmd(argv, out);
		};
		h.install_tinygpu = [&](const InstallPaths &) {
			++tinygpu_installs;
			return 0;
		};
		SetupOptions opts;
		opts.assume_yes = true;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1 && tinygpu_installs == 0,
		      "bad TeamIdentifier must fail cleanly");
	}

	/* 8. eGPU plugged in during Step 2 is detected via Step 3 re-probe */
	{
		bool tinygpu_present = false;
		bool dext_active = false;
		bool egpu_present = false;
		bool daemon_live = false;
		int dext_polls = 0;
		int service_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_tinygpu = [&](const InstallPaths &) {
			tinygpu_present = true;
			dext_active = true;
			egpu_present = true; /* user plugged in eGPU during Step 2 */
			return 0;
		};
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			daemon_live = true;
			return 0;
		};
		SetupOptions opts;
		opts.assume_yes = true;
		opts.daemon_wait_secs = 2u;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 0 && r.egpu_detected && r.daemon_running && service_installs == 1,
		      "Step 3 must re-probe eGPU visibility after Step 2 actions");
	}

	/* 9. --no-service skips LaunchAgent install; non-TTY without --yes fails when TinyGPU missing */
	{
		bool tinygpu_present = true;
		bool dext_active = true;
		bool egpu_present = true;
		bool daemon_live = false;
		int dext_polls = 0;
		int service_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			return 0;
		};
		SetupOptions opts;
		opts.skip_service = true;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 0 && service_installs == 0 && !r.service_installed,
		      "--no-service must skip LaunchAgent install and return 0");
	}
	{
		bool tinygpu_present = false;
		bool dext_active = false;
		bool egpu_present = false;
		bool daemon_live = false;
		int dext_polls = 0;
		int tinygpu_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.is_stdin_tty = []() { return false; };
		h.install_tinygpu = [&](const InstallPaths &) {
			++tinygpu_installs;
			return 0;
		};
		SetupOptions opts;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1 && tinygpu_installs == 0,
		      "non-TTY without --yes must fail when TinyGPU.app is missing");
	}

	/* 10. Daemon startup timeout when eGPU is present returns 1 */
	{
		bool tinygpu_present = true;
		bool dext_active = true;
		bool egpu_present = true;
		bool daemon_live = false;
		int dext_polls = 0;
		int service_installs = 0;

		SetupHooks h = make_base_hooks(tinygpu_present, dext_active, egpu_present, daemon_live, dext_polls);
		h.install_service = [&](const InstallPaths &, const std::string &) {
			++service_installs;
			return 0; /* daemon never becomes live */
		};
		SetupOptions opts;
		opts.assume_yes = true;
		opts.daemon_wait_secs = 2u;
		SetupResult r = run_setup(p, opts, h);
		CHECK(r.exit_code == 1 && r.egpu_detected && r.service_installed && !r.daemon_running,
		      "daemon startup timeout with eGPU present must exit 1");
	}

	std::fclose(devnull);
}

static void test_uninstall_args_and_flow()
{
	/* 1. Argument parsing */
	{
		UninstallOptions opts;
		std::string err;
		CHECK(parse_uninstall_args({"-y", "--purge", "--dry-run"}, opts, err) == 0,
		      "valid uninstall args rejected: %s", err.c_str());
		CHECK(opts.assume_yes && opts.purge && opts.dry_run && !opts.show_help,
		      "uninstall args parsed incorrectly");
	}
	{
		UninstallOptions opts;
		std::string err;
		CHECK(parse_uninstall_args({"--unknown"}, opts, err) != 0,
		      "unknown uninstall option must fail");
		CHECK(parse_uninstall_args({"--help"}, opts, err) == 0 && opts.show_help,
		      "--help must set show_help");
	}

	/* 2. Prefix safety checks */
	CHECK(!is_safe_uninstall_prefix("/", "/Users/example"), "/ must be rejected");
	CHECK(!is_safe_uninstall_prefix("/opt", "/Users/example"), "/opt must be rejected");
	CHECK(!is_safe_uninstall_prefix("/usr/local", "/Users/example"), "/usr/local must be rejected");
	CHECK(!is_safe_uninstall_prefix("/Users/example", "/Users/example"), "$HOME must be rejected");
	CHECK(!is_safe_uninstall_prefix("/Users/example/.local", "/Users/example"), "$HOME/.local must be rejected");
	CHECK(!is_safe_uninstall_prefix("/Users/example/Desktop", "/Users/example"), "$HOME/Desktop must be rejected");
	CHECK(!is_safe_uninstall_prefix("/Users/otheruser", ""), "/Users/<user> must be rejected even with empty home");
	CHECK(!is_safe_uninstall_prefix("/System/Library/macrdna", "/Users/example"), "/System subtree must be rejected");
	CHECK(!is_safe_uninstall_prefix("/opt//", "/Users/example"), "unnormalized /opt// must be rejected");
	CHECK(!is_safe_uninstall_prefix("/Users/example/.", "/Users/example"), "dot segment must be rejected");
	CHECK(!is_safe_uninstall_prefix("/opt/macrdna/../etc", "/Users/example"), "traversal must be rejected");
	CHECK(is_safe_uninstall_prefix("/opt/macrdna", "/Users/example"), "/opt/macrdna must be allowed");
	CHECK(is_safe_uninstall_prefix("/Users/example/.local/macrdna", "/Users/example"),
	      "~/.local/macrdna must be allowed");

	FILE *devnull = std::fopen("/dev/null", "w");
	CHECK(devnull != nullptr, "failed to open /dev/null");
	if (!devnull)
		return;

	/* 3. In-tree refusal */
	{
		InstallPaths p;
		p.mode = LayoutMode::InTree;
		p.root = "/tmp/macrdna-src";
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/Users/example"); };
		UninstallOptions opts;
		opts.assume_yes = true;
		UninstallResult r = run_uninstall(p, opts, h);
		CHECK(r.exit_code == 1 && r.origin == InstallOrigin::InTree && !r.prefix_removed,
		      "in-tree uninstall must fail safely");
	}

	auto make_installed_paths = [](const std::string &root) {
		InstallPaths p;
		p.mode = LayoutMode::Installed;
		p.root = root;
		p.bin_dir = root + "/bin";
		p.libexec_dir = root + "/libexec/macrdna";
		p.lib_dir = root + "/lib";
		p.share_dir = root + "/share/macrdna";
		p.manifest_path = p.share_dir + "/install.json";
		return p;
	};

	/* 4. Homebrew Cellar delegates to brew uninstall without touching Cellar */
	{
		InstallPaths p = make_installed_paths("/opt/homebrew/Cellar/macrdna/0.1.0/libexec");
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/Users/example"); };
		int rm_calls = 0;
		h.remove_path_tree = [&](const std::string &) {
			++rm_calls;
			return 0;
		};
		UninstallOptions opts;
		opts.assume_yes = true;
		UninstallResult r = run_uninstall(p, opts, h);
		CHECK(r.exit_code == 0 && r.origin == InstallOrigin::Homebrew && rm_calls == 0,
		      "Homebrew uninstall must not remove Cellar directly");
	}

	/* 5. macOS .pkg uninstall sequence (--yes --purge) */
	{
		InstallPaths p = make_installed_paths("/opt/macrdna");
		std::vector<std::string> cmds;
		std::vector<std::string> purged;
		int svc_calls = 0;
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/Users/example"); };
		h.pkg_receipt_exists = [](const std::string &id) { return id == "com.macrdna.pkg.core"; };
		h.path_exists = [](const std::string &path) {
			return path == "/opt/macrdna/libexec/macrdna/macrdnad";
		};
		h.uninstall_service = [&](const InstallPaths &) {
			++svc_calls;
			return 0;
		};
		h.run_cmd = [&](const std::vector<std::string> &argv) {
			std::string joined;
			for (size_t i = 0u; i < argv.size(); ++i) {
				if (i > 0u) joined += ' ';
				joined += argv[i];
			}
			cmds.push_back(joined);
			return 0;
		};
		h.remove_path_tree = [&](const std::string &path) {
			purged.push_back(path);
			return 0;
		};

		UninstallOptions opts;
		opts.assume_yes = true;
		opts.purge = true;
		UninstallResult r = run_uninstall(p, opts, h);
		CHECK(r.exit_code == 0 && r.origin == InstallOrigin::MacosPkg &&
		      r.service_removed && r.prefix_removed && r.pkg_forgotten && r.user_data_purged,
		      "pkg uninstall flags mismatch");
		CHECK(svc_calls == 1, "expected 1 service uninstall call");
		CHECK(cmds.size() == 2u &&
		      cmds[0] == "/usr/bin/sudo /bin/rm -rf -- /opt/macrdna /etc/paths.d/macrdna" &&
		      cmds[1] == "/usr/bin/sudo /usr/sbin/pkgutil --forget com.macrdna.pkg.core",
		      "unexpected pkg uninstall commands");
		CHECK(purged.size() == 3u, "expected 3 purged user directories");
	}

	/* 6. Prefix install removes only symlinks pointing inside prefix + dry-run makes zero changes */
	{
		InstallPaths p = make_installed_paths("/Users/example/.local/macrdna");
		std::vector<std::string> unlinked;
		std::vector<std::string> removed;
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/Users/example"); };
		h.pkg_receipt_exists = [](const std::string &) { return false; };
		h.path_exists = [](const std::string &path) {
			return path == "/Users/example/.local/macrdna/libexec/macrdna/macrdnad";
		};
		h.is_dir_writable = [](const std::string &) { return true; };
		h.read_symlink = [](const std::string &link) -> std::string {
			if (link == "/Users/example/.local/bin/macrdna")
				return "../macrdna/bin/macrdna"; /* relative symlink into prefix */
			if (link == "/Users/example/.local/bin/macrdna-stat")
				return "/other/prefix/bin/macrdna-stat"; /* must NOT be unlinked */
			return {};
		};
		h.unlink_file = [&](const std::string &link) {
			unlinked.push_back(link);
			return 0;
		};
		h.remove_path_tree = [&](const std::string &path) {
			removed.push_back(path);
			return 0;
		};
		h.uninstall_service = [](const InstallPaths &) { return 0; };

		/* Dry-run modifies nothing */
		UninstallOptions dry_opts;
		dry_opts.dry_run = true;
		UninstallResult dr = run_uninstall(p, dry_opts, h);
		CHECK(dr.exit_code == 0 && unlinked.empty() && removed.empty(),
		      "--dry-run must not modify files");

		/* Non-TTY without --yes refuses */
		h.is_stdin_tty = []() { return false; };
		UninstallOptions no_yes_opts;
		UninstallResult nr = run_uninstall(p, no_yes_opts, h);
		CHECK(nr.exit_code == 1 && unlinked.empty() && removed.empty(),
		      "non-TTY without --yes must refuse");

		/* --yes removes matching symlink and prefix only */
		UninstallOptions yes_opts;
		yes_opts.assume_yes = true;
		UninstallResult yr = run_uninstall(p, yes_opts, h);
		CHECK(yr.exit_code == 0 && yr.prefix_removed, "prefix uninstall failed");
		CHECK(unlinked.size() == 1u && unlinked[0] == "/Users/example/.local/bin/macrdna",
		      "must unlink only symlink targeting installed prefix");
		CHECK(removed.size() == 1u && removed[0] == "/Users/example/.local/macrdna",
		      "must remove installed prefix directory");
	}

	/* 7. Refuses running under sudo (euid 0 + SUDO_UID); skips sudo wrapper when root without SUDO_UID */
	{
		InstallPaths p = make_installed_paths("/opt/macrdna");
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/var/root"); };
		h.effective_uid = []() { return 0u; };
		h.is_under_sudo = []() { return true; };
		UninstallOptions opts;
		opts.assume_yes = true;
		UninstallResult r = run_uninstall(p, opts, h);
		CHECK(r.exit_code == 1 && !r.prefix_removed, "sudo macrdna uninstall must fail safely");
	}
	{
		InstallPaths p = make_installed_paths("/opt/macrdna");
		std::vector<std::string> cmds;
		UninstallHooks h;
		h.out = devnull;
		h.err = devnull;
		h.home_dir = []() { return std::string("/var/root"); };
		h.effective_uid = []() { return 0u; };
		h.is_under_sudo = []() { return false; };
		h.pkg_receipt_exists = [](const std::string &id) { return id == "com.macrdna.pkg.core"; };
		h.path_exists = [](const std::string &path) {
			return path == "/opt/macrdna/libexec/macrdna/macrdnad";
		};
		h.uninstall_service = [](const InstallPaths &) { return 0; };
		h.run_cmd = [&](const std::vector<std::string> &argv) {
			std::string joined;
			for (size_t i = 0u; i < argv.size(); ++i) {
				if (i > 0u) joined += ' ';
				joined += argv[i];
			}
			cmds.push_back(joined);
			return 0;
		};
		UninstallOptions opts;
		opts.assume_yes = true;
		UninstallResult r = run_uninstall(p, opts, h);
		CHECK(r.exit_code == 0 && cmds.size() == 2u &&
		      cmds[0] == "/bin/rm -rf -- /opt/macrdna /etc/paths.d/macrdna" &&
		      cmds[1] == "/usr/sbin/pkgutil --forget com.macrdna.pkg.core",
		      "direct root run must omit /usr/bin/sudo wrapper");
	}

	std::fclose(devnull);
}

int main()
{
	test_paths_and_sdk_env();
	test_runtime_catalog();
	test_gpu_device_amd_and_both();
	test_app_lifecycle_isolation();
	test_service_plist_render();
	test_setup_args_and_flow();
	test_uninstall_args_and_flow();

	if (g_failures == 0) {
		std::printf("ALL MACRDNA CLI OFFLINE TESTS PASSED (7/7 suites)\n");
		return 0;
	}
	std::fprintf(stderr, "MACRDNA CLI TESTS FAILED (%d failures)\n", g_failures);
	return 1;
}
