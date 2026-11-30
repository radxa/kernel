// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/string_choices.h>
#include <linux/slab.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_bridge.h>
#include <drm/drm_bridge_connector.h>
#include <drm/drm_crtc.h>
#include <drm/display/drm_dp_mst_helper.h>

#include "msm_drv.h"
#include "msm_kms.h"
#include "dp_audio.h"
#include "dp_drm.h"
#include "dp_mst_drm.h"
#include "dp_utils.h"

/**
 * msm_dp_bridge_get_modes - callback to add drm modes via drm_mode_probed_add()
 * @bridge: Poiner to drm bridge
 * @connector: Pointer to drm connector structure
 * Returns: Number of modes added
 */
static int msm_dp_bridge_get_modes(struct drm_bridge *bridge, struct drm_connector *connector)
{
	int rc = 0;
	struct msm_dp *dp;

	if (!connector)
		return 0;

	dp = to_dp_bridge(bridge)->msm_dp_display;

	/* pluggable case assumes EDID is read when HPD */
	rc = msm_dp_display_get_modes(dp);
	if (rc <= 0) {
		DRM_ERROR("failed to get DP sink modes, rc=%d\n", rc);
		return rc;
	} else {
		drm_dbg_dp(connector->dev, "No sink connected\n");
	}
	return rc;
}

static void msm_dp_bridge_debugfs_init(struct drm_bridge *bridge, struct dentry *root)
{
	struct msm_dp *dp = to_dp_bridge(bridge)->msm_dp_display;

	msm_dp_display_debugfs_init(dp, root, false);
}

static void msm_dp_bridge_atomic_pre_enable(struct drm_bridge *drm_bridge,
					    struct drm_atomic_commit *state)
{
	struct msm_dp_bridge *dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = dp_bridge->msm_dp_display;
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_crtc_state, *new_crtc_state;

	crtc = drm_atomic_get_new_crtc_for_encoder(state, drm_bridge->encoder);
	if (!crtc)
		return;

	old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);
	new_crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	/*
	 * The helpers skip bridge disable when waking an active CRTC from
	 * self refresh, even when its color configuration requires a modeset.
	 * Tear down the retained stream before installing the new state.
	 */
	if (dp->is_edp && dp->active_stream_mask && old_crtc_state->self_refresh_active &&
	    new_crtc_state->active && msm_dp_utils_psr_needs_modeset(new_crtc_state)) {
		msm_dp_display_set_psr(dp, false);
		msm_dp_display_atomic_disable(dp);
		msm_dp_display_atomic_post_disable(dp);
	}

	msm_dp_display_atomic_pre_enable(dp, state);
}

static void msm_dp_bridge_atomic_enable(struct drm_bridge *drm_bridge,
					struct drm_atomic_commit *state)
{
	struct msm_dp_bridge *dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = dp_bridge->msm_dp_display;

	msm_dp_display_atomic_enable(dp, state);
}

static void msm_dp_bridge_atomic_disable(struct drm_bridge *drm_bridge,
					 struct drm_atomic_commit *state)
{
	struct msm_dp_bridge *dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = dp_bridge->msm_dp_display;

	msm_dp_display_atomic_disable(dp);
}

static void msm_dp_bridge_atomic_post_disable(struct drm_bridge *drm_bridge,
					      struct drm_atomic_commit *state)
{
	struct msm_dp_bridge *dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = dp_bridge->msm_dp_display;

	msm_dp_display_atomic_post_disable(dp);
}

static enum drm_mode_status msm_dp_bridge_mode_valid(struct drm_bridge *drm_bridge,
						     const struct drm_display_info *info,
						     const struct drm_display_mode *mode)
{
	struct msm_dp_bridge *dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = dp_bridge->msm_dp_display;

	/*
	 * @info is the display info of the bridge connector, which also
	 * reports whether the whole bridge chain can carry YCbCr 4:2:0.
	 */
	return msm_dp_display_mode_valid(dp, dp->connector, mode);
}

static struct drm_bridge_state *msm_dp_bridge_create_state(struct drm_bridge *bridge)
{
	struct msm_dp_bridge_state *state;

	state = kzalloc_obj(*state);
	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_bridge_state_init(&state->base, bridge);
	return &state->base;
}

static struct drm_bridge_state *msm_dp_bridge_duplicate_state(struct drm_bridge *bridge)
{
	struct msm_dp_bridge_state *state;
	struct drm_bridge_state *old_state;

	if (WARN_ON(!bridge->base.state))
		return NULL;

