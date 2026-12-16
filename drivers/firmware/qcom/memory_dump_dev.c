/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/err.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/firmware/qcom/memory_dump.h>
#include <linux/soc/qcom/smem.h>

#define DEV_NAME "msm_mem_dump"

static struct platform_device *mem_dump_pdev;

enum dump_ids {
	C0_CONTEXT	= 0x0,
	C100_CONTEXT	= 0x1,
	C200_CONTEXT	= 0x2,
	C300_CONTEXT	= 0x3,
	C400_CONTEXT	= 0x4,
	C500_CONTEXT	= 0x5,
	C600_CONTEXT	= 0x6,
	C700_CONTEXT	= 0x7,
	C800_CONTEXT	= 0x8,
	C900_CONTEXT	= 0x9,
	C1000_CONTEXT	= 0xa,
	C1100_CONTEXT	= 0xb,
	C1200_CONTEXT	= 0xc,
	C1300_CONTEXT	= 0xd,
	C1400_CONTEXT	= 0xe,
	C1500_CONTEXT	= 0xf,
	C1600_CONTEXT	= 0x10,
	C1700_CONTEXT	= 0x11,
	L1_ITLB10000	= 0x24,
	L1_ITLB10100	= 0x25,
	L1_ITLB10200	= 0x26,
	L1_ITLB10300	= 0x27,
	L1_DTLB10000	= 0x44,
	L1_DTLB10100	= 0x45,
	L1_DTLB10200	= 0x46,
	L1_DTLB10300	= 0x47,
	L1_ICACHE0	= 0x60,
	L1_ICACHE100	= 0x61,
	L1_ICACHE200	= 0x62,
	L1_ICACHE300	= 0x63,
	L1_ICACHE10000	= 0x64,
	L1_ICACHE10100	= 0x65,
	L1_ICACHE10200	= 0x66,
	L1_ICACHE10300	= 0x67,
	L1_DCACHE0	= 0x80,
	L1_DCACHE100	= 0x81,
	L1_DCACHE200	= 0x82,
	L1_DCACHE300	= 0x83,
	L1_DCACHE10000	= 0x84,
	L1_DCACHE10100	= 0x85,
	L1_DCACHE10200	= 0x86,
	L1_DCACHE10300	= 0x87,
	L2_CACHE0	= 0xc0,
	L2_CACHE100	= 0xc1,
	L2_CACHE200	= 0xc2,
	L2_CACHE300	= 0xc3,
	L2_CACHE10000	= 0xc4,
	L2_CACHE10100	= 0xc5,
	L2_CACHE10200	= 0xc6,
	L2_CACHE10300	= 0xc7,
	PMIC		= 0xe4,
	MISC_DATA	= 0xe8,
	RPM_SW		= 0xea,
	RPMH		= 0xec,
	CPUSS_REG	= 0xef,
	TMC_ETF		= 0xf0,
	ETF_SWAO	= 0xf1,
	ETF_SLPI	= 0xf3,
	ETF_LPASS	= 0xf4,
	CPUCP		= 0xf5,
	FCM		= 0xee,
	ETR_REG		= 0x100,
	ETF_REG		= 0x101,
	ETFSWAO_REG	= 0x102,
	ETFSLPI_REG	= 0x103,
	ETFLPASS_REG	= 0x104,
	ETR1_REG	= 0x105,
	L2_TLB0		= 0x120,
	L2_TLB100	= 0x121,
	L2_TLB200	= 0x122,
	L2_TLB300	= 0x123,
	L2_TLB10000	= 0x124,
	L2_TLB10100	= 0x125,
	L2_TLB10200	= 0x126,
	L2_TLB10300	= 0x127,
	C0_SCANDUMP	= 0x130,
	C100_SCANDUMP	= 0x131,
	C200_SCANDUMP	= 0x132,
	C300_SCANDUMP	= 0x133,
	C10000_SCANDUMP	= 0x134,
	C10100_SCANDUMP	= 0x135,
	C10200_SCANDUMP	= 0x136,
	C10300_SCANDUMP	= 0x137,
	LLCC1_D_CACHE	= 0x140,
	LLCC2_D_CACHE	= 0x141,
	MHM_SCAN	= 0x161,
	GEMNOC		= 0x162,
	OSM_REG		= 0x163,
	PCU_REG		= 0x164,
	FSM_DATA	= 0x165,
	L1_DCDIRTY0	= 0x170,
	L1_DCDIRTY100	= 0x171,
	L1_DCMTE0	= 0x180,
	L1_DCMTE100	= 0x181,
	L2_DCMTE0	= 0x190,
	L2_DCMTE100	= 0x191,
	L0_MOPCA10300	= 0x1a7,
	L2_VICTIM10300	= 0x1e7,
	SPR_CPU0	= 0x1f0,
	SPR_CPU1	= 0x1f1,
	SPR_CPU2	= 0x1f2,
	SPR_CPU3	= 0x1f3,
	SPR_CPU4	= 0x1f4,
	SPR_CPU5	= 0x1f5,
	SPR_CPU6	= 0x1f6,
	SPR_CPU7	= 0x1f7,
	SPR_CPU8	= 0x1f8,
	SPR_CPU9	= 0x1f9,
	SPR_CPU10	= 0x1fa,
	SPR_CPU11	= 0x1fb,
	L2_TLDTCSP200	= 0x202,
	L2_TLDTCSP300	= 0x203,
	L2_TLDTCSP10000	= 0x204,
	L2_TLDTCSP10100	= 0x205,
	L2_TLDTCSP10200	= 0x206,
	L2_TLDTCMP200	= 0x212,
	L2_TLDTCMP300	= 0x213,
	L2_TLDTCMP10000	= 0x214,
	L2_TLDTCMP10100	= 0x215,
	L2_TLDTCMP10200	= 0x216,
	SCANDUMP_SMMU	= 0x220,
	SCANDUMP_GPU	= 0x221,
	CACHE_CPU0	= 0x230,
	CACHE_CPU1	= 0x231,
	CACHE_CPU2	= 0x232,
	CACHE_CPU3	= 0x233,
	CACHE_CPU4	= 0x234,
	CACHE_CPU5	= 0x235,
	CACHE_CPU6	= 0x236,
	CACHE_CPU7	= 0x237,
	CACHE_CPU8	= 0x238,
	CACHE_CPU9	= 0x239,
	CACHE_CPU10	= 0x23a,
	CACHE_CPU11	= 0x23b,
	CACHE_CLUSTER0	= 0x240,
	CACHE_CLUSTER1	= 0x241,
	CACHE_CLUSTER2	= 0x242,
	C_CONTEXT	= 0x250,
	CPUSS_CLUSTER0	= 0x270,
	CPUSS_CLUSTER1	= 0x271,
	CPUSS_CLUSTER2	= 0x272,
	CPUSS_CPU0	= 0x280,
	CPUSS_CPU1	= 0x281,
	CPUSS_CPU2	= 0x282,
	CPUSS_CPU3	= 0x283,
	CPUSS_CPU4	= 0x284,
	CPUSS_CPU5	= 0x285,
	CPUSS_CPU6	= 0x286,
	CPUSS_CPU7	= 0x287,
	CPUSS_CPU8	= 0x288,
	CPUSS_CPU9	= 0x289,
	CPUSS_CPU10	= 0x28a,
	CPUSS_CPU11	= 0x28b,
};

