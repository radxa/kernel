// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <drm/drm_edid.h>
#include <drm/drm_fixed.h>
#include <drm/drm_atomic_helper.h>
#include <drm/display/drm_dp_mst_helper.h>
#include <linux/pm_runtime.h>
#include <linux/string_choices.h>

#include "dp_audio.h"
#include "dp_mst_drm.h"
#include "dp_drm.h"
#include "dp_utils.h"
#include "dp_panel.h"

#define to_dp_mst_connector(x) \
		container_of((x), struct msm_dp_mst_connector, connector)

#define MSM_DP_MST_HPD_IRQ_MAX_TRIES 30

/*
 * A stream limited to 6 bpc cannot be compressed, which would take fewer
 * time slots. The component depth is still reduced to 6 bpc when the time
 * slots require it.
 */
#define MSM_DP_MST_MIN_BPC		8
#define MSM_DP_MST_MAX_BPC		10

/* Capabilities of the device decompressing the stream of an MST port */
struct msm_dp_mst_dsc_caps {
	struct drm_dp_aux *aux;
	u8 dpcd[DP_DSC_RECEIVER_CAP_SIZE];
	u8 fec_cap;
};

struct msm_dp_mst_connector {
	struct drm_connector connector;
	struct drm_dp_mst_port *mst_port;
	struct msm_dp_mst *dp_mst;
	/* Protected by msm_dp_mst::mst_lock */
	struct msm_dp_mst_dsc_caps dsc_caps;
	/* AUX device decompression is enabled through, protected by mst_lock */
	struct drm_dp_aux *dsc_enabled_aux;
};

struct msm_dp_mst_connector_state {
	struct drm_connector_state base;
	struct msm_dp_bridge_state dp_state;
	struct drm_encoder *encoder;
	/* AUX device of the device decompressing the stream */
	struct drm_dp_aux *dsc_aux;
};

#define to_msm_dp_mst_connector_state(x) \
	container_of((x), struct msm_dp_mst_connector_state, base)

struct msm_dp_mst_encoder {
	struct drm_encoder *enc;
	int stream_id;
	struct msm_dp_panel *dp_panel;
};

struct msm_dp_mst {
	struct drm_dp_mst_topology_mgr mst_mgr;
	struct msm_dp_mst_encoder mst_encoders[DP_STREAM_MAX];
	struct msm_dp *msm_dp;
	struct msm_dp_link *link;
	struct drm_dp_aux *dp_aux;
	u32 max_streams;
	/* max bpc property of the MST connectors */
	struct drm_property *max_bpc_property;
	/* FEC capability of the branch device, protected by mst_lock */
	u8 fec_cap;
	/* MST port the audio is sent to, 0 for any, protected by mst_lock */
	unsigned int audio_port;
	/* Serializes concurrent stream link-state access across streams. */
	struct mutex mst_lock;
	/* Serializes HPD IRQ handling between IRQ handler and poll_hpd_irq. */
	struct mutex hpd_irq_lock;
};

static void dp_mst_connector_destroy(struct drm_connector *connector)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);

	drm_connector_cleanup(connector);
	drm_dp_mst_put_port_malloc(mst_conn->mst_port);
	kfree(mst_conn);
}

static void msm_dp_mst_connector_reset(struct drm_connector *connector)
{
	struct msm_dp_mst_connector_state *mst_state = kzalloc_obj(*mst_state);

	if (connector->state)
		__drm_atomic_helper_connector_destroy_state(connector->state);

	kfree(connector->state);
	__drm_atomic_helper_connector_reset(connector, mst_state ? &mst_state->base : NULL);
}

static struct drm_connector_state *
msm_dp_mst_connector_duplicate_state(struct drm_connector *connector)
{
	struct msm_dp_mst_connector_state *old_state, *new_state;

	if (drm_WARN_ON(connector->dev, !connector->state))
		return NULL;

	old_state = to_msm_dp_mst_connector_state(connector->state);
	new_state = kmemdup(old_state, sizeof(*new_state), GFP_KERNEL);
	if (!new_state)
		return NULL;

	__drm_atomic_helper_connector_duplicate_state(connector, &new_state->base);

	return &new_state->base;
}

static void msm_dp_mst_connector_destroy_state(struct drm_connector *connector,
					       struct drm_connector_state *state)
{
	struct msm_dp_mst_connector_state *mst_state =
		to_msm_dp_mst_connector_state(state);

	__drm_atomic_helper_connector_destroy_state(&mst_state->base);
	kfree(mst_state);
}

static const struct drm_connector_funcs msm_dp_drm_mst_connector_funcs = {
	.reset = msm_dp_mst_connector_reset,
	.destroy = dp_mst_connector_destroy,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_duplicate_state = msm_dp_mst_connector_duplicate_state,
	.atomic_destroy_state = msm_dp_mst_connector_destroy_state,
};

/* DP MST Connector OPs */
static int
msm_dp_mst_connector_detect(struct drm_connector *connector,
			    struct drm_modeset_acquire_ctx *ctx,
			    bool force)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp *dp_display = mst->msm_dp;
	struct device *dev = &dp_display->pdev->dev;
	enum drm_connector_status status = connector_status_disconnected;
	int ret;

	if (!dp_display->mst_active)
		return status;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return status;

	status = drm_dp_mst_detect_port(connector, ctx, &mst->mst_mgr,
					mst_conn->mst_port);

	pm_runtime_put_autosuspend(dev);

	return status;
}

