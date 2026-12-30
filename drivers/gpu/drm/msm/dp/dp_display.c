// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/component.h>
#include <linux/of_irq.h>
#include <linux/phy/phy.h>
#include <linux/delay.h>
#include <linux/string_choices.h>
#include <linux/workqueue.h>
#include <drm/display/drm_dp_aux_bus.h>
#include <drm/display/drm_dp_mst_helper.h>
#include <drm/display/drm_hdmi_audio_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_edid.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include "msm_drv.h"
#include "msm_kms.h"
#include "dp_ctrl.h"
#include "dp_aux.h"
#include "dp_reg.h"
#include "dp_link.h"
#include "dp_panel.h"
#include "dp_display.h"
#include "dp_drm.h"
#include "dp_utils.h"
#include "dp_audio.h"
#include "dp_debug.h"
#include "dp_mst_drm.h"

static bool psr_enabled = false;
module_param(psr_enabled, bool, 0);
MODULE_PARM_DESC(psr_enabled, "enable PSR for eDP and DP displays");

#define HPD_STRING_SIZE 30

enum {
	ISR_DISCONNECTED,
	ISR_CONNECT_PENDING,
	ISR_CONNECTED,
	ISR_HPD_IO_GLITCH_COUNT,
	ISR_IRQ_HPD_PULSE_COUNT,
	ISR_HPD_REPLUG_COUNT,
};

struct msm_dp_display_private {
	int irq;

	unsigned int id;

	/* state variables */
	bool core_initialized;
	bool phy_initialized;
	bool audio_supported;
	/* Block asynchronous video tests while an HDR stream is pending or active. */
	bool video_test_blocked;
	bool stream_pm_active;
	bool stream_link_attempted;
	struct work_struct link_status_work;
	struct work_struct replug_work;

	/* Serializes HPD, stream and PSR operations while runtime active. */
	struct mutex plugged_lock;
	bool plugged;
	bool replug_pending;
	/* Protected by plugged_lock, including accesses from link_status_work. */
	bool link_failed;
	bool link_status_notified;

	struct drm_device *drm_dev;

	struct drm_dp_aux *aux;
	struct msm_dp_link    *link;
	struct msm_dp_panel   *panel;
	struct msm_dp_panel *mst_panels[DP_STREAM_MAX];
	struct msm_dp_ctrl    *ctrl;

	struct msm_dp msm_dp_display;

	/* wait for audio signaling */
	struct completion audio_comp;

	/* HPD IRQ handling */
	spinlock_t irq_thread_lock;
	u32 hpd_isr_status;

	bool wide_bus_supported;
	/* Maximum width of a compressed stream, 0 if DSC is not supported. */
	unsigned int dsc_max_width;

	struct msm_dp_audio *audio;

	void __iomem *ahb_base;
	size_t ahb_len;

	void __iomem *aux_base;
	size_t aux_len;

	void __iomem *link_base;
	size_t link_len;

	void __iomem *mst2link_base;
	size_t mst2link_len;

	void __iomem *mst3link_base;
	size_t mst3link_len;

	void __iomem *pixel_base[DP_STREAM_MAX];
	size_t pixel_len[DP_STREAM_MAX];
};

struct msm_dp_desc {
	phys_addr_t io_start;
	unsigned int id;
	bool wide_bus_supported;
};

