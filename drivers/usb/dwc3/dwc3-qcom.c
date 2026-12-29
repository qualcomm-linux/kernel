// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2018, The Linux Foundation. All rights reserved.
 *
 * Inspired by dwc3-of-simple.c
 */

#include <linux/io.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/irq.h>
#include <linux/of_clk.h>
#include <linux/of_graph.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/interconnect.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/phy/phy.h>
#include <linux/usb/of.h>
#include <linux/reset.h>
#include <linux/iopoll.h>
#include <linux/usb/hcd.h>
#include <linux/usb.h>
#include <linux/usb/qcom_eud.h>
#include <linux/property.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>
#include <linux/phy/phy-qcom-qmp-usb-ss.h>
#include "core.h"
#include "glue.h"

/* USB QSCRATCH Hardware registers */
#define QSCRATCH_HS_PHY_CTRL			0x10
#define UTMI_OTG_VBUS_VALID			BIT(20)
#define SW_SESSVLD_SEL				BIT(28)

#define QSCRATCH_SS_PHY_CTRL			0x30
#define LANE0_PWR_PRESENT			BIT(24)

#define QSCRATCH_GENERAL_CFG			0x08
#define PIPE_UTMI_CLK_SEL			BIT(0)
#define PIPE3_PHYSTATUS_SW			BIT(3)
#define PIPE_UTMI_CLK_DIS			BIT(8)

#define PWR_EVNT_LPM_IN_L2_MASK			BIT(4)
#define PWR_EVNT_LPM_OUT_L2_MASK		BIT(5)

#define SDM845_QSCRATCH_BASE_OFFSET		0xf8800
#define SDM845_QSCRATCH_SIZE			0x400
#define SDM845_DWC3_CORE_SIZE			0xcd00

/* Interconnect path bandwidths in MBps */
#define USB_MEMORY_AVG_HS_BW MBps_to_icc(240)
#define USB_MEMORY_PEAK_HS_BW MBps_to_icc(700)
#define USB_MEMORY_AVG_SS_BW  MBps_to_icc(1000)
#define USB_MEMORY_PEAK_SS_BW MBps_to_icc(4500)
#define APPS_USB_AVG_BW 0
#define APPS_USB_PEAK_BW MBps_to_icc(40)

/* Qualcomm SoCs with multiport support has up to 4 ports */
#define DWC3_QCOM_MAX_PORTS	4

static const u32 pwr_evnt_irq_stat_reg[DWC3_QCOM_MAX_PORTS] = {
	0x58,
	0x1dc,
	0x228,
	0x238,
};

struct dwc3_qcom_port {
	int			qusb2_phy_irq;
	int			dp_hs_phy_irq;
	int			dm_hs_phy_irq;
	int			ss_phy_irq;
	enum usb_device_speed	usb2_speed;
	bool			no_wakeup;
	enum qcom_usb_ss_state  ss_state;
};

struct dwc3_qcom {
	struct device		*dev;
	void __iomem		*qscratch_base;
	struct dwc3		dwc;
	struct clk_bulk_data	*clks;
	int			num_clocks;
	struct reset_control	*resets;
	struct dwc3_qcom_port	ports[DWC3_QCOM_MAX_PORTS];
	u8			num_ports;

	enum usb_dr_mode	mode;
	bool			is_suspended;
	bool			pm_suspended;
	bool			utmi_as_pipe_clk;
	bool			dp_active;
	bool			dp_only;
	bool			mux_deferred;
	bool			mode_switch;
	/* protects dp_active, dp_only and mux_deferred */
	struct mutex		pipe_clk_lock;
	struct typec_mux_dev	*mux;
	struct icc_path		*icc_path_ddr;
	struct icc_path		*icc_path_apps;

	enum usb_role		current_role;

	bool			has_eusb2_phy;

	/* Serializes the role notifier against system suspend and resume */
	struct mutex		role_lock;
	bool			vbus_override_pending;
	bool			vbus_override;
};

#define to_dwc3_qcom(d) container_of((d), struct dwc3_qcom, dwc)

static inline void dwc3_qcom_setbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg |= val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	readl(base + offset);
}

static inline void dwc3_qcom_clrbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg &= ~val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	readl(base + offset);
}

static void dwc3_qcom_vbus_override_enable(struct dwc3_qcom *qcom, bool enable)
{
	if (enable) {
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	} else {
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	}
}