static void msm_dp_mst_read_dsc_caps(struct msm_dp_mst_connector *mst_conn)
{
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_mst_dsc_caps caps = {};
	u8 fec_cap;

	/* The branch device may update its capabilities after enumeration. */
	if (drm_dp_dpcd_read_byte(mst->dp_aux, DP_FEC_CAPABILITY, &fec_cap) < 0)
		fec_cap = 0;

	caps.aux = drm_dp_mst_dsc_aux_for_port(mst_conn->mst_port);
	if (caps.aux &&
	    (drm_dp_dpcd_read_data(caps.aux, DP_DSC_SUPPORT, caps.dpcd,
				   sizeof(caps.dpcd)) < 0 ||
	     drm_dp_dpcd_read_byte(caps.aux, DP_FEC_CAPABILITY, &caps.fec_cap) < 0))
		memset(&caps, 0, sizeof(caps));

	drm_dbg_dp(mst->msm_dp->drm_dev,
		   "[MST] conn:%d DSC caps: %*ph FEC: %#x, branch FEC: %#x\n",
		   mst_conn->connector.base.id, (int)sizeof(caps.dpcd), caps.dpcd,
		   caps.fec_cap, fec_cap);

	guard(mutex)(&mst->mst_lock);
	mst->fec_cap = fec_cap;
	mst_conn->dsc_caps = caps;
}

static int msm_dp_mst_connector_get_modes(struct drm_connector *connector)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	const struct drm_edid *drm_edid;
	int rc;

	drm_edid = drm_dp_mst_edid_read(connector, &mst->mst_mgr, mst_conn->mst_port);
	drm_edid_connector_update(connector, drm_edid);

	if (drm_edid)
		msm_dp_mst_read_dsc_caps(mst_conn);

	rc = drm_edid_connector_add_modes(connector);

	drm_edid_free(drm_edid);

	return rc;
}

static int msm_dp_mst_connector_mode_valid(struct drm_connector *connector,
					   const struct drm_display_mode *mode,
					   struct drm_modeset_acquire_ctx *ctx,
					   enum drm_mode_status *status)
{
	struct msm_dp_mst_connector *mst_conn;
	struct drm_dp_mst_port *mst_port;
	struct msm_dp *dp_display;
	int required_pbn, ret;

	mst_conn = to_dp_mst_connector(connector);
	mst_port = mst_conn->mst_port;
	dp_display = mst_conn->dp_mst->msm_dp;

	ret = drm_modeset_lock(&mst_conn->dp_mst->mst_mgr.base.lock, ctx);
	if (ret)
		return ret;

	if (drm_connector_is_unregistered(connector)) {
		*status = MODE_ERROR;
		return 0;
	}

	/* Use minimum possible bpp (6bpc RGB, 8b10b) to avoid rejecting modes
	 * that would be feasible at the actual link bpp. mode_valid must not
	 * depend on negotiated parameters.
	 */
	required_pbn = drm_dp_calc_pbn_mode(mode->clock, (6 * 3) << 4);

	if (required_pbn > mst_port->full_pbn) {
		drm_dbg_dp(dp_display->drm_dev, "mode:%s not supported.\n", mode->name);
		*status = MODE_CLOCK_HIGH;
		return 0;
	}

	*status = msm_dp_display_mode_valid(dp_display, &connector->display_info, mode);
	return 0;
}

static int msm_dp_mst_connector_atomic_check(struct drm_connector *connector,
					     struct drm_atomic_commit *state)
{
	struct drm_connector_state *old_conn_state =
		drm_atomic_get_old_connector_state(state, connector);
	struct drm_connector_state *new_conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_crtc_state *crtc_state;

	/* The stream configuration is only computed for a modeset. */
	if (new_conn_state->crtc &&
	    msm_dp_utils_needs_modeset(old_conn_state, new_conn_state)) {
		crtc_state = drm_atomic_get_crtc_state(state, new_conn_state->crtc);
		if (IS_ERR(crtc_state))
			return PTR_ERR(crtc_state);

		crtc_state->mode_changed = true;
	}

	return drm_dp_atomic_release_time_slots(state, &mst->mst_mgr, mst_conn->mst_port);
}

static bool msm_dp_mst_is_connector(const struct drm_connector *connector,
				    const struct msm_dp_mst *mst)
{
	return connector->funcs == &msm_dp_drm_mst_connector_funcs &&
	       to_dp_mst_connector(connector)->dp_mst == mst;
}

/*
 * FEC is enabled on the link when it is trained, if the branch device supports
 * it. The link stays up, and keeps its FEC state, as long as a stream is not
 * modeset.
 */
static bool msm_dp_mst_link_fec(struct drm_atomic_commit *state,
				struct msm_dp_mst *mst,
				struct drm_connector *connector, u8 fec_cap)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *iter;
	int fec = -1;

	drm_connector_list_iter_begin(connector->dev, &conn_iter);
	drm_for_each_connector_iter(iter, &conn_iter) {
		struct drm_connector_state *peer_state;
		struct drm_crtc_state *crtc_state;

		if (iter == connector || !msm_dp_mst_is_connector(iter, mst))
			continue;

		peer_state = drm_atomic_get_new_connector_state(state, iter) ?: iter->state;
		if (!peer_state || !peer_state->crtc)
			continue;

		crtc_state = drm_atomic_get_new_crtc_state(state, peer_state->crtc);
		if (crtc_state && drm_atomic_crtc_needs_modeset(crtc_state))
			continue;

		fec = to_msm_dp_mst_connector_state(peer_state)->dp_state.fec_enabled;
		break;
	}
	drm_connector_list_iter_end(&conn_iter);

	return fec < 0 ? drm_dp_sink_supports_fec(fec_cap) : fec;
}

