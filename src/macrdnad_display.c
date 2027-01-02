/*
 * macrdna: macrdnad_display.c
 *
 * Daemon-side display control and async LX_SCANOUT dispatcher.
 */
#include "macrdnad_display.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* DRM connector_status_unknown: the connector has not been detected yet. */
#define CONNECTOR_STATUS_UNKNOWN 3u

/* Refresh rates match within this many mHz, as the driver's own mode lookup does. */
#define MODE_REFRESH_TOLERANCE_MHZ 50u

/*
 * LX_SCANOUT jobs (queued plus running) one client may have outstanding.
 * Bounded to 16 frames so a client that outruns the scanout worker receives
 * -EAGAIN instead of building unbounded flip-queue latency.
 */
#define SCANOUT_MAX_PENDING_PER_CLIENT 16u

struct scanout_job {
	struct macrdnad_display *disp;
	struct macrdna_peer *peer;
	void *lx_client;
	uint32_t req_id;
	struct macrdna_lx_scanout_req req;
	struct scanout_job *next;
};

#define MACRDNA_DISPLAY_MAX_SURFACES 32u
#define MACRDNA_DISPLAY_PAGE_SIZE 16384ULL

/*
 * Memory the display surfaces' backing may hold. The driver frees a surface's backing when the
 * GPU is done with it: possibly on another thread and after macrdnad_display_destroy(). The
 * budget is therefore reference counted on the heap, and a surface's charge only comes back
 * once its backing is freed.
 */
struct display_budget {
	pthread_mutex_t lock; /* leaf lock: nothing is called with it held */
	uint32_t refs;        /* the display's, plus one per outstanding charge */
	uint64_t limit_bytes;
	uint64_t used_bytes;
};

/* One surface's claim on the budget, returned when its backing memory is freed. */
struct display_charge {
	struct display_budget *budget;
	uint64_t bytes;
};

enum surface_slot_state {
	SLOT_FREE = 0,
	SLOT_ALLOCATING, /* reserved: the hardware allocation runs without surface_lock */
	SLOT_READY,      /* published: PRESENT and FREE find it */
	SLOT_RELEASING,  /* detached: waits for the presents still using it */
};

struct display_surface_rec {
	enum surface_slot_state state;
	uint32_t surface_id;
	const void *owner_tag;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t inflight; /* PRESENTs running on hw_surface without surface_lock */
	void *cpu_addr;
	void *hw_surface;
};

struct macrdnad_display {
	const struct macrdnad_display_ops *ops;
	void *hw_ctx;
	bool enabled;

	/* Serializes DISPLAY_CTRL ops and stop(): the driver's mode sets can sleep for seconds. */
	pthread_mutex_t ctrl_lock;

	/* Async scanout worker pool (single ordered queue preserving per-client present order) */
	pthread_mutex_t queue_lock;
	pthread_cond_t queue_cv;
	pthread_cond_t drain_cv;
	struct scanout_job *queue_head;
	struct scanout_job *queue_tail;
	void *running_lx;

	/*
	 * Slab-backed display staging surfaces. surface_lock guards surfaces[] and
	 * next_surface_id and is never held across a hardware call, so PRESENT, FREE and ALLOC
	 * queue behind neither a control op nor each other's hardware work.
	 * Lock order: surface_lock, then budget->lock.
	 */
	pthread_mutex_t surface_lock;
	pthread_cond_t surface_cv; /* inflight of a RELEASING slot reached 0 */
	struct display_budget *budget;
	uint32_t next_surface_id;
	struct display_surface_rec surfaces[MACRDNA_DISPLAY_MAX_SURFACES];
	bool stopping;
	bool worker_started;
	pthread_t worker_thread;
};

static bool is_auto_connector(const char *name)
{
	return !name || name[0] == '\0' || strcmp(name, "auto") == 0;
}

