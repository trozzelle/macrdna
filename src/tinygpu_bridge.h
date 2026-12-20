#ifndef MACRDNA_TINYGPU_BRIDGE_H
#define MACRDNA_TINYGPU_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tinygpu_select.h"

#ifdef __cplusplus
extern "C" {
#endif

struct macrdna_bridge_config {
	size_t slab_count;      /* initial CreateDMA slabs (default 4) */
	size_t max_slab_count;  /* max slabs on dynamic growth (0 => slab_count) */
	size_t slab_size_bytes; /* size per slab, multiple of 16 KiB (default 64 MiB) */
	bool   reset_on_open;   /* issue TinyGPURPC::Reset before probe */
	unsigned int irq_poll_us; /* IH-ring poll interval in microseconds (default 200) */
	struct macrdna_device_selector selector; /* AMD PCI selector (default: auto) */
};

struct macrdna_pci_identity {
	uint16_t domain;
	uint8_t  bus;
	uint8_t  dev;
	uint8_t  func;
	uint16_t vendor_id;
	uint16_t device_id;
	uint16_t subvendor_id;
	uint16_t subdevice_id;
	uint8_t  revision_id;
};

struct macrdna_bridge_stats {
	uint16_t vendor_id;
	uint16_t device_id;
	uint8_t  revision_id;
	uint64_t bar_size[6];
	uint64_t dart_pool_bytes;
	uint64_t dart_used_bytes;
	uint64_t dart_peak_bytes;
	uint64_t dart_alloc_count;
	uint64_t dart_free_count;
	uint64_t irq_poll_ticks;
	uint64_t irq_handled_count;
	uint64_t bar0_trap_reads;
	uint64_t bar0_trap_writes;
};

int  macrdna_bridge_open(const struct macrdna_bridge_config *cfg);
int  macrdna_bridge_handle_bar0_fault(void *siginfo_ptr, void *ucontext_ptr);
int  macrdna_bridge_start_irq_poller(void);
void macrdna_bridge_stop_irq_poller(void);
void macrdna_bridge_get_stats(struct macrdna_bridge_stats *out);
void macrdna_bridge_get_bar0_traps(uint64_t *reads_out, uint64_t *writes_out);
void macrdna_bridge_get_identity(struct macrdna_pci_identity *out);
int  macrdna_bridge_va_to_slab(const void *va, uint32_t *slab_id, uint64_t *slab_off,
			      uint64_t *slab_rem);
int  macrdna_bridge_slab_fd(uint32_t slab_id, size_t *slab_size);
int  macrdna_bridge_alloc_slab(size_t size, void **cpu_addr, uint64_t *iova);
int  macrdna_bridge_free_slab(void *cpu_addr);
int  macrdna_bridge_bar_rw(uint32_t bar, uint64_t offset, uint32_t width,
			  bool is_write, uint64_t *val);
void macrdna_bridge_close(void);
void macrdna_bridge_crash_cleanup_async_safe(void);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_TINYGPU_BRIDGE_H */
