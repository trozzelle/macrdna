/*
 * macrdna CLI: src/cli/macrdna_doctor.h
 *
 * Host, TinyGPU.app, Thunderbolt/R9700, macrdnad, and prefix diagnostics.
 */
#ifndef MACRDNA_CLI_DOCTOR_H
#define MACRDNA_CLI_DOCTOR_H

#include "cli/macrdna_paths.h"
#include "cli/macrdna_sdk.h"
#include "macrdna_wire.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macrdna::cli {

enum class CheckStatus : uint8_t {
	Pass = 0,
	Warn = 1,
	Fail = 2,
};

struct DoctorCheck {
	std::string name;
	CheckStatus status = CheckStatus::Pass;
	std::string detail;
	std::string fix;
};

struct DoctorProbes {
	/* Run command without a shell (fork/execvp), capturing combined stdout+stderr.
	 * Returns exit status (0 on success) or negative errno on spawn failure. */
	std::function<int(const std::vector<std::string> &argv, std::string &out)> run_cmd;
	std::function<int(const std::string &sock, struct macrdna_telemetry_resp *resp)> query_daemon;
	std::function<bool(const std::string &path)> file_exists;
	std::function<bool()> is_arm64;
	std::function<SdkDiscoveryStatus(const InstallPaths &paths)> inspect_discovery;
};

DoctorProbes make_default_doctor_probes();

/* Parse `ioreg -r -c IOPCIDevice -l` output for an AMD display-class PCI device ID. */
bool find_amd_pci_device(const std::string &ioreg_out, std::string &dev_hex);

std::vector<DoctorCheck> run_doctor_checks(const InstallPaths &paths,
					   const std::string &sock_path,
					   const DoctorProbes &probes);

std::string format_doctor_human(const std::vector<DoctorCheck> &checks);
std::string format_doctor_json(const std::vector<DoctorCheck> &checks);

int cmd_doctor(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_DOCTOR_H */
