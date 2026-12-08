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
 * This matches MLG_LX_MAX_ASYNC, the driver's per-client limit on async
 * calls, so a client that outruns the worker is told to retry instead of
 * building an unbounded backlog.
 */
#define SCANOUT_MAX_PENDING_PER_CLIENT 16u

struct scanout_job {
	struct macrdnad_display      *disp;
	struct macrdna_peer          *peer;
	void                         *lx_client;
	uint32_t                      req_id;
	struct macrdna_lx_scanout_req req;
	struct scanout_job           *next;
};

struct macrdnad_display {
	const struct macrdnad_display_ops *ops;
	void                              *hw_ctx;
	bool                               enabled;

	pthread_mutex_t                    ctrl_lock;

	/* Async scanout worker pool (single ordered queue preserving per-client present order) */
	pthread_mutex_t                    queue_lock;
	pthread_cond_t                     queue_cv;
	pthread_cond_t                     drain_cv;
	struct scanout_job                *queue_head;
	struct scanout_job                *queue_tail;
	void                              *running_lx;
	bool                               stopping;
	bool                               worker_started;
	pthread_t                          worker_thread;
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
static int resolve_connector_locked(struct macrdnad_display *disp,
				    const char *requested,
				    char out_name[MACRDNA_SCANOUT_NAME_BYTES])
{
	if (!is_auto_connector(requested)) {
		copy_cstr_bounded(out_name, MACRDNA_SCANOUT_NAME_BYTES,
				  requested, MACRDNA_SCANOUT_NAME_BYTES);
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
static bool needs_probe(const struct macrdnad_display *disp, const char *requested,
			uint32_t status)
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
static int pick_output_mode(const struct macrdna_display_modes_wire *m,
			    uint32_t w, uint32_t h, uint32_t hz, uint32_t *pick_out)
{
	uint32_t cnt = m->count;
	if (cnt > MACRDNA_DISPLAY_MODES_MAX)
		cnt = MACRDNA_DISPLAY_MODES_MAX;

	uint32_t first     = UINT32_MAX;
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
				      const char *conn_name, uint32_t *w, uint32_t *h,
				      uint32_t *hz)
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
			r = disp->ops->scanout(disp->hw_ctx, job->lx_client,
					       &job->req, &resp.state);
		}
		resp.driver_result = (int64_t)r;
		(void)macrdna_peer_reply_simple(job->peer, MACRDNA_OP_LX_SCANOUT,
					       job->req_id, 0,
					       &resp, (uint32_t)sizeof(resp));
		free(job);

		pthread_mutex_lock(&disp->queue_lock);
		disp->running_lx = NULL;
		pthread_cond_broadcast(&disp->drain_cv);
		pthread_mutex_unlock(&disp->queue_lock);
	}
	return NULL;
}

struct macrdnad_display *macrdnad_display_create(const struct macrdnad_display_ops *ops,
						 void *hw_ctx,
						 bool enabled)
{
	struct macrdnad_display *disp =
		(struct macrdnad_display *)calloc(1, sizeof(*disp));
	if (!disp)
		return NULL;
	disp->ops     = ops;
	disp->hw_ctx  = hw_ctx;
	disp->enabled = enabled && (ops != NULL);

	pthread_mutex_init(&disp->ctrl_lock, NULL);
	pthread_mutex_init(&disp->queue_lock, NULL);
	pthread_cond_init(&disp->queue_cv, NULL);
	pthread_cond_init(&disp->drain_cv, NULL);

	if (disp->enabled) {
		if (pthread_create(&disp->worker_thread, NULL, scanout_worker_main, disp) != 0) {
			pthread_cond_destroy(&disp->drain_cv);
			pthread_cond_destroy(&disp->queue_cv);
			pthread_mutex_destroy(&disp->queue_lock);
			pthread_mutex_destroy(&disp->ctrl_lock);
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

	if (disp->enabled && disp->ops && disp->ops->stop) {
		pthread_mutex_lock(&disp->ctrl_lock);
		disp->ops->stop(disp->hw_ctx);
		pthread_mutex_unlock(&disp->ctrl_lock);
	}

	pthread_cond_destroy(&disp->drain_cv);
	pthread_cond_destroy(&disp->queue_cv);
	pthread_mutex_destroy(&disp->queue_lock);
	pthread_mutex_destroy(&disp->ctrl_lock);
	free(disp);
}

bool macrdnad_display_is_enabled(const struct macrdnad_display *disp)
{
	return disp != NULL && disp->enabled;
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
	struct scanout_job  *last = NULL;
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

void macrdnad_display_handle_ctrl(struct macrdnad_display *disp,
				  struct macrdna_peer *peer,
				  uint32_t req_id,
				  const void *payload,
				  uint32_t payload_len)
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
			r = disp->ops->output_on
				    ? disp->ops->output_on(disp->hw_ctx, conn_name,
							   w, h, hz, &resp.u.report)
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
		r = disp->ops->show_pattern
			    ? disp->ops->show_pattern(disp->hw_ctx, conn_arg,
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

void macrdnad_display_handle_scanout(struct macrdnad_display *disp,
				     struct macrdna_peer *peer,
				     void *lx_client,
				     uint32_t req_id,
				     const void *payload,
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

	struct scanout_job *job = (struct scanout_job *)calloc(1, sizeof(*job));
	if (!job) {
		(void)macrdna_peer_reply_simple(peer, MACRDNA_OP_LX_SCANOUT, req_id,
					       -MACRDNA_LX_ENOMEM, NULL, 0);
		return;
	}
	job->disp      = disp;
	job->peer      = peer;
	job->lx_client = lx_client;
	job->req_id    = req_id;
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
