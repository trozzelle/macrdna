/*
 * macrdna: macrdna_fault_journal.c
 *
 * Pure-C11 per-client GPU VM VA & CS ring buffers and MLGX frame decoders.
 */
#include "macrdna_fault_journal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LX_FRAME_MAGIC 0x58474C4Du /* "MLGX" */
#define LX_REPLY_MAGIC 0x52474C4Du /* "MLGR" */
#define LX_FRAME_VERSION 1u
#define LX_FRAME_HDR_BYTES 64u
#define LX_REPLY_HDR_BYTES 24u
#define LX_MAX_SEGMENTS 256u
#define LX_SEG_BYTES 24u
#define LX_SEG_IN 1u
#define LX_SEG_OUT 2u

#define GEM_VA_STRUCT_BYTES 64u
#define GEM_VA_OFF_OP 8u
#define GEM_VA_OFF_VA 16u
#define GEM_VA_OFF_SIZE 32u

#define CS_IN_STRUCT_BYTES 24u
#define CS_IN_OFF_CTX_ID 0u
#define CS_IN_OFF_NCHUNKS 8u
#define CS_IN_OFF_CHUNKS 16u
#define CS_OUT_BYTES 8u

#define CS_CHUNK_BYTES 16u
#define CS_CHUNK_ID_IB 1u
#define CS_CHUNK_IB_BYTES 24u
#define CS_CHUNK_IB_OFF_IP 20u
#define CS_MAX_CHUNKS_WALK 64u

struct lx_frame_head {
	uint32_t magic;
	uint16_t version;
	uint16_t header_bytes;
	uint32_t total_bytes;
	uint32_t cmd;
	uint64_t arg;
	uint32_t nsegs;
	uint32_t flags;
};

struct lx_seg_wire {
	uint64_t va;
	uint32_t size;
	uint32_t dir;
	uint32_t data_offset;
	uint32_t reserved;
};

struct lx_reply_head {
	uint32_t magic;
	uint16_t version;
	uint16_t header_bytes;
	uint32_t total_bytes;
	uint32_t out_segments;
	int64_t result;
};

struct macrdna_fault_journal {
	pthread_mutex_t lock;
	atomic_uint pasid;
	uint64_t next_seq;
	struct macrdna_fault_event va_events[MACRDNA_FAULT_VA_RING_CAP];
	uint32_t va_head;
	uint32_t va_count;
	struct macrdna_fault_cs_event cs_events[MACRDNA_FAULT_CS_RING_CAP];
	uint32_t cs_head;
	uint32_t cs_count;
};

struct active_interval {
	uint64_t start;
	uint64_t last;
};

static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct macrdna_fault_journal *macrdna_fault_journal_create(void)
{
	struct macrdna_fault_journal *j = (struct macrdna_fault_journal *)calloc(1, sizeof(*j));
	if (!j)
		return NULL;
	if (pthread_mutex_init(&j->lock, NULL) != 0) {
		free(j);
		return NULL;
	}
	atomic_init(&j->pasid, 0u);
	return j;
}

void macrdna_fault_journal_destroy(struct macrdna_fault_journal *j)
{
	if (!j)
		return;
	pthread_mutex_destroy(&j->lock);
	free(j);
}

void macrdna_fault_journal_set_pasid(struct macrdna_fault_journal *j, uint32_t pasid)
{
	if (!j)
		return;
	atomic_store_explicit(&j->pasid, pasid, memory_order_release);
}

uint32_t macrdna_fault_journal_get_pasid(const struct macrdna_fault_journal *j)
{
	if (!j)
		return 0u;
	return atomic_load_explicit(&j->pasid, memory_order_acquire);
}

static uint64_t interval_size(struct active_interval iv)
{
	uint64_t span = iv.last - iv.start;
	return (span == UINT64_MAX) ? UINT64_MAX : (span + 1ULL);
}

static size_t build_active_intervals_locked(const struct macrdna_fault_journal *j,
                                            struct active_interval *active, size_t cap);

