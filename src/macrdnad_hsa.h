/*
 * macrdna Stage 1b.3: macrdnad_hsa.h
 *
 * Path 2 (MACRDNA_OP_HSA_*) per-connection session, queue, BO, SDMA, and
 * signal event handler interface for macrdnad.
 */
#ifndef MACRDNAD_HSA_H
#define MACRDNAD_HSA_H

#include "macrdna_wire.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct macrdna_peer;
struct macrdna_slab_ops;
struct macrdna_hsa_client;

void macrdnad_hsa_handle(struct macrdna_peer *peer,
			const struct macrdna_slab_ops *slab_ops,
			struct macrdna_hsa_client **slot,
			int peer_pid, const char *peer_comm,
			const struct macrdna_msg_hdr *hdr,
			const uint8_t *payload);
void macrdnad_hsa_destroy(struct macrdna_hsa_client *client);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNAD_HSA_H */