static void copy_cstr_bounded(char *dst, size_t dst_cap, const char *src, size_t src_cap)
{
	if (!dst || dst_cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strnlen(src, src_cap);
	if (n >= dst_cap)
		n = dst_cap - 1u;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/*
 * Resolve an empty or "auto" connector name to the first connected connector
 * reported by probe(). When a concrete connector is specified, return it as-is.
 */
static int resolve_connector_locked(struct macrdnad_display *disp, const char *requested,
                                    char out_name[MACRDNA_SCANOUT_NAME_BYTES])
{
	if (!is_auto_connector(requested)) {
		copy_cstr_bounded(out_name, MACRDNA_SCANOUT_NAME_BYTES, requested,
		                  MACRDNA_SCANOUT_NAME_BYTES);
		return 0;
	}
	if (!disp->ops || !disp->ops->probe)
		return -MACRDNA_LX_ENODEV;

	struct macrdna_display_report_wire rep;
	memset(&rep, 0, sizeof(rep));
	int r = disp->ops->probe(disp->hw_ctx, &rep);
	if (r != 0)
		return r;

	uint32_t count = rep.connectors;
	if (count > MACRDNA_DISPLAY_CONNECTORS_MAX)
		count = MACRDNA_DISPLAY_CONNECTORS_MAX;
	for (uint32_t i = 0; i < count; i++) {
		/* DRM connector_status_connected == 1 */
		if (rep.connector[i].status == 1u && rep.connector[i].name[0] != '\0') {
			copy_cstr_bounded(out_name, MACRDNA_SCANOUT_NAME_BYTES,
			                  rep.connector[i].name, MACRDNA_SCANOUT_NAME_BYTES);
			return 0;
		}
	}
	return -MACRDNA_LX_ENOENT;
}

static uint32_t abs_diff_u32(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}

/* Re-detect the connectors when the hardware can; the report itself is not needed. */
static int probe_locked(struct macrdnad_display *disp)
{
	if (!disp->ops->probe)
		return 0;

	struct macrdna_display_report_wire rep;
	memset(&rep, 0, sizeof(rep));
	return disp->ops->probe(disp->hw_ctx, &rep);
}

/*
 * A connector named explicitly may not have been probed since the display
 * driver started: its cached state then reads "unknown" with no modes.
 * Auto-resolved connectors were probed during resolution.
 */
static bool needs_probe(const struct macrdnad_display *disp, const char *requested, uint32_t status)
{
	return status == CONNECTOR_STATUS_UNKNOWN && !is_auto_connector(requested) &&
	       disp->ops->probe != NULL;
}

static int query_modes_locked(struct macrdnad_display *disp, const char *requested,
                              const char *conn_name, struct macrdna_display_modes_wire *out)
{
	if (!disp->ops->modes)
		return -MACRDNA_LX_EOPNOTSUPP;

	int r = disp->ops->modes(disp->hw_ctx, conn_name, out);
	if (r == 0 && needs_probe(disp, requested, out->status)) {
		r = probe_locked(disp);
		if (r == 0) {
			memset(out, 0, sizeof(*out));
			r = disp->ops->modes(disp->hw_ctx, conn_name, out);
		}
	}
	return r;
}

static int query_monitor_locked(struct macrdnad_display *disp, const char *requested,
                                const char *conn_name, struct macrdna_display_monitor_wire *out)
{
	if (!disp->ops->monitor)
		return -MACRDNA_LX_EOPNOTSUPP;

	int r = disp->ops->monitor(disp->hw_ctx, conn_name, out);
	if (r == 0 && needs_probe(disp, requested, out->status)) {
		r = probe_locked(disp);
		if (r == 0) {
			memset(out, 0, sizeof(*out));
			r = disp->ops->monitor(disp->hw_ctx, conn_name, out);
		}
	}
	return r;
}

/*
 * Choose the mode OUTPUT_ON will light for a request whose size or refresh the
 * caller left at 0. A zero field matches anything; a non-zero refresh must
 * match within MODE_REFRESH_TOLERANCE_MHZ. Interlaced modes are never chosen,
 * since the output path lights progressive modes only. Among the matches the
 * connector's preferred mode wins, else the first one listed.
 *
 * Returns -MACRDNA_LX_EINVAL when the request names a size or refresh that no
 * progressive mode satisfies, and -MACRDNA_LX_ENOENT when there is nothing to
 * choose from: the connector lists no modes, or the request leaves everything
 * to the daemon and none of the modes is progressive.
 */
static int pick_output_mode(const struct macrdna_display_modes_wire *m, uint32_t w, uint32_t h,
                            uint32_t hz, uint32_t *pick_out)
{
	uint32_t cnt = m->count;
	if (cnt > MACRDNA_DISPLAY_MODES_MAX)
		cnt = MACRDNA_DISPLAY_MODES_MAX;

	uint32_t first = UINT32_MAX;
	uint32_t preferred = UINT32_MAX;
	for (uint32_t i = 0; i < cnt && preferred == UINT32_MAX; i++) {
		const struct macrdna_display_mode_wire *mode = &m->mode[i];

		if (mode->flags & MACRDNA_DISPLAY_MODE_INTERLACE)
			continue;
		if (w != 0u && (mode->width != w || mode->height != h))
			continue;
		if (hz != 0u && abs_diff_u32(mode->refresh_mhz, hz) > MODE_REFRESH_TOLERANCE_MHZ)
			continue;
		if (first == UINT32_MAX)
			first = i;
		if (mode->flags & MACRDNA_DISPLAY_MODE_PREFERRED)
			preferred = i;
	}
	if (first == UINT32_MAX)
		return (cnt != 0u && (w != 0u || hz != 0u)) ? -MACRDNA_LX_EINVAL
		                                            : -MACRDNA_LX_ENOENT;
	*pick_out = preferred != UINT32_MAX ? preferred : first;
	return 0;
}

/* Fill the zero fields of an OUTPUT_ON mode from the connector's modes. */
static int resolve_output_mode_locked(struct macrdnad_display *disp, const char *requested,
                                      const char *conn_name, uint32_t *w, uint32_t *h, uint32_t *hz)
{
	if (!disp->ops->modes)
		return -MACRDNA_LX_EOPNOTSUPP;

	/*
	 * An explicitly named connector may have stale or no cached modes, so
	 * detect it first. Auto resolution has just done that.
	 */
	if (!is_auto_connector(requested)) {
		int pr = probe_locked(disp);
		if (pr != 0)
			return pr;
	}

	struct macrdna_display_modes_wire m;
	memset(&m, 0, sizeof(m));
	int r = disp->ops->modes(disp->hw_ctx, conn_name, &m);
	if (r != 0)
		return r;

	uint32_t pick = 0u;
	r = pick_output_mode(&m, *w, *h, *hz, &pick);
	if (r != 0)
		return r;
	if (*w == 0u)
		*w = m.mode[pick].width;
	if (*h == 0u)
		*h = m.mode[pick].height;
	if (*hz == 0u)
		*hz = m.mode[pick].refresh_mhz;
	return 0;
}

/* Jobs queued for lx_client plus the one the worker is running for it. */
static uint32_t pending_for_client_locked(const struct macrdnad_display *disp, void *lx_client)
{
	uint32_t n = disp->running_lx == lx_client ? 1u : 0u;

	for (const struct scanout_job *j = disp->queue_head; j != NULL; j = j->next) {
		if (j->lx_client == lx_client)
			n++;
	}
	return n;
}

static void *scanout_worker_main(void *arg)
{
	struct macrdnad_display *disp = (struct macrdnad_display *)arg;

	for (;;) {
		pthread_mutex_lock(&disp->queue_lock);
		while (!disp->stopping && disp->queue_head == NULL)
			pthread_cond_wait(&disp->queue_cv, &disp->queue_lock);

		/*
		 * Shutdown ends the worker once the job it is running completes;
		 * jobs still queued are discarded by macrdnad_display_destroy().
		 */
		if (disp->stopping) {
			pthread_mutex_unlock(&disp->queue_lock);
			break;
		}

		struct scanout_job *job = disp->queue_head;
		disp->queue_head = job->next;
		if (disp->queue_head == NULL)
			disp->queue_tail = NULL;
		disp->running_lx = job->lx_client;
		pthread_mutex_unlock(&disp->queue_lock);

		struct macrdna_lx_scanout_resp resp;
		memset(&resp, 0, sizeof(resp));
		int r = -MACRDNA_LX_ENODEV;
		if (disp->ops && disp->ops->scanout) {
			r = disp->ops->scanout(disp->hw_ctx, job->lx_client, &job->req,
			                       &resp.state);
		}
		resp.driver_result = (int64_t)r;
		(void)macrdna_peer_reply_simple(job->peer, MACRDNA_OP_LX_SCANOUT, job->req_id, 0,
		                                &resp, (uint32_t)sizeof(resp));
		free(job);

		pthread_mutex_lock(&disp->queue_lock);
		disp->running_lx = NULL;
		pthread_cond_broadcast(&disp->drain_cv);
		pthread_mutex_unlock(&disp->queue_lock);
	}
	return NULL;
}

/* ---- Display surfaces -------------------------------------------------- */

static struct display_budget *budget_create(uint64_t limit_bytes)
{
	struct display_budget *b = (struct display_budget *)calloc(1, sizeof(*b));

	if (!b)
		return NULL;
	pthread_mutex_init(&b->lock, NULL);
	b->refs = 1u;
	b->limit_bytes = limit_bytes;
	return b;
}

/* Drop one reference; the last one frees the budget. */
static void budget_unref(struct display_budget *b)
{
	pthread_mutex_lock(&b->lock);
	uint32_t refs = --b->refs;
	pthread_mutex_unlock(&b->lock);
	if (refs == 0u) {
		pthread_mutex_destroy(&b->lock);
		free(b);
	}
}

/* Charge bytes against the budget: -ENOSPC when they do not fit, -ENOMEM without memory. */
static int charge_create(struct display_budget *b, uint64_t bytes, struct display_charge **out)
{
	struct display_charge *c = (struct display_charge *)calloc(1, sizeof(*c));

	if (!c)
		return -MACRDNA_LX_ENOMEM;

	pthread_mutex_lock(&b->lock);
	if (bytes > b->limit_bytes || b->used_bytes > b->limit_bytes - bytes) {
		pthread_mutex_unlock(&b->lock);
		free(c);
		return -MACRDNA_LX_ENOSPC;
	}
	b->used_bytes += bytes;
	b->refs++;
	pthread_mutex_unlock(&b->lock);

	c->budget = b;
	c->bytes = bytes;
	*out = c;
	return 0;
}

/*
 * Return a charge: its bytes become available again and the budget reference it held drops.
 * This is the backing_released callback of surface_alloc; the display also calls it itself
 * when the hardware allocation fails.
 */
static void charge_release(void *ctx)
{
	struct display_charge *c = (struct display_charge *)ctx;
	struct display_budget *b = c->budget;

	pthread_mutex_lock(&b->lock);
	b->used_bytes -= c->bytes;
	pthread_mutex_unlock(&b->lock);
	free(c);
	budget_unref(b);
}

static bool surface_id_in_use_locked(const struct macrdnad_display *disp, uint32_t sid)
{
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_SURFACES; i++) {
		if (disp->surfaces[i].state != SLOT_FREE && disp->surfaces[i].surface_id == sid)
			return true;
	}
	return false;
}

/*
 * The id for the next surface: the first from next_surface_id on that no live surface carries.
 * Ids are 32 bits and wrap, and 0 is never an id. The slot being reserved is free, so fewer
 * than MACRDNA_DISPLAY_MAX_SURFACES ids are taken and one turns up within
 * MACRDNA_DISPLAY_MAX_SURFACES + 1 candidates; 0 comes back only if none does.
 */
static uint32_t pick_surface_id_locked(const struct macrdnad_display *disp)
{
	uint32_t sid = disp->next_surface_id;

	for (uint32_t tries = 0; tries <= MACRDNA_DISPLAY_MAX_SURFACES; tries++, sid++) {
		if (sid != 0u && !surface_id_in_use_locked(disp, sid))
			return sid;
	}
	return 0u;
}

/*
 * Reserve what a new surface needs: a free slot, an unused id and budget for its backing. The
 * slot stays unpublished until the hardware surface exists.
 */
static int reserve_surface_locked(struct macrdnad_display *disp, uint64_t bytes,
                                  struct display_surface_rec **rec_out,
                                  struct display_charge **charge_out)
{
	struct display_surface_rec *rec = NULL;

	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_SURFACES; i++) {
		if (disp->surfaces[i].state == SLOT_FREE) {
			rec = &disp->surfaces[i];
			break;
		}
	}
	uint32_t sid = rec ? pick_surface_id_locked(disp) : 0u;
	if (sid == 0u)
		return -MACRDNA_LX_ENOSPC;

	int r = charge_create(disp->budget, bytes, charge_out);
	if (r != 0)
		return r;

	disp->next_surface_id = sid + 1u;
	rec->state = SLOT_ALLOCATING;
	rec->surface_id = sid;
	*rec_out = rec;
	return 0;
}

