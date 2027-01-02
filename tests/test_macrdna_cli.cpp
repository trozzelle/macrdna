/*
 * macrdna CLI: tests/test_macrdna_cli.cpp
 *
 * Offline unit tests for macrdna CLI paths, doctor, runtime catalog,
 * SDK env/prefix formatting, app recipe lifecycle, GPU device spec parsing,
 * and launchd plist rendering.
 */
#include "cli/json.h"
#include "cli/macrdna_app.h"
#include "cli/macrdna_doctor.h"
#include "cli/macrdna_gpu_state.h"
#include "cli/macrdna_paths.h"
#include "cli/macrdna_runtime.h"
#include "cli/macrdna_sdk.h"
#include "cli/macrdna_service.h"
#include "cli/macrdna_setup.h"
#include "cli/macrdna_uninstall.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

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
	{
		fs::create_directories(root / "lib");
		std::ofstream hsa(root / "lib/libhsa-runtime64.dylib");
		hsa << "hsa";
	}
	std::string env_hsa = format_sdk_env_sh(p);
	CHECK(env_hsa.find("export MACRDNA_HSA_LIB='" + root.string() + "/lib/libhsa-runtime64.dylib'") != std::string::npos,
	      "sdk env missing MACRDNA_HSA_LIB");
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

/* Set (or unset, with nullptr) an environment variable for one scope, then restore it. */
struct ScopedEnv {
	std::string name;
	std::string saved;
	bool had = false;
	ScopedEnv(const char *n, const char *value) : name(n)
	{
		if (const char *old = std::getenv(n)) {
			had = true;
			saved = old;
		}
		if (value)
			::setenv(n, value, 1);
		else
			::unsetenv(n);
	}
	~ScopedEnv()
	{
		if (had)
			::setenv(name.c_str(), saved.c_str(), 1);
		else
			::unsetenv(name.c_str());
	}
	ScopedEnv(const ScopedEnv &) = delete;
	ScopedEnv &operator=(const ScopedEnv &) = delete;
};

static void test_service_plist_render()
{
	InstallPaths p = resolve_install_paths_from_exe("/Users/example/.local/macrdna/bin/macrdna");
	ServiceInstallConfig cfg;
	std::string xml;
	std::string err;
	CHECK(render_macrdnad_plist(p, cfg, "/Users/example/Library/Logs/macrdna", xml, err) == 0,
	      "render macrdnad: %s", err.c_str());
	CHECK(xml.find("com.macrdna.macrdnad") != std::string::npos, "plist missing label");
	CHECK(xml.find("macrdnad") != std::string::npos, "plist missing daemon path");
	CHECK(xml.find("/tmp/macrdnad.sock") != std::string::npos, "plist missing socket");

	ServiceInstallConfig srv = cfg;
	srv.model_path = "/models/caf\xc3\xa9 & co.gguf";
	srv.extra_server_args = {"--alias", "tab\there"};
	std::string serve;
	std::string loom;
	std::string dock;
	CHECK(render_macrdna_serve_plist(p, srv, "/logs", serve, err) == 0, "render serve: %s",
	      err.c_str());
	CHECK(serve.find("<string>/models/caf\xc3\xa9 &amp; co.gguf</string>") !=
	                      std::string::npos &&
	              serve.find("<string>tab\there</string>") != std::string::npos,
	      "serve plist must escape XML and keep valid UTF-8 and TAB byte for byte: %s",
	      serve.c_str());
	CHECK(render_loom_serve_plist(p, srv, "/logs", loom, err) == 0, "render loom: %s",
	      err.c_str());
	CHECK(loom.find("com.macrdna.loom-serve") != std::string::npos, "loom plist missing label");
	ServiceInstallConfig dk = cfg;
	dk.dock_host = "http://dock.example:8080";
	CHECK(render_dock_agent_plist(p, dk, "/logs", dock, err) == 0, "render dock: %s",
	      err.c_str());
	CHECK(dock.find("com.macrdna.dock-agent") != std::string::npos, "dock plist missing label");

	CHECK(is_plist_safe_text("caf\xc3\xa9\ttab\r\n") && is_plist_safe_text("") &&
	              is_plist_safe_text("repl\xef\xbf\xbd") &&
	              is_plist_safe_text("astral\xf0\x9f\x98\x80"),
	      "valid UTF-8 with TAB/CR/LF, U+FFFD, and astral code points is plist-safe");
	for (const char *bad : {"nul\x01", "esc\x1b", "del\x7f", "bad\xff", "trunc\xc3",
	                        "overlong\xc0\xaf", "surrogate\xed\xa0\x80", "big\xf4\x90\x80\x80",
	                        "nonchar\xef\xbf\xbe", "nonchar\xef\xbf\xbf", "\xef\xbf\xbf"}) {
		CHECK(!is_plist_safe_text(bad), "is_plist_safe_text must reject '%s'", bad);
	}

	/* The parser refuses option values a plist cannot carry and names the option. */
	for (const auto &[bad_args, option] :
	     std::vector<std::pair<std::vector<std::string>, std::string>>{
		     {{"--socket", "/tmp/s\x01.sock"}, "--socket"},
		     {{"--model", "/m\xff.gguf"}, "--model"},
		     {{"--model", "/m.gguf", "--mode", "fast\x1b"}, "--mode"},
		     {{"--host", "h\x7f"}, "--host/--listen"},
		     {{"--server", "loom", "--model", "/m", "--preset", "p\xc0\x80"}, "--preset"},
		     {{"--dock-host", "http://h\x02"}, "--dock-host"},
		     {{"--dock-fallback-host", "http://h\xed\xa0\x80"}, "--dock-fallback-host"},
		     {{"--dock-volume", "/Volumes/v\x05"}, "--dock-volume"},
		     {{"--model", "/m\xef\xbf\xbe.gguf"}, "--model"},
		     {{"--host", "h\xef\xbf\xbf"}, "--host/--listen"},
		     {{"--model", "/m.gguf", "--", "--alias", "a\x1b"},
	              "a model server argument"}}) {
		ServiceInstallConfig c2;
		std::string perr;
		CHECK(parse_service_install_args(bad_args, c2, perr) == -EINVAL &&
		              perr.find(option) != std::string::npos &&
		              perr.find("plist") != std::string::npos,
		      "parser must reject a plist-unsafe %s: %s", option.c_str(), perr.c_str());
	}

	/*
	 * The renderers validate every value they embed (inherited environment, install, binary and
	 * log paths, PATH, and configs built without the CLI parser), name the source, and never
	 * rewrite or drop bytes.
	 */
	auto rejects = [&err](int rc, const std::string &out, const char *source) {
		return rc == -EINVAL && out.empty() && err.find(source) != std::string::npos &&
		       err.find("plist") != std::string::npos;
	};
	std::string out;
	for (const char *name : {"MACRDNA_TINYGPU_APP", "MACRDNA_FW_DIR", "MACRDNA_POWER_CONFIG",
	                         "XDG_CONFIG_HOME", "XDG_DATA_HOME"}) {
		ScopedEnv bad(name, "/dir\x01x");
		CHECK(rejects(render_macrdnad_plist(p, cfg, "/logs", out, err), out, name),
		      "control character in %s: %s", name, err.c_str());
	}
	{
		ScopedEnv bad("XDG_DATA_HOME", "/data/\xc3\x28");
		CHECK(rejects(render_macrdnad_plist(p, cfg, "/logs", out, err), out,
		              "XDG_DATA_HOME"),
		      "invalid UTF-8 in XDG_DATA_HOME: %s", err.c_str());
	}
	{
		ScopedEnv bad("MACRDNA_SCOPE_DIR", "/scope\x7f");
		CHECK(rejects(render_macrdna_serve_plist(p, srv, "/logs", out, err), out,
		              "MACRDNA_SCOPE_DIR"),
		      "DEL in MACRDNA_SCOPE_DIR: %s", err.c_str());
	}
	{
		ScopedEnv bad("HOMEBREW_PREFIX", "/opt/brew\x1b");
		CHECK(rejects(render_macrdnad_plist(p, cfg, "/logs", out, err), out, "PATH"),
		      "control character in PATH (macrdnad): %s", err.c_str());
		CHECK(rejects(render_loom_serve_plist(p, srv, "/logs", out, err), out, "PATH"),
		      "control character in PATH (loom-serve): %s", err.c_str());
	}
	{
		/* A runnable python3 whose path holds a control character. */
		char tmpl[] = "/tmp/macrdna_plist_py.XXXXXX";
		char *dir = ::mkdtemp(tmpl);
		CHECK(dir != nullptr, "mkdtemp failed");
		if (dir) {
			const std::string py = std::string(dir) + "/py\x01thon3";
			{
				std::ofstream f(py);
				f << "#!/bin/sh\nexit 0\n";
			}
			::chmod(py.c_str(), 0755);
			ScopedEnv bad("MACRDNA_PYTHON", py.c_str());
			CHECK(rejects(render_dock_agent_plist(p, dk, "/logs", out, err), out,
			              "python3"),
			      "control character in the python3 path: %s", err.c_str());
			fs::remove_all(dir);
		}
	}
	CHECK(rejects(render_macrdnad_plist(p, cfg, "/logs\xff", out, err), out, "log directory"),
	      "invalid UTF-8 in the log directory: %s", err.c_str());
	CHECK(rejects(render_dock_agent_plist(p, dk, "/lo\x01gs", out, err), out, "log directory"),
	      "control character in the dock log directory: %s", err.c_str());
	const InstallPaths bad_prefix = resolve_install_paths_from_exe("/Users/example/pre\x7f"
	                                                               "fix/bin/macrdna");
	CHECK(rejects(render_macrdna_serve_plist(bad_prefix, srv, "/logs", out, err), out,
	              "install prefix"),
	      "DEL in the install prefix: %s", err.c_str());
	CHECK(rejects(render_macrdnad_plist(bad_prefix, cfg, "/logs", out, err), out,
	              "install prefix"),
	      "DEL in the install prefix (macrdnad): %s", err.c_str());

	ServiceInstallConfig direct = cfg;
	direct.socket_path = "/tmp/s\x01";
	CHECK(rejects(render_macrdnad_plist(p, direct, "/logs", out, err), out, "--socket"),
	      "unparsed --socket: %s", err.c_str());
	direct = srv;
	direct.model_path = "/m\xed\xa0\x80.gguf";
	CHECK(rejects(render_macrdna_serve_plist(p, direct, "/logs", out, err), out, "--model"),
	      "surrogate in --model (serve): %s", err.c_str());
	CHECK(rejects(render_loom_serve_plist(p, direct, "/logs", out, err), out, "--model"),
	      "surrogate in --model (loom): %s", err.c_str());
	direct = srv;
	direct.serve_mode = "m\x02";
	CHECK(rejects(render_macrdna_serve_plist(p, direct, "/logs", out, err), out, "--mode"),
	      "unparsed --mode: %s", err.c_str());
	direct = srv;
	direct.loom_preset = "p\xff";
	CHECK(rejects(render_loom_serve_plist(p, direct, "/logs", out, err), out, "--preset"),
	      "unparsed --preset: %s", err.c_str());
	direct = srv;
	direct.listen_host = "h\x1b";
	CHECK(rejects(render_loom_serve_plist(p, direct, "/logs", out, err), out, "--host"),
	      "unparsed --host: %s", err.c_str());
	direct = srv;
	direct.extra_server_args = {"-c", "bad\xc0\x80"};
	CHECK(rejects(render_macrdna_serve_plist(p, direct, "/logs", out, err), out,
	              "model server argument"),
	      "overlong UTF-8 in a server argument (serve): %s", err.c_str());
	CHECK(rejects(render_loom_serve_plist(p, direct, "/logs", out, err), out,
	              "model server argument"),
	      "overlong UTF-8 in a server argument (loom): %s", err.c_str());
	for (const auto &[field, label] :
	     std::vector<std::pair<std::string ServiceInstallConfig::*, const char *>>{
		     {&ServiceInstallConfig::dock_host, "--dock-host"},
		     {&ServiceInstallConfig::dock_fallback_host, "--dock-fallback-host"},
		     {&ServiceInstallConfig::dock_volume, "--dock-volume"}}) {
		direct = dk;
		direct.*field = "v\x03";
		CHECK(rejects(render_dock_agent_plist(p, direct, "/logs", out, err), out, label),
		      "unparsed %s: %s", label, err.c_str());
	}
}

