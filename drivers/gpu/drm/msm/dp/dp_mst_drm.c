// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <drm/drm_edid.h>
#include <drm/drm_fixed.h>
#include <drm/drm_atomic_helper.h>
#include <drm/display/drm_dp_mst_helper.h>
#include <linux/pm_runtime.h>

#include "msm_kms.h"
#include "dp_mst_drm.h"
#include "dp_ctrl.h"
#include "dp_panel.h"
#include "dp_aux.h"

#define to_dp_mst_connector(x) \
		container_of((x), struct msm_dp_mst_connector, connector)

#define MSM_DP_MST_HPD_IRQ_MAX_TRIES 30

struct msm_dp_mst_connector {
	struct drm_connector connector;
	struct drm_dp_mst_port *mst_port;
	struct msm_dp_mst *dp_mst;
	struct drm_dp_aux *dsc_aux;
	u8 dsc_dpcd[DP_DSC_RECEIVER_CAP_SIZE];
	u8 dsc_branch_caps[DP_DSC_BRANCH_CAP_SIZE];
};

struct msm_dp_mst_connector_state {
	struct drm_connector_state base;
	struct msm_dp_display_mode mode;
	struct msm_dp_link_info link_info;
};

#define to_msm_dp_mst_connector_state(x) \
	container_of((x), struct msm_dp_mst_connector_state, base)

#define to_dp_mst_state(x) \
	to_msm_dp_mst_connector_state(x)

struct msm_dp_mst_encoder {
	struct drm_encoder *enc;
	int stream_id;
	struct msm_dp_panel *dp_panel;
	struct drm_dp_aux *dsc_aux;
	struct drm_dp_aux *passthrough_aux;
	bool dsc_enabled;
};

struct msm_dp_mst {
	struct drm_dp_mst_topology_mgr mst_mgr;
	struct msm_dp_mst_encoder mst_encoders[DP_STREAM_MAX];
	struct msm_dp *msm_dp;
	struct msm_dp_link *link;
	struct msm_dp_panel *panel;
	struct drm_dp_aux *dp_aux;
	u32 max_streams;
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

static struct drm_connector_state *
msm_dp_mst_connector_create_state(struct drm_connector *connector)
{
	struct msm_dp_mst_connector_state *mst_state;

	mst_state = kzalloc_obj(*mst_state);
	if (!mst_state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_connector_state_init(&mst_state->base, connector);

	return &mst_state->base;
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
	.atomic_create_state = msm_dp_mst_connector_create_state,
	.destroy = dp_mst_connector_destroy,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_duplicate_state = msm_dp_mst_connector_duplicate_state,
	.atomic_destroy_state = msm_dp_mst_connector_destroy_state,
};

static void msm_dp_mst_read_dsc_caps(struct msm_dp_mst_connector *mst_conn)
{
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_dp_aux *aux = NULL;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	u8 dsc_dpcd[DP_DSC_RECEIVER_CAP_SIZE] = {};
	u8 dsc_branch_caps[DP_DSC_BRANCH_CAP_SIZE] = {};

	/*
	 * Probe the sleeping AUX transactions into local storage first, then
	 * publish dsc_aux/passthrough_aux under mst_lock in one go. These two
	 * fields are also read+written together under mst_lock in
	 * msm_dp_mst_stream_enable(); updating them here without that lock
	 * raced a concurrent stream enable against a transiently NULL/torn
	 * pair.
	 */
	if (mst->msm_dp->mst_fec) {
		struct drm_dp_aux *candidate = drm_dp_mst_dsc_aux_for_port(mst_conn->mst_port);

		if (candidate &&
		    !drm_dp_dpcd_read_data(candidate, DP_DSC_SUPPORT, dsc_dpcd,
					   sizeof(dsc_dpcd)) &&
		    drm_dp_sink_supports_dsc(dsc_dpcd) &&
		    !drm_dp_read_dpcd_caps(candidate, dpcd) &&
		    !(drm_dp_is_branch(dpcd) &&
		      drm_dp_dpcd_read_data(candidate, DP_DSC_BRANCH_OVERALL_THROUGHPUT_0,
					    dsc_branch_caps, sizeof(dsc_branch_caps))))
			aux = candidate;
	}

	guard(mutex)(&mst->mst_lock);

	mst_conn->dsc_aux = aux;
	mst_conn->mst_port->passthrough_aux = NULL;
	memcpy(mst_conn->dsc_dpcd, dsc_dpcd, sizeof(mst_conn->dsc_dpcd));
	memcpy(mst_conn->dsc_branch_caps, dsc_branch_caps, sizeof(mst_conn->dsc_branch_caps));

	if (aux)
		drm_dbg_dp(mst_conn->connector.dev,
			   "[CONNECTOR:%d:%s] DSC AUX=%s caps=%*ph branch=%*ph\n",
			   mst_conn->connector.base.id, mst_conn->connector.name, aux->name,
			   (int)sizeof(mst_conn->dsc_dpcd), mst_conn->dsc_dpcd,
			   (int)sizeof(mst_conn->dsc_branch_caps), mst_conn->dsc_branch_caps);
}

static struct msm_dp_panel *msm_dp_mst_panel_from_encoder(struct msm_dp_mst *mst,
							   struct drm_encoder *enc);

const struct msm_dp_display_mode *
msm_dp_mst_get_mode(struct msm_dp *dp, struct drm_encoder *encoder,
		    const struct drm_atomic_commit *state)
{
	struct msm_dp_mst *mst = dp->msm_dp_mst;
	struct drm_connector *connector;
	struct drm_connector_state *conn_state;
	struct msm_dp_panel *panel;

	connector = drm_atomic_get_new_connector_for_encoder(state, encoder);
	if (connector && connector->funcs == &msm_dp_drm_mst_connector_funcs &&
	    to_dp_mst_connector(connector)->dp_mst == mst) {
		conn_state = drm_atomic_get_new_connector_state(state, connector);
		if (conn_state)
			return &to_dp_mst_state(conn_state)->mode;
	}

	/*
	 * This encoder's connector isn't part of the current atomic state
	 * (e.g. a color-mgmt-only commit that never touched it); report the
	 * already-applied mode instead of NULL so callers don't treat a live
	 * DSC reservation as disabled.
	 */
	panel = msm_dp_mst_panel_from_encoder(mst, encoder);

	return panel ? &panel->msm_dp_mode : NULL;
}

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

static int msm_dp_mst_connector_get_modes(struct drm_connector *connector)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	const struct drm_edid *drm_edid;
	int rc;

	drm_edid = drm_dp_mst_edid_read(connector, &mst->mst_mgr, mst_conn->mst_port);
	drm_edid_connector_update(connector, drm_edid);

	rc = drm_edid_connector_add_modes(connector);

	drm_edid_free(drm_edid);
	msm_dp_mst_read_dsc_caps(mst_conn);

	return rc;
}

static enum drm_mode_status
msm_dp_mst_connector_mode_valid_raw(struct drm_connector *connector,
				    const struct drm_display_mode *mode,
				    bool *try_dsc)
{
	struct msm_dp_mst_connector *mst_conn;
	struct drm_dp_mst_port *mst_port;
	struct msm_dp *dp_display;
	enum drm_mode_status status;
	int required_pbn;

	*try_dsc = false;

	if (drm_connector_is_unregistered(connector))
		return MODE_ERROR;

	mst_conn = to_dp_mst_connector(connector);
	mst_port = mst_conn->mst_port;
	dp_display = mst_conn->dp_mst->msm_dp;

	/* Use minimum possible bpp (6bpc RGB, 8b10b) to avoid rejecting modes
	 * that would be feasible at the actual link bpp. mode_valid must not
	 * depend on negotiated parameters.
	 */
	required_pbn = drm_dp_calc_pbn_mode(mode->clock, (6 * 3) << 4);

	if (required_pbn > mst_port->full_pbn) {
		drm_dbg_dp(dp_display->drm_dev, "mode:%s not supported.\n", mode->name);
		*try_dsc = true;
		return MODE_CLOCK_HIGH;
	}

	status = msm_dp_display_mode_valid(dp_display, &connector->display_info, mode);

	/*
	 * MODE_BAD here means the uncompressed mode overflows the upstream
	 * physical link (msm_dp_display_can_use_dsc() always rejects MST), not
	 * a fixed limit like pixel clock or missing VSC SDP support. DSC can
	 * still make it fit, so let the caller retry with DSC accounted for.
	 */
	if (status == MODE_BAD)
		*try_dsc = true;

	return status;
}

static int msm_dp_mst_connector_atomic_check_raw(struct drm_connector *connector,
						 struct drm_atomic_commit *state)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;

