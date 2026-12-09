/*
 * libFuzzer harness for the CLI RFC 8259 JSON parser and serializers.
 */

#include "cli/json.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size > 65536u)
		return 0;

	std::string_view input(reinterpret_cast<const char *>(data), size);
	macrdna::JsonValue val;
	std::string err;
	if (macrdna::json_parse(input, val, &err) == 0) {
		std::string compact = macrdna::json_stringify(val);
		macrdna::JsonValue reparsed;
		if (macrdna::json_parse(compact, reparsed, &err) != 0)
			std::abort();

		(void)macrdna::json_dumps_python(val);
		macrdna::JsonDumpsOptions opts;
		opts.indent = 2;
		opts.compact = true;
		(void)macrdna::json_dumps_python(val, opts);
	}

	macrdna::JsonValue ordered;
	macrdna::JsonParseOptions parse_opts;
	parse_opts.preserve_key_order = true;
	(void)macrdna::json_parse(input, ordered, nullptr, parse_opts);
	return 0;
}