void macrdna_fault_journal_record_va(struct macrdna_fault_journal *j, uint64_t va, uint64_t size,
                                     bool is_map)
{
	if (!j || (is_map && size == 0ULL))
		return;
	uint64_t now = monotonic_ns();
	pthread_mutex_lock(&j->lock);
	if (!is_map && size == 0ULL && j->va_count > 0u) {
		struct active_interval active[MACRDNA_FAULT_VA_RING_CAP * 2u + 4u];
		size_t n_active = build_active_intervals_locked(j, active,
		                                                sizeof(active) / sizeof(active[0]));
		for (size_t i = 0; i < n_active; i++) {
			if (active[i].start == va) {
				size = interval_size(active[i]);
				break;
			}
		}
		if (size == 0ULL) {
			for (uint32_t k = 0; k < j->va_count; k++) {
				uint32_t idx = (j->va_head + MACRDNA_FAULT_VA_RING_CAP - 1u - k) %
				               MACRDNA_FAULT_VA_RING_CAP;
				const struct macrdna_fault_event *prev = &j->va_events[idx];
				if (prev->va == va && prev->size > 0ULL) {
					if (prev->is_map)
						size = prev->size;
					break;
				}
			}
		}
	}
	if (size == 0ULL) {
		pthread_mutex_unlock(&j->lock);
		return;
	}
	struct macrdna_fault_event *ev = &j->va_events[j->va_head];
	ev->va = va;
	ev->size = size;
	ev->is_map = is_map;
	ev->seq = ++j->next_seq;
	ev->timestamp_ns = now;
	j->va_head = (j->va_head + 1u) % MACRDNA_FAULT_VA_RING_CAP;
	if (j->va_count < MACRDNA_FAULT_VA_RING_CAP)
		j->va_count++;
	pthread_mutex_unlock(&j->lock);
}

void macrdna_fault_journal_record_cs(struct macrdna_fault_journal *j, uint32_t ctx_id,
                                     uint32_t ip_type, uint64_t seq)
{
	if (!j)
		return;
	uint64_t now = monotonic_ns();
	pthread_mutex_lock(&j->lock);
	struct macrdna_fault_cs_event *ev = &j->cs_events[j->cs_head];
	ev->ctx_id = ctx_id;
	ev->ip_type = ip_type;
	ev->seq = seq;
	ev->timestamp_ns = now;
	j->cs_head = (j->cs_head + 1u) % MACRDNA_FAULT_CS_RING_CAP;
	if (j->cs_count < MACRDNA_FAULT_CS_RING_CAP)
		j->cs_count++;
	pthread_mutex_unlock(&j->lock);
}

const char *macrdna_va_verdict_name(enum macrdna_va_verdict verdict)
{
	switch (verdict) {
	case MACRDNA_VA_MAPPED:
		return "mapped";
	case MACRDNA_VA_RECENTLY_UNMAPPED:
		return "recently_unmapped";
	case MACRDNA_VA_NEAR_MAPPING:
		return "near_mapping";
	case MACRDNA_VA_UNMAPPED:
	default:
		return "unmapped";
	}
}

static const char *hw_ip_name(uint32_t ip_type, char *buf, size_t cap)
{
	switch (ip_type) {
	case 0u:
		return "gfx";
	case 1u:
		return "compute";
	case 2u:
		return "sdma";
	case 3u:
		return "uvd";
	case 4u:
		return "vce";
	case 5u:
		return "uvd_enc";
	case 6u:
		return "vcn_dec";
	case 7u:
		return "vcn_enc";
	case 8u:
		return "vcn_jpeg";
	case 9u:
		return "vpe";
	case UINT32_MAX:
		return "?";
	default:
		snprintf(buf, cap, "%u", ip_type);
		return buf;
	}
}

static void format_range(char *buf, size_t cap, const char *label, uint64_t va, uint64_t size)
{
	if (size == 0ULL) {
		snprintf(buf, cap, "%s=none", label);
	} else if (size <= UINT64_MAX - va) {
		snprintf(buf, cap, "%s=[0x%llx,0x%llx)", label, (unsigned long long)va,
		         (unsigned long long)(va + size));
	} else {
		uint64_t last = va + (size - 1ULL);
		snprintf(buf, cap, "%s=[0x%llx,0x%llx]", label, (unsigned long long)va,
		         (unsigned long long)last);
	}
}