static const struct msm_dp_desc msm_dp_desc_glymur[] = {
	{ .io_start = 0x0af54000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0af5c000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x0af64000, .id = MSM_DP_CONTROLLER_2, .wide_bus_supported = true },
	{ .io_start = 0x0af6c000, .id = MSM_DP_CONTROLLER_3, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sa8775p[] = {
	{ .io_start = 0x0af54000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0af5c000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x22154000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x2215c000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sdm845[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0 },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sc7180[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sc7280[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0aea0000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sc8180x[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0ae98000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x0ae9a000, .id = MSM_DP_CONTROLLER_2, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sc8280xp[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0ae98000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x0ae9a000, .id = MSM_DP_CONTROLLER_2, .wide_bus_supported = true },
	{ .io_start = 0x0aea0000, .id = MSM_DP_CONTROLLER_3, .wide_bus_supported = true },
	{ .io_start = 0x22090000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x22098000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x2209a000, .id = MSM_DP_CONTROLLER_2, .wide_bus_supported = true },
	{ .io_start = 0x220a0000, .id = MSM_DP_CONTROLLER_3, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_sm8650[] = {
	{ .io_start = 0x0af54000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{}
};

static const struct msm_dp_desc msm_dp_desc_x1e80100[] = {
	{ .io_start = 0x0ae90000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0ae98000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x0ae9a000, .id = MSM_DP_CONTROLLER_2, .wide_bus_supported = true },
	{ .io_start = 0x0aea0000, .id = MSM_DP_CONTROLLER_3, .wide_bus_supported = true },
	{}
};

static const struct of_device_id msm_dp_dt_match[] = {
	{ .compatible = "qcom,glymur-dp", .data = &msm_dp_desc_glymur },
	{ .compatible = "qcom,sa8775p-dp", .data = &msm_dp_desc_sa8775p },
	{ .compatible = "qcom,sc7180-dp", .data = &msm_dp_desc_sc7180 },
	{ .compatible = "qcom,sc7280-dp", .data = &msm_dp_desc_sc7280 },
	{ .compatible = "qcom,sc7280-edp", .data = &msm_dp_desc_sc7280 },
	{ .compatible = "qcom,sc8180x-dp", .data = &msm_dp_desc_sc8180x },
	{ .compatible = "qcom,sc8180x-edp", .data = &msm_dp_desc_sc8180x },
	{ .compatible = "qcom,sc8280xp-dp", .data = &msm_dp_desc_sc8280xp },
	{ .compatible = "qcom,sc8280xp-edp", .data = &msm_dp_desc_sc8280xp },
	{ .compatible = "qcom,sdm845-dp", .data = &msm_dp_desc_sdm845 },
	{ .compatible = "qcom,sm8350-dp", .data = &msm_dp_desc_sc7180 },
	{ .compatible = "qcom,sm8650-dp", .data = &msm_dp_desc_sm8650 },
	{ .compatible = "qcom,x1e80100-dp", .data = &msm_dp_desc_x1e80100 },
	{}
};
MODULE_DEVICE_TABLE(of, msm_dp_dt_match);

static struct msm_dp_display_private *dev_get_dp_display_private(struct device *dev)
{
	struct msm_dp *dp = dev_get_drvdata(dev);

	return container_of(dp, struct msm_dp_display_private, msm_dp_display);
}

void msm_dp_display_signal_audio_start(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	reinit_completion(&dp->audio_comp);
}

void msm_dp_display_signal_audio_complete(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	complete_all(&dp->audio_comp);
}

static void msm_dp_display_reset_link_status(struct msm_dp_display_private *dp)
{
	lockdep_assert_held(&dp->plugged_lock);

	dp->link_failed = false;
	dp->link_status_notified = false;
}

static void msm_dp_display_link_status_work(struct work_struct *work)
{
	struct msm_dp_display_private *dp = container_of(work,
			struct msm_dp_display_private, link_status_work);
	struct drm_connector *connector = dp->msm_dp_display.connector;
	bool notify;

	scoped_guard(mutex, &dp->plugged_lock) {
		/* Skip failures superseded before this work starts. */
		if (!dp->link_failed)
			return;

		notify = !dp->link_status_notified;
		dp->link_status_notified = true;
	}

	/* The helper takes connection_mutex, so drop plugged_lock first. */
	drm_connector_set_link_status_property(connector,
					       DRM_MODE_LINK_STATUS_BAD);

	/* fbdev can retry the modeset synchronously from this notification. */
	if (notify)
		drm_kms_helper_connector_hotplug_event(connector);
}

/*
 * Disable and enable again the SST stream of a sink coming back before
 * userspace disabled the stream. Return -ENOENT without a commit if the stream
 * is gone or no longer suits this.
 */
static int msm_dp_display_reset_sst(struct msm_dp_display_private *dp,
				    struct drm_modeset_acquire_ctx *ctx)
{
	struct msm_dp *display = &dp->msm_dp_display;
	struct drm_connector *connector = display->connector;
	struct drm_atomic_commit *state;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	int ret = -ENOENT;

	state = drm_atomic_commit_alloc(connector->dev);
	if (!state)
		return -ENOMEM;
	state->acquire_ctx = ctx;

	conn_state = drm_atomic_get_connector_state(state, connector);
	if (IS_ERR(conn_state)) {
		ret = PTR_ERR(conn_state);
		goto out;
	}
	if (!conn_state->crtc || conn_state->best_encoder != display->bridge->encoder ||
	    drm_connector_is_unregistered(connector))
		goto out;

	crtc_state = drm_atomic_get_crtc_state(state, conn_state->crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		goto out;
	}
	if (!crtc_state->active)
		goto out;

	/* Check the hardware state after locking the current route. */
	scoped_guard(mutex, &dp->plugged_lock) {
		if (!dp->replug_pending || !dp->plugged || !dp->link->link_caps_valid ||
		    !dp->link->sink_count || display->mst_active ||
		    display->active_stream_mask != BIT(DP_STREAM_0))
			goto out;
	}

	/* The bridge disable/enable callbacks take plugged_lock. */
	drm_dbg_dp(connector->dev, "resetting active CRTC after SST replug\n");
	conn_state->link_status = DRM_MODE_LINK_STATUS_GOOD;
	crtc_state->connectors_changed = true;

	/* Keep the planes and the other connectors of the CRTC in the commit. */
	ret = drm_atomic_add_affected_connectors(state, conn_state->crtc);
	if (ret)
		goto out;
	ret = drm_atomic_add_affected_planes(state, conn_state->crtc);
	if (ret)
		goto out;

	ret = drm_atomic_commit(state);
out:
	drm_atomic_commit_put(state);
	return ret;
}

static void msm_dp_display_replug_work(struct work_struct *work)
{
	struct msm_dp_display_private *dp = container_of(work,
			struct msm_dp_display_private, replug_work);
	struct drm_modeset_acquire_ctx ctx;
	int ret;

	drm_modeset_acquire_init(&ctx, 0);
	do {
		ret = msm_dp_display_reset_sst(dp, &ctx);
		if (ret != -EDEADLK)
			break;
		ret = drm_modeset_backoff(&ctx);
	} while (!ret);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);

	guard(mutex)(&dp->plugged_lock);
	/* A newer HPD edge may have queued another pass during the commit. */
	if (work_pending(work) || !dp->replug_pending)
		return;
	dp->replug_pending = false;
	if (ret) {
		drm_dbg_dp(dp->drm_dev, "SST replug modeset failed: %d\n", ret);
		dp->link_failed = true;
		schedule_work(&dp->link_status_work);
	}
}

static int msm_dp_display_bind(struct device *dev, struct device *master,
			   void *data)
{
	int rc = 0;
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_drm_private *priv = dev_get_drvdata(master);
	struct drm_device *drm = priv->dev;

	dp->msm_dp_display.drm_dev = drm;
	priv->kms->dp[dp->id] = &dp->msm_dp_display;

	dp->drm_dev = drm;
	dp->aux->drm_dev = drm;
	INIT_WORK(&dp->replug_work, msm_dp_display_replug_work);
	rc = msm_dp_aux_register(dp->aux);
	if (rc) {
		DRM_ERROR("DRM DP AUX register failed\n");
		goto end;
	}

	return 0;
end:
	return rc;
}

static void msm_dp_display_unbind(struct device *dev, struct device *master,
			      void *data)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_drm_private *priv = dev_get_drvdata(master);

	disable_work_sync(&dp->replug_work);
	cancel_work_sync(&dp->link_status_work);
	of_dp_aux_depopulate_bus(dp->aux);

	drm_dp_cec_unregister_connector(dp->aux);
	msm_dp_aux_unregister(dp->aux);
	dp->drm_dev = NULL;
	dp->aux->drm_dev = NULL;
	priv->kms->dp[dp->id] = NULL;
}

static const struct component_ops msm_dp_display_comp_ops = {
	.bind = msm_dp_display_bind,
	.unbind = msm_dp_display_unbind,
};

static int msm_dp_display_lttpr_init(struct msm_dp_display_private *dp, u8 *dpcd)
{
	int rc, lttpr_count;

	if (drm_dp_read_lttpr_common_caps(dp->aux, dpcd, dp->link->lttpr_common_caps))
		return 0;

	lttpr_count = drm_dp_lttpr_count(dp->link->lttpr_common_caps);
	rc = drm_dp_lttpr_init(dp->aux, lttpr_count);
	if (rc) {
		DRM_ERROR("failed to set LTTPRs transparency mode, rc=%d\n", rc);
		return 0;
	}

	return lttpr_count;
}

static void msm_dp_display_mst_enable(struct msm_dp_display_private *dp)
{
	struct msm_dp *msm_dp = &dp->msm_dp_display;
	int ret;

	/* Clear any pre-existing MST state before enabling MST. */
	ret = drm_dp_dpcd_write_byte(dp->aux, DP_MSTM_CTRL, 0);
	if (ret < 0) {
		DRM_ERROR("failed to clear DP_MSTM_CTRL, ret=%d\n", ret);
		return;
	}

	ret = drm_dp_dpcd_write_byte(dp->aux, DP_MSTM_CTRL,
				     DP_MST_EN | DP_UP_REQ_EN | DP_UPSTREAM_IS_SRC);
	if (ret < 0) {
		DRM_ERROR("sink MST enablement failed\n");
		return;
	}

	msm_dp->mst_active = true;
	msm_dp_mst_display_set_mgr_state(msm_dp, true);

	/* No MST stream sends the audio until one is enabled. */
	if (dp->audio) {
		dp->audio->stream_id = -1;
		dp->audio->mst = true;
	}
}

static int msm_dp_display_process_hpd_high(struct msm_dp_display_private *dp)
{
	struct drm_connector *connector = dp->msm_dp_display.connector;
	const struct drm_display_info *info = &connector->display_info;
	enum drm_dp_mst_mode mst_mode = DRM_DP_SST;
	int rc = 0;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	const struct drm_edid *drm_edid = NULL;

	if (dp->msm_dp_display.is_edp && dp->panel->caps_cached) {
		memcpy(dpcd, dp->panel->dpcd, sizeof(dpcd));
	} else {
		dp->link->link_caps_valid = false;
		rc = drm_dp_read_dpcd_caps(dp->aux, dpcd);
		if (rc)
			goto end;
	}

	/* Reapply the LTTPR mode even when receiver capabilities are cached. */
	dp->link->lttpr_count = msm_dp_display_lttpr_init(dp, dpcd);

	rc = msm_dp_panel_read_link_caps(dp->panel, connector);
	if (rc)
		goto end;

	if (msm_dp_get_mst_max_stream(&dp->msm_dp_display) > 1)
		mst_mode = drm_dp_read_mst_cap(dp->aux, dp->panel->dpcd);

	if (mst_mode != DRM_DP_MST) {
		drm_edid = drm_edid_read_ddc(connector, &dp->aux->ddc);
		drm_edid_connector_update(connector, drm_edid);

		if (drm_edid) {
			drm_dp_cec_attach(dp->aux,
					  connector->display_info.source_physical_address);
		} else {
			DRM_ERROR("panel edid read failed\n");
			drm_dp_cec_unset_edid(dp->aux);
			/* check edid read fail is due to unplug */
			if (!msm_dp_aux_is_link_connected(dp->aux))
				return -ETIMEDOUT;
		}
	}

	msm_dp_link_process_request(dp->link, connector, dp->panel->dpcd,
					 &dp->panel->desc);

	if (!dp->msm_dp_display.is_edp)
		drm_dp_set_subconnector_property(connector,
						 connector_status_connected,
						 dp->panel->dpcd,
						 dp->panel->downstream_ports);

	dp->msm_dp_display.psr_supported = dp->panel->psr_cap.version && psr_enabled;

	dp->audio_supported = info->has_audio;
	msm_dp_panel_handle_sink_request(dp->panel, drm_edid);

	/*
	 * set sink to normal operation mode -- D0
	 * before dpcd read
	 */
	msm_dp_link_psm_config(dp->link, &dp->link->link_caps, false);

	if (mst_mode == DRM_DP_MST)
		msm_dp_display_mst_enable(dp);

	msm_dp_link_reset_phy_params_vx_px(dp->link);

end:
	drm_edid_free(drm_edid);
	return rc;
}

/**
 * msm_dp_display_host_phy_init() - start up DP PHY
 * @dp: main display data structure
 *
 * Prepare DP PHY for the AUX transactions to succeed.
 *
 * Returns: 1 if this call initialized the PHY, 0 if it was already
 * initialized, or a negative error code on failure.
 */
static int msm_dp_display_host_phy_init(struct msm_dp_display_private *dp)
{
	int ret;

	drm_dbg_dp(dp->drm_dev, "type=%d core_init=%d phy_init=%d\n",
		dp->msm_dp_display.connector_type, dp->core_initialized,
		dp->phy_initialized);

	if (!dp->phy_initialized) {
		ret = msm_dp_ctrl_phy_init(dp->ctrl);
		if (ret)
			return ret;
		dp->phy_initialized = true;
		return 1;
	}

	return 0;
}

static void msm_dp_display_host_phy_exit(struct msm_dp_display_private *dp)
{
	drm_dbg_dp(dp->drm_dev, "type=%d core_init=%d phy_init=%d\n",
		dp->msm_dp_display.connector_type, dp->core_initialized,
		dp->phy_initialized);

	if (dp->phy_initialized) {
		msm_dp_ctrl_phy_exit(dp->ctrl);
		dp->phy_initialized = false;
	}
}

static void msm_dp_display_host_init(struct msm_dp_display_private *dp)
{
	drm_dbg_dp(dp->drm_dev, "type=%d core_init=%d phy_init=%d\n",
		dp->msm_dp_display.connector_type, dp->core_initialized,
		dp->phy_initialized);

	msm_dp_ctrl_core_clk_enable(dp->ctrl);
	msm_dp_ctrl_reset(dp->ctrl, dp->panel);
	msm_dp_ctrl_enable_irq(dp->ctrl);
	msm_dp_aux_init(dp->aux);
	dp->core_initialized = true;
}

static void msm_dp_display_host_deinit(struct msm_dp_display_private *dp)
{
	drm_dbg_dp(dp->drm_dev, "type=%d core_init=%d phy_init=%d\n",
		dp->msm_dp_display.connector_type, dp->core_initialized,
		dp->phy_initialized);

	msm_dp_ctrl_reset(dp->ctrl, dp->panel);
	msm_dp_ctrl_disable_irq(dp->ctrl);
	msm_dp_aux_deinit(dp->aux);
	msm_dp_ctrl_core_clk_disable(dp->ctrl);
	dp->core_initialized = false;
}

static int msm_dp_display_set_video_test_locked(struct msm_dp_display_private *dp,
						bool enable)
{
	lockdep_assert_held(&dp->plugged_lock);

	if (enable && dp->video_test_blocked)
		return -EBUSY;

	dp->panel->video_test = enable;
	return 0;
}

static void msm_dp_display_handle_video_request(struct msm_dp_display_private *dp)
{
	if (dp->link->sink_request & DP_TEST_LINK_VIDEO_PATTERN) {
		if (msm_dp_display_set_video_test_locked(dp, true))
			dp->link->test_response = DP_TEST_NAK;
		msm_dp_link_send_test_response(dp->link);
	}
}

static int msm_dp_display_handle_irq_hpd(struct msm_dp_display_private *dp)
{
	u32 sink_request = dp->link->sink_request;

	drm_dbg_dp(dp->drm_dev, "%d\n", sink_request);

	if (!dp->msm_dp_display.active_stream_mask)
		return 0;

	msm_dp_ctrl_handle_sink_request(dp->ctrl, dp->panel);

	if (sink_request & DP_TEST_LINK_VIDEO_PATTERN)
		msm_dp_display_handle_video_request(dp);

	return 0;
}

static int msm_dp_hpd_plug_handle(struct msm_dp_display_private *dp)
{
	int ret;
	struct platform_device *pdev = dp->msm_dp_display.pdev;
	bool was_plugged;

	drm_dbg_dp(dp->drm_dev, "Before, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (ret) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return ret;
	}

	mutex_lock(&dp->plugged_lock);
	was_plugged = dp->plugged;
	if (was_plugged && dp->link->link_caps_valid) {
		mutex_unlock(&dp->plugged_lock);
		pm_runtime_put_sync(&pdev->dev);
		return 0;
	}

	/* eDP calls this for every enable, including automatic retries. */
	if (!dp->msm_dp_display.is_edp && !was_plugged)
		msm_dp_display_reset_link_status(dp);

	msm_dp_aux_enable_xfers(dp->aux, true);

	ret = msm_dp_display_host_phy_init(dp);
	if (ret < 0) {
		msm_dp_aux_enable_xfers(dp->aux, false);
		mutex_unlock(&dp->plugged_lock);
		pm_runtime_put_sync(&pdev->dev);
		return ret;
	}

	ret = msm_dp_display_process_hpd_high(dp);

	if (!ret && !dp->msm_dp_display.is_edp &&
	    dp->msm_dp_display.active_stream_mask && !was_plugged) {
		/* A surviving SST stream needs its bridge enable sequence again. */
		if (!dp->msm_dp_display.mst_active && dp->link->link_caps_valid &&
		    dp->msm_dp_display.active_stream_mask == BIT(DP_STREAM_0) &&
		    dp->link->sink_count) {
			dp->replug_pending = true;
			queue_work(system_freezable_wq, &dp->replug_work);
		} else {
			dp->link_failed = true;
			schedule_work(&dp->link_status_work);
		}
	}

	drm_dbg_dp(dp->drm_dev, "After, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	if (!was_plugged)
		dp->plugged = true;
	mutex_unlock(&dp->plugged_lock);

	if (was_plugged)
		pm_runtime_put_sync(&pdev->dev);

	return ret;
};

static void msm_dp_display_handle_plugged_change(struct msm_dp *msm_dp_display,
		bool plugged)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display,
			struct msm_dp_display_private, msm_dp_display);

	/* notify audio subsystem only if sink supports audio */
	if (dp->audio_supported)
		drm_connector_hdmi_audio_plugged_notify(msm_dp_display->connector,
							plugged);
}

bool msm_dp_display_is_plugged(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display,
			  struct msm_dp_display_private, msm_dp_display);

	return READ_ONCE(dp->plugged);
}

static int msm_dp_hpd_unplug_handle(struct msm_dp_display_private *dp)
{
	struct platform_device *pdev = dp->msm_dp_display.pdev;
	bool was_plugged;

	mutex_lock(&dp->plugged_lock);
	was_plugged = dp->plugged;
	dp->replug_pending = false;

	if (!dp->msm_dp_display.is_edp)
		msm_dp_display_reset_link_status(dp);

	dp->panel->video_test = false;

	/* Disable MST while AUX transfers and the PHY are still available. */
	if (dp->msm_dp_display.mst_active) {
		msm_dp_mst_display_set_mgr_state(&dp->msm_dp_display, false);
		dp->msm_dp_display.mst_active = false;
	}

	drm_dp_cec_unset_edid(dp->aux);
	msm_dp_aux_enable_xfers(dp->aux, false);

	drm_dbg_dp(dp->drm_dev, "Before, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	/* eDP uses this path for power-down, not a change of sink. */
	if (!dp->msm_dp_display.is_edp) {
		dp->link->link_caps_valid = false;
		dp->panel->caps_cached = false;
		drm_edid_connector_update(dp->msm_dp_display.connector, NULL);
	}

	/* triggered by irq_hdp with sink_count = 0 */
	if (dp->link->sink_count == 0 && !dp->msm_dp_display.active_stream_mask)
		msm_dp_display_host_phy_exit(dp);

	/*
	 * We don't need separate work for disconnect as
	 * connect/attention interrupts are disabled
	 */
	if (!dp->msm_dp_display.is_edp)
		drm_dp_set_subconnector_property(dp->msm_dp_display.connector,
						 connector_status_disconnected,
						 dp->panel->dpcd,
						 dp->panel->downstream_ports);

	/* signal the disconnect event early to ensure proper teardown */
	msm_dp_display_handle_plugged_change(&dp->msm_dp_display, false);

	drm_dbg_dp(dp->drm_dev, "After, type=%d, sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	dp->plugged = false;
	mutex_unlock(&dp->plugged_lock);

	if (was_plugged)
		pm_runtime_put_sync(&pdev->dev);

	return 0;
}

static int msm_dp_irq_hpd_handle(struct msm_dp_display_private *dp)
{
	u32 sink_request;
	int rc = 0;
	int phy_ret;

	guard(mutex)(&dp->plugged_lock);

	/* irq_hpd can happen at either connected or disconnected state */
	drm_dbg_dp(dp->drm_dev, "Before, type=%d, sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	/*
	 * AUX goes through the PHY, which is down while a plugged sink has no
	 * stream, e.g. after DPMS off. Every AUX transfer would then time out.
	 */
	phy_ret = msm_dp_display_host_phy_init(dp);
	if (phy_ret < 0)
		return phy_ret;

	if (dp->msm_dp_display.mst_active) {
		msm_dp_mst_display_hpd_irq(&dp->msm_dp_display);
		return 0;
	}

	/* check for any test request issued by sink */
	rc = msm_dp_link_process_request(dp->link, dp->msm_dp_display.connector,
					 dp->panel->dpcd, &dp->panel->desc);
	if (!rc) {
		sink_request = dp->link->sink_request;
		drm_dbg_dp(dp->drm_dev, "sink_request=%d\n", sink_request);
		if (sink_request & DS_PORT_STATUS_CHANGED) {
			msm_dp_display_reset_link_status(dp);
			rc = msm_dp_display_process_hpd_high(dp);
		} else {
			rc = msm_dp_display_handle_irq_hpd(dp);
		}
	}
	drm_dp_cec_irq(dp->aux);

	if (dp->audio_supported) {
		dp->audio->bw_code = drm_dp_link_rate_to_bw_code(dp->link->link_params.rate);
		dp->audio->lane_count = dp->link->link_params.num_lanes;
		msm_dp_audio_restore(&dp->msm_dp_display);
	}

	/* Leave the PHY as it was if no link came up meanwhile. */
	if (phy_ret > 0 && !dp->msm_dp_display.active_stream_mask &&
	    !dp->msm_dp_display.link_ready)
		msm_dp_display_host_phy_exit(dp);

	drm_dbg_dp(dp->drm_dev, "After, type=%d, sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	return rc;
}

struct msm_dp_panel *msm_dp_display_get_panel(struct msm_dp *msm_dp_display,
					      enum msm_dp_stream_id stream_id)
{
	struct msm_dp_display_private *dp;
	struct msm_dp_panel *dp_panel;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (stream_id >= msm_dp_ctrl_get_stream_cnt(dp->ctrl)) {
		DRM_ERROR("invalid stream_id %d\n", stream_id);
		return NULL;
	}

	if (dp->mst_panels[stream_id])
		return dp->mst_panels[stream_id];

	dp_panel = msm_dp_panel_get(&dp->msm_dp_display.pdev->dev, dp->aux, dp->link,
				    dp->link_base, dp->mst2link_base, dp->mst3link_base,
				    dp->pixel_base[stream_id]);

	if (IS_ERR(dp_panel)) {
		DRM_ERROR("failed to initialize panel\n");
		return NULL;
	}

	dp_panel->stream_id = stream_id;
	dp->mst_panels[stream_id] = dp_panel;

	return dp_panel;
}

static void msm_dp_display_deinit_sub_modules(struct msm_dp_display_private *dp)
{
	msm_dp_audio_put(dp->audio);
	msm_dp_aux_put(dp->aux);
}

static int msm_dp_init_sub_modules(struct msm_dp_display_private *dp)
{
	int rc = 0;
	struct device *dev = &dp->msm_dp_display.pdev->dev;
	struct phy *phy;

	phy = devm_phy_get(dev, "dp");
	if (IS_ERR(phy))
		return PTR_ERR(phy);

	rc = phy_set_mode_ext(phy, PHY_MODE_DP,
			      dp->msm_dp_display.is_edp ? PHY_SUBMODE_EDP : PHY_SUBMODE_DP);
	if (rc) {
		DRM_ERROR("failed to set phy submode, rc = %d\n", rc);
		goto error;
	}

	dp->aux = msm_dp_aux_get(dev, phy, dp->msm_dp_display.is_edp, dp->aux_base);
	if (IS_ERR(dp->aux)) {
		rc = PTR_ERR(dp->aux);
		DRM_ERROR("failed to initialize aux, rc = %d\n", rc);
		dp->aux = NULL;
		goto error;
	}

	dp->link = msm_dp_link_get(dev, dp->aux);
	if (IS_ERR(dp->link)) {
		rc = PTR_ERR(dp->link);
		DRM_ERROR("failed to initialize link, rc = %d\n", rc);
		dp->link = NULL;
		goto error_link;
	}

	dp->panel = msm_dp_panel_get(dev, dp->aux, dp->link, dp->link_base,
				     dp->mst2link_base, dp->mst3link_base, dp->pixel_base[0]);
	if (IS_ERR(dp->panel)) {
		rc = PTR_ERR(dp->panel);
		DRM_ERROR("failed to initialize panel, rc = %d\n", rc);
		dp->panel = NULL;
		goto error_link;
	}

	dp->ctrl = msm_dp_ctrl_get(dev, dp->link, dp->aux,
			       phy, dp->ahb_base, dp->link_base,
			       dp->mst2link_base, dp->mst3link_base);
	if (IS_ERR(dp->ctrl)) {
		rc = PTR_ERR(dp->ctrl);
		DRM_ERROR("failed to initialize ctrl, rc = %d\n", rc);
		dp->ctrl = NULL;
		goto error_link;
	}

	dp->audio = msm_dp_audio_get(dp->msm_dp_display.pdev, dp->link_base);
	if (IS_ERR(dp->audio)) {
		rc = PTR_ERR(dp->audio);
		pr_err("failed to initialize audio, rc = %d\n", rc);
		dp->audio = NULL;
		goto error_link;
	}

	return rc;

error_link:
	msm_dp_aux_put(dp->aux);
error:
	return rc;
}

static int msm_dp_display_set_mode(struct msm_dp *msm_dp_display,
				   const struct drm_display_mode *adjusted_mode,
				   struct msm_dp_panel *msm_dp_panel,
				   const struct msm_dp_bridge_state *state,
				   const struct msm_dp_bridge_state *old_state)
{
	struct msm_dp_display_private *dp;
	u32 bpp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&dp->plugged_lock);

	dp->video_test_blocked = state->hdr_enabled;

	/* A checked HDR modeset supersedes any intervening video test request. */
	if (state->hdr_enabled)
		msm_dp_panel->video_test = false;

	/* The depth of a compressed stream cannot be changed for a test. */
	if (msm_dp_panel->video_test && !state->dsc_enabled)
		bpp = msm_dp_link_bit_depth_to_bpp(dp->link->test_video.test_bit_depth);
	else
		bpp = state->bpp;

	/* The PPS and compression settings are latched by a peripheral flush. */
	msm_dp_panel->sdp_needs_flush = old_state->vsc_enabled || state->vsc_enabled ||
		old_state->hdr_enabled || state->hdr_enabled ||
		old_state->dsc_enabled || state->dsc_enabled;
	msm_dp_panel_init_panel_info(msm_dp_panel, adjusted_mode, bpp ? bpp : 24);
	msm_dp_panel->msm_dp_mode.out_fmt_is_yuv_420 = state->yuv420;
	msm_dp_panel->msm_dp_mode.fec_enabled = state->fec_enabled;
	msm_dp_panel->msm_dp_mode.dsc_enabled = state->dsc_enabled;
	if (state->dsc_enabled)
		msm_dp_panel->msm_dp_mode.dsc = state->dsc;

	/* populate wide_bus_support to different layers */
	dp->ctrl->wide_bus_en =
		msm_dp_panel->msm_dp_mode.out_fmt_is_yuv_420 ? false : dp->wide_bus_supported;
	return 0;
}

/*
 * Check whether a mode can be sent in YCbCr 4:2:0. The connector reports
 * whether the controller and the bridges after it can carry the format.
 * The sink has to accept the pixel encoding from a VSC SDP and, behind a
 * branch device, the downstream port has to pass YCbCr 4:2:0 through.
 */
static bool msm_dp_display_yuv420_supported(struct msm_dp_display_private *dp,
					    const struct drm_connector *connector,
					    const struct drm_display_mode *mode)
{
	const struct msm_dp_panel *panel = dp->panel;

	lockdep_assert_held(&dp->plugged_lock);

	if (!connector->ycbcr_420_allowed ||
	    !drm_mode_is_420(&connector->display_info, mode))
		return false;

	if (!dp->link->vsc_sdp_supported)
		return false;

	return !drm_dp_is_branch(panel->dpcd) ||
	       drm_dp_downstream_420_passthrough(panel->dpcd,
						 panel->downstream_ports);
}

/*
 * Check whether a mode can be compressed for a device with the DSC
 * capabilities @dsc_dpcd, reached through a link that carries FEC if @fec.
 */
static bool msm_dp_display_dsc_supported(struct msm_dp_display_private *dp,
					 const struct drm_display_info *info,
					 const struct drm_display_mode *mode,
					 const u8 *dsc_dpcd, bool fec)
{
	lockdep_assert_held(&dp->plugged_lock);

	/*
	 * The DTO and the DPU interface timings are only set up for a
	 * compressed stream transferred on a wide bus.
	 */
	if (!dp->dsc_max_width || !dp->wide_bus_supported ||
	    dp->panel->hw_revision < DP_HW_VERSION_1_2)
		return false;

	if (dp->panel->video_test || mode->hdisplay > dp->dsc_max_width ||
	    drm_mode_is_420_only(info, mode))
		return false;

	if (!drm_dp_sink_supports_dsc(dsc_dpcd))
		return false;

	/* FEC is mandatory to transfer a compressed stream over DP. */
	return dp->msm_dp_display.is_edp || fec;
}

/* Use the deepest component depth that the decompressing device supports. */
static int msm_dp_display_compute_dsc(struct msm_dp_display_private *dp,
				      struct drm_dsc_config *dsc,
				      const struct drm_display_info *info,
				      const struct drm_display_mode *mode,
				      const u8 *dsc_dpcd, unsigned int max_bpc)
{
	static const unsigned int bpcs[] = { 10, 8 };
	unsigned int i;
	int ret = -EOPNOTSUPP;

	max_bpc = min(info->bpc ? info->bpc : 8, max_bpc);

	for (i = 0; i < ARRAY_SIZE(bpcs); i++) {
		if (bpcs[i] > max_bpc)
			continue;

		ret = msm_dp_panel_dsc_compute_config(dsc_dpcd, mode, bpcs[i],
						      dp->msm_dp_display.is_edp,
						      dsc);
		if (ret)
			continue;

		drm_dbg_dp(dp->drm_dev,
			   "DSC: %ux%u %u bpc, %u slices of %ux%u, DSC v1.%u\n",
			   mode->hdisplay, mode->vdisplay, bpcs[i],
			   dsc->slice_count, dsc->slice_width,
			   dsc->slice_height, dsc->dsc_version_minor);
		return 0;
	}

	return ret;
}

static bool msm_dp_display_sst_dsc_supported(struct msm_dp_display_private *dp,
					     const struct drm_display_info *info,
					     const struct drm_display_mode *mode)
{
	const struct msm_dp_panel *panel = dp->panel;

	return !dp->msm_dp_display.mst_active &&
	       msm_dp_display_dsc_supported(dp, info, mode, panel->dsc_dpcd,
					    drm_dp_sink_supports_fec(panel->fec_cap));
}

static int msm_dp_display_compute_sst_dsc(struct msm_dp_display_private *dp,
					  struct msm_dp_bridge_state *state,
					  const struct drm_display_info *info,
					  const struct drm_display_mode *mode,
					  unsigned int max_bpc)
{
	bool is_edp = dp->msm_dp_display.is_edp;
	int ret;

	if (!msm_dp_display_sst_dsc_supported(dp, info, mode))
		return -EOPNOTSUPP;

	ret = msm_dp_display_compute_dsc(dp, &state->dsc, info, mode,
					 dp->panel->dsc_dpcd, max_bpc);
	if (ret)
		return ret;

	if (!msm_dp_utils_dsc_link_fits(mode->clock, mode->hdisplay,
					state->dsc.slice_count,
					state->dsc.bits_per_pixel,
					state->link_rate, state->num_lanes,
					!is_edp))
		return -ENOSPC;

	state->dsc_enabled = true;
	state->fec_enabled = !is_edp;

	return 0;
}

/**
 * msm_dp_display_mst_compute_dsc() - compute the compression of an MST stream
 * @msm_dp_display: the DP controller
 * @state: the state of the stream, with the FEC state of the link
 * @conn_state: the state of the MST connector
 * @mode: the mode of the stream
 * @dsc_dpcd: the DSC capabilities of the device decompressing the stream
 *
 * Compute the DSC configuration of an MST stream, without checking whether
 * it fits the time slots available on the link.
 *
 * Returns: 0 on success, with the configuration in @state->dsc, or a
 * negative error code if the stream cannot be compressed.
 */
int msm_dp_display_mst_compute_dsc(struct msm_dp *msm_dp_display,
				   struct msm_dp_bridge_state *state,
				   const struct drm_connector_state *conn_state,
				   const struct drm_display_mode *mode,
				   const u8 *dsc_dpcd)
{
	const struct drm_display_info *info = &conn_state->connector->display_info;
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&dp->plugged_lock);

	if (!msm_dp_display_dsc_supported(dp, info, mode, dsc_dpcd,
					  state->fec_enabled))
		return -EOPNOTSUPP;

	return msm_dp_display_compute_dsc(dp, &state->dsc, info, mode, dsc_dpcd,
					  conn_state->max_requested_bpc ?: 8);
}

static bool msm_dp_display_dsc_mode_valid(struct msm_dp_display_private *dp,
					  const struct drm_display_info *info,
					  const struct drm_display_mode *mode)
{
	const struct msm_dp_link_info *link_info = &dp->link->link_caps;
	struct drm_dsc_config dsc;

	if (!msm_dp_display_sst_dsc_supported(dp, info, mode))
		return false;

	/* Every DSC sink supports 8 bpc input. */
	if (msm_dp_panel_dsc_compute_config(dp->panel->dsc_dpcd, mode, 8,
					    dp->msm_dp_display.is_edp, &dsc))
		return false;

	return msm_dp_utils_dsc_link_fits(mode->clock, mode->hdisplay,
					  dsc.slice_count, dsc.bits_per_pixel,
					  link_info->rate, link_info->num_lanes,
					  !dp->msm_dp_display.is_edp);
}

/*
 * Check whether a mode fits the pixel clock of the controller and the
 * bandwidth of the link, sent in YCbCr 4:2:0 if @yuv420 is set, or in RGB,
 * possibly compressed, otherwise.
 */
static enum drm_mode_status
msm_dp_display_mode_valid_format(struct msm_dp_display_private *dp,
				 const struct drm_display_info *info,
				 const struct drm_display_mode *mode,
				 bool yuv420)
{
	const u32 num_components = 3, default_bpp = 24;
	const struct msm_dp_link_info *link_info = &dp->link->link_caps;
	u32 mode_rate_khz, supported_rate_khz, mode_bpp;
	int mode_pclk_khz = mode->clock;
	int link_pclk_khz;

	link_pclk_khz = yuv420 ? mode_pclk_khz / 2 : mode_pclk_khz;

	if (yuv420 || dp->wide_bus_supported)
		mode_pclk_khz /= 2;

	if (mode_pclk_khz > DP_MAX_PIXEL_CLK_KHZ)
		return MODE_CLOCK_HIGH;

	mode_bpp = info->bpc * num_components;
	if (!mode_bpp)
		mode_bpp = default_bpp;

	mode_bpp = msm_dp_panel_get_mode_bpp(dp->panel, mode_bpp, link_pclk_khz);

	mode_rate_khz = link_pclk_khz * mode_bpp;
	supported_rate_khz = link_info->num_lanes * link_info->rate * 8;

	/* A YCbCr 4:2:0 stream is never compressed. */
	if (mode_rate_khz > supported_rate_khz &&
	    (yuv420 || !msm_dp_display_dsc_mode_valid(dp, info, mode)))
		return MODE_BAD;

	return MODE_OK;
}

/*
 * Send a mode in YCbCr 4:2:0 if the sink only accepts it in that format, or
 * if the sink also accepts it in YCbCr 4:2:0 and the mode does not fit the
 * controller or the link in RGB, even compressed.
 */
static bool msm_dp_display_use_yuv420(struct msm_dp_display_private *dp,
				      const struct drm_display_info *info,
				      const struct drm_display_mode *mode)
{
	if (drm_mode_is_420_only(info, mode))
		return true;

	return drm_mode_is_420_also(info, mode) &&
	       msm_dp_display_mode_valid_format(dp, info, mode, false) != MODE_OK;
}

int msm_dp_display_atomic_check(struct msm_dp *msm_dp_display,
				struct msm_dp_bridge_state *state,
				const struct drm_display_mode *mode,
				const struct drm_connector_state *conn_state,
				bool allow_dsc)
{
	const struct drm_display_info *info = &conn_state->connector->display_info;
	struct msm_dp_display_private *dp;
	unsigned int clock = mode->clock;
	unsigned int max_bpc = conn_state->max_requested_bpc ?: 8;
	int bpp, ret;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&dp->plugged_lock);

	state->dsc_enabled = false;
	state->fec_enabled = false;

	if (!dp->link->link_caps_valid)
		return -EINVAL;

	state->link_rate = dp->link->link_caps.rate;
	state->num_lanes = dp->link->link_caps.num_lanes;

	ret = msm_dp_utils_pack_hdr_sdp(conn_state, &state->hdr_sdp);
	if (ret)
		return ret;

	state->hdr_enabled = !!conn_state->hdr_output_metadata;
	if (state->hdr_enabled && dp->panel->hw_revision < DP_HW_VERSION_1_0)
		return -EINVAL;

	state->yuv420 = msm_dp_display_use_yuv420(dp, info, mode);
	if (state->yuv420 &&
	    !msm_dp_display_yuv420_supported(dp, conn_state->connector, mode))
		return -EINVAL;

	bpp = msm_dp_utils_select_bpp(info->bpc, max_bpc,
				      clock, dp->link->link_caps.rate,
				      dp->link->link_caps.num_lanes,
				      state->yuv420);

	/*
	 * Only compress the stream when it does not fit the link otherwise,
	 * but prefer compression to a reduced component depth. A YCbCr 4:2:0
	 * stream is never compressed.
	 */
	if (allow_dsc && !state->yuv420 && bpp < 24 &&
	    !msm_dp_display_compute_sst_dsc(dp, state, info, mode, max_bpc))
		bpp = state->dsc.bits_per_component * 3;

	if (bpp < 0)
		return bpp;

	state->bpp = bpp;
	state->colorspace = conn_state->colorspace;
	state->vsc_enabled = state->yuv420 ||
			     state->colorspace != DRM_MODE_COLORIMETRY_DEFAULT ||
			     state->hdr_enabled;
	if (!state->vsc_enabled)
		return 0;

	if (dp->link->link_caps_valid && !dp->link->vsc_sdp_supported)
		return -EINVAL;

	return msm_dp_utils_pack_vsc_sdp(&state->vsc_sdp, state->colorspace,
					bpp / 3, state->yuv420);
}

static int msm_dp_display_prepare(struct msm_dp_display_private *dp)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;
	int rc;

	if (dp->stream_pm_active)
		return 0;

	if (msm_dp_display->is_edp) {
		rc = msm_dp_hpd_plug_handle(dp);
		if (rc)
			return rc;
	}

	rc = pm_runtime_resume_and_get(&msm_dp_display->pdev->dev);
	if (rc) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return rc;
	}

	dp->stream_pm_active = true;

	return 0;
}

static int msm_dp_display_prepare_link_locked(struct msm_dp_display_private *dp,
					      struct msm_dp_panel *panel,
					      const struct msm_dp_bridge_state *state)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;
	int rc = 0;
	bool force_link_train = false;

	drm_dbg_dp(dp->drm_dev, "sink_count=%d\n", dp->link->sink_count);

	lockdep_assert_held(&dp->plugged_lock);

	if (msm_dp_display->link_ready)
		return 0;

	if (state->vsc_enabled && !dp->link->vsc_sdp_supported)
		return -EINVAL;

	if (dp->link->sink_count == 0)
		return -ENOTCONN;

	if (!msm_dp_display->active_stream_mask) {
		rc = msm_dp_display_host_phy_init(dp);
		if (rc < 0)
			return rc;

		dp->stream_link_attempted = true;
		rc = msm_dp_ctrl_on_link(dp->ctrl, panel, msm_dp_display->mst_active);
		if (rc) {
			DRM_ERROR("Failed link training (rc=%d)\n", rc);
			return rc;
		}
	}

	rc = msm_dp_ctrl_prepare_stream_on(dp->ctrl, panel, force_link_train);
	if (!rc)
		msm_dp_display->link_ready = true;

	return rc;
}

static int msm_dp_display_enable(struct msm_dp_display_private *dp,
				 struct msm_dp_panel *msm_dp_panel,
				 const struct msm_dp_bridge_state *state,
				 const struct msm_dp_mst_slot_info *slots)
{
	int rc = 0;
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	lockdep_assert_held(&dp->plugged_lock);

	drm_dbg_dp(dp->drm_dev, "sink_count=%d\n", dp->link->sink_count);

	rc = msm_dp_ctrl_on_stream(dp->ctrl, msm_dp_panel, state,
				   msm_dp_display->mst_active, slots);
	if (!rc)
		msm_dp_display->active_stream_mask |= BIT(msm_dp_panel->stream_id);

	return rc;
}

static int msm_dp_display_post_enable(struct msm_dp *msm_dp_display,
				      const struct msm_dp_bridge_state *state)
{
	struct msm_dp_display_private *dp;
	u32 rate;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	lockdep_assert_held(&dp->plugged_lock);

	rate = dp->link->link_params.rate;

	if (dp->audio) {
		dp->audio->stream_id = DP_STREAM_0;
		dp->audio->mst = false;
	}

	if (dp->audio_supported) {
		dp->audio->bw_code = drm_dp_link_rate_to_bw_code(rate);
		dp->audio->lane_count = dp->link->link_params.num_lanes;
	}

	/* signal the connect event late to synchronize video and display */
	msm_dp_display_handle_plugged_change(msm_dp_display, true);

	/* a stream left open across the disable never issues a new prepare */
	if (msm_dp_display->audio_restore_pending) {
		msm_dp_display->audio_restore_pending = false;
		msm_dp_display->audio_enabled = true;
		msm_dp_audio_restore(msm_dp_display);
	}

	if (msm_dp_display->psr_supported)
		msm_dp_ctrl_config_psr(dp->ctrl, dp->panel, !state->vsc_enabled);

	return 0;
}

/* Wait for the audio to stop, once the sink has been reported unplugged. */
static void msm_dp_display_audio_wait_disable(struct msm_dp_display_private *dp)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	if (msm_dp_display->audio_enabled &&
	    !wait_for_completion_timeout(&dp->audio_comp, HZ * 5)) {
		DRM_ERROR("audio comp timeout\n");
		/* the PCM is still open, no new prepare will come */
		msm_dp_display->audio_restore_pending = true;
	}

	msm_dp_display->audio_enabled = false;
}

static void msm_dp_display_audio_notify_disable(struct msm_dp_display_private *dp)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	/* signal the disconnect event only if audio was enabled */
	if (msm_dp_display->audio_enabled)
		msm_dp_display_handle_plugged_change(msm_dp_display, false);

	msm_dp_display_audio_wait_disable(dp);
}

/*
 * The audio codec of the controller is registered with its SST connector,
 * which reports the ELD of the MST sink receiving the audio meanwhile.
 */
static void msm_dp_display_set_audio_eld(struct msm_dp *msm_dp_display,
					 struct drm_connector *connector)
{
	struct drm_connector *audio_connector = msm_dp_display->connector;
	u8 eld[MAX_ELD_BYTES] = {};

	if (connector) {
		mutex_lock(&connector->eld_mutex);
		memcpy(eld, connector->eld, sizeof(eld));
		mutex_unlock(&connector->eld_mutex);
	}

	mutex_lock(&audio_connector->eld_mutex);
	memcpy(audio_connector->eld, eld, sizeof(eld));
	mutex_unlock(&audio_connector->eld_mutex);
}

/*
 * The controller sends a single audio stream, with one of the first two MST
 * streams. Send it with the stream of @panel, unless another stream already
 * sends it or the sink of the stream does not support audio.
 */
static void msm_dp_display_mst_audio_attach(struct msm_dp *msm_dp_display,
					    struct msm_dp_panel *panel,
					    struct drm_connector *connector)
{
	struct msm_dp_display_private *dp;
	struct msm_dp_audio *audio;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	audio = dp->audio;

	guard(mutex)(&dp->plugged_lock);

	if (!audio || (audio->mst && audio->stream_id >= 0) ||
	    panel->stream_id > DP_STREAM_1 ||
	    !(msm_dp_display->active_stream_mask & BIT(panel->stream_id)) ||
	    !connector->display_info.has_audio)
		return;

	audio->stream_id = panel->stream_id;
	audio->mst = true;
	audio->bw_code = drm_dp_link_rate_to_bw_code(dp->link->link_params.rate);
	audio->lane_count = dp->link->link_params.num_lanes;

	drm_dbg_dp(dp->drm_dev, "[MST] audio sent with stream %d\n", audio->stream_id);

	msm_dp_display_set_audio_eld(msm_dp_display, connector);
	drm_connector_hdmi_audio_plugged_notify(msm_dp_display->connector, true);

	/* a stream left open across the disable never issues a new prepare */
	if (msm_dp_display->audio_restore_pending) {
		msm_dp_display->audio_restore_pending = false;
		msm_dp_display->audio_enabled = true;
		msm_dp_audio_restore(msm_dp_display);
	}
}

/*
 * Stop sending the audio with its MST stream. Unless @wait, the PCM is left
 * open, to be prepared again for the stream sending the audio next.
 */
static void msm_dp_display_mst_audio_stop(struct msm_dp_display_private *dp,
					  bool wait)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;
	struct msm_dp_audio *audio = dp->audio;

	drm_connector_hdmi_audio_plugged_notify(msm_dp_display->connector, false);

	if (wait) {
		msm_dp_display_audio_wait_disable(dp);
	} else if (msm_dp_display->audio_enabled) {
		msm_dp_display->audio_restore_pending = true;
		msm_dp_display->audio_enabled = false;
	}

	scoped_guard(mutex, &dp->plugged_lock) {
		if (msm_dp_display->active_stream_mask & BIT(audio->stream_id))
			msm_dp_audio_disable_sdp(audio);
		audio->stream_id = -1;
	}

	msm_dp_display_set_audio_eld(msm_dp_display, NULL);
}

