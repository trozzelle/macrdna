/*
 * macrdna CLI: src/cli/macrdna_gpu.h
 *
 * Zero-daemon multi-device GPU scheduler CLI (`macrdna gpu <subcommand>`):
 * status, run, submit, wait, logs, cancel, pause, resume, and internal
 * detached worker (`__worker`).
 */
#ifndef MACRDNA_CLI_GPU_H
#define MACRDNA_CLI_GPU_H

#include "macrdna_wire.h"
#include "cli/macrdna_paths.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macrdna::cli {

/* Injectable platform operations for deterministic multi-process testing. */
struct GpuPlatformOps {
	std::function<bool(int64_t pid)>                                                  is_pid_alive;
	std::function<int(const std::string &sock_path, struct macrdna_telemetry_resp *)>  probe_daemon;
	std::function<std::vector<std::string>()>                                         list_running_servers;
	std::function<int(const std::string &label)>                                      stop_service;
	std::function<int(const std::string &label)>                                      start_service;
	std::function<int64_t()>                                                          now_sec;
	std::function<void(uint32_t ms)>                                                  sleep_ms;
	/* When true, `submit` runs the detached worker loop in the double-forked
	 * child with this GpuPlatformOps instead of execv(self_exe, "__worker"). */
	bool use_in_process_worker_fork = false;
	/* When true, sync `run` re-raises SIGINT/SIGTERM after cleanup so calling
	 * shell loops abort cleanly. */
	bool reraise_on_signal          = true;
};

/* Default production platform ops (POSIX kill, probe_macrdnad, macOS launchctl). */
GpuPlatformOps default_gpu_platform_ops();

/* Default scheduler state directory ($MACRDNA_GPU_STATE_DIR or ~/.cache/macrdna/gpu). */
std::string default_gpu_state_dir();

/* Top-level `macrdna gpu <subcmd> ...` CLI handlers. */
int cmd_gpu(const InstallPaths &paths, const std::vector<std::string> &args);
int cmd_gpu_with_ops(const InstallPaths &paths,
		     const std::vector<std::string> &args,
		     const GpuPlatformOps &ops);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_GPU_H */