/* Give back a reserved slot whose surface never got published. */
static void unreserve_surface(struct macrdnad_display *disp, struct display_surface_rec *rec)
{
	pthread_mutex_lock(&disp->surface_lock);
	memset(rec, 0, sizeof(*rec));
	pthread_mutex_unlock(&disp->surface_lock);
}

/* The published surface with this id owned by owner_tag, or NULL. */
static struct display_surface_rec *find_surface_locked(struct macrdnad_display *disp,
                                                       uint32_t surface_id, const void *owner_tag)
{
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_SURFACES; i++) {
		struct display_surface_rec *rec = &disp->surfaces[i];

		if (rec->state == SLOT_READY && rec->surface_id == surface_id &&
		    rec->owner_tag == owner_tag)
			return rec;
	}
	return NULL;
}

/*
 * Take a published surface out of the table. A PRESENT that already found it may still be
 * running on it without surface_lock: wait for those, then hand the hardware surface back for
 * surface_put(). Called with surface_lock held, which is dropped while waiting.
 */
static void *surface_detach_locked(struct macrdnad_display *disp, struct display_surface_rec *rec)
{
	rec->state = SLOT_RELEASING;
	while (rec->inflight > 0u)
		pthread_cond_wait(&disp->surface_cv, &disp->surface_lock);

	void *hw_surface = rec->hw_surface;

	memset(rec, 0, sizeof(*rec));
	return hw_surface;
}