static const struct dump_item lemans_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C0_SCANDUMP, 0x40000, "c0-scandump" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C100_SCANDUMP, 0x40000, "c100-scandump" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C200_SCANDUMP, 0x40000, "c200-scandump" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C300_SCANDUMP, 0x40000, "c300-scandump" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ C10000_SCANDUMP, 0x40000, "c10000-scandump" },
	{ C10100_SCANDUMP, 0x40000, "c10100-scandump" },
	{ C10200_SCANDUMP, 0x40000, "c10200-scandump" },
	{ C10300_SCANDUMP, 0x40000, "c10300-scandump" },
	{ CPUSS_REG, 0x20000, "cpuss-reg" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ FCM, 0x8400, "fcm" },
	{ L1_DCACHE0, 0x12100, "l1-dcache0" },
	{ L1_DCACHE100, 0x12100, "l1-dcache100" },
	{ L1_DCACHE200, 0x12100, "l1-dcache200" },
	{ L1_DCACHE300, 0x12100, "l1-dcache300" },
	{ L1_DCACHE10000, 0x12100, "l1-dcache10000" },
	{ L1_DCACHE10100, 0x12100, "l1-dcache10100" },
	{ L1_DCACHE10200, 0x12100, "l1-dcache10200" },
	{ L1_DCACHE10300, 0x12100, "l1-dcache10300" },
	{ L1_DTLB10000, 0x300, "l1-dtlb10000" },
	{ L1_DTLB10100, 0x300, "l1-dtlb10100" },
	{ L1_DTLB10200, 0x300, "l1-dtlb10200" },
	{ L1_DTLB10300, 0x300, "l1-dtlb10300" },
	{ L1_ICACHE0, 0x26100, "l1-icache0" },
	{ L1_ICACHE100, 0x26100, "l1-icache100" },
	{ L1_ICACHE200, 0x26100, "l1-icache200" },
	{ L1_ICACHE300, 0x26100, "l1-icache300" },
	{ L1_ICACHE10000, 0x26100, "l1-icache10000" },
	{ L1_ICACHE10100, 0x26100, "l1-icache10100" },
	{ L1_ICACHE10200, 0x26100, "l1-icache10200" },
	{ L1_ICACHE10300, 0x26100, "l1-icache10300" },
	{ L1_ITLB10000, 0x300, "l1-itlb10000" },
	{ L1_ITLB10100, 0x300, "l1-itlb10100" },
	{ L1_ITLB10200, 0x300, "l1-itlb10200" },
	{ L1_ITLB10300, 0x300, "l1-itlb10300" },
	{ L2_CACHE10000, 0x90100, "l2-cache10000" },
	{ L2_CACHE10100, 0x90100, "l2-cache10100" },
	{ L2_CACHE10200, 0x90100, "l2-cache10200" },
	{ L2_CACHE10300, 0x90100, "l2-cache10300" },
	{ L2_TLB0, 0x6100, "l2-tlb0" },
	{ L2_TLB100, 0x6100, "l2-tlb100" },
	{ L2_TLB200, 0x6100, "l2-tlb200" },
	{ L2_TLB300, 0x6100, "l2-tlb300" },
	{ L2_TLB10000, 0x6100, "l2-tlb10000" },
	{ L2_TLB10100, 0x6100, "l2-tlb10100" },
	{ L2_TLB10200, 0x6100, "l2-tlb10200" },
	{ L2_TLB10300, 0x6100, "l2-tlb10300" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ PMIC, 0x80000, "pmic" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ RPMH, 0x2000000, "rpmh" },
};

static const struct dump_item talos_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ RPMH, 0x2000000, "rpmh" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ PMIC, 0x10000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ TMC_ETF, 0x8000, "tmc-etf" },
	{ ETF_SWAO, 0x8000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETF_REG, 0x1000, "etf-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ L1_ICACHE0, 0x8800, "l1-icache0" },
	{ L1_ICACHE100, 0x8800, "l1-icache100" },
	{ L1_ICACHE200, 0x8800, "l1-icache200" },
	{ L1_ICACHE300, 0x8800, "l1-icache300" },
	{ L1_ICACHE10000, 0x8800, "l1-icache400" },
	{ L1_ICACHE10100, 0x8800, "l1-icache500" },
	{ L1_ICACHE10200, 0x11000, "l1-icache600" },
	{ L1_ICACHE10300, 0x11000, "l1-icache700" },
	{ L1_DCACHE0, 0x9000, "l1-dcache0" },
	{ L1_DCACHE100, 0x9000, "l1-dcache100" },
	{ L1_DCACHE200, 0x9000, "l1-dcache200" },
	{ L1_DCACHE300, 0x9000, "l1-dcache300" },
	{ L1_DCACHE10000, 0x9000, "l1-dcache400" },
	{ L1_DCACHE10100, 0x9000, "l1-dcache500" },
	{ L1_DCACHE10200, 0x12000, "l1-dcache600" },
	{ L1_DCACHE10300, 0x12000, "l1-dcache700" },
	{ L1_ITLB10200, 0x300, "l1-itlb600" },
	{ L1_ITLB10300, 0x300, "l1-itlb700" },
	{ L1_DTLB10200, 0x480, "l1-dtlb600" },
	{ L1_DTLB10300, 0x480, "l1-dtlb700" },
	{ L2_CACHE10200, 0x48000, "l2-cache600" },
	{ L2_CACHE10300, 0x48000, "l2-cache700" },
	{ L2_TLB0, 0x5000, "l2-tlb0" },
	{ L2_TLB100, 0x5000, "l2-tlb100" },
	{ L2_TLB200, 0x5000, "l2-tlb200" },
	{ L2_TLB300, 0x5000, "l2-tlb300" },
	{ L2_TLB10000, 0x5000, "l2-tlb400" },
	{ L2_TLB10100, 0x5000, "l2-tlb500" },
	{ L2_TLB10200, 0x7800, "l2-tlb600" },
	{ L2_TLB10300, 0x7800, "l2-tlb700" },
	{ LLCC1_D_CACHE, 0x6c000, "llcc1-d-cache" },
};