static int dwc3_qcom_interconnect_enable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_enable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_enable(qcom->icc_path_apps);
	if (ret)
		icc_disable(qcom->icc_path_ddr);

	return ret;
}

static int dwc3_qcom_interconnect_disable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_disable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_disable(qcom->icc_path_apps);
	if (ret)
		icc_enable(qcom->icc_path_ddr);

	return ret;
}

/**
 * dwc3_qcom_interconnect_init() - Get interconnect path handles
 * and set bandwidth.
 * @qcom:			Pointer to the concerned usb core.
 *
 */
static int dwc3_qcom_interconnect_init(struct dwc3_qcom *qcom)
{
	enum usb_device_speed max_speed;
	struct device *dev = qcom->dev;
	int ret;

	qcom->icc_path_ddr = of_icc_get(dev, "usb-ddr");
	if (IS_ERR(qcom->icc_path_ddr)) {
		return dev_err_probe(dev, PTR_ERR(qcom->icc_path_ddr),
				     "failed to get usb-ddr path\n");
	}

	qcom->icc_path_apps = of_icc_get(dev, "apps-usb");
	if (IS_ERR(qcom->icc_path_apps)) {
		ret = dev_err_probe(dev, PTR_ERR(qcom->icc_path_apps),
				    "failed to get apps-usb path\n");
		goto put_path_ddr;
	}

	max_speed = usb_get_maximum_speed(qcom->dwc.dev);
	if (max_speed >= USB_SPEED_SUPER || max_speed == USB_SPEED_UNKNOWN) {
		ret = icc_set_bw(qcom->icc_path_ddr,
				USB_MEMORY_AVG_SS_BW, USB_MEMORY_PEAK_SS_BW);
	} else {
		ret = icc_set_bw(qcom->icc_path_ddr,
				USB_MEMORY_AVG_HS_BW, USB_MEMORY_PEAK_HS_BW);
	}
	if (ret) {
		dev_err(dev, "failed to set bandwidth for usb-ddr path: %d\n", ret);
		goto put_path_apps;
	}

	ret = icc_set_bw(qcom->icc_path_apps, APPS_USB_AVG_BW, APPS_USB_PEAK_BW);
	if (ret) {
		dev_err(dev, "failed to set bandwidth for apps-usb path: %d\n", ret);
		goto put_path_apps;
	}

	return 0;

put_path_apps:
	icc_put(qcom->icc_path_apps);
put_path_ddr:
	icc_put(qcom->icc_path_ddr);
	return ret;
}

/**
 * dwc3_qcom_interconnect_exit() - Release interconnect path handles
 * @qcom:			Pointer to the concerned usb core.
 *
 * This function is used to release interconnect path handle.
 */
static void dwc3_qcom_interconnect_exit(struct dwc3_qcom *qcom)
{
	icc_put(qcom->icc_path_ddr);
	icc_put(qcom->icc_path_apps);
}

/* Only usable in contexts where the role can not change. */
static bool dwc3_qcom_is_host(struct dwc3_qcom *qcom)
{
	return qcom->dwc.xhci;
}

static enum usb_device_speed dwc3_qcom_read_usb2_speed(struct dwc3_qcom *qcom, int port_index)
{
	struct usb_device *udev = NULL;
	struct usb_hcd __maybe_unused *hcd;
	struct dwc3 *dwc = &qcom->dwc;

	/*
	 * FIXME: Fix this layering violation.
	 */
	hcd = platform_get_drvdata(dwc->xhci);

#ifdef CONFIG_USB
	if (hcd)
		udev = usb_hub_find_child(hcd->self.root_hub, port_index + 1);
#endif
	if (!udev)
		return USB_SPEED_UNKNOWN;

	return udev->speed;
}

static enum qcom_usb_ss_state dwc3_qcom_read_ss_state(struct dwc3_qcom *qcom, int port_index)
{
	struct usb_device *udev;
	struct usb_hcd __maybe_unused *hcd, *usb3_hcd;
	struct dwc3 *dwc = &qcom->dwc;