/*
 * Drop the display's reference to a detached surface. Called without surface_lock: the driver
 * can take long, and can report the backing freed before it returns.
 */
static void surface_put(struct macrdnad_display *disp, void *hw_surface)
{
	if (hw_surface && disp->ops && disp->ops->surface_release)
		disp->ops->surface_release(disp->hw_ctx, hw_surface);
}

/* Release the published surfaces of owner_tag, or all of them when owner_tag is NULL. */
static void release_surfaces(struct macrdnad_display *disp, const void *owner_tag)
{
	pthread_mutex_lock(&disp->surface_lock);
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_SURFACES; i++) {
		struct display_surface_rec *rec = &disp->surfaces[i];

		if (rec->state != SLOT_READY || (owner_tag && rec->owner_tag != owner_tag))
			continue;
		void *hw_surface = surface_detach_locked(disp, rec);

		pthread_mutex_unlock(&disp->surface_lock);
		surface_put(disp, hw_surface);
		pthread_mutex_lock(&disp->surface_lock);
	}
	pthread_mutex_unlock(&disp->surface_lock);
}

/* Every rectangle and move lies inside the surface. */
static bool present_fits(const struct display_surface_rec *rec,
                         const struct macrdna_display_rect_wire *rects, uint32_t rect_count,
                         const struct macrdna_display_move_wire *moves, uint32_t move_count)
{
	for (uint32_t i = 0; i < rect_count; i++) {
		if (rects[i].width == 0u || rects[i].height == 0u ||
		    (uint64_t)rects[i].x + rects[i].width > rec->width ||
		    (uint64_t)rects[i].y + rects[i].height > rec->height)
			return false;
	}
	for (uint32_t i = 0; i < move_count; i++) {
		if (moves[i].width == 0u || moves[i].height == 0u ||
		    (uint64_t)moves[i].x + moves[i].width > rec->width ||
		    (uint64_t)moves[i].y + moves[i].height > rec->height ||
		    (uint64_t)moves[i].src_y + moves[i].height > rec->height)
			return false;
	}
	return true;
}

