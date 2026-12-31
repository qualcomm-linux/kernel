// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/component.h>
#include <linux/of_irq.h>
#include <linux/phy/phy.h>
#include <linux/delay.h>
#include <linux/string_choices.h>
#include <linux/workqueue.h>
#include <drm/display/drm_dp_aux_bus.h>
#include <drm/display/drm_hdmi_audio_helper.h>
#include <drm/display/drm_dp_mst_helper.h>
#include <drm/drm_edid.h>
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

	struct mutex plugged_lock;
	bool plugged;

	struct drm_device *drm_dev;

	struct drm_dp_aux *aux;
	struct msm_dp_link    *link;
	struct msm_dp_panel   *panel;
	struct msm_dp_ctrl    *ctrl;

	struct msm_dp msm_dp_display;

	/* wait for audio signaling */
	struct completion audio_comp;

	/* HPD IRQ handling */
	spinlock_t irq_thread_lock;
	u32 hpd_isr_status;

	bool wide_bus_supported;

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

struct msm_dp_link_status_bad_work {
	struct work_struct work;
	struct drm_connector *connector;
};

static void msm_dp_link_status_bad_work_fn(struct work_struct *work)
{
	struct msm_dp_link_status_bad_work *w =
		container_of(work, struct msm_dp_link_status_bad_work, work);

	drm_connector_set_link_status_property(w->connector, DRM_MODE_LINK_STATUS_BAD);
	drm_kms_helper_connector_hotplug_event(w->connector);
	kfree(w);
}

/*
 * Marking link_status BAD takes dev->mode_config.connection_mutex, which the
 * HPD IRQ thread and the atomic commit path that call this already hold (or
 * nest under dp->plugged_lock / mst_lock in a way that would invert against
 * it), so do it from a work item instead of the caller's context.
 */
void msm_dp_display_set_link_status_bad(struct drm_connector *connector)
{
	struct msm_dp_link_status_bad_work *w;

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return;

	w->connector = connector;
	INIT_WORK(&w->work, msm_dp_link_status_bad_work_fn);
	schedule_work(&w->work);
}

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

