/*
 * macrdna CLI: src/cli/macrdna_setup.cpp
 */

#include "cli/macrdna_setup.h"
#include "cli/macrdna_daemon_check.h"
#include "cli/macrdna_runtime.h"
#include "cli/macrdna_service.h"
#include "cli/macrdna_sdk.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace macrdna::cli {
namespace {

constexpr const char *kTinyGpuBinSuffix = "/Contents/MacOS/TinyGPU";
constexpr const char *kTinyGpuTeamId    = "9YG3G8543N";
constexpr const char *kTinyGpuDextId    = "org.tinygrad.tinygpu.driver2";
constexpr const char *kDriverExtSettingsUrl =
	"x-apple.systempreferences:com.apple.LoginItems-Settings.extension";

void print_setup_usage(FILE *out)
{
	std::fprintf(
		out,
		"Usage: macrdna setup [options]\n"
		"\n"
		"Guided first-run setup for Apple Silicon macOS (SIP stays enabled):\n"
		"  1. Verify Apple Silicon host, macOS 15+, SIP, and macrdna prefix\n"
		"  2. Install stock Apple-signed TinyGPU.app and activate its DriverKit extension\n"
		"  3. Check Thunderbolt AMD GPU visibility\n"
		"  4. Optionally install and verify the com.macrdna.macrdnad LaunchAgent\n"
		"\n"
		"Options:\n"
		"  -y, --yes             Accept default prompts non-interactively\n"
		"  --no-service          Skip installing the com.macrdna.macrdnad LaunchAgent\n"
		"  --no-wait             Do not poll while waiting for DriverKit extension approval\n"
		"  --no-register         Skip registering Vulkan ICD and ~/.config/macrdna/sdk.json\n"
		"  --wait-secs N         Seconds to wait for DriverKit approval (default: 120, 0..3600)\n"
		"  --socket PATH         Daemon Unix socket path (default: $MACRDNA_SOCKET or /tmp/macrdnad.sock)\n"
		"  -h, --help            Show this help\n");
}

bool parse_u32_bounded(const std::string &s, uint32_t max_val, uint32_t &out)
{
	if (s.empty())
		return false;
	for (char c : s) {
		if (!std::isdigit(static_cast<unsigned char>(c)))
			return false;
	}
	errno = 0;
	char *end = nullptr;
	unsigned long v = std::strtoul(s.c_str(), &end, 10);
	if (errno != 0 || !end || *end != '\0' || v > max_val)
		return false;
	out = static_cast<uint32_t>(v);
	return true;
}

std::string resolve_tinygpu_app_path()
{
	const char *env = std::getenv("MACRDNA_TINYGPU_APP");
	std::string app = (env && env[0] != '\0') ? std::string(env) : std::string("/Applications/TinyGPU.app");
	while (app.size() > 1u && app.back() == '/')
		app.pop_back();
	const std::string suffix = kTinyGpuBinSuffix;
	if (app.empty() || app[0] != '/' || app == "/" || app == suffix)
		return {};
	if (app.size() > suffix.size() &&
	    app.compare(app.size() - suffix.size(), suffix.size(), suffix) == 0) {
		app.resize(app.size() - suffix.size());
	}
	return app;
}

bool check_dext_activated(const DoctorProbes &probes)
{
	if (!probes.run_cmd)
		return false;
	std::string ext_out;
	int rc = probes.run_cmd({"/usr/bin/systemextensionsctl", "list"}, ext_out);
	if (rc != 0)
		return false;
	std::istringstream iss(ext_out);
	std::string line;
	while (std::getline(iss, line)) {
		if (line.find(kTinyGpuDextId) != std::string::npos &&
		    line.find("activated enabled") != std::string::npos) {
			return true;
		}
	}
	return false;
}

enum class TinyGpuState : uint8_t {
	InvalidEnv,
	Missing,
	BadSignature,
	NeedsApproval,
	Ready,
};

TinyGpuState inspect_tinygpu_state(const DoctorProbes &probes, std::string &app_dir)
{
	app_dir = resolve_tinygpu_app_path();
	if (app_dir.empty())
		return TinyGpuState::InvalidEnv;

	const std::string app_bin = app_dir + kTinyGpuBinSuffix;
	if (!probes.file_exists || !probes.file_exists(app_bin))
		return TinyGpuState::Missing;

	std::string verify_out;
	int verify_rc = probes.run_cmd
				? probes.run_cmd({"/usr/bin/codesign", "--verify", "--deep", "--strict",
						  "--", app_dir},
						 verify_out)
				: -1;
	std::string sig_out;
	int sig_rc = probes.run_cmd
			     ? probes.run_cmd({"/usr/bin/codesign", "-dv", "--verbose=2", "--", app_dir},
					      sig_out)
			     : -1;
	const std::string want = std::string("TeamIdentifier=") + kTinyGpuTeamId;
	bool team_ok = false;
	if (verify_rc == 0 && sig_rc == 0) {
		std::istringstream iss(sig_out);
		std::string line;
		while (std::getline(iss, line)) {
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			if (line == want) {
				team_ok = true;
				break;
			}
		}
	}
	if (!team_ok)
		return TinyGpuState::BadSignature;

	return check_dext_activated(probes) ? TinyGpuState::Ready : TinyGpuState::NeedsApproval;
}

const DoctorCheck *find_check(const std::vector<DoctorCheck> &checks, const char *name)
{
	for (const auto &c : checks) {
		if (c.name == name)
			return &c;
	}
	return nullptr;
}

int run_subprocess_inherit(const std::vector<std::string> &argv)
{
	if (argv.empty())
		return -EINVAL;
	pid_t pid = ::fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		std::vector<char *> cargv;
		cargv.reserve(argv.size() + 1u);
		for (const auto &s : argv)
			cargv.push_back(const_cast<char *>(s.c_str()));
		cargv.push_back(nullptr);
		::execvp(cargv[0], cargv.data());
		_exit(127);
	}
	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128;
}