	/*
	 * FIXME: Fix this layering violation.
	 */
	hcd = platform_get_drvdata(dwc->xhci);
	if (!hcd)
		return QCOM_USB_SS_ABSENT;

#ifdef CONFIG_USB
	usb3_hcd = hcd->shared_hcd ? hcd->shared_hcd : hcd;
	if (!usb3_hcd->self.root_hub)
		return QCOM_USB_SS_ABSENT;

	udev = usb_hub_find_child(usb3_hcd->self.root_hub, port_index + 1);
#else
	udev = NULL;
#endif
	if (!udev)
		return QCOM_USB_SS_ABSENT;

	return udev->speed >= USB_SPEED_SUPER ? QCOM_USB_SS_PRESENT : QCOM_USB_SS_ABSENT;
}

static void dwc3_qcom_enable_wakeup_irq(int irq, unsigned int polarity)
{
	if (!irq)
		return;

	if (polarity)
		irq_set_irq_type(irq, polarity);

	enable_irq(irq);
	enable_irq_wake(irq);
}

static void dwc3_qcom_disable_wakeup_irq(int irq)
{
	if (!irq)
		return;

	disable_irq_wake(irq);
	disable_irq_nosync(irq);
}

static void dwc3_qcom_disable_port_interrupts(struct dwc3_qcom *qcom, int port_index)
{
	struct dwc3_qcom_port *port = &qcom->ports[port_index];

	/*
	 * Ports with no connector are never armed as wakeup sources, so there
	 * is nothing to disable. Returning here keeps the enable/disable depth
	 * balanced for the IRQF_NO_AUTOEN wake IRQs.
	 */
	if (port->no_wakeup)
		return;

	dwc3_qcom_disable_wakeup_irq(port->qusb2_phy_irq);

	if (port->usb2_speed == USB_SPEED_LOW) {
		if (qcom->has_eusb2_phy)
			dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
		else
			dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		if (qcom->has_eusb2_phy)
			dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
		else
			dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
	} else {
		dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
		dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	}

	dwc3_qcom_disable_wakeup_irq(port->ss_phy_irq);
}

static void dwc3_qcom_enable_port_interrupts(struct dwc3_qcom *qcom, int port_index)
{
	struct dwc3_qcom_port *port = &qcom->ports[port_index];

	/*
	 * A port with no physical connector has floating single-ended DP/DM
	 * pads. Arming them as wakeup sources raises a spurious wake the moment
	 * the system suspends, so skip wakeup-IRQ arming entirely for such
	 * ports. The wake IRQs are requested with IRQF_NO_AUTOEN, so leaving
	 * them un-enabled here keeps them fully masked.
	 */
	if (port->no_wakeup)
		return;

	dwc3_qcom_enable_wakeup_irq(port->qusb2_phy_irq, 0);

	/*
	 * Configure DP/DM line interrupts based on the USB2 device attached to
	 * the root hub port. For non-eUSB2 targets, when HS/FS device is connected,
	 * configure the DP line as falling edge to detect disconnect and remote
	 * wakeup. When LS device is connected, configure the DM line as falling edge
	 * for the same. For eUSB2 targets, the lines are swapped and rising edge is
	 * used: DP line for LS and DM line for HS/FS device detection. When no
	 * device is connected, configure both DP and DM lines as rising edge to
	 * detect HS/FS/LS device connect scenario.
	 */

	if (port->usb2_speed == USB_SPEED_LOW) {
		if (qcom->has_eusb2_phy)
			dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
						    IRQ_TYPE_EDGE_RISING);
		else
			dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
						    IRQ_TYPE_EDGE_FALLING);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		if (qcom->has_eusb2_phy)
			dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
						    IRQ_TYPE_EDGE_RISING);
		else
			dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
						    IRQ_TYPE_EDGE_FALLING);
	} else {
		dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
		dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
	}

	dwc3_qcom_enable_wakeup_irq(port->ss_phy_irq, 0);
}

static void dwc3_qcom_disable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_disable_port_interrupts(qcom, i);
}

static void dwc3_qcom_enable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_enable_port_interrupts(qcom, i);
}

static void dwc3_qcom_select_utmi_clk(struct dwc3_qcom *qcom, bool utmi)
{
	dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);

	usleep_range(100, 1000);

	if (utmi)
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
				  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
	else
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
				  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);

	usleep_range(100, 1000);

	dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);
}

static bool dwc3_qcom_utmi_clk_selected(struct dwc3_qcom *qcom)
{
	return readl(qcom->qscratch_base + QSCRATCH_GENERAL_CFG) &
	       PIPE_UTMI_CLK_SEL;
}

