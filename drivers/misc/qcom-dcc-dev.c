// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/smem.h>
#include "qcom-dcc.h"
#include "qcom-dcc-talos-config.h"
#include "qcom-dcc-lemans-config.h"
#include "qcom-dcc-kodiak-config.h"
#include "qcom-dcc-pakala-config.h"
#include "qcom-dcc-shikra-config.h"
#include "qcom-dcc-nord-config.h"
#include "qcom-dcc-eliza-config.h"

#define DEV_NAME "qcom-dcc"

static struct platform_device *dcc_pdev;

static const struct dcc_pdata kaanapali_pdata = {
	.base		= 0x100ff000,
	.size		= 0x1000,
	.ram_base	= 0x10080000,
	.ram_size	= 0x8000,
	.dcc_offset	= 0x0,
	.map_ver	= 0x3,
};

static const struct dcc_pdata hamoa_pdata = {
	.base		= 0x100ff000,
	.size		= 0x1000,
	.ram_base	= 0x10080000,
	.ram_size	= 0x18000,
	.dcc_offset	= 0x0,
	.map_ver	= 0x3,
};

static const struct dcc_pdata glymur_pdata = {
	.base		= 0x100ff000,
	.size		= 0x1000,
	.ram_base	= 0x10080000,
	.ram_size	= 0x8000,
	.dcc_offset	= 0x0,
	.map_ver	= 0x3,
};

static int __init dcc_dev_init(void)
{
	int ret;
	u32 soc_id;

	dcc_pdev = platform_device_alloc(DEV_NAME, -1);
	if (!dcc_pdev)
		return -ENOMEM;

	ret = qcom_smem_get_soc_id(&soc_id);
	if (ret)
		goto fail;

	switch (soc_id) {
	case 475:
	case 497:
	case 498:
	case 515:
	case 575:
	case 576:
		ret = platform_device_add_data(dcc_pdev, &kodiak_pdata, sizeof(kodiak_pdata));
		if (ret)
			goto fail;

		break;
	/* lemans IDs */
	case 534:
	case 667:
	case 676:
	/* monaco IDs */
	case 606:
	case 674:
	case 675:
		ret = platform_device_add_data(dcc_pdev, &lemans_pdata, sizeof(lemans_pdata));
		if (ret)
			goto fail;

		break;
	case 377:
	case 380:
	case 384:
	case 401:
	case 406:
	case 680:
		ret = platform_device_add_data(dcc_pdev, &talos_pdata, sizeof(talos_pdata));
		if (ret)
			goto fail;

		break;
	case 618:
	case 639:
	case 705:
	case 706:
		ret = platform_device_add_data(dcc_pdev, &pakala_pdata, sizeof(pakala_pdata));
		if (ret)
			goto fail;

		break;
	case 660:
	case 661:
	case 704:
	case 722:
	case 723:
	case 730:
	case 743:
		ret = platform_device_add_data(dcc_pdev, &kaanapali_pdata, sizeof(kaanapali_pdata));
		if (ret)
			goto fail;

		break;
	case 555:
	case 615:
	case 616:
	case 709:
	case 710:
	/* purwa IDs */
	case 635:
	case 711:
	case 799:
		ret = platform_device_add_data(dcc_pdev, &hamoa_pdata, sizeof(hamoa_pdata));
		if (ret)
			goto fail;

		break;
	case 662:
	case 698:
	case 699:
	case 718:
	case 719:
		ret = platform_device_add_data(dcc_pdev, &glymur_pdata, sizeof(glymur_pdata));
		if (ret)
			goto fail;

		break;
	case 756:
	case 758:
	case 759:
		ret = platform_device_add_data(dcc_pdev, &shikra_pdata, sizeof(shikra_pdata));
		if (ret)
			goto fail;
		break;
	case 648:
	case 690:
	case 691:
	case 692:
	case 798:
	case 803:
		ret = platform_device_add_data(dcc_pdev, &nord_pdata, sizeof(nord_pdata));
		if (ret)
			goto fail;
		break;
	case 659:
	case 686:
	case 720:
	case 721:
	case 731:
	case 732:
		ret = platform_device_add_data(dcc_pdev, &eliza_pdata, sizeof(eliza_pdata));
		if (ret)
			goto fail;
		break;
	default:
		pr_err("DCC: Invalid SoC ID\n");
		ret = -EINVAL;
		goto fail;
	}

	ret = platform_device_add(dcc_pdev);
	if (ret)
		goto fail;

	pr_info("DCC platform device has registered\n");

	return 0;

fail:
	pr_err("Failed to register DCC platform device\n");
	platform_device_put(dcc_pdev);

	return ret;
}

static void __exit dcc_dev_exit(void)
{
	platform_device_unregister(dcc_pdev);
}

late_initcall(dcc_dev_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm Technologies Inc. DCC driver, device stub");