static bool event_covers_addr(const struct macrdna_fault_event *ev, uint64_t addr)
{
	return ev->size > 0ULL && ev->va <= addr && (addr - ev->va) < ev->size;
}

static void apply_va_event_active(struct active_interval *active, size_t *n_active_io, size_t cap,
                                  const struct macrdna_fault_event *ev)
{
	if (ev->size == 0ULL)
		return;
	uint64_t ev_s = ev->va;
	uint64_t ev_l = ((ev->size - 1ULL) > UINT64_MAX - ev->va) ? UINT64_MAX
	                                                          : (ev->va + (ev->size - 1ULL));
	size_t n_active = *n_active_io;

	for (size_t i = 0; i < n_active;) {
		uint64_t s = active[i].start;
		uint64_t l = active[i].last;
		if (l < ev_s || s > ev_l) {
			i++;
			continue;
		}
		if (s < ev_s && l > ev_l) {
			active[i].last = ev_s - 1ULL;
			if (n_active < cap)
				active[n_active++] = (struct active_interval){ev_l + 1ULL, l};
			i++;
		} else if (s < ev_s) {
			active[i].last = ev_s - 1ULL;
			i++;
		} else if (l > ev_l) {
			active[i].start = ev_l + 1ULL;
			i++;
		} else {
			active[i] = active[--n_active];
		}
	}
	if (ev->is_map && n_active < cap)
		active[n_active++] = (struct active_interval){ev_s, ev_l};
	*n_active_io = n_active;
}

static size_t build_active_intervals_locked(const struct macrdna_fault_journal *j,
                                            struct active_interval *active, size_t cap)
{
	size_t n_active = 0u;
	uint32_t oldest =
		(j->va_head + MACRDNA_FAULT_VA_RING_CAP - j->va_count) % MACRDNA_FAULT_VA_RING_CAP;
	for (uint32_t k = 0; k < j->va_count; k++) {
		uint32_t idx = (oldest + k) % MACRDNA_FAULT_VA_RING_CAP;
		apply_va_event_active(active, &n_active, cap, &j->va_events[idx]);
	}
	return n_active;
}