static const struct msm_dp_desc msm_dp_desc_nord[] = {
	{ .io_start = 0x0af54000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x0af5c000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
	{ .io_start = 0x08d54000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
	{ .io_start = 0x08d5c000, .id = MSM_DP_CONTROLLER_1, .wide_bus_supported = true },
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

static const struct msm_dp_desc msm_dp_desc_kaanapali[] = {
	{ .io_start = 0x09ad2000, .id = MSM_DP_CONTROLLER_0, .wide_bus_supported = true },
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
	{ .compatible = "qcom,kaanapali-dp", .data = &msm_dp_desc_kaanapali },
	{ .compatible = "qcom,nord-dp", .data = &msm_dp_desc_nord },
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

static int msm_dp_display_bind(struct device *dev, struct device *master,
			   void *data)
{
	int rc = 0;
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_drm_private *priv = msm_drm_get_priv(master);
	struct drm_device *drm = priv->dev;

	dp->msm_dp_display.drm_dev = drm;
	priv->kms->dp[dp->id] = &dp->msm_dp_display;

	dp->drm_dev = drm;
	dp->aux->drm_dev = drm;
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
	struct msm_drm_private *priv = msm_drm_get_priv(master);

	of_dp_aux_depopulate_bus(dp->aux);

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

	if (lttpr_count <= 0)
		return 0;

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

	ret = msm_dp_mst_display_set_mgr_state(msm_dp, true);
	if (ret < 0)
		msm_dp->mst_active = false;
}

static int msm_dp_display_process_hpd_high(struct msm_dp_display_private *dp)
{
	struct drm_connector *connector = dp->msm_dp_display.connector;
	const struct drm_display_info *info = &connector->display_info;
	enum drm_dp_mst_mode mst_mode = DRM_DP_SST;
	int rc = 0;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	const struct drm_edid *drm_edid = NULL;

	rc = drm_dp_read_dpcd_caps(dp->aux, dpcd);
	if (rc)
		goto end;

	dp->link->lttpr_count = msm_dp_display_lttpr_init(dp, dpcd);

	rc = msm_dp_panel_read_link_caps(dp->panel, connector);
	if (rc)
		goto end;

	if (msm_dp_mst_get_max_streams(&dp->msm_dp_display) > 1)
		mst_mode = drm_dp_read_mst_cap(dp->aux, dp->panel->dpcd);

	if (mst_mode != DRM_DP_MST) {
		drm_edid = drm_edid_read_ddc(connector, &dp->aux->ddc);
		drm_edid_connector_update(connector, drm_edid);

		if (!drm_edid) {
			DRM_ERROR("panel edid read failed\n");
			/* check edid read fail is due to unplug */
			if (!msm_dp_aux_is_link_connected(dp->aux))
				return -ETIMEDOUT;
		}
	}

	msm_dp_link_process_request(dp->link);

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
 * Returns: true if this call has initliazed the PHY and false if the PHY has
 * already been setup beforehand.
 */
static bool msm_dp_display_host_phy_init(struct msm_dp_display_private *dp)
{
	drm_dbg_dp(dp->drm_dev, "type=%d core_init=%d phy_init=%d\n",
		dp->msm_dp_display.connector_type, dp->core_initialized,
		dp->phy_initialized);

	if (!dp->phy_initialized) {
		msm_dp_ctrl_phy_init(dp->ctrl);
		dp->phy_initialized = true;
		return true;
	}

	return false;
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

static void msm_dp_display_handle_video_request(struct msm_dp_display_private *dp)
{
	if (dp->link->sink_request & DP_TEST_LINK_VIDEO_PATTERN) {
		dp->panel->video_test = true;
		msm_dp_link_send_test_response(dp->link);
	}
}

static int msm_dp_display_handle_irq_hpd(struct msm_dp_display_private *dp)
{
	u32 sink_request = dp->link->sink_request;

	drm_dbg_dp(dp->drm_dev, "%d\n", sink_request);

	msm_dp_ctrl_handle_sink_request(dp->ctrl, dp->panel);

	if (sink_request & DP_TEST_LINK_VIDEO_PATTERN)
		msm_dp_display_handle_video_request(dp);

	return 0;
}

static int msm_dp_hpd_plug_handle(struct msm_dp_display_private *dp)
{
	int ret;
	struct platform_device *pdev = dp->msm_dp_display.pdev;

	drm_dbg_dp(dp->drm_dev, "Before, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	guard(mutex)(&dp->plugged_lock);
	if (dp->plugged && dp->msm_dp_display.mst_active)
		return 0;

	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (ret) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return ret;
	}

	msm_dp_aux_enable_xfers(dp->aux, true);

	msm_dp_display_host_phy_init(dp);

	ret = msm_dp_display_process_hpd_high(dp);

	drm_dbg_dp(dp->drm_dev, "After, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	dp->plugged = true;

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

	guard(mutex)(&dp->plugged_lock);

	dp->panel->video_test = false;

	drm_dbg_dp(dp->drm_dev, "Before, type=%d sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	if (!dp->plugged) {
		msm_dp_aux_enable_xfers(dp->aux, false);
		return 0;
	}

	/* Don't forget modes for eDP */
	if (!dp->msm_dp_display.is_edp)
		drm_edid_connector_update(dp->msm_dp_display.connector, NULL);

	/*
	 * This handler only runs on physical unplug, so the sink is already
	 * gone by the time we get here. Disable AUX transfers before tearing
	 * down the MST topology so drm_dp_mst_topology_mgr_set_mst()'s
	 * DP_MSTM_CTRL write (and any DSC-clear writes) fast-fail with
	 * -ENXIO instead of retrying against a dead link for seconds.
	 */
	msm_dp_aux_enable_xfers(dp->aux, false);

	if (dp->msm_dp_display.mst_active) {
		msm_dp_mst_display_set_mgr_state(&dp->msm_dp_display, false);
		dp->msm_dp_display.mst_active = false;
	}

	/* triggered by irq_hdp with sink_count = 0 */
	if (dp->link->sink_count == 0 || !dp->msm_dp_display.link_ready)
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

	if (dp->plugged) {
		pm_runtime_put_sync(&pdev->dev);
		dp->plugged = false;
	}

	return 0;
}

static int msm_dp_irq_hpd_handle(struct msm_dp_display_private *dp)
{
	u32 sink_request;
	int rc = 0;

	guard(mutex)(&dp->plugged_lock);

	/* irq_hpd can happen at either connected or disconnected state */
	drm_dbg_dp(dp->drm_dev, "Before, type=%d, sink_count=%d\n",
			dp->msm_dp_display.connector_type,
			dp->link->sink_count);

	/* IRQ_HPD handling accesses the sink over AUX; require an active PHY. */
	if (!dp->phy_initialized) {
		drm_dbg_dp(dp->drm_dev,
			"skip IRQ_HPD: plugged=%d phy_initialized=%d\n",
			dp->plugged, dp->phy_initialized);
		return 0;
	}

	if (dp->msm_dp_display.mst_active) {
		msm_dp_mst_display_hpd_irq(&dp->msm_dp_display);
		return 0;
	}

	/* check for any test request issued by sink */
	rc = msm_dp_link_process_request(dp->link);
	if (!rc) {
		sink_request = dp->link->sink_request;
		drm_dbg_dp(dp->drm_dev, "sink_request=%d\n", sink_request);
		if (sink_request & DS_PORT_STATUS_CHANGED)
			rc = msm_dp_display_process_hpd_high(dp);
		else
			rc = msm_dp_display_handle_irq_hpd(dp);
	}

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

	dp_panel = msm_dp_panel_get(&dp->msm_dp_display.pdev->dev, dp->aux, dp->link,
				    dp->link_base, dp->mst2link_base, dp->mst3link_base,
				    dp->pixel_base[stream_id]);

	if (IS_ERR(dp_panel)) {
		DRM_ERROR("failed to initialize panel\n");
		return NULL;
	}

	dp_panel->stream_id = stream_id;
	dp_panel->hw_revision = dp->panel->hw_revision;

	return dp_panel;
}

void msm_dp_display_get_link_info(struct msm_dp *msm_dp_display,
				  struct msm_dp_link_info *link_info)
{
	struct msm_dp_display_private *dp =
		container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	const struct msm_dp_link_info *trained = &dp->link->link_params;

	*link_info = dp->panel->link_info;
	if (trained->num_lanes && trained->num_lanes < link_info->num_lanes)
		link_info->num_lanes = trained->num_lanes;
	if (trained->rate && trained->rate < link_info->rate)
		link_info->rate = trained->rate;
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
				   u32 bpp)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (!bpp) {
		if (msm_dp_display_check_video_test(msm_dp_display))
			bpp = msm_dp_display_get_test_bpp(msm_dp_display);
		else
			bpp = msm_dp_panel->connector->display_info.bpc * 3;
	}

	msm_dp_panel_init_panel_info(msm_dp_panel, adjusted_mode, bpp ? bpp : 24);

	/* populate wide_bus_support to different layers */
	dp->ctrl->wide_bus_en =
		msm_dp_panel->msm_dp_mode.out_fmt_is_yuv_420 ? false : dp->wide_bus_supported;
	return 0;
}

int msm_dp_display_prepare_link(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;
	int rc = 0;
	bool force_link_train = false;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	drm_dbg_dp(dp->drm_dev, "sink_count=%d\n", dp->link->sink_count);

	if (msm_dp_display->is_edp)
		msm_dp_hpd_plug_handle(dp);

	if (!msm_dp_display_is_plugged(msm_dp_display))
		return -ENOTCONN;

	/* Serialized by modeset lock or mst_lock. */
	dp->ctrl->mst_fec = msm_dp_display->mst_active && msm_dp_display->mst_fec;
	/*
	 * dp->panel is only used for initial mainlink training; MST streams
	 * carry their own dsc_enabled. Clear it so a prior SST DSC session's
	 * flag can't leak into FEC_READY sequencing for a non-FEC MST hub.
	 */
	if (msm_dp_display->mst_active)
		dp->panel->msm_dp_mode.dsc_enabled = false;
	if (msm_dp_display->link_ready)
		return 0;

	if (dp->link->sink_count == 0)
		return -ENOTCONN;

	rc = pm_runtime_resume_and_get(&msm_dp_display->pdev->dev);
	if (rc) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return rc;
	}

	if (!msm_dp_display->active_stream_mask) {
		msm_dp_display_host_phy_init(dp);
		force_link_train = true;
		dp->ctrl->plugged = dp->plugged;

		/*
		 * Hold off msm_dp_hpd_unplug_handle()'s link_params reset
		 * until training finishes publishing its own result; it takes
		 * the same lock, so this just makes the two mutually
		 * exclusive instead of letting them interleave.
		 */
		scoped_guard(mutex, &dp->plugged_lock)
			rc = msm_dp_ctrl_on_link(dp->ctrl, dp->panel);
		if (rc) {
			DRM_ERROR("Failed link training (rc=%d)\n", rc);
			// TODO: schedule drm_connector_set_link_status_property()
			goto err_pm_put;
		} else {
			force_link_train = false;
		}
	}

	rc = msm_dp_ctrl_prepare_stream_on(dp->ctrl, dp->panel, force_link_train);
	if (rc) {
		/*
		 * Only this call trained the link from scratch (no other
		 * stream is active); undo on_link()'s clocks/PHY/FEC state
		 * instead of leaving link_ready false with them still live.
		 */
		if (!msm_dp_display->active_stream_mask) {
			msm_dp_ctrl_off_link(dp->ctrl, dp->panel);
			if (dp->link->sink_count == 0 || msm_dp_display->mst_active)
				msm_dp_ctrl_reinit_phy(dp->ctrl);
			else
				msm_dp_display_host_phy_exit(dp);
		}
		goto err_pm_put;
	}

	msm_dp_display->link_ready = true;

	return 0;

err_pm_put:
	pm_runtime_put_sync(&msm_dp_display->pdev->dev);

	return rc;
}

static int msm_dp_display_enable(struct msm_dp_display_private *dp,
				 struct msm_dp_panel *msm_dp_panel,
				 const struct msm_dp_mst_slot_info *slots)
{
	int rc;
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	drm_dbg_dp(dp->drm_dev, "sink_count=%d\n", dp->link->sink_count);

	rc = msm_dp_ctrl_on_stream(dp->ctrl, msm_dp_panel, msm_dp_display->mst_active,
				   slots);
	if (rc)
		return rc;

	msm_dp_display->active_stream_mask |= BIT(msm_dp_panel->stream_id);

	return 0;
}

static int msm_dp_display_post_enable(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;
	u32 rate;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	rate = dp->link->link_params.rate;

	if (dp->audio_supported)
		dp->audio->bw_code = drm_dp_link_rate_to_bw_code(rate);

	/* signal the connect event late to synchronize video and display */
	msm_dp_display_handle_plugged_change(msm_dp_display, true);

	if (msm_dp_display->psr_supported)
		msm_dp_ctrl_config_psr(dp->ctrl, dp->panel);

	return 0;
}

static void msm_dp_display_audio_notify_disable(struct msm_dp_display_private *dp)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	/* wait only if audio was enabled */
	if (msm_dp_display->audio_enabled) {
		/* signal the disconnect event */
		msm_dp_display_handle_plugged_change(msm_dp_display, false);
		if (!wait_for_completion_timeout(&dp->audio_comp,
				HZ * 5))
			DRM_ERROR("audio comp timeout\n");
	}

	msm_dp_display->audio_enabled = false;
}

static int msm_dp_display_disable(struct msm_dp_display_private *dp,
				  struct msm_dp_panel *msm_dp_panel)
{
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;

	if (!(msm_dp_display->active_stream_mask & BIT(msm_dp_panel->stream_id)))
		return 0;

	msm_dp_display->active_stream_mask &= ~BIT(msm_dp_panel->stream_id);

	msm_dp_panel_disable_vsc_sdp(msm_dp_panel);
	msm_dp_ctrl_stop_dsc(dp->ctrl, msm_dp_panel);

	msm_dp_ctrl_off_pixel_clk(dp->ctrl, msm_dp_panel->stream_id);

	drm_dbg_dp(dp->drm_dev, "sink count: %d\n", dp->link->sink_count);
	return 0;
}

static u32 msm_dp_display_link_rate_khz(const struct msm_dp_link_info *link)
{
	return link->num_lanes * link->rate * 8;
}

static u32 msm_dp_display_ctrl_pclk(const struct msm_dp_display_private *dp,
				    const struct msm_dp_display_mode *mode)
{
	u32 pclk = mode->drm_mode.clock;

	if (mode->out_fmt_is_yuv_420 || dp->wide_bus_supported)
		pclk /= 2;

	return pclk;
}

static u32 msm_dp_display_link_pclk(const struct msm_dp_display_mode *mode)
{
	if (mode->out_fmt_is_yuv_420)
		return mode->drm_mode.clock / 2;

	return mode->drm_mode.clock;
}

static u32 msm_dp_display_choose_bpp(const struct msm_dp_link_info *link,
				     u32 bpp, u32 pclk)
{
	u64 capacity = msm_dp_display_link_rate_khz(link);

	bpp = min_t(u32, bpp, 30);

	do {
		if ((u64)pclk * bpp <= capacity)
			return bpp;
		bpp -= 6;
	} while (bpp >= 18);

	return 0;
}

static bool msm_dp_display_can_use_dsc(struct msm_dp *dp,
				       const struct msm_dp_display_private *display)
{
	return !dp->is_edp && !dp->mst_active && display->wide_bus_supported &&
	       !msm_dp_display_check_video_test(dp) &&
	       !drm_dp_is_branch(display->panel->dpcd);
}

static int msm_dp_display_try_dsc(struct msm_dp *dp,
				  const struct msm_dp_display_private *display,
				  const struct msm_dp_link_info *link,
				  struct msm_dp_display_mode *mode)
{
	u32 source_bpp = mode->bpp;
	int ret;

	for (; mode->bpp >= 24; mode->bpp -= 6) {
		ret = msm_dp_dsc_prepare(display->panel, &dp->dsc_caps, mode, false);
		if (!ret && msm_dp_dsc_fits_link(mode, link->rate, link->num_lanes, false))
			return 0;

		mode->dsc_enabled = false;
	}

	mode->bpp = source_bpp;
	return -ENOSPC;
}

/**
 * msm_dp_display_init_mode - initialize a mode without link budgeting
 * @dp: Pointer to DP display structure
 * @info: Display information
 * @mode: Requested DRM mode
 * @max_bpc: Maximum requested component depth, or zero for the sink limit
 * @dp_mode: Candidate mode owned by the caller
 *
 * Returns: Zero on success, or a negative errno for invalid source parameters
 */
int msm_dp_display_init_mode(struct msm_dp *dp, const struct drm_display_info *info,
			     const struct drm_display_mode *mode, unsigned int max_bpc,
			     struct msm_dp_display_mode *dp_mode)
{
	struct msm_dp_display_private *display;
	unsigned int bpc;
	u32 pclk;

	if (!dp || !info || !mode || !dp_mode || !mode->clock ||
	    mode->hdisplay <= 0 || mode->vdisplay <= 0)
		return -EINVAL;

	display = container_of(dp, struct msm_dp_display_private, msm_dp_display);
	memset(dp_mode, 0, sizeof(*dp_mode));
	bpc = min(info->bpc ?: 8, 10U);
	if (max_bpc)
		bpc = min(bpc, max_bpc);

	/* The controller accepts 6, 8 or 10 bpc, not intermediate depths. */
	bpc = bpc >= 10 ? 10 : bpc >= 8 ? 8 : 6;
	drm_mode_init(&dp_mode->drm_mode, mode);
	dp_mode->bpp = bpc * 3;
	dp_mode->h_active_low = !!(mode->flags & DRM_MODE_FLAG_NHSYNC);
	dp_mode->v_active_low = !!(mode->flags & DRM_MODE_FLAG_NVSYNC);
	dp_mode->out_fmt_is_yuv_420 = drm_mode_is_420_only(info, mode);
	if (dp_mode->out_fmt_is_yuv_420 && !display->link->vsc_sdp_supported)
		return -EOPNOTSUPP;

	pclk = msm_dp_display_ctrl_pclk(display, dp_mode);
	if (pclk > DP_MAX_PIXEL_CLK_KHZ)
		return -ERANGE;

	if (msm_dp_display_check_video_test(dp)) {
		dp_mode->bpp = msm_dp_display_get_test_bpp(dp);
		if (!dp_mode->bpp)
			dp_mode->bpp = 24;
	}

	return 0;
}

/**
 * msm_dp_display_build_mode - calculate a candidate without changing live state
 * @dp: Pointer to DP display structure
 * @info: Display information
 * @mode: Requested DRM mode
 * @max_bpc: Maximum requested component depth, or zero for the sink limit
 * @dp_mode: Candidate mode owned by the caller
 *
 * Returns: Zero on success, or a negative errno if no configuration fits
 */
int msm_dp_display_build_mode(struct msm_dp *dp, const struct drm_display_info *info,
			      const struct drm_display_mode *mode, unsigned int max_bpc,
			      struct msm_dp_display_mode *dp_mode)
{
	struct msm_dp_display_private *display;
	struct msm_dp_link_info link;
	u32 pclk;
	u64 capacity, needed;
	int ret;

	ret = msm_dp_display_init_mode(dp, info, mode, max_bpc, dp_mode);
	if (ret)
		return ret;

	display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	/*
	 * dp->link->link_params and panel->dpcd/dsc_dpcd are rewritten by the
	 * HPD thread (msm_dp_hpd_plug_handle()/msm_dp_hpd_unplug_handle()),
	 * which isn't serialized against this function by the modeset locks.
	 * Snapshot them under plugged_lock, the same lock the HPD thread
	 * holds while updating them, so a concurrent replug can't be observed
	 * half-applied (e.g. a reset link_params paired with the new sink's
	 * dpcd, or vice versa).
	 */
	scoped_guard(mutex, &display->plugged_lock) {
		msm_dp_display_get_link_info(dp, &link);
		if (!link.num_lanes || !link.rate)
			return -EINVAL;

		pclk = msm_dp_display_link_pclk(dp_mode);
		capacity = msm_dp_display_link_rate_khz(&link);
		needed = (u64)pclk * dp_mode->bpp;
		if (needed <= capacity)
			return 0;

		if (msm_dp_display_can_use_dsc(dp, display) &&
		    !msm_dp_display_try_dsc(dp, display, &link, dp_mode))
			return 0;
	}

	/*
	 * The video_test bpp is mandated by the compliance test request, not
	 * negotiable like the uncompressed lower-bpc fallback below.
	 */
	if (!msm_dp_display_check_video_test(dp)) {
		dp_mode->bpp = msm_dp_display_choose_bpp(&link, dp_mode->bpp, pclk);
		if (dp_mode->bpp)
			return 0;
	}

	drm_dbg_dp(dp->drm_dev,
		   "mode %s rejected: needs %llu kHz, link carries %llu kHz (%u lanes @ %u)\n",
		   mode->name, (unsigned long long)needed,
		   (unsigned long long)capacity,
		   link.num_lanes, link.rate);
	return -ENOSPC;
}

/**
 * msm_dp_display_mode_valid - callback to determine if specified mode is valid
 * @dp: Pointer to dp display structure
 * @info: display info
 * @mode: Pointer to drm mode structure
 * Returns: Validity status for specified mode
 */
enum drm_mode_status msm_dp_display_mode_valid(struct msm_dp *dp,
					       const struct drm_display_info *info,
					       const struct drm_display_mode *mode)
{
	const u32 num_components = 3, default_bpp = 24;
	struct msm_dp_display_private *msm_dp_display;
	struct msm_dp_link_info *link_info;
	struct msm_dp_display_mode dp_mode;
	u32 mode_rate_khz = 0, supported_rate_khz = 0, mode_bpp = 0;
	int mode_pclk_khz = mode->clock;
	int link_pclk_khz;
	bool is_yuv_420;

	if (!dp || !mode_pclk_khz || !dp->connector) {
		DRM_ERROR("invalid params\n");
		return -EINVAL;
	}

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);
	link_info = &msm_dp_display->link->link_caps;

	is_yuv_420 = drm_mode_is_420_only(info, mode);

	/*
	 * YUV 420 is carried over DP by signalling the colorimetry through a
	 * VSC SDP, so a 420-only mode cannot be driven without VSC SDP support.
	 */
	if (is_yuv_420 && !msm_dp_display->link->vsc_sdp_supported)
		return MODE_NO_420;

	link_pclk_khz = is_yuv_420 ? mode_pclk_khz / 2 : mode_pclk_khz;

	if (is_yuv_420 || msm_dp_display->wide_bus_supported)
		mode_pclk_khz /= 2;

	if (mode_pclk_khz > DP_MAX_PIXEL_CLK_KHZ)
		return MODE_CLOCK_HIGH;

	mode_bpp = info->bpc * num_components;
	if (!mode_bpp)
		mode_bpp = default_bpp;

	mode_bpp = msm_dp_panel_get_mode_bpp(msm_dp_display->panel,
			mode_bpp, link_pclk_khz);

	mode_rate_khz = link_pclk_khz * mode_bpp;
	supported_rate_khz = link_info->num_lanes * link_info->rate * 8;

	if (mode_rate_khz > supported_rate_khz) {
		if (!msm_dp_display_build_mode(dp, info, mode, 0, &dp_mode))
			return MODE_OK;

		return MODE_BAD;
	}

	return MODE_OK;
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

	return msm_dp_display->panel->video_test;
}

int msm_dp_display_get_test_bpp(struct msm_dp *dp)
{
	struct msm_dp_display_private *msm_dp_display;

	if (!dp) {
		DRM_ERROR("invalid params\n");
		return 0;
	}

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	return msm_dp_link_bit_depth_to_bpp(
		msm_dp_display->link->test_video.test_bit_depth);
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
	msm_dp_ctrl_set_psr(dp->ctrl, dp->panel, enter);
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
	int ret;

	dp = to_dp_bridge(bridge)->msm_dp_display;

	priv = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	if (dp->mst_active)
		return status;

	guard(mutex)(&priv->plugged_lock);

	if (!dp->is_edp && !priv->phy_initialized) {
		status = priv->plugged ? connector_status_connected :
					connector_status_disconnected;
		drm_dbg_dp(dp->drm_dev,
			"detect skipped: external DP PHY is off, plugged=%d\n",
			priv->plugged);
		return status;
	}

	ret = pm_runtime_resume_and_get(&dp->pdev->dev);
	if (ret) {
		DRM_ERROR("failed to pm_runtime_resume\n");
		return status;
	}

	phy_deinit = msm_dp_display_host_phy_init(priv);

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

	/* Mark SST connector as disconnected in DP boot-up case */
	if (msm_dp_mst_get_max_streams(&priv->msm_dp_display) > 1 &&
	    drm_dp_read_mst_cap(priv->aux, dpcd) == DRM_DP_MST)
		status = connector_status_disconnected;

end:
	/*
	 * If we detected the DPRX, leave the controller on so that it doesn't
	 * lose the state.
	 */
	if (!priv->plugged) {
		if (phy_deinit) {
			msm_dp_aux_enable_xfers(priv->aux, false);
			msm_dp_display_host_phy_exit(priv);
		}

		pm_runtime_put_sync(&dp->pdev->dev);
	}

	return status;
}

static irqreturn_t msm_dp_display_irq_handler(int irq, void *dev_id)
{
	struct msm_dp_display_private *dp = dev_id;
	u32 hpd_isr_status;
	unsigned long flags;
	irqreturn_t ret = IRQ_HANDLED;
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

	spin_lock_irqsave(&dp->irq_thread_lock, flags);
	hpd_isr_status = dp->hpd_isr_status;
	dp->hpd_isr_status = 0;
	spin_unlock_irqrestore(&dp->irq_thread_lock, flags);

	if (hpd_isr_status & DP_DP_HPD_UNPLUG_INT_MASK)
		drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
				      connector_status_disconnected);

	if (hpd_isr_status & DP_DP_HPD_PLUG_INT_MASK)
		drm_bridge_hpd_notify(dp->msm_dp_display.bridge,
				      connector_status_connected);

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

int msm_dp_get_dt_stream_cnt(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	return msm_dp_ctrl_get_stream_cnt(dp->ctrl);
}

int msm_dp_mst_register(struct msm_dp *msm_dp_display, unsigned int max_streams)
{
	struct msm_dp_display_private *dp;
	int ret;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	ret = msm_dp_mst_mgr_init(msm_dp_display, dp->link, max_streams, dp->aux);
	if (ret)
		return ret;

	msm_dp_mst_set_panel(msm_dp_display, dp->panel);

	return 0;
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
		msm_dp_display_host_phy_init(dp);
	}

	enable_irq(dp->irq);
	return 0;
}

static int msm_dp_pm_suspend(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;
	bool mst_active;

	scoped_guard(mutex, &dp->plugged_lock)
		mst_active = msm_dp_display->mst_active;

	if (mst_active) {
		msm_dp_mst_suspend(msm_dp_display);

		scoped_guard(mutex, &dp->plugged_lock) {
			if (!drm_WARN_ON(dp->drm_dev, msm_dp_display->link_ready))
				msm_dp_display_host_phy_exit(dp);
		}
	}

	return pm_runtime_force_suspend(dev);
}

static int msm_dp_pm_resume(struct device *dev)
{
	struct msm_dp_display_private *dp = dev_get_dp_display_private(dev);
	struct msm_dp *msm_dp_display = &dp->msm_dp_display;
	bool mst_active;
	int ret;

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;

	scoped_guard(mutex, &dp->plugged_lock) {
		mst_active = msm_dp_display->mst_active;
		if (mst_active)
			msm_dp_display_host_phy_init(dp);
	}

	if (!mst_active || msm_dp_mst_resume(msm_dp_display) >= 0)
		return 0;

	drm_dbg_dp(dp->drm_dev, "Failed to resume MST topology\n");

	msm_dp_hpd_unplug_handle(dp);

	scoped_guard(mutex, &dp->plugged_lock)
		msm_dp_display_host_phy_exit(dp);

	drm_kms_helper_hotplug_event(dp->drm_dev);

	return 0;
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
			       const struct drm_display_mode *mode)
{
	return drm_mode_is_420_only(&msm_dp_display->connector->display_info, mode);
}

bool msm_dp_wide_bus_available(const struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (msm_dp_display->mst_active)
		return dp->wide_bus_supported;

	if (dp->panel->msm_dp_mode.out_fmt_is_yuv_420)
		return false;

	return dp->wide_bus_supported;
}

void msm_dp_display_debugfs_init(struct msm_dp *msm_dp_display, struct dentry *root, bool is_edp)
{
	struct msm_dp_display_private *dp;
	struct device *dev;
	int rc;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);
	dev = &dp->msm_dp_display.pdev->dev;

	rc = msm_dp_debug_init(dev, dp->panel, dp->link, dp->msm_dp_display.connector, root, is_edp);
	if (rc)
		DRM_ERROR("failed to initialize debug, rc = %d\n", rc);
}

int msm_dp_modeset_init(struct msm_dp *msm_dp_display, struct drm_device *dev,
			struct drm_encoder *encoder, bool yuv_supported)
{
	struct msm_dp_display_private *msm_dp_priv;
	int ret;

	msm_dp_display->drm_dev = dev;

	msm_dp_priv = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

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

	return 0;
}

int msm_dp_display_get_atomic_mode(struct msm_dp *dp,
				   struct drm_atomic_commit *state,
				   struct drm_encoder *encoder,
				   struct msm_dp_display_mode *dp_mode)
{
	struct msm_dp_display_private *display;
	struct drm_connector_state *conn_state;
	struct drm_connector *connector;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;

	if (!dp || !state || !encoder || !dp_mode)
		return -EINVAL;

	display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	/*
	 * atomic_check (msm_dp_bridge_atomic_check()) already computed and
	 * cached this commit's mode. Reuse it so pre_enable/enable agree with
	 * what check decided instead of each re-deriving it against
	 * dp->link->link_params, which msm_dp_display_prepare_link() may have
	 * changed via link training in between those two callbacks.
	 */
	if (dp->bridge && dp->bridge->encoder == encoder &&
	    msm_dp_bridge_get_cached_mode(dp->bridge, state, dp_mode))
		return 0;

	connector = drm_atomic_get_new_connector_for_encoder(state, encoder);
	crtc = connector ? drm_atomic_get_new_crtc_for_encoder(state, encoder) : NULL;
	if (!connector || !crtc) {
		/*
		 * This encoder isn't part of the current atomic state (e.g. a
		 * color-mgmt-only commit that never touched the connector), so
		 * its mode isn't changing. Report the already-applied mode
		 * instead of forcing callers to treat DSC as disabled, which
		 * would otherwise drop an active DSC reservation.
		 */
		*dp_mode = display->panel->msm_dp_mode;
		return 0;
	}

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	if (!conn_state || !crtc_state)
		return -EINVAL;

	return msm_dp_display_build_mode(dp, &connector->display_info,
					 &crtc_state->adjusted_mode,
					 conn_state->max_bpc, dp_mode);
}

int msm_dp_display_set_mode_helper(struct msm_dp *msm_dp_display,
				   struct drm_atomic_commit *state,
				   struct drm_encoder *drm_encoder,
				   struct msm_dp_panel *msm_dp_panel,
				   u32 bpp)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *crtc_state;
	struct msm_dp_display_mode mode;
	const struct msm_dp_display_mode *mst_mode;
	struct msm_dp_display_private *dp;
	int ret;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (!msm_dp_display->is_edp &&
	    drm_encoder == msm_dp_display->bridge->encoder) {
		ret = msm_dp_display_get_atomic_mode(msm_dp_display,
						     state, drm_encoder, &mode);
		if (ret)
			return ret;

		msm_dp_panel->msm_dp_mode = mode;
		dp->ctrl->wide_bus_en = dp->wide_bus_supported &&
			!mode.out_fmt_is_yuv_420;
		return 0;
	}

	mst_mode = msm_dp_mst_get_mode(msm_dp_display, drm_encoder, state);
	if (mst_mode) {
		msm_dp_panel->msm_dp_mode = *mst_mode;
		dp->ctrl->wide_bus_en = dp->wide_bus_supported &&
			!mst_mode->out_fmt_is_yuv_420;
		return 0;
	}

	crtc = drm_atomic_get_new_crtc_for_encoder(state, drm_encoder);
	if (!crtc)
		return 0;
	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);

	return msm_dp_display_set_mode(msm_dp_display, &crtc_state->adjusted_mode,
				       msm_dp_panel, bpp);
}

