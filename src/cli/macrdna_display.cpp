/*
 * macrdna CLI: src/cli/macrdna_display.cpp
 *
 * `macrdna display` subcommand: connector probing, mode enumeration,
 * monitor EDID metadata, direct scanout output bring-up, test patterns,
 * and present statistics over Wire v2 (MACRDNA_OP_DISPLAY_CTRL).
 */
#include "cli/macrdna_display.h"
#include "cli/json.h"
#include "cli/macrdna_service.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unistd.h>

namespace macrdna::cli
{
namespace
{

const char *connector_status_str(uint32_t st)
{
	switch (st) {
	case 1u:
		return "connected";
	case 2u:
		return "disconnected";
	default:
		return "unknown";
	}
}

/* Wire char[] fields are not guaranteed to be NUL-terminated: never read past the array. */
template <size_t N> std::string_view bounded_cstr(const char (&buf)[N])
{
	return std::string_view(buf, ::strnlen(buf, N));
}

/* Copy conn into the fixed-size wire field. A name that would be truncated, or that carries an
 * embedded NUL, is rejected instead of silently addressing a different connector. */
int set_connector_field(struct macrdna_display_ctrl_req &req, const std::string &conn,
                        std::string &err)
{
	if (conn.size() >= sizeof(req.connector)) {
		err = "connector name too long (max " + std::to_string(sizeof(req.connector) - 1u) +
		      " characters)";
		return -EINVAL;
	}
	if (conn.find('\0') != std::string::npos) {
		err = "connector name contains a NUL byte";
		return -EINVAL;
	}
	std::memset(req.connector, 0, sizeof(req.connector));
	std::memcpy(req.connector, conn.data(), conn.size());
	return 0;
}

void print_display_usage()
{
	std::printf(
		"Usage: macrdna display <subcommand> [options]\n"
		"\n"
		"Subcommands:\n"
		"  status [--json]                         Show cached connector state and hotplug "
		"epoch\n"
		"  probe  [--json]                         Probe connectors, EDIDs, and preferred "
		"modes\n"
		"  modes  [connector|auto] [--json]        List probed display modes for a "
		"connector\n"
		"  monitor [connector|auto] [--json]       Show EDID monitor name and physical "
		"size\n"
		"  on     [connector|auto] [WxH[@Hz]]      Light a connector for direct Vulkan "
		"scanout\n"
		"  off                                     Restore prior output configuration\n"
		"  pattern [connector|auto] [bars|white|gradient]\n"
		"                                          Display a static KMS test pattern\n"
		"  stats  [--json]                         Show display presentation statistics\n"
		"  desktop [on|off|status] [--connector NAME] [--poll-ms MS] [--foreground]\n"
		"                                          Mirror the macOS desktop to the eGPU "
		"display\n"
		"                                          (LaunchAgent com.macrdna.display-agent; "
		"default: status)\n"
		"\n"
		"Global options:\n"
		"  --socket PATH                           Daemon Unix socket (default: "
		"$MACRDNA_SOCKET)\n"
		"  --json                                  Emit JSON output\n"
		"  -h, --help                              Show this help\n");
}

void print_desktop_usage()
{
	std::printf("Usage: macrdna display desktop [on|off|status] [options]\n"
	            "\n"
	            "Mirror the macOS desktop to a monitor on the eGPU through the display agent.\n"
	            "Requires macrdnad running with --display (macrdna service install --desktop "
	            "does both).\n"
	            "\n"
	            "Actions:\n"
	            "  status                Show whether the display agent LaunchAgent is loaded "
	            "(default)\n"
	            "  on                    Install and start the display agent LaunchAgent\n"
	            "  off                   Stop and remove the display agent LaunchAgent\n"
	            "\n"
	            "Options:\n"
	            "  --connector NAME      Connector to mirror to, or \"auto\" (default: auto)\n"
	            "  --poll-ms MS          Hotplug poll interval, 50-5000 (default: 250)\n"
	            "  --foreground          With 'on': run the agent in this terminal instead of "
	            "launchd\n"
	            "  --socket PATH         Daemon Unix socket (default: $MACRDNA_SOCKET)\n"
	            "  --json                Emit JSON for 'status'\n"
	            "  -h, --help            Show this help\n");
}

bool parse_u32_strict(std::string_view sv, uint32_t *out)
{
	if (sv.empty() || sv.size() > 10u)
		return false;
	uint64_t val = 0;
	for (char ch : sv) {
		if (ch < '0' || ch > '9')
			return false;
		val = val * 10u + (uint64_t)(ch - '0');
		if (val > UINT32_MAX)
			return false;
	}
	*out = (uint32_t)val;
	return true;
}

/* ASCII digits with at most one '.' and at least one digit (no sign, whitespace, or exponent). */
bool is_plain_decimal(std::string_view sv)
{
	size_t digits = 0u, dots = 0u;
	for (char ch : sv) {
		if (ch >= '0' && ch <= '9')
			++digits;
		else if (ch == '.')
			++dots;
		else
			return false;
	}
	return digits > 0u && dots <= 1u;
}

/* Map a test-pattern name to its wire value; *out is written only on success. */
bool parse_pattern_name(std::string_view name, uint32_t *out)
{
	if (name == "bars")
		*out = 0u;
	else if (name == "white")
		*out = 1u;
	else if (name == "gradient")
		*out = 2u;
	else
		return false;
	return true;
}

} /* namespace */

int parse_display_mode_spec(std::string_view spec, uint32_t *width_out, uint32_t *height_out,
                            uint32_t *refresh_mhz_out, std::string &err)
{
	if (!width_out || !height_out || !refresh_mhz_out) {
		err = "internal null output pointer";
		return -EINVAL;
	}
	size_t xpos = spec.find('x');
	if (xpos == std::string_view::npos)
		xpos = spec.find('X');
	if (xpos == std::string_view::npos || xpos == 0u || xpos + 1u >= spec.size()) {
		err = "expected mode format WxH or WxH@Hz (e.g. 3840x2160@60)";
		return -EINVAL;
	}

	std::string_view w_sv = spec.substr(0u, xpos);
	std::string_view rest = spec.substr(xpos + 1u);
	std::string_view h_sv = rest;
	std::string_view hz_sv;
	size_t atpos = rest.find('@');
	if (atpos != std::string_view::npos) {
		h_sv = rest.substr(0u, atpos);
		hz_sv = rest.substr(atpos + 1u);
		if (hz_sv.empty()) {
			err = "missing refresh rate after '@'";
			return -EINVAL;
		}
	}

	uint32_t w = 0, h = 0;
	if (!parse_u32_strict(w_sv, &w) || !parse_u32_strict(h_sv, &h) || w < 320u || w > 16384u ||
	    h < 200u || h > 16384u) {
		err = "invalid mode resolution (expected 320..16384)";
		return -EINVAL;
	}

	uint32_t refresh_mhz = 0;
	if (!hz_sv.empty()) {
		/* strtod alone would also accept whitespace, signs, exponents, hex floats, and inf/nan,
		 * and would stop at an embedded NUL, so constrain the syntax first. */
		const std::string hz_str(hz_sv);
		char *end = nullptr;
		double hz = 0.0;
		bool ok = is_plain_decimal(hz_sv);
		if (ok) {
			errno = 0;
			hz = std::strtod(hz_str.c_str(), &end);
			ok = errno == 0 && end == hz_str.c_str() + hz_str.size() &&
			     std::isfinite(hz) && hz >= 15.0 && hz <= 1000.0;
		}
		if (!ok) {
			err = "invalid refresh rate (expected 15..1000 Hz, e.g. 60 or 59.94)";
			return -EINVAL;
		}
		refresh_mhz = (uint32_t)std::llround(hz * 1000.0);
	}

	*width_out = w;
	*height_out = h;
	*refresh_mhz_out = refresh_mhz;
	return 0;
}

int parse_display_cli_args(const std::vector<std::string> &args, DisplayCliParsed &out,
                           std::string &err)
{
	out = DisplayCliParsed{};
	std::vector<std::string> pos;

	for (size_t i = 0; i < args.size(); ++i) {
		const std::string &a = args[i];
		if (a == "-h" || a == "--help") {
			out.action = DisplayCliParsed::Action::Help;
			return 0;
		}
		if (a == "--json") {
			out.json_out = true;
			continue;
		}
		if (a == "--socket") {
			if (i + 1u >= args.size()) {
				err = "--socket requires a path";
				return -EINVAL;
			}
			out.socket_path = args[++i];
			if (out.socket_path.empty()) {
				err = "--socket requires a non-empty path";
				return -EINVAL;
			}
			continue;
		}
		if (!a.empty() && a[0] == '-') {
			err = "unknown option '" + a + "'";
			return -EINVAL;
		}
		pos.push_back(a);
	}

	if (pos.empty()) {
		out.action = DisplayCliParsed::Action::Status;
		out.req.subop = MACRDNA_DISP_STATUS;
		return 0;
	}

	const std::string &sub = pos[0];
	if (sub == "status") {
		if (pos.size() > 1u) {
			err = "status takes no positional arguments";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Status;
		out.req.subop = MACRDNA_DISP_STATUS;
		return 0;
	}
	if (sub == "probe") {
		if (pos.size() > 1u) {
			err = "probe takes no positional arguments";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Probe;
		out.req.subop = MACRDNA_DISP_PROBE;
		return 0;
	}
	if (sub == "modes") {
		if (pos.size() > 2u) {
			err = "modes takes at most one connector name";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Modes;
		out.req.subop = MACRDNA_DISP_MODES;
		return set_connector_field(out.req, pos.size() == 2u ? pos[1] : "auto", err);
	}
	if (sub == "monitor") {
		if (pos.size() > 2u) {
			err = "monitor takes at most one connector name";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Monitor;
		out.req.subop = MACRDNA_DISP_MONITOR;
		return set_connector_field(out.req, pos.size() == 2u ? pos[1] : "auto", err);
	}
	if (sub == "on") {
		if (pos.size() > 3u) {
			err = "on takes [connector|auto] [WxH[@Hz]]";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::On;
		out.req.subop = MACRDNA_DISP_OUTPUT_ON;
		/* `on 1920x1080` omits the connector: connector names never begin with a digit. */
		const bool mode_only =
			pos.size() == 2u && !pos[1].empty() && pos[1][0] >= '0' && pos[1][0] <= '9';
		if (set_connector_field(out.req, (pos.size() >= 2u && !mode_only) ? pos[1] : "auto",
		                        err) != 0)
			return -EINVAL;
		if (mode_only || pos.size() == 3u) {
			const std::string &spec = mode_only ? pos[1] : pos[2];
			if (parse_display_mode_spec(spec, &out.req.width, &out.req.height,
			                            &out.req.refresh_mhz, err) != 0)
				return -EINVAL;
		}
		return 0;
	}
	if (sub == "off") {
		if (pos.size() > 1u) {
			err = "off takes no positional arguments";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Off;
		out.req.subop = MACRDNA_DISP_OUTPUT_OFF;
		return 0;
	}
	if (sub == "pattern") {
		if (pos.size() > 3u) {
			err = "pattern takes [connector|auto] [bars|white|gradient]";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Pattern;
		out.req.subop = MACRDNA_DISP_SHOW_PATTERN;
		/* `pattern white` omits the connector: a lone argument naming a pattern is the pattern. */
		const bool pattern_only =
			pos.size() == 2u && parse_pattern_name(pos[1], &out.req.pattern);
		if (set_connector_field(out.req,
		                        (pos.size() >= 2u && !pattern_only) ? pos[1] : "auto",
		                        err) != 0)
			return -EINVAL;
		if (pos.size() == 3u && !parse_pattern_name(pos[2], &out.req.pattern)) {
			err = "unknown pattern '" + pos[2] +
			      "' (expected bars, white, or gradient)";
			return -EINVAL;
		}
		return 0;
	}
	if (sub == "stats") {
		if (pos.size() > 1u) {
			err = "stats takes no positional arguments";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Stats;
		out.req.subop = MACRDNA_DISP_STATS;
		return 0;
	}

	err = "unknown display subcommand '" + sub + "'";
	return -EINVAL;
}

std::string format_display_resp_human(const struct macrdna_display_ctrl_resp &resp)
{
	std::ostringstream os;
	switch (resp.subop) {
	case MACRDNA_DISP_STATUS:
	case MACRDNA_DISP_PROBE:
	case MACRDNA_DISP_OUTPUT_ON:
	case MACRDNA_DISP_OUTPUT_OFF:
	case MACRDNA_DISP_SHOW_PATTERN: {
		const auto &r = resp.u.report;
		os << "Display: crtcs=" << r.crtcs << " connectors=" << r.connectors
		   << " showing=" << (r.showing ? "yes" : "no")
		   << " hotplug_epoch=" << r.hotplug_epoch << "\n";
		uint32_t n = r.connectors;
		if (n > MACRDNA_DISPLAY_CONNECTORS_MAX)
			n = MACRDNA_DISPLAY_CONNECTORS_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			const auto &c = r.connector[i];
			os << "  " << bounded_cstr(c.name) << " (id=" << c.id
			   << "): " << connector_status_str(c.status);
			if (c.preferred_width && c.preferred_height) {
				os << " preferred=" << c.preferred_width << "x"
				   << c.preferred_height << "@" << c.preferred_refresh << "Hz";
			}
			if (c.lit) {
				os << " [LIT " << c.lit_width << "x" << c.lit_height << "@"
				   << c.lit_refresh << "Hz crtc=" << c.crtc << "]";
			}
			os << "\n";
		}
		break;
	}
	case MACRDNA_DISP_MODES: {
		const auto &m = resp.u.modes;
		os << "Modes (" << m.count << "/" << m.total
		   << ", status=" << connector_status_str(m.status) << ", size=" << m.width_mm
		   << "x" << m.height_mm << "mm):\n";
		uint32_t n = m.count;
		if (n > MACRDNA_DISPLAY_MODES_MAX)
			n = MACRDNA_DISPLAY_MODES_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			char buf[96];
			std::snprintf(
				buf, sizeof(buf), "  %ux%u @ %.3f Hz%s%s\n",
				(unsigned)m.mode[i].width, (unsigned)m.mode[i].height,
				(double)m.mode[i].refresh_mhz / 1000.0,
				(m.mode[i].flags & MACRDNA_DISPLAY_MODE_PREFERRED) ? " [preferred]"
										   : "",
				(m.mode[i].flags & MACRDNA_DISPLAY_MODE_INTERLACE) ? " [interlace]"
										   : "");
			os << buf;
		}
		break;
	}
	case MACRDNA_DISP_MONITOR: {
		const auto &mon = resp.u.monitor;
		os << "Monitor: name=\"" << bounded_cstr(mon.name)
		   << "\" status=" << connector_status_str(mon.status) << " size=" << mon.width_mm
		   << "x" << mon.height_mm << "mm\n";
		break;
	}
	case MACRDNA_DISP_STATS: {
		const auto &st = resp.u.stats;
		os << "Display stats: frames_received=" << st.frames_received
		   << " frames_flipped=" << st.frames_flipped
		   << " frames_replaced=" << st.frames_replaced << " bytes=" << st.bytes
		   << " error=" << st.error << "\n";
		break;
	}
	default:
		os << "Display: unknown subop " << resp.subop << "\n";
		break;
	}
	return os.str();
}

std::string format_display_resp_json(const struct macrdna_display_ctrl_resp &resp)
{
	JsonValue::Object root;
	root["subop"] = JsonValue((int64_t)resp.subop);

	switch (resp.subop) {
	case MACRDNA_DISP_STATUS:
	case MACRDNA_DISP_PROBE:
	case MACRDNA_DISP_OUTPUT_ON:
	case MACRDNA_DISP_OUTPUT_OFF:
	case MACRDNA_DISP_SHOW_PATTERN: {
		const auto &r = resp.u.report;
		root["crtcs"] = JsonValue((int64_t)r.crtcs);
		root["showing"] = JsonValue(r.showing != 0u);
		root["pattern"] = JsonValue((int64_t)r.pattern);
		root["hotplug_epoch"] = JsonValue((int64_t)r.hotplug_epoch);
		JsonValue::Array conns;
		uint32_t n = r.connectors;
		if (n > MACRDNA_DISPLAY_CONNECTORS_MAX)
			n = MACRDNA_DISPLAY_CONNECTORS_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			const auto &c = r.connector[i];
			JsonValue::Object co;
			co["name"] = JsonValue(std::string(bounded_cstr(c.name)));
			co["id"] = JsonValue((int64_t)c.id);
			co["status"] = JsonValue(std::string(connector_status_str(c.status)));
			co["preferred_width"] = JsonValue((int64_t)c.preferred_width);
			co["preferred_height"] = JsonValue((int64_t)c.preferred_height);
			co["preferred_refresh"] = JsonValue((int64_t)c.preferred_refresh);
			co["lit"] = JsonValue(c.lit != 0u);
			co["lit_width"] = JsonValue((int64_t)c.lit_width);
			co["lit_height"] = JsonValue((int64_t)c.lit_height);
			co["lit_refresh"] = JsonValue((int64_t)c.lit_refresh);
			conns.push_back(JsonValue(std::move(co)));
		}
		root["connectors"] = JsonValue(std::move(conns));
		break;
	}
	case MACRDNA_DISP_MODES: {
		const auto &m = resp.u.modes;
		root["status"] = JsonValue(std::string(connector_status_str(m.status)));
		root["total"] = JsonValue((int64_t)m.total);
		root["width_mm"] = JsonValue((int64_t)m.width_mm);
		root["height_mm"] = JsonValue((int64_t)m.height_mm);
		JsonValue::Array modes;
		uint32_t n = m.count;
		if (n > MACRDNA_DISPLAY_MODES_MAX)
			n = MACRDNA_DISPLAY_MODES_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			JsonValue::Object mo;
			mo["width"] = JsonValue((int64_t)m.mode[i].width);
			mo["height"] = JsonValue((int64_t)m.mode[i].height);
			mo["refresh_mhz"] = JsonValue((int64_t)m.mode[i].refresh_mhz);
			mo["preferred"] =
				JsonValue((m.mode[i].flags & MACRDNA_DISPLAY_MODE_PREFERRED) != 0u);
			modes.push_back(JsonValue(std::move(mo)));
		}
		root["modes"] = JsonValue(std::move(modes));
		break;
	}
	case MACRDNA_DISP_MONITOR: {
		const auto &mon = resp.u.monitor;
		root["name"] = JsonValue(std::string(bounded_cstr(mon.name)));
		root["status"] = JsonValue(std::string(connector_status_str(mon.status)));
		root["width_mm"] = JsonValue((int64_t)mon.width_mm);
		root["height_mm"] = JsonValue((int64_t)mon.height_mm);
		break;
	}
	case MACRDNA_DISP_STATS: {
		const auto &st = resp.u.stats;
		root["frames_received"] = JsonValue((int64_t)st.frames_received);
		root["frames_flipped"] = JsonValue((int64_t)st.frames_flipped);
		root["frames_replaced"] = JsonValue((int64_t)st.frames_replaced);
		root["bytes"] = JsonValue((int64_t)st.bytes);
		root["error"] = JsonValue((int64_t)st.error);
		break;
	}
	default:
		break;
	}
	return json_stringify(JsonValue(std::move(root))) + "\n";
}

namespace
{

struct DesktopCliArgs {
	enum class Action : uint8_t { Status, On, Off, Help };
	Action action = Action::Status;
	std::string socket_path;
	std::string connector = "auto";
	uint32_t poll_ms = 250u;
	bool foreground = false;
	bool json_out = false;
};

/* True when the first positional argument is "desktop" (global options may precede it). */
bool is_desktop_invocation(const std::vector<std::string> &args)
{
	for (size_t i = 0u; i < args.size(); ++i) {
		const std::string &a = args[i];
		if (a == "--socket" || a == "--connector" || a == "--poll-ms") {
			++i;
			continue;
		}
		if (!a.empty() && a[0] == '-')
			continue;
		return a == "desktop";
	}
	return false;
}

int parse_desktop_args(const std::vector<std::string> &args, DesktopCliArgs &out, std::string &err)
{
	out = DesktopCliArgs{};
	std::vector<std::string> pos;
	for (size_t i = 0u; i < args.size(); ++i) {
		const std::string &a = args[i];
		if (a == "-h" || a == "--help") {
			out.action = DesktopCliArgs::Action::Help;
			return 0;
		}
		if (a == "--json") {
			out.json_out = true;
		} else if (a == "--foreground") {
			out.foreground = true;
		} else if (a == "--socket") {
			if (i + 1u >= args.size() || args[i + 1u].empty() ||
			    args[i + 1u][0] == '-') {
				err = "--socket requires a path";
				return -EINVAL;
			}
			out.socket_path = args[++i];
		} else if (a == "--connector") {
			if (i + 1u >= args.size()) {
				err = "--connector requires a name";
				return -EINVAL;
			}
			out.connector = args[++i];
			if (!is_valid_display_connector(out.connector)) {
				err = "invalid --connector '" + out.connector +
				      "' (expected 1-31 characters from [A-Za-z0-9._-])";
				return -EINVAL;
			}
		} else if (a == "--poll-ms") {
			if (i + 1u >= args.size()) {
				err = "--poll-ms requires a value";
				return -EINVAL;
			}
			const std::string &v = args[++i];
			if (!parse_u32_strict(v, &out.poll_ms) || out.poll_ms < kDisplayPollMsMin ||
			    out.poll_ms > kDisplayPollMsMax) {
				err = "invalid --poll-ms '" + v + "' (expected " +
				      std::to_string(kDisplayPollMsMin) + "-" +
				      std::to_string(kDisplayPollMsMax) + ")";
				return -EINVAL;
			}
		} else if (!a.empty() && a[0] == '-') {
			err = "unknown option '" + a + "'";
			return -EINVAL;
		} else {
			pos.push_back(a);
		}
	}

	/* pos[0] is the literal "desktop"; pos[1], when present, is the action. */
	if (pos.size() > 2u) {
		err = "desktop takes at most one action (on, off, status)";
		return -EINVAL;
	}
	if (pos.size() == 2u) {
		if (pos[1] == "on")
			out.action = DesktopCliArgs::Action::On;
		else if (pos[1] == "off")
			out.action = DesktopCliArgs::Action::Off;
		else if (pos[1] == "status")
			out.action = DesktopCliArgs::Action::Status;
		else {
			err = "unknown desktop action '" + pos[1] +
			      "' (expected on, off, or status)";
			return -EINVAL;
		}
	}
	if (out.foreground && out.action != DesktopCliArgs::Action::On) {
		err = "--foreground is only valid with 'on'";
		return -EINVAL;
	}
	return 0;
}

void print_desktop_status(const InstallPaths &raw_paths, bool json_out)
{
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	const std::string label = display_agent_service_label();
	const std::string agent_bin = find_libexec_binary(paths, "macrdna-display-agent");
	const bool loaded = is_managed_service_loaded(label);
	const bool installed = ::access(agent_bin.c_str(), X_OK) == 0;

	if (json_out) {
		JsonValue::Object root;
		root["service"] = JsonValue(label);
		root["loaded"] = JsonValue(loaded);
		root["agent_binary"] = JsonValue(agent_bin);
		root["agent_installed"] = JsonValue(installed);
		std::fputs((json_stringify(JsonValue(std::move(root))) + "\n").c_str(), stdout);
		return;
	}
	std::printf("Desktop mirror: %s (%s %s)\n", loaded ? "on" : "off", label.c_str(),
	            loaded ? "loaded" : "not loaded");
	std::printf(
		"Display agent:  %s%s\n", agent_bin.c_str(),
		installed ? ""
			  : (std::string(" (not found; ") + display_agent_missing_hint(paths) + ")")
				    .c_str());
}

int cmd_display_desktop(const InstallPaths &raw_paths, const std::vector<std::string> &args)
{
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	DesktopCliArgs d;
	std::string err;
	if (parse_desktop_args(args, d, err) != 0) {
		std::fprintf(stderr, "macrdna display desktop: %s\n", err.c_str());
		return 2;
	}
	if (d.action == DesktopCliArgs::Action::Help) {
		print_desktop_usage();
		return 0;
	}
	const std::string sock = d.socket_path.empty() ? default_socket_path() : d.socket_path;

	if (d.action == DesktopCliArgs::Action::Status) {
		print_desktop_status(paths, d.json_out);
		return 0;
	}

	if (d.action == DesktopCliArgs::Action::Off) {
		if (int rc = disable_display_agent_service(err); rc != 0) {
			std::fprintf(stderr, "macrdna display desktop: %s\n", err.c_str());
			return 1;
		}
		print_desktop_status(paths, d.json_out);
		return 0;
	}

	const std::string agent_bin = find_libexec_binary(paths, "macrdna-display-agent");
	if (::access(agent_bin.c_str(), X_OK) != 0) {
		std::fprintf(
			stderr,
			"macrdna display desktop: macrdna-display-agent not found at %s (%s)\n",
			agent_bin.c_str(), display_agent_missing_hint(paths));
		return 1;
	}

	if (d.foreground) {
		const std::string poll = std::to_string(d.poll_ms);
		std::vector<char *> argv = {
			const_cast<char *>(agent_bin.c_str()),   const_cast<char *>("--socket"),
			const_cast<char *>(sock.c_str()),        const_cast<char *>("--connector"),
			const_cast<char *>(d.connector.c_str()), const_cast<char *>("--poll-ms"),
			const_cast<char *>(poll.c_str()),        nullptr,
		};
		std::fflush(nullptr);
		::execv(agent_bin.c_str(), argv.data());
		std::fprintf(stderr, "macrdna display desktop: cannot run %s: %s\n",
		             agent_bin.c_str(), std::strerror(errno));
		return 127;
	}

	if (int rc = enable_display_agent_service(paths, sock, d.connector, d.poll_ms, err);
	    rc != 0) {
		std::fprintf(stderr, "macrdna display desktop: %s\n", err.c_str());
		return 1;
	}
	print_desktop_status(paths, d.json_out);
	if (!d.json_out) {
		std::printf("Note: macOS may ask for Screen Recording permission the first time "
		            "the display agent runs.\n"
		            "The display engine must be enabled in macrdnad (macrdna service "
		            "install --display).\n");
	}
	return 0;
}

} /* namespace */

int cmd_display(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (is_desktop_invocation(args))
		return cmd_display_desktop(paths, args);

	DisplayCliParsed parsed;
	std::string err;
	if (parse_display_cli_args(args, parsed, err) != 0) {
		std::fprintf(stderr, "macrdna display: %s\n", err.c_str());
		return 2;
	}
	if (parsed.action == DisplayCliParsed::Action::Help) {
		print_display_usage();
		return 0;
	}

	const std::string sock =
		parsed.socket_path.empty() ? default_socket_path() : parsed.socket_path;
	struct macrdna_display_ctrl_resp resp;
	std::memset(&resp, 0, sizeof(resp));

	int32_t rc = macrdna_rpc_once(sock.c_str(), 10000u, MACRDNA_OP_DISPLAY_CTRL, &parsed.req,
	                              (uint32_t)sizeof(parsed.req), &resp, (uint32_t)sizeof(resp));
	if (rc != 0) {
		char errbuf[128];
		const char *msg = macrdna_wire_strerror(rc, errbuf, sizeof(errbuf));
		if (rc == -MACRDNA_LX_ENODEV) {
			std::fprintf(stderr,
			             "macrdna display: display engine disabled in macrdnad (%s).\n"
			             "Restart macrdnad with --display (or MACRDNA_DISPLAY=1).\n",
			             msg);
		} else {
			std::fprintf(stderr, "macrdna display: RPC failed (%s)\n", msg);
		}
		return 1;
	}

	std::string out =
		parsed.json_out ? format_display_resp_json(resp) : format_display_resp_human(resp);
	std::fputs(out.c_str(), stdout);
	return 0;
}

} /* namespace macrdna::cli */