enum macrdna_va_verdict macrdna_fault_journal_lookup(struct macrdna_fault_journal *j, uint64_t addr,
                                                     char *summary_out, size_t summary_cap)
{
	if (!j) {
		if (summary_out && summary_cap > 0u)
			snprintf(summary_out, summary_cap,
			         "verdict=unmapped range=none recent_cs=none");
		return MACRDNA_VA_UNMAPPED;
	}

	enum macrdna_va_verdict verdict = MACRDNA_VA_UNMAPPED;
	uint64_t range_va = 0ULL;
	uint64_t range_size = 0ULL;
	uint64_t near_dist = 0ULL;
	struct macrdna_fault_cs_event recent_cs[3];
	uint32_t n_recent_cs = 0u;

	pthread_mutex_lock(&j->lock);

	/* 1. Walk newest-to-oldest to classify direct coverage. */
	bool covered = false;
	for (uint32_t k = 0; k < j->va_count; k++) {
		uint32_t idx = (j->va_head + MACRDNA_FAULT_VA_RING_CAP - 1u - k) %
		               MACRDNA_FAULT_VA_RING_CAP;
		const struct macrdna_fault_event *ev = &j->va_events[idx];
		if (!event_covers_addr(ev, addr))
			continue;
		verdict = ev->is_map ? MACRDNA_VA_MAPPED : MACRDNA_VA_RECENTLY_UNMAPPED;
		range_va = ev->va;
		range_size = ev->size;
		covered = true;
		break;
	}

	/*
	 * 2. Reconstruct active mapped intervals to report clipped sub-intervals
	 * for MAPPED (after partial unmaps) or check 64 KiB proximity when unmapped.
	 */
	if (j->va_count > 0u && (!covered || verdict == MACRDNA_VA_MAPPED)) {
		struct active_interval active[MACRDNA_FAULT_VA_RING_CAP * 2u + 4u];
		size_t n_active = build_active_intervals_locked(j, active,
		                                                sizeof(active) / sizeof(active[0]));

		if (verdict == MACRDNA_VA_MAPPED) {
			for (size_t i = 0; i < n_active; i++) {
				if (active[i].start <= addr && addr <= active[i].last) {
					range_va = active[i].start;
					range_size = interval_size(active[i]);
					break;
				}
			}
		} else {
			bool have_near = false;
			uint64_t best_dist = 0ULL;
			struct active_interval best_iv = {0ULL, 0ULL};
			for (size_t i = 0; i < n_active; i++) {
				uint64_t s = active[i].start;
				uint64_t l = active[i].last;
				uint64_t dist;
				if (addr < s) {
					dist = s - addr;
				} else if (addr > l) {
					dist = (addr - l) - 1ULL;
				} else {
					continue;
				}
				if (!have_near || dist < best_dist) {
					have_near = true;
					best_dist = dist;
					best_iv = active[i];
				}
			}

			if (have_near && best_dist <= MACRDNA_FAULT_NEAR_BYTES) {
				verdict = MACRDNA_VA_NEAR_MAPPING;
				range_va = best_iv.start;
				range_size = interval_size(best_iv);
				near_dist = best_dist;
			}
		}
	}

	/* 3. Snapshot up to 3 most recent CS entries (newest first). */
	uint32_t cs_take = j->cs_count < 3u ? j->cs_count : 3u;
	for (uint32_t k = 0; k < cs_take; k++) {
		uint32_t idx = (j->cs_head + MACRDNA_FAULT_CS_RING_CAP - 1u - k) %
		               MACRDNA_FAULT_CS_RING_CAP;
		recent_cs[n_recent_cs++] = j->cs_events[idx];
	}

	pthread_mutex_unlock(&j->lock);

	if (summary_out && summary_cap > 0u) {
		char range_buf[96];
		char dist_buf[32];
		char cs_buf[192];

		if (verdict == MACRDNA_VA_NEAR_MAPPING) {
			format_range(range_buf, sizeof(range_buf), "nearest", range_va, range_size);
			snprintf(dist_buf, sizeof(dist_buf), " dist=%llu",
			         (unsigned long long)near_dist);
		} else {
			format_range(range_buf, sizeof(range_buf), "range", range_va, range_size);
			dist_buf[0] = '\0';
		}

		if (n_recent_cs == 0u) {
			snprintf(cs_buf, sizeof(cs_buf), "none");
		} else {
			size_t pos = 0u;
			pos += (size_t)snprintf(cs_buf + pos, sizeof(cs_buf) - pos, "[");
			for (uint32_t i = 0; i < n_recent_cs && pos < sizeof(cs_buf); i++) {
				char ip_num[16];
				const char *ip =
					hw_ip_name(recent_cs[i].ip_type, ip_num, sizeof(ip_num));
				int w = snprintf(cs_buf + pos, sizeof(cs_buf) - pos,
				                 "%s(ctx=%u,ip=%s,seq=%llu)", i ? "," : "",
				                 recent_cs[i].ctx_id, ip,
				                 (unsigned long long)recent_cs[i].seq);
				if (w <= 0)
					break;
				pos += (size_t)w;
				if (pos >= sizeof(cs_buf)) {
					pos = sizeof(cs_buf) - 1u;
					break;
				}
			}
			if (pos + 1u < sizeof(cs_buf))
				snprintf(cs_buf + pos, sizeof(cs_buf) - pos, "]");
		}

		snprintf(summary_out, summary_cap, "verdict=%s %s%s recent_cs=%s",
		         macrdna_va_verdict_name(verdict), range_buf, dist_buf, cs_buf);
	}

	return verdict;
}

/* ------------------------------------------------------------------------- */
/* MLGX / MLGR pure-C11 frame decoders                                       */
/* ------------------------------------------------------------------------- */