	return drm_dp_atomic_release_time_slots(state, &mst->mst_mgr, mst_conn->mst_port);
}

static int msm_dp_mst_mode_pbn(struct msm_dp_mst *mst,
			       const struct msm_dp_display_mode *mode,
			       const struct msm_dp_link_info *link_info)
{
	u32 clock = mode->drm_mode.clock;
	u32 bpp = msm_dp_mode_bpp_x16(mode, link_info->num_lanes, true);

	if (mst->msm_dp->mst_fec)
		clock = DIV_ROUND_UP_ULL((u64)clock * MSM_DP_MST_FEC_PAYLOAD_DEN,
					 MSM_DP_MST_FEC_PAYLOAD_NUM);

	return drm_dp_calc_pbn_mode(clock, bpp);
}

static int msm_dp_mst_allocate(struct msm_dp_mst *mst,
			       struct drm_atomic_commit *state,
			       struct msm_dp_mst_connector *mst_conn,
			       const struct msm_dp_display_mode *mode,
			       const struct msm_dp_link_info *link_info)
{
	int pbn = msm_dp_mst_mode_pbn(mst, mode, link_info);
	int ret;

	if (pbn > mst_conn->mst_port->full_pbn)
		return -ENOSPC;

	ret = drm_dp_atomic_find_time_slots(state, &mst->mst_mgr,
					    mst_conn->mst_port, pbn);
	if (ret < 0)
		return ret;

	ret = drm_dp_mst_atomic_enable_dsc(state, mst_conn->mst_port, pbn,
					   mode->dsc_enabled);

	return ret < 0 ? ret : 0;
}

static int msm_dp_mst_next_raw_bpp(struct msm_dp_mst_connector *mst_conn,
				   unsigned int max_bpc,
				   const struct msm_dp_link_info *link_info,
				   struct msm_dp_display_mode *mode)
{
	static const u32 bpps[] = { 30, 24, 18 };
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	u32 max_bpp;
	unsigned int i;
	int ret;

	if (mode->dsc_enabled || mode->bpp <= 18)
		return -ENOSPC;

	max_bpp = clamp_t(u32, max_bpc ?: mst_conn->connector.display_info.bpc ?: 8,
			  6, 10) * 3;
	max_bpp = min(max_bpp, mode->bpp - 1);

	for (i = 0; i < ARRAY_SIZE(bpps); i++) {
		struct drm_display_mode drm_mode = mode->drm_mode;

		if (bpps[i] > max_bpp)
			continue;

		ret = msm_dp_display_init_mode(mst->msm_dp,
					       &mst_conn->connector.display_info,
					       &drm_mode, max_bpc, mode);
		if (ret)
			return ret;

		mode->bpp = bpps[i];
		if (msm_dp_mst_mode_pbn(mst, mode, link_info) <=
		    mst_conn->mst_port->full_pbn)
			return 0;
	}

	return -ENOSPC;
}