static const struct dump_item kodiak_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C0_SCANDUMP, 0x10100, "c0-scandump" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C100_SCANDUMP, 0x10100, "c100-scandump" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C200_SCANDUMP, 0x10100, "c200-scandump" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C300_SCANDUMP, 0x10100, "c300-scandump" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C10000_SCANDUMP, 0x40000, "c400-scandump" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C10100_SCANDUMP, 0x40000, "c500-scandump" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C10200_SCANDUMP, 0x40000, "c600-scandump" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ C10300_SCANDUMP, 0x40000, "c700-scandump" },
	{ CPUSS_REG, 0x30000, "cpuss-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ FCM, 0x8400, "fcm" },
	{ FSM_DATA, 0x400, "fsm-data" },
	{ GEMNOC, 0x100000, "gemnoc" },
	{ L1_DCACHE0, 0x9100, "l1-dcache0" },
	{ L1_DCACHE100, 0x9100, "l1-dcache100" },
	{ L1_DCACHE200, 0x9100, "l1-dcache200" },
	{ L1_DCACHE300, 0x9100, "l1-dcache300" },
	{ L1_DCACHE10000, 0x9100, "l1-dcache400" },
	{ L1_DCACHE10100, 0x9100, "l1-dcache500" },
	{ L1_DCACHE10200, 0x9100, "l1-dcache600" },
	{ L1_DCACHE10300, 0x12100, "l1-dcache700" },
	{ L1_DTLB10000, 0x300, "l1-dtlb400" },
	{ L1_DTLB10100, 0x300, "l1-dtlb500" },
	{ L1_DTLB10200, 0x300, "l1-dtlb600" },
	{ L1_DTLB10300, 0x3a0, "l1-dtlb700" },
	{ L1_ICACHE0, 0x10900, "l1-icache0" },
	{ L1_ICACHE100, 0x10900, "l1-icache100" },
	{ L1_ICACHE200, 0x10900, "l1-icache200" },
	{ L1_ICACHE300, 0x10900, "l1-icache300" },
	{ L1_ICACHE10000, 0x15100, "l1-icache400" },
	{ L1_ICACHE10100, 0x15100, "l1-icache500" },
	{ L1_ICACHE10200, 0x15100, "l1-icache600" },
	{ L1_ICACHE10300, 0x32100, "l1-icache700" },
	{ L1_ITLB10000, 0x300, "l1-itlb400" },
	{ L1_ITLB10100, 0x300, "l1-itlb500" },
	{ L1_ITLB10200, 0x300, "l1-itlb600" },
	{ L1_ITLB10300, 0x400, "l1-itlb700" },
	{ L2_CACHE10000, 0x90100, "l2-cache400" },
	{ L2_CACHE10100, 0x90100, "l2-cache500" },
	{ L2_CACHE10200, 0x90100, "l2-cache600" },
	{ L2_CACHE10300, 0x120100, "l2-cache700" },
	{ L2_TLB0, 0x5b00, "l2-tlb0" },
	{ L2_TLB100, 0x5b00, "l2-tlb100" },
	{ L2_TLB200, 0x5b00, "l2-tlb200" },
	{ L2_TLB300, 0x5b00, "l2-tlb300" },
	{ L2_TLB10000, 0x6100, "l2-tlb400" },
	{ L2_TLB10100, 0x6100, "l2-tlb500" },
	{ L2_TLB10200, 0x6100, "l2-tlb600" },
	{ L2_TLB10300, 0xc100, "l2-tlb700" },
	{ LLCC1_D_CACHE, 0x1141c0, "llcc1-d-cache" },
	{ LLCC2_D_CACHE, 0x1141c0, "llcc2-d-cache" },
	{ MHM_SCAN, 0x20000, "mhm-scan" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ OSM_REG, 0x400, "osm-reg" },
	{ PCU_REG, 0x400, "pcu-reg" },
	{ PMIC, 0x200000, "pmic" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ RPMH, 0x2000000, "rpmh" },
};

static const struct dump_item pakala_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ RPMH, 0x400000, "rpmh" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ PMIC, 0x200000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR1_REG, 0x1000, "etr1-reg" },
	{ ETF_SLPI, 0x4000, "etf-slpi" },
	{ ETFSLPI_REG, 0x1000, "etfslpi-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ OSM_REG, 0x400, "osm-reg" },
	{ PCU_REG, 0x400, "pcu-reg" },
	{ FSM_DATA, 0x400, "fsm-data" },
	{ SCANDUMP_SMMU, 0x40000, "scandump-smmu" },
	{ C0_SCANDUMP, 0x380000, "apps-scandump" },
};

static const struct dump_item kaanapali_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ RPMH, 0x400000, "rpmh" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ PMIC, 0x200000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR1_REG, 0x1000, "etr1-reg" },
	{ ETF_SLPI, 0x4000, "etf-slpi" },
	{ ETFSLPI_REG, 0x1000, "etfslpi-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ OSM_REG, 0x400, "osm-reg" },
	{ PCU_REG, 0x400, "pcu-reg" },
	{ FSM_DATA, 0x400, "fsm-data" },
	{ SCANDUMP_SMMU, 0x40000, "scandump-smmu" },
	{ C0_SCANDUMP, 0x380000, "apps-scandump" },
};