static void dwc3_qcom_update_pipe_clk(struct dwc3_qcom *qcom)
{
	lockdep_assert_held(&qcom->pipe_clk_lock);

	if (qcom->mode_switch && !qcom->utmi_as_pipe_clk &&
	    qcom->dp_only != dwc3_qcom_utmi_clk_selected(qcom))
		dwc3_qcom_select_utmi_clk(qcom, qcom->dp_only);
}

static void dwc3_qcom_defer_mux(struct dwc3_qcom *qcom)
{
	guard(mutex)(&qcom->pipe_clk_lock);
	qcom->mux_deferred = true;
}

static void dwc3_qcom_undefer_mux(struct dwc3_qcom *qcom)
{
	guard(mutex)(&qcom->pipe_clk_lock);

	if (qcom->is_suspended)
		return;

	qcom->mux_deferred = false;
	dwc3_qcom_update_pipe_clk(qcom);
}

static int dwc3_qcom_suspend(struct dwc3_qcom *qcom, bool wakeup)
{
	u32 val;
	int i, ret;

	if (qcom->is_suspended)
		return 0;

	for (i = 0; i < qcom->num_ports; i++) {
		val = readl(qcom->qscratch_base + pwr_evnt_irq_stat_reg[i]);
		if (!(val & PWR_EVNT_LPM_IN_L2_MASK))
			dev_err(qcom->dev, "port-%d HS-PHY not in L2\n", i + 1);
	}
	clk_bulk_disable_unprepare(qcom->num_clocks, qcom->clks);

	ret = dwc3_qcom_interconnect_disable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to disable interconnect: %d\n", ret);

	/*
	 * The role is stable during suspend as role switching is done from a
	 * freezable workqueue.
	 */
	if (dwc3_qcom_is_host(qcom) && wakeup) {
		for (i = 0; i < qcom->num_ports; i++) {
			qcom->ports[i].usb2_speed = dwc3_qcom_read_usb2_speed(qcom, i);
			qcom->ports[i].ss_state = dwc3_qcom_read_ss_state(qcom, i);
			phy_set_mode_ext(qcom->dwc.usb3_generic_phy[i], PHY_MODE_USB_HOST,
					 qcom->ports[i].ss_state);
		}
		dwc3_qcom_enable_interrupts(qcom);
		dev_pm_genpd_set_hwmode(qcom->dev, true);
	}

	qcom->is_suspended = true;

	return 0;
}

static int dwc3_qcom_resume(struct dwc3_qcom *qcom, bool wakeup)
{
	int ret;
	int i;

	if (!qcom->is_suspended)
		return 0;

	dev_pm_genpd_set_hwmode(qcom->dev, false);

	if (dwc3_qcom_is_host(qcom) && wakeup)
		dwc3_qcom_disable_interrupts(qcom);

	ret = clk_bulk_prepare_enable(qcom->num_clocks, qcom->clks);
	if (ret < 0)
		return ret;

	ret = dwc3_qcom_interconnect_enable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to enable interconnect: %d\n", ret);

	/*
	 * The QSCRATCH registers lose their state when the controller's power
	 * domain is collapsed during system suspend: select the UTMI clock
	 * for the PIPE domain again, or the core can't run without a PIPE
	 * clock ("failed to enable ep0out").
	 */
	if (qcom->utmi_as_pipe_clk)
		dwc3_qcom_select_utmi_clk(qcom, true);

	scoped_guard(mutex, &qcom->pipe_clk_lock)
		dwc3_qcom_update_pipe_clk(qcom);

	/* Clear existing events from PHY related to L2 in/out */
	for (i = 0; i < qcom->num_ports; i++) {
		dwc3_qcom_setbits(qcom->qscratch_base,
				  pwr_evnt_irq_stat_reg[i],
				  PWR_EVNT_LPM_IN_L2_MASK | PWR_EVNT_LPM_OUT_L2_MASK);
	}

	qcom->is_suspended = false;

	return 0;
}