/* Stop sending the audio with the MST stream of @panel, if it sends it. */
static void msm_dp_display_mst_audio_detach(struct msm_dp_display_private *dp,
					    struct msm_dp_panel *panel)
{
	struct msm_dp_audio *audio = dp->audio;

	if (!audio || !audio->mst || audio->stream_id != panel->stream_id)
		return;

	msm_dp_display_mst_audio_stop(dp, true);
}

/**
 * msm_dp_display_mst_audio_select() - send the audio with an MST stream
 * @msm_dp_display: the DP controller
 * @panel: the panel of the enabled MST stream to send the audio with, or NULL
 * @ports: the MST ports of the enabled streams which can send the audio
 *
 * Move the audio to the stream of @panel, restarting the open PCM, and report
 * the MST ports the audio can be sent to.
 */
void msm_dp_display_mst_audio_select(struct msm_dp *msm_dp_display,
				     struct msm_dp_panel *panel, u32 ports)
{
	struct msm_dp_display_private *dp;
	struct msm_dp_audio *audio;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	audio = dp->audio;

	if (!audio || !audio->mst)
		return;

	drm_connector_hdmi_audio_dp_mst_plugged_notify(msm_dp_display->connector,
						       ports);

	if (audio->stream_id >= 0) {
		if (panel && panel->stream_id == audio->stream_id)
			return;

		msm_dp_display_mst_audio_stop(dp, false);
	}