static const struct dump_item hamoa_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ C800_CONTEXT, 0x800, "c800-context" },
	{ C900_CONTEXT, 0x800, "c900-context" },
	{ C1000_CONTEXT, 0x800, "c1000-context" },
	{ C1100_CONTEXT, 0x800, "c1100-context" },
	{ CPUSS_REG, 0xa00000, "cpuss-reg" },
	{ RPMH, 0xc10000, "rpmh" },
	{ PMIC, 0x200000, "pmic" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x4000, "etr-reg" },
	{ ETFSWAO_REG, 0x4000, "etfswao-reg" },
	{ SPR_CPU0, 0x2000, "spr-cpu0" },
	{ SPR_CPU1, 0x2000, "spr-cpu1" },
	{ SPR_CPU2, 0x2000, "spr-cpu2" },
	{ SPR_CPU3, 0x2000, "spr-cpu3" },
	{ SPR_CPU4, 0x2000, "spr-cpu4" },
	{ SPR_CPU5, 0x2000, "spr-cpu5" },
	{ SPR_CPU6, 0x2000, "spr-cpu6" },
	{ SPR_CPU7, 0x2000, "spr-cpu7" },
	{ SPR_CPU8, 0x2000, "spr-cpu8" },
	{ SPR_CPU9, 0x2000, "spr-cpu9" },
	{ SPR_CPU10, 0x2000, "spr-cpu10" },
	{ SPR_CPU11, 0x2000, "spr-cpu11" },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu0" },
	{ CACHE_CPU1, 0x2aa000, "cache-cpu1" },
	{ CACHE_CPU2, 0x2aa000, "cache-cpu2" },
	{ CACHE_CPU3, 0x2aa000, "cache-cpu3" },
	{ CACHE_CPU4, 0x2aa000, "cache-cpu4" },
	{ CACHE_CPU5, 0x2aa000, "cache-cpu5" },
	{ CACHE_CPU6, 0x2aa000, "cache-cpu6" },
	{ CACHE_CPU7, 0x2aa000, "cache-cpu7" },
	{ CACHE_CPU8, 0x2aa000, "cache-cpu8" },
	{ CACHE_CPU9, 0x2aa000, "cache-cpu9" },
	{ CACHE_CPU10, 0x2aa000, "cache-cpu10" },
	{ CACHE_CPU11, 0x2aa000, "cache-cpu11" },
	{ C_CONTEXT, 0x2af0, "cpu-context" },
};

static const struct dump_item glymur_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context", 0 },
	{ C0_CONTEXT, 0x800, "c1-context", 1 },
	{ C0_CONTEXT, 0x800, "c2-context", 2 },
	{ C0_CONTEXT, 0x800, "c3-context", 3 },
	{ C0_CONTEXT, 0x800, "c4-context", 4 },
	{ C0_CONTEXT, 0x800, "c5-context", 5 },
	{ C0_CONTEXT, 0x800, "c6-context", 6 },
	{ C0_CONTEXT, 0x800, "c7-context", 7 },
	{ C0_CONTEXT, 0x800, "c8-context", 8 },
	{ C0_CONTEXT, 0x800, "c9-context", 9 },
	{ C0_CONTEXT, 0x800, "c10-context", 10 },
	{ C0_CONTEXT, 0x800, "c11-context", 11 },
	{ C0_CONTEXT, 0x800, "c12-context", 12 },
	{ C0_CONTEXT, 0x800, "c13-context", 13 },
	{ C0_CONTEXT, 0x800, "c14-context", 14 },
	{ C0_CONTEXT, 0x800, "c15-context", 15 },
	{ C0_CONTEXT, 0x800, "c16-context", 16 },
	{ C0_CONTEXT, 0x800, "c17-context", 17 },
	{ CPUSS_REG, 0xa00000, "cpuss-reg", 0 },
	{ RPMH, 0xc10000, "rpmh", 0 },
	{ PMIC, 0x200000, "pmic", 0 },
	{ ETF_SWAO, 0x10000, "etf-swao", 0 },
	{ ETR_REG, 0x4000, "etr-reg", 0 },
	{ ETFSWAO_REG, 0x4000, "etfswao-reg", 0 },
	{ SPR_CPU0, 0x2000, "spr-cpu0", 0 },
	{ SPR_CPU0, 0x2000, "spr-cpu1", 1 },
	{ SPR_CPU0, 0x2000, "spr-cpu2", 2 },
	{ SPR_CPU0, 0x2000, "spr-cpu3", 3 },
	{ SPR_CPU0, 0x2000, "spr-cpu4", 4 },
	{ SPR_CPU0, 0x2000, "spr-cpu5", 5 },
	{ SPR_CPU0, 0x2000, "spr-cpu6", 6 },
	{ SPR_CPU0, 0x2000, "spr-cpu7", 7 },
	{ SPR_CPU0, 0x2000, "spr-cpu8", 8 },
	{ SPR_CPU0, 0x2000, "spr-cpu9", 9 },
	{ SPR_CPU0, 0x2000, "spr-cpu10", 10 },
	{ SPR_CPU0, 0x2000, "spr-cpu11", 11 },
	{ SPR_CPU0, 0x2000, "spr-cpu12", 12 },
	{ SPR_CPU0, 0x2000, "spr-cpu13", 13 },
	{ SPR_CPU0, 0x2000, "spr-cpu14", 14 },
	{ SPR_CPU0, 0x2000, "spr-cpu15", 15 },
	{ SPR_CPU0, 0x2000, "spr-cpu16", 16 },
	{ SPR_CPU0, 0x2000, "spr-cpu17", 17 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu0", 0 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu1", 1 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu2", 2 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu3", 3 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu4", 4 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu5", 5 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu6", 6 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu7", 7 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu8", 8 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu9", 9 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu10", 10 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu11", 11 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu12", 12 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu13", 13 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu14", 14 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu15", 15 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu16", 16 },
	{ CACHE_CPU0, 0x2aa000, "cache-cpu17", 17 },
	{ C_CONTEXT, 0x4050, "cpu-context", 0 },
};