static bool msm_dp_mst_dsc_resources_fit(struct msm_dp_mst_connector *mst_conn,
					 struct drm_atomic_commit *state,
					 const struct msm_dp_display_mode *mode)
{
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_connector *connector;
	struct drm_connector_state *conn_state;
	const u8 *branch_caps = mst_conn->dsc_branch_caps;
	u32 encoders = mode->dsc_num_encoders;
	u32 clock = mode->drm_mode.clock;
	int i, limit;

	limit = drm_dp_dsc_branch_max_line_width(branch_caps);
	if (limit < 0 || (limit && mode->drm_mode.hdisplay > limit))
		return false;

	for_each_new_connector_in_state(state, connector, conn_state, i) {
		const struct msm_dp_display_mode *peer;
		struct msm_dp_mst_connector *peer_conn;
		struct drm_crtc_state *peer_crtc;

		if (connector == &mst_conn->connector || !conn_state->crtc ||
		    connector->funcs != &msm_dp_drm_mst_connector_funcs)
			continue;

		peer_conn = to_dp_mst_connector(connector);
		if (peer_conn->dp_mst != mst)
			continue;

		/*
		 * Count DPMS-off peers too: a peer with active=false can still
		 * hold its DSC reservation, so excluding it here would let a
		 * new allocation overcommit encoders/throughput against it.
		 */
		peer_crtc = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
		if (!peer_crtc)
			continue;

		peer = &to_dp_mst_state(conn_state)->mode;
		if (!peer->dsc_enabled)
			continue;

		encoders += peer->dsc_num_encoders;
		if (peer_conn->dsc_aux == mst_conn->dsc_aux)
			clock += peer->drm_mode.clock;
	}

	limit = drm_dp_dsc_branch_max_overall_throughput(branch_caps, true);

	return encoders <= mst->msm_dp->dsc_caps.num_encoders &&
		(!limit || clock <= limit);
}

static int msm_dp_mst_next_dsc(struct msm_dp_mst_connector *mst_conn,
			       unsigned int max_bpc, int stream_id,
			       const struct msm_dp_link_info *link_info,
			       struct msm_dp_display_mode *mode)
{
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_panel sink = {
		.link_info = *link_info,
		.fec_capability = DP_FEC_CAPABLE,
		.stream_id = stream_id,
	};
	unsigned int max_bpp;
	int ret;

	if (!mst_conn->dsc_aux || !mst->msm_dp->mst_fec || stream_id < 0)
		return -EOPNOTSUPP;

	max_bpp = mode->dsc_enabled ?
		(mode->dsc.bits_per_pixel >> 4) - 1 : 15;
	if (!mode->dsc_enabled) {
		struct drm_display_mode drm_mode = mode->drm_mode;

		ret = msm_dp_display_init_mode(mst->msm_dp,
					       &mst_conn->connector.display_info,
					       &drm_mode, max_bpc, mode);
		if (ret)
			return ret;
	}

	memcpy(sink.dsc_dpcd, mst_conn->dsc_dpcd, sizeof(sink.dsc_dpcd));
	for (; mode->bpp >= 24; mode->bpp -= 6) {
		/* A branch decompressor must still feed its uncompressed output link. */
		if (mst_conn->dsc_aux != &mst_conn->mst_port->aux &&
		    drm_dp_calc_pbn_mode(mode->drm_mode.clock, mode->bpp << 4) >
			    mst_conn->mst_port->full_pbn)
			continue;

		ret = msm_dp_dsc_prepare_bpp(&sink, &mst->msm_dp->dsc_caps,
					     mode, max_bpp, true);
		if (!ret)
			return 0;
	}

	return -ENOSPC;
}

static enum drm_mode_status
msm_dp_mst_connector_dsc_mode_valid(struct drm_connector *connector,
				    const struct drm_display_mode *mode)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp_display_mode candidate;
	struct msm_dp_link_info link_info;
	const u8 *branch_caps = mst_conn->dsc_branch_caps;
	int ret, limit;

	if (!mst_conn->dsc_aux || !mst->msm_dp->mst_fec)
		return MODE_CLOCK_HIGH;

	if (drm_connector_is_unregistered(connector))
		return MODE_OK;

	msm_dp_display_get_link_info(mst->msm_dp, &link_info);
	ret = msm_dp_display_build_mode(mst->msm_dp, &connector->display_info,
					mode, 6, &candidate);
	if (ret && ret != -ENOSPC) {
		if (ret == -ERANGE)
			return MODE_CLOCK_HIGH;
		if (ret == -EOPNOTSUPP && candidate.out_fmt_is_yuv_420)
			return MODE_NO_420;
		return MODE_BAD;
	}

	if (!ret && msm_dp_mst_mode_pbn(mst, &candidate, &link_info) <=
		    mst_conn->mst_port->full_pbn)
		return MODE_OK;

	limit = drm_dp_dsc_branch_max_line_width(branch_caps);
	if (limit < 0 || (limit && mode->hdisplay > limit))
		return MODE_BAD;

	limit = drm_dp_dsc_branch_max_overall_throughput(branch_caps, true);
	if (limit < 0 || (limit && mode->clock > limit))
		return MODE_CLOCK_HIGH;

	while (!msm_dp_mst_next_dsc(mst_conn, 0, DP_STREAM_0, &link_info,
				    &candidate))
		if (msm_dp_mst_mode_pbn(mst, &candidate, &link_info) <=
		    mst_conn->mst_port->full_pbn)
			return MODE_OK;

	return MODE_CLOCK_HIGH;
}

static enum drm_mode_status msm_dp_mst_connector_mode_valid(struct drm_connector *connector,
							    const struct drm_display_mode *mode)
{
	enum drm_mode_status status;
	bool try_dsc;

	status = msm_dp_mst_connector_mode_valid_raw(connector, mode, &try_dsc);
	if (!try_dsc)
		return status;

	return msm_dp_mst_connector_dsc_mode_valid(connector, mode);
}

