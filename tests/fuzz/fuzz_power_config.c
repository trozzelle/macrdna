/*
 * libFuzzer harness for power.json parser and deterministic serializer roundtrip.
 */

#include "macrdna_power_config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size > MACRDNA_POWER_CONFIG_MAX_BYTES + 256u)
		return 0;

	struct macrdna_power_config cfg;
	macrdna_power_config_init(&cfg);
	int rc = macrdna_power_config_parse((const char *)data, size, &cfg);
	if (rc == 0) {
		char buf[4096];
		size_t written = 0;
		int frc = macrdna_power_config_format(&cfg, buf, sizeof(buf), &written);
		if (frc != 0)
			abort();

		struct macrdna_power_config cfg2;
		macrdna_power_config_init(&cfg2);
		int rc2 = macrdna_power_config_parse(buf, written, &cfg2);
		if (rc2 != 0 || cfg2.present_mask != cfg.present_mask)
			abort();
	}
	return 0;
}