static const struct dump_item shikra_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C0_SCANDUMP, 0x10000, "c0-scandump" },
	{ C100_SCANDUMP, 0x10000, "c100-scandump" },
	{ C200_SCANDUMP, 0x10000, "c200-scandump" },
	{ C300_SCANDUMP, 0x40000, "c300-scandump" },
	{ L1_ICACHE0, 0x8900, "l1-icache0" },
	{ L1_ICACHE100, 0x8900, "l1-icache100" },
	{ L1_ICACHE200, 0x8900, "l1-icache200" },
	{ L1_ICACHE300, 0x8900, "l1-icache300" },
	{ L1_DCACHE0, 0x9100, "l1-dcache0" },
	{ L1_DCACHE100, 0x9100, "l1-dcache100" },
	{ L1_DCACHE200, 0x9100, "l1-dcache200" },
	{ L1_DCACHE300, 0x9100, "l1-dcache300" },
	{ L2_TLB0, 0x2100, "l2-tlb0" },
	{ L2_TLB100, 0x2100, "l2-tlb100" },
	{ L2_TLB200, 0x2100, "l2-tlb200" },
	{ L2_TLB300, 0x2100, "l2-tlb300" },
	{ RPM_SW, 0x30000, "rpm-sw" },
	{ PMIC, 0x40000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ TMC_ETF, 0x8000, "tmc-etf" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETF_REG, 0x1000, "etf-reg" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_LPASS, 0x8000, "etf-lpass" },
};

static const struct dump_item nord_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context", 0 },
	{ C0_CONTEXT, 0x800, "c1-context", 1 },
	{ C0_CONTEXT, 0x800, "c2-context", 2 },
	{ C0_CONTEXT, 0x800, "c3-context", 3 },
	{ C0_CONTEXT, 0x800, "c4-context", 4 },
	{ C0_CONTEXT, 0x800, "c5-context", 5 },
	{ C0_CONTEXT, 0x800, "c6-context", 6 },
	{ C0_CONTEXT, 0x800, "c7-context", 7 },
	{ C0_CONTEXT, 0x800, "c8-context", 8 },
	{ C0_CONTEXT, 0x800, "c9-context", 9 },
	{ C0_CONTEXT, 0x800, "c10-context", 10 },
	{ C0_CONTEXT, 0x800, "c11-context", 11 },
	{ C0_CONTEXT, 0x800, "c12-context", 12 },
	{ C0_CONTEXT, 0x800, "c13-context", 13 },
	{ C0_CONTEXT, 0x800, "c14-context", 14 },
	{ C0_CONTEXT, 0x800, "c15-context", 15 },
	{ C0_CONTEXT, 0x800, "c16-context", 16 },
	{ C0_CONTEXT, 0x800, "c17-context", 17 },
	{ PMIC, 0x80000, "pmic", 0 },
	{ MISC_DATA, 0x1000, "misc-data", 0 },
	{ RPM_SW, 0x28000, "rpm-sw", 0 },
	{ RPMH, 0x2000000, "rpmh", 0 },
	{ FCM, 0x8400, "fcm", 0 },
	{ TMC_ETF, 0x10000, "tmc-etf", 0 },
	{ ETF_SWAO, 0x8400, "etf-swao", 0 },
	{ ETR_REG, 0x1000, "etr-reg", 0 },
	{ ETR1_REG, 0x1000, "etr1_reg", 0 },
	{ ETF_REG, 0x1000, "etf-reg", 0 },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg", 0 },
	{ C0_SCANDUMP, 0x380000, "apps_scandump", 0 },
	{ FSM_DATA, 0x400, "fsm_data", 0 },
	{ SCANDUMP_SMMU, 0x40000, "scandump_smmu", 0 },
	{ CACHE_CPU0, 0x100000, "cache_cpu0", 0 },
	{ CACHE_CPU0, 0x100000, "cache_cpu1", 1 },
	{ CACHE_CPU0, 0x100000, "cache_cpu2", 2 },
	{ CACHE_CPU0, 0x100000, "cache_cpu3", 3 },
	{ CACHE_CPU0, 0x100000, "cache_cpu4", 4 },
	{ CACHE_CPU0, 0x100000, "cache_cpu5", 5 },
	{ CACHE_CPU0, 0x100000, "cache_cpu6", 6 },
	{ CACHE_CPU0, 0x100000, "cache_cpu7", 7 },
	{ CACHE_CPU0, 0x100000, "cache_cpu8", 8 },
	{ CACHE_CPU0, 0x100000, "cache_cpu9", 9 },
	{ CACHE_CPU0, 0x100000, "cache_cpu10", 10 },
	{ CACHE_CPU0, 0x100000, "cache_cpu11", 11 },
	{ CACHE_CPU0, 0x100000, "cache_cpu12", 12 },
	{ CACHE_CPU0, 0x100000, "cache_cpu13", 13 },
	{ CACHE_CPU0, 0x100000, "cache_cpu14", 14 },
	{ CACHE_CPU0, 0x100000, "cache_cpu15", 15 },
	{ CACHE_CPU0, 0x100000, "cache_cpu16", 16 },
	{ CACHE_CPU0, 0x100000, "cache_cpu17", 17 },
	{ CPUCP, 0x80000, "cpucp", 0 },
	{ CPUSS_CLUSTER0, 0x40000, "cpuss_cluster0", 0 },
	{ CPUSS_CLUSTER0, 0x40000, "cpuss_cluster1", 1 },
	{ CPUSS_CLUSTER0, 0x40000, "cpuss_cluster2", 2 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu0", 0 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu1", 1 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu2", 2 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu3", 3 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu4", 4 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu5", 5 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu6", 6 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu7", 7 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu8", 8 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu9", 9 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu10", 10 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu11", 11 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu12", 12 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu13", 13 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu14", 14 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu15", 15 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu16", 16 },
	{ CPUSS_CPU0, 0x40000, "cpuss_cpu17", 17 },
	{ SPR_CPU0, 0x2000, "spr_cpu0", 0 },
	{ SPR_CPU0, 0x2000, "spr_cpu1", 1 },
	{ SPR_CPU0, 0x2000, "spr_cpu2", 2 },
	{ SPR_CPU0, 0x2000, "spr_cpu3", 3 },
	{ SPR_CPU0, 0x2000, "spr_cpu4", 4 },
	{ SPR_CPU0, 0x2000, "spr_cpu5", 5 },
	{ SPR_CPU0, 0x2000, "spr_cpu6", 6 },
	{ SPR_CPU0, 0x2000, "spr_cpu7", 7 },
	{ SPR_CPU0, 0x2000, "spr_cpu8", 8 },
	{ SPR_CPU0, 0x2000, "spr_cpu9", 9 },
	{ SPR_CPU0, 0x2000, "spr_cpu10", 10 },
	{ SPR_CPU0, 0x2000, "spr_cpu11", 11 },
	{ SPR_CPU0, 0x2000, "spr_cpu12", 12 },
	{ SPR_CPU0, 0x2000, "spr_cpu13", 13 },
	{ SPR_CPU0, 0x2000, "spr_cpu14", 14 },
	{ SPR_CPU0, 0x2000, "spr_cpu15", 15 },
	{ SPR_CPU0, 0x2000, "spr_cpu16", 16 },
	{ SPR_CPU0, 0x2000, "spr_cpu17", 17 },
	{ CPUSS_REG, 0xa00000, "cpuss_reg", 0 },
	{ SCANDUMP_GPU, 0x300000, "scandump_gpu", 0 },
};