/* Allocate the time slots of the stream on the link, if they are available. */
static int msm_dp_mst_find_slots(struct drm_atomic_commit *state,
				 struct msm_dp_mst *mst,
				 const struct drm_dp_mst_topology_state *mst_state,
				 struct drm_dp_mst_port *port, int pbn)
{
	struct drm_dp_mst_atomic_payload *payload;
	int slots, total_slots = 0;

	if (pbn < 0)
		return pbn;

	if (pbn > port->full_pbn)
		return -ENOSPC;

	slots = drm_dp_atomic_find_time_slots(state, &mst->mst_mgr, port, pbn);
	if (slots < 0)
		return slots;

	list_for_each_entry(payload, &mst_state->payloads, next) {
		if (!payload->delete)
			total_slots += payload->time_slots;
	}

	return total_slots <= mst_state->total_avail_slots ? slots : -ENOSPC;
}

static int msm_dp_mst_try_uncompressed(struct drm_atomic_commit *state,
				       struct msm_dp_mst *mst,
				       const struct drm_dp_mst_topology_state *mst_state,
				       struct drm_dp_mst_port *port,
				       const struct drm_display_mode *mode,
				       struct msm_dp_bridge_state *dp_state,
				       u32 min_bpp, u32 max_bpp, bool yuv420)
{
	static const u32 bpps[] = { 30, 24, 18 };
	unsigned int i;
	int pbn, slots;

	for (i = 0; i < ARRAY_SIZE(bpps); i++) {
		if (bpps[i] > max_bpp || bpps[i] < min_bpp)
			continue;

		pbn = msm_dp_utils_mst_pbn(mode->clock, mode->hdisplay,
					   dp_state->num_lanes, 0,
					   bpps[i] << (yuv420 ? 3 : 4),
					   dp_state->fec_enabled);
		slots = msm_dp_mst_find_slots(state, mst, mst_state, port, pbn);
		if (slots == -ENOSPC)
			continue;
		if (slots < 0)
			return slots;

		drm_dbg_kms(mst->msm_dp->drm_dev, "[MST] bpp=%u pbn=%d slots=%d\n",
			    bpps[i], pbn, slots);
		dp_state->bpp = bpps[i];
		return 0;
	}

	return -ENOSPC;
}

static int msm_dp_mst_try_dsc(struct drm_atomic_commit *state,
			      struct msm_dp_mst_connector *mst_conn,
			      const struct drm_dp_mst_topology_state *mst_state,
			      struct drm_connector_state *conn_state,
			      const struct drm_display_mode *mode,
			      const struct msm_dp_mst_dsc_caps *caps)
{
	struct msm_dp_mst_connector_state *mst_conn_state =
		to_msm_dp_mst_connector_state(conn_state);
	struct msm_dp_bridge_state *dp_state = &mst_conn_state->dp_state;
	const struct drm_dsc_config *dsc = &dp_state->dsc;
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	int pbn, slots;

	/* The decompressing device has to support FEC too. */
	if (!caps->aux || !drm_dp_sink_supports_fec(caps->fec_cap))
		return -EOPNOTSUPP;

	if (msm_dp_display_mst_compute_dsc(mst->msm_dp, dp_state, conn_state,
					   mode, caps->dpcd))
		return -EOPNOTSUPP;

	pbn = msm_dp_utils_mst_pbn(mode->clock, mode->hdisplay, dp_state->num_lanes,
				   dsc->slice_count, dsc->bits_per_pixel,
				   dp_state->fec_enabled);
	slots = msm_dp_mst_find_slots(state, mst, mst_state, mst_conn->mst_port, pbn);
	if (slots < 0)
		return slots;

	drm_dbg_kms(mst->msm_dp->drm_dev,
		    "[MST] DSC %u bpc to " FXP_Q4_FMT " bpp, pbn=%d slots=%d\n",
		    dsc->bits_per_component, FXP_Q4_ARGS(dsc->bits_per_pixel),
		    pbn, slots);

	dp_state->dsc_enabled = true;
	dp_state->bpp = dsc->bits_per_component * 3;
	mst_conn_state->dsc_aux = caps->aux;

	return 0;
}

/*
 * Only compress the stream when it does not fit the link otherwise, but
 * prefer compression to a reduced component depth.
 */
static int msm_dp_mst_compute_config(struct drm_atomic_commit *state,
				     struct msm_dp_mst_connector *mst_conn,
				     const struct drm_dp_mst_topology_state *mst_state,
				     struct drm_connector_state *conn_state,
				     const struct drm_display_mode *mode,
				     bool allow_dsc, bool yuv420)
{
	struct msm_dp_bridge_state *dp_state =
		&to_msm_dp_mst_connector_state(conn_state)->dp_state;
	struct drm_dp_mst_port *port = mst_conn->mst_port;
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_mst_dsc_caps caps;
	u32 max_bpp = dp_state->bpp;
	u8 fec_cap;
	int ret;

	scoped_guard(mutex, &mst->mst_lock) {
		caps = mst_conn->dsc_caps;
		fec_cap = mst->fec_cap;
	}

	dp_state->fec_enabled = msm_dp_mst_link_fec(state, mst, conn_state->connector,
						    fec_cap);

	ret = msm_dp_mst_try_uncompressed(state, mst, mst_state, port, mode,
					  dp_state, 24, max_bpp,
					  yuv420);
	if (ret != -ENOSPC)
		return ret;

	if (allow_dsc && !yuv420) {
		ret = msm_dp_mst_try_dsc(state, mst_conn, mst_state, conn_state,
					 mode, &caps);
		if (ret != -ENOSPC && ret != -EOPNOTSUPP)
			return ret;
	}

	return msm_dp_mst_try_uncompressed(state, mst, mst_state, port, mode,
					   dp_state, 0, min(max_bpp, 23U),
					   yuv420);
}

