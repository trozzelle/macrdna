/*
 * macrdna CLI: src/cli/macrdna_setup.h
 *
 * Guided first-run onboarding wizard (`macrdna setup`) for Apple Silicon macOS:
 * verifies host/prefix, installs and activates stock Apple-signed TinyGPU.app,
 * checks Thunderbolt AMD GPU visibility, and optionally installs & verifies the
 * com.macrdna.macrdnad LaunchAgent.
 */
#ifndef MACRDNA_CLI_SETUP_H
#define MACRDNA_CLI_SETUP_H

#include "cli/macrdna_doctor.h"
#include "cli/macrdna_paths.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace macrdna::cli {

struct SetupOptions {
	bool        assume_yes       = false;
	bool        skip_service     = false;
	bool        no_wait          = false;
	bool        no_register      = false;
	uint32_t    wait_secs        = 120u;
	uint32_t    daemon_wait_secs = 10u;
	std::string socket_path;
	bool        show_help        = false;
};

struct SetupHooks {
	DoctorProbes doctor_probes;
	std::function<bool()> is_stdin_tty;
	std::function<bool(const std::string &prompt, bool default_yes)> confirm;
	std::function<int(const InstallPaths &paths)> install_tinygpu;
	std::function<int(const std::string &app_bin)> activate_tinygpu_dext;
	std::function<int()> open_driver_ext_settings;
	std::function<int(const InstallPaths &paths, const std::string &socket_path)> install_service;
	std::function<int(const InstallPaths &paths)> register_sdk;
	std::function<void(uint32_t secs)> sleep_secs;
	FILE *out = stdout;
	FILE *err = stderr;
};

struct SetupResult {
	int  exit_code         = 0;
	bool tinygpu_installed = false;
	bool dext_active       = false;
	bool egpu_detected     = false;
	bool service_installed = false;
	bool daemon_running    = false;
	bool sdk_registered    = false;
};

/* Parse CLI flags for `macrdna setup`. Returns 0 on success or -EINVAL on bad args. */
int parse_setup_args(const std::vector<std::string> &args,
		     SetupOptions &opts,
		     std::string &err);

SetupHooks make_default_setup_hooks();

SetupResult run_setup(const InstallPaths &paths,
		      const SetupOptions &opts,
		      const SetupHooks &hooks);

int cmd_setup(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_SETUP_H */
