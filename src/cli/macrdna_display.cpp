/*
 * macrdna CLI: src/cli/macrdna_display.cpp
 *
 * `macrdna display` subcommand: connector probing, mode enumeration,
 * monitor EDID metadata, direct scanout output bring-up, test patterns,
 * and present statistics over Wire v2 (MACRDNA_OP_DISPLAY_CTRL).
 */
#include "cli/macrdna_display.h"
#include "cli/json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace macrdna::cli {
namespace {

const char *connector_status_str(uint32_t st)
{
	switch (st) {
	case 1u: return "connected";
	case 2u: return "disconnected";
	default: return "unknown";
	}
}

void set_connector_field(struct macrdna_display_ctrl_req &req, const std::string &conn)
{
	std::memset(req.connector, 0, sizeof(req.connector));
	std::snprintf(req.connector, sizeof(req.connector), "%s", conn.c_str());
}

void print_display_usage()
{
	std::printf(
		"Usage: macrdna display <subcommand> [options]\n"
		"\n"
		"Subcommands:\n"
		"  status [--json]                         Show cached connector state and hotplug epoch\n"
		"  probe  [--json]                         Probe connectors, EDIDs, and preferred modes\n"
		"  modes  [connector|auto] [--json]        List probed display modes for a connector\n"
		"  monitor [connector|auto] [--json]       Show EDID monitor name and physical size\n"
		"  on     [connector|auto] [WxH[@Hz]]      Light a connector for direct Vulkan scanout\n"
		"  off                                     Restore prior output configuration\n"
		"  pattern [connector|auto] [bars|white|gradient]\n"
		"                                          Display a static KMS test pattern\n"
		"  stats  [--json]                         Show display presentation statistics\n"
		"\n"
		"Global options:\n"
		"  --socket PATH                           Daemon Unix socket (default: $MACRDNA_SOCKET)\n"
		"  --json                                  Emit JSON output\n"
		"  -h, --help                              Show this help\n");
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

} /* namespace */

int parse_display_mode_spec(std::string_view spec,
			    uint32_t *width_out,
			    uint32_t *height_out,
			    uint32_t *refresh_mhz_out,
			    std::string &err)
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
		h_sv  = rest.substr(0u, atpos);
		hz_sv = rest.substr(atpos + 1u);
		if (hz_sv.empty()) {
			err = "missing refresh rate after '@'";
			return -EINVAL;
		}
	}

	uint32_t w = 0, h = 0;
	if (!parse_u32_strict(w_sv, &w) || !parse_u32_strict(h_sv, &h) ||
	    w < 320u || w > 16384u || h < 200u || h > 16384u) {
		err = "invalid mode resolution (expected 320..16384)";
		return -EINVAL;
	}

	uint32_t refresh_mhz = 0;
	if (!hz_sv.empty()) {
		std::string hz_str(hz_sv);
		char *end = nullptr;
		errno = 0;
		double hz = std::strtod(hz_str.c_str(), &end);
		if (errno != 0 || !end || *end != '\0' || !std::isfinite(hz) || hz < 15.0 || hz > 1000.0) {
			err = "invalid refresh rate (expected 15..1000 Hz)";
			return -EINVAL;
		}
		refresh_mhz = (uint32_t)std::llround(hz * 1000.0);
	}

	*width_out       = w;
	*height_out      = h;
	*refresh_mhz_out = refresh_mhz;
	return 0;
}