static struct msm_dp_panel *msm_dp_mst_panel_from_encoder(struct msm_dp_mst *mst,
							  struct drm_encoder *enc)
{
	int i;

	for (i = 0; i < mst->max_streams; i++) {
		if (mst->mst_encoders[i].enc == enc)
			return mst->mst_encoders[i].dp_panel;
	}
	return NULL;
}

static void msm_dp_mst_collect_slots(struct msm_dp_mst *mst,
				     struct drm_dp_mst_topology_state *mst_state,
				     struct msm_dp_mst_slot_info *slots)
{
	int i;

	for (i = 0; i < mst->max_streams; i++) {
		struct msm_dp_panel *dp_panel = mst->mst_encoders[i].dp_panel;
		struct drm_dp_mst_atomic_payload *payload;
		struct drm_dp_mst_port *port;

		if (!dp_panel->connector)
			continue;

		port = to_dp_mst_connector(dp_panel->connector)->mst_port;
		payload = drm_atomic_get_mst_payload_state(mst_state, port);
		if (!payload || payload->vc_start_slot < 0)
			continue;

		slots[dp_panel->stream_id].start_slot = payload->vc_start_slot;
		slots[dp_panel->stream_id].tot_slots = payload->time_slots;
		slots[dp_panel->stream_id].pbn = payload->pbn;
	}
}

static int msm_dp_mst_encoder_stream_id(struct msm_dp_mst *mst,
					struct drm_encoder *enc)
{
	int i;

	for (i = 0; i < mst->max_streams; i++) {
		if (mst->mst_encoders[i].enc == enc)
			return mst->mst_encoders[i].stream_id;
	}
	return -1;
}

static int msm_dp_mst_write_dsc_enable(struct drm_dp_aux *aux, u8 flag, bool enable)
{
	u8 val;
	int ret;

	ret = drm_dp_dpcd_read_byte(aux, DP_DSC_ENABLE, &val);
	if (ret < 0)
		return ret;

	val = enable ? val | flag : val & ~flag;

	return drm_dp_dpcd_write_byte(aux, DP_DSC_ENABLE, val);
}

static bool msm_dp_mst_dsc_aux_in_use(struct msm_dp_mst *mst,
				      const struct msm_dp_mst_connector *mst_conn,
				      const struct drm_dp_aux *aux)
{
	int i;

	lockdep_assert_held(&mst->mst_lock);

	for (i = 0; i < mst->max_streams; i++) {
		struct drm_connector *connector = mst->mst_encoders[i].dp_panel->connector;

		if (connector && connector != &mst_conn->connector &&
		    to_dp_mst_connector(connector)->dsc_enabled_aux == aux)
			return true;
	}

	return false;
}

/*
 * Several streams can be decompressed by the same device, in which case the
 * decompression is only disabled when none of them is compressed anymore.
 */
static void msm_dp_mst_set_decompression(struct msm_dp_mst *mst,
					 struct msm_dp_mst_connector *mst_conn,
					 struct drm_dp_aux *aux, bool enable)
{
	struct drm_dp_aux *passthrough_aux = mst_conn->mst_port->passthrough_aux;
	struct drm_device *dev = mst->msm_dp->drm_dev;

	lockdep_assert_held(&mst->mst_lock);

	mst_conn->dsc_enabled_aux = enable ? aux : NULL;

	if (msm_dp_mst_dsc_aux_in_use(mst, mst_conn, aux))
		return;

	if (enable && passthrough_aux &&
	    msm_dp_mst_write_dsc_enable(passthrough_aux, DP_DSC_PASSTHROUGH_EN, true) < 0)
		drm_dbg_dp(dev, "[MST] failed to enable DSC passthrough\n");

	if (msm_dp_mst_write_dsc_enable(aux, DP_DECOMPRESSION_EN, enable) < 0)
		drm_dbg_dp(dev, "[MST] failed to %s decompression\n",
			   str_enable_disable(enable));

	if (!enable && passthrough_aux &&
	    msm_dp_mst_write_dsc_enable(passthrough_aux, DP_DSC_PASSTHROUGH_EN, false) < 0)
		drm_dbg_dp(dev, "[MST] failed to disable DSC passthrough\n");
}

/* Whether the stream of @connector stays enabled, without a modeset. */
static bool msm_dp_mst_stream_kept(struct drm_atomic_commit *state,
				   struct drm_connector *connector)
{
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_crtc_state *crtc_state;

	if (!conn_state)
		return true;

	if (!conn_state->crtc)
		return false;

	crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);

	return !crtc_state || !drm_atomic_crtc_needs_modeset(crtc_state);
}

/* The port of the branch device of the source leading to @port. */
static unsigned int msm_dp_mst_root_port(struct drm_dp_mst_port *port)
{
	while (port->parent->port_parent)
		port = port->parent->port_parent;

	return port->port_num;
}

/*
 * Send the audio with an enabled stream of the selected MST port, preferring
 * the stream already sending it, and report the ports of the enabled streams
 * which can send it. @state is a commit disabling streams, if any.
 */