bool default_confirm(const std::string &prompt, bool default_yes)
{
	std::fprintf(stdout, "%s [%s]: ", prompt.c_str(), default_yes ? "Y/n" : "y/N");
	std::fflush(stdout);
	std::string line;
	if (!std::getline(std::cin, line))
		return false;
	size_t i = 0u;
	while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])))
		++i;
	if (i >= line.size())
		return default_yes;
	char c = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
	if (c == 'y')
		return true;
	if (c == 'n')
		return false;
	return false;
}

std::string format_telemetry_summary(const struct macrdna_telemetry_resp &resp)
{
	std::ostringstream oss;
	char name[sizeof(resp.product_name)];
	std::memcpy(name, resp.product_name, sizeof(name));
	name[sizeof(name) - 1u] = '\0';
	if (name[0] != '\0')
		oss << name;
	else
		oss << "AMD GPU";
	if (resp.sensor_valid_mask & MACRDNA_SENSOR_TEMP_VALID) {
		oss << ", " << std::fixed << std::setprecision(1)
		    << (static_cast<double>(resp.gpu_temp_mc) / 1000.0) << " C";
	}
	if (resp.sensor_valid_mask & MACRDNA_SENSOR_MEM_VALID) {
		oss << ", VRAM " << (resp.vram_used_bytes / (1024ull * 1024ull))
		    << "/" << (resp.vram_total_bytes / (1024ull * 1024ull)) << " MiB";
	}
	oss << ", DART " << (resp.dart_used_bytes / (1024ull * 1024ull))
	    << "/" << (resp.dart_pool_bytes / (1024ull * 1024ull)) << " MiB";
	return oss.str();
}

} /* namespace */