void msm_dp_display_atomic_pre_enable(struct msm_dp *msm_dp_display,
				      struct drm_atomic_commit *state)
{
	int rc = 0;
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	rc = msm_dp_display_set_mode_helper(msm_dp_display, state,
					    msm_dp_display->bridge->encoder, dp->panel, 0);
	if (rc) {
		DRM_ERROR("Failed to perform a mode set, rc=%d\n", rc);
		return;
	}

	rc = msm_dp_display_prepare_link(msm_dp_display);
	if (rc)
		DRM_ERROR("DP display prepare failed, rc=%d\n", rc);
}

int msm_dp_display_enable_helper_cb(struct msm_dp *msm_dp_display,
				    struct msm_dp_panel *msm_dp_panel,
				    const struct msm_dp_mst_slot_info *slots,
				    const struct msm_dp_display_enable_cb *cb)
{
	int rc;
	struct msm_dp_display_private *dp;
	struct drm_connector *connector = msm_dp_panel->connector;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (!msm_dp_display->link_ready)
		return -ENOLINK;

	rc = msm_dp_display_enable(dp, msm_dp_panel, slots);
	if (rc) {
		DRM_ERROR("DP display enable failed, rc=%d\n", rc);
		goto fail;
	}

	if (cb && cb->pre_post_enable) {
		rc = cb->pre_post_enable(cb->data);
		if (rc) {
			DRM_ERROR("DP display pre-post enable failed, rc=%d\n", rc);
			goto disable;
		}
	}

	rc = msm_dp_display_post_enable(msm_dp_display);
	if (rc) {
		DRM_ERROR("DP display post enable failed, rc=%d\n", rc);
		/*
		 * Disable the source stream before disabling downstream
		 * branch decompression, mirroring the normal MST teardown
		 * order in msm_dp_mst_stream_post_disable().
		 */
		msm_dp_display_disable(dp, msm_dp_panel);
		if (cb && cb->post_disable)
			cb->post_disable(cb->data);
		goto fail;
	}

	drm_dbg_dp(msm_dp_display->drm_dev, "type=%d Done\n", msm_dp_display->connector_type);

	return 0;

disable:
	msm_dp_display_disable(dp, msm_dp_panel);
fail:
	msm_dp_display_set_link_status_bad(connector);
	msm_dp_display_unprepare(msm_dp_display);
	return rc;
}