static void msm_dp_mst_update_audio(struct msm_dp_mst *mst,
				    struct drm_atomic_commit *state)
{
	struct msm_dp *dp_display = mst->msm_dp;
	struct msm_dp_audio *audio = dp_display->msm_dp_audio;
	struct msm_dp_panel *panel, *selected = NULL;
	struct drm_connector *connector;
	unsigned int port;
	u32 ports = 0;
	int i;

	lockdep_assert_held(&mst->mst_lock);

	for (i = 0; i < mst->max_streams; i++) {
		panel = mst->mst_encoders[i].dp_panel;
		connector = panel->connector;

		/* Only the first two streams can send the audio. */
		if (!connector || panel->stream_id > DP_STREAM_1 ||
		    !(dp_display->active_stream_mask & BIT(panel->stream_id)) ||
		    !connector->display_info.has_audio ||
		    (state && !msm_dp_mst_stream_kept(state, connector)))
			continue;

		port = msm_dp_mst_root_port(to_dp_mst_connector(connector)->mst_port);
		ports |= BIT(port);

		if (mst->audio_port && port != mst->audio_port)
			continue;

		if (!selected || (audio && audio->stream_id == panel->stream_id))
			selected = panel;
	}

	msm_dp_display_mst_audio_select(dp_display, selected, ports);
}

/**
 * msm_dp_mst_set_audio_port() - send the audio to a sink of an MST port
 * @dp_display: the DP controller
 * @port: the port of the branch device of the source, 0 for any port
 *
 * Returns: 0 on success, a negative error code otherwise
 */
int msm_dp_mst_set_audio_port(struct msm_dp *dp_display, unsigned int port)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	if (!mst)
		return -ENODEV;

	guard(mutex)(&mst->mst_lock);

	mst->audio_port = port;
	msm_dp_mst_update_audio(mst, NULL);

	return 0;
}

int msm_dp_mst_stream_enable(struct drm_encoder *encoder,
			     struct drm_atomic_commit *state)
{
	struct drm_connector *connector =
		drm_atomic_get_new_connector_for_encoder(state, encoder);
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp *dp_display = mst->msm_dp;
	struct msm_dp_panel *panel = msm_dp_mst_panel_from_encoder(mst, encoder);
	struct drm_dp_mst_port *port = mst_conn->mst_port;
	struct drm_dp_mst_topology_state *mst_state =
		drm_atomic_get_new_mst_topology_state(state, &mst->mst_mgr);
	struct drm_dp_mst_atomic_payload *payload =
		drm_atomic_get_mst_payload_state(mst_state, port);
	struct msm_dp_mst_slot_info slots[DP_STREAM_MAX] = {};
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct msm_dp_mst_connector_state *mst_conn_state =
		to_msm_dp_mst_connector_state(conn_state);
	const struct msm_dp_bridge_state *dp_state = &mst_conn_state->dp_state;
	int rc;

	guard(mutex)(&mst->mst_lock);

	drm_connector_get(connector);
	panel->connector = connector;

	rc = msm_dp_display_set_mode_helper(dp_display, state, encoder, panel, dp_state);
	if (rc) {
		drm_err(dp_display->drm_dev,
			"[MST] stream:%u set_mode failed rc=%d\n", panel->stream_id, rc);
		goto err;
	}

	if (dp_state->dsc_enabled)
		msm_dp_mst_set_decompression(mst, mst_conn, mst_conn_state->dsc_aux, true);

	rc = msm_dp_display_prepare_link(dp_display, panel, dp_state);
	if (rc) {
		drm_err(dp_display->drm_dev,
			"[MST] stream:%u prepare_link failed rc=%d\n", panel->stream_id, rc);
		goto err;
	}

	drm_dp_mst_update_slots(mst_state, DP_CAP_ANSI_8B10B);

	rc = drm_dp_add_payload_part1(&mst->mst_mgr, mst_state, payload);
	if (rc)
		goto err;

	msm_dp_mst_collect_slots(mst, mst_state, slots);

	drm_dbg_kms(dp_display->drm_dev,
		    "[MST] stream:%u timeslots vc_start:%d slots:%d pbn:%d\n",
		    panel->stream_id, payload->vc_start_slot,
		    payload->time_slots, payload->pbn);

	rc = msm_dp_display_enable_helper(dp_display, panel, slots, dp_state);
	if (rc)
		goto err;

	drm_dp_check_act_status(&mst->mst_mgr);

	rc = drm_dp_add_payload_part2(&mst->mst_mgr, payload);
	if (rc)
		goto err;

	msm_dp_mst_update_audio(mst, NULL);

	return 0;

err:
	/* Keep any allocated payload for the paired disable callback. */
	msm_dp_display_atomic_post_disable_helper(dp_display, panel);
	msm_dp_display_unprepare(dp_display);
	return rc;
}

bool msm_dp_mst_stream_disable(struct drm_encoder *encoder,
			       struct drm_atomic_commit *state)
{
	struct drm_connector *connector = drm_atomic_get_old_connector_for_encoder(state, encoder);
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_panel *panel = msm_dp_mst_panel_from_encoder(mst, encoder);
	struct drm_dp_mst_topology_state *old_mst_state =
		drm_atomic_get_old_mst_topology_state(state, &mst->mst_mgr);
	struct drm_dp_mst_topology_state *new_mst_state =
		drm_atomic_get_new_mst_topology_state(state, &mst->mst_mgr);
	struct drm_dp_mst_atomic_payload *old_payload =
		drm_atomic_get_mst_payload_state(old_mst_state, mst_conn->mst_port);
	struct drm_dp_mst_atomic_payload *new_payload =
		drm_atomic_get_mst_payload_state(new_mst_state, mst_conn->mst_port);
	struct msm_dp_mst_slot_info slots[DP_STREAM_MAX] = {};
	bool enabled;