struct macrdnad_display *macrdnad_display_create(const struct macrdnad_display_ops *ops,
                                                 void *hw_ctx, bool enabled)
{
	struct macrdnad_display *disp = (struct macrdnad_display *)calloc(1, sizeof(*disp));
	if (!disp)
		return NULL;
	disp->budget = budget_create(MACRDNA_DISPLAY_DEFAULT_SURFACE_BUDGET_BYTES);
	if (!disp->budget) {
		free(disp);
		return NULL;
	}
	disp->ops = ops;
	disp->hw_ctx = hw_ctx;
	disp->enabled = enabled && (ops != NULL);
	disp->next_surface_id = 1u;

	pthread_mutex_init(&disp->ctrl_lock, NULL);
	pthread_mutex_init(&disp->surface_lock, NULL);
	pthread_cond_init(&disp->surface_cv, NULL);
	pthread_mutex_init(&disp->queue_lock, NULL);
	pthread_cond_init(&disp->queue_cv, NULL);
	pthread_cond_init(&disp->drain_cv, NULL);

	if (disp->enabled) {
		if (pthread_create(&disp->worker_thread, NULL, scanout_worker_main, disp) != 0) {
			pthread_cond_destroy(&disp->drain_cv);
			pthread_cond_destroy(&disp->queue_cv);
			pthread_mutex_destroy(&disp->queue_lock);
			pthread_cond_destroy(&disp->surface_cv);
			pthread_mutex_destroy(&disp->surface_lock);
			pthread_mutex_destroy(&disp->ctrl_lock);
			budget_unref(disp->budget);
			free(disp);
			return NULL;
		}
		disp->worker_started = true;
	}
	return disp;
}

void macrdnad_display_destroy(struct macrdnad_display *disp)
{
	if (!disp)
		return;

	if (disp->worker_started) {
		pthread_mutex_lock(&disp->queue_lock);
		disp->stopping = true;
		pthread_cond_broadcast(&disp->queue_cv);
		pthread_mutex_unlock(&disp->queue_lock);
		pthread_join(disp->worker_thread, NULL);
		disp->worker_started = false;

		/* The worker stops without dequeuing, so unstarted jobs are still linked here. */
		while (disp->queue_head != NULL) {
			struct scanout_job *job = disp->queue_head;

			disp->queue_head = job->next;
			free(job);
		}
		disp->queue_tail = NULL;
	}

	/*
	 * Stop the display output before releasing the surfaces: its worker holds the surfaces it
	 * is scanning out, so they are only freed once it lets go.
	 */
	pthread_mutex_lock(&disp->ctrl_lock);
	if (disp->enabled && disp->ops && disp->ops->stop)
		disp->ops->stop(disp->hw_ctx);
	pthread_mutex_unlock(&disp->ctrl_lock);

	release_surfaces(disp, NULL);

	/* Backing memory the driver still holds keeps the budget alive until it is freed. */
	budget_unref(disp->budget);

	pthread_cond_destroy(&disp->drain_cv);
	pthread_cond_destroy(&disp->queue_cv);
	pthread_mutex_destroy(&disp->queue_lock);
	pthread_cond_destroy(&disp->surface_cv);
	pthread_mutex_destroy(&disp->surface_lock);
	pthread_mutex_destroy(&disp->ctrl_lock);
	free(disp);
}

bool macrdnad_display_is_enabled(const struct macrdnad_display *disp)
{
	return disp != NULL && disp->enabled;
}

void macrdnad_display_set_surface_budget(struct macrdnad_display *disp, uint64_t budget_bytes)
{
	if (!disp)
		return;
	pthread_mutex_lock(&disp->budget->lock);
	disp->budget->limit_bytes = budget_bytes;
	pthread_mutex_unlock(&disp->budget->lock);
}

void macrdnad_display_cleanup_owner(struct macrdnad_display *disp, const void *owner_tag)
{
	if (!disp || !owner_tag)
		return;
	release_surfaces(disp, owner_tag);
}

void macrdnad_display_attach_client(struct macrdnad_display *disp, void *lx_client)
{
	if (!disp || !disp->enabled || !lx_client || !disp->ops || !disp->ops->attach_client)
		return;
	disp->ops->attach_client(disp->hw_ctx, lx_client);
}

void macrdnad_display_drain_client(struct macrdnad_display *disp, void *lx_client)
{
	if (!disp || !disp->worker_started || !lx_client)
		return;
	pthread_mutex_lock(&disp->queue_lock);

	/*
	 * The client is gone: nobody can read the replies of jobs the worker has
	 * not started, and running them would only present stale frames. Drop them.
	 */
	struct scanout_job **link = &disp->queue_head;
	struct scanout_job *last = NULL;
	while (*link != NULL) {
		struct scanout_job *job = *link;

		if (job->lx_client == lx_client) {
			*link = job->next;
			free(job);
		} else {
			last = job;
			link = &job->next;
		}
	}
	disp->queue_tail = last;

	/* Only the job the worker is already running still uses the client. */
	while (disp->running_lx == lx_client)
		pthread_cond_wait(&disp->drain_cv, &disp->queue_lock);
	pthread_mutex_unlock(&disp->queue_lock);
}