	old_state = drm_priv_to_bridge_state(bridge->base.state);
	state = kmemdup(to_dp_bridge_state(old_state), sizeof(*state), GFP_KERNEL);
	if (!state)
		return NULL;

	__drm_atomic_helper_bridge_duplicate_state(bridge, &state->base);
	return &state->base;
}

static void msm_dp_bridge_destroy_state(struct drm_bridge *bridge,
					struct drm_bridge_state *state)
{
	kfree(to_dp_bridge_state(state));
}

static int msm_dp_bridge_atomic_check(struct drm_bridge *bridge,
				      struct drm_bridge_state *bridge_state,
				      struct drm_crtc_state *crtc_state,
				      struct drm_connector_state *conn_state)
{
	struct drm_connector_state *old_conn_state;
	int ret;

	if (!conn_state->crtc)
		return 0;

	ret = msm_dp_display_atomic_check(to_dp_bridge(bridge)->msm_dp_display,
					  to_dp_bridge_state(bridge_state),
					  &crtc_state->adjusted_mode, conn_state,
					  true);
	if (ret)
		return ret;

	old_conn_state = drm_atomic_get_old_connector_state(conn_state->state,
							    conn_state->connector);
	if (msm_dp_utils_needs_modeset(old_conn_state, conn_state))
		crtc_state->mode_changed = true;

	return 0;
}

/* The audio can be sent to a sink behind any physical port of the branch. */
static u32 msm_dp_bridge_audio_get_mst_ports(struct drm_bridge *bridge,
					     struct drm_connector *connector)
{
	struct msm_dp *msm_dp_display = to_dp_bridge(bridge)->msm_dp_display;

	if (msm_dp_get_mst_max_stream(msm_dp_display) < 2)
		return 0;

	return GENMASK(DP_MST_LOGICAL_PORT_0 - 1, 1);
}

static int msm_dp_bridge_audio_set_mst_port(struct drm_bridge *bridge,
					    struct drm_connector *connector,
					    unsigned int port)
{
	struct msm_dp *msm_dp_display = to_dp_bridge(bridge)->msm_dp_display;

	return msm_dp_mst_set_audio_port(msm_dp_display, port);
}

static const struct drm_bridge_funcs msm_dp_bridge_ops = {
	.atomic_check           = msm_dp_bridge_atomic_check,
	.atomic_duplicate_state = msm_dp_bridge_duplicate_state,
	.atomic_destroy_state   = msm_dp_bridge_destroy_state,
	.atomic_create_state           = msm_dp_bridge_create_state,
	.atomic_pre_enable      = msm_dp_bridge_atomic_pre_enable,
	.atomic_enable          = msm_dp_bridge_atomic_enable,
	.atomic_disable         = msm_dp_bridge_atomic_disable,
	.atomic_post_disable    = msm_dp_bridge_atomic_post_disable,
	.mode_valid   = msm_dp_bridge_mode_valid,
	.get_modes    = msm_dp_bridge_get_modes,
	.detect       = msm_dp_bridge_detect,
	.hpd_enable   = msm_dp_bridge_hpd_enable,
	.hpd_disable  = msm_dp_bridge_hpd_disable,
	.hpd_notify   = msm_dp_bridge_hpd_notify,
	.debugfs_init = msm_dp_bridge_debugfs_init,

	.dp_audio_prepare = msm_dp_audio_prepare,
	.dp_audio_shutdown = msm_dp_audio_shutdown,
	.dp_audio_get_mst_stream = msm_dp_audio_get_mst_stream,
	.dp_audio_get_mst_ports = msm_dp_bridge_audio_get_mst_ports,
	.dp_audio_set_mst_port = msm_dp_bridge_audio_set_mst_port,
};

static int msm_edp_bridge_atomic_check(struct drm_bridge *drm_bridge,
				   struct drm_bridge_state *bridge_state,
				   struct drm_crtc_state *crtc_state,
				   struct drm_connector_state *conn_state)
{
	struct msm_dp *dp = to_dp_bridge(drm_bridge)->msm_dp_display;
	struct msm_dp_bridge_state *state = to_dp_bridge_state(bridge_state);
	int ret;

	if (WARN_ON(!conn_state))
		return -ENODEV;

	conn_state->self_refresh_aware = false;
	if (!conn_state->crtc || !crtc_state)
		return 0;

	ret = msm_dp_bridge_atomic_check(drm_bridge, bridge_state, crtc_state, conn_state);
	if (ret)
		return ret;

	/* Match the PSR configuration applied when enabling this stream. */
	conn_state->self_refresh_aware = dp->psr_supported && !state->vsc_enabled;
	if (crtc_state->self_refresh_active && !conn_state->self_refresh_aware)
		return -EINVAL;