int parse_setup_args(const std::vector<std::string> &args,
		     SetupOptions &opts,
		     std::string &err)
{
	err.clear();
	for (size_t i = 0u; i < args.size(); ++i) {
		const std::string &a = args[i];
		if (a == "-h" || a == "--help") {
			opts.show_help = true;
			return 0;
		}
		if (a == "-y" || a == "--yes") {
			opts.assume_yes = true;
			continue;
		}
		if (a == "--no-service") {
			opts.skip_service = true;
			continue;
		}
		if (a == "--no-wait") {
			opts.no_wait = true;
			continue;
		}
		if (a == "--no-register") {
			opts.no_register = true;
			continue;
		}
		if (a == "--wait-secs") {
			if (i + 1u >= args.size()) {
				err = "--wait-secs requires a value";
				return -EINVAL;
			}
			uint32_t v = 0u;
			if (!parse_u32_bounded(args[++i], 3600u, v)) {
				err = "invalid --wait-secs value '" + args[i] + "' (expected integer 0..3600)";
				return -EINVAL;
			}
			opts.wait_secs = v;
			continue;
		}
		if (a == "--socket") {
			if (i + 1u >= args.size() || args[i + 1u].empty()) {
				err = "--socket requires a non-empty path";
				return -EINVAL;
			}
			opts.socket_path = args[++i];
			continue;
		}
		err = "unknown option: " + a;
		return -EINVAL;
	}
	return 0;
}

SetupHooks make_default_setup_hooks()
{
	SetupHooks h;
	h.doctor_probes = make_default_doctor_probes();
	h.is_stdin_tty  = []() { return ::isatty(STDIN_FILENO) != 0; };
	h.confirm       = default_confirm;
	h.install_tinygpu = [](const InstallPaths &paths) {
		return cmd_runtime(paths, {"install", "tinygpu"});
	};
	h.activate_tinygpu_dext = [](const std::string &app_bin) {
		return run_subprocess_inherit({app_bin, "install"});
	};
	h.open_driver_ext_settings = []() {
		return run_subprocess_inherit({"/usr/bin/open", kDriverExtSettingsUrl});
	};
	h.install_service = [](const InstallPaths &paths, const std::string &socket_path) {
		return cmd_service(paths, {"install", "--socket", socket_path});
	};
	h.register_sdk = [](const InstallPaths &paths) {
		if (paths.mode != LayoutMode::Installed)
			return 0;
		SdkRegisterOptions ropts;
		SdkRegisterResult r = register_sdk(paths, ropts, make_default_sdk_registration_env());
		return r.exit_code;
	};
	h.sleep_secs = [](uint32_t secs) {
		if (secs > 0u)
			::sleep(secs);
	};
	h.out = stdout;
	h.err = stderr;
	return h;
}

