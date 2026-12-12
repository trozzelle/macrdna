/*
 * macrdna CLI: src/cli/macrdna_service.h
 *
 * Native macOS launchd LaunchAgent manager (~/Library/LaunchAgents,
 * ~/Library/Logs/macrdna) for macrdnad, optional model servers
 * (macrdna-serve / loom-serve), and optional dock-agent.
 */
#ifndef MACRDNA_CLI_SERVICE_H
#define MACRDNA_CLI_SERVICE_H

#include "cli/macrdna_paths.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace macrdna::cli {

enum class ServiceServerKind : uint8_t {
	None        = 0,
	macrdnaServe = 1,
	LoomServe   = 2,
};

struct ServiceInstallConfig {
	std::string              socket_path     = "/tmp/macrdnad.sock";
	uint32_t                 slabs           = 8u;
	uint32_t                 max_slabs       = 16u;
	uint32_t                 slab_mib        = 64u;
	ServiceServerKind        server_kind     = ServiceServerKind::None;
	std::string              model_path;
	std::string              serve_mode;
	std::string              listen_host     = "127.0.0.1";
	uint16_t                 listen_port     = 18080u;
	std::string              loom_preset     = "chat-r9700";
	std::vector<std::string> extra_server_args;
	std::string              dock_host;
	std::string              dock_fallback_host;
	std::string              dock_volume;
	uint32_t                 dock_interval   = 2u;
	uint32_t                 power_limit_w   = 0u;
	bool                     no_overdrive    = false;
};

/*
 * Escape XML special characters for Apple plist string values. Values are never altered
 * otherwise: check them with is_plist_safe_text() first (the render_* functions do).
 */
std::string xml_escape(std::string_view s);

/*
 * True when s is valid UTF-8 free of control characters (C0 controls other than TAB, LF, and CR,
 * which XML 1.0 forbids, and DEL) and of the noncharacters U+FFFE and U+FFFF, which XML 1.0 also
 * forbids.
 */
bool is_plist_safe_text(std::string_view s);

/* Returns true when a path resides under /Volumes/ (external/removable volume). */
bool path_is_external_volume(std::string_view path);

/*
 * Parse CLI flags for `macrdna service install ...`. Returns 0 on success or -EINVAL, including
 * for a value a LaunchAgent plist cannot carry (err names the option).
 */
int parse_service_install_args(const std::vector<std::string> &args,
			       ServiceInstallConfig &cfg,
			       std::string &err);

/*
 * Render launchd property list XML for each managed LaunchAgent into out. Returns 0, or -EINVAL
 * (out left empty) with err naming the first value (option, inherited environment variable,
 * install, binary, or log path) that holds control characters, characters XML 1.0 forbids, or
 * invalid UTF-8 a plist cannot carry.
 */
int render_macrdnad_plist(const InstallPaths &paths, const ServiceInstallConfig &cfg,
                          const std::string &logs_dir, std::string &out, std::string &err);

int render_macrdna_serve_plist(const InstallPaths &paths, const ServiceInstallConfig &cfg,
                               const std::string &logs_dir, std::string &out, std::string &err);

int render_loom_serve_plist(const InstallPaths &paths, const ServiceInstallConfig &cfg,
                            const std::string &logs_dir, std::string &out, std::string &err);

int render_dock_agent_plist(const InstallPaths &paths, const ServiceInstallConfig &cfg,
                            const std::string &logs_dir, std::string &out, std::string &err);

/* CLI handlers: `macrdna service <subcmd>` and top-level `macrdna logs`. */
int cmd_service(const InstallPaths &paths, const std::vector<std::string> &args);
int cmd_logs(const InstallPaths &paths, const std::vector<std::string> &args);

/* Shared managed LaunchAgent helpers used by `macrdna service` and `macrdna gpu`. */
bool is_managed_service_loaded(const std::string &label);
std::vector<std::string> list_running_managed_servers();
int stop_managed_service(const std::string &label);
int start_managed_service(const std::string &label);

/* Extract the last informative line from a macrdnad log tail (sanitizing control chars). */
std::string extract_last_daemon_log_hint(const std::string &log_tail);

/* Format a clear offline explanation for `macrdna status` when macrdnad is unreachable. */
std::string format_daemon_offline_summary(const std::string &sock_path, int probe_err,
                                          const std::string &service_state,
                                          const std::string &log_hint, bool egpu_detected);

/* Probe launchd, PCIe, and macrdnad.log to build an offline diagnostic summary. */
std::string describe_daemon_offline(const std::string &sock_path, int probe_err);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_SERVICE_H */
