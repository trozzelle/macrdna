/*
 * macrdna CLI: src/cli/macrdna_display.h
 *
 * `macrdna display <status|probe|modes|monitor|on|off|pattern|stats>`:
 * inspect and drive monitors connected to the AMD GPU through macrdnad
 * (MACRDNA_OP_DISPLAY_CTRL).
 */
#ifndef MACRDNA_CLI_DISPLAY_H
#define MACRDNA_CLI_DISPLAY_H

#include "macrdna_wire.h"
#include "cli/macrdna_paths.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace macrdna::cli {

struct DisplayCliParsed {
	enum class Action : uint8_t {
		Status,
		Probe,
		Modes,
		Monitor,
		On,
		Off,
		Pattern,
		Stats,
		Help,
	};
	Action                         action = Action::Status;
	std::string                    socket_path;
	bool                           json_out = false;
	struct macrdna_display_ctrl_req req{};
};

/* Parse "<W>x<H>[@<Hz>]" (e.g. "3840x2160@60", "2560x1440@144.0", "1920x1080").
 * Returns 0 on success (refresh_mhz == 0 when @Hz omitted) or -EINVAL with err set. */
int parse_display_mode_spec(std::string_view spec,
			    uint32_t *width_out,
			    uint32_t *height_out,
			    uint32_t *refresh_mhz_out,
			    std::string &err);

/* Parse arguments following `macrdna display`. Returns 0 or -EINVAL with err set. */
int parse_display_cli_args(const std::vector<std::string> &args,
			   DisplayCliParsed &out,
			   std::string &err);

std::string format_display_resp_human(const struct macrdna_display_ctrl_resp &resp);
std::string format_display_resp_json(const struct macrdna_display_ctrl_resp &resp);

int cmd_display(const InstallPaths &paths, const std::vector<std::string> &args);

} /* namespace macrdna::cli */

#endif /* MACRDNA_CLI_DISPLAY_H */
