// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Qualcomm Innovation Center, Inc. All rights reserved. */

#include <linux/gcd.h>
#include <drm/display/drm_dsc_helper.h>

#include "dp_dsc.h"

#define MSM_DP_DSC_TGT_BPP	8

/*
 * Below this, groups_total in drm_dsc_compute_rc_parameters() can drop to
 * <= 71 with slice_height's new >= 8 floor, truncating the u16
 * slice_bpg_offset, and slice_bits can underflow against num_extra_mux_bits.
 */
#define MSM_DP_DSC_MIN_SLICE_WIDTH	32

u32 msm_dp_dsc_line_bytes(const struct drm_dsc_config *dsc, unsigned int lanes,
			  bool is_mst)
{
	if (is_mst)
		/* MST MTP slots align each slice to 4 bytes with 4 bytes of EOC. */
		return (roundup(dsc->slice_chunk_size, 4) + 4) * dsc->slice_count;

	/* Each slice ends with lane padding and one EOC symbol per lane. */
	return (roundup(dsc->slice_chunk_size, lanes) + lanes) * dsc->slice_count;
}

u32 msm_dp_mode_bpp_x16(const struct msm_dp_display_mode *mode, unsigned int lanes,
			bool is_mst)
{
	if (mode->dsc_enabled)
		return DIV_ROUND_UP(msm_dp_dsc_line_bytes(&mode->dsc, lanes, is_mst) * 8 * 16,
				    mode->drm_mode.hdisplay);

	return (mode->bpp << 4) / (mode->out_fmt_is_yuv_420 ? 2 : 1);
}

bool msm_dp_dsc_fits_link(const struct msm_dp_display_mode *mode,
			  unsigned int rate, unsigned int lanes, bool is_mst)
{
	u64 required, available;
	u32 fec_num = is_mst ? MSM_DP_MST_FEC_PAYLOAD_NUM : MSM_DP_FEC_PAYLOAD_NUM;
	u32 fec_den = is_mst ? MSM_DP_MST_FEC_PAYLOAD_DEN : MSM_DP_FEC_PAYLOAD_DEN;

	if (!rate || !is_lane_count_valid(lanes) || mode->drm_mode.hdisplay <= 0)
		return false;

	required = (u64)mode->drm_mode.clock *
		   msm_dp_dsc_line_bytes(&mode->dsc, lanes, is_mst) * 8 * fec_den;
	available = (u64)rate * lanes * 8 * mode->drm_mode.hdisplay * fec_num;

	return required <= available;
}

static bool msm_dp_dsc_bpc_supported(const u8 *dpcd, u8 bpc)
{
	u8 bpcs[3];
	int i, count;

	count = drm_dp_dsc_sink_supported_input_bpcs(dpcd, bpcs);
	for (i = 0; i < count; i++)
		if (bpcs[i] == bpc)
			return true;

	return false;
}

static bool msm_dp_dsc_source_supported(const struct msm_dp_dsc_caps *caps,
					const struct msm_dp_panel *panel,
					const struct msm_dp_display_mode *mode)
{
	const struct drm_display_mode *drm_mode = &mode->drm_mode;

	if (!caps->num_encoders || panel->stream_id > DP_STREAM_1 ||
	    mode->out_fmt_is_yuv_420)
		return false;

	/* DP wide-bus halves every horizontal timing value. */
	return !((drm_mode->hdisplay | drm_mode->hsync_start |
		  drm_mode->hsync_end | drm_mode->htotal) & 1);
}

static bool msm_dp_dsc_sink_supported(const struct msm_dp_panel *panel, u8 bpc)
{
	const u8 *dpcd = panel->dsc_dpcd;

	return drm_dp_sink_supports_dsc(dpcd) &&
	       drm_dp_sink_supports_fec(panel->fec_capability) &&
	       drm_dp_dsc_sink_supports_format(dpcd, DP_DSC_RGB) &&
	       (bpc == 8 || bpc == 10) &&
	       msm_dp_dsc_bpc_supported(dpcd, bpc);
}