	if (panel)
		msm_dp_display_mst_audio_attach(msm_dp_display, panel,
						panel->connector);
}

static int msm_dp_display_disable(struct msm_dp_display_private *dp,
				  struct msm_dp_panel *msm_dp_panel)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	lockdep_assert_held(&dp->plugged_lock);

	dp->video_test_blocked = false;
	dp->replug_pending = false;

	if (!(msm_dp_display->active_stream_mask & BIT(msm_dp_panel->stream_id)))
		return 0;

	msm_dp_display->active_stream_mask &= ~BIT(msm_dp_panel->stream_id);

	msm_dp_panel_disable_vsc_sdp(msm_dp_panel);
	msm_dp_panel_disable_hdr_sdp(msm_dp_panel);

	msm_dp_ctrl_off_pixel_clk(dp->ctrl, msm_dp_panel->stream_id);

	drm_dbg_dp(dp->drm_dev, "sink count: %d\n", dp->link->sink_count);
	return 0;
}

/**
 * msm_dp_display_mode_valid - callback to determine if specified mode is valid
 * @dp: Pointer to dp display structure
 * @connector: the connector the mode is validated for
 * @mode: Pointer to drm mode structure
 * Returns: Validity status for specified mode
 */
enum drm_mode_status msm_dp_display_mode_valid(struct msm_dp *dp,
					       const struct drm_connector *connector,
					       const struct drm_display_mode *mode)
{
	struct msm_dp_display_private *msm_dp_display;
	const struct drm_display_info *info;
	bool is_yuv_420;

	if (!dp || !mode->clock || !connector) {
		DRM_ERROR("invalid params\n");
		return -EINVAL;
	}

	info = &connector->display_info;
	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);
	guard(mutex)(&msm_dp_display->plugged_lock);

	is_yuv_420 = msm_dp_display_use_yuv420(msm_dp_display, info, mode);
	if (is_yuv_420 &&
	    !msm_dp_display_yuv420_supported(msm_dp_display, connector, mode))
		return MODE_NO_420;

	return msm_dp_display_mode_valid_format(msm_dp_display, info, mode,
						is_yuv_420);
}