static const struct dump_item hawi_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ RPMH, 0x400000, "rpmh" },
	{ PMIC, 0x200000, "pmic" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR1_REG, 0x1000, "etr1-reg" },
	{ ETF_SLPI, 0x4000, "etf-slpi" },
	{ ETFSLPI_REG, 0x1000, "etfslpi-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ CACHE_CLUSTER0, 0x1600000, "cache-cluster0" },
	{ CACHE_CPU0, 0x200000, "cache-cpu0" },
	{ CACHE_CPU1, 0x200000, "cache-cpu1" },
	{ CACHE_CPU2, 0x200000, "cache-cpu2" },
	{ CACHE_CPU3, 0x200000, "cache-cpu3" },
	{ CACHE_CPU4, 0x200000, "cache-cpu4" },
	{ CACHE_CPU5, 0x200000, "cache-cpu5" },
	{ CACHE_CPU6, 0x200000, "cache-cpu6" },
	{ CACHE_CPU7, 0x200000, "cache-cpu7" },
	{ CPUCP, 0x80000, "cpucp" },
	{ CPUSS_CLUSTER0, 0x40000, "cpuss-cluster0" },
	{ CPUSS_CLUSTER1, 0x40000, "cpuss-cluster1" },
	{ CPUSS_CPU0, 0x40000, "cpuss-cpu0" },
	{ CPUSS_CPU1, 0x40000, "cpuss-cpu1" },
	{ CPUSS_CPU2, 0x40000, "cpuss-cpu2" },
	{ CPUSS_CPU3, 0x40000, "cpuss-cpu3" },
	{ CPUSS_CPU4, 0x40000, "cpuss-cpu4" },
	{ CPUSS_CPU5, 0x40000, "cpuss-cpu5" },
	{ CPUSS_CPU6, 0x40000, "cpuss-cpu6" },
	{ CPUSS_CPU7, 0x40000, "cpuss-cpu7" },
	{ SPR_CPU0, 0x2000, "spr-cpu0" },
	{ SPR_CPU1, 0x2000, "spr-cpu1" },
	{ SPR_CPU2, 0x2000, "spr-cpu2" },
	{ SPR_CPU3, 0x2000, "spr-cpu3" },
	{ SPR_CPU4, 0x2000, "spr-cpu4" },
	{ SPR_CPU5, 0x2000, "spr-cpu5" },
	{ SPR_CPU6, 0x2000, "spr-cpu6" },
	{ SPR_CPU7, 0x2000, "spr-cpu7" },
	{ CPUSS_REG, 0xa00000, "cpuss-reg" },
	{ SCANDUMP_GPU, 0x300000, "scandump-gpu" },
	{ SCANDUMP_SMMU, 0x40000, "scandump-smmu" },
};

static const struct dump_item maili_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ RPMH, 0x400000, "rpmh" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ PMIC, 0x200000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR1_REG, 0x1000, "etr1-reg" },
	{ ETF_SLPI, 0x4000, "etf-slpi" },
	{ ETFSLPI_REG, 0x1000, "etfslpi-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ OSM_REG, 0x400, "osm-reg" },
	{ PCU_REG, 0x400, "pcu-reg" },
	{ FSM_DATA, 0x400, "fsm-data" },
	{ SCANDUMP_SMMU, 0x40000, "scandump-smmu" },
	{ C0_SCANDUMP, 0x380000, "apps-scandump" },
	{ SCANDUMP_GPU, 0x900000, "scandump-gpu" },
	{ CPUSS_REG, 0xa00000, "cpuss-reg" },
	{ SPR_CPU0, 0x2000, "spr-cpu0" },
	{ SPR_CPU1, 0x2000, "spr-cpu1" },
	{ SPR_CPU2, 0x2000, "spr-cpu2" },
	{ SPR_CPU3, 0x2000, "spr-cpu3" },
	{ SPR_CPU4, 0x2000, "spr-cpu4" },
	{ SPR_CPU5, 0x2000, "spr-cpu5" },
	{ SPR_CPU6, 0x2000, "spr-cpu6" },
	{ SPR_CPU7, 0x2000, "spr-cpu7" },
	{ CPUSS_CPU0, 0x40000, "cpuss-cpu0" },
	{ CPUSS_CPU1, 0x40000, "cpuss-cpu1" },
	{ CPUSS_CPU2, 0x40000, "cpuss-cpu2" },
	{ CPUSS_CPU3, 0x40000, "cpuss-cpu3" },
	{ CPUSS_CPU4, 0x40000, "cpuss-cpu4" },
	{ CPUSS_CPU5, 0x40000, "cpuss-cpu5" },
	{ CPUSS_CPU6, 0x40000, "cpuss-cpu6" },
	{ CPUSS_CPU7, 0x40000, "cpuss-cpu7" },
	{ CPUSS_CLUSTER0, 0x40000, "cpuss-cluster0" },
	{ CPUSS_CLUSTER1, 0x40000, "cpuss-cluster1" },
	{ CPUCP, 0x80000, "cpucp" },
	{ CACHE_CPU0, 0x200000, "cache-cpu0" },
	{ CACHE_CPU1, 0x200000, "cache-cpu1" },
	{ CACHE_CPU2, 0x200000, "cache-cpu2" },
	{ CACHE_CPU3, 0x200000, "cache-cpu3" },
	{ CACHE_CPU4, 0x200000, "cache-cpu4" },
	{ CACHE_CPU5, 0x200000, "cache-cpu5" },
	{ CACHE_CPU6, 0x200000, "cache-cpu6" },
	{ CACHE_CPU7, 0x200000, "cache-cpu7" },
	{ CACHE_CLUSTER0, 0x1600000, "cache-cluster0" },
};