static int msm_dp_mst_connector_atomic_check(struct drm_connector *connector,
					     struct drm_atomic_commit *state)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_connector_state *conn_state;
	struct drm_connector_state *old_conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_dp_mst_topology_state *mst_state;
	struct drm_dp_mst_atomic_payload *payload;
	int ret;

	if (!mst->msm_dp->mst_fec)
		return msm_dp_mst_connector_atomic_check_raw(connector, state);

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	old_conn_state = drm_atomic_get_old_connector_state(state, connector);
	if (!conn_state->crtc && !old_conn_state->crtc)
		return msm_dp_mst_connector_atomic_check_raw(connector, state);

	crtc_state = conn_state->crtc ?
		drm_atomic_get_new_crtc_state(state, conn_state->crtc) : NULL;
	if (!crtc_state || drm_atomic_crtc_needs_modeset(crtc_state)) {
		mst_state = drm_atomic_get_mst_topology_state(state, &mst->mst_mgr);
		if (IS_ERR(mst_state))
			return PTR_ERR(mst_state);

		/* DSC decisions share the topology budget, so recheck active peers. */
		list_for_each_entry(payload, &mst_state->payloads, next) {
			struct drm_connector *payload_connector = payload->port->connector;

			if (!payload_connector)
				continue;

			conn_state = drm_atomic_get_connector_state(state, payload_connector);
			if (IS_ERR(conn_state))
				return PTR_ERR(conn_state);
			if (!conn_state->crtc)
				continue;

			crtc_state = drm_atomic_get_crtc_state(state, conn_state->crtc);
			if (IS_ERR(crtc_state))
				return PTR_ERR(crtc_state);
			crtc_state->mode_changed = true;

			/*
			 * The core's plane-collection pass over the committing
			 * CRTC already ran before this connector's atomic_check,
			 * so pull in this peer CRTC's planes explicitly.
			 */
			ret = drm_atomic_add_affected_planes(state, conn_state->crtc);
			if (ret)
				return ret;
		}
	}

	return msm_dp_mst_connector_atomic_check_raw(connector, state);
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

		if (!dp_panel->connector)
			continue;

		payload = drm_atomic_get_mst_payload_state(mst_state,
				to_dp_mst_connector(dp_panel->connector)->mst_port);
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

static bool msm_dp_mst_aux_in_use(struct msm_dp_mst *mst,
				  struct drm_dp_aux *aux, bool passthrough)
{
	int i;

	for (i = 0; i < mst->max_streams; i++) {
		struct msm_dp_mst_encoder *enc = &mst->mst_encoders[i];

		if (enc->dsc_enabled &&
		    (passthrough ? enc->passthrough_aux : enc->dsc_aux) == aux)
			return true;
	}

	return false;
}

static int msm_dp_mst_dsc_update(struct drm_dp_aux *aux, u8 flag, bool enable)
{
	u8 old, value;
	int ret;

	ret = drm_dp_dpcd_read_byte(aux, DP_DSC_ENABLE, &old);
	if (ret)
		return ret;

	value = old;
	if (enable)
		value |= flag;
	else
		value &= ~flag;

	if (value == old)
		return 0;

	return drm_dp_dpcd_write_byte(aux, DP_DSC_ENABLE, value);
}

static int msm_dp_mst_passthrough_update(struct drm_dp_aux *aux, bool enable)
{
	return msm_dp_mst_dsc_update(aux, DP_DSC_PASSTHROUGH_EN, enable);
}

/* mst_lock protects shared decompression and pass-through AUX users. */
static int msm_dp_mst_set_decompression(struct msm_dp_mst *mst,
					struct msm_dp_mst_encoder *enc,
					bool enable)
{
	struct drm_dp_aux *passthrough = enc->passthrough_aux;
	struct drm_dp_aux *aux = enc->dsc_aux;
	bool set_passthrough = false;
	int ret = 0;

	if (enable == enc->dsc_enabled)
		return 0;
	if (!aux)
		return -EOPNOTSUPP;

	if (enable) {
		if (passthrough && !msm_dp_mst_aux_in_use(mst, passthrough, true)) {
			ret = msm_dp_mst_passthrough_update(passthrough, true);
			if (ret)
				return ret;
			set_passthrough = true;
		}

		if (!msm_dp_mst_aux_in_use(mst, aux, false))
			ret = msm_dp_mst_dsc_update(aux, DP_DECOMPRESSION_EN, true);
		if (ret) {
			if (set_passthrough)
				msm_dp_mst_passthrough_update(passthrough, false);
			return ret;
		}

		enc->dsc_enabled = true;
	} else {
		enc->dsc_enabled = false;
		/* Keep physical branch decompression on until link teardown. */
		if (aux != mst->dp_aux && !msm_dp_mst_aux_in_use(mst, aux, false))
			ret = msm_dp_mst_dsc_update(aux, DP_DECOMPRESSION_EN, false);
		if (passthrough && !msm_dp_mst_aux_in_use(mst, passthrough, true)) {
			int passthrough_ret;

			passthrough_ret = msm_dp_mst_passthrough_update(passthrough, false);
			if (!ret)
				ret = passthrough_ret;
		}
	}

	drm_dbg_dp(mst->msm_dp->drm_dev,
		   "MST stream=%d decompression=%d AUX=%s ret=%d\n",
		   enc->stream_id, enc->dsc_enabled, aux->name, ret);

	return ret;
}