static irqreturn_t qcom_dwc3_resume_irq(int irq, void *data)
{
	struct dwc3_qcom *qcom = data;
	struct dwc3 *dwc = &qcom->dwc;

	/* If pm_suspended then let pm_resume take care of resuming h/w */
	if (qcom->pm_suspended)
		return IRQ_HANDLED;

	/*
	 * This is safe as role switching is done from a freezable workqueue
	 * and the wakeup interrupts are disabled as part of resume.
	 */
	if (dwc3_qcom_is_host(qcom))
		pm_runtime_resume(&dwc->xhci->dev);

	return IRQ_HANDLED;
}

static int dwc3_qcom_mux_set(struct typec_mux_dev *mux,
			     struct typec_mux_state *state)
{
	struct dwc3_qcom *qcom = typec_mux_get_drvdata(mux);
	bool dp = state->mode >= TYPEC_STATE_MODAL && state->alt &&
		  state->alt->svid == USB_TYPEC_DP_SID;

	guard(mutex)(&qcom->pipe_clk_lock);

	if (state->mode == TYPEC_STATE_SAFE) {
		qcom->dp_active = false;
	} else if (dp) {
		if (state->mode == TYPEC_DP_STATE_C ||
		    state->mode == TYPEC_DP_STATE_E)
			qcom->dp_only = true;
		else if (!qcom->dp_active)
			qcom->dp_only = false;
		qcom->dp_active = true;
	} else if (!qcom->dp_active) {
		qcom->dp_only = false;
	}

	if (!qcom->mux_deferred)
		dwc3_qcom_update_pipe_clk(qcom);

	return 0;
}

static int dwc3_qcom_mux_register(struct dwc3_qcom *qcom)
{
	struct typec_mux_desc desc = {};

	if (!IS_ENABLED(CONFIG_TYPEC) ||
	    !device_property_present(qcom->dev, "mode-switch"))
		return 0;

	desc.drvdata = qcom;
	desc.fwnode = dev_fwnode(qcom->dev);
	desc.set = dwc3_qcom_mux_set;

	qcom->mode_switch = true;
	qcom->mux = typec_mux_register(qcom->dev, &desc);

	return PTR_ERR_OR_ZERO(qcom->mux);
}

static int dwc3_qcom_request_irq(struct dwc3_qcom *qcom, int irq,
				 const char *name)
{
	int ret;

	/* Keep wakeup interrupts disabled until suspend */
	ret = devm_request_threaded_irq(qcom->dev, irq, NULL,
					qcom_dwc3_resume_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					name, qcom);
	if (ret)
		dev_err(qcom->dev, "failed to request irq %s: %d\n", name, ret);

	return ret;
}

static int dwc3_qcom_setup_port_irq(struct dwc3_qcom *qcom,
				    struct platform_device *pdev,
				    int port_index, bool is_multiport)
{
	const char *irq_name;
	int irq;
	int ret;

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dp_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dm_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].ss_phy_irq = irq;
	}

	if (is_multiport)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "qusb2_phy");
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, "qusb2_phy");
		if (ret)
			return ret;
		qcom->ports[port_index].qusb2_phy_irq = irq;
	}

	return 0;
}

static int dwc3_qcom_find_num_ports(struct platform_device *pdev)
{
	char irq_name[14];
	int port_num;
	int irq;

	irq = platform_get_irq_byname_optional(pdev, "dp_hs_phy_1");
	if (irq < 0)
		return 1;

	for (port_num = 2; port_num <= DWC3_QCOM_MAX_PORTS; port_num++) {
		sprintf(irq_name, "dp_hs_phy_%d", port_num);

		irq = platform_get_irq_byname_optional(pdev, irq_name);
		if (irq < 0)
			return port_num - 1;
	}

	return DWC3_QCOM_MAX_PORTS;
}

/*
 * Ports listed in "qcom,no-wakeup-ports" have no physical connector on this
 * board (e.g. an unrouted multiport eUSB2 port with no repeater). Their
 * single-ended DP/DM pads float, so they must not be armed as wakeup sources
 * during suspend. The property is a 1-based list of port numbers, matching the
 * dp_hs_phy_<n> interrupt naming.
 *
 * This is fully data-driven: it imposes no assumption about how many ports
 * exist or which ones are routed. If every port has a connector the property
 * is simply absent and no port is flagged.
 */