	return 0;
}

static void msm_edp_bridge_atomic_enable(struct drm_bridge *drm_bridge,
					 struct drm_atomic_commit *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_crtc_state;
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = msm_dp_bridge->msm_dp_display;

	/*
	 * Check the old state of the crtc to determine if the panel
	 * was put into psr state previously by the msm_edp_bridge_atomic_disable.
	 * If the panel is in psr, just exit psr state and skip the full
	 * bridge enable sequence.
	 */
	crtc = drm_atomic_get_new_crtc_for_encoder(state,
						   drm_bridge->encoder);
	if (!crtc)
		return;

	old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);

	if (dp->active_stream_mask && old_crtc_state && old_crtc_state->self_refresh_active &&
	    !msm_dp_utils_psr_needs_modeset(drm_atomic_get_new_crtc_state(state, crtc))) {
		msm_dp_display_set_psr(dp, false);
		return;
	}

	msm_dp_display_atomic_enable(dp, state);
}

static void msm_edp_bridge_atomic_disable(struct drm_bridge *drm_bridge,
					  struct drm_atomic_commit *atomic_state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *new_crtc_state = NULL, *old_crtc_state = NULL;
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(drm_bridge);
	struct msm_dp *dp = msm_dp_bridge->msm_dp_display;

	crtc = drm_atomic_get_old_crtc_for_encoder(atomic_state,
						   drm_bridge->encoder);
	if (!crtc)
		goto out;

	new_crtc_state = drm_atomic_get_new_crtc_state(atomic_state, crtc);
	if (!new_crtc_state)
		goto out;

	old_crtc_state = drm_atomic_get_old_crtc_state(atomic_state, crtc);
	if (!old_crtc_state)
		goto out;

	/*
	 * Set self refresh mode if current crtc state is active.
	 *
	 * If old crtc state is active, then this is a display disable
	 * call while the sink is in psr state. So, exit psr here.
	 * The eDP controller will be disabled in the
	 * msm_edp_bridge_atomic_post_disable function.
	 *
	 * We observed sink is stuck in self refresh if psr exit is skipped
	 * when display disable occurs while the sink is in psr state.
	 */
	if (new_crtc_state->self_refresh_active) {
		msm_dp_display_set_psr(dp, true);
		return;
	} else if (old_crtc_state->self_refresh_active) {
		msm_dp_display_set_psr(dp, false);
		return;
	}

out:
	msm_dp_bridge_atomic_disable(drm_bridge, atomic_state);
}

static void msm_edp_bridge_atomic_post_disable(struct drm_bridge *drm_bridge,
					       struct drm_atomic_commit *atomic_state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *new_crtc_state = NULL;

	crtc = drm_atomic_get_old_crtc_for_encoder(atomic_state,
						   drm_bridge->encoder);
	if (!crtc)
		return;

	new_crtc_state = drm_atomic_get_new_crtc_state(atomic_state, crtc);
	if (!new_crtc_state)
		return;

	/*
	 * Self refresh mode is already set in msm_edp_bridge_atomic_disable.
	 */
	if (new_crtc_state->self_refresh_active)
		return;

	msm_dp_bridge_atomic_post_disable(drm_bridge, atomic_state);
}

/**
 * msm_edp_bridge_mode_valid - callback to determine if specified mode is valid
 * @bridge: Pointer to drm bridge structure
 * @info: display info
 * @mode: Pointer to drm mode structure
 * Returns: Validity status for specified mode
 */
static enum drm_mode_status msm_edp_bridge_mode_valid(struct drm_bridge *bridge,
					  const struct drm_display_info *info,
					  const struct drm_display_mode *mode)
{
	struct msm_dp *dp;
	int mode_pclk_khz = mode->clock;

	dp = to_dp_bridge(bridge)->msm_dp_display;

	if (!dp || !mode_pclk_khz || !dp->connector) {
		DRM_ERROR("invalid params\n");
		return -EINVAL;
	}

	if (msm_dp_wide_bus_available(dp, 0, false))
		mode_pclk_khz /= 2;

	if (mode_pclk_khz > DP_MAX_PIXEL_CLK_KHZ)
		return MODE_CLOCK_HIGH;

	/*
	 * Atomic check validates bandwidth for the selected component depth
	 * against the capabilities cached during connector detection.
	 */
	return MODE_OK;
}

static void msm_edp_bridge_debugfs_init(struct drm_bridge *bridge, struct dentry *root)
{
	struct msm_dp *dp = to_dp_bridge(bridge)->msm_dp_display;

	msm_dp_display_debugfs_init(dp, root, true);
}

