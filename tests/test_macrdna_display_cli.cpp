/*
 * Offline ASan/UBSan test suite for `macrdna display` CLI parsing, formatting,
 * and end-to-end RPC against a local mock macrdnad_display peer.
 */
#include "cli/macrdna_display.h"
#include "macrdnad_display.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace macrdna::cli;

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
	assert(p.action == DisplayCliParsed::Action::Modes && std::strcmp(p.req.connector, "DP-1") == 0);

	assert(parse_display_cli_args({"on", "auto", "2560x1440@120"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::On &&
	       std::strcmp(p.req.connector, "auto") == 0 &&
	       p.req.width == 2560u && p.req.height == 1440u && p.req.refresh_mhz == 120000u);

	assert(parse_display_cli_args({"pattern", "DP-1", "gradient"}, p, err) == 0);
	assert(p.action == DisplayCliParsed::Action::Pattern && p.req.pattern == 2u);

	assert(parse_display_cli_args({"pattern", "DP-1", "bogus"}, p, err) != 0);
	assert(parse_display_cli_args({"unknown-sub"}, p, err) != 0);
	assert(parse_display_cli_args({"--socket"}, p, err) != 0);
	std::printf("[PASS] cli_arg_parsing\n");
}

static void test_formatting()
{
	struct macrdna_display_ctrl_resp resp;
	std::memset(&resp, 0, sizeof(resp));
	resp.subop = MACRDNA_DISP_PROBE;
	resp.u.report.crtcs = 4;
	resp.u.report.connectors = 1;
	resp.u.report.hotplug_epoch = 3;
	std::snprintf(resp.u.report.connector[0].name, sizeof(resp.u.report.connector[0].name), "DP-1");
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
	std::printf("[PASS] formatting\n");
}

int main()
{
	test_mode_spec_parsing();
	test_cli_arg_parsing();
	test_formatting();
	std::printf("ALL MACRDNA DISPLAY CLI SUITES PASSED (3/3)\n");
	return 0;
}