int msm_dp_display_get_modes(struct msm_dp *dp)
{
	struct msm_dp_display_private *msm_dp_display;

	if (!dp) {
		DRM_ERROR("invalid params\n");
		return 0;
	}

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	return drm_edid_connector_add_modes(msm_dp_display->panel->connector);
}

bool msm_dp_display_check_video_test(struct msm_dp *dp)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&msm_dp_display->plugged_lock);

	return msm_dp_display->panel->video_test;
}

int msm_dp_display_set_video_test(struct msm_dp *dp, bool enable)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&msm_dp_display->plugged_lock);

	return msm_dp_display_set_video_test_locked(msm_dp_display, enable);
}

void msm_dp_snapshot(struct msm_disp_state *disp_state, struct msm_dp *dp)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	/*
	 * if we are reading registers we need the link clocks to be on
	 * however till DP cable is connected this will not happen as we
	 * do not know the resolution to power up with. Hence check the
	 * active stream state before dumping DP registers to avoid crash due
	 * to unclocked access
	 */
	if (!dp->active_stream_mask)
		return;

	msm_disp_snapshot_add_block(disp_state, msm_dp_display->ahb_len,
				    msm_dp_display->ahb_base, "dp_ahb");
	msm_disp_snapshot_add_block(disp_state, msm_dp_display->aux_len,
				    msm_dp_display->aux_base, "dp_aux");
	msm_disp_snapshot_add_block(disp_state, msm_dp_display->link_len,
				    msm_dp_display->link_base, "dp_link");
	if (msm_dp_display->mst2link_base)
		msm_disp_snapshot_add_block(disp_state, msm_dp_display->mst2link_len,
					    msm_dp_display->mst2link_base, "dp_mst2link");
	if (msm_dp_display->mst3link_base)
		msm_disp_snapshot_add_block(disp_state, msm_dp_display->mst3link_len,
					    msm_dp_display->mst3link_base, "dp_mst3link");

	for (int i = 0; i < DP_STREAM_MAX; i++) {
		if (!msm_dp_ctrl_stream_clks_on(msm_dp_display->ctrl, i))
			continue;
		msm_disp_snapshot_add_block(disp_state, msm_dp_display->pixel_len[i],
					    msm_dp_display->pixel_base[i], "dp_p%d", i);
	}
}

void msm_dp_display_set_psr(struct msm_dp *msm_dp_display, bool enter)
{
	struct msm_dp_display_private *dp;

	if (!msm_dp_display) {
		DRM_ERROR("invalid params\n");
		return;
	}

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	guard(mutex)(&dp->plugged_lock);

	msm_dp_ctrl_set_psr(dp->ctrl, dp->panel, enter);
}

enum drm_connector_status msm_edp_bridge_detect(struct drm_bridge *bridge,
						struct drm_connector *connector)
{
	struct msm_dp *display = to_dp_bridge(bridge)->msm_dp_display;
	struct msm_dp_display_private *dp = container_of(display,
			struct msm_dp_display_private, msm_dp_display);
	struct drm_panel *panel;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	bool prepared;
	int ret;

	/* The fixed panel's bandwidth capabilities survive power cycles. */
	scoped_guard(mutex, &dp->plugged_lock) {
		if (dp->link->link_caps_valid)
			return connector_status_connected;
	}

	/* Discovery precedes the first modeset; do not power up in atomic check. */
	panel = of_drm_find_panel(display->next_bridge->of_node);
	if (IS_ERR(panel))
		return connector_status_unknown;

	ret = pm_runtime_resume_and_get(&display->pdev->dev);
	if (ret < 0)
		goto put_panel;

	prepared = panel->prepared;
	if (!prepared)
		drm_panel_prepare(panel);
	if (!panel->prepared) {
		ret = -EIO;
		goto put_pm;
	}

	scoped_guard(mutex, &dp->plugged_lock) {
		ret = drm_dp_read_dpcd_caps(dp->aux, dpcd);
		if (!ret) {
			dp->link->lttpr_count = msm_dp_display_lttpr_init(dp, dpcd);
			ret = msm_dp_panel_read_link_caps(dp->panel, connector);
		}
	}

	if (!prepared)
		drm_panel_unprepare(panel);
put_pm:
	pm_runtime_put_sync(&display->pdev->dev);
put_panel:
	drm_panel_put(panel);
	if (ret < 0)
		drm_dbg_dp(dp->drm_dev, "eDP capability discovery failed: %d\n", ret);

	/* A failed AUX access does not mean the fixed panel was disconnected. */
	return connector_status_connected;
}

/**
 * msm_dp_bridge_detect - callback to determine if connector is connected
 *
 * @bridge: Pointer to drm bridge structure
 * @connector: Pointer to drm connector structure
 *
 * Returns: where there is a display connected to the DPTX (returning
 * disconnected for branch devices without DP Sinks being connected).
 */
enum drm_connector_status msm_dp_bridge_detect(struct drm_bridge *bridge,
					       struct drm_connector *connector)
{
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(bridge);
	struct msm_dp *dp = msm_dp_bridge->msm_dp_display;
	int status = connector_status_disconnected;
	struct msm_dp_display_private *priv;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	struct drm_dp_desc desc;
	bool phy_deinit;
	bool was_plugged;
	int put_count = 0;
	int ret;

	dp = to_dp_bridge(bridge)->msm_dp_display;