static int msm_dp_dsc_pick_slices(const u8 *dpcd,
				  const struct msm_dp_dsc_caps *caps,
				  struct msm_dp_display_mode *mode)
{
	static const u8 counts[] = { 1, 2, 4 };
	const struct drm_display_mode *drm_mode = &mode->drm_mode;
	u32 mask = drm_dp_dsc_sink_slice_count_mask(dpcd, false);
	u32 max_width = drm_dp_dsc_sink_max_slice_width(dpcd);
	unsigned int count, encoders, slice_width, slice_clock;
	int throughput, i;

	throughput = drm_dp_dsc_sink_max_slice_throughput(dpcd, drm_mode->clock, true);
	if (!max_width || throughput <= 0 || !caps->max_input_width)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(counts); i++) {
		count = counts[i];
		if (!(mask & drm_dp_dsc_slice_count_to_mask(count)) ||
		    drm_mode->hdisplay % count)
			continue;

		slice_width = drm_mode->hdisplay / count;
		slice_clock = DIV_ROUND_UP(drm_mode->clock, count);
		if (slice_width < MSM_DP_DSC_MIN_SLICE_WIDTH ||
		    slice_width > max_width || slice_clock > throughput)
			continue;

		/*
		 * Hardware can feed at most two soft slices per hard encoder.
		 * A wide mode can also need more encoders to stay within the
		 * per-encoder input-width limit.
		 */
		encoders = max_t(unsigned int, DIV_ROUND_UP(count, 2),
				 DIV_ROUND_UP(drm_mode->hdisplay,
					      caps->max_input_width));
		if (encoders > min_t(unsigned int, caps->num_encoders, 2) ||
		    count % encoders || drm_mode->hdisplay % encoders)
			continue;

		mode->dsc.slice_count = count;
		mode->dsc.slice_width = slice_width;
		mode->dsc_num_encoders = encoders;
		return 0;
	}

	return -EOPNOTSUPP;
}

static u16 msm_dp_dsc_slice_height(u16 height)
{
	u16 slice_height;

	if (!height)
		return 0;

	/* Prefer the DSC 1.2 recommendation, then an even divisor of the frame. */
	if (!(height % 108))
		return 108;

	/*
	 * drm_dsc_setup_rc_params() loads first_line_bpg_offset = 12 from
	 * the 8bpp RC table below; VESA DSC requires slice_height >= 8 for
	 * that offset to stay in spec.
	 */
	for (slice_height = min_t(u16, height, 16) & ~1; slice_height >= 8;
	     slice_height -= 2)
		if (!(height % slice_height))
			return slice_height;

	return 0;
}

static void msm_dp_dsc_dto(struct msm_dp_display_mode *mode)
{
	u32 bpp = mode->dsc.bits_per_pixel >> 4;
	u32 divisor = gcd(bpp, 24);
	u32 source_clocks = mode->drm_mode.hdisplay / 2;
	u32 produced_acks, missing_acks, tail_clocks, residual_clocks;

	mode->dsc_bytes_per_line = mode->dsc.slice_chunk_size * mode->dsc.slice_count;
	mode->dsc_pclk_per_line = DIV_ROUND_UP(mode->dsc_bytes_per_line, 6);
	mode->dsc_dto_n = bpp / divisor;
	mode->dsc_dto_d = 24 / divisor;

	/*
	 * Restart the DTO at a complete group boundary. Credit the residual
	 * source clocks only after simulating the remaining acknowledgements.
	 */
	produced_acks = (source_clocks / mode->dsc_dto_d) * mode->dsc_dto_n;
	if (produced_acks >= mode->dsc_pclk_per_line)
		return;

	missing_acks = mode->dsc_pclk_per_line - produced_acks;
	tail_clocks = ((missing_acks - 1) * mode->dsc_dto_d / mode->dsc_dto_n) + 1;
	residual_clocks = source_clocks % mode->dsc_dto_d;
	if (tail_clocks > residual_clocks)
		mode->dsc_extra_pclk = tail_clocks - residual_clocks;
}