static struct lx_seg_wire frame_segment(const uint8_t *frame, uint32_t index)
{
	struct lx_seg_wire seg;
	memcpy(&seg, frame + LX_FRAME_HDR_BYTES + (size_t)index * LX_SEG_BYTES, sizeof(seg));
	return seg;
}

static bool segment_covers(const struct lx_seg_wire *seg, uint64_t va, uint64_t size)
{
	return va >= seg->va && va - seg->va <= seg->size && size <= seg->size - (va - seg->va);
}

static bool frame_read_in(const uint8_t *frame, size_t frame_len, const struct lx_frame_head *head,
                          uint64_t va, size_t size, void *dst)
{
	for (uint32_t i = 0; i < head->nsegs; i++) {
		struct lx_seg_wire seg = frame_segment(frame, i);
		if (!(seg.dir & LX_SEG_IN) || !segment_covers(&seg, va, size))
			continue;
		size_t seg_off = (size_t)(va - seg.va);
		if (seg.data_offset > frame_len || seg_off > frame_len - seg.data_offset)
			return false;
		size_t off = (size_t)seg.data_offset + seg_off;
		if (size > frame_len - off)
			return false;
		memcpy(dst, frame + off, size);
		return true;
	}
	return false;
}

static bool validate_req_frame(uint32_t cmd, const void *req_frame, size_t req_len,
                               struct lx_frame_head *head_out)
{
	if (!req_frame || req_len < LX_FRAME_HDR_BYTES)
		return false;
	struct lx_frame_head head;
	memcpy(&head, req_frame, sizeof(head));
	if (head.magic != LX_FRAME_MAGIC || head.version != LX_FRAME_VERSION ||
	    head.header_bytes != LX_FRAME_HDR_BYTES || head.total_bytes != req_len ||
	    head.cmd != cmd || head.nsegs == 0u || head.nsegs > LX_MAX_SEGMENTS)
		return false;
	if ((size_t)LX_FRAME_HDR_BYTES + (size_t)head.nsegs * LX_SEG_BYTES > req_len)
		return false;
	*head_out = head;
	return true;
}

bool macrdna_fault_va_op_is_map(uint32_t operation, bool *is_map_out)
{
	if (!is_map_out)
		return false;
	switch (operation) {
	case MACRDNA_VA_OP_MAP:
	case MACRDNA_VA_OP_REPLACE:
		*is_map_out = true;
		return true;
	case MACRDNA_VA_OP_UNMAP:
	case MACRDNA_VA_OP_CLEAR:
		*is_map_out = false;
		return true;
	default:
		return false;
	}
}

bool macrdna_fault_decode_gem_va(uint32_t cmd, const void *req_frame, size_t req_len,
                                 struct macrdna_fault_gem_va_info *out)
{
	if (!out)
		return false;
	memset(out, 0, sizeof(*out));
	if (cmd != MACRDNA_DRM_IOCTL_AMDGPU_GEM_VA)
		return false;

	struct lx_frame_head head;
	if (!validate_req_frame(cmd, req_frame, req_len, &head))
		return false;

	uint8_t buf[GEM_VA_STRUCT_BYTES];
	if (!frame_read_in((const uint8_t *)req_frame, req_len, &head, head.arg, sizeof(buf), buf))
		return false;

	memcpy(&out->operation, buf + GEM_VA_OFF_OP, sizeof(out->operation));
	memcpy(&out->va_address, buf + GEM_VA_OFF_VA, sizeof(out->va_address));
	memcpy(&out->map_size, buf + GEM_VA_OFF_SIZE, sizeof(out->map_size));
	return true;
}

bool macrdna_fault_decode_cs(uint32_t cmd, const void *req_frame, size_t req_len,
                             struct macrdna_fault_cs_info *out)
{
	if (!out)
		return false;
	memset(out, 0, sizeof(*out));
	out->ip_type = UINT32_MAX;
	if (cmd != MACRDNA_DRM_IOCTL_AMDGPU_CS_CMD)
		return false;

	struct lx_frame_head head;
	if (!validate_req_frame(cmd, req_frame, req_len, &head))
		return false;