static void msm_dp_mst_clear_dsc_state_locked(struct msm_dp_mst *mst)
{
	/*
	 * On hot-unplug the branch device is already gone, so AUX writes
	 * below would just time out against a dead link. Skip them and only
	 * clear the software state.
	 */
	bool connected = msm_dp_aux_is_link_connected(mst->dp_aux);
	int i;

	for (i = 0; i < mst->max_streams; i++) {
		struct msm_dp_mst_encoder *enc = &mst->mst_encoders[i];
		int ret = 0;

		if (connected) {
			if (enc->dsc_aux)
				ret = msm_dp_mst_dsc_update(enc->dsc_aux,
							    DP_DECOMPRESSION_EN, false);
			if (enc->passthrough_aux) {
				int passthrough_ret;

				passthrough_ret =
					msm_dp_mst_passthrough_update(enc->passthrough_aux, false);
				if (!ret)
					ret = passthrough_ret;
			}
			if (ret)
				drm_warn(mst->msm_dp->drm_dev,
					 "failed to clear MST DSC stream %d: %d\n",
					 enc->stream_id, ret);
		}

		enc->dsc_enabled = false;
		enc->dsc_aux = NULL;
		enc->passthrough_aux = NULL;
	}
}

struct msm_dp_mst_decompression_cb_data {
	struct msm_dp_mst *mst;
	struct msm_dp_mst_encoder *enc;
};

static int msm_dp_mst_enable_decompression_cb(void *data)
{
	struct msm_dp_mst_decompression_cb_data *cb_data = data;

	return msm_dp_mst_set_decompression(cb_data->mst, cb_data->enc, true);
}

static void msm_dp_mst_disable_decompression_cb(void *data)
{
	struct msm_dp_mst_decompression_cb_data *cb_data = data;

	msm_dp_mst_set_decompression(cb_data->mst, cb_data->enc, false);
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
	struct msm_dp_mst_encoder *mst_enc = &mst->mst_encoders[panel->stream_id];
	struct drm_dp_mst_port *port = mst_conn->mst_port;
	struct drm_dp_mst_topology_state *mst_state =
		drm_atomic_get_new_mst_topology_state(state, &mst->mst_mgr);
	struct drm_dp_mst_atomic_payload *payload =
		drm_atomic_get_mst_payload_state(mst_state, port);
	struct msm_dp_mst_connector_state *mst_state_data;
	struct msm_dp_mst_decompression_cb_data cb_data = {
		.mst = mst,
		.enc = mst_enc,
	};
	struct msm_dp_display_enable_cb enable_cb = {
		.pre_post_enable = msm_dp_mst_enable_decompression_cb,
		.post_disable = msm_dp_mst_disable_decompression_cb,
		.data = &cb_data,
	};
	struct msm_dp_display_enable_cb *cb = NULL;
	struct drm_connector_state *conn_state;
	struct msm_dp_mst_slot_info slots[DP_STREAM_MAX] = {};
	int rc;

	guard(mutex)(&mst->mst_lock);

	drm_connector_get(connector);
	panel->connector = connector;
	conn_state = drm_atomic_get_new_connector_state(state, connector);
	mst_state_data = to_dp_mst_state(conn_state);
	panel->link_info = mst_state_data->link_info;
	mst_enc->dsc_aux = mst_conn->dsc_aux;
	mst_enc->passthrough_aux = port->passthrough_aux;

	rc = msm_dp_display_set_mode_helper(dp_display, state, encoder, panel, 0);
	if (rc) {
		drm_err(dp_display->drm_dev,
			"[MST] stream:%u set_mode failed rc=%d\n", panel->stream_id, rc);
		goto fail;
	}

	rc = msm_dp_display_prepare_link(dp_display);
	if (rc) {
		drm_err(dp_display->drm_dev,
			"[MST] stream:%u prepare_link failed rc=%d\n", panel->stream_id, rc);
		goto fail;
	}

	drm_dp_mst_update_slots(mst_state, DP_CAP_ANSI_8B10B);

	rc = drm_dp_add_payload_part1(&mst->mst_mgr, mst_state, payload);
	if (rc)
		goto fail;

	msm_dp_mst_collect_slots(mst, mst_state, slots);

	drm_dbg_kms(dp_display->drm_dev,
		    "[MST] stream:%u timeslots vc_start:%d slots:%d pbn:%d\n",
		    panel->stream_id, payload->vc_start_slot,
		    payload->time_slots, payload->pbn);

	if (panel->msm_dp_mode.dsc_enabled)
		cb = &enable_cb;

	rc = msm_dp_display_enable_helper_cb(dp_display, panel, slots, cb);
	if (rc) {
		if (!dp_display->active_stream_mask)
			msm_dp_mst_clear_dsc_state_locked(mst);
		goto fail;
	}

	drm_dp_check_act_status(&mst->mst_mgr);

	drm_dp_add_payload_part2(&mst->mst_mgr, payload);

	return 0;

fail:
	msm_dp_display_set_link_status_bad(connector);
	msm_dp_display_unprepare(dp_display);
	drm_err(dp_display->drm_dev, "MST stream %u enable failed: %d\n",
		panel->stream_id, rc);

	return rc;
}

void msm_dp_mst_stream_disable(struct drm_encoder *encoder,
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

	guard(mutex)(&mst->mst_lock);

	/*
	 * If the enable that set up this stream failed before
	 * drm_dp_add_payload_part1() ran, old_payload was never actually added
	 * to the payload table and vc_start_slot is still -1. Removing it anyway
	 * would make drm_dp_remove_payload_part2() shift every other valid
	 * payload's vc_start_slot and underflow mgr->payload_count/next_start_slot.
	 */
	if (old_payload && old_payload->vc_start_slot >= 0) {
		drm_dp_remove_payload_part1(&mst->mst_mgr, new_mst_state, new_payload);

		drm_dp_remove_payload_part2(&mst->mst_mgr, new_mst_state, old_payload, new_payload);
	}

	msm_dp_mst_collect_slots(mst, new_mst_state, slots);

	drm_dbg_kms(mst->msm_dp->drm_dev,
		    "[MST] stream:%u timeslots vc_start:%d slots:%d pbn:%d\n",
		    panel->stream_id, new_payload->vc_start_slot,
		    new_payload->time_slots, new_payload->pbn);

	if (!msm_dp_display_is_plugged(mst->msm_dp))
		return;

	msm_dp_display_disable_helper(mst->msm_dp, panel, slots);

	drm_dp_check_act_status(&mst->mst_mgr);
}