int msm_dp_dsc_prepare_bpp(const struct msm_dp_panel *panel,
			   const struct msm_dp_dsc_caps *caps,
			   struct msm_dp_display_mode *mode, unsigned int max_bpp,
			   bool is_mst)
{
	struct drm_dsc_config *dsc = &mode->dsc;
	const u8 *dpcd = panel->dsc_dpcd;
	u8 bpc = mode->bpp / 3;
	u8 rev = dpcd[DP_DSC_REV - DP_DSC_SUPPORT];
	int ret;

	mode->dsc_enabled = false;
	mode->dsc_extra_pclk = 0;
	memset(dsc, 0, sizeof(*dsc));

	if (!msm_dp_dsc_source_supported(caps, panel, mode))
		return -EOPNOTSUPP;
	if (!msm_dp_dsc_sink_supported(panel, bpc))
		return -EOPNOTSUPP;

	dsc->dsc_version_major = (rev & DP_DSC_MAJOR_MASK) >> DP_DSC_MAJOR_SHIFT;
	dsc->dsc_version_minor = min3((u8)((rev & DP_DSC_MINOR_MASK) >> DP_DSC_MINOR_SHIFT),
				      (u8)2, caps->max_dsc_minor);
	if (dsc->dsc_version_major != 1 || !dsc->dsc_version_minor)
		return -EOPNOTSUPP;

	dsc->bits_per_component = bpc;
	dsc->pic_width = mode->drm_mode.hdisplay;
	dsc->pic_height = mode->drm_mode.vdisplay;
	dsc->slice_height = msm_dp_dsc_slice_height(dsc->pic_height);
	dsc->line_buf_depth = min_t(u8, drm_dp_dsc_sink_line_buf_depth(dpcd), bpc + 1);
	if (!dsc->slice_height || !dsc->line_buf_depth)
		return -EINVAL;

	ret = msm_dp_dsc_pick_slices(dpcd, caps, mode);
	if (ret)
		return ret;

	dsc->block_pred_enable = dpcd[DP_DSC_BLK_PREDICTION_SUPPORT - DP_DSC_SUPPORT] &
		DP_DSC_BLK_PREDICTION_IS_SUPPORTED;
	dsc->convert_rgb = true;
	dsc->rc_model_size = DSC_RC_MODEL_SIZE_CONST;

	if (max_bpp < MSM_DP_DSC_TGT_BPP)
		return -ENOSPC;

	dsc->bits_per_pixel = MSM_DP_DSC_TGT_BPP << 4;
	drm_dsc_set_const_params(dsc);
	drm_dsc_set_rc_buf_thresh(dsc);
	ret = drm_dsc_setup_rc_params(dsc, dsc->dsc_version_minor >= 2 ?
				    DRM_DSC_1_2_444 : DRM_DSC_1_1_PRE_SCR);
	if (ret)
		return ret;

	dsc->initial_scale_value = drm_dsc_initial_scale_value(dsc);
	ret = drm_dsc_compute_rc_parameters(dsc);
	if (ret)
		return ret;

	if (!msm_dp_dsc_fits_link(mode, panel->link_info.rate, panel->link_info.num_lanes,
				  is_mst))
		return -ENOSPC;

	msm_dp_dsc_dto(mode);
	mode->dsc_enabled = true;

	return 0;
}

int msm_dp_dsc_prepare(const struct msm_dp_panel *panel,
		       const struct msm_dp_dsc_caps *caps,
		       struct msm_dp_display_mode *mode, bool is_mst)
{
	return msm_dp_dsc_prepare_bpp(panel, caps, mode, 15, is_mst);
}