int msm_dp_display_enable_helper(struct msm_dp *msm_dp_display,
				 struct msm_dp_panel *msm_dp_panel,
				 const struct msm_dp_mst_slot_info *slots)
{
	return msm_dp_display_enable_helper_cb(msm_dp_display, msm_dp_panel,
					     slots, NULL);
}

void msm_dp_display_atomic_enable(struct msm_dp *msm_dp_display,
				  struct drm_atomic_commit *state)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	msm_dp_display_enable_helper(msm_dp_display, dp->panel, NULL);
}

void msm_dp_display_disable_helper(struct msm_dp *msm_dp_display,
				   struct msm_dp_panel *msm_dp_panel,
				   const struct msm_dp_mst_slot_info *slots)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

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
	if (!(msm_dp_display->active_stream_mask & BIT(msm_dp_panel->stream_id)))
		return;

	msm_dp_ctrl_push_vcpf(dp->ctrl, msm_dp_panel);
	msm_dp_ctrl_mst_timeslot_setup(dp->ctrl, slots);
	msm_dp_ctrl_mst_send_act(dp->ctrl, msm_dp_panel);
}

void msm_dp_display_atomic_disable(struct msm_dp *dp)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	msm_dp_display_disable_helper(dp, msm_dp_display->panel, NULL);
}

