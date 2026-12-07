/*
 * macrdna CLI: src/cli/macrdna_daemon_check.h
 *
 * Mode-aware R9700 HIP detection and fail-fast macrdnad socket probe.
 */
#ifndef MACRDNA_CLI_DAEMON_CHECK_H
#define MACRDNA_CLI_DAEMON_CHECK_H

#include "macrdna_wire.h"

#include <string>
#include <vector>

namespace macrdna::cli {

/* Returns true if engine CLI argv (for infer/serve/chat) will use the R9700 HIP backend. */
bool engine_args_require_hip(const std::vector<std::string> &args);

/* Probe macrdnad over sock_path via MACRDNA_OP_TELEMETRY.
 * Returns 0 on success (populating out_resp if non-null) or negative errno on failure. */
int probe_macrdnad(const std::string &sock_path,
		  struct macrdna_telemetry_resp *out_resp = nullptr,
		  int timeout_ms = 1500);

/* Formats actionable fail-fast message when macrdnad is unavailable. */
std::string format_daemon_unavailable_error(const std::string &sock_path, int rc);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_DAEMON_CHECK_H */