/* Count of occurrences of a whole <string>value</string> element. */
static size_t plist_string_count(const std::string &xml, const std::string &value)
{
	const std::string needle = "<string>" + value + "</string>";
	size_t n = 0u;
	for (size_t at = xml.find(needle); at != std::string::npos;
	     at = xml.find(needle, at + needle.size()))
		++n;
	return n;
}

static bool plist_has_arg(const std::string &xml, const std::string &value)
{
	return plist_string_count(xml, value) > 0u;
}

static void test_service_gaming_display_flags()
{
	const InstallPaths p =
		resolve_install_paths_from_exe("/Users/example/.local/macrdna/bin/macrdna");
	const std::string logs = "/Users/example/Library/Logs/macrdna";
	std::string err;

	/* Defaults: no gaming/display flags, classic slab geometry. */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({}, cfg, err) == 0, "empty args must parse: %s",
		      err.c_str());
		CHECK(!cfg.gaming && !cfg.display && !cfg.desktop,
		      "gaming/display/desktop default off");
		CHECK(cfg.desktop_connector == "auto" && cfg.desktop_poll_ms == 250u,
		      "desktop defaults");
		std::string xml;
		CHECK(render_macrdnad_plist(p, cfg, logs, xml, err) == 0,
		      "render default plist: %s", err.c_str());
		CHECK(!plist_has_arg(xml, "--gaming") && !plist_has_arg(xml, "--display"),
		      "default plist must not carry --gaming/--display");
		CHECK(plist_has_arg(xml, "--slabs") && plist_has_arg(xml, "--max-slabs") &&
		              plist_has_arg(xml, "--slab-mib"),
		      "default plist keeps slab flags");
	}

	/* --gaming: macrdnad's own preset is used; no implicit slab flags. */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({"--gaming"}, cfg, err) == 0,
		      "--gaming parses: %s", err.c_str());
		CHECK(cfg.gaming && !cfg.display, "--gaming sets gaming only");
		std::string xml;
		CHECK(render_macrdnad_plist(p, cfg, logs, xml, err) == 0, "render gaming plist: %s",
		      err.c_str());
		CHECK(plist_string_count(xml, "--gaming") == 1u, "--gaming forwarded once");
		CHECK(!plist_has_arg(xml, "--slabs") && !plist_has_arg(xml, "--max-slabs") &&
		              !plist_has_arg(xml, "--slab-mib"),
		      "gaming must not downgrade the preset with slab flags");
		CHECK(!plist_has_arg(xml, "--display"), "--display absent without request");
	}

	/* --gaming with an explicit slab count: only that flag follows --gaming. */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({"--gaming", "--slabs", "28"}, cfg, err) == 0,
		      "--gaming --slabs 28 parses: %s", err.c_str());
		std::string xml;
		CHECK(render_macrdnad_plist(p, cfg, logs, xml, err) == 0,
		      "render gaming+slabs plist: %s", err.c_str());
		const size_t g = xml.find("<string>--gaming</string>");
		const size_t s = xml.find("<string>--slabs</string>");
		CHECK(g != std::string::npos && s != std::string::npos && g < s,
		      "--gaming must precede explicit --slabs so the override wins");
		CHECK(plist_has_arg(xml, "28"), "explicit slab count forwarded");
		CHECK(!plist_has_arg(xml, "--max-slabs") && !plist_has_arg(xml, "--slab-mib"),
		      "unset slab flags stay at the gaming preset");
	}

	/* Explicit max below explicit slabs is still rejected under --gaming. */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({"--gaming", "--slabs", "12", "--max-slabs", "6"},
		                                 cfg, err) == -EINVAL &&
		              err.find("--max-slabs") != std::string::npos,
		      "explicit max < slabs must be rejected");
	}

	/* --display */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({"--display"}, cfg, err) == 0, "--display parses");
		CHECK(cfg.display && !cfg.desktop, "--display does not imply desktop");
		std::string xml;
		CHECK(render_macrdnad_plist(p, cfg, logs, xml, err) == 0,
		      "render display plist: %s", err.c_str());
		CHECK(plist_string_count(xml, "--display") == 1u && !plist_has_arg(xml, "--gaming"),
		      "--display forwarded, --gaming not");
		ServiceInstallConfig off;
		CHECK(parse_service_install_args(
			      {"--display", "--no-display", "--gaming", "--no-gaming"}, off, err) ==
		                      0 &&
		              !off.display && !off.gaming,
		      "--no-* flags turn options back off");
	}

	/* --desktop implies --display */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args({"--desktop"}, cfg, err) == 0, "--desktop parses");
		CHECK(cfg.desktop && cfg.display, "--desktop implies --display");
		std::string xml;
		CHECK(render_macrdnad_plist(p, cfg, logs, xml, err) == 0,
		      "render desktop plist: %s", err.c_str());
		CHECK(plist_string_count(xml, "--display") == 1u,
		      "macrdnad display engine enabled by --desktop");
		ServiceInstallConfig off;
		CHECK(parse_service_install_args({"--desktop", "--no-desktop"}, off, err) == 0 &&
		              !off.desktop && !off.display,
		      "--no-desktop clears desktop without enabling display");
	}

	/* --desktop conflicts with an explicit --no-display, in either order */
	for (const auto &args : {std::vector<std::string>{"--desktop", "--no-display"},
	                         std::vector<std::string>{"--no-display", "--desktop"}}) {
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args(args, cfg, err) == -EINVAL,
		      "--desktop --no-display must fail");
		CHECK(err.find("--no-display") != std::string::npos, "error names --no-display: %s",
		      err.c_str());
	}

	/* --desktop-connector / --desktop-poll-ms validation */
	{
		ServiceInstallConfig cfg;
		CHECK(parse_service_install_args(
			      {"--desktop-connector", "DP-1.a_b", "--desktop-poll-ms", "500"}, cfg,
			      err) == 0,
		      "valid desktop options parse: %s", err.c_str());
		CHECK(cfg.desktop_connector == "DP-1.a_b" && cfg.desktop_poll_ms == 500u,
		      "desktop options stored");
		CHECK(!cfg.desktop, "desktop options alone do not enable desktop");

		const std::vector<std::vector<std::string>> bad = {
			{"--desktop-connector"},
			{"--desktop-connector", ""},
			{"--desktop-connector", "DP 1"},
			{"--desktop-connector", "a/b"},
			{"--desktop-connector", "<x>"},
			{"--desktop-connector", std::string(32, 'a')},
			{"--desktop-poll-ms"},
			{"--desktop-poll-ms", "49"},
			{"--desktop-poll-ms", "5001"},
			{"--desktop-poll-ms", "abc"},
			{"--desktop-poll-ms", "-5"},
		};
		for (const auto &args : bad) {
			ServiceInstallConfig c;
			CHECK(parse_service_install_args(args, c, err) == -EINVAL,
			      "invalid desktop option must be rejected: %s", args[0].c_str());
		}
		ServiceInstallConfig lo, hi;
		CHECK(parse_service_install_args({"--desktop-poll-ms", "50"}, lo, err) == 0 &&
		              lo.desktop_poll_ms == 50u,
		      "poll lower bound accepted");
		CHECK(parse_service_install_args({"--desktop-poll-ms", "5000"}, hi, err) == 0 &&
		              hi.desktop_poll_ms == 5000u,
		      "poll upper bound accepted");
	}
}