void msm_dp_display_unprepare(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	if (!msm_dp_display->link_ready) {
		drm_dbg_dp(dp->drm_dev, "Link already setup, return\n");
		return;
	}

	if (msm_dp_display->active_stream_mask) {
		drm_dbg_dp(dp->drm_dev, "stream still active, return\n");
		return;
	}

	/* dongle is still connected but sinks are disconnected */
	if (dp->link->sink_count == 0)
		msm_dp_link_psm_config(dp->link, &dp->link->link_caps, true);

	/*
	 * msm_dp_irq_hpd_handle() takes this same lock around
	 * msm_dp_ctrl_link_maintenance(), which touches the same FEC/DSC
	 * and clock state as off_link(); take it here too so an HPD IRQ
	 * can't run link maintenance concurrently with this teardown.
	 */
	scoped_guard(mutex, &dp->plugged_lock)
		msm_dp_ctrl_off_link(dp->ctrl, dp->panel);

	if (dp->link->sink_count == 0 || msm_dp_display->mst_active)
		/* re-init the PHY so that we can listen to Dongle disconnect */
		msm_dp_ctrl_reinit_phy(dp->ctrl);
	else
		msm_dp_display_host_phy_exit(dp);

	pm_runtime_put_sync(&msm_dp_display->pdev->dev);

	msm_dp_display->link_ready = false;
}