void macrdnad_display_handle_ctrl(struct macrdnad_display *disp, struct macrdna_peer *peer,
                                  uint32_t req_id, const void *payload, uint32_t payload_len)
{
	if (!disp || !disp->enabled || !disp->ops) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_CTRL, req_id,
		                                -MACRDNA_LX_ENODEV, NULL, 0);
		return;
	}
	if (!payload || payload_len != sizeof(struct macrdna_display_ctrl_req)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_CTRL, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}

	struct macrdna_display_ctrl_req req;
	memcpy(&req, payload, sizeof(req));
	req.connector[MACRDNA_SCANOUT_NAME_BYTES - 1u] = '\0';

	struct macrdna_display_ctrl_resp resp;
	memset(&resp, 0, sizeof(resp));
	resp.subop = req.subop;

	int r = -MACRDNA_LX_EINVAL;
	pthread_mutex_lock(&disp->ctrl_lock);

	switch (req.subop) {
	case MACRDNA_DISP_STATUS:
		r = disp->ops->status ? disp->ops->status(disp->hw_ctx, &resp.u.report)
		                      : -MACRDNA_LX_EOPNOTSUPP;
		break;

	case MACRDNA_DISP_PROBE:
		r = disp->ops->probe ? disp->ops->probe(disp->hw_ctx, &resp.u.report)
		                     : -MACRDNA_LX_EOPNOTSUPP;
		break;

	case MACRDNA_DISP_MODES: {
		char conn_name[MACRDNA_SCANOUT_NAME_BYTES];
		r = resolve_connector_locked(disp, req.connector, conn_name);
		if (r == 0)
			r = query_modes_locked(disp, req.connector, conn_name, &resp.u.modes);
		break;
	}

	case MACRDNA_DISP_MONITOR: {
		char conn_name[MACRDNA_SCANOUT_NAME_BYTES];
		r = resolve_connector_locked(disp, req.connector, conn_name);
		if (r == 0)
			r = query_monitor_locked(disp, req.connector, conn_name, &resp.u.monitor);
		break;
	}

	case MACRDNA_DISP_OUTPUT_ON: {
		char conn_name[MACRDNA_SCANOUT_NAME_BYTES];
		uint32_t w = req.width;
		uint32_t h = req.height;
		uint32_t hz = req.refresh_mhz;

		/* A size is given as both dimensions or not at all. */
		if ((w == 0u) != (h == 0u)) {
			r = -MACRDNA_LX_EINVAL;
			break;
		}
		r = resolve_connector_locked(disp, req.connector, conn_name);
		if (r == 0 && (w == 0u || h == 0u || hz == 0u))
			r = resolve_output_mode_locked(disp, req.connector, conn_name, &w, &h, &hz);
		if (r == 0) {
			r = disp->ops->output_on ? disp->ops->output_on(disp->hw_ctx, conn_name, w,
			                                                h, hz, &resp.u.report)
			                         : -MACRDNA_LX_EOPNOTSUPP;
		}
		break;
	}

	case MACRDNA_DISP_OUTPUT_OFF:
		r = disp->ops->output_off ? disp->ops->output_off(disp->hw_ctx, &resp.u.report)
		                          : -MACRDNA_LX_EOPNOTSUPP;
		break;

	case MACRDNA_DISP_SHOW_PATTERN: {
		if (req.pattern > 2u) {
			r = -MACRDNA_LX_EINVAL;
			break;
		}
		const char *conn_arg = is_auto_connector(req.connector) ? NULL : req.connector;
		r = disp->ops->show_pattern ? disp->ops->show_pattern(disp->hw_ctx, conn_arg,
		                                                      req.pattern, &resp.u.report)
		                            : -MACRDNA_LX_EOPNOTSUPP;
		break;
	}

	case MACRDNA_DISP_STATS:
		r = disp->ops->stats ? disp->ops->stats(disp->hw_ctx, &resp.u.stats)
		                     : -MACRDNA_LX_EOPNOTSUPP;
		break;

	default:
		r = -MACRDNA_LX_EINVAL;
		break;
	}

	pthread_mutex_unlock(&disp->ctrl_lock);

	(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_CTRL, req_id, r,
	                                r == 0 ? &resp : NULL,
	                                r == 0 ? (uint32_t)sizeof(resp) : 0u);
}

