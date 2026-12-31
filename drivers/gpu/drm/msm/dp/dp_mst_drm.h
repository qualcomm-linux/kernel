/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#ifndef _DP_MST_DRM_H_
#define _DP_MST_DRM_H_

#include "dp_display.h"

const struct msm_dp_display_mode *
msm_dp_mst_get_mode(struct msm_dp *dp, struct drm_encoder *encoder,
		    const struct drm_atomic_commit *state);

int msm_dp_mst_mgr_init(struct msm_dp *dp_display, struct msm_dp_link *link,
			 u32 max_streams, struct drm_dp_aux *drm_aux);
void msm_dp_mst_set_panel(struct msm_dp *dp_display, struct msm_dp_panel *panel);
void msm_dp_mst_mgr_destroy(struct msm_dp *dp_display);
int msm_dp_mst_attach_encoder(struct msm_dp *dp_display, unsigned int stream_id,
			      struct drm_encoder *encoder);
int msm_dp_mst_display_set_mgr_state(struct msm_dp *dp_display, bool state);
void msm_dp_mst_suspend(struct msm_dp *dp_display);
int msm_dp_mst_resume(struct msm_dp *dp_display);
void msm_dp_mst_display_hpd_irq(struct msm_dp *dp_display);
unsigned int msm_dp_mst_get_max_streams(struct msm_dp *dp_display);

#endif /* _DP_MST_DRM_H_ */