void msm_dp_display_atomic_post_disable_helper(struct msm_dp *dp, struct msm_dp_panel *msm_dp_panel)
{
	struct msm_dp_display_private *msm_dp_display;

	msm_dp_display = container_of(dp, struct msm_dp_display_private, msm_dp_display);

	if (dp->is_edp)
		msm_dp_hpd_unplug_handle(msm_dp_display);

	msm_dp_display_audio_notify_disable(msm_dp_display);

	msm_dp_display_disable(msm_dp_display, msm_dp_panel);

	drm_dbg_dp(dp->drm_dev, "type=%d Done\n", dp->connector_type);
}

void msm_dp_display_atomic_post_disable(struct msm_dp *msm_dp_display)
{
	struct msm_dp_display_private *dp;

	dp = container_of(msm_dp_display, struct msm_dp_display_private, msm_dp_display);

	msm_dp_display_atomic_post_disable_helper(msm_dp_display, dp->panel);

	msm_dp_display_unprepare(msm_dp_display);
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
		if (hpd_link_status == ISR_IRQ_HPD_PULSE_COUNT ||
		    event == DRM_CONNECTOR_DP_IRQ_HPD) {
			if (!dp->plugged)
				msm_dp_hpd_plug_handle(dp);

			msm_dp_irq_hpd_handle(dp);
		} else if (hpd_link_status == ISR_HPD_REPLUG_COUNT) {
			msm_dp_hpd_unplug_handle(dp);
			msm_dp_hpd_plug_handle(dp);
		} else {
			msm_dp_hpd_plug_handle(dp);
		}
	} else if (status == connector_status_disconnected) {
		msm_dp_hpd_unplug_handle(dp);
	}

	pm_runtime_put_sync(&msm_dp_display->pdev->dev);
}