	priv = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	ret = pm_runtime_resume_and_get(&dp->pdev->dev);
	if (ret) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return status;
	}

	mutex_lock(&priv->plugged_lock);
	was_plugged = priv->plugged;

	if (dp->mst_active) {
		put_count = 1;
		goto unlock;
	}

	ret = msm_dp_display_host_phy_init(priv);
	if (ret < 0) {
		put_count = 1;
		goto unlock;
	}
	phy_deinit = ret;

	msm_dp_aux_enable_xfers(priv->aux, true);

	ret = msm_dp_aux_is_link_connected(priv->aux);
	DRM_DEBUG_DP("aux link status: %x\n", ret);
	if (!priv->plugged && !ret) {
		DRM_DEBUG_DP("aux not connected\n");
		priv->plugged = false;
		goto end;
	}

	ret = drm_dp_read_dpcd_caps(priv->aux, dpcd);
	if (ret) {
		DRM_DEBUG_DP("failed to read caps\n");
		priv->plugged = false;
		goto end;
	}

	ret = drm_dp_read_desc(priv->aux, &desc, drm_dp_is_branch(dpcd));
	if (ret) {
		DRM_DEBUG_DP("failed to read desc\n");
		priv->plugged = false;
		goto end;
	}

	status = connector_status_connected;
	priv->plugged = true;

	if (drm_dp_read_sink_count_cap(connector, dpcd, &desc)) {
		int sink_count = drm_dp_read_sink_count(priv->aux);

		drm_dbg_dp(dp->drm_dev, "sink_count = %d\n", sink_count);

		if (sink_count <= 0)
			status = connector_status_disconnected;
	}

	/* Mark SST connector as disconnected in DP boot-up case. */
	if (msm_dp_get_mst_max_stream(dp) > 1 &&
	    drm_dp_read_mst_cap(priv->aux, dpcd) == DRM_DP_MST)
		status = connector_status_disconnected;

end:
	/*
	 * Hold detect()'s own reference for the duration of the call, and
	 * maintain exactly one runtime PM reference for priv->plugged == true.
	 */
	if (!priv->plugged) {
		/*
		 * Probing re-enabled the transfers. Without a sink they would
		 * only run into timeouts, e.g. when the link of the removed
		 * sink is torn down while the PHY is still up.
		 */
		msm_dp_aux_enable_xfers(priv->aux, false);
		if (phy_deinit)
			msm_dp_display_host_phy_exit(priv);

		put_count = was_plugged ? 2 : 1;
	} else {
		put_count = was_plugged ? 1 : 0;
	}
unlock:
	mutex_unlock(&priv->plugged_lock);

	while (put_count--)
		pm_runtime_put_sync(&dp->pdev->dev);

	return status;
}

static irqreturn_t msm_dp_display_irq_handler(int irq, void *dev_id)
{
	struct msm_dp_display_private *dp = dev_id;
	u32 hpd_isr_status;
	unsigned long flags;
	irqreturn_t ret = IRQ_NONE;
	bool hpd_irq_pending;

	hpd_isr_status = msm_dp_aux_get_hpd_intr_status(dp->aux);
	hpd_irq_pending = hpd_isr_status & DP_DP_HPD_INT_MASK;

	if (hpd_irq_pending) {
		drm_dbg_dp(dp->drm_dev, "type=%d isr=0x%x\n",
			dp->msm_dp_display.connector_type, hpd_isr_status);

		spin_lock_irqsave(&dp->irq_thread_lock, flags);
		dp->hpd_isr_status |= hpd_isr_status;
		spin_unlock_irqrestore(&dp->irq_thread_lock, flags);
	}

	/* DP controller isr */
	ret |= msm_dp_ctrl_isr(dp->ctrl, dp->panel);

	return hpd_irq_pending ? IRQ_WAKE_THREAD : ret;
}

static irqreturn_t msm_dp_display_irq_thread(int irq, void *dev_id)
{
	struct msm_dp_display_private *dp = dev_id;
	irqreturn_t ret = IRQ_NONE;
	unsigned long flags;
	u32 hpd_isr_status;
	bool was_plugged;

	spin_lock_irqsave(&dp->irq_thread_lock, flags);
	hpd_isr_status = dp->hpd_isr_status;
	dp->hpd_isr_status = 0;
	spin_unlock_irqrestore(&dp->irq_thread_lock, flags);

	was_plugged = dp->plugged;

	/* notify only on actual state transitions */
	if (hpd_isr_status & DP_DP_HPD_UNPLUG_INT_MASK && was_plugged)
		drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
				      connector_status_disconnected);

	if (hpd_isr_status & DP_DP_HPD_PLUG_INT_MASK && !was_plugged)
		drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
				      connector_status_connected);

	/*
	 * A replug is a sink that went away and came back before the controller
	 * could report the two edges apart. What sits behind the connector may
	 * not be what was there before, so retire the old sink and announce the
	 * new one rather than assume nothing happened.
	 */
	if (hpd_isr_status & DP_DP_HPD_REPLUG_INT_MASK) {
		if (was_plugged)
			drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
					      connector_status_disconnected);

		drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
				      connector_status_connected);
	}

	/* Do not access a link torn down by an unplug latched after an IRQ. */
	if ((hpd_isr_status & DP_DP_IRQ_HPD_INT_MASK) &&
	    (!(hpd_isr_status & DP_DP_HPD_UNPLUG_INT_MASK) ||
	     (hpd_isr_status & DP_DP_HPD_PLUG_INT_MASK)))
		drm_bridge_hpd_notify_extra(dp->msm_dp_display.bridge,
					    connector_status_connected,
					    DRM_CONNECTOR_DP_IRQ_HPD);

	ret = IRQ_HANDLED;

	return ret;
}

static int msm_dp_display_request_irq(struct msm_dp_display_private *dp)
{
	int rc = 0;
	struct platform_device *pdev = dp->msm_dp_display.pdev;

	dp->irq = platform_get_irq(pdev, 0);
	if (dp->irq < 0) {
		DRM_ERROR("failed to get irq\n");
		return dp->irq;
	}

	spin_lock_init(&dp->irq_thread_lock);
	irq_set_status_flags(dp->irq, IRQ_NOAUTOEN);
	rc = devm_request_threaded_irq(&pdev->dev, dp->irq,
				       msm_dp_display_irq_handler,
				       msm_dp_display_irq_thread,
				       IRQ_TYPE_LEVEL_HIGH,
				       "dp_display_isr", dp);

	if (rc < 0) {
		DRM_ERROR("failed to request IRQ%u: %d\n",
				dp->irq, rc);
		return rc;
	}

	return 0;
}

static const struct msm_dp_desc *msm_dp_display_get_desc(struct platform_device *pdev)
{
	const struct msm_dp_desc *descs = of_device_get_match_data(&pdev->dev);
	struct resource *res;
	int i;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return NULL;

	for (i = 0; i < descs[i].io_start; i++) {
		if (descs[i].io_start == res->start)
			return &descs[i];
	}

	dev_err(&pdev->dev, "unknown displayport instance\n");
	return NULL;
}

static int msm_dp_display_probe_tail(struct device *dev)
{
	struct msm_dp *dp = dev_get_drvdata(dev);
	int ret;

	/*
	 * External bridges are mandatory for eDP interfaces: one has to
	 * provide at least an eDP panel (which gets wrapped into panel-bridge).
	 *
	 * For DisplayPort interfaces external bridges are optional, so
	 * silently ignore an error if one is not present (-ENODEV).
	 */
	dp->next_bridge = devm_drm_of_get_bridge(&dp->pdev->dev, dp->pdev->dev.of_node, 1, 0);
	if (IS_ERR(dp->next_bridge)) {
		ret = PTR_ERR(dp->next_bridge);
		dp->next_bridge = NULL;
		if (dp->is_edp || ret != -ENODEV)
			return ret;
	}

	ret = component_add(dev, &msm_dp_display_comp_ops);
	if (ret)
		DRM_ERROR("component add failed, rc=%d\n", ret);

	return ret;
}

static int msm_dp_auxbus_done_probe(struct drm_dp_aux *aux)
{
	return msm_dp_display_probe_tail(aux->dev);
}

static int msm_dp_display_get_connector_type(struct platform_device *pdev,
					 const struct msm_dp_desc *desc)
{
	struct device_node *node = pdev->dev.of_node;
	struct device_node *aux_bus = of_get_child_by_name(node, "aux-bus");
	struct device_node *panel = of_get_child_by_name(aux_bus, "panel");
	int connector_type;

	if (panel)
		connector_type = DRM_MODE_CONNECTOR_eDP;
	else
		connector_type = DRM_MODE_SUBCONNECTOR_DisplayPort;

	of_node_put(panel);
	of_node_put(aux_bus);

	return connector_type;
}

static void __iomem *msm_dp_ioremap(struct platform_device *pdev, int idx, size_t *len)
{
	struct resource *res;
	void __iomem *base;

	base = devm_platform_get_and_ioremap_resource(pdev, idx, &res);
	if (!IS_ERR(base))
		*len = resource_size(res);

	return base;
}

static void __iomem *msm_dp_ioremap_optional(struct platform_device *pdev,
					     int idx, size_t *len)
{
	struct resource *res;
	void __iomem *base;

	if (len)
		*len = 0;

	res = platform_get_resource(pdev, IORESOURCE_MEM, idx);
	if (!res)
		return NULL;

	base = devm_ioremap_resource(&pdev->dev, res);
	if (!IS_ERR(base))
		*len = resource_size(res);

	return base;
}

#define DP_DEFAULT_AHB_OFFSET	0x0000
#define DP_DEFAULT_AHB_SIZE	0x0200
#define DP_DEFAULT_AUX_OFFSET	0x0200
#define DP_DEFAULT_AUX_SIZE	0x0200
#define DP_DEFAULT_LINK_OFFSET	0x0400
#define DP_DEFAULT_LINK_SIZE	0x0C00
#define DP_DEFAULT_P0_OFFSET	0x1000
#define DP_DEFAULT_P0_SIZE	0x0400

static int msm_dp_display_get_io(struct msm_dp_display_private *display)
{
	struct platform_device *pdev = display->msm_dp_display.pdev;
	int i;

	display->ahb_base = msm_dp_ioremap(pdev, 0, &display->ahb_len);
	if (IS_ERR(display->ahb_base))
		return PTR_ERR(display->ahb_base);

	display->aux_base = msm_dp_ioremap(pdev, 1, &display->aux_len);
	if (IS_ERR(display->aux_base)) {
		if (display->aux_base != ERR_PTR(-EINVAL)) {
			DRM_ERROR("unable to remap aux region: %pe\n", display->aux_base);
			return PTR_ERR(display->aux_base);
		}

		/*
		 * The initial binding had a single reg, but in order to
		 * support variation in the sub-region sizes this was split.
		 * msm_dp_ioremap() will fail with -EINVAL here if only a single
		 * reg is specified, so fill in the sub-region offsets and
		 * lengths based on this single region.
		 */
		if (display->ahb_len < DP_DEFAULT_P0_OFFSET + DP_DEFAULT_P0_SIZE) {
			DRM_ERROR("legacy memory region not large enough\n");
			return -EINVAL;
		}

		display->ahb_len = DP_DEFAULT_AHB_SIZE;
		display->aux_base = display->ahb_base + DP_DEFAULT_AUX_OFFSET;
		display->aux_len = DP_DEFAULT_AUX_SIZE;
		display->link_base = display->ahb_base + DP_DEFAULT_LINK_OFFSET;
		display->link_len = DP_DEFAULT_LINK_SIZE;
		display->pixel_base[0] = display->ahb_base + DP_DEFAULT_P0_OFFSET;
		display->pixel_len[DP_STREAM_0] = DP_DEFAULT_P0_SIZE;

		return 0;
	}

	display->link_base = msm_dp_ioremap(pdev, 2, &display->link_len);
	if (IS_ERR(display->link_base)) {
		DRM_ERROR("unable to remap link region: %pe\n", display->link_base);
		return PTR_ERR(display->link_base);
	}

	display->pixel_base[0] = msm_dp_ioremap(pdev, 3,
					  &display->pixel_len[DP_STREAM_0]);
	if (IS_ERR(display->pixel_base[0]))
		return PTR_ERR(display->pixel_base[0]);

	for (i = DP_STREAM_1; i < DP_STREAM_MAX; i++) {
		display->pixel_base[i] = msm_dp_ioremap_optional(pdev, i + 3,
							   &display->pixel_len[i]);
		if (IS_ERR(display->pixel_base[i]))
			return PTR_ERR(display->pixel_base[i]);
		if (!display->pixel_base[i])
			break;
	}

	display->mst2link_base = msm_dp_ioremap_optional(pdev, 7, &display->mst2link_len);
	if (IS_ERR(display->mst2link_base))
		return PTR_ERR(display->mst2link_base);

	display->mst3link_base = msm_dp_ioremap_optional(pdev, 8, &display->mst3link_len);
	if (IS_ERR(display->mst3link_base))
		return PTR_ERR(display->mst3link_base);

	return 0;
}