static void dwc3_qcom_parse_no_wakeup_ports(struct dwc3_qcom *qcom)
{
	struct device_node *np = qcom->dev->of_node;
	u32 ports[DWC3_QCOM_MAX_PORTS];
	int count, i;

	count = of_property_read_variable_u32_array(np, "qcom,no-wakeup-ports",
						    ports, 1, DWC3_QCOM_MAX_PORTS);
	if (count < 0)
		return;		/* absent/empty: every port may wake */

	for (i = 0; i < count; i++) {
		u32 port = ports[i];	/* 1-based */

		if (port < 1 || port > qcom->num_ports) {
			dev_warn(qcom->dev,
				 "qcom,no-wakeup-ports: port %u out of range (1..%u), ignoring\n",
				 port, qcom->num_ports);
			continue;
		}

		qcom->ports[port - 1].no_wakeup = true;
		dev_dbg(qcom->dev, "port %u marked no-wakeup\n", port);
	}
}

static int dwc3_qcom_setup_irq(struct dwc3_qcom *qcom, struct platform_device *pdev)
{
	bool is_multiport;
	int ret;
	int i;

	qcom->num_ports = dwc3_qcom_find_num_ports(pdev);
	is_multiport = (qcom->num_ports > 1);

	for (i = 0; i < qcom->num_ports; i++) {
		ret = dwc3_qcom_setup_port_irq(qcom, pdev, i, is_multiport);
		if (ret)
			return ret;
	}
	dwc3_qcom_parse_no_wakeup_ports(qcom);
	return 0;
}

static void dwc3_qcom_set_role_notifier(struct dwc3 *dwc, enum usb_role next_role)
{
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);
	struct device_node *eud_node;
	bool enable;

	guard(mutex)(&qcom->role_lock);

	if (qcom->current_role == next_role)
		return;

	enable = qcom->current_role != USB_ROLE_DEVICE;

	/*
	 * Not every caller of usb_role_switch_set_role() is frozen during
	 * system sleep, e.g. the UCSI connector work can run in the noirq
	 * resume phase. The glue clocks are off then and runtime PM can't
	 * turn them on, so leave QSCRATCH alone and let
	 * dwc3_qcom_pm_resume() apply the update.
	 */
	if (qcom->pm_suspended) {
		qcom->vbus_override_pending = true;
		qcom->vbus_override = enable;
		qcom->current_role = next_role;
		return;
	}

	if (pm_runtime_resume_and_get(qcom->dev)) {
		dev_dbg(qcom->dev, "Failed to resume device\n");
		return;
	}

	/* Notify EUD of role change */
	eud_node = of_graph_get_remote_node(qcom->dev->of_node, 0, -1);
	if (eud_node) {
		qcom_eud_usb_role_notify(eud_node, dwc->usb2_generic_phy[0], next_role);
		of_node_put(eud_node);
	}

	qcom->vbus_override_pending = false;
	dwc3_qcom_vbus_override_enable(qcom, enable);

	pm_runtime_mark_last_busy(qcom->dev);
	pm_runtime_put_sync(qcom->dev);

	qcom->current_role = next_role;
}

static void dwc3_qcom_run_stop_notifier(struct dwc3 *dwc, bool is_on)
{
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);

	/*
	 * When autosuspend is enabled and controller goes to suspend
	 * after removing UDC from userspace, the next UDC write needs
	 * setting of QSCRATCH VBUS_VALID to "1" to generate a connect
	 * done event.
	 */
	if (!is_on)
		return;

	dwc3_qcom_vbus_override_enable(qcom, true);
	pm_runtime_mark_last_busy(qcom->dev);
}

static struct dwc3_glue_ops dwc3_qcom_glue_ops = {
	.pre_set_role	= dwc3_qcom_set_role_notifier,
	.pre_run_stop	= dwc3_qcom_run_stop_notifier,
};