SetupResult run_setup(const InstallPaths &paths,
		      const SetupOptions &opts,
		      const SetupHooks &hooks)
{
	SetupResult res;
	FILE *out = hooks.out ? hooks.out : stdout;
	FILE *err = hooks.err ? hooks.err : stderr;
	const std::string sock = opts.socket_path.empty() ? default_socket_path() : opts.socket_path;
	const bool is_tty = hooks.is_stdin_tty ? hooks.is_stdin_tty() : false;

	auto ask = [&](const std::string &prompt, bool default_yes) -> bool {
		if (opts.assume_yes)
			return true;
		if (!is_tty)
			return false;
		return hooks.confirm ? hooks.confirm(prompt, default_yes) : default_yes;
	};

	std::fprintf(out, "macrdna setup — Apple Silicon zero-SIP AMD RDNA GPU onboarding\n");

	/* ------------------------------------------------------------------ */
	/* Step 1: Host & installed prefix                                     */
	/* ------------------------------------------------------------------ */
	std::fprintf(out, "\n[1/4] Checking host and macrdna installation...\n");
	const std::vector<DoctorCheck> initial = run_doctor_checks(paths, sock, hooks.doctor_probes);
	const DoctorCheck *host_chk   = find_check(initial, "host");
	const DoctorCheck *prefix_chk = find_check(initial, "prefix");

	if (host_chk) {
		std::fprintf(out, "  host:   %s\n", host_chk->detail.c_str());
		if (host_chk->status == CheckStatus::Fail) {
			if (!host_chk->fix.empty())
				std::fprintf(err, "  -> %s\n", host_chk->fix.c_str());
			res.exit_code = 1;
			return res;
		}
	}
	if (prefix_chk) {
		std::fprintf(out, "  prefix: %s\n", prefix_chk->detail.c_str());
		if (prefix_chk->status == CheckStatus::Fail) {
			if (!prefix_chk->fix.empty())
				std::fprintf(err, "  -> %s\n", prefix_chk->fix.c_str());
			res.exit_code = 1;
			return res;
		}
		if (prefix_chk->status == CheckStatus::Warn && !prefix_chk->fix.empty())
			std::fprintf(out, "  note:   %s\n", prefix_chk->fix.c_str());
	}

	/* ------------------------------------------------------------------ */
	/* Step 2: Stock Apple-signed TinyGPU.app & DriverKit extension        */
	/* ------------------------------------------------------------------ */
	std::fprintf(out, "\n[2/4] Checking stock Apple-signed TinyGPU.app & DriverKit extension...\n");
	std::string app_dir;
	TinyGpuState tg = inspect_tinygpu_state(hooks.doctor_probes, app_dir);
	bool ran_tinygpu_installer = false;

	if (tg == TinyGpuState::InvalidEnv) {
		const char *env = std::getenv("MACRDNA_TINYGPU_APP");
		std::fprintf(err,
			     "  error: MACRDNA_TINYGPU_APP=%s does not name a TinyGPU.app bundle.\n"
			     "  -> Unset MACRDNA_TINYGPU_APP or point it at /Applications/TinyGPU.app.\n",
			     env ? env : "");
		res.exit_code = 1;
		return res;
	}

	if (tg == TinyGpuState::BadSignature) {
		std::fprintf(err,
			     "  error: %s failed Apple code-signature / TeamIdentifier=%s verification.\n"
			     "  -> Remove %s and re-run 'macrdna setup' to install the verified stock TinyGPU.app.\n",
			     app_dir.c_str(), kTinyGpuTeamId, app_dir.c_str());
		res.exit_code = 1;
		return res;
	}

	if (tg == TinyGpuState::Missing) {
		std::fprintf(out, "  %s is not installed.\n", app_dir.c_str());
		if (!opts.assume_yes && !is_tty) {
			std::fprintf(err,
				     "  -> Non-interactive terminal: re-run with 'macrdna setup --yes' or "
				     "'macrdna runtime install tinygpu'.\n");
			res.exit_code = 1;
			return res;
		}
		if (!ask("  Install verified stock Apple-signed TinyGPU.app now?", true)) {
			std::fprintf(out,
				     "  Skipped. Install it later with 'macrdna runtime install tinygpu', "
				     "then re-run 'macrdna setup'.\n");
			res.exit_code = 1;
			return res;
		}
		int rc = hooks.install_tinygpu ? hooks.install_tinygpu(paths) : -ENOSYS;
		if (rc != 0) {
			std::fprintf(err, "  error: TinyGPU.app installation failed (exit %d).\n", rc);
			res.exit_code = 1;
			return res;
		}
		ran_tinygpu_installer = true;
		tg = inspect_tinygpu_state(hooks.doctor_probes, app_dir);
		if (tg == TinyGpuState::Missing || tg == TinyGpuState::BadSignature || tg == TinyGpuState::InvalidEnv) {
			std::fprintf(err,
				     "  error: TinyGPU.app is still not verified at %s after install.\n",
				     app_dir.c_str());
			res.exit_code = 1;
			return res;
		}
	}

	res.tinygpu_installed = true;

	bool step2_acted = ran_tinygpu_installer;

	if (tg == TinyGpuState::NeedsApproval) {
		const std::string app_bin = app_dir + kTinyGpuBinSuffix;
		if (!ran_tinygpu_installer && hooks.activate_tinygpu_dext) {
			step2_acted = true;
			std::fprintf(out, "  Requesting DriverKit extension activation (%s install)...\n",
				     app_bin.c_str());
			std::fflush(out);
			(void)hooks.activate_tinygpu_dext(app_bin);
			if (check_dext_activated(hooks.doctor_probes))
				tg = TinyGpuState::Ready;
		}
	}

	if (tg == TinyGpuState::NeedsApproval) {
		step2_acted = true;
		std::fprintf(out,
			     "  DriverKit extension (%s) needs approval in macOS System Settings:\n"
			     "    System Settings > General > Login Items & Extensions > Driver Extensions > TinyGPU\n",
			     kTinyGpuDextId);
		if (hooks.open_driver_ext_settings) {
			std::fprintf(out, "  Opening System Settings (Driver Extensions)...\n");
			std::fflush(out);
			(void)hooks.open_driver_ext_settings();
		}
		if (!opts.no_wait && opts.wait_secs > 0u) {
			std::fprintf(out, "  Waiting up to %us for TinyGPU extension approval...\n",
				     opts.wait_secs);
			std::fflush(out);
			uint32_t waited = 0u;
			while (waited < opts.wait_secs) {
				const uint32_t step = std::min<uint32_t>(2u, opts.wait_secs - waited);
				if (hooks.sleep_secs)
					hooks.sleep_secs(step);
				waited += step;
				if (check_dext_activated(hooks.doctor_probes)) {
					tg = TinyGpuState::Ready;
					break;
				}
			}
		}
		if (tg != TinyGpuState::Ready) {
			std::fprintf(err,
				     "  DriverKit extension is not active yet.\n"
				     "  -> Approve TinyGPU in System Settings > General > Login Items & Extensions > Driver Extensions,\n"
				     "     then re-run 'macrdna setup'.\n");
			res.exit_code = 1;
			return res;
		}
	}

	res.dext_active = true;
	std::fprintf(out, "  TinyGPU.app verified (%s) and %s activated.\n",
		     kTinyGpuTeamId, kTinyGpuDextId);

	/* ------------------------------------------------------------------ */
	/* Step 3: Thunderbolt AMD GPU visibility                              */
	/* ------------------------------------------------------------------ */
	std::fprintf(out, "\n[3/4] Checking Thunderbolt AMD GPU visibility...\n");
	std::vector<DoctorCheck> post_step2;
	const std::vector<DoctorCheck> &gpu_checks =
		step2_acted ? (post_step2 = run_doctor_checks(paths, sock, hooks.doctor_probes)) : initial;
	const DoctorCheck *gpu_chk = find_check(gpu_checks, "egpu_hardware");
	if (gpu_chk && gpu_chk->status == CheckStatus::Pass) {
		res.egpu_detected = true;
		std::fprintf(out, "  %s\n", gpu_chk->detail.c_str());
	} else {
		std::fprintf(out, "  warning: %s\n",
			     gpu_chk ? gpu_chk->detail.c_str() : "No AMD GPU detected on PCIe/Thunderbolt");
		if (gpu_chk && !gpu_chk->fix.empty())
			std::fprintf(out, "  -> %s\n", gpu_chk->fix.c_str());
	}

	/* Register user sdk.json & Vulkan ICD for automatic discovery (Installed mode). */
	if (!opts.no_register && paths.mode == LayoutMode::Installed && hooks.register_sdk) {
		int reg_rc = hooks.register_sdk(paths);
		if (reg_rc == 0) {
			res.sdk_registered = true;
			std::fprintf(out, "  Registered SDK & Vulkan auto-discovery (~/.config/macrdna/sdk.json).\n");
		} else {
			std::fprintf(err,
				     "  warning: SDK auto-discovery registration returned %d "
				     "(run 'macrdna sdk register' later).\n",
				     reg_rc);
		}
	}

	/* ------------------------------------------------------------------ */
	/* Step 4: Background service & live telemetry verification            */
	/* ------------------------------------------------------------------ */
	std::fprintf(out, "\n[4/4] Configuring macrdnad daemon...\n");
	struct macrdna_telemetry_resp resp{};
	if (hooks.doctor_probes.query_daemon && hooks.doctor_probes.query_daemon(sock, &resp) == 0) {
		res.daemon_running = true;
		std::fprintf(out, "  macrdnad already running on %s (%s)\n",
			     sock.c_str(), format_telemetry_summary(resp).c_str());
		std::fprintf(out, "\nSetup complete. Run 'macrdna status' or 'macrdna doctor' anytime.\n");
		res.exit_code = 0;
		return res;
	}

	if (opts.skip_service) {
		std::fprintf(out,
			     "  Skipped background service (--no-service).\n"
			     "  Start macrdnad manually with: macrdna daemon\n");
		std::fprintf(out, "\nSetup complete.\n");
		res.exit_code = 0;
		return res;
	}

	if (!opts.assume_yes && !is_tty) {
		std::fprintf(out,
			     "  Non-interactive terminal: skipped LaunchAgent install.\n"
			     "  Run 'macrdna service install' (or 'macrdna setup --yes') to enable the background daemon,\n"
			     "  or 'macrdna daemon' to run in the foreground.\n");
		res.exit_code = 0;
		return res;
	}

	if (!ask("  Install and start com.macrdna.macrdnad LaunchAgent (starts automatically at login)?", true)) {
		std::fprintf(out,
			     "  Skipped background service. Run 'macrdna daemon' in the foreground "
			     "or 'macrdna service install' later.\n");
		res.exit_code = 0;
		return res;
	}

	int svc_rc = hooks.install_service ? hooks.install_service(paths, sock) : -ENOSYS;
	if (svc_rc != 0) {
		std::fprintf(err, "  error: failed to install com.macrdna.macrdnad LaunchAgent (exit %d).\n",
			     svc_rc);
		res.exit_code = 1;
		return res;
	}
	res.service_installed = true;

	const uint32_t max_daemon_wait = res.egpu_detected ? opts.daemon_wait_secs : std::min<uint32_t>(opts.daemon_wait_secs, 2u);
	bool live = false;
	for (uint32_t elapsed = 0u; elapsed <= max_daemon_wait; ++elapsed) {
		std::memset(&resp, 0, sizeof(resp));
		if (hooks.doctor_probes.query_daemon && hooks.doctor_probes.query_daemon(sock, &resp) == 0) {
			live = true;
			break;
		}
		if (elapsed < max_daemon_wait && hooks.sleep_secs)
			hooks.sleep_secs(1u);
	}

	if (live) {
		res.daemon_running = true;
		std::fprintf(out, "  macrdnad live on %s (%s)\n",
			     sock.c_str(), format_telemetry_summary(resp).c_str());
		if (res.sdk_registered) {
			std::fprintf(out, "\nSetup complete! Try:\n"
					  "  macrdna status\n"
					  "  vulkaninfo --summary\n"
					  "  macrdna app install llama\n");
		} else {
			std::fprintf(out, "\nSetup complete! Try:\n"
					  "  macrdna status\n"
					  "  macrdna exec vulkan -- vulkaninfo --summary\n"
					  "  macrdna app install llama\n");
		}
		res.exit_code = 0;
		return res;
	}

	if (!res.egpu_detected) {
		std::fprintf(out,
			     "  com.macrdna.macrdnad LaunchAgent installed.\n"
			     "  Plug in your Thunderbolt AMD GPU enclosure and run 'macrdna status' (or 'macrdna logs -f').\n");
		res.exit_code = 0;
		return res;
	}

	std::fprintf(err,
		     "  warning: com.macrdna.macrdnad was installed, but did not respond on %s within %us.\n"
		     "  -> Inspect logs with 'macrdna logs -n 50' and verify with 'macrdna doctor'.\n",
		     sock.c_str(), max_daemon_wait);
	res.exit_code = 1;
	return res;
}

int cmd_setup(const InstallPaths &paths, const std::vector<std::string> &args)
{
	SetupOptions opts;
	std::string err;
	if (parse_setup_args(args, opts, err) != 0) {
		std::fprintf(stderr, "macrdna setup: %s\n", err.c_str());
		print_setup_usage(stderr);
		return 2;
	}
	if (opts.show_help) {
		print_setup_usage(stdout);
		return 0;
	}
	SetupHooks hooks = make_default_setup_hooks();
	SetupResult res = run_setup(paths, opts, hooks);
	return res.exit_code;
}

} /* namespace macrdna::cli */