int msm_dp_get_mst_max_stream(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	return msm_dp_display->max_streams ?: msm_dp_ctrl_get_stream_cnt(dp->ctrl);
}

void msm_dp_set_mst_max_stream(struct msm_dp *dp, unsigned int max_streams)
{
	dp->max_streams = max_streams;
}

int msm_dp_mst_register(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	return msm_dp_mst_mgr_init(msm_dp_display, dp->link,
				   msm_dp_get_mst_max_stream(msm_dp_display), dp->aux);
}

void msm_dp_mst_unregister(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	if (!msm_dp_display->msm_dp_mst)
		return;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	/* HPD is disabled by drm_kms_helper_poll_fini() before KMS teardown. */
	synchronize_irq(dp->irq);
	msm_dp_mst_mgr_destroy(msm_dp_display);
}

static int msm_dp_display_probe(struct platform_device *pdev)
{
	int rc = 0;
	struct msm_dp_display_private *dp;
	const struct msm_dp_desc *desc;

	if (!pdev || !pdev->dev.of_node) {
		DRM_ERROR("pdev not found\n");
		return -ENODEV;
	}

	dp = devm_kzalloc(&pdev->dev, sizeof(*dp), GFP_KERNEL);
	if (!dp)
		return -ENOMEM;

	desc = msm_dp_display_get_desc(pdev);
	if (!desc)
		return -EINVAL;

	dp->msm_dp_display.pdev = pdev;
	dp->id = desc->id;
	dp->msm_dp_display.connector_type = msm_dp_display_get_connector_type(pdev, desc);
	dp->wide_bus_supported = desc->wide_bus_supported;
	dp->msm_dp_display.is_edp =
		(dp->msm_dp_display.connector_type == DRM_MODE_CONNECTOR_eDP);
	dp->hpd_isr_status = 0;

	mutex_init(&dp->plugged_lock);
	INIT_WORK(&dp->link_status_work, msm_dp_display_link_status_work);

	rc = msm_dp_display_get_io(dp);
	if (rc)
		return rc;

	rc = msm_dp_init_sub_modules(dp);
	if (rc) {
		DRM_ERROR("init sub module failed\n");
		return -EPROBE_DEFER;
	}

	/* Store DP audio handle inside DP display */
	dp->msm_dp_display.msm_dp_audio = dp->audio;

	init_completion(&dp->audio_comp);

	platform_set_drvdata(pdev, &dp->msm_dp_display);

	rc = devm_pm_runtime_enable(&pdev->dev);
	if (rc)
		goto err;

	rc = msm_dp_display_request_irq(dp);
	if (rc)
		goto err;

	if (dp->msm_dp_display.is_edp) {
		rc = devm_of_dp_aux_populate_bus(dp->aux, msm_dp_auxbus_done_probe);
		if (rc) {
			DRM_ERROR("eDP auxbus population failed, rc=%d\n", rc);
			goto err;
		}
	} else {
		rc = msm_dp_display_probe_tail(&pdev->dev);
		if (rc)
			goto err;
	}

	return rc;

err:
	msm_dp_display_deinit_sub_modules(dp);
	return rc;
}

static void msm_dp_display_remove(struct platform_device *pdev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(&pdev->dev);

	component_del(&pdev->dev, &msm_dp_display_comp_ops);
	msm_dp_display_deinit_sub_modules(dp);
	platform_set_drvdata(pdev, NULL);
}

static int msm_dp_pm_runtime_suspend(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);

	disable_irq(dp->irq);

	if (dp->msm_dp_display.is_edp) {
		msm_dp_display_host_phy_exit(dp);
		msm_dp_aux_hpd_disable(dp->aux);
	}
	msm_dp_display_host_deinit(dp);

	return 0;
}

static int msm_dp_pm_runtime_resume(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	int ret;

	/*
	 * for eDP, host cotroller, HPD block and PHY are enabled here
	 * but with HPD irq disabled
	 *
	 * for DP, only host controller is enabled here.
	 * HPD block is enabled at msm_dp_bridge_hpd_enable()
	 * PHY will be enabled at plugin handler later
	 */
	msm_dp_display_host_init(dp);
	if (dp->msm_dp_display.is_edp) {
		msm_dp_aux_hpd_enable(dp->aux);
		ret = msm_dp_display_host_phy_init(dp);
		if (ret < 0) {
			msm_dp_aux_hpd_disable(dp->aux);
			msm_dp_display_host_deinit(dp);
			return ret;
		}
	}

	enable_irq(dp->irq);
	return 0;
}

static int msm_dp_pm_resume(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_dp *display = &dp->msm_dp_display;
	int ret;

	ret = pm_runtime_force_resume(dev);
	if (ret || !display->mst_active)
		return ret;

	scoped_guard(mutex, &dp->plugged_lock) {
		ret = msm_dp_display_host_phy_init(dp);
		if (ret >= 0) {
			msm_dp_aux_enable_xfers(dp->aux, true);
			ret = msm_dp_panel_read_link_caps(dp->panel, display->connector);
		}
	}

	if (ret >= 0)
		ret = msm_dp_mst_resume(display);
	if (ret < 0) {
		/* The hub may have disappeared while the system was asleep. */
		msm_dp_hpd_unplug_handle(dp);
		drm_kms_helper_hotplug_event(display->drm_dev);
	}

	return 0;
}

static int msm_dp_pm_suspend(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_dp *display = &dp->msm_dp_display;
	int ret;

	if (display->mst_active) {
		scoped_guard(mutex, &dp->plugged_lock) {
			ret = msm_dp_display_host_phy_init(dp);
			if (ret < 0)
				return ret;
			msm_dp_aux_enable_xfers(dp->aux, true);
		}
		/* Drain sideband workers before taking AUX and the PHY down. */
		msm_dp_mst_suspend(display);
		msm_dp_display_unprepare(display);
		scoped_guard(mutex, &dp->plugged_lock) {
			msm_dp_aux_enable_xfers(dp->aux, false);
			msm_dp_display_host_phy_exit(dp);
		}
	}

	ret = pm_runtime_force_suspend(dev);
	if (ret && display->mst_active)
		msm_dp_pm_resume(dev);

	return ret;
}

static const struct dev_pm_ops msm_dp_pm_ops = {
	SET_RUNTIME_PM_OPS(msm_dp_pm_runtime_suspend, msm_dp_pm_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(msm_dp_pm_suspend, msm_dp_pm_resume)
};

static struct platform_driver msm_dp_display_driver = {
	.probe  = msm_dp_display_probe,
	.remove = msm_dp_display_remove,
	.driver = {
		.name = "msm-dp-display",
		.of_match_table = msm_dp_dt_match,
		.suppress_bind_attrs = true,
		.pm = &msm_dp_pm_ops,
	},
	/* Apply clock parents after PHY is fully initialized */
	.driver_managed_clk_defaults = true,
};

int __init msm_dp_register(void)
{
	int ret;

	ret = platform_driver_register(&msm_dp_display_driver);
	if (ret)
		DRM_ERROR("Dp display driver register failed");

	return ret;
}

void __exit msm_dp_unregister(void)
{
	platform_driver_unregister(&msm_dp_display_driver);
}

bool msm_dp_needs_periph_flush(const struct msm_dp *msm_dp_display,
			       const struct drm_display_mode *mode,
			       unsigned int stream_id, bool mst)
{
	struct msm_dp_display_private *dp = container_of(msm_dp_display,
					struct msm_dp_display_private, msm_dp_display);

	struct msm_dp_panel *panel = mst ? dp->mst_panels[stream_id] : dp->panel;

	return panel && panel->sdp_needs_flush;
}

bool msm_dp_wide_bus_available(const struct msm_dp *msm_dp_display,
			       unsigned int stream_id, bool mst)
{
	struct msm_dp_display_private *dp;
	struct msm_dp_panel *panel;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	panel = mst ? dp->mst_panels[stream_id] : dp->panel;
	if (!panel || panel->msm_dp_mode.out_fmt_is_yuv_420)
		return false;

	return dp->wide_bus_supported;
}

/* Get the state of the SST stream in @state, if the commit contains it. */
static struct msm_dp_bridge_state *
msm_dp_get_stream_state(struct msm_dp *msm_dp_display, struct drm_atomic_commit *state)
{
	struct drm_bridge_state *bridge_state;

	if (!msm_dp_display->bridge)
		return NULL;

	bridge_state = drm_atomic_get_new_bridge_state(state, msm_dp_display->bridge);
	if (!bridge_state)
		return NULL;

	return to_dp_bridge_state(bridge_state);
}

/**
 * msm_dp_get_dsc_config() - get the DSC configuration of the SST stream
 * @msm_dp_display: the DP controller
 * @state: the atomic commit
 *
 * Returns: the DSC configuration computed for the SST stream in @state, or
 * NULL if the stream is not compressed. The configuration is part of the
 * bridge state and is only valid for the lifetime of @state.
 */
struct drm_dsc_config *msm_dp_get_dsc_config(struct msm_dp *msm_dp_display,
					     struct drm_atomic_commit *state)
{
	struct msm_dp_bridge_state *dp_state;

	dp_state = msm_dp_get_stream_state(msm_dp_display, state);

	return dp_state && dp_state->dsc_enabled ? &dp_state->dsc : NULL;
}

/**
 * msm_dp_is_yuv420_enabled() - check whether the SST stream uses YCbCr 4:2:0
 * @msm_dp_display: the DP controller
 * @state: the atomic commit
 *
 * Returns: true if the SST stream in @state is sent in YCbCr 4:2:0.
 */
bool msm_dp_is_yuv420_enabled(struct msm_dp *msm_dp_display,
			      struct drm_atomic_commit *state)
{
	const struct msm_dp_bridge_state *dp_state;

	dp_state = msm_dp_get_stream_state(msm_dp_display, state);

	return dp_state && dp_state->yuv420;
}

void msm_dp_display_debugfs_init(struct msm_dp *msm_dp_display, struct dentry *root, bool is_edp)
{
	struct msm_dp_display_private *dp;
	struct device *dev;
	int rc;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	dev = &dp->msm_dp_display.pdev->dev;

	rc = msm_dp_debug_init(dev, dp->panel, dp->link, msm_dp_display, root, is_edp);
	if (rc)
		DRM_ERROR("failed to initialize debug, rc = %d\n", rc);
}

int msm_dp_modeset_init(struct msm_dp *msm_dp_display, struct drm_device *dev,
			struct drm_encoder *encoder, bool yuv_supported,
			unsigned int dsc_max_width)
{
	struct msm_dp_display_private *msm_dp_priv;
	int ret;

	msm_dp_display->drm_dev = dev;

	msm_dp_priv = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	msm_dp_priv->dsc_max_width = dsc_max_width;

	ret = msm_dp_bridge_init(msm_dp_display, dev, encoder, yuv_supported);
	if (ret) {
		DRM_DEV_ERROR(dev->dev,
			"failed to create dp bridge: %d\n", ret);
		return ret;
	}

	msm_dp_display->connector = msm_dp_drm_connector_init(msm_dp_display, encoder);
	if (IS_ERR(msm_dp_display->connector)) {
		ret = PTR_ERR(msm_dp_display->connector);
		DRM_DEV_ERROR(dev->dev,
			"failed to create dp connector: %d\n", ret);
		msm_dp_display->connector = NULL;
		return ret;
	}

	msm_dp_priv->panel->connector = msm_dp_display->connector;
	drm_dp_cec_register_connector(msm_dp_priv->aux, msm_dp_display->connector);

	return 0;
}

int msm_dp_display_set_mode_helper(struct msm_dp *msm_dp_display,
				   struct drm_atomic_commit *state,
				   struct drm_encoder *encoder,
				   struct msm_dp_panel *panel,
				   const struct msm_dp_bridge_state *dp_state)
{
	struct drm_crtc *crtc = drm_atomic_get_new_crtc_for_encoder(state, encoder);
	struct msm_dp_bridge_state old_state = {};
	struct drm_crtc_state *crtc_state;

	if (!crtc)
		return 0;
	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);

	return msm_dp_display_set_mode(msm_dp_display, &crtc_state->adjusted_mode,
				       panel, dp_state, &old_state);
}

