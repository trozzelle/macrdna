/*
 * macrdna: macrdna_recovery_gate.h
 *
 * Pure-C11 Thunderbolt GPU recovery policy and state tracker.
 * Decouples full Mode 1 ASIC reset gating and wedge tracking from
 * mac_linuxgpu headers so the gate is unit-tested under ASan/UBSan.
 */
#ifndef MACRDNA_RECOVERY_GATE_H
#define MACRDNA_RECOVERY_GATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_RECOVERY_FLAG_WEDGED    (1u << 0)
#define MACRDNA_RECOVERY_FLAG_VRAM_LOST (1u << 1)

struct macrdna_recovery_snapshot {
	uint64_t generation;
	uint64_t queue_resets;
	uint64_t vram_lost;
	uint32_t flags;
	int32_t  last_result;
	bool     wedged;
};

/* Initialize recovery gate policy and reset snapshot state. */
void        macrdna_recovery_gate_init(bool allow_full_reset);

/* Track active clients that hold BAR mappings (blocks Mode 1 full reset). */
void        macrdna_recovery_gate_set_bar_clients(uint32_t count);
void        macrdna_recovery_gate_bar_client_acquire(void);
void        macrdna_recovery_gate_bar_client_release(void);
uint32_t    macrdna_recovery_gate_bar_clients(void);

/*
 * Callback compatible with rt_recovery_set_full_reset_gate():
 * returns NULL only when full reset is explicitly enabled AND no client holds
 * a BAR mapping; otherwise returns a static reason string causing a safe wedge.
 */
const char *macrdna_recovery_full_reset_gate(void);

/* Record an upstream rt_recovery_state notification. */
void        macrdna_recovery_record_state(uint64_t generation, uint64_t queue_resets,
					  uint64_t vram_lost, uint32_t flags,
					  int32_t last_result);
bool        macrdna_recovery_is_wedged(void);
void        macrdna_recovery_get_snapshot(struct macrdna_recovery_snapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_RECOVERY_GATE_H */
