/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _QCOM_DCC_HAMOA_CONFIG_H
#define _QCOM_DCC_HAMOA_CONFIG_H

#include "qcom-dcc.h"

static const struct dcc_register_entry hamoa_dcc_entries_ll6[] = {
	/* cdsp */
	{ "R 0x323b0208 3" },
	{ "R 0x323b0228 3" },
	{ "R 0x323b0248 3" },
	{ "R 0x323b0268 3" },
	{ "R 0x323b0288 3" },
	{ "R 0x323b02a8 3" },
	{ "R 0x323b0400 3" },
	{ "R 0x32302028" },
	{ "R 0x320a4208 3" },
	{ "R 0x320a4228 3" },
	{ "R 0x320a4248 3" },
	{ "R 0x320a4268 3" },
	{ "R 0x320a4288 3" },
	{ "R 0x320a42a8 3" },
	{ "R 0x320a4400 3" },
	{ "R 0xb2a1024" },
};

static const struct dcc_link_config hamoa_link_configs[] = {
	{
		.link_list	= 6,
		.entries	= hamoa_dcc_entries_ll6,
		.num_entries	= ARRAY_SIZE(hamoa_dcc_entries_ll6),
	},
};

static const struct dcc_config hamoa_config = {
	.lists		= hamoa_link_configs,
	.num_lists	= ARRAY_SIZE(hamoa_link_configs),
};

static const struct dcc_pdata hamoa_pdata = {
	.base		= 0x100ff000,
	.size		= 0x1000,
	.ram_base	= 0x10080000,
	.ram_size	= 0x18000,
	.dcc_offset	= 0x0,
	.map_ver	= 0x3,
	.config		= &hamoa_config,
};

#endif /* _QCOM_DCC_HAMOA_CONFIG_H */
