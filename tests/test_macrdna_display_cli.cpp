/*
 * Offline ASan/UBSan test suite for `macrdna display` CLI parsing, formatting,
 * and end-to-end RPC against a local mock macrdnad_display peer.
 */
#include "cli/json.h"
#include "cli/macrdna_display.h"
#include "macrdnad_display.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace macrdna;
using namespace macrdna::cli;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool contains(const std::string &hay, const std::string &needle)
{
	return hay.find(needle) != std::string::npos;
}

static size_t count_of(const std::string &hay, const std::string &needle)
{
	size_t n = 0u;
	for (size_t at = hay.find(needle); at != std::string::npos;
	     at = hay.find(needle, at + needle.size()))
		++n;
	return n;
}

/* A name read past the end of its wire array shows up as a run longer than the array. */
static size_t longest_run(const std::string &s, char ch)
{
	size_t best = 0u, cur = 0u;
	for (char c : s) {
		cur = (c == ch) ? cur + 1u : 0u;
		if (cur > best)
			best = cur;
	}
	return best;
}

static JsonValue parse_json(const std::string &text)
{
	JsonValue j;
	assert(json_parse(text, j, nullptr) == 0);
	return j;
}

static const JsonValue &field(const JsonValue &obj, const char *key)
{
	const JsonValue *v = obj.find(key);
	assert(v != nullptr);
	return *v;
}

/* ------------------------------------------------------------------------- */
/* Argument parsing                                                          */
/* ------------------------------------------------------------------------- */

static void test_mode_spec_parsing()
{
	uint32_t w = 0, h = 0, hz = 0;
	std::string err;

	assert(parse_display_mode_spec("3840x2160@60", &w, &h, &hz, err) == 0);
	assert(w == 3840u && h == 2160u && hz == 60000u);

	assert(parse_display_mode_spec("2560x1440@143.998", &w, &h, &hz, err) == 0);
	assert(w == 2560u && h == 1440u && hz == 143998u);

	assert(parse_display_mode_spec("1920x1080", &w, &h, &hz, err) == 0);
	assert(w == 1920u && h == 1080u && hz == 0u);

	assert(parse_display_mode_spec("badmode", &w, &h, &hz, err) != 0);
	assert(parse_display_mode_spec("100x100@60", &w, &h, &hz, err) != 0);
	assert(parse_display_mode_spec("1920x1080@", &w, &h, &hz, err) != 0);
	assert(parse_display_mode_spec("1920x1080@5", &w, &h, &hz, err) != 0);

	/* Accepted refresh rates are plain decimals within 15..1000 Hz, inclusive. */
	assert(parse_display_mode_spec("1920X1080@59.94", &w, &h, &hz, err) == 0 && hz == 59940u);
	assert(parse_display_mode_spec("1920x1080@15", &w, &h, &hz, err) == 0 && hz == 15000u);
	assert(parse_display_mode_spec("1920x1080@1000", &w, &h, &hz, err) == 0 && hz == 1000000u);
	assert(parse_display_mode_spec("1920x1080@14.999", &w, &h, &hz, err) != 0);
	assert(parse_display_mode_spec("1920x1080@1000.001", &w, &h, &hz, err) != 0);
	assert(parse_display_mode_spec("1920x1080@0", &w, &h, &hz, err) != 0);

	/* strtod accepts every one of these; the syntax is digits with at most one '.'. */
	static const char *const bad_hz[] = {
		"1920x1080@ 60", "1920x1080@60 ",  "1920x1080@+60",     "1920x1080@-60",
		"1920x1080@6e1", "1920x1080@0x3C", "1920x1080@0x1.ep5", "1920x1080@1.2.3",
		"1920x1080@.",   "1920x1080@inf",  "1920x1080@nan",     "1920x1080@60Hz",
	};
	for (const char *spec : bad_hz) {
		w = h = hz = 0xdeadu;
		err.clear();
		assert(parse_display_mode_spec(spec, &w, &h, &hz, err) == -EINVAL);
		assert(contains(err, "refresh rate"));
		assert(w == 0xdeadu && h == 0xdeadu && hz == 0xdeadu);
	}

	/* An embedded NUL must not truncate the number: "60\0" "5" is not 60 Hz. */
	{
		const std::string with_nul("1920x1080@60\0"
		                           "5",
		                           14u);
		w = h = hz = 0xdeadu;
		assert(parse_display_mode_spec(with_nul, &w, &h, &hz, err) == -EINVAL);
		assert(w == 0xdeadu && h == 0xdeadu && hz == 0xdeadu);
	}

	/* Digit strings far beyond double range overflow strtod and are rejected. */
	assert(parse_display_mode_spec("1920x1080@" + std::string(400, '9'), &w, &h, &hz, err) !=
	       0);

	std::printf("[PASS] mode_spec_parsing\n");
}