void macrdnad_display_handle_scanout(struct macrdnad_display *disp, struct macrdna_peer *peer,
                                     void *lx_client, uint32_t req_id, const void *payload,
                                     uint32_t payload_len)
{
	if (!disp || !disp->enabled || !disp->worker_started) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_ENODEV, NULL, 0);
		return;
	}
	if (!lx_client || !payload || payload_len != sizeof(struct macrdna_lx_scanout_req)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	const struct macrdna_lx_scanout_req *wire_req =
		(const struct macrdna_lx_scanout_req *)payload;
	if (!memchr(wire_req->connector, 0, sizeof(wire_req->connector))) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}

	struct scanout_job *job = (struct scanout_job *)calloc(1, sizeof(*job));
	if (!job) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_ENOMEM, NULL, 0);
		return;
	}
	job->disp = disp;
	job->peer = peer;
	job->lx_client = lx_client;
	job->req_id = req_id;
	memcpy(&job->req, payload, sizeof(job->req));

	pthread_mutex_lock(&disp->queue_lock);
	if (disp->stopping) {
		pthread_mutex_unlock(&disp->queue_lock);
		free(job);
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_ESHUTDOWN, NULL, 0);

		return;
	}
	if (pending_for_client_locked(disp, lx_client) >= SCANOUT_MAX_PENDING_PER_CLIENT) {
		pthread_mutex_unlock(&disp->queue_lock);
		free(job);
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
		                                -MACRDNA_LX_EAGAIN, NULL, 0);
		return;
	}
	if (disp->queue_tail)
		disp->queue_tail->next = job;
	else
		disp->queue_head = job;
	disp->queue_tail = job;
	pthread_cond_signal(&disp->queue_cv);
	pthread_mutex_unlock(&disp->queue_lock);
}

void macrdnad_display_handle_surface_alloc(struct macrdnad_display *disp,
                                           const struct macrdna_slab_ops *slab_ops,
                                           struct macrdna_peer *peer, const void *owner_tag,
                                           uint32_t req_id, const void *payload,
                                           uint32_t payload_len)
{
	if (!disp || !disp->enabled || !disp->ops || !disp->ops->surface_alloc) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                -MACRDNA_LX_ENODEV, NULL, 0);
		return;
	}
	if (!slab_ops || !owner_tag || !payload ||
	    payload_len != sizeof(struct macrdna_display_surface_alloc_req)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}

	struct macrdna_display_surface_alloc_req req;
	memcpy(&req, payload, sizeof(req));
	if (req.width == 0u || req.height == 0u || req.width > 16384u || req.height > 16384u) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}

	uint64_t min_stride = (uint64_t)req.width * 4ULL;
	uint64_t stride64 = req.stride ? (uint64_t)req.stride : ((min_stride + 255ULL) & ~255ULL);
	if (stride64 < min_stride || (stride64 & 3ULL) != 0ULL || stride64 > UINT32_MAX) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	uint32_t stride = (uint32_t)stride64;
	uint64_t raw_size = stride64 * (uint64_t)req.height;
	if (raw_size == 0ULL || raw_size > UINT64_MAX - (MACRDNA_DISPLAY_PAGE_SIZE - 1ULL)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	uint64_t aligned_size = (raw_size + (MACRDNA_DISPLAY_PAGE_SIZE - 1ULL)) &
	                        ~(MACRDNA_DISPLAY_PAGE_SIZE - 1ULL);

	/*
	 * Charge the budget before the hardware allocates, so concurrent requests cannot overshoot
	 * it together.
	 */
	struct display_surface_rec *rec = NULL;
	struct display_charge *charge = NULL;

	pthread_mutex_lock(&disp->surface_lock);
	int r = reserve_surface_locked(disp, aligned_size, &rec, &charge);
	pthread_mutex_unlock(&disp->surface_lock);
	if (r != 0) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id, r,
		                                NULL, 0);
		return;
	}

	/* The hardware allocation can be slow: no lock is held across it. */
	void *cpu_addr = NULL;
	void *hw_surf = NULL;
	r = disp->ops->surface_alloc(disp->hw_ctx, req.width, req.height, stride, aligned_size,
	                             charge_release, charge, &cpu_addr, &hw_surf);
	if (r != 0) {
		/* No backing exists and none will be reported freed: undo the reservation. */
		charge_release(charge);
		unreserve_surface(disp, rec);
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id, r,
		                                NULL, 0);
		return;
	}

	struct macrdna_extents ext;
	macrdna_extents_init(&ext, slab_ops);
	int32_t er = macrdna_extents_add(&ext, MACRDNA_RANGE_CPU, 0u, (uint64_t)(uintptr_t)cpu_addr,
	                                 aligned_size);
	if (er != 0 || ext.count == 0u) {
		macrdna_extents_destroy(&ext);
		/* The charge comes back when the backing is actually freed, not here. */
		surface_put(disp, hw_surf);
		unreserve_surface(disp, rec);
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id,
		                                er != 0 ? er : -MACRDNA_LX_EIO, NULL, 0);
		return;
	}

	pthread_mutex_lock(&disp->surface_lock);
	rec->owner_tag = owner_tag;
	rec->width = req.width;
	rec->height = req.height;
	rec->stride = stride;
	rec->cpu_addr = cpu_addr;
	rec->hw_surface = hw_surf;
	rec->state = SLOT_READY;
	uint32_t sid = rec->surface_id;
	pthread_mutex_unlock(&disp->surface_lock);

	struct macrdna_display_surface_alloc_resp resp = {
		.surface_id = sid,
		.stride = stride,
		.size = aligned_size,
		.nextents = ext.count,
		.reserved = 0u,
	};
	struct macrdna_reply_spec rs = {
		.op = MACRDNA_OP_DISPLAY_SURFACE_ALLOC,
		.req_id = req_id,
		.status = 0,
		.part0 = &resp,
		.part0_len = (uint32_t)sizeof(resp),
		.part1 = ext.items,
		.part1_len = ext.count * (uint32_t)sizeof(struct macrdna_mmap_extent),
		.slab_mask = ext.slab_mask,
	};
	int32_t sr = macrdna_peer_reply(peer, &rs);
	macrdna_extents_destroy(&ext);
	if (sr != 0) {
		void *hs = NULL;

		pthread_mutex_lock(&disp->surface_lock);
		if (rec->state == SLOT_READY && rec->surface_id == sid &&
		    rec->owner_tag == owner_tag)
			hs = surface_detach_locked(disp, rec);
		pthread_mutex_unlock(&disp->surface_lock);
		surface_put(disp, hs);
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_ALLOC, req_id, sr,
		                                NULL, 0);
	}
}