static int dwc3_qcom_probe(struct platform_device *pdev)
{
	struct dwc3_probe_data	probe_data = {};
	struct device		*dev = &pdev->dev;
	struct dwc3_qcom	*qcom;
	struct resource		res;
	struct resource		*r;
	int			ret;
	bool			wakeup_source;
	struct phy		*phy;

	qcom = devm_kzalloc_obj(&pdev->dev, *qcom);
	if (!qcom)
		return -ENOMEM;

	qcom->dev = &pdev->dev;

	ret = devm_mutex_init(dev, &qcom->role_lock);
	if (ret)
		return ret;

	qcom->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(qcom->resets)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(qcom->resets),
				     "failed to get resets\n");
	}

	ret = devm_clk_bulk_get_all(&pdev->dev, &qcom->clks);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get clocks\n");
	qcom->num_clocks = ret;

	ret = reset_control_assert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to assert resets, err=%d\n", ret);
		return ret;
	}

	usleep_range(10, 1000);

	ret = reset_control_deassert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to deassert resets, err=%d\n", ret);
		return ret;
	}

	ret = clk_bulk_prepare_enable(qcom->num_clocks, qcom->clks);
	if (ret < 0)
		return ret;

	r = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!r) {
		ret = -EINVAL;
		goto clk_disable;
	}
	res = *r;
	res.end = res.start + SDM845_QSCRATCH_BASE_OFFSET;

	qcom->qscratch_base = devm_ioremap(dev, res.end, SDM845_QSCRATCH_SIZE);
	if (!qcom->qscratch_base) {
		dev_err(dev, "failed to map qscratch region\n");
		ret = -ENOMEM;
		goto clk_disable;
	}

	ret = dwc3_qcom_setup_irq(qcom, pdev);
	if (ret) {
		dev_err(dev, "failed to setup IRQs, err=%d\n", ret);
		goto clk_disable;
	}

	/*
	 * Disable pipe_clk requirement if specified. Used when dwc3
	 * operates without SSPHY and only HS/FS/LS modes are supported.
	 */
	qcom->utmi_as_pipe_clk =
		device_property_read_bool(dev, "qcom,select-utmi-as-pipe-clk");
	if (qcom->utmi_as_pipe_clk)
		dwc3_qcom_select_utmi_clk(qcom, true);

	phy = devm_of_phy_get_by_index(dev, dev->of_node, 0);
	if (IS_ERR(phy)) {
		if (PTR_ERR(phy) != -ENODEV) {
			ret = dev_err_probe(dev, PTR_ERR(phy),
					    "failed to get usb2 phy\n");
			goto clk_disable;
		}
		phy = NULL;
	}
	qcom->has_eusb2_phy = (phy_get_type(phy) == PHY_TYPE_EUSB2);

	qcom->mode = usb_get_dr_mode(dev);

	if (qcom->mode == USB_DR_MODE_HOST) {
		qcom->current_role = USB_ROLE_HOST;
	} else if (qcom->mode == USB_DR_MODE_PERIPHERAL) {
		qcom->current_role = USB_ROLE_DEVICE;
		dwc3_qcom_vbus_override_enable(qcom, true);
	} else {
		if ((device_property_read_bool(dev, "usb-role-switch")) &&
		    (usb_get_role_switch_default_mode(dev) == USB_DR_MODE_HOST))
			qcom->current_role = USB_ROLE_HOST;
		else
			qcom->current_role = USB_ROLE_DEVICE;
	}

	ret = devm_mutex_init(dev, &qcom->pipe_clk_lock);
	if (ret)
		goto clk_disable;

	qcom->dwc.glue_ops = &dwc3_qcom_glue_ops;

	qcom->dwc.dev = dev;
	probe_data.dwc = &qcom->dwc;
	probe_data.res = &res;
	probe_data.ignore_clocks_and_resets = true;
	probe_data.properties = DWC3_DEFAULT_PROPERTIES;
	probe_data.properties.skip_phy_init = true;
	ret = dwc3_core_probe(&probe_data);
	if (ret)  {
		ret = dev_err_probe(dev, ret, "failed to register DWC3 Core\n");
		goto clk_disable;
	}

	ret = dwc3_qcom_interconnect_init(qcom);
	if (ret)
		goto remove_core;

	ret = dwc3_qcom_mux_register(qcom);
	if (ret)
		goto interconnect_exit;

	wakeup_source = of_property_read_bool(dev->of_node, "wakeup-source");
	device_init_wakeup(&pdev->dev, wakeup_source);

	qcom->is_suspended = false;

	return 0;

interconnect_exit:
	dwc3_qcom_interconnect_exit(qcom);
remove_core:
	dwc3_core_remove(&qcom->dwc);
clk_disable:
	clk_bulk_disable_unprepare(qcom->num_clocks, qcom->clks);

	return ret;
}