int parse_display_cli_args(const std::vector<std::string> &args,
			   DisplayCliParsed &out,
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
		set_connector_field(out.req, pos.size() == 2u ? pos[1] : "auto");
		return 0;
	}
	if (sub == "monitor") {
		if (pos.size() > 2u) {
			err = "monitor takes at most one connector name";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::Monitor;
		out.req.subop = MACRDNA_DISP_MONITOR;
		set_connector_field(out.req, pos.size() == 2u ? pos[1] : "auto");
		return 0;
	}
	if (sub == "on") {
		if (pos.size() > 3u) {
			err = "on takes [connector|auto] [WxH[@Hz]]";
			return -EINVAL;
		}
		out.action = DisplayCliParsed::Action::On;
		out.req.subop = MACRDNA_DISP_OUTPUT_ON;
		set_connector_field(out.req, pos.size() >= 2u ? pos[1] : "auto");
		if (pos.size() == 3u) {
			if (parse_display_mode_spec(pos[2], &out.req.width, &out.req.height,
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
		set_connector_field(out.req, pos.size() >= 2u ? pos[1] : "auto");
		if (pos.size() == 3u) {
			if (pos[2] == "bars") {
				out.req.pattern = 0u;
			} else if (pos[2] == "white") {
				out.req.pattern = 1u;
			} else if (pos[2] == "gradient") {
				out.req.pattern = 2u;
			} else {
				err = "unknown pattern '" + pos[2] + "' (expected bars, white, or gradient)";
				return -EINVAL;
			}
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
		os << "Display: crtcs=" << r.crtcs
		   << " connectors=" << r.connectors
		   << " showing=" << (r.showing ? "yes" : "no")
		   << " hotplug_epoch=" << r.hotplug_epoch << "\n";
		uint32_t n = r.connectors;
		if (n > MACRDNA_DISPLAY_CONNECTORS_MAX)
			n = MACRDNA_DISPLAY_CONNECTORS_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			const auto &c = r.connector[i];
			os << "  " << c.name
			   << " (id=" << c.id << "): " << connector_status_str(c.status);
			if (c.preferred_width && c.preferred_height) {
				os << " preferred=" << c.preferred_width << "x" << c.preferred_height
				   << "@" << c.preferred_refresh << "Hz";
			}
			if (c.lit) {
				os << " [LIT " << c.lit_width << "x" << c.lit_height
				   << "@" << c.lit_refresh << "Hz crtc=" << c.crtc << "]";
			}
			os << "\n";
		}
		break;
	}
	case MACRDNA_DISP_MODES: {
		const auto &m = resp.u.modes;
		os << "Modes (" << m.count << "/" << m.total
		   << ", status=" << connector_status_str(m.status)
		   << ", size=" << m.width_mm << "x" << m.height_mm << "mm):\n";
		uint32_t n = m.count;
		if (n > MACRDNA_DISPLAY_MODES_MAX)
			n = MACRDNA_DISPLAY_MODES_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			char buf[96];
			std::snprintf(buf, sizeof(buf), "  %ux%u @ %.3f Hz%s%s\n",
				      (unsigned)m.mode[i].width,
				      (unsigned)m.mode[i].height,
				      (double)m.mode[i].refresh_mhz / 1000.0,
				      (m.mode[i].flags & MACRDNA_DISPLAY_MODE_PREFERRED) ? " [preferred]" : "",
				      (m.mode[i].flags & MACRDNA_DISPLAY_MODE_INTERLACE) ? " [interlace]" : "");
			os << buf;
		}
		break;
	}
	case MACRDNA_DISP_MONITOR: {
		const auto &mon = resp.u.monitor;
		os << "Monitor: name=\"" << mon.name
		   << "\" status=" << connector_status_str(mon.status)
		   << " size=" << mon.width_mm << "x" << mon.height_mm << "mm\n";
		break;
	}
	case MACRDNA_DISP_STATS: {
		const auto &st = resp.u.stats;
		os << "Display stats: frames_received=" << st.frames_received
		   << " frames_flipped=" << st.frames_flipped
		   << " frames_replaced=" << st.frames_replaced
		   << " bytes=" << st.bytes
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
		root["crtcs"]         = JsonValue((int64_t)r.crtcs);
		root["showing"]       = JsonValue(r.showing != 0u);
		root["pattern"]       = JsonValue((int64_t)r.pattern);
		root["hotplug_epoch"] = JsonValue((int64_t)r.hotplug_epoch);
		JsonValue::Array conns;
		uint32_t n = r.connectors;
		if (n > MACRDNA_DISPLAY_CONNECTORS_MAX)
			n = MACRDNA_DISPLAY_CONNECTORS_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			const auto &c = r.connector[i];
			JsonValue::Object co;
			co["name"]              = JsonValue(std::string(c.name));
			co["id"]                = JsonValue((int64_t)c.id);
			co["status"]            = JsonValue(std::string(connector_status_str(c.status)));
			co["preferred_width"]   = JsonValue((int64_t)c.preferred_width);
			co["preferred_height"]  = JsonValue((int64_t)c.preferred_height);
			co["preferred_refresh"] = JsonValue((int64_t)c.preferred_refresh);
			co["lit"]               = JsonValue(c.lit != 0u);
			co["lit_width"]         = JsonValue((int64_t)c.lit_width);
			co["lit_height"]        = JsonValue((int64_t)c.lit_height);
			co["lit_refresh"]       = JsonValue((int64_t)c.lit_refresh);
			conns.push_back(JsonValue(std::move(co)));
		}
		root["connectors"] = JsonValue(std::move(conns));
		break;
	}
	case MACRDNA_DISP_MODES: {
		const auto &m = resp.u.modes;
		root["status"]    = JsonValue(std::string(connector_status_str(m.status)));
		root["total"]     = JsonValue((int64_t)m.total);
		root["width_mm"]  = JsonValue((int64_t)m.width_mm);
		root["height_mm"] = JsonValue((int64_t)m.height_mm);
		JsonValue::Array modes;
		uint32_t n = m.count;
		if (n > MACRDNA_DISPLAY_MODES_MAX)
			n = MACRDNA_DISPLAY_MODES_MAX;
		for (uint32_t i = 0; i < n; ++i) {
			JsonValue::Object mo;
			mo["width"]       = JsonValue((int64_t)m.mode[i].width);
			mo["height"]      = JsonValue((int64_t)m.mode[i].height);
			mo["refresh_mhz"] = JsonValue((int64_t)m.mode[i].refresh_mhz);
			mo["preferred"]   = JsonValue((m.mode[i].flags & MACRDNA_DISPLAY_MODE_PREFERRED) != 0u);
			modes.push_back(JsonValue(std::move(mo)));
		}
		root["modes"] = JsonValue(std::move(modes));
		break;
	}
	case MACRDNA_DISP_MONITOR: {
		const auto &mon = resp.u.monitor;
		root["name"]      = JsonValue(std::string(mon.name));
		root["status"]    = JsonValue(std::string(connector_status_str(mon.status)));
		root["width_mm"]  = JsonValue((int64_t)mon.width_mm);
		root["height_mm"] = JsonValue((int64_t)mon.height_mm);
		break;
	}
	case MACRDNA_DISP_STATS: {
		const auto &st = resp.u.stats;
		root["frames_received"] = JsonValue((int64_t)st.frames_received);
		root["frames_flipped"]  = JsonValue((int64_t)st.frames_flipped);
		root["frames_replaced"] = JsonValue((int64_t)st.frames_replaced);
		root["bytes"]           = JsonValue((int64_t)st.bytes);
		root["error"]           = JsonValue((int64_t)st.error);
		break;
	}
	default:
		break;
	}
	return json_stringify(JsonValue(std::move(root))) + "\n";
}

int cmd_display(const InstallPaths &paths, const std::vector<std::string> &args)
{
	(void)paths;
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

	const std::string sock = parsed.socket_path.empty() ? default_socket_path() : parsed.socket_path;
	struct macrdna_display_ctrl_resp resp;
	std::memset(&resp, 0, sizeof(resp));

	int32_t rc = macrdna_rpc_once(sock.c_str(), 10000u, MACRDNA_OP_DISPLAY_CTRL,
				      &parsed.req, (uint32_t)sizeof(parsed.req),
				      &resp, (uint32_t)sizeof(resp));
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

	std::string out = parsed.json_out ? format_display_resp_json(resp)
					  : format_display_resp_human(resp);
	std::fputs(out.c_str(), stdout);
	return 0;
}

} /* namespace macrdna::cli */