static const struct drm_bridge_funcs msm_edp_bridge_ops = {
	.detect = msm_edp_bridge_detect,
	.atomic_pre_enable = msm_dp_bridge_atomic_pre_enable,
	.atomic_enable = msm_edp_bridge_atomic_enable,
	.atomic_disable = msm_edp_bridge_atomic_disable,
	.atomic_post_disable = msm_edp_bridge_atomic_post_disable,
	.mode_valid = msm_edp_bridge_mode_valid,
	.atomic_create_state = msm_dp_bridge_create_state,
	.atomic_duplicate_state = msm_dp_bridge_duplicate_state,
	.atomic_destroy_state = msm_dp_bridge_destroy_state,
	.atomic_check = msm_edp_bridge_atomic_check,
	.debugfs_init = msm_edp_bridge_debugfs_init,
};

int msm_dp_bridge_init(struct msm_dp *msm_dp_display, struct drm_device *dev,
		   struct drm_encoder *encoder, bool yuv_supported)
{
	int rc;
	struct msm_dp_bridge *msm_dp_bridge;
	struct drm_bridge *bridge;

	msm_dp_bridge = devm_drm_bridge_alloc(dev->dev, struct msm_dp_bridge, bridge,
					      msm_dp_display->is_edp ? &msm_edp_bridge_ops :
					      &msm_dp_bridge_ops);
	if (IS_ERR(msm_dp_bridge))
		return PTR_ERR(msm_dp_bridge);

	msm_dp_bridge->msm_dp_display = msm_dp_display;

	bridge = &msm_dp_bridge->bridge;
	bridge->type = msm_dp_display->connector_type;
	bridge->max_bpc = 10;
	bridge->ycbcr_420_allowed = yuv_supported;

	/*
	 * Many ops only make sense for DP. Why?
	 * - Detect/HPD are used by DRM to know if a display is _physically_
	 *   there, not whether the display is powered on / finished initting.
	 *   On eDP the fixed panel is always connected. Detect powers it briefly
	 *   to cache link capabilities before the first modeset.
	 * - Currently eDP mode reading is driven by the panel driver. This
	 *   allows the panel driver to properly power itself on to read the
	 *   modes.
	 */
	if (!msm_dp_display->is_edp) {
		bridge->ops =
			DRM_BRIDGE_OP_DP_AUDIO |
			DRM_BRIDGE_OP_DETECT |
			DRM_BRIDGE_OP_HPD |
			DRM_BRIDGE_OP_MODES;
		bridge->hdmi_audio_dev = &msm_dp_display->pdev->dev;
		bridge->hdmi_audio_max_i2s_playback_channels = 8;
		bridge->hdmi_audio_dai_port = -1;
	} else {
		bridge->ops = DRM_BRIDGE_OP_DETECT;
	}

	rc = devm_drm_bridge_add(dev->dev, bridge);
	if (rc) {
		DRM_ERROR("failed to add bridge, rc=%d\n", rc);

		return rc;
	}

	rc = drm_bridge_attach(encoder, bridge, NULL, DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	if (rc) {
		DRM_ERROR("failed to attach bridge, rc=%d\n", rc);

		return rc;
	}

	if (msm_dp_display->next_bridge) {
		rc = drm_bridge_attach(encoder,
					msm_dp_display->next_bridge, bridge,
					DRM_BRIDGE_ATTACH_NO_CONNECTOR);
		if (rc < 0) {
			DRM_ERROR("failed to attach panel bridge: %d\n", rc);
			return rc;
		}
	}

	msm_dp_display->bridge = bridge;

	return 0;
}

/* connector initialization */
struct drm_connector *msm_dp_drm_connector_init(struct msm_dp *msm_dp_display,
					    struct drm_encoder *encoder)
{
	struct drm_connector *connector = NULL;
	int ret;

	connector = drm_bridge_connector_init(msm_dp_display->drm_dev, encoder);
	if (IS_ERR(connector))
		return connector;

	ret = drm_mode_create_dp_colorspace_property(connector,
						     BIT(DRM_MODE_COLORIMETRY_BT2020_RGB) |
						     BIT(DRM_MODE_COLORIMETRY_DCI_P3_RGB_D65));
	if (ret)
		return ERR_PTR(ret);
	drm_connector_attach_colorspace_property(connector);
	drm_connector_attach_hdr_output_metadata_property(connector);

	if (!msm_dp_display->is_edp)
		drm_connector_attach_dp_subconnector_property(connector);

	return connector;
}