static void dwc3_qcom_remove(struct platform_device *pdev)
{
	struct dwc3 *dwc = platform_get_drvdata(pdev);
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);

	if (pm_runtime_resume_and_get(qcom->dev) < 0)
		return;

	if (qcom->mux) {
		dwc3_qcom_defer_mux(qcom);
		typec_mux_unregister(qcom->mux);
	}
	dwc3_core_remove(&qcom->dwc);
	clk_bulk_disable_unprepare(qcom->num_clocks, qcom->clks);
	dwc3_qcom_interconnect_exit(qcom);

	pm_runtime_put_noidle(qcom->dev);
}

static int dwc3_qcom_pm_suspend(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	dwc3_qcom_defer_mux(qcom);

	ret = dwc3_pm_suspend(&qcom->dwc);
	if (ret)
		goto undefer;

	/*
	 * A role switch that comes in now waits until the glue is suspended
	 * and is then deferred, see dwc3_qcom_set_role_notifier().
	 */
	guard(mutex)(&qcom->role_lock);

	ret = dwc3_qcom_suspend(qcom, wakeup);
	if (ret)
		goto undefer;

	qcom->pm_suspended = true;

	return 0;

undefer:
	dwc3_qcom_undefer_mux(qcom);
	return ret;
}

static int dwc3_qcom_pm_resume(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	guard(mutex)(&qcom->role_lock);

	ret = dwc3_qcom_resume(qcom, wakeup);
	if (ret)
		return ret;

	qcom->pm_suspended = false;

	ret = dwc3_pm_resume(&qcom->dwc);

	/*
	 * Apply a VBUS override update from a role switch that came in while
	 * suspended. Do it after the core has resumed, as resuming the gadget
	 * enables the override and the role switch is the more recent event.
	 */
	if (qcom->vbus_override_pending) {
		dwc3_qcom_vbus_override_enable(qcom, qcom->vbus_override);
		qcom->vbus_override_pending = false;
	}

	dwc3_qcom_undefer_mux(qcom);

	return ret;
}

static void dwc3_qcom_complete(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);

	dwc3_pm_complete(dwc);
}

static int dwc3_qcom_prepare(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);

	return dwc3_pm_prepare(dwc);
}

static int dwc3_qcom_runtime_suspend(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);
	int ret;

	dwc3_qcom_defer_mux(qcom);

	ret = dwc3_runtime_suspend(&qcom->dwc);
	if (ret) {
		dwc3_qcom_undefer_mux(qcom);
		return ret;
	}

	return dwc3_qcom_suspend(qcom, true);
}

static int dwc3_qcom_runtime_resume(struct device *dev)
{
	struct dwc3 *dwc = dev_get_drvdata(dev);
	struct dwc3_qcom *qcom = to_dwc3_qcom(dwc);
	int ret;

	ret = dwc3_qcom_resume(qcom, true);
	if (ret)
		return ret;

	ret = dwc3_runtime_resume(&qcom->dwc);
	dwc3_qcom_undefer_mux(qcom);

	return ret;
}

static int dwc3_qcom_runtime_idle(struct device *dev)
{
	return dwc3_runtime_idle(dev_get_drvdata(dev));
}

static const struct dev_pm_ops dwc3_qcom_dev_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(dwc3_qcom_pm_suspend, dwc3_qcom_pm_resume)
	RUNTIME_PM_OPS(dwc3_qcom_runtime_suspend, dwc3_qcom_runtime_resume,
			   dwc3_qcom_runtime_idle)
	.complete = pm_sleep_ptr(dwc3_qcom_complete),
	.prepare = pm_sleep_ptr(dwc3_qcom_prepare),
};

static const struct of_device_id dwc3_qcom_of_match[] = {
	{ .compatible = "qcom,snps-dwc3" },
	{ }
};
MODULE_DEVICE_TABLE(of, dwc3_qcom_of_match);

static struct platform_driver dwc3_qcom_driver = {
	.probe		= dwc3_qcom_probe,
	.remove		= dwc3_qcom_remove,
	.shutdown	= dwc3_qcom_remove,
	.driver		= {
		.name	= "dwc3-qcom",
		.pm	= pm_ptr(&dwc3_qcom_dev_pm_ops),
		.of_match_table	= dwc3_qcom_of_match,
	},
};

module_platform_driver(dwc3_qcom_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("DesignWare DWC3 QCOM Glue Driver");
