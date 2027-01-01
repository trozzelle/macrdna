/*
 * macrdna: macrdna_recovery_gate.c
 *
 * Pure-C11 Thunderbolt GPU recovery full-reset gate and state tracker.
 */

#include "macrdna_recovery_gate.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

static atomic_bool g_allow_full_reset = false;
static atomic_uint_fast32_t g_bar_clients = 0;
static atomic_bool g_wedged = false;
static pthread_mutex_t g_snap_lock = PTHREAD_MUTEX_INITIALIZER;
static struct macrdna_recovery_snapshot g_snap;

void macrdna_recovery_gate_init(bool allow_full_reset)
{
	atomic_store_explicit(&g_allow_full_reset, allow_full_reset, memory_order_release);
	atomic_store_explicit(&g_bar_clients, 0u, memory_order_release);
	pthread_mutex_lock(&g_snap_lock);
	memset(&g_snap, 0, sizeof(g_snap));
	atomic_store_explicit(&g_wedged, false, memory_order_release);
	pthread_mutex_unlock(&g_snap_lock);
}

void macrdna_recovery_gate_set_bar_clients(uint32_t count)
{
	atomic_store_explicit(&g_bar_clients, count, memory_order_release);
}

void macrdna_recovery_gate_bar_client_acquire(void)
{
	atomic_fetch_add_explicit(&g_bar_clients, 1u, memory_order_acq_rel);
}

void macrdna_recovery_gate_bar_client_release(void)
{
	uint_fast32_t cur = atomic_load_explicit(&g_bar_clients, memory_order_acquire);
	while (cur > 0u) {
		if (atomic_compare_exchange_weak_explicit(&g_bar_clients, &cur, cur - 1u,
		                                          memory_order_acq_rel,
		                                          memory_order_acquire))
			break;
	}
}

uint32_t macrdna_recovery_gate_bar_clients(void)
{
	return (uint32_t)atomic_load_explicit(&g_bar_clients, memory_order_acquire);
}

const char *macrdna_recovery_full_reset_gate(void)
{
	if (!atomic_load_explicit(&g_allow_full_reset, memory_order_acquire))
		return "thunderbolt full Mode 1 reset disabled by default "
		       "(MACRDNA_ALLOW_FULL_RESET!=1)";
	if (atomic_load_explicit(&g_bar_clients, memory_order_acquire) > 0u)
		return "active client holds BAR mapping";
	return NULL;
}

void macrdna_recovery_record_state(uint64_t generation, uint64_t queue_resets, uint64_t vram_lost,
                                   uint32_t flags, int32_t last_result)
{
	bool wedged = (flags & MACRDNA_RECOVERY_FLAG_WEDGED) != 0u;
	pthread_mutex_lock(&g_snap_lock);
	g_snap.generation = generation;
	g_snap.queue_resets = queue_resets;
	g_snap.vram_lost = vram_lost;
	g_snap.flags = flags;
	g_snap.last_result = last_result;
	g_snap.wedged = wedged;
	atomic_store_explicit(&g_wedged, wedged, memory_order_release);
	pthread_mutex_unlock(&g_snap_lock);
}

bool macrdna_recovery_is_wedged(void)
{
	return atomic_load_explicit(&g_wedged, memory_order_acquire);
}

void macrdna_recovery_get_snapshot(struct macrdna_recovery_snapshot *out)
{
	if (!out)
		return;
	pthread_mutex_lock(&g_snap_lock);
	*out = g_snap;
	pthread_mutex_unlock(&g_snap_lock);
}