static bool msm_dp_mst_link_needed(struct msm_dp_mst *mst,
				   struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_connector *connector;
	int i;

	for_each_new_connector_in_state(state, connector, conn_state, i) {
		if (connector->funcs != &msm_dp_drm_mst_connector_funcs ||
		    to_dp_mst_connector(connector)->dp_mst != mst ||
		    !conn_state->crtc)
			continue;

		crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
		if (crtc_state && crtc_state->active)
			return true;
	}

	return false;
}

void msm_dp_mst_stream_post_disable(struct drm_encoder *encoder,
				    struct drm_atomic_commit *state)
{
	struct drm_connector *connector = drm_atomic_get_old_connector_for_encoder(state, encoder);
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct msm_dp *dp_display = mst->msm_dp;
	struct msm_dp_panel *panel = msm_dp_mst_panel_from_encoder(mst, encoder);
	struct msm_dp_mst_encoder *mst_enc = &mst->mst_encoders[panel->stream_id];

	guard(mutex)(&mst->mst_lock);

	msm_dp_display_atomic_post_disable_helper(mst->msm_dp, panel);
	msm_dp_mst_set_decompression(mst, mst_enc, false);

	/*
	 * msm_dp_mst_set_decompression() deliberately leaves the physical
	 * branch's own DP_DECOMPRESSION_EN set across stream teardown so a
	 * sibling stream sharing that branch AUX doesn't see it toggled off
	 * and back on. But once this was the last active stream, no sibling
	 * is coming to turn it off later: msm_dp_mst_clear_dsc_state() only
	 * runs on full unplug, not on an ordinary DPMS-off/suspend that
	 * leaves the hub connected. Clear it here instead of leaking it on
	 * until the next hot-unplug.
	 */
	if (!dp_display->active_stream_mask && mst_enc->dsc_aux == mst->dp_aux &&
	    msm_dp_aux_is_link_connected(mst->dp_aux)) {
		int ret = msm_dp_mst_dsc_update(mst->dp_aux, DP_DECOMPRESSION_EN, false);

		if (ret)
			drm_warn(dp_display->drm_dev,
				 "failed to clear physical branch decompression: %d\n", ret);
	}

	/*
	 * The port's dsc_aux/passthrough_aux can be freed on hot-unplug; drop
	 * these cached pointers now so a later clear-all pass can't dereference
	 * them after the port is gone. msm_dp_mst_stream_enable() repopulates
	 * them fresh on every enable.
	 */
	mst_enc->dsc_aux = NULL;
	mst_enc->passthrough_aux = NULL;

	if (!msm_dp_mst_link_needed(mst, state))
		msm_dp_display_unprepare(mst->msm_dp);

	panel->connector = NULL;

	drm_connector_put(connector);
}

int msm_dp_mst_stream_atomic_check(struct drm_encoder *enc,
				   struct drm_crtc_state *crtc_state,
				   struct drm_connector_state *conn_state)
{
	struct msm_dp_mst_connector *mst_conn = to_dp_mst_connector(conn_state->connector);
	struct msm_dp_mst *mst = mst_conn->dp_mst;
	struct drm_atomic_commit *state = crtc_state->state;
	struct drm_dp_mst_topology_state *mst_state;
	struct drm_dp_mst_port *failing_port;
	struct drm_connector *connector;
	struct drm_connector_state *peer_state, *best;
	struct msm_dp_display_mode candidate, selected;
	struct msm_dp_link_info link_info;
	int i, ret, saving, best_saving, stream_id;

	/*
	 * Allocate on every modeset regardless of active: an enable=true,
	 * active=false commit still needs its payload/DSC resources reserved
	 * now, since a later active-only DPMS-ON commit skips this check and
	 * would otherwise enable DSC with nothing allocated.
	 */
	if (!conn_state->crtc || !drm_atomic_crtc_needs_modeset(crtc_state))
		return 0;

	msm_dp_display_get_link_info(mst->msm_dp, &link_info);
	if (!link_info.rate || !is_lane_count_valid(link_info.num_lanes))
		return -EINVAL;

	mst_state = drm_atomic_get_mst_topology_state(state, &mst->mst_mgr);
	if (IS_ERR(mst_state))
		return PTR_ERR(mst_state);
	mst_state->pbn_div = drm_dp_get_vc_payload_bw(link_info.rate, link_info.num_lanes);

	/* Allocate raw modes first, then add compression only when required. */
	for_each_new_connector_in_state(state, connector, peer_state, i) {
		struct msm_dp_mst_connector_state *peer_mst_state;
		struct drm_crtc_state *peer_crtc;
		struct msm_dp_display_mode *mode;

		if (!peer_state->crtc ||
		    connector->funcs != &msm_dp_drm_mst_connector_funcs ||
		    to_dp_mst_connector(connector)->dp_mst != mst)
			continue;

		/* DPMS-off peers can still hold a live reservation; see below. */
		peer_crtc = drm_atomic_get_new_crtc_state(state, peer_state->crtc);
		if (!peer_crtc)
			continue;

		/*
		 * A peer connector can end up in this state for an unrelated
		 * reason (e.g. a non-modeset property change bundled into the
		 * same commit) without msm_dp_mst_connector_atomic_check()
		 * having forced mode_changed on it. Recomputing its mode and
		 * reallocating its payload here would desync mst_state from
		 * the live stream and hub VC payload table.
		 */
		if (peer_crtc != crtc_state && !drm_atomic_crtc_needs_modeset(peer_crtc))
			continue;

		peer_mst_state = to_dp_mst_state(peer_state);
		peer_mst_state->link_info = link_info;
		mode = &peer_mst_state->mode;
		stream_id = msm_dp_mst_encoder_stream_id(mst, peer_state->best_encoder);
		ret = msm_dp_display_build_mode(mst->msm_dp, &connector->display_info,
						&peer_crtc->adjusted_mode,
						peer_state->max_bpc, mode);
		if (ret == -ENOSPC)
			ret = msm_dp_mst_next_dsc(to_dp_mst_connector(connector),
						  peer_state->max_bpc, stream_id,
						  &link_info, mode);
		if (ret)
			return ret;

		for (;;) {
			ret = msm_dp_mst_allocate(mst, state,
						  to_dp_mst_connector(connector),
						  mode, &link_info);
			if (!ret)
				break;
			if (ret != -ENOSPC)
				return ret;

			candidate = *mode;
			ret = msm_dp_mst_next_raw_bpp(to_dp_mst_connector(connector),
						      peer_state->max_bpc,
						      &link_info, &candidate);
			if (ret == -ENOSPC)
				ret = msm_dp_mst_next_dsc(to_dp_mst_connector(connector),
							  peer_state->max_bpc,
							  stream_id, &link_info,
							  &candidate);
			if (ret)
				return ret;

			*mode = candidate;
		}
	}