int msm_dp_display_prepare_link(struct msm_dp *msm_dp_display,
				struct msm_dp_panel *panel,
				const struct msm_dp_bridge_state *state)
{
	struct msm_dp_display_private *dp = container_of(msm_dp_display,
				struct msm_dp_display_private, msm_dp_display);
	int ret;

	if (msm_dp_display->link_ready)
		return 0;

	ret = msm_dp_display_prepare(dp);
	if (ret)
		return ret;

	guard(mutex)(&dp->plugged_lock);
	return msm_dp_display_prepare_link_locked(dp, panel, state);
}

int msm_dp_display_enable_helper(struct msm_dp *msm_dp_display,
				 struct msm_dp_panel *panel,
				 const struct msm_dp_mst_slot_info *slots,
				 const struct msm_dp_bridge_state *state)
{
	struct msm_dp_display_private *dp = container_of(msm_dp_display,
				struct msm_dp_display_private, msm_dp_display);
	int ret;

	guard(mutex)(&dp->plugged_lock);
	if (!msm_dp_display->link_ready)
		return -ENOLINK;

	ret = msm_dp_display_enable(dp, panel, state, slots);
	if (ret)
		DRM_ERROR("DP display enable failed, rc=%d\n", ret);

	return ret;
}

void msm_dp_display_atomic_pre_enable(struct msm_dp *msm_dp_display,
				      struct drm_atomic_commit *state)
{
	struct msm_dp_display_private *dp;
	struct drm_crtc *crtc;
	struct drm_crtc_state *crtc_state;
	struct drm_bridge_state *bridge_state, *old_bridge_state;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	crtc = drm_atomic_get_new_crtc_for_encoder(state, msm_dp_display->bridge->encoder);
	if (!crtc)
		return;
	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	bridge_state = drm_atomic_get_new_bridge_state(state, msm_dp_display->bridge);
	old_bridge_state = drm_atomic_get_old_bridge_state(state, msm_dp_display->bridge);

	/*
	 * The DPU encoder's .atomic_enable() reads the mode's YUV420 / wide bus
	 * state and runs before the bridge's .atomic_enable(), so the mode must
	 * be programmed here, in .atomic_pre_enable().
	 */
	msm_dp_display_set_mode(msm_dp_display, &crtc_state->adjusted_mode, dp->panel,
				to_dp_bridge_state(bridge_state),
				to_dp_bridge_state(old_bridge_state));
}

void msm_dp_display_unprepare(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp = container_of(msm_dp_display,
				struct msm_dp_display_private, msm_dp_display);

	scoped_guard(mutex, &dp->plugged_lock) {
		if (msm_dp_display->active_stream_mask)
			return;
		if (dp->stream_link_attempted) {
			/* dongle is still connected but sinks are disconnected */
			if (dp->link->sink_count == 0)
				msm_dp_link_psm_config(dp->link, &dp->link->link_caps, true);

			msm_dp_ctrl_off_link(dp->ctrl, dp->panel);
			dp->stream_link_attempted = false;
			msm_dp_display->link_ready = false;

			/* Keep AUX available for an attached branch with no streams. */
			if (dp->plugged && !msm_dp_display->is_edp &&
			    (!dp->link->sink_count || msm_dp_display->mst_active))
				msm_dp_ctrl_reinit_phy(dp->ctrl);
			else if (!msm_dp_display->mst_active || !dp->plugged)
				msm_dp_display_host_phy_exit(dp);
		}
	}

	if (dp->stream_pm_active) {
		pm_runtime_put_sync(&msm_dp_display->pdev->dev);
		dp->stream_pm_active = false;
	}

	drm_dbg_dp(dp->drm_dev, "type=%d Done\n", msm_dp_display->connector_type);
}

void msm_dp_display_atomic_enable(struct msm_dp *msm_dp_display,
				  struct drm_atomic_commit *state)
{
	struct drm_bridge_state *bridge_state;
	const struct msm_dp_bridge_state *dp_state;
	int rc = 0;
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	bridge_state = drm_atomic_get_new_bridge_state(state, msm_dp_display->bridge);
	dp_state = to_dp_bridge_state(bridge_state);

	rc = msm_dp_display_prepare(dp);
	if (rc)
		goto err_prepare;

	mutex_lock(&dp->plugged_lock);

	rc = msm_dp_display_prepare_link_locked(dp, dp->panel, dp_state);
	if (rc) {
		DRM_ERROR("DP display prepare failed, rc=%d\n", rc);
		goto err;
	}

	rc = msm_dp_display_enable(dp, dp->panel, dp_state, NULL);
	if (rc) {
		DRM_ERROR("DP display enable failed, rc=%d\n", rc);
		goto err;
	}

	rc = msm_dp_display_post_enable(msm_dp_display, dp_state);
	if (rc) {
		DRM_ERROR("DP display post enable failed, rc=%d\n", rc);
		goto err;
	}

	msm_dp_display_reset_link_status(dp);
	dp->replug_pending = false;
	mutex_unlock(&dp->plugged_lock);

	drm_dbg_dp(msm_dp_display->drm_dev, "type=%d Done\n", msm_dp_display->connector_type);
	return;

err:
	/*
	 * Do not tear down the DP PHY or drop stream_pm_active here while the
	 * DPU video interface is still enabled; .atomic_post_disable() will
	 * run msm_dp_display_unprepare() after the DPU encoder stops its INTF.
	 */
	if (msm_dp_display->active_stream_mask) {
		msm_dp_panel_disable_vsc_sdp(dp->panel);
		msm_dp_panel_disable_hdr_sdp(dp->panel);
		msm_dp_ctrl_off_pixel_clk(dp->ctrl, dp->panel->stream_id);
		msm_dp_ctrl_off_link(dp->ctrl, dp->panel);
		msm_dp_display->active_stream_mask = false;
	}
	mutex_unlock(&dp->plugged_lock);
err_prepare:
	scoped_guard(mutex, &dp->plugged_lock) {
		dp->video_test_blocked = false;
		dp->link_failed = true;
		/* Keep reporting BAD, but notify only once until recovery. */
		schedule_work(&dp->link_status_work);
	}
}

void msm_dp_display_disable_helper(struct msm_dp *dp,
				   struct msm_dp_panel *panel,
				   const struct msm_dp_mst_slot_info *slots)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	guard(mutex)(&msm_dp_display->plugged_lock);

	/*
	 * If .atomic_enable() bailed out - link training failure is the common
	 * case - the mainlink was never brought up and the stream was never
	 * marked active in ->active_stream_mask.  Driving the PUSH_IDLE pattern
	 * into a controller that was never enabled times out, and
	 * .atomic_post_disable() then drops the controller's runtime-PM
	 * reference without tearing the PHY back down, because
	 * msm_dp_display_disable() returns early for an inactive stream.  On
	 * glymur (Snapdragon X2 Elite) that combination is answered by a
	 * TrustZone-level SOCCP/ADSP force-stop and a silent SoC reset.
	 * There is nothing to push idle, so leave it alone.
	 */
	if (!(dp->active_stream_mask & BIT(panel->stream_id)))
		return;

	msm_dp_ctrl_push_vcpf(msm_dp_display->ctrl, panel);
	msm_dp_ctrl_mst_timeslot_setup(msm_dp_display->ctrl, slots);
	msm_dp_ctrl_mst_send_act(msm_dp_display->ctrl, panel);
}

void msm_dp_display_atomic_disable(struct msm_dp *dp)
{
	struct msm_dp_display_private *priv = container_of(dp,
				struct msm_dp_display_private, msm_dp_display);

	/*
	 * The audio DSP needs a running link to stop its DP port. During
	 * suspend userspace is frozen, so let the codec quiesce the stream
	 * before sending the idle pattern. Do not wait under plugged_lock.
	 */
	if (pm_suspend_in_progress() && !dp->mst_active && dp->active_stream_mask)
		msm_dp_display_audio_notify_disable(priv);

	msm_dp_display_disable_helper(dp, priv->panel, NULL);
}

void msm_dp_display_atomic_post_disable_helper(struct msm_dp *dp,
					       struct msm_dp_panel *panel)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	if (dp->is_edp)
		msm_dp_hpd_unplug_handle(msm_dp_display);

	/* MST streams have their own panels. */
	if (panel == msm_dp_display->panel)
		msm_dp_display_audio_notify_disable(msm_dp_display);
	else
		msm_dp_display_mst_audio_detach(msm_dp_display, panel);

	scoped_guard(mutex, &msm_dp_display->plugged_lock)
		msm_dp_display_disable(msm_dp_display, panel);
}

void msm_dp_display_atomic_post_disable(struct msm_dp *dp)
{
	struct msm_dp_display_private *priv = container_of(dp,
				struct msm_dp_display_private, msm_dp_display);

	msm_dp_display_atomic_post_disable_helper(dp, priv->panel);
	msm_dp_display_unprepare(dp);
}

void msm_dp_bridge_hpd_enable(struct drm_bridge *bridge)
{
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(bridge);
	struct msm_dp *msm_dp_display = msm_dp_bridge->msm_dp_display;
	struct msm_dp_display_private *dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	/*
	 * this is for external DP with hpd irq enabled case,
	 * step-1: msm_dp_pm_runtime_resume() enable dp host only
	 * step-2: enable hdp block and have hpd irq enabled here
	 * step-3: waiting for plugin irq while phy is not initialized
	 * step-4: DP PHY is initialized at plugin handler before link training
	 *
	 */
	if (pm_runtime_resume_and_get(&msm_dp_display->pdev->dev)) {
		DRM_ERROR("failed to resume power\n");
		return;
	}

	msm_dp_aux_hpd_enable(dp->aux);
	msm_dp_aux_hpd_intr_enable(dp->aux);
}

void msm_dp_bridge_hpd_disable(struct drm_bridge *bridge)
{
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(bridge);
	struct msm_dp *msm_dp_display = msm_dp_bridge->msm_dp_display;
	struct msm_dp_display_private *dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	msm_dp_aux_hpd_intr_disable(dp->aux);
	msm_dp_aux_hpd_disable(dp->aux);

	pm_runtime_put_sync(&msm_dp_display->pdev->dev);
}

void msm_dp_bridge_hpd_notify(struct drm_bridge *bridge,
			      struct drm_connector *connector,
			      enum drm_connector_status status,
			      enum drm_connector_dp_event event)
{
	struct msm_dp_bridge *msm_dp_bridge = to_dp_bridge(bridge);
	struct msm_dp *msm_dp_display = msm_dp_bridge->msm_dp_display;
	struct msm_dp_display_private *dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	u32 hpd_link_status;

	if (pm_runtime_resume_and_get(&msm_dp_display->pdev->dev)) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return;
	}

	hpd_link_status = msm_dp_aux_is_link_connected(dp->aux);

	drm_dbg_dp(dp->drm_dev, "type=%d link hpd_link_status=0x%x, status=%d\n",
		   msm_dp_display->connector_type, hpd_link_status, status);

	if (status == connector_status_connected) {
		if (hpd_link_status == ISR_HPD_REPLUG_COUNT) {
			msm_dp_hpd_unplug_handle(dp);
			msm_dp_hpd_plug_handle(dp);
		} else {
			msm_dp_hpd_plug_handle(dp);
		}

		if (hpd_link_status == ISR_IRQ_HPD_PULSE_COUNT ||
		    event == DRM_CONNECTOR_DP_IRQ_HPD)
			msm_dp_irq_hpd_handle(dp);
	} else if (status == connector_status_disconnected) {
		msm_dp_hpd_unplug_handle(dp);
	}

	pm_runtime_put_sync(&msm_dp_display->pdev->dev);
}
