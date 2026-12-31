/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DP_DSC_H_
#define _DP_DSC_H_

#include "dp_panel.h"

/* The TU calculation reserves 2.4% of link symbols for FEC. */
#define MSM_DP_FEC_PAYLOAD_NUM 976
#define MSM_DP_FEC_PAYLOAD_DEN 1000

/* DP 1.4a FEC payload fraction for MST payload and rate-governor budgets. */
#define MSM_DP_MST_FEC_PAYLOAD_NUM 97582
#define MSM_DP_MST_FEC_PAYLOAD_DEN 100000

struct msm_dp_dsc_caps {
	u8 num_encoders;
	u16 max_input_width;
	u8 max_dsc_minor;
};

u32 msm_dp_dsc_line_bytes(const struct drm_dsc_config *dsc, unsigned int lanes,
			  bool is_mst);
u32 msm_dp_mode_bpp_x16(const struct msm_dp_display_mode *mode, unsigned int lanes,
			bool is_mst);
bool msm_dp_dsc_fits_link(const struct msm_dp_display_mode *mode,
			  unsigned int rate, unsigned int lanes, bool is_mst);
int msm_dp_dsc_prepare(const struct msm_dp_panel *panel,
		       const struct msm_dp_dsc_caps *caps,
		       struct msm_dp_display_mode *mode, bool is_mst);
int msm_dp_dsc_prepare_bpp(const struct msm_dp_panel *panel,
			   const struct msm_dp_dsc_caps *caps,
			   struct msm_dp_display_mode *mode, unsigned int max_bpp,
			   bool is_mst);

#endif /* _DP_DSC_H_ */