	guard(mutex)(&mst->mst_lock);

	enabled = mst->msm_dp->active_stream_mask & BIT(panel->stream_id);

	/* Enable may have failed before part1 allocated a local payload. */
	if (new_payload->vc_start_slot < 0)
		return enabled;

	drm_dp_remove_payload_part1(&mst->mst_mgr, new_mst_state, new_payload);

	drm_dp_remove_payload_part2(&mst->mst_mgr, new_mst_state, old_payload, new_payload);

	msm_dp_mst_collect_slots(mst, new_mst_state, slots);

	drm_dbg_kms(mst->msm_dp->drm_dev,
		    "[MST] stream:%u timeslots vc_start:%d slots:%d pbn:%d\n",
		    panel->stream_id, new_payload->vc_start_slot,
		    new_payload->time_slots, new_payload->pbn);

	if (!msm_dp_display_is_plugged(mst->msm_dp))
		return enabled;

	msm_dp_display_disable_helper(mst->msm_dp, panel, slots);

	drm_dp_check_act_status(&mst->mst_mgr);

	return enabled;
}

void msm_dp_mst_stream_post_disable(struct drm_encoder *encoder,
				    struct drm_atomic_commit *state)
{
	struct drm_connector *connector = drm_atomic_get_old_connector_for_encoder(state, encoder);
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_panel *panel = msm_dp_mst_panel_from_encoder(mst, encoder);

	guard(mutex)(&mst->mst_lock);

	msm_dp_display_atomic_post_disable_helper(mst->msm_dp, panel);

	if (mst_conn->dsc_enabled_aux)
		msm_dp_mst_set_decompression(mst, mst_conn, mst_conn->dsc_enabled_aux,
					     false);

	msm_dp_display_unprepare(mst->msm_dp);

	panel->connector = NULL;

	drm_connector_put(connector);

	/* Send the audio with another stream if it was sent with this one. */
	msm_dp_mst_update_audio(mst, state);
}

int msm_dp_mst_stream_atomic_check(struct drm_encoder *enc,
				   struct drm_crtc_state *crtc_state,
				   struct drm_connector_state *conn_state)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(conn_state->connector);
	struct msm_dp_mst_connector_state *mst_conn_state =
		to_msm_dp_mst_connector_state(conn_state);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_dp_mst_topology_state *mst_state;
	struct msm_dp_bridge_state *dp_state = &mst_conn_state->dp_state;
	int stream_id = msm_dp_mst_encoder_stream_id(mst, enc);
	int rc;

	if (!conn_state->crtc)
		return 0;

	if (!drm_atomic_crtc_needs_modeset(crtc_state))
		return 0;

	mst_state = drm_atomic_get_mst_topology_state(crtc_state->state, &mst->mst_mgr);
	if (IS_ERR(mst_state))
		return PTR_ERR(mst_state);

	/* Compression is decided below, according to the available time slots. */
	mst_conn_state->dsc_aux = NULL;
	rc = msm_dp_display_atomic_check(mst->msm_dp, dp_state,
					 &crtc_state->adjusted_mode, conn_state,
					 false);
	if (rc)
		return rc;

	/* Only streams 0 and 1 are known to have a Generic 2 SDP. */
	if (dp_state->hdr_enabled && stream_id > DP_STREAM_1)
		return -EINVAL;

	if (!dfixed_trunc(mst_state->pbn_div)) {
		mst_state->pbn_div =
			drm_dp_get_vc_payload_bw(dp_state->link_rate,
						 dp_state->num_lanes);
	}

	if (!mst_state->pbn_div.full)
		return -ENOLINK;

	/* Only the first two streams have compression registers. */
	rc = msm_dp_mst_compute_config(crtc_state->state, mst_conn, mst_state,
				       conn_state, &crtc_state->adjusted_mode,
				       stream_id >= DP_STREAM_0 && stream_id <= DP_STREAM_1,
				       dp_state->yuv420);
	if (rc)
		return rc;

	if (dp_state->vsc_enabled)
		return msm_dp_utils_pack_vsc_sdp(&dp_state->vsc_sdp, dp_state->colorspace,
						 dp_state->bpp / 3, dp_state->yuv420);

	return 0;
}

/* Get the state of the MST stream of @enc in @state, if it drives one. */
static struct msm_dp_bridge_state *
msm_dp_mst_get_stream_state(struct drm_encoder *enc, struct drm_atomic_commit *state)
{
	struct drm_connector *connector =
		drm_atomic_get_new_connector_for_encoder(state, enc);
	struct drm_connector_state *conn_state;

	if (!connector || connector->funcs != &msm_dp_drm_mst_connector_funcs)
		return NULL;

	conn_state = drm_atomic_get_new_connector_state(state, connector);

	return &to_msm_dp_mst_connector_state(conn_state)->dp_state;
}

/**
 * msm_dp_mst_get_dsc_config() - get the DSC configuration of an MST stream
 * @enc: the encoder of the stream
 * @state: the atomic commit
 *
 * Returns: the DSC configuration computed for the stream of @enc in @state,
 * or NULL if the stream is not compressed. The configuration is part of the
 * connector state and is only valid for the lifetime of @state.
 */