	for (;;) {
		ret = drm_dp_mst_atomic_check_mgr(state, &mst->mst_mgr, mst_state,
						  &failing_port);
		if (ret != -ENOSPC)
			break;

		best = NULL;
		best_saving = 0;
		for_each_new_connector_in_state(state, connector, peer_state, i) {
			struct msm_dp_mst_connector *peer_conn;
			struct drm_crtc_state *peer_crtc;
			const struct msm_dp_display_mode *mode;
			const struct msm_dp_link_info *peer_link;
			bool resources_fit;

			if (!peer_state->crtc ||
			    connector->funcs != &msm_dp_drm_mst_connector_funcs)
				continue;

			peer_conn = to_dp_mst_connector(connector);
			if (peer_conn->dp_mst != mst ||
			    (failing_port && failing_port != peer_conn->mst_port &&
			     !drm_dp_mst_port_downstream_of_parent(&mst->mst_mgr,
							  peer_conn->mst_port,
							  failing_port)))
				continue;

			peer_crtc = drm_atomic_get_new_crtc_state(state, peer_state->crtc);
			if (!peer_crtc)
				continue;

			/* See the matching check in the allocation loop above. */
			if (peer_crtc != crtc_state && !drm_atomic_crtc_needs_modeset(peer_crtc))
				continue;

			mode = &to_dp_mst_state(peer_state)->mode;
			peer_link = &to_dp_mst_state(peer_state)->link_info;
			candidate = *mode;
			stream_id = msm_dp_mst_encoder_stream_id(mst, peer_state->best_encoder);
			ret = msm_dp_mst_next_raw_bpp(peer_conn, peer_state->max_bpc,
						      peer_link, &candidate);
			if (ret == -ENOSPC)
				ret = msm_dp_mst_next_dsc(peer_conn, peer_state->max_bpc,
							  stream_id, peer_link, &candidate);
			resources_fit = !candidate.dsc_enabled ||
				msm_dp_mst_dsc_resources_fit(peer_conn, state, &candidate);
			if (ret || !resources_fit)
				continue;

			saving = msm_dp_mst_mode_pbn(mst, mode, peer_link) -
				msm_dp_mst_mode_pbn(mst, &candidate, peer_link);
			if (saving <= best_saving)
				continue;

			best = peer_state;
			best_saving = saving;
			selected = candidate;
		}

		if (!best)
			return -ENOSPC;

		to_dp_mst_state(best)->mode = selected;
		ret = msm_dp_mst_allocate(mst, state,
					  to_dp_mst_connector(best->connector), &selected,
					  &to_dp_mst_state(best)->link_info);
		if (ret)
			return ret;
	}

	if (ret)
		return ret;

	for_each_new_connector_in_state(state, connector, peer_state, i) {
		const struct msm_dp_display_mode *mode;
		const struct msm_dp_link_info *peer_link;
		struct drm_crtc_state *peer_crtc;

		if (!peer_state->crtc ||
		    connector->funcs != &msm_dp_drm_mst_connector_funcs ||
		    to_dp_mst_connector(connector)->dp_mst != mst)
			continue;

		peer_crtc = drm_atomic_get_new_crtc_state(state, peer_state->crtc);
		if (!peer_crtc)
			continue;

		mode = &to_dp_mst_state(peer_state)->mode;
		peer_link = &to_dp_mst_state(peer_state)->link_info;
		if (mode->dsc_enabled &&
		    !msm_dp_mst_dsc_resources_fit(to_dp_mst_connector(connector),
						 state, mode))
			return -ENOSPC;

		drm_dbg_dp(mst->msm_dp->drm_dev,
			   "[CONNECTOR:%d:%s] clock=%d bpp=%u DSC=%d pbn=%d\n",
			   connector->base.id, connector->name, mode->drm_mode.clock,
			   mode->bpp, mode->dsc_enabled,
			   msm_dp_mst_mode_pbn(mst, mode, peer_link));
	}

	return 0;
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

static void msm_dp_mst_clear_dsc_state(struct msm_dp_mst *mst)
{
	guard(mutex)(&mst->mst_lock);

	msm_dp_mst_clear_dsc_state_locked(mst);
}

int msm_dp_mst_display_set_mgr_state(struct msm_dp *dp_display, bool state)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;
	int rc;
	bool mst_fec;

	if (!state)
		msm_dp_mst_clear_dsc_state(mst);

	mst_fec = state && drm_dp_sink_supports_fec(mst->panel->fec_capability) &&
		dp_display->dsc_caps.num_encoders &&
		msm_dp_wide_bus_available(dp_display);
	dp_display->mst_fec = mst_fec;

