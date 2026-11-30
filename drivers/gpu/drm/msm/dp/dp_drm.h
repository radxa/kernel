/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2017-2020, The Linux Foundation. All rights reserved.
 */

#ifndef _DP_DRM_H_
#define _DP_DRM_H_

#include <linux/types.h>
#include <drm/drm_bridge.h>

#include "msm_drv.h"
#include "dp_display.h"

struct msm_dp_bridge {
	struct drm_bridge bridge;
	struct msm_dp *msm_dp_display;
};

struct msm_dp_bridge_state {
	struct drm_bridge_state base;
	u32 bpp;
	bool yuv420;
	u32 link_rate;
	u32 num_lanes;
	enum drm_colorspace colorspace;
	bool vsc_enabled;
	struct dp_sdp vsc_sdp;
	bool hdr_enabled;
	struct dp_sdp hdr_sdp;
	bool fec_enabled;
	bool dsc_enabled;
	struct drm_dsc_config dsc;
};

#define to_dp_bridge_state(x) container_of((x), struct msm_dp_bridge_state, base)

#define to_dp_bridge(x)     container_of((x), struct msm_dp_bridge, bridge)

struct drm_connector *msm_dp_drm_connector_init(struct msm_dp *msm_dp_display,
					    struct drm_encoder *encoder);
int msm_dp_bridge_init(struct msm_dp *msm_dp_display, struct drm_device *dev,
		   struct drm_encoder *encoder,
		   bool yuv_supported);

enum drm_connector_status msm_edp_bridge_detect(struct drm_bridge *bridge,
						struct drm_connector *connector);
enum drm_connector_status msm_dp_bridge_detect(struct drm_bridge *bridge,
					       struct drm_connector *connector);
void msm_dp_bridge_hpd_enable(struct drm_bridge *bridge);
void msm_dp_bridge_hpd_disable(struct drm_bridge *bridge);
void msm_dp_bridge_hpd_notify(struct drm_bridge *bridge,
			      struct drm_connector *connector,
			      enum drm_connector_status status,
			      enum drm_connector_dp_event event);

#endif /* _DP_DRM_H_ */