struct drm_dsc_config *msm_dp_mst_get_dsc_config(struct drm_encoder *enc,
						 struct drm_atomic_commit *state)
{
	struct msm_dp_bridge_state *dp_state;

	dp_state = msm_dp_mst_get_stream_state(enc, state);

	return dp_state && dp_state->dsc_enabled ? &dp_state->dsc : NULL;
}

/**
 * msm_dp_mst_is_yuv420_enabled() - check whether an MST stream uses YCbCr 4:2:0
 * @enc: the encoder of the stream
 * @state: the atomic commit
 *
 * Returns: true if the stream of @enc in @state is sent in YCbCr 4:2:0.
 */
bool msm_dp_mst_is_yuv420_enabled(struct drm_encoder *enc,
				  struct drm_atomic_commit *state)
{
	const struct msm_dp_bridge_state *dp_state;

	dp_state = msm_dp_mst_get_stream_state(enc, state);

	return dp_state && dp_state->yuv420;
}

int msm_dp_mst_attach_encoder(struct msm_dp *dp_display, unsigned int stream_id,
			      struct drm_encoder *encoder)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;
	struct msm_dp_panel *dp_panel;

	dp_panel = msm_dp_display_get_panel(dp_display, stream_id);
	if (!dp_panel) {
		drm_err(dp_display->drm_dev,
			"[MST] failed to allocate panel for stream %d\n", stream_id);
		return -ENOMEM;
	}

	mst->mst_encoders[stream_id].enc = encoder;
	mst->mst_encoders[stream_id].stream_id = stream_id;
	mst->mst_encoders[stream_id].dp_panel = dp_panel;

	return 0;
}

void msm_dp_mst_suspend(struct msm_dp *dp_display)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	drm_dp_mst_topology_mgr_suspend(&mst->mst_mgr);
}

int msm_dp_mst_resume(struct msm_dp *dp_display)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	return drm_dp_mst_topology_mgr_resume(&mst->mst_mgr, true);
}

int msm_dp_mst_display_set_mgr_state(struct msm_dp *dp_display, bool state)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;
	int rc;

	rc = drm_dp_mst_topology_mgr_set_mst(&mst->mst_mgr, state);
	if (rc < 0) {
		drm_err(dp_display->drm_dev,
			"[MST] failed to set topology mgr state to %d rc:%d\n", state, rc);
	}

	drm_dbg_kms(dp_display->drm_dev, "[MST] set_mgr_state state:%d\n", state);
	return rc;
}

void msm_dp_mst_display_hpd_irq(struct msm_dp *dp_display)
{
	int rc;
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;
	unsigned int esi_res = DP_SINK_COUNT_ESI + 1;
	int i;

	guard(mutex)(&mst->hpd_irq_lock);

	for (i = 0; i < MSM_DP_MST_HPD_IRQ_MAX_TRIES; i++) {
		u8 ack[8] = {};
		u8 esi[4];
		bool handled;

		rc = drm_dp_dpcd_read_data(mst->dp_aux, DP_SINK_COUNT_ESI, esi, 4);
		if (rc < 0) {
			DRM_ERROR("DPCD sink status read failed, rlen=%d\n", rc);
			return;
		}

		rc = drm_dp_mst_hpd_irq_handle_event(&mst->mst_mgr, esi, ack, &handled);
		if (!handled)
			break;

		rc = drm_dp_dpcd_write_byte(mst->dp_aux, esi_res, ack[1]);
		if (rc < 0) {
			DRM_ERROR("DPCD esi_res failed. rc=%d\n", rc);
			return;
		}

		drm_dp_mst_hpd_irq_send_new_request(&mst->mst_mgr);
	}
}

static struct drm_encoder *
msm_dp_mst_atomic_best_encoder(struct drm_connector *connector, struct drm_atomic_commit *state)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_connector_state *conn_state;
	struct msm_dp_mst_connector_state *mst_state;
	struct drm_connector *iter;
	struct drm_connector_list_iter conn_iter;
	u32 stream_mask = 0;
	u32 i;

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	if (!conn_state)
		return NULL;

	mst_state = to_msm_dp_mst_connector_state(conn_state);

	drm_connector_list_iter_begin(connector->dev, &conn_iter);
	drm_for_each_connector_iter(iter, &conn_iter) {
		struct drm_connector_state *peer_state;
		struct drm_encoder *peer_encoder;
		int stream_id;

		if (iter == connector || !msm_dp_mst_is_connector(iter, mst))
			continue;

		peer_state = drm_atomic_get_new_connector_state(state, iter) ?: iter->state;
		if (!peer_state || !peer_state->crtc)
			continue;

		peer_encoder = to_msm_dp_mst_connector_state(peer_state)->encoder ?:
			       peer_state->best_encoder;
		stream_id = msm_dp_mst_encoder_stream_id(mst, peer_encoder);
		if (stream_id >= 0 && stream_id < mst->max_streams)
			stream_mask |= BIT(stream_id);
	}
	drm_connector_list_iter_end(&conn_iter);

	if (mst_state->encoder) {
		int stream_id = msm_dp_mst_encoder_stream_id(mst, mst_state->encoder);

		if (stream_id >= 0 && !(stream_mask & BIT(stream_id)))
			return mst_state->encoder;
	}

	for (i = 0; i < mst->max_streams; i++) {
		if (!(stream_mask & BIT(i))) {
			mst_state->encoder = mst->mst_encoders[i].enc;
			return mst->mst_encoders[i].enc;
		}
	}

	return NULL;
}