	rc = drm_dp_mst_topology_mgr_set_mst(&mst->mst_mgr, state);
	if (rc < 0) {
		drm_err(dp_display->drm_dev,
			"[MST] failed to set topology mgr state to %d rc:%d\n", state, rc);
		dp_display->mst_fec = false;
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
		if (esi[1] & DP_CP_IRQ)
			ack[1] |= DP_CP_IRQ;
		if (!ack[1])
			break;

		rc = drm_dp_dpcd_write_byte(mst->dp_aux, esi_res, ack[1]);
		if (rc < 0) {
			DRM_ERROR("DPCD esi_res failed. rc=%d\n", rc);
			return;
		}

		drm_dp_mst_hpd_irq_send_new_request(&mst->mst_mgr);
	}
}

/* Whether @conn is an MST connector of @mst that is enabled in @state. */
static bool msm_dp_mst_conn_enabled(struct drm_connector *conn,
				    struct msm_dp_mst *mst,
				    struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state;

	if (conn->funcs != &msm_dp_drm_mst_connector_funcs ||
	    to_dp_mst_connector(conn)->dp_mst != mst)
		return false;

	conn_state = drm_atomic_get_new_connector_state(state, conn) ?: conn->state;

	return conn_state->crtc;
}

static struct drm_encoder *
msm_dp_mst_atomic_best_encoder(struct drm_connector *connector, struct drm_atomic_commit *state)
{
	struct msm_dp_mst *mst = to_dp_mst_connector(connector)->dp_mst;
	struct drm_connector_list_iter conn_iter;
	struct drm_encoder *enc = NULL;
	struct drm_connector *iter;
	unsigned long used = 0;
	int stream;

	/*
	 * The core calls this twice per check, and relies on seeing the encoder
	 * change to run steal_encoder(). So decide from the committed encoders
	 * only, never write the connector state, and make the result depend
	 * only on which connectors are enabled in @state.
	 *
	 * A connector that stays enabled keeps its stream.
	 */
	if (connector->state->best_encoder)
		return connector->state->best_encoder;

	/* Reserve the streams kept by the other connectors that stay enabled. */
	drm_connector_list_iter_begin(connector->dev, &conn_iter);
	drm_for_each_connector_iter(iter, &conn_iter) {
		if (!msm_dp_mst_conn_enabled(iter, mst, state) ||
		    !iter->state->best_encoder)
			continue;

		stream = msm_dp_mst_encoder_stream_id(mst, iter->state->best_encoder);
		if (stream >= 0)
			__set_bit(stream, &used);
	}
	drm_connector_list_iter_end(&conn_iter);

	/*
	 * Hand out the remaining streams to the newly enabled connectors in
	 * connector list order, lowest stream first, until we reach @connector.
	 */
	drm_connector_list_iter_begin(connector->dev, &conn_iter);
	drm_for_each_connector_iter(iter, &conn_iter) {
		if (!msm_dp_mst_conn_enabled(iter, mst, state) ||
		    iter->state->best_encoder)
			continue;

		stream = find_first_zero_bit(&used, mst->max_streams);
		if (stream >= mst->max_streams)
			break;

		if (iter == connector) {
			enc = mst->mst_encoders[stream].enc;
			break;
		}
		__set_bit(stream, &used);
	}
	drm_connector_list_iter_end(&conn_iter);

	return enc;
}

/* DRM MST callbacks */
static const struct drm_connector_helper_funcs msm_dp_drm_mst_connector_helper_funcs = {
	.get_modes =    msm_dp_mst_connector_get_modes,
	.detect_ctx =   msm_dp_mst_connector_detect,
	.mode_valid =   msm_dp_mst_connector_mode_valid,
	.atomic_best_encoder = msm_dp_mst_atomic_best_encoder,
	.atomic_check = msm_dp_mst_connector_atomic_check,
};

static struct drm_connector *
msm_dp_mst_add_connector(struct drm_dp_mst_topology_mgr *mgr,
			 struct drm_dp_mst_port *port, const char *pathprop)
{
	struct msm_dp_mst *mst = container_of(mgr, struct msm_dp_mst, mst_mgr);
	struct drm_device *dev = mst->msm_dp->drm_dev;
	struct drm_connector_state *conn_state;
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

	conn_state = connector->funcs->atomic_create_state(connector);
	if (IS_ERR(conn_state)) {
		rc = PTR_ERR(conn_state);
		goto err_connector;
	}
	connector->state = conn_state;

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

	mst_conn->mst_port = port;
	drm_dp_mst_get_port_malloc(port);
	msm_dp_mst_read_dsc_caps(mst_conn);

	drm_object_attach_property(&connector->base,
				   dev->mode_config.path_property, 0);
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

void msm_dp_mst_set_panel(struct msm_dp *dp_display, struct msm_dp_panel *panel)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	mst->panel = panel;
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

unsigned int msm_dp_mst_get_max_streams(struct msm_dp *dp_display)
{
	struct msm_dp_mst *mst = dp_display->msm_dp_mst;

	return mst ? mst->max_streams : 1;
}

int msm_dp_mst_atomic_check(struct drm_atomic_commit *state)
{
	struct msm_drm_private *priv = state->dev->dev_private;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(priv->kms->dp); i++) {
		struct msm_dp *dp = priv->kms->dp[i];
		struct drm_connector_state *conn_state;
		struct msm_dp_mst *mst;

		if (!dp || !dp->msm_dp_mst)
			continue;

		conn_state = drm_atomic_get_new_connector_state(state, dp->connector);
		if (!conn_state)
			continue;

		mst = dp->msm_dp_mst;
		ret = drm_dp_mst_root_conn_atomic_check(conn_state, &mst->mst_mgr);
		if (ret)
			return ret;
	}

	return drm_dp_mst_atomic_check(state);
}

void msm_dp_mst_atomic_wait_for_dependencies(struct drm_atomic_commit *state)
{
	drm_dp_mst_atomic_wait_for_dependencies(state);
}

int msm_dp_mst_atomic_setup_commit(struct drm_atomic_commit *state)
{
	return drm_dp_mst_atomic_setup_commit(state);
}