void macrdnad_display_handle_surface_free(struct macrdnad_display *disp, struct macrdna_peer *peer,
                                          const void *owner_tag, uint32_t req_id,
                                          const void *payload, uint32_t payload_len)
{
	if (!disp || !disp->enabled) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_FREE, req_id,
		                                -MACRDNA_LX_ENODEV, NULL, 0);
		return;
	}
	if (!owner_tag || !payload ||
	    payload_len != sizeof(struct macrdna_display_surface_free_req)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_FREE, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	struct macrdna_display_surface_free_req req;
	memcpy(&req, payload, sizeof(req));

	void *hw_surface = NULL;
	int r = -MACRDNA_LX_ENOENT;

	pthread_mutex_lock(&disp->surface_lock);
	struct display_surface_rec *rec = find_surface_locked(disp, req.surface_id, owner_tag);
	if (rec) {
		hw_surface = surface_detach_locked(disp, rec);
		r = 0;
	}
	pthread_mutex_unlock(&disp->surface_lock);
	surface_put(disp, hw_surface);

	(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_SURFACE_FREE, req_id, r, NULL, 0);
}

void macrdnad_display_handle_present(struct macrdnad_display *disp, struct macrdna_peer *peer,
                                     const void *owner_tag, uint32_t req_id, const void *payload,
                                     uint32_t payload_len)
{
	if (!disp || !disp->enabled || !disp->ops || !disp->ops->surface_present) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_PRESENT, req_id,
		                                -MACRDNA_LX_ENODEV, NULL, 0);
		return;
	}
	if (!owner_tag || !payload || payload_len < sizeof(struct macrdna_display_present_req)) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_PRESENT, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	struct macrdna_display_present_req req;
	memcpy(&req, payload, sizeof(req));
	if (req.rect_count > MACRDNA_DISPLAY_MAX_RECTS ||
	    req.move_count > MACRDNA_DISPLAY_MAX_MOVES) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_PRESENT, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}
	size_t need = sizeof(req) +
	              (size_t)req.rect_count * sizeof(struct macrdna_display_rect_wire) +
	              (size_t)req.move_count * sizeof(struct macrdna_display_move_wire);
	if (payload_len != need) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_PRESENT, req_id,
		                                -MACRDNA_LX_EINVAL, NULL, 0);
		return;
	}

	struct macrdna_display_rect_wire rects[MACRDNA_DISPLAY_MAX_RECTS];
	struct macrdna_display_move_wire moves[MACRDNA_DISPLAY_MAX_MOVES];
	const uint8_t *p = (const uint8_t *)payload + sizeof(req);
	if (req.rect_count > 0u) {
		size_t rbytes = (size_t)req.rect_count * sizeof(rects[0]);
		memcpy(rects, p, rbytes);
		p += rbytes;
	}
	if (req.move_count > 0u) {
		size_t mbytes = (size_t)req.move_count * sizeof(moves[0]);
		memcpy(moves, p, mbytes);
	}

	struct macrdna_display_stats_wire stats;
	memset(&stats, 0, sizeof(stats));
	int r = -MACRDNA_LX_ENOENT;
	bool running = false;

	pthread_mutex_lock(&disp->surface_lock);
	struct display_surface_rec *rec = find_surface_locked(disp, req.surface_id, owner_tag);
	if (rec) {
		if (present_fits(rec, rects, req.rect_count, moves, req.move_count)) {
			/* A FREE or disconnect now waits for this present instead of racing it. */
			rec->inflight++;
			running = true;
		} else {
			r = -MACRDNA_LX_EINVAL;
		}
	}
	void *hw_surface = running ? rec->hw_surface : NULL;
	pthread_mutex_unlock(&disp->surface_lock);

	if (running) {
		/* A present lasts as long as the GPU copy: no lock is held across it. */
		r = disp->ops->surface_present(
			disp->hw_ctx, hw_surface, req.rect_count ? rects : NULL, req.rect_count,
			req.move_count ? moves : NULL, req.move_count, req.capture_ns, &stats);

		pthread_mutex_lock(&disp->surface_lock);
		if (--rec->inflight == 0u && rec->state == SLOT_RELEASING)
			pthread_cond_broadcast(&disp->surface_cv);
		pthread_mutex_unlock(&disp->surface_lock);
	}

	(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_DISPLAY_PRESENT, req_id, r,
	                                r == 0 ? &stats : NULL,
	                                r == 0 ? (uint32_t)sizeof(stats) : 0u);
}