static void test_display_agent_plist_render()
{
	const InstallPaths p =
		resolve_install_paths_from_exe("/Users/example/.local/macrdna/bin/macrdna");
	ServiceInstallConfig cfg;
	cfg.socket_path = "/tmp/custom.sock";
	cfg.desktop = true;
	cfg.desktop_connector = "DP-2";
	cfg.desktop_poll_ms = 125u;
	std::string xml;
	std::string err;
	CHECK(render_display_agent_plist(p, cfg, "/Users/example/Library/Logs/macrdna", xml, err) ==
	              0,
	      "render display-agent plist: %s", err.c_str());

	CHECK(plist_has_arg(xml, "com.macrdna.display-agent"), "label present");
	CHECK(xml.find("macrdna-display-agent</string>") != std::string::npos,
	      "agent binary is first argument");
	CHECK(xml.find("<string>--socket</string>\n\t\t<string>/tmp/custom.sock</string>") !=
	              std::string::npos,
	      "socket argument pair");
	CHECK(xml.find("<string>--connector</string>\n\t\t<string>DP-2</string>") !=
	              std::string::npos,
	      "connector argument pair");
	CHECK(xml.find("<string>--poll-ms</string>\n\t\t<string>125</string>") != std::string::npos,
	      "poll argument pair");
	CHECK(xml.find("<key>ProcessType</key>\n\t<string>Interactive</string>") !=
	              std::string::npos,
	      "display agent runs as an Interactive process (needs the GUI session)");
	CHECK(xml.find("<key>RunAtLoad</key>\n\t<true/>") != std::string::npos &&
	              xml.find("<key>KeepAlive</key>\n\t<true/>") != std::string::npos,
	      "RunAtLoad and KeepAlive set");
	CHECK(xml.find("/Users/example/Library/Logs/macrdna/display-agent.log") !=
	              std::string::npos,
	      "log path");

	CHECK(std::string(display_agent_service_label()) == "com.macrdna.display-agent",
	      "exported label");
	CHECK(is_valid_display_connector("auto") && is_valid_display_connector("HDMI-A-1") &&
	              !is_valid_display_connector("") && !is_valid_display_connector("a b") &&
	              !is_valid_display_connector("-foo") && !is_valid_display_connector("--help"),
	      "connector validation helper");

	/* Control characters in socket, connector, or log directory must fail closed. */
	{
		ServiceInstallConfig bad = cfg;
		bad.socket_path = "/tmp/bad\x01.sock";
		std::string bad_out;
		std::string bad_err;
		CHECK(render_display_agent_plist(p, bad, "/logs", bad_out, bad_err) == -EINVAL &&
		              bad_out.empty() && bad_err.find("--socket") != std::string::npos,
		      "display-agent plist rejects control chars in socket");
	}
	{
		ServiceInstallConfig bad = cfg;
		bad.desktop_connector = "DP\x7f";
		std::string bad_out;
		std::string bad_err;
		CHECK(render_display_agent_plist(p, bad, "/logs", bad_out, bad_err) == -EINVAL &&
		              bad_out.empty() &&
		              bad_err.find("--desktop-connector") != std::string::npos,
		      "display-agent plist rejects DEL in connector");
	}
	{
		std::string bad_out;
		std::string bad_err;
		CHECK(render_display_agent_plist(p, cfg, "/logs\xff", bad_out, bad_err) ==
		                      -EINVAL &&
		              bad_out.empty() && bad_err.find("log directory") != std::string::npos,
		      "display-agent plist rejects invalid UTF-8 in log directory");
	}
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
		CHECK(purged.size() == 4u, "expected 4 purged user directories");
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

static void test_sdk_registration_and_info()
{
	char tmpl[] = "/tmp/macrdna_sdk_reg.XXXXXX";
	char *dir = ::mkdtemp(tmpl);
	CHECK(dir != nullptr, "mkdtemp failed");
	if (!dir)
		return;

	fs::path base(dir);
	fs::path home     = base / "home";
	fs::path sys_icd  = base / "sys_icd";
	fs::path sys_cfg  = base / "sys_cfg" / "sdk.json";
	fs::path prefix_a = base / "prefix_a";
	fs::path prefix_b = base / "prefix_b";

	fs::create_directories(home);
	fs::create_directories(sys_icd);
	fs::create_directories(prefix_a / "bin");
	fs::create_directories(prefix_a / "lib/pkgconfig");
	fs::create_directories(prefix_a / "lib/cmake/macrdna");
	fs::create_directories(prefix_a / "libexec/macrdna");
	fs::create_directories(prefix_a / "share/macrdna/rocm-sysroot/opt/rocm-7.0.0");
	fs::create_directories(prefix_a / "share/vulkan/icd.d");
	fs::create_directories(prefix_b / "bin");
	fs::create_directories(prefix_b / "lib");
	fs::create_directories(prefix_b / "libexec/macrdna");

	auto touch = [](const fs::path &path, const std::string &content) {
		std::ofstream f(path);
		f << content;
	};
	touch(prefix_a / "bin/macrdna", "bin");
	touch(prefix_a / "bin/macrdna-hipcc", "hipcc");
	touch(prefix_a / "lib/libvulkan_radeon.dylib", "vk");
	touch(prefix_a / "lib/libamdhip64.dylib", "hip");
	touch(prefix_a / "lib/libhsa-runtime64.dylib", "hsa");
	touch(prefix_a / "lib/libmlg_drm.dylib", "drm");
	touch(prefix_a / "lib/libdrm_mlg.dylib", "drm_compat");
	touch(prefix_a / "lib/libmacrdna_metal.dylib", "metal");
	touch(prefix_a / "share/macrdna/VERSION", "0.2.0\n");
	touch(prefix_a / "share/vulkan/icd.d/radeon_icd.json",
	      "{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": { \"api_version\": \"1.4.340\", \"library_path\": \"../../../lib/libvulkan_radeon.dylib\" }\n}\n");

	touch(prefix_b / "bin/macrdna", "bin");
	touch(prefix_b / "lib/libvulkan_radeon.dylib", "vk_b");
	touch(prefix_b / "lib/libmacrdna_metal.dylib", "metal_b");

	InstallPaths pa = resolve_install_paths_from_exe((prefix_a / "bin/macrdna").string());
	InstallPaths pb = resolve_install_paths_from_exe((prefix_b / "bin/macrdna").string());

	SdkRegistrationEnv env;
	env.home_dir        = home.string();
	env.system_icd_dirs = {sys_icd.string()};
	env.system_sdk_json = sys_cfg.string();

	/* 1. InTree refusal without --force */
	{
		InstallPaths in_tree;
		in_tree.mode = LayoutMode::InTree;
		in_tree.root = (base / "repo").string();
		SdkRegisterOptions opts;
		SdkRegisterResult r = register_sdk(in_tree, opts, env);
		CHECK(r.exit_code == 1 && !r.sdk_json_written && !r.user_icd_written,
		      "InTree register without --force must fail");
	}

	/* 2. Installed prefix writes sdk.json + user Vulkan ICD */
	{
		SdkRegisterOptions opts;
		SdkRegisterResult r = register_sdk(pa, opts, env);
		CHECK(r.exit_code == 0 && r.sdk_json_written && r.user_icd_written && !r.duplicate_icd_skipped,
		      "Installed register failed: %s", r.message.c_str());
		CHECK(fs::exists(r.sdk_json_path), "sdk.json not written");
		CHECK(fs::exists(r.user_icd_path), "user ICD not written");

		std::ifstream sf(r.sdk_json_path);
		std::string sdata((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
		macrdna::JsonValue sj;
		CHECK(macrdna::json_parse(sdata, sj) == 0 && sj.is_object(), "sdk.json invalid JSON");
		CHECK(sj.find("schema_version") && sj.find("schema_version")->as_int() == 1, "schema_version != 1");
		CHECK(sj.find("prefix") && sj.find("prefix")->as_string() == pa.root, "sdk.json prefix mismatch");
		CHECK(sj.find("version") && sj.find("version")->as_string() == "0.2.0", "sdk.json version mismatch");
		CHECK(sj.find("libs") && sj.find("libs")->find("vulkan") &&
		      sj.find("libs")->find("vulkan")->as_string() == pa.root + "/lib/libvulkan_radeon.dylib",
		      "sdk.json libs.vulkan mismatch");
		CHECK(sj.find("libs") && sj.find("libs")->find("hsa") &&
		      sj.find("libs")->find("hsa")->as_string() == pa.root + "/lib/libhsa-runtime64.dylib",
		      "sdk.json libs.hsa mismatch");

		std::ifstream icdf(r.user_icd_path);
		std::string idata((std::istreambuf_iterator<char>(icdf)), std::istreambuf_iterator<char>());
		macrdna::JsonValue ij;
		CHECK(macrdna::json_parse(idata, ij) == 0 && ij.is_object(), "user ICD invalid JSON");
		const macrdna::JsonValue *icd_obj = ij.find("ICD");
		CHECK(icd_obj && icd_obj->find("api_version") &&
		      icd_obj->find("api_version")->as_string() == "1.4.340",
		      "user ICD api_version mismatch");
		CHECK(icd_obj && icd_obj->find("library_path") &&
		      icd_obj->find("library_path")->as_string() == pa.root + "/lib/libvulkan_radeon.dylib",
		      "user ICD library_path mismatch");
	}

	/* 3. Duplicate ICD suppression when system ICD points to same canonical library */
	{
		touch(sys_icd / "macrdna_radeon_icd.json",
		      "{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": { \"api_version\": \"1.4.340\", \"library_path\": \"" +
		      pa.root + "/lib/libvulkan_radeon.dylib\" }\n}\n");

		SdkDiscoveryStatus st_dup = inspect_sdk_discovery(pa, env);
		CHECK(st_dup.duplicate_icd && st_dup.user_icd_matches_prefix && st_dup.system_icd_matches_prefix,
		      "duplicate_icd must be detected when both user and system ICD point to same lib");

		SdkRegisterOptions opts;
		SdkRegisterResult r = register_sdk(pa, opts, env);
		CHECK(r.exit_code == 0 && r.duplicate_icd_skipped && r.removed_redundant_user_icd && !r.user_icd_written,
		      "duplicate ICD suppression failed: %s", r.message.c_str());
		CHECK(!fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
		      "redundant user ICD must be removed");

		/* --force overrides duplicate suppression */
		SdkRegisterOptions fopts;
		fopts.force = true;
		SdkRegisterResult fr = register_sdk(pa, fopts, env);
		CHECK(fr.exit_code == 0 && fr.user_icd_written && !fr.duplicate_icd_skipped,
		      "--force must write user ICD even when system ICD exists");
		fs::remove(sys_icd / "macrdna_radeon_icd.json");
	}

	/* 4. Symlink refusal on sdk.json and user ICD */
	{
		fs::path decoy = base / "decoy.txt";
		touch(decoy, "DO_NOT_OVERWRITE");
		fs::path sdk_path = home / ".config/macrdna/sdk.json";
		fs::remove(sdk_path);
		fs::create_symlink(decoy, sdk_path);

		SdkRegisterOptions opts;
		SdkRegisterResult r = register_sdk(pa, opts, env);
		CHECK(r.exit_code != 0, "register_sdk must refuse symlinked sdk.json");
		std::ifstream df(decoy);
		std::string dcontent((std::istreambuf_iterator<char>(df)), std::istreambuf_iterator<char>());
		CHECK(dcontent == "DO_NOT_OVERWRITE", "decoy file must not be overwritten through symlink");
		fs::remove(sdk_path);

		fs::path icd_path = home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json";
		fs::remove(icd_path);
		fs::create_symlink(decoy, icd_path);
		SdkRegisterResult r2 = register_sdk(pa, opts, env);
		CHECK(r2.exit_code != 0, "register_sdk must refuse symlinked user ICD");
		fs::remove(icd_path);
	}

	/* 5. unregister_sdk respects prefix ownership and --all */
	{
		SdkRegisterOptions ropts;
		CHECK(register_sdk(pa, ropts, env).exit_code == 0, "re-register pa failed");

		/* Unregistering prefix_b must NOT touch prefix_a's files */
		SdkRegisterOptions uopts;
		SdkRegisterResult ub = unregister_sdk(pb, uopts, env);
		CHECK(ub.exit_code == 0 && !ub.sdk_json_removed && !ub.user_icd_removed,
		      "unregistering unrelated prefix must leave files untouched");
		CHECK(fs::exists(home / ".config/macrdna/sdk.json"), "pa sdk.json must remain");
		CHECK(fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"), "pa user ICD must remain");

		/* Unregistering prefix_a removes both */
		SdkRegisterResult ua = unregister_sdk(pa, uopts, env);
		CHECK(ua.exit_code == 0 && ua.sdk_json_removed && ua.user_icd_removed,
		      "unregistering matching prefix must remove sdk.json and user ICD");
		CHECK(!fs::exists(home / ".config/macrdna/sdk.json"), "pa sdk.json should be gone");
		CHECK(!fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"), "pa user ICD should be gone");

		/* Non-macrdna file must never be deleted even with --all */
		fs::create_directories(home / ".local/share/vulkan/icd.d");
		touch(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json",
		      "{\"file_format_version\":\"1.0.0\",\"ICD\":{\"library_path\":\"/usr/lib/other_vulkan.dylib\"}}\n");
		SdkRegisterOptions all_opts;
		all_opts.all = true;
		SdkRegisterResult uall = unregister_sdk(pb, all_opts, env);
		CHECK(uall.exit_code == 0 && !uall.user_icd_removed,
		      "--all must refuse to delete non-macrdna ICD manifest");
		CHECK(fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
		      "non-macrdna ICD must remain untouched");
		fs::remove(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json");
	}

	/* 6. format_sdk_info_json with offline and online telemetry */
	{
		SdkRegisterOptions ropts;
		CHECK(register_sdk(pa, ropts, env).exit_code == 0, "register pa for info failed");

		std::string j_off = format_sdk_info_json(pa, env, nullptr);
		macrdna::JsonValue jo;
		CHECK(macrdna::json_parse(j_off, jo) == 0 && jo.is_object(), "offline sdk info JSON invalid");
		CHECK(jo.find("schema_version") && jo.find("schema_version")->as_int() == 1, "info schema_version");
		CHECK(jo.find("prefix") && jo.find("prefix")->as_string() == pa.root, "info prefix");
		CHECK(jo.find("daemon") && jo.find("daemon")->find("online") &&
		      !jo.find("daemon")->find("online")->as_bool(), "offline daemon must report online:false");
		CHECK(jo.find("discovery") && jo.find("discovery")->find("sdk_json_matches_prefix") &&
		      jo.find("discovery")->find("sdk_json_matches_prefix")->as_bool(),
		      "discovery.sdk_json_matches_prefix must be true");

		struct macrdna_telemetry_resp telem{};
		std::snprintf(telem.product_name, sizeof(telem.product_name), "AMD Radeon AI PRO R9700");
		telem.gfx_target_version = 120001u;
		telem.vram_total_bytes = 32ull * 1024ull * 1024ull * 1024ull;
		std::string j_on = format_sdk_info_json(pa, env, &telem);
		macrdna::JsonValue jon;
		CHECK(macrdna::json_parse(j_on, jon) == 0 && jon.is_object(), "online sdk info JSON invalid");
		const macrdna::JsonValue *dobj = jon.find("daemon");
		CHECK(dobj && dobj->find("online") && dobj->find("online")->as_bool(), "online daemon flag");
		CHECK(dobj && dobj->find("product_name") &&
		      dobj->find("product_name")->as_string() == "AMD Radeon AI PRO R9700",
		      "online daemon product_name");
		CHECK(dobj && dobj->find("gfx_target") &&
		      dobj->find("gfx_target")->as_string() == "gfx1201",
		      "online daemon gfx_target");
		CHECK(dobj && dobj->find("vram_total_bytes") &&
		      dobj->find("vram_total_bytes")->as_int() == static_cast<int64_t>(telem.vram_total_bytes),
		      "online daemon vram_total_bytes");
	}

	/* 7. refresh_sdk_registration_if_present updates sdk.json and removes stale user ICD */
	{
		fs::remove(prefix_a / "lib/libvulkan_radeon.dylib");
		CHECK(refresh_sdk_registration_if_present(pa, env) == 0,
		      "refresh_sdk_registration_if_present failed");
		CHECK(!fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
		      "refresh must remove stale user ICD when RADV is removed");
		std::ifstream sf(home / ".config/macrdna/sdk.json");
		std::string sdata((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
		macrdna::JsonValue sj;
		CHECK(macrdna::json_parse(sdata, sj) == 0 && sj.find("libs") &&
		      sj.find("libs")->find("vulkan") == nullptr,
		      "refresh must drop libs.vulkan from sdk.json after RADV removal");

		/* When sdk.json does not exist, refresh must be a no-op */
		fs::remove(home / ".config/macrdna/sdk.json");
		CHECK(refresh_sdk_registration_if_present(pa, env) == 0,
		      "refresh with absent sdk.json must return 0");
		CHECK(!fs::exists(home / ".config/macrdna/sdk.json"),
		      "refresh must not create sdk.json when previously unregistered");
	}

	fs::remove_all(base);
}

static void test_discovery_lifecycle_integrations()
{
	FILE *devnull = std::fopen("/dev/null", "w");
	CHECK(devnull != nullptr, "failed to open /dev/null");
	if (!devnull)
		return;

	/* 1. setup --no-register flag & register_sdk hook invocation */
	{
		SetupOptions opts;
		std::string err;
		CHECK(parse_setup_args({"--no-register", "--yes"}, opts, err) == 0 &&
		      opts.no_register && opts.assume_yes,
		      "--no-register flag parsing failed: %s", err.c_str());

		InstallPaths p;
		p.mode        = LayoutMode::Installed;
		p.root        = "/opt/macrdna";
		p.bin_dir     = "/opt/macrdna/bin";
		p.libexec_dir = "/opt/macrdna/libexec/macrdna";
		p.lib_dir     = "/opt/macrdna/lib";
		p.share_dir   = "/opt/macrdna/share/macrdna";
		p.vulkan_icd  = "/opt/macrdna/share/vulkan/icd.d/radeon_icd.json";

		auto make_ready_hooks = [&](int &reg_calls) {
			SetupHooks h;
			h.out = devnull;
			h.err = devnull;
			h.is_stdin_tty = []() { return true; };
			h.sleep_secs   = [](uint32_t) {};
			h.doctor_probes.is_arm64 = []() { return true; };
			h.doctor_probes.file_exists = [](const std::string &) { return true; };
			h.doctor_probes.run_cmd = [](const std::vector<std::string> &argv, std::string &out) -> int {
				if (argv.empty())
					return -1;
				if (argv[0] == "/usr/bin/csrutil") {
					out = "System Integrity Protection status: enabled.\n";
					return 0;
				}
				if (argv[0] == "/usr/bin/codesign") {
					out = "TeamIdentifier=9YG3G8543N\n";
					return 0;
				}
				if (argv[0] == "/usr/bin/systemextensionsctl") {
					out = "*\t*\t9YG3G8543N\torg.tinygrad.tinygpu.driver2 (1/1)\t[activated enabled]\n";
					return 0;
				}
				if (argv[0] == "/usr/sbin/ioreg") {
					out = "      \"compatible\" = <\"pci1002,7551\",\"pciclass,030000\">\n";
					return 0;
				}
				return 1;
			};
			h.doctor_probes.query_daemon = [](const std::string &, struct macrdna_telemetry_resp *resp) {
				if (resp) {
					std::memset(resp, 0, sizeof(*resp));
					std::snprintf(resp->product_name, sizeof(resp->product_name), "R9700");
				}
				return 0;
			};
			h.register_sdk = [&](const InstallPaths &) {
				++reg_calls;
				return 0;
			};
			return h;
		};

		int reg_calls = 0;
		SetupHooks h1 = make_ready_hooks(reg_calls);
		SetupOptions default_opts;
		default_opts.assume_yes = true;
		SetupResult r1 = run_setup(p, default_opts, h1);
		CHECK(r1.exit_code == 0 && r1.sdk_registered && reg_calls == 1,
		      "setup must call register_sdk once by default");

		int no_reg_calls = 0;
		SetupHooks h2 = make_ready_hooks(no_reg_calls);
		SetupOptions skip_opts;
		skip_opts.assume_yes  = true;
		skip_opts.no_register = true;
		SetupResult r2 = run_setup(p, skip_opts, h2);
		CHECK(r2.exit_code == 0 && !r2.sdk_registered && no_reg_calls == 0,
		      "setup --no-register must skip register_sdk");
	}

	/* 2. doctor vulkan_discovery check states */
	{
		InstallPaths p;
		p.mode        = LayoutMode::Installed;
		p.root        = "/opt/macrdna";
		p.bin_dir     = "/opt/macrdna/bin";
		p.libexec_dir = "/opt/macrdna/libexec/macrdna";
		p.lib_dir     = "/opt/macrdna/lib";
		p.share_dir   = "/opt/macrdna/share/macrdna";
		p.vulkan_icd  = "/opt/macrdna/share/vulkan/icd.d/radeon_icd.json";

		auto make_probes = [](SdkDiscoveryStatus ds) {
			DoctorProbes pr;
			pr.is_arm64 = []() { return true; };
			pr.file_exists = [](const std::string &) { return true; };
			pr.run_cmd = [](const std::vector<std::string> &, std::string &) { return 1; };
			pr.query_daemon = [](const std::string &, struct macrdna_telemetry_resp *) { return -ENOENT; };
			pr.inspect_discovery = [ds](const InstallPaths &) { return ds; };
			return pr;
		};
		auto find_vk = [](const std::vector<DoctorCheck> &checks) -> const DoctorCheck * {
			for (const auto &c : checks) {
				if (c.name == "vulkan_discovery")
					return &c;
			}
			return nullptr;
		};

		/* Pass when registered cleanly */
		SdkDiscoveryStatus ds_ok;
		ds_ok.system_icd = "/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json";
		ds_ok.system_icd_matches_prefix = true;
		ds_ok.system_sdk_json = "/Library/Application Support/macrdna/sdk.json";
		ds_ok.sdk_json_matches_prefix = true;
		auto c_ok = run_doctor_checks(p, "/tmp/macrdnad.sock", make_probes(ds_ok));
		const DoctorCheck *v_ok = find_vk(c_ok);
		CHECK(v_ok != nullptr && v_ok->status == CheckStatus::Pass,
		      "doctor vulkan_discovery should pass when registered");

		/* Warn when RADV present but unregistered */
		SdkDiscoveryStatus ds_miss;
		auto c_miss = run_doctor_checks(p, "/tmp/macrdnad.sock", make_probes(ds_miss));
		const DoctorCheck *v_miss = find_vk(c_miss);
		CHECK(v_miss != nullptr && v_miss->status == CheckStatus::Warn &&
		      v_miss->fix.find("macrdna sdk register") != std::string::npos,
		      "doctor vulkan_discovery should warn when unregistered");

		/* Warn when duplicate ICD detected */
		SdkDiscoveryStatus ds_dup = ds_ok;
		ds_dup.user_icd = "/Users/example/.local/share/vulkan/icd.d/macrdna_radeon_icd.json";
		ds_dup.user_icd_matches_prefix = true;
		ds_dup.duplicate_icd = true;
		auto c_dup = run_doctor_checks(p, "/tmp/macrdnad.sock", make_probes(ds_dup));
		const DoctorCheck *v_dup = find_vk(c_dup);
		CHECK(v_dup != nullptr && v_dup->status == CheckStatus::Warn &&
		      v_dup->fix.find("macrdna sdk register") != std::string::npos,
		      "doctor vulkan_discovery should warn on duplicate ICD");
	}

	/* 3. Prefix uninstall removes user sdk.json & Vulkan ICD (and honors --dry-run) */
	{
		char tmpl[] = "/tmp/macrdna_uninst_reg.XXXXXX";
		char *dir = ::mkdtemp(tmpl);
		CHECK(dir != nullptr, "mkdtemp failed");
		if (dir) {
			fs::path base(dir);
			fs::path home   = base / "home";
			fs::path prefix = home / ".local/macrdna";
			fs::create_directories(prefix / "bin");
			fs::create_directories(prefix / "lib");
			fs::create_directories(prefix / "libexec/macrdna");
			{
				std::ofstream(prefix / "bin/macrdna") << "bin";
				std::ofstream(prefix / "libexec/macrdna/macrdnad") << "daemon";
				std::ofstream(prefix / "lib/libvulkan_radeon.dylib") << "vk";
				std::ofstream(prefix / "lib/libmacrdna_metal.dylib") << "metal";
			}
			InstallPaths p = resolve_install_paths_from_exe((prefix / "bin/macrdna").string());
			SdkRegistrationEnv senv;
			senv.home_dir = home.string();
			CHECK(register_sdk(p, SdkRegisterOptions{}, senv).exit_code == 0, "register for uninstall test");
			CHECK(fs::exists(home / ".config/macrdna/sdk.json"), "sdk.json expected before uninstall");
			CHECK(fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
			      "user ICD expected before uninstall");

			UninstallHooks h = make_default_uninstall_hooks();
			h.out = devnull;
			h.err = devnull;
			h.home_dir = [&]() { return home.string(); };
			h.sdk_env  = [&]() { return senv; };
			h.pkg_receipt_exists = [](const std::string &) { return false; };
			h.uninstall_service  = [](const InstallPaths &) { return 0; };
			h.collect_pkg_registrations = [](const std::string &) { return std::vector<std::string>{}; };

			UninstallOptions dry;
			dry.dry_run = true;
			UninstallResult dr = run_uninstall(p, dry, h);
			CHECK(dr.exit_code == 0 && fs::exists(home / ".config/macrdna/sdk.json") &&
			      fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
			      "uninstall --dry-run must not remove registrations");

			UninstallOptions yes;
			yes.assume_yes = true;
			UninstallResult yr = run_uninstall(p, yes, h);
			CHECK(yr.exit_code == 0 && yr.prefix_removed && yr.registrations_removed,
			      "prefix uninstall must remove registrations");
			CHECK(!fs::exists(home / ".config/macrdna/sdk.json"), "sdk.json must be removed");
			CHECK(!fs::exists(home / ".local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
			      "user ICD must be removed");
			fs::remove_all(base);
		}
	}

	/* 4. .pkg owned system registration discovery & elevated uninstall batch */
	{
		char tmpl[] = "/tmp/macrdna_pkg_reg.XXXXXX";
		char *dir = ::mkdtemp(tmpl);
		CHECK(dir != nullptr, "mkdtemp failed");
		if (dir) {
			fs::path sys(dir);
			fs::create_directories(sys / "usr/local/share/vulkan/icd.d");
			fs::create_directories(sys / "usr/local/lib/pkgconfig");
			fs::create_directories(sys / "usr/local/lib/cmake/macrdna");
			fs::create_directories(sys / "Library/Application Support/macrdna");

			/* Owned files */
			{
				std::ofstream(sys / "usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json")
					<< "{\"file_format_version\":\"1.0.0\",\"ICD\":{\"library_path\":\"/opt/macrdna/lib/libvulkan_radeon.dylib\"}}\n";
				std::ofstream(sys / "usr/local/lib/pkgconfig/macrdna-metal.pc")
					<< "prefix=/opt/macrdna\nName: macrdna-metal\n";
				std::ofstream(sys / "Library/Application Support/macrdna/sdk.json")
					<< "{\"schema_version\":1,\"prefix\":\"/opt/macrdna\"}\n";
			}
			fs::create_symlink("/opt/macrdna/lib/cmake/macrdna/macrdnaConfig.cmake",
					   sys / "usr/local/lib/cmake/macrdna/macrdnaConfig.cmake");
			/* Foreign .pc file must NOT be collected */
			{
				std::ofstream(sys / "usr/local/lib/pkgconfig/macrdna-foreign.pc")
					<< "prefix=/some/other/path\nName: macrdna-foreign\n";
			}

			std::vector<std::string> owned = collect_owned_pkg_registrations("/opt/macrdna", sys.string());
			auto has_path = [&](const std::string &needle) {
				for (const auto &s : owned) {
					if (s == needle)
						return true;
				}
				return false;
			};
			CHECK(has_path("/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json"),
			      "must collect owned .pkg Vulkan ICD");
			CHECK(has_path("/usr/local/lib/pkgconfig/macrdna-metal.pc"),
			      "must collect owned .pkg pkg-config file");
			CHECK(!has_path("/usr/local/lib/pkgconfig/macrdna-foreign.pc"),
			      "must NOT collect foreign pkg-config file");
			CHECK(has_path("/usr/local/lib/cmake/macrdna"),
			      "must collect owned .pkg cmake dir when only containing owned symlink");
			CHECK(has_path("/Library/Application Support/macrdna"),
			      "must collect owned .pkg Application Support dir when only containing owned sdk.json");

			/* Verify run_uninstall includes owned registrations in elevated rm command */
			InstallPaths p;
			p.mode = LayoutMode::Installed;
			p.root = "/opt/macrdna";
			p.libexec_dir = "/opt/macrdna/libexec/macrdna";
			std::vector<std::string> rm_argv;
			UninstallHooks h;
			h.out = devnull;
			h.err = devnull;
			h.home_dir = []() { return std::string("/nonexistent/home"); };
			h.pkg_receipt_exists = [](const std::string &id) { return id == "com.macrdna.pkg.core"; };
			h.path_exists = [](const std::string &path) {
				return path == "/opt/macrdna/libexec/macrdna/macrdnad";
			};
			h.uninstall_service = [](const InstallPaths &) { return 0; };
			h.collect_pkg_registrations = [&](const std::string &pref) {
				return collect_owned_pkg_registrations(pref, sys.string());
			};
			h.run_cmd = [&](const std::vector<std::string> &argv) {
				if (argv.size() >= 2u && argv[1] == "/bin/rm")
					rm_argv = argv;
				return 0;
			};
			UninstallOptions opts;
			opts.assume_yes = true;
			UninstallResult r = run_uninstall(p, opts, h);
			CHECK(r.exit_code == 0 && r.prefix_removed && r.registrations_removed,
			      "pkg uninstall with registrations failed");
			auto rm_has = [&](const std::string &needle) {
				for (const auto &a : rm_argv) {
					if (a == needle)
						return true;
				}
				return false;
			};
			CHECK(rm_has("/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json") &&
			      rm_has("/usr/local/lib/pkgconfig/macrdna-metal.pc") &&
			      rm_has("/usr/local/lib/cmake/macrdna") &&
			      rm_has("/Library/Application Support/macrdna"),
			      "pkg rm command missing owned registration paths");

			fs::remove_all(sys);
		}
	}

	std::fclose(devnull);
}
static void test_firmware_all_and_offline_status()
{
	std::string prev_xdg = std::getenv("XDG_DATA_HOME") ? std::getenv("XDG_DATA_HOME") : "";
	bool had_xdg = (std::getenv("XDG_DATA_HOME") != nullptr);
	std::string prev_home = std::getenv("HOME") ? std::getenv("HOME") : "";
	bool had_home = (std::getenv("HOME") != nullptr);
	auto restore_env = [&]() {
		if (had_xdg)
			::setenv("XDG_DATA_HOME", prev_xdg.c_str(), 1);
		else
			::unsetenv("XDG_DATA_HOME");
		if (had_home)
			::setenv("HOME", prev_home.c_str(), 1);
		else
			::unsetenv("HOME");
	};

	char tmpl[] = "/tmp/macrdna_fw_cli_test_XXXXXX";
	char *raw = ::mkdtemp(tmpl);
	CHECK(raw != nullptr, "mkdtemp for firmware-all CLI test failed");
	if (!raw)
		return;
	const fs::path root(raw);
	const fs::path xdg = root / "xdg_data";
	const fs::path repo = root / "fake_repo";
	fs::create_directories(xdg);
	fs::create_directories(repo / "amdgpu/sub");
	fs::create_directories(repo / "LICENSES");

	::setenv("XDG_DATA_HOME", xdg.c_str(), 1);
	CHECK(user_firmware_dir() == (xdg / "macrdna/firmware/amdgpu").string(),
	      "user_firmware_dir should use XDG_DATA_HOME");
	CHECK(!user_firmware_all_installed(), "firmware-all must start uninstalled");

	/* Relative XDG_DATA_HOME falls back to HOME */
	::setenv("XDG_DATA_HOME", "relative/xdg", 1);
	::setenv("HOME", (root / "fake_home").c_str(), 1);
	CHECK(user_firmware_dir() ==
	              (root / "fake_home/.local/share/macrdna/firmware/amdgpu").string(),
	      "relative XDG_DATA_HOME must fall back to HOME");
	::setenv("XDG_DATA_HOME", xdg.c_str(), 1);

	/* Write synthetic repo files: WHENCE, LICENSE.amdgpu, two .bin files, a dotfile, and a symlink */
	{
		std::ofstream(repo / "WHENCE") << "whence-test";
		std::ofstream(repo / "LICENSES/LICENSE.amdgpu") << "license-test";
		std::ofstream(repo / "amdgpu/gc_11_0_0_me.bin") << "0123456789abcdef";
		std::ofstream(repo / "amdgpu/sub/nested.bin") << "fedcba9876543210";
		std::ofstream(repo / "amdgpu/.hidden.bin") << "hidden0123456789";
		std::ofstream(repo / "amdgpu/README.txt") << "not-a-bin";
	}
	fs::create_symlink(repo / "amdgpu/gc_11_0_0_me.bin", repo / "amdgpu/link.bin");

	/* Verify SHA-256 + size lock check (SHA-256 of "0123456789abcdef") */
	const FirmwareLockEntry good_entries[] = {
		{"amdgpu/gc_11_0_0_me.bin",
	         "9f9f5111f7b27a781f1f1ddde5ebc2dd2b796bfc7365c9c28b548e564176929f", 16u},
	};
	std::string err;
	CHECK(verify_firmware_lock_entries(repo.string(), good_entries, 1u, &err) == 0,
	      "valid lock entry failed verification: %s", err.c_str());

	const FirmwareLockEntry bad_sha[] = {
		{"amdgpu/gc_11_0_0_me.bin",
	         "0000000000000000000000000000000000000000000000000000000000000000", 16u},
	};
	CHECK(verify_firmware_lock_entries(repo.string(), bad_sha, 1u, &err) != 0,
	      "bad SHA-256 must fail verification");

	const FirmwareLockEntry bad_size[] = {
		{"amdgpu/gc_11_0_0_me.bin",
	         "9f9f5111f7b27a781f1f1ddde5ebc2dd2b796bfc7365c9c28b548e564176929f", 99u},
	};
	CHECK(verify_firmware_lock_entries(repo.string(), bad_size, 1u, &err) != 0,
	      "bad size must fail verification");

	const FirmwareLockEntry symlink_entry[] = {
		{"amdgpu/link.bin",
	         "9f9f5111f7b27a781f1f1ddde5ebc2dd2b796bfc7365c9c28b548e564176929f", 16u},
	};
	CHECK(verify_firmware_lock_entries(repo.string(), symlink_entry, 1u, &err) != 0,
	      "symlink entry must fail verification");
	const FirmwareLockEntry traversal_entry[] = {
		{"../etc/passwd",
	         "0000000000000000000000000000000000000000000000000000000000000000", 1u},
	};
	CHECK(verify_firmware_lock_entries(repo.string(), traversal_entry, 1u, &err) != 0,
	      "path traversal entry must fail verification");

	/* Stage into user firmware root and verify atomic install, list reporting, and removal */
	const fs::path user_fw_root = xdg / "macrdna/firmware";
	size_t staged_bins = 0u;
	CHECK(stage_firmware_amdgpu_dir(repo.string(), user_fw_root.string(), "20260916",
	                                "ab23307cfe7f9366c819025ca3e4778299bc2db2", &staged_bins,
	                                &err) == 0,
	      "stage_firmware_amdgpu_dir failed: %s", err.c_str());
	CHECK(staged_bins == 2u,
	      "expected exactly 2 staged .bin files (skipping symlink/dotfile/txt), got %zu",
	      staged_bins);
	CHECK(fs::exists(user_fw_root / "amdgpu/gc_11_0_0_me.bin") &&
	              fs::exists(user_fw_root / "amdgpu/sub/nested.bin") &&
	              fs::exists(user_fw_root / "amdgpu/WHENCE") &&
	              fs::exists(user_fw_root / "amdgpu/LICENSE.amdgpu"),
	      "staged firmware files or license notices missing");
	CHECK(!fs::exists(user_fw_root / "amdgpu/link.bin") &&
	              !fs::exists(user_fw_root / "amdgpu/.hidden.bin") &&
	              !fs::exists(user_fw_root / "amdgpu/README.txt"),
	      "symlink, dotfile, or non-bin must not be staged");

	std::string ver;
	size_t fcount = 0u;
	CHECK(user_firmware_all_installed(&ver, &fcount) && ver == "20260916" && fcount == 2u,
	      "user_firmware_all_installed metadata mismatch");

	InstallPaths fake_prefix;
	fake_prefix.mode = LayoutMode::Installed;
	fake_prefix.root = (root / "prefix").string();
	fake_prefix.share_dir = fake_prefix.root + "/share/macrdna";
	fake_prefix.manifest_path = fake_prefix.share_dir + "/install.json";
	std::string list_txt = format_runtime_list_text(fake_prefix, nullptr);
	std::string list_json = format_runtime_list_json(fake_prefix, nullptr);
	CHECK(list_txt.find("firmware-all  installed (20260916)") != std::string::npos,
	      "runtime list text should show user firmware-all installed: %s", list_txt.c_str());
	CHECK(list_json.find("\"installed\":true,\"name\":\"firmware-all\"") != std::string::npos,
	      "runtime list JSON should show user firmware-all installed: %s", list_json.c_str());

	/* Re-staging over an existing directory replaces it cleanly */
	CHECK(stage_firmware_amdgpu_dir(repo.string(), user_fw_root.string(), "20260916",
	                                "ab23307cfe7f9366c819025ca3e4778299bc2db2", &staged_bins,
	                                &err) == 0 &&
	              staged_bins == 2u,
	      "atomic restage over existing firmware-all failed");

	/* Removal cleans up user firmware and second removal returns -ENOENT */
	CHECK(remove_user_firmware_all(&err) == 0, "remove_user_firmware_all failed: %s",
	      err.c_str());
	CHECK(!user_firmware_all_installed(), "firmware-all must report uninstalled after remove");
	CHECK(remove_user_firmware_all(&err) == -ENOENT,
	      "second remove_user_firmware_all must return -ENOENT");

	/* Offline status log hint extraction & formatting */
	const std::string log_sample =
		"=== macrdnad (Zero-SIP AMD RDNA 4 Userspace Daemon) ===\n"
		"[macrdnad] version 0.3.1 build abc123\n"
		"[macrdna] Timed out connecting to TinyGPU server at /tmp/tinygpu.sock\x1b[31m\n"
		"=== macrdnad (Zero-SIP AMD RDNA 4 Userspace Daemon) ===\n"
		"[macrdnad] version 0.3.1 build abc123\n";
	const std::string hint = extract_last_daemon_log_hint(log_sample);
	CHECK(hint == "[macrdna] Timed out connecting to TinyGPU server at /tmp/tinygpu.sock[31m",
	      "unexpected log hint: '%s'", hint.c_str());
	CHECK(extract_last_daemon_log_hint("=== macrdnad ===\n[macrdnad] version 0.3.1\n").empty(),
	      "banner-only log must yield empty hint");

	const std::string no_egpu_msg = format_daemon_offline_summary(
		"/tmp/macrdnad.sock", -ENOENT, "spawn scheduled", hint, false);
	CHECK(no_egpu_msg.find("macrdnad is offline (/tmp/macrdnad.sock:") != std::string::npos &&
	              no_egpu_msg.find("no AMD GPU detected on PCIe") != std::string::npos &&
	              no_egpu_msg.find("last log: " + hint) != std::string::npos &&
	              no_egpu_msg.find("Plug in your Thunderbolt AMD GPU enclosure") !=
	                      std::string::npos,
	      "offline no-eGPU summary missing expected context: %s", no_egpu_msg.c_str());

	const std::string with_egpu_msg = format_daemon_offline_summary(
		"/tmp/macrdnad.sock", -ENOENT, "spawn scheduled", hint, true);
	CHECK(with_egpu_msg.find("ThrottleInterval") != std::string::npos &&
	              with_egpu_msg.find("inspect startup errors") != std::string::npos,
	      "offline with-eGPU summary missing expected context: %s", with_egpu_msg.c_str());

	const std::string stopped_msg = format_daemon_offline_summary(
		"/tmp/macrdnad.sock", -ENOENT, "installed (stopped)", "", false);
	CHECK(stopped_msg.find("macrdna service start") != std::string::npos,
	      "stopped service summary should mention start command");

	const std::string uninstalled_msg = format_daemon_offline_summary(
		"/tmp/macrdnad.sock", -ENOENT, "not installed", "", false);
	CHECK(uninstalled_msg.find("macrdna service install") != std::string::npos,
	      "uninstalled service summary should mention install command");

	restore_env();
	fs::remove_all(root);
}

int main()
{
	test_paths_and_sdk_env();
	test_runtime_catalog();
	test_gpu_device_amd_and_both();
	test_app_lifecycle_isolation();
	test_service_plist_render();
	test_service_gaming_display_flags();
	test_display_agent_plist_render();
	test_setup_args_and_flow();
	test_uninstall_args_and_flow();
	test_sdk_registration_and_info();
	test_discovery_lifecycle_integrations();
	test_firmware_all_and_offline_status();

	if (g_failures == 0) {
		std::printf("ALL MACRDNA CLI OFFLINE TESTS PASSED (10/10 suites)\n");
		return 0;
	}
	std::fprintf(stderr, "MACRDNA CLI TESTS FAILED (%d failures)\n", g_failures);
	return 1;
}
