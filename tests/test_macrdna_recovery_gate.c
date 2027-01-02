#include "macrdna_recovery_gate.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

int main(void)
{
	/* Default Thunderbolt policy: refuse full Mode 1 reset even with 0 BAR clients. */
	macrdna_recovery_gate_init(false);
	macrdna_recovery_gate_set_bar_clients(0);
	assert(macrdna_recovery_full_reset_gate() != NULL);

	/* Opt-in full reset allowed ONLY when 0 clients hold BAR mappings. */
	macrdna_recovery_gate_init(true);
	assert(macrdna_recovery_full_reset_gate() == NULL);

	macrdna_recovery_gate_bar_client_acquire();
	assert(macrdna_recovery_gate_bar_clients() == 1u);
	assert(macrdna_recovery_full_reset_gate() != NULL);

	macrdna_recovery_gate_bar_client_acquire();
	assert(macrdna_recovery_gate_bar_clients() == 2u);
	assert(macrdna_recovery_full_reset_gate() != NULL);

	macrdna_recovery_gate_bar_client_release();
	assert(macrdna_recovery_gate_bar_clients() == 1u);
	assert(macrdna_recovery_full_reset_gate() != NULL);

	macrdna_recovery_gate_bar_client_release();
	assert(macrdna_recovery_gate_bar_clients() == 0u);
	assert(macrdna_recovery_full_reset_gate() == NULL);

	/* Underflow protection on extra release. */
	macrdna_recovery_gate_bar_client_release();
	assert(macrdna_recovery_gate_bar_clients() == 0u);

	/* Recovery state and wedge tracking. */
	struct macrdna_recovery_snapshot snap;
	macrdna_recovery_get_snapshot(&snap);
	assert(!snap.wedged);
	assert(snap.generation == 0u);

	macrdna_recovery_record_state(1u, 1u, 0u, 0u, 0);
	assert(!macrdna_recovery_is_wedged());
	macrdna_recovery_get_snapshot(&snap);
	assert(snap.generation == 1u);
	assert(snap.queue_resets == 1u);
	assert(snap.vram_lost == 0u);
	assert(snap.last_result == 0);

	macrdna_recovery_record_state(
		2u, 1u, 1u, MACRDNA_RECOVERY_FLAG_WEDGED | MACRDNA_RECOVERY_FLAG_VRAM_LOST, -19);
	assert(macrdna_recovery_is_wedged());
	macrdna_recovery_get_snapshot(&snap);
	assert(snap.generation == 2u);
	assert(snap.vram_lost == 1u);
	assert(snap.last_result == -19);
	assert(snap.wedged);

	printf("test_macrdna_recovery_gate: OK\n");
	return 0;
}