static const struct dump_item eliza_items[] = {
	{ C0_CONTEXT, 0x800, "c0-context" },
	{ C100_CONTEXT, 0x800, "c100-context" },
	{ C200_CONTEXT, 0x800, "c200-context" },
	{ C300_CONTEXT, 0x800, "c300-context" },
	{ C400_CONTEXT, 0x800, "c400-context" },
	{ C500_CONTEXT, 0x800, "c500-context" },
	{ C600_CONTEXT, 0x800, "c600-context" },
	{ C700_CONTEXT, 0x800, "c700-context" },
	{ L1_ICACHE0, 0x22100, "l1-icache0" },
	{ L1_ICACHE100, 0x22100, "l1-icache100" },
	{ L1_ICACHE200, 0x22100, "l1-icache200" },
	{ L1_ICACHE300, 0x22100, "l1-icache300" },
	{ L1_ICACHE10000, 0x22100, "l1-icache10000" },
	{ L1_ICACHE10100, 0x22100, "l1-icache10100" },
	{ L1_ICACHE10200, 0x22100, "l1-icache10200" },
	{ L1_ICACHE10300, 0x22100, "l1-icache10300" },
	{ L1_DCACHE0, 0x12100, "l1-dcache0" },
	{ L1_DCACHE100, 0x12100, "l1-dcache100" },
	{ L1_DCACHE200, 0x1a100, "l1-dcache200" },
	{ L1_DCACHE300, 0x1a100, "l1-dcache300" },
	{ L1_DCACHE10000, 0x1a100, "l1-dcache10000" },
	{ L1_DCACHE10100, 0x1a100, "l1-dcache10100" },
	{ L1_DCACHE10200, 0x1a100, "l1-dcache10200" },
	{ L1_DCACHE10300, 0x1a100, "l1-dcache10300" },
	{ L1_ITLB10300, 0x600, "l1-itlb10300" },
	{ L1_DTLB10300, 0xa00, "l1-dtlb10300" },
	{ L2_CACHE0, 0x90100, "l2-cache0" },
	{ L2_CACHE100, 0x90100, "l2-cache100" },
	{ L2_CACHE200, 0xd0100, "l2-cache200" },
	{ L2_CACHE300, 0xd0100, "l2-cache300" },
	{ L2_CACHE10000, 0xd0100, "l2-cache10000" },
	{ L2_CACHE10100, 0xd0100, "l2-cache10100" },
	{ L2_CACHE10200, 0xd0100, "l2-cache10200" },
	{ L2_CACHE10300, 0x340100, "l2-cache10300" },
	{ L2_TLB0, 0xf700, "l2-tlb0" },
	{ L2_TLB100, 0xf700, "l2-tlb100" },
	{ L2_TLB10300, 0xa900, "l2-tlb10300" },
	{ L1_DCDIRTY0, 0x2100, "l1-dcdirty0" },
	{ L1_DCDIRTY100, 0x2100, "l1-dcdirty100" },
	{ L1_DCMTE0, 0x2100, "l1-dcmte0" },
	{ L1_DCMTE100, 0x2100, "l1-dcmte100" },
	{ L2_DCMTE0, 0x10100, "l2-dcmte0" },
	{ L2_DCMTE100, 0x10100, "l2-dcmte100" },
	{ L0_MOPCA10300, 0x4100, "l0-mopca10300" },
	{ L2_VICTIM10300, 0x2100, "l2-victim10300" },
	{ L2_TLDTCSP200, 0x7900, "l2-tldtcsp200" },
	{ L2_TLDTCSP300, 0x7900, "l2-tldtcsp300" },
	{ L2_TLDTCSP10000, 0x7900, "l2-tldtcsp10000" },
	{ L2_TLDTCSP10100, 0x7900, "l2-tldtcsp10100" },
	{ L2_TLDTCSP10200, 0x7900, "l2-tldtcsp10200" },
	{ L2_TLDTCMP200, 0x1300, "l2-tldtcmp200" },
	{ L2_TLDTCMP300, 0x1300, "l2-tldtcmp300" },
	{ L2_TLDTCMP10000, 0x1300, "l2-tldtcmp10000" },
	{ L2_TLDTCMP10100, 0x1300, "l2-tldtcmp10100" },
	{ L2_TLDTCMP10200, 0x1300, "l2-tldtcmp10200" },
	{ RPMH, 0x400000, "rpmh" },
	{ RPM_SW, 0x28000, "rpm-sw" },
	{ PMIC, 0x200000, "pmic" },
	{ FCM, 0x8400, "fcm" },
	{ MISC_DATA, 0x1000, "misc-data" },
	{ ETF_SWAO, 0x10000, "etf-swao" },
	{ ETR_REG, 0x1000, "etr-reg" },
	{ ETFSWAO_REG, 0x1000, "etfswao-reg" },
	{ ETR1_REG, 0x1000, "etr1-reg" },
	{ ETF_SLPI, 0x4000, "etf-slpi" },
	{ ETFSLPI_REG, 0x1000, "etfslpi-reg" },
	{ ETF_LPASS, 0x4000, "etf-lpass" },
	{ ETFLPASS_REG, 0x1000, "etflpass-reg" },
	{ OSM_REG, 0x400, "osm-reg" },
	{ PCU_REG, 0x400, "pcu-reg" },
	{ FSM_DATA, 0x400, "fsm-data" },
	{ SCANDUMP_SMMU, 0x40000, "scandump-smmu" },
	{ SCANDUMP_GPU, 0x300000, "scandump-gpu" },
	{ CPUSS_REG, 0x36000, "cpuss-reg" },
	{ SPR_CPU0, 0x2000, "spr-cpu0" },
	{ SPR_CPU1, 0x2000, "spr-cpu1" },
	{ SPR_CPU2, 0x2000, "spr-cpu2" },
	{ SPR_CPU3, 0x2000, "spr-cpu3" },
	{ SPR_CPU4, 0x2000, "spr-cpu4" },
	{ SPR_CPU5, 0x2000, "spr-cpu5" },
	{ SPR_CPU6, 0x2000, "spr-cpu6" },
	{ SPR_CPU7, 0x2000, "spr-cpu7" },
};