	const uint8_t *frame = (const uint8_t *)req_frame;
	uint8_t cs_in[CS_IN_STRUCT_BYTES];
	if (!frame_read_in(frame, req_len, &head, head.arg, sizeof(cs_in), cs_in))
		return false;

	uint32_t num_chunks = 0u;
	uint64_t chunks_va = 0ULL;
	memcpy(&out->ctx_id, cs_in + CS_IN_OFF_CTX_ID, sizeof(out->ctx_id));
	memcpy(&num_chunks, cs_in + CS_IN_OFF_NCHUNKS, sizeof(num_chunks));
	memcpy(&chunks_va, cs_in + CS_IN_OFF_CHUNKS, sizeof(chunks_va));

	/* Best-effort extraction of first IB chunk's ip_type. */
	if (num_chunks > 0u && num_chunks <= CS_MAX_CHUNKS_WALK && chunks_va != 0ULL) {
		for (uint32_t i = 0u; i < num_chunks; i++) {
			uint64_t elem_off = (uint64_t)i * sizeof(uint64_t);
			if (elem_off > UINT64_MAX - chunks_va)
				break;
			uint64_t chunk_va = 0ULL;
			if (!frame_read_in(frame, req_len, &head, chunks_va + elem_off,
			                   sizeof(chunk_va), &chunk_va))
				break;
			uint8_t chunk_buf[CS_CHUNK_BYTES];
			if (!frame_read_in(frame, req_len, &head, chunk_va, sizeof(chunk_buf),
			                   chunk_buf))
				break;
			uint32_t chunk_id = 0u;
			uint32_t length_dw = 0u;
			uint64_t chunk_data = 0ULL;
			memcpy(&chunk_id, chunk_buf, sizeof(chunk_id));
			memcpy(&length_dw, chunk_buf + 4, sizeof(length_dw));
			memcpy(&chunk_data, chunk_buf + 8, sizeof(chunk_data));
			if (chunk_id == CS_CHUNK_ID_IB && length_dw >= 6u) {
				uint8_t ib_buf[CS_CHUNK_IB_BYTES];
				if (frame_read_in(frame, req_len, &head, chunk_data, sizeof(ib_buf),
				                  ib_buf)) {
					memcpy(&out->ip_type, ib_buf + CS_CHUNK_IB_OFF_IP,
					       sizeof(out->ip_type));
				}
				break;
			}
		}
	}

	/* Locate OUT segment offset for drm_amdgpu_cs_out.handle in the reply frame. */
	uint64_t out_offset = LX_REPLY_HDR_BYTES;
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct lx_seg_wire seg = frame_segment(frame, i);
		if (!(seg.dir & LX_SEG_OUT))
			continue;
		if (segment_covers(&seg, head.arg, CS_OUT_BYTES)) {
			uint64_t reply_offset = out_offset + (head.arg - seg.va);
			if (reply_offset <= UINT32_MAX) {
				out->reply_offset = (uint32_t)reply_offset;
				out->has_reply_offset = true;
			}
			break;
		}
		out_offset += seg.size;
	}

	return true;
}

uint64_t macrdna_fault_decode_cs_reply_seq(const struct macrdna_fault_cs_info *cs_info,
                                           const void *reply_frame, size_t reply_len)
{
	if (!cs_info || !cs_info->has_reply_offset || !reply_frame ||
	    reply_len < LX_REPLY_HDR_BYTES)
		return 0ULL;
	struct lx_reply_head rh;
	memcpy(&rh, reply_frame, sizeof(rh));
	if (rh.magic != LX_REPLY_MAGIC || rh.version != LX_FRAME_VERSION ||
	    rh.header_bytes != LX_REPLY_HDR_BYTES || rh.total_bytes < LX_REPLY_HDR_BYTES ||
	    rh.total_bytes > reply_len)
		return 0ULL;
	if (cs_info->reply_offset > rh.total_bytes ||
	    CS_OUT_BYTES > rh.total_bytes - cs_info->reply_offset)
		return 0ULL;
	uint64_t seq = 0ULL;
	memcpy(&seq, (const uint8_t *)reply_frame + cs_info->reply_offset, sizeof(seq));
	return seq;
}