/* DRM MST callbacks */
static const struct drm_connector_helper_funcs msm_dp_drm_mst_connector_helper_funcs = {
	.get_modes =    msm_dp_mst_connector_get_modes,
	.detect_ctx =   msm_dp_mst_connector_detect,
	.mode_valid_ctx = msm_dp_mst_connector_mode_valid,
	.atomic_best_encoder = msm_dp_mst_atomic_best_encoder,
	.atomic_check = msm_dp_mst_connector_atomic_check,
};

static struct drm_connector *
msm_dp_mst_add_connector(struct drm_dp_mst_topology_mgr *mgr,
			 struct drm_dp_mst_port *port, const char *pathprop)
{
	struct msm_dp_mst *mst = container_of(mgr, struct msm_dp_mst, mst_mgr);
	struct drm_device *dev = mst->msm_dp->drm_dev;
	struct msm_dp_mst_connector *mst_conn;
	struct drm_connector *connector;
	int rc, i;

	mst_conn = kzalloc_obj(*mst_conn);
	if (!mst_conn)
		return NULL;

	connector = &mst_conn->connector;
	rc = drm_connector_dynamic_init(dev, connector,
					&msm_dp_drm_mst_connector_funcs,
					DRM_MODE_CONNECTOR_DisplayPort, NULL);
	if (rc)
		goto err_free;

	mst_conn->dp_mst = mst;

	drm_connector_helper_add(connector, &msm_dp_drm_mst_connector_helper_funcs);
	connector->funcs->reset(connector);
	if (!connector->state)
		goto err_connector;

	/* add all encoders as possible encoders */
	for (i = 0; i < mst->max_streams; i++) {
		rc = drm_connector_attach_encoder(connector, mst->mst_encoders[i].enc);
		if (rc) {
			drm_err(dev, "[MST] failed to attach encoder:%u to conn:%d rc:%d\n",
				mst->mst_encoders[i].enc->base.id,
				connector->base.id, rc);
			goto err_connector;
		}
	}

	/*
	 * Properties cannot be created once the device is registered, reuse
	 * the ones created beforehand, including the Colorspace property of
	 * the SST connector.
	 */
	connector->max_bpc_property = mst->max_bpc_property;
	rc = drm_connector_attach_max_bpc_property(connector, MSM_DP_MST_MIN_BPC,
						   MSM_DP_MST_MAX_BPC);
	if (rc)
		goto err_connector;

	connector->colorspace_property = mst->msm_dp->connector->colorspace_property;
	drm_connector_attach_colorspace_property(connector);
	drm_connector_attach_hdr_output_metadata_property(connector);

	mst_conn->mst_port = port;
	drm_dp_mst_get_port_malloc(port);

	drm_object_attach_property(&connector->base,
				   dev->mode_config.path_property, 0);
	drm_object_attach_property(&connector->base,
				   dev->mode_config.tile_property, 0);
	drm_connector_set_path_property(connector, pathprop);

	drm_dbg_kms(dev, "[MST] add_connector done conn:%d max_streams:%u\n",
		    connector->base.id, mst->max_streams);

	return connector;

err_connector:
	drm_connector_cleanup(connector);
err_free:
	kfree(mst_conn);
	return NULL;
}

static void msm_dp_mst_poll_hpd_irq(struct drm_dp_mst_topology_mgr *mgr)
{
	struct msm_dp_mst *mst = container_of(mgr, struct msm_dp_mst, mst_mgr);

	msm_dp_mst_display_hpd_irq(mst->msm_dp);
}

static const struct drm_dp_mst_topology_cbs msm_dp_mst_drm_cbs = {
	.add_connector = msm_dp_mst_add_connector,
	.poll_hpd_irq  = msm_dp_mst_poll_hpd_irq,
};

int msm_dp_mst_mgr_init(struct msm_dp *dp_display, struct msm_dp_link *link,
			u32 max_streams, struct drm_dp_aux *drm_aux)
{
	struct drm_device *dev = dp_display->drm_dev;
	struct msm_dp_mst *mst;
	int ret;

	mst = kzalloc_obj(*mst);
	if (!mst)
		return -ENOMEM;

	mst->mst_mgr.cbs = &msm_dp_mst_drm_cbs;
	mst->msm_dp = dp_display;
	mst->link = link;
	mst->max_streams = max_streams;
	mst->dp_aux = drm_aux;

	mst->max_bpc_property = drm_property_create_range(dev, 0, "max bpc",
							  MSM_DP_MST_MIN_BPC,
							  MSM_DP_MST_MAX_BPC);
	if (!mst->max_bpc_property) {
		kfree(mst);
		return -ENOMEM;
	}

	ret = drm_dp_mst_topology_mgr_init(&mst->mst_mgr, dev,
					   drm_aux,
					   16,
					   max_streams,
					   dp_display->connector->base.id);
	if (ret) {
		drm_err(dev, "[MST] topology manager init failed\n");
		kfree(mst);
		return ret;
	}

	mutex_init(&mst->mst_lock);
	mutex_init(&mst->hpd_irq_lock);
	dp_display->msm_dp_mst = mst;
	return 0;
}

void msm_dp_mst_mgr_destroy(struct msm_dp *dp_display)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	if (!mst)
		return;

	drm_dp_mst_topology_mgr_destroy(&mst->mst_mgr);
	mutex_destroy(&mst->hpd_irq_lock);
	mutex_destroy(&mst->mst_lock);
	dp_display->msm_dp_mst = NULL;
	kfree(mst);
}