static void test_cli_arg_parsing()
{
	DisplayCliParsed p;
	std::string err;

	assert(parse_display_cli_args({}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Status && p.req.subop == MACRDNA_DISP_STATUS);

	assert(parse_display_cli_args({"probe", "--json"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Probe && p.json_out);

	assert(parse_display_cli_args({"modes", "DP-1"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Modes &&
	       std::strcmp(p.req.connector, "DP-1") == 0);

	assert(parse_display_cli_args({"on", "auto", "2560x1440@120"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::On &&
	       std::strcmp(p.req.connector, "auto") == 0 && p.req.width == 2560u &&
	       p.req.height == 1440u && p.req.refresh_mhz == 120000u);

	assert(parse_display_cli_args({"pattern", "DP-1", "gradient"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Pattern && p.req.pattern == 2u);

	assert(parse_display_cli_args({"pattern", "DP-1", "bogus"}, p, err) != 0);
	assert(parse_display_cli_args({"unknown-sub"}, p, err) != 0);
	assert(parse_display_cli_args({"--socket"}, p, err) != 0);

	assert(parse_display_cli_args({"probe", "-h"}, p, err) == 0 &&
	       p.action == DisplayCliParsed::Action::Help);

	/* `on` with a lone argument: a leading digit means a mode, anything else is a connector. */
	assert(parse_display_cli_args({"on"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::On && p.req.subop == MACRDNA_DISP_OUTPUT_ON);
	assert(std::strcmp(p.req.connector, "auto") == 0);
	assert(p.req.width == 0u && p.req.height == 0u && p.req.refresh_mhz == 0u);

	assert(parse_display_cli_args({"on", "1920x1080"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "auto") == 0);
	assert(p.req.width == 1920u && p.req.height == 1080u && p.req.refresh_mhz == 0u);

	assert(parse_display_cli_args({"on", "1920x1080@59.94"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "auto") == 0);
	assert(p.req.width == 1920u && p.req.height == 1080u && p.req.refresh_mhz == 59940u);

	assert(parse_display_cli_args({"on", "DP-1"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "DP-1") == 0);
	assert(p.req.width == 0u && p.req.height == 0u && p.req.refresh_mhz == 0u);

	assert(parse_display_cli_args({"on", "DP-1", "3840x2160@60"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "DP-1") == 0);
	assert(p.req.width == 3840u && p.req.height == 2160u && p.req.refresh_mhz == 60000u);

	assert(parse_display_cli_args({"on", "DP-1", "bogus"}, p, err) != 0);
	assert(parse_display_cli_args({"on", "3840"}, p, err) != 0);
	assert(parse_display_cli_args({"on", "1920x1080@"}, p, err) != 0);
	assert(parse_display_cli_args({"on", "1920x1080@ 60"}, p, err) != 0);
	assert(parse_display_cli_args({"on", "DP-1", "1920x1080", "extra"}, p, err) != 0);

	/* `pattern` with a lone argument: a pattern name selects the pattern, anything else is a connector. */
	assert(parse_display_cli_args({"pattern"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Pattern &&
	       p.req.subop == MACRDNA_DISP_SHOW_PATTERN);
	assert(std::strcmp(p.req.connector, "auto") == 0 && p.req.pattern == 0u);

	assert(parse_display_cli_args({"pattern", "bars"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "auto") == 0 && p.req.pattern == 0u);
	assert(parse_display_cli_args({"pattern", "white"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "auto") == 0 && p.req.pattern == 1u);
	assert(parse_display_cli_args({"pattern", "gradient"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "auto") == 0 && p.req.pattern == 2u);

	assert(parse_display_cli_args({"pattern", "DP-1"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "DP-1") == 0 && p.req.pattern == 0u);
	assert(parse_display_cli_args({"pattern", "HDMI-A-1", "white"}, p, err) == 0);
	assert(std::strcmp(p.req.connector, "HDMI-A-1") == 0 && p.req.pattern == 1u);
	assert(parse_display_cli_args({"pattern", "a", "b", "c"}, p, err) != 0);

	/* --socket needs a non-empty path. */
	err.clear();
	assert(parse_display_cli_args({"--socket", ""}, p, err) == -EINVAL);
	assert(contains(err, "--socket requires a non-empty path"));
	err.clear();
	assert(parse_display_cli_args({"status", "--socket", ""}, p, err) == -EINVAL);
	assert(contains(err, "--socket"));
	assert(parse_display_cli_args({"status", "--socket", "/tmp/x.sock"}, p, err) == 0);
	assert(p.socket_path == "/tmp/x.sock");

	/* Connector names must fit the wire field (31 bytes plus NUL) rather than being truncated. */
	const std::string longest_ok(MACRDNA_SCANOUT_NAME_BYTES - 1u, 'c');
	const std::string too_long(MACRDNA_SCANOUT_NAME_BYTES, 'c');
	for (const char *sub : {"modes", "monitor", "on", "pattern"}) {
		err.clear();
		assert(parse_display_cli_args({sub, too_long}, p, err) == -EINVAL);
		assert(contains(err, "connector name too long"));
		assert(p.req.connector[0] == '\0');

		assert(parse_display_cli_args({sub, longest_ok}, p, err) == 0);
		assert(longest_ok == p.req.connector);
	}
	err.clear();
	assert(parse_display_cli_args({"on", too_long, "1920x1080"}, p, err) == -EINVAL);
	assert(contains(err, "connector name too long"));
	err.clear();
	assert(parse_display_cli_args({"pattern", too_long, "white"}, p, err) == -EINVAL);
	assert(contains(err, "connector name too long"));

	err.clear();
	assert(parse_display_cli_args({"modes", std::string("DP\0-1", 5u)}, p, err) == -EINVAL);
	assert(contains(err, "NUL"));

	std::printf("[PASS] cli_arg_parsing\n");
}

/* ------------------------------------------------------------------------- */
/* Formatting                                                                */
/* ------------------------------------------------------------------------- */

static void test_formatting()
{
	struct macrdna_display_ctrl_resp resp;
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = MACRDNA_DISP_PROBE;
	resp.u.report.crtcs = 4;
	resp.u.report.connectors = 1;
	resp.u.report.hotplug_epoch = 3;
	std::snprintf(resp.u.report.connector[0].name, sizeof(resp.u.report.connector[0].name),
	              "DP-1");
	resp.u.report.connector[0].id = 100;
	resp.u.report.connector[0].status = 1;
	resp.u.report.connector[0].preferred_width = 3840;
	resp.u.report.connector[0].preferred_height = 2160;
	resp.u.report.connector[0].preferred_refresh = 60;
	resp.u.report.connector[0].lit = 1;
	resp.u.report.connector[0].lit_width = 3840;
	resp.u.report.connector[0].lit_height = 2160;
	resp.u.report.connector[0].lit_refresh = 60;

	std::string human = format_display_resp_human(resp);
	assert(human.find("DP-1") != std::string::npos);
	assert(human.find("3840x2160@60Hz") != std::string::npos);
	assert(human.find("LIT") != std::string::npos);

	std::string js = format_display_resp_json(resp);
	assert(js.find("\"DP-1\"") != std::string::npos);
	assert(js.find("\"hotplug_epoch\":3") != std::string::npos);

	/* A name stops at its first NUL; bytes after it are not part of the name. */
	std::memcpy(resp.u.report.connector[0].name, "DP-1\0junk", 9u);
	assert(contains(format_display_resp_human(resp), "  DP-1 (id=100)"));
	assert(field(field(parse_json(format_display_resp_json(resp)), "connectors").as_array()[0],
	             "name")
	               .as_string() == "DP-1");

	/* A corrupt connector count never indexes past the connector table. */
	resp.u.report.connectors = 99;
	human = format_display_resp_human(resp);
	assert(count_of(human, "(id=") == MACRDNA_DISPLAY_CONNECTORS_MAX);
	assert(field(parse_json(format_display_resp_json(resp)), "connectors").as_array().size() ==
	       MACRDNA_DISPLAY_CONNECTORS_MAX);

	/* MODES */
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = MACRDNA_DISP_MODES;
	resp.u.modes.status = 1;
	resp.u.modes.count = 3;
	resp.u.modes.total = 5;
	resp.u.modes.width_mm = 700;
	resp.u.modes.height_mm = 390;
	resp.u.modes.mode[0] = {3840, 2160, 60000, 0, MACRDNA_DISPLAY_MODE_PREFERRED};
	resp.u.modes.mode[1] = {2560, 1440, 143998, 0, 0};
	resp.u.modes.mode[2] = {1920, 1080, 59940, 0, MACRDNA_DISPLAY_MODE_INTERLACE};

	assert(format_display_resp_human(resp) == "Modes (3/5, status=connected, size=700x390mm):\n"
	                                          "  3840x2160 @ 60.000 Hz [preferred]\n"
	                                          "  2560x1440 @ 143.998 Hz\n"
	                                          "  1920x1080 @ 59.940 Hz [interlace]\n");
	{
		const JsonValue j = parse_json(format_display_resp_json(resp));
		assert(field(j, "subop").as_int() == MACRDNA_DISP_MODES);
		assert(field(j, "status").as_string() == "connected");
		assert(field(j, "total").as_int() == 5);
		assert(field(j, "width_mm").as_int() == 700 &&
		       field(j, "height_mm").as_int() == 390);
		const JsonValue::Array &modes = field(j, "modes").as_array();
		assert(modes.size() == 3u);
		assert(field(modes[0], "width").as_int() == 3840 &&
		       field(modes[0], "height").as_int() == 2160);
		assert(field(modes[0], "refresh_mhz").as_int() == 60000 &&
		       field(modes[0], "preferred").as_bool());
		assert(field(modes[1], "refresh_mhz").as_int() == 143998 &&
		       !field(modes[1], "preferred").as_bool());
		assert(!field(modes[2], "preferred").as_bool());
	}

	/* A corrupt mode count never indexes past the mode table. */
	resp.u.modes.count = 1000;
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MODES_MAX; ++i)
		resp.u.modes.mode[i] = {1920, 1080, 60000, 0, 0};
	assert(count_of(format_display_resp_human(resp), " @ 60.000 Hz") ==
	       MACRDNA_DISPLAY_MODES_MAX);
	assert(field(parse_json(format_display_resp_json(resp)), "modes").as_array().size() ==
	       MACRDNA_DISPLAY_MODES_MAX);

	/* MONITOR */
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = MACRDNA_DISP_MONITOR;
	resp.u.monitor.status = 1;
	resp.u.monitor.width_mm = 700;
	resp.u.monitor.height_mm = 390;
	std::snprintf(resp.u.monitor.name, sizeof(resp.u.monitor.name), "TEST4K");

	assert(format_display_resp_human(resp) ==
	       "Monitor: name=\"TEST4K\" status=connected size=700x390mm\n");
	{
		const JsonValue j = parse_json(format_display_resp_json(resp));
		assert(field(j, "subop").as_int() == MACRDNA_DISP_MONITOR);
		assert(field(j, "name").as_string() == "TEST4K");
		assert(field(j, "status").as_string() == "connected");
		assert(field(j, "width_mm").as_int() == 700 &&
		       field(j, "height_mm").as_int() == 390);
	}

	/* STATS */
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = MACRDNA_DISP_STATS;
	resp.u.stats.frames_received = 42;
	resp.u.stats.frames_flipped = 41;
	resp.u.stats.frames_replaced = 1;
	resp.u.stats.bytes = 33177600;
	resp.u.stats.error = -5;

	assert(format_display_resp_human(resp) ==
	       "Display stats: frames_received=42 frames_flipped=41 frames_replaced=1 "
	       "bytes=33177600 error=-5\n");
	{
		const JsonValue j = parse_json(format_display_resp_json(resp));
		assert(field(j, "subop").as_int() == MACRDNA_DISP_STATS);
		assert(field(j, "frames_received").as_int() == 42 &&
		       field(j, "frames_flipped").as_int() == 41);
		assert(field(j, "frames_replaced").as_int() == 1 &&
		       field(j, "bytes").as_int() == 33177600);
		assert(field(j, "error").as_int() == -5);
	}

	/* Unknown subop */
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = 99;
	assert(format_display_resp_human(resp) == "Display: unknown subop 99\n");
	assert(format_display_resp_json(resp) == "{\"subop\":99}\n");

	std::printf("[PASS] formatting\n");
}

/*
 * Wire name fields are plain char[] with no guaranteed terminator. The response is
 * heap-allocated at its exact size and filled with non-NUL bytes, so a read past a
 * name array runs into the ASan redzone instead of stopping at a NUL inside the struct.
 */
static void test_unterminated_wire_strings()
{
	struct macrdna_display_ctrl_resp *resp =
		static_cast<struct macrdna_display_ctrl_resp *>(std::malloc(sizeof(*resp)));
	assert(resp != nullptr);

	/* Connector names (32-byte arrays), including the last table entry. */
	std::memset(resp, 'A', sizeof(*resp));
	resp->subop = MACRDNA_DISP_PROBE;
	resp->u.report.connectors = MACRDNA_DISPLAY_CONNECTORS_MAX;

	std::string human = format_display_resp_human(*resp);
	assert(count_of(human, "  " + std::string(32, 'A') + " (id=") ==
	       MACRDNA_DISPLAY_CONNECTORS_MAX);
	assert(longest_run(human, 'A') == 32u);

	std::string js = format_display_resp_json(*resp);
	assert(count_of(js, "\"name\":\"" + std::string(32, 'A') + "\"") ==
	       MACRDNA_DISPLAY_CONNECTORS_MAX);
	assert(longest_run(js, 'A') == 32u);

	/* Monitor name (14-byte array followed by padding that is also non-NUL). */
	std::memset(resp, 'A', sizeof(*resp));
	resp->subop = MACRDNA_DISP_MONITOR;

	human = format_display_resp_human(*resp);
	assert(contains(human, "Monitor: name=\"" + std::string(14, 'A') + "\" status="));
	assert(longest_run(human, 'A') == 14u);

	js = format_display_resp_json(*resp);
	assert(contains(js, "\"name\":\"" + std::string(14, 'A') + "\""));
	assert(longest_run(js, 'A') == 14u);

	std::free(resp);
	std::printf("[PASS] unterminated_wire_strings\n");
}

/* ------------------------------------------------------------------------- */
/* Mock macrdnad_display peer                                                */
/* ------------------------------------------------------------------------- */

/* What the fake daemon observed, as seen by both the wire handler and its hardware ops. */
struct Seen {
	uint32_t requests = 0u;
	struct macrdna_display_ctrl_req last_req = {};
	uint32_t on_calls = 0u, on_w = 0u, on_h = 0u, on_hz = 0u;
	char on_conn[MACRDNA_SCANOUT_NAME_BYTES] = {};
	uint32_t off_calls = 0u;
	uint32_t pattern_calls = 0u, pattern = 0xffu;
	char pattern_conn[MACRDNA_SCANOUT_NAME_BYTES] = {};
};

struct FakeHw {
	std::mutex mu;
	bool unterminated_names = false;
	Seen seen;
};

static void fill_report(FakeHw *hw, struct macrdna_display_report_wire *out)
{
	bool unterminated;
	{
		std::lock_guard<std::mutex> lk(hw->mu);
		unterminated = hw->unterminated_names;
	}
	out->version = 1u;
	out->connectors = 2u;
	out->crtcs = 4u;
	out->hotplug_epoch = 7u;
	std::snprintf(out->connector[0].name, sizeof(out->connector[0].name), "HDMI-A-1");
	out->connector[0].id = 101u;
	out->connector[0].status = 2u; /* disconnected */
	std::snprintf(out->connector[1].name, sizeof(out->connector[1].name), "DP-1");
	out->connector[1].id = 102u;
	out->connector[1].status = 1u; /* connected */
	out->connector[1].preferred_width = 3840u;
	out->connector[1].preferred_height = 2160u;
	out->connector[1].preferred_refresh = 60u;
	if (unterminated) {
		/* A buggy daemon: the name fills its whole array with no terminator. */
		std::memset(out->connector[0].name, 'B', sizeof(out->connector[0].name));
	}
}

static int fake_status(void *ctx, struct macrdna_display_report_wire *out)
{
	fill_report(static_cast<FakeHw *>(ctx), out);
	return 0;
}

static int fake_probe(void *ctx, struct macrdna_display_report_wire *out)
{
	return fake_status(ctx, out);
}

static int fake_modes(void *ctx, const char *connector, struct macrdna_display_modes_wire *out)
{
	(void)ctx;
	if (!connector || std::strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	out->version = 1u;
	out->status = 1u;
	out->count = 3u;
	out->total = 3u;
	out->width_mm = 700u;
	out->height_mm = 390u;
	out->mode[0] = {3840, 2160, 60000, 594000, MACRDNA_DISPLAY_MODE_PREFERRED};
	out->mode[1] = {2560, 1440, 143998, 0, 0};
	out->mode[2] = {1920, 1080, 59940, 0, MACRDNA_DISPLAY_MODE_INTERLACE};
	return 0;
}

static int fake_monitor(void *ctx, const char *connector, struct macrdna_display_monitor_wire *out)
{
	auto *hw = static_cast<FakeHw *>(ctx);
	if (!connector || std::strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	out->status = 1u;
	out->width_mm = 700u;
	out->height_mm = 390u;
	bool unterminated;
	{
		std::lock_guard<std::mutex> lk(hw->mu);
		unterminated = hw->unterminated_names;
	}
	if (unterminated) {
		std::memset(out->name, 'M', sizeof(out->name));
		std::memset(out->pad, 'M', sizeof(out->pad));
	} else {
		std::snprintf(out->name, sizeof(out->name), "TEST4K");
	}
	return 0;
}

static int fake_output_on(void *ctx, const char *connector, uint32_t w, uint32_t h, uint32_t hz,
                          struct macrdna_display_report_wire *out)
{
	auto *hw = static_cast<FakeHw *>(ctx);
	{
		std::lock_guard<std::mutex> lk(hw->mu);
		hw->seen.on_calls++;
		hw->seen.on_w = w;
		hw->seen.on_h = h;
		hw->seen.on_hz = hz;
		std::snprintf(hw->seen.on_conn, sizeof(hw->seen.on_conn), "%s",
		              connector ? connector : "");
	}
	fill_report(hw, out);
	out->showing = 1u;
	out->connector[1].lit = 1u;
	out->connector[1].lit_width = w;
	out->connector[1].lit_height = h;
	out->connector[1].lit_refresh = hz / 1000u;
	out->connector[1].crtc = 3u;
	return 0;
}

static int fake_output_off(void *ctx, struct macrdna_display_report_wire *out)
{
	auto *hw = static_cast<FakeHw *>(ctx);
	{
		std::lock_guard<std::mutex> lk(hw->mu);
		hw->seen.off_calls++;
	}
	fill_report(hw, out);
	out->showing = 0u;
	return 0;
}

static int fake_show_pattern(void *ctx, const char *connector, uint32_t pattern,
                             struct macrdna_display_report_wire *out)
{
	auto *hw = static_cast<FakeHw *>(ctx);
	{
		std::lock_guard<std::mutex> lk(hw->mu);
		hw->seen.pattern_calls++;
		hw->seen.pattern = pattern;
		std::snprintf(hw->seen.pattern_conn, sizeof(hw->seen.pattern_conn), "%s",
		              connector ? connector : "<auto>");
	}
	fill_report(hw, out);
	out->showing = 1u;
	out->pattern = pattern;
	return 0;
}

static int fake_stats(void *ctx, struct macrdna_display_stats_wire *out)
{
	(void)ctx;
	out->version = 3u;
	out->engines = 2u;
	out->frames_received = 42u;
	out->frames_flipped = 41u;
	out->frames_replaced = 1u;
	out->bytes = 33177600u;
	out->error = -5;
	return 0;
}

static void fake_stop(void *ctx)
{
	(void)ctx;
}

static const struct macrdnad_display_ops k_fake_ops = {
	.status = fake_status,
	.probe = fake_probe,
	.modes = fake_modes,
	.monitor = fake_monitor,
	.output_on = fake_output_on,
	.output_off = fake_output_off,
	.show_pattern = fake_show_pattern,
	.stats = fake_stats,
	.stop = fake_stop,
	.attach_client = nullptr,
	.scanout = nullptr,
};

static void on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                       const uint8_t *payload, void *user);

/*
 * The real macrdnad_display dispatcher over injected fake hardware, served on a
 * temporary AF_UNIX socket. Connections are served one at a time: `cmd_display`
 * connects, makes one call, and closes.
 */
struct MockDaemon {
	std::string dir;
	std::string sock;
	FakeHw hw;
	struct macrdnad_display *disp = nullptr;
	int lfd = -1;
	std::atomic<bool> stop{false};
	std::thread th;

	void start(bool display_enabled)
	{
		char tmpl[] = "/tmp/macrdna_dispcli_XXXXXX";
		char *res = ::mkdtemp(tmpl);
		assert(res != nullptr);
		dir = res;
		sock = dir + "/d.sock";

		disp = macrdnad_display_create(&k_fake_ops, &hw, display_enabled);
		assert(disp != nullptr);

		lfd = macrdna_wire_listen_unix(sock.c_str(), 8);
		assert(lfd >= 0);

		th = std::thread([this] {
			static const struct macrdna_peer_callbacks cb = {nullptr, on_request,
			                                                 nullptr};
			while (!stop.load()) {
				struct pollfd pfd = {lfd, POLLIN, 0};
				if (::poll(&pfd, 1, 20) <= 0)
					continue;
				int fd = ::accept(lfd, nullptr, nullptr);
				if (fd < 0)
					continue;
				(void)macrdna_peer_serve(fd, nullptr, &cb, this);
			}
		});
	}

	void shutdown()
	{
		stop.store(true);
		if (th.joinable())
			th.join();
		::close(lfd);
		lfd = -1;
		macrdnad_display_destroy(disp);
		disp = nullptr;
		::unlink(sock.c_str());
		::rmdir(dir.c_str());
	}

	Seen seen()
	{
		std::lock_guard<std::mutex> lk(hw.mu);
		return hw.seen;
	}

	void set_unterminated_names(bool on)
	{
		std::lock_guard<std::mutex> lk(hw.mu);
		hw.unterminated_names = on;
	}
};

static void on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                       const uint8_t *payload, void *user)
{
	auto *d = static_cast<MockDaemon *>(user);
	{
		std::lock_guard<std::mutex> lk(d->hw.mu);
		d->hw.seen.requests++;
		if (hdr->op == MACRDNA_OP_DISPLAY_CTRL &&
		    hdr->payload_len == sizeof(d->hw.seen.last_req))
			std::memcpy(&d->hw.seen.last_req, payload, sizeof(d->hw.seen.last_req));
	}
	if (hdr->op == MACRDNA_OP_DISPLAY_CTRL) {
		macrdnad_display_handle_ctrl(d->disp, peer, hdr->req_id, payload, hdr->payload_len);
		return;
	}
	(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY, nullptr,
	                                0u);
}

struct Run {
	int rc = -1;
	std::string out;
	std::string err;
};

static std::string read_all(int fd)
{
	std::string out;
	(void)::lseek(fd, 0, SEEK_SET);
	char buf[1024];
	ssize_t n;
	while ((n = ::read(fd, buf, sizeof(buf))) > 0)
		out.append(buf, static_cast<size_t>(n));
	return out;
}

/* Runs cmd_display with stdout and stderr captured; args are passed through unchanged. */
static Run run_display_args(const std::vector<std::string> &args)
{
	char otmpl[] = "/tmp/macrdna_dispcli_out_XXXXXX";
	char etmpl[] = "/tmp/macrdna_dispcli_err_XXXXXX";
	const int ofd = ::mkstemp(otmpl);
	const int efd = ::mkstemp(etmpl);
	assert(ofd >= 0 && efd >= 0);
	/* The descriptors stay valid; unlinking now leaves nothing behind if an assert aborts. */
	::unlink(otmpl);
	::unlink(etmpl);

	std::fflush(stdout);
	std::fflush(stderr);
	const int so = ::dup(1), se = ::dup(2);
	::dup2(ofd, 1);
	::dup2(efd, 2);

	Run r;
	r.rc = cmd_display(InstallPaths{}, args);

	std::fflush(stdout);
	std::fflush(stderr);
	::dup2(so, 1);
	::dup2(se, 2);
	::close(so);
	::close(se);
	r.out = read_all(ofd);
	r.err = read_all(efd);
	::close(ofd);
	::close(efd);
	return r;
}

static Run run_display(const MockDaemon &d, std::vector<std::string> args)
{
	args.push_back("--socket");
	args.push_back(d.sock);
	return run_display_args(args);
}

/* A usage error exits 2 with a diagnostic and never reaches the daemon. */
static void expect_usage_error(MockDaemon &d, std::vector<std::string> args, const char *needle)
{
	const uint32_t before = d.seen().requests;
	const Run r = run_display(d, std::move(args));
	assert(r.rc == 2);
	assert(contains(r.err, needle));
	assert(r.out.empty());
	assert(d.seen().requests == before);
}

/* Read-only queries in human and JSON form. */
static void test_cmd_display_queries()
{
	MockDaemon d;
	d.start(true);

	/* status, including the default subcommand */
	Run r = run_display(d, {"status"});
	assert(r.rc == 0 && r.err.empty());
	assert(r.out == "Display: crtcs=4 connectors=2 showing=no hotplug_epoch=7\n"
	                "  HDMI-A-1 (id=101): disconnected\n"
	                "  DP-1 (id=102): connected preferred=3840x2160@60Hz\n");
	assert(d.seen().last_req.subop == MACRDNA_DISP_STATUS);

	r = run_display(d, {});
	assert(r.rc == 0 && contains(r.out, "hotplug_epoch=7"));
	assert(d.seen().last_req.subop == MACRDNA_DISP_STATUS);

	r = run_display(d, {"status", "--json"});
	assert(r.rc == 0);
	{
		const JsonValue j = parse_json(r.out);
		assert(field(j, "subop").as_int() == MACRDNA_DISP_STATUS);
		assert(field(j, "crtcs").as_int() == 4 && field(j, "hotplug_epoch").as_int() == 7);
		assert(!field(j, "showing").as_bool());
		const JsonValue::Array &conns = field(j, "connectors").as_array();
		assert(conns.size() == 2u);
		assert(field(conns[0], "name").as_string() == "HDMI-A-1");
		assert(field(conns[0], "status").as_string() == "disconnected");
		assert(field(conns[1], "name").as_string() == "DP-1");
		assert(field(conns[1], "status").as_string() == "connected");
		assert(field(conns[1], "preferred_width").as_int() == 3840);
	}

	r = run_display(d, {"probe"});
	assert(r.rc == 0 && contains(r.out, "DP-1 (id=102)"));
	assert(d.seen().last_req.subop == MACRDNA_DISP_PROBE);

	/* modes: auto goes to the daemon as "auto"; an unknown connector fails in the daemon */
	r = run_display(d, {"modes"});
	assert(r.rc == 0);
	assert(r.out == "Modes (3/3, status=connected, size=700x390mm):\n"
	                "  3840x2160 @ 60.000 Hz [preferred]\n"
	                "  2560x1440 @ 143.998 Hz\n"
	                "  1920x1080 @ 59.940 Hz [interlace]\n");
	assert(d.seen().last_req.subop == MACRDNA_DISP_MODES);
	assert(std::strcmp(d.seen().last_req.connector, "auto") == 0);

	r = run_display(d, {"modes", "DP-1", "--json"});
	assert(r.rc == 0);
	assert(std::strcmp(d.seen().last_req.connector, "DP-1") == 0);
	{
		const JsonValue j = parse_json(r.out);
		assert(field(j, "status").as_string() == "connected" &&
		       field(j, "total").as_int() == 3);
		assert(field(j, "width_mm").as_int() == 700 &&
		       field(j, "height_mm").as_int() == 390);
		const JsonValue::Array &modes = field(j, "modes").as_array();
		assert(modes.size() == 3u);
		assert(field(modes[0], "width").as_int() == 3840 &&
		       field(modes[0], "preferred").as_bool());
		assert(field(modes[1], "refresh_mhz").as_int() == 143998 &&
		       !field(modes[1], "preferred").as_bool());
	}

	r = run_display(d, {"modes", "HDMI-A-1"});
	assert(r.rc == 1 && r.out.empty() && contains(r.err, "macrdna display: RPC failed"));
	assert(std::strcmp(d.seen().last_req.connector, "HDMI-A-1") == 0);

	/* monitor */
	r = run_display(d, {"monitor"});
	assert(r.rc == 0);
	assert(r.out == "Monitor: name=\"TEST4K\" status=connected size=700x390mm\n");
	assert(d.seen().last_req.subop == MACRDNA_DISP_MONITOR);
	assert(std::strcmp(d.seen().last_req.connector, "auto") == 0);

	r = run_display(d, {"monitor", "DP-1", "--json"});
	assert(r.rc == 0);
	{
		const JsonValue j = parse_json(r.out);
		assert(field(j, "name").as_string() == "TEST4K" &&
		       field(j, "status").as_string() == "connected");
		assert(field(j, "width_mm").as_int() == 700 &&
		       field(j, "height_mm").as_int() == 390);
	}

	/* stats */
	r = run_display(d, {"stats"});
	assert(r.rc == 0);
	assert(r.out == "Display stats: frames_received=42 frames_flipped=41 frames_replaced=1 "
	                "bytes=33177600 error=-5\n");
	assert(d.seen().last_req.subop == MACRDNA_DISP_STATS);

	r = run_display(d, {"stats", "--json"});
	assert(r.rc == 0);
	{
		const JsonValue j = parse_json(r.out);
		assert(field(j, "frames_received").as_int() == 42 &&
		       field(j, "frames_flipped").as_int() == 41);
		assert(field(j, "frames_replaced").as_int() == 1 &&
		       field(j, "bytes").as_int() == 33177600);
		assert(field(j, "error").as_int() == -5);
	}

	d.shutdown();
	std::printf("[PASS] cmd_display_queries\n");
}

/* Output control: the arguments reach the daemon as the intended connector, mode, and pattern. */
static void test_cmd_display_output_control()
{
	MockDaemon d;
	d.start(true);

	/* on <WxH[@Hz]>: a lone mode leaves the connector on auto instead of naming a connector "2560x1440@120" */
	Run r = run_display(d, {"on", "2560x1440@120"});
	assert(r.rc == 0);
	assert(contains(r.out, "showing=yes") && contains(r.out, "[LIT 2560x1440@120Hz crtc=3]"));
	{
		const Seen s = d.seen();
		assert(s.last_req.subop == MACRDNA_DISP_OUTPUT_ON);
		assert(std::strcmp(s.last_req.connector, "auto") == 0);
		assert(s.last_req.width == 2560u && s.last_req.height == 1440u &&
		       s.last_req.refresh_mhz == 120000u);
		assert(s.on_calls == 1u && std::strcmp(s.on_conn, "DP-1") == 0);
		assert(s.on_w == 2560u && s.on_h == 1440u && s.on_hz == 120000u);
	}

	r = run_display(d, {"on", "2560x1440"});
	assert(r.rc == 0);
	{
		const Seen s = d.seen();
		assert(std::strcmp(s.last_req.connector, "auto") == 0);
		assert(s.last_req.width == 2560u && s.last_req.height == 1440u &&
		       s.last_req.refresh_mhz == 0u);
		assert(std::strcmp(s.on_conn, "DP-1") == 0);
		assert(s.on_w == 2560u && s.on_h == 1440u && s.on_hz == 143998u);
	}

	r = run_display(d, {"on", "DP-1", "3840x2160@59.94"});
	assert(r.rc == 0);
	{
		const Seen s = d.seen();
		assert(std::strcmp(s.last_req.connector, "DP-1") == 0 &&
		       s.last_req.refresh_mhz == 59940u);
		assert(std::strcmp(s.on_conn, "DP-1") == 0);
		assert(s.on_w == 3840u && s.on_h == 2160u && s.on_hz == 59940u);
	}

	r = run_display(d, {"on"});
	assert(r.rc == 0);
	{
		const Seen s = d.seen();
		assert(std::strcmp(s.last_req.connector, "auto") == 0);
		assert(s.last_req.width == 0u && s.last_req.height == 0u &&
		       s.last_req.refresh_mhz == 0u);
		assert(std::strcmp(s.on_conn, "DP-1") == 0);
		assert(s.on_w == 3840u && s.on_h == 2160u && s.on_hz == 60000u);
	}

	/* pattern <bars|white|gradient>: a lone pattern name keeps the connector on auto */
	r = run_display(d, {"pattern", "white"});
	assert(r.rc == 0 && contains(r.out, "showing=yes"));
	{
		const Seen s = d.seen();
		assert(s.last_req.subop == MACRDNA_DISP_SHOW_PATTERN);
		assert(std::strcmp(s.last_req.connector, "auto") == 0 && s.last_req.pattern == 1u);
		assert(s.pattern == 1u && std::strcmp(s.pattern_conn, "<auto>") == 0);
	}

	r = run_display(d, {"pattern", "gradient", "--json"});
	assert(r.rc == 0);
	{
		const JsonValue j = parse_json(r.out);
		assert(field(j, "showing").as_bool() && field(j, "pattern").as_int() == 2);
		assert(d.seen().pattern == 2u);
	}

	r = run_display(d, {"pattern", "DP-1", "gradient"});
	assert(r.rc == 0);
	assert(d.seen().pattern == 2u && std::strcmp(d.seen().pattern_conn, "DP-1") == 0);

	r = run_display(d, {"pattern", "DP-1"});
	assert(r.rc == 0);
	assert(d.seen().pattern == 0u && std::strcmp(d.seen().pattern_conn, "DP-1") == 0);

	r = run_display(d, {"pattern"});
	assert(r.rc == 0);
	assert(d.seen().pattern == 0u && std::strcmp(d.seen().pattern_conn, "<auto>") == 0);

	/* off */
	r = run_display(d, {"off"});
	assert(r.rc == 0 && contains(r.out, "showing=no"));
	assert(d.seen().off_calls == 1u && d.seen().last_req.subop == MACRDNA_DISP_OUTPUT_OFF);

	d.shutdown();
	std::printf("[PASS] cmd_display_output_control\n");
}

/* Usage errors exit 2 without reaching the daemon, runtime failures exit 1, help exits 0. */
static void test_cmd_display_error_paths()
{
	MockDaemon d;
	d.start(true);

	/* The longest connector name that fits the wire field is delivered intact; one more byte is rejected. */
	const std::string longest_ok(MACRDNA_SCANOUT_NAME_BYTES - 1u, 'c');
	Run r = run_display(d, {"modes", longest_ok});
	assert(r.rc == 1 && contains(r.err, "RPC failed"));
	assert(longest_ok == d.seen().last_req.connector);
	assert(d.seen().last_req.connector[MACRDNA_SCANOUT_NAME_BYTES - 1u] == '\0');

	expect_usage_error(d, {"modes", std::string(MACRDNA_SCANOUT_NAME_BYTES, 'c')},
	                   "connector name too long");
	expect_usage_error(d, {"monitor", std::string(40u, 'c')}, "connector name too long");
	expect_usage_error(d, {"on", std::string(40u, 'c'), "1920x1080"},
	                   "connector name too long");
	expect_usage_error(d, {"pattern", std::string(40u, 'c'), "white"},
	                   "connector name too long");

	/* @Hz must be plain digits. */
	expect_usage_error(d, {"on", "1920x1080@ 60"}, "invalid refresh rate");
	expect_usage_error(d, {"on", "DP-1", "1920x1080@+60"}, "invalid refresh rate");
	expect_usage_error(d, {"on", "DP-1", "1920x1080@0x3C"}, "invalid refresh rate");

	expect_usage_error(d, {"pattern", "DP-1", "bogus"}, "unknown pattern 'bogus'");
	expect_usage_error(d, {"--bogus"}, "unknown option '--bogus'");

	/* An empty --socket is rejected, not treated as "use the default socket". */
	{
		const char *prev = std::getenv("MACRDNA_SOCKET");
		const bool had_prev = prev != nullptr;
		const std::string saved = had_prev ? prev : "";
		/* Point the default at the mock so a regression would reach it instead of a real daemon. */
		::setenv("MACRDNA_SOCKET", d.sock.c_str(), 1);

		const uint32_t before = d.seen().requests;
		r = run_display_args({"status", "--socket", ""});
		assert(r.rc == 2 && contains(r.err, "--socket requires a non-empty path") &&
		       r.out.empty());
		assert(d.seen().requests == before);

		if (had_prev)
			::setenv("MACRDNA_SOCKET", saved.c_str(), 1);
		else
			::unsetenv("MACRDNA_SOCKET");
	}

	/* Help needs no daemon. */
	{
		const uint32_t before = d.seen().requests;
		r = run_display_args({"probe", "--help", "--socket", d.dir + "/gone.sock"});
		assert(r.rc == 0 && contains(r.out, "Usage: macrdna display") && r.err.empty());
		assert(d.seen().requests == before);
	}

	/* A daemon that is not listening is a runtime failure, not a usage error. */
	r = run_display_args({"status", "--socket", d.dir + "/gone.sock"});
	assert(r.rc == 1 && r.out.empty() && contains(r.err, "macrdna display: RPC failed"));

	d.shutdown();
	std::printf("[PASS] cmd_display_error_paths\n");
}

/* A daemon whose names fill their wire arrays with no terminator is rendered bounded. */
static void test_cmd_display_unterminated_names()
{
	MockDaemon d;
	d.start(true);
	d.set_unterminated_names(true);

	Run r = run_display(d, {"status"});
	assert(r.rc == 0);
	assert(contains(r.out, "  " + std::string(32, 'B') + " (id=101): disconnected\n"));
	assert(longest_run(r.out, 'B') == 32u);

	r = run_display(d, {"status", "--json"});
	assert(r.rc == 0);
	assert(field(field(parse_json(r.out), "connectors").as_array()[0], "name").as_string() ==
	       std::string(32, 'B'));

	r = run_display(d, {"monitor"});
	assert(r.rc == 0);
	assert(r.out ==
	       "Monitor: name=\"" + std::string(14, 'M') + "\" status=connected size=700x390mm\n");

	r = run_display(d, {"monitor", "--json"});
	assert(r.rc == 0);
	assert(field(parse_json(r.out), "name").as_string() == std::string(14, 'M'));

	d.shutdown();
	std::printf("[PASS] cmd_display_unterminated_names\n");
}

static void test_cmd_display_engine_disabled()
{
	MockDaemon d;
	d.start(false);

	const Run r = run_display(d, {"status"});
	assert(r.rc == 1 && r.out.empty());
	assert(contains(r.err, "display engine disabled in macrdnad"));
	assert(contains(r.err, "--display"));
	assert(d.seen().requests == 1u);

	d.shutdown();
	std::printf("[PASS] cmd_display_engine_disabled\n");
}

/* `macrdna display desktop`: help, status, validation. Never touches launchd state. */
static void test_cmd_display_desktop()
{
	Run r = run_display_args({"desktop", "--help"});
	assert(r.rc == 0 && r.err.empty());
	assert(contains(r.out, "Usage: macrdna display desktop"));
	assert(contains(r.out, "--foreground") && contains(r.out, "--poll-ms"));

	r = run_display_args({"--help"});
	assert(r.rc == 0 && contains(r.out, "desktop [on|off|status]"));

	/* status is the default action and is local-only (no daemon needed) */
	r = run_display_args({"desktop", "status", "--json"});
	assert(r.rc == 0 && r.err.empty());
	const JsonValue j = parse_json(r.out);
	assert(field(j, "service").as_string() == "com.macrdna.display-agent");
	assert(field(j, "loaded").is_bool());
	assert(field(j, "agent_installed").is_bool());
	assert(contains(field(j, "agent_binary").as_string(), "macrdna-display-agent"));

	r = run_display_args({"desktop"});
	assert(r.rc == 0 && contains(r.out, "Desktop mirror:") &&
	       contains(r.out, "com.macrdna.display-agent"));

	/* validation errors exit 2 with a diagnostic and no output */
	const struct {
		std::vector<std::string> args;
		const char *needle;
	} bad[] = {
		{{"desktop", "on", "--connector", "DP 1"}, "invalid --connector"},
		{{"desktop", "on", "--connector", "../x"}, "invalid --connector"},
		{{"desktop", "on", "--connector", ""}, "invalid --connector"},
		{{"desktop", "on", "--connector", std::string(32, 'a')}, "invalid --connector"},
		{{"desktop", "on", "--connector"}, "--connector requires a name"},
		{{"desktop", "on", "--poll-ms", "49"}, "invalid --poll-ms"},
		{{"desktop", "on", "--poll-ms", "5001"}, "invalid --poll-ms"},
		{{"desktop", "on", "--poll-ms", "fast"}, "invalid --poll-ms"},
		{{"desktop", "on", "--poll-ms"}, "--poll-ms requires a value"},
		{{"desktop", "bogus"}, "unknown desktop action"},
		{{"desktop", "on", "off"}, "at most one action"},
		{{"desktop", "status", "--foreground"}, "--foreground is only valid with 'on'"},
		{{"desktop", "--bogus"}, "unknown option"},
	};
	for (const auto &b : bad) {
		r = run_display_args(b.args);
		assert(r.rc == 2);
		assert(contains(r.err, b.needle));
		assert(r.out.empty());
	}

	/* value-taking options before the positional still route to desktop */
	r = run_display_args({"--connector", "DP-1", "desktop", "status", "--json"});
	assert(r.rc == 0 && r.err.empty());
	assert(field(parse_json(r.out), "service").as_string() == "com.macrdna.display-agent");
	r = run_display_args({"--socket", "--foreground", "desktop", "on"});
	assert(r.rc == 2 && contains(r.err, "--socket requires a path") && r.out.empty());

	/* a missing agent binary is reported before any LaunchAgent is written */
	r = run_display_args({"desktop", "on", "--connector", "DP-1", "--poll-ms", "50"});
	assert(r.rc == 1 && contains(r.err, "macrdna-display-agent not found"));
	r = run_display_args({"desktop", "on", "--foreground"});
	assert(r.rc == 1 && contains(r.err, "macrdna-display-agent not found"));

	std::printf("[PASS] cmd_display_desktop\n");
}

int main()
{
	test_mode_spec_parsing();
	test_cli_arg_parsing();
	test_formatting();
	test_unterminated_wire_strings();
	test_cmd_display_queries();
	test_cmd_display_output_control();
	test_cmd_display_error_paths();
	test_cmd_display_unterminated_names();
	test_cmd_display_engine_disabled();
	test_cmd_display_desktop();
	std::printf("ALL MACRDNA DISPLAY CLI SUITES PASSED (10/10)\n");
	return 0;
}