static const struct dump_table lemans_dump_table = {
	.items		= lemans_items,
	.num_of_items	= ARRAY_SIZE(lemans_items),
	.imem_base	= 0x146d8010,
	.imem_size	= 0x8,
};

static const struct dump_table talos_dump_table = {
	.items		= talos_items,
	.num_of_items	= ARRAY_SIZE(talos_items),
	.imem_base	= 0x146aa010,
	.imem_size	= 0x8,
};

static const struct dump_table kodiak_dump_table = {
	.items		= kodiak_items,
	.num_of_items	= ARRAY_SIZE(kodiak_items),
	.imem_base	= 0x146aa010,
	.imem_size	= 0x8,
};

static const struct dump_table pakala_dump_table = {
	.items		= pakala_items,
	.num_of_items	= ARRAY_SIZE(pakala_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
};

static const struct dump_table kaanapali_dump_table = {
	.items		= kaanapali_items,
	.num_of_items	= ARRAY_SIZE(kaanapali_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
};

static const struct dump_table hamoa_dump_table = {
	.items		= hamoa_items,
	.num_of_items	= ARRAY_SIZE(hamoa_items),
	.imem_base	= 0x146aa010,
	.imem_size	= 0x8,
};

static const struct dump_table shikra_dump_table = {
	.items		= shikra_items,
	.num_of_items	= ARRAY_SIZE(shikra_items),
	.imem_base	= 0xc11e010,
	.imem_size	= 0x8,
};

static const struct dump_table glymur_dump_table = {
	.items		= glymur_items,
	.num_of_items	= ARRAY_SIZE(glymur_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
	.entry_wp	= true,
};

static const struct dump_table nord_dump_table = {
	.items		= nord_items,
	.num_of_items	= ARRAY_SIZE(nord_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
	.entry_wp	= true,
};

static const struct dump_table hawi_dump_table = {
	.items		= hawi_items,
	.num_of_items	= ARRAY_SIZE(hawi_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
};

static const struct dump_table maili_dump_table = {
	.items		= maili_items,
	.num_of_items	= ARRAY_SIZE(maili_items),
	.imem_base	= 0x14680010,
	.imem_size	= 0x8,
};

static const struct dump_table eliza_dump_table = {
	.items		= eliza_items,
	.num_of_items	= ARRAY_SIZE(eliza_items),
	.imem_base	= 0x0,
	.imem_size	= 0x0,
};

static int __init mem_dump_dev_init(void)
{
	int ret;
	u32 soc_id;

	mem_dump_pdev = platform_device_alloc(DEV_NAME, -1);
	if (!mem_dump_pdev)
		return -ENOMEM;

	ret = qcom_smem_get_soc_id(&soc_id);
	if (ret)
		goto fail;

	switch (soc_id) {
	case 377:
	case 380:
	case 384:
	case 401:
	case 406:
	case 680:
		ret = platform_device_add_data(mem_dump_pdev,
				&talos_dump_table, sizeof(talos_dump_table));
		if (ret)
			goto fail;

		break;
	case 534:
	case 606:
	case 667:
	case 674:
	case 675:
	case 676:
		ret = platform_device_add_data(mem_dump_pdev,
				&lemans_dump_table, sizeof(lemans_dump_table));
		if (ret)
			goto fail;

		break;
	case 475:
	case 497:
	case 498:
	case 515:
		ret = platform_device_add_data(mem_dump_pdev,
				&kodiak_dump_table, sizeof(kodiak_dump_table));
		if (ret)
			goto fail;

		break;
	case 618:
	case 639:
	case 705:
	case 706:
		ret = platform_device_add_data(mem_dump_pdev,
				&pakala_dump_table, sizeof(pakala_dump_table));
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
		ret = platform_device_add_data(mem_dump_pdev,
				&kaanapali_dump_table, sizeof(kaanapali_dump_table));
		if (ret)
			goto fail;

		break;
	/* Hamoa chip IDs */
	case 555:
	case 615:
	case 616:
	case 709:
	case 710:
	/* Purwa chip IDs */
	case 635:
	case 711:
	case 799:
		ret = platform_device_add_data(mem_dump_pdev,
				&hamoa_dump_table, sizeof(hamoa_dump_table));
		if (ret)
			goto fail;

		break;
	case 756:
	case 758:
	case 759:
		ret = platform_device_add_data(mem_dump_pdev,
				&shikra_dump_table, sizeof(shikra_dump_table));
		if (ret)
			goto fail;
		break;
	case 662:
	case 698:
	case 699:
	case 718:
	case 719:
		ret = platform_device_add_data(mem_dump_pdev,
				&glymur_dump_table, sizeof(glymur_dump_table));
		if (ret)
			goto fail;
		break;
	case 648:
	case 690:
	case 691:
	case 692:
	case 798:
	case 803:
		ret = platform_device_add_data(mem_dump_pdev,
				&nord_dump_table, sizeof(nord_dump_table));
		if (ret)
			goto fail;
		break;
	case 707:
	case 708:
	case 755:
	case 760:
		ret = platform_device_add_data(mem_dump_pdev,
				&hawi_dump_table, sizeof(hawi_dump_table));
		if (ret)
			goto fail;
		break;
	case 735:
	case 741:
	case 793:
	case 794:
		ret = platform_device_add_data(mem_dump_pdev,
				&maili_dump_table, sizeof(maili_dump_table));
		if (ret)
			goto fail;
		break;
	case 659:
	case 686:
	case 720:
	case 721:
	case 731:
	case 732:
		ret = platform_device_add_data(mem_dump_pdev,
				&eliza_dump_table, sizeof(eliza_dump_table));
		if (ret)
			goto fail;
		break;
	default:
		dev_err(&mem_dump_pdev->dev, "Invalid SoC ID\n");
		ret = -EINVAL;
		goto fail;
	}

	ret = platform_device_add(mem_dump_pdev);
	if (ret)
		goto fail;

	dev_info(&mem_dump_pdev->dev, "Register platform device successfully\n");

	return 0;

fail:
	dev_err(&mem_dump_pdev->dev,
		"Failed to register memory dump platform device\n");
	platform_device_put(mem_dump_pdev);

	return ret;
}

static void __exit mem_dump_dev_exit(void)
{
	platform_device_unregister(mem_dump_pdev);
}

late_initcall(mem_dump_dev_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm Technologies Inc. Memory Dump driver V2, device stub");
