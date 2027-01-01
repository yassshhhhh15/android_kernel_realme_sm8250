// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm PCIe root complex driver
 *
 * Copyright (c) 2014-2015, The Linux Foundation. All rights reserved.
 * Copyright 2015 Linaro Limited.
 *
 * Author: Stanimir Varbanov <svarbanov@mm-sol.com>
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/moduleparam.h>
#include <linux/rpmsg.h>
#include <linux/crc8.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interconnect.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/of_pci.h>
#include <linux/pci.h>
#include <linux/pci-ecam.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/qcom_pcie_rc.h>
#include <linux/platform_device.h>
#include <linux/phy/pcie.h>
#include <linux/phy/phy.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/units.h>

#include "../../pci.h"
#include "../pci-host-common.h"
#include "pcie-designware.h"
#include "pcie-qcom-common.h"

/* PARF registers */
#define PARF_SYS_CTRL				0x00
#define PARF_PM_CTRL				0x20
#define PARF_PM_STTS				0x24
#define PARF_PCS_DEEMPH				0x34
#define PARF_PCS_SWING				0x38
#define PARF_PHY_CTRL				0x40
#define PARF_PHY_REFCLK				0x4c
#define PARF_CONFIG_BITS			0x50
#define PARF_DBI_BASE_ADDR			0x168
#define PARF_SLV_ADDR_SPACE_SIZE		0x16c
#define PARF_MHI_CLOCK_RESET_CTRL		0x174
#define PARF_AXI_MSTR_WR_ADDR_HALT		0x178
#define PARF_AXI_MSTR_WR_ADDR_HALT_V2		0x1a8
#define PARF_Q2A_FLUSH				0x1ac
#define PARF_LTSSM				0x1b0
#define PARF_SLV_DBI_ELBI			0x1b4
#define PARF_SID_OFFSET				0x234
#define PARF_BDF_TRANSLATE_CFG			0x24c
#define PARF_DBI_BASE_ADDR_V2			0x350
#define PARF_DBI_BASE_ADDR_V2_HI		0x354
#define PARF_SLV_ADDR_SPACE_SIZE_V2		0x358
#define PARF_SLV_ADDR_SPACE_SIZE_V2_HI		0x35c
#define PARF_BLOCK_SLV_AXI_WR_BASE		0x360
#define PARF_BLOCK_SLV_AXI_WR_BASE_HI		0x364
#define PARF_BLOCK_SLV_AXI_WR_LIMIT		0x368
#define PARF_BLOCK_SLV_AXI_WR_LIMIT_HI		0x36c
#define PARF_BLOCK_SLV_AXI_RD_BASE		0x370
#define PARF_BLOCK_SLV_AXI_RD_BASE_HI		0x374
#define PARF_BLOCK_SLV_AXI_RD_LIMIT		0x378
#define PARF_BLOCK_SLV_AXI_RD_LIMIT_HI		0x37c
#define PARF_ECAM_BASE				0x380
#define PARF_ECAM_BASE_HI			0x384
#define PARF_NO_SNOOP_OVERRIDE			0x3d4
#define PARF_ATU_BASE_ADDR			0x634
#define PARF_ATU_BASE_ADDR_HI			0x638
#define PARF_DEVICE_TYPE			0x1000
#define PARF_BDF_TO_SID_TABLE_N			0x2000
#define PARF_BDF_TO_SID_CFG			0x2c00

/* ELBI registers */
#define ELBI_SYS_CTRL				0x04

/* DBI registers */
#define AXI_MSTR_RESP_COMP_CTRL0		0x818
#define AXI_MSTR_RESP_COMP_CTRL1		0x81c

/* MHI registers */
#define PARF_DEBUG_CNT_PM_LINKST_IN_L2		0xc04
#define PARF_DEBUG_CNT_PM_LINKST_IN_L1		0xc0c
#define PARF_DEBUG_CNT_PM_LINKST_IN_L0S		0xc10
#define PARF_DEBUG_CNT_AUX_CLK_IN_L1SUB_L1	0xc84
#define PARF_DEBUG_CNT_AUX_CLK_IN_L1SUB_L2	0xc88

/* PARF_SYS_CTRL register fields */
#define MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN	BIT(29)
#define PCIE_ECAM_BLOCKER_EN			BIT(26)
#define MST_WAKEUP_EN				BIT(13)
#define SLV_WAKEUP_EN				BIT(12)
#define MSTR_ACLK_CGC_DIS			BIT(10)
#define SLV_ACLK_CGC_DIS			BIT(9)
#define CORE_CLK_CGC_DIS			BIT(6)
#define AUX_PWR_DET				BIT(4)
#define L23_CLK_RMV_DIS				BIT(2)
#define AUX_CLK_SYNC_DIS			BIT(3)
#define L1_CLK_RMV_DIS				BIT(1)

#define PARF_CLKREQ_OVERRIDE			0x2b0
#define PARF_CLKREQ_IN_VALUE			BIT(3)
#define PARF_CLKREQ_IN_ENABLE			BIT(1)

#define PCIE_AUX_CLK_FREQ_REG			0xb40
#define PCIE_AUX_CLK_FREQ_19P2MHZ		19
#define PCIE_AUX_CLK_FREQ_19P2MHZ_515		0x14
#define PARF_SYS_CTRL_SM8250_515		0x365e

/* PARF_PM_CTRL register fields */
#define REQ_NOT_ENTR_L1				BIT(5)

/* PARF_PM_STTS register fields */
#define PM_LINKST_IN_L2				BIT(5)
#define QCOM_PCIE_L23_READY_TIMEOUT_US		100000

/* PARF_PCS_DEEMPH register fields */
#define PCS_DEEMPH_TX_DEEMPH_GEN1(x)		FIELD_PREP(GENMASK(21, 16), x)
#define PCS_DEEMPH_TX_DEEMPH_GEN2_3_5DB(x)	FIELD_PREP(GENMASK(13, 8), x)
#define PCS_DEEMPH_TX_DEEMPH_GEN2_6DB(x)	FIELD_PREP(GENMASK(5, 0), x)

/* PARF_PCS_SWING register fields */
#define PCS_SWING_TX_SWING_FULL(x)		FIELD_PREP(GENMASK(14, 8), x)
#define PCS_SWING_TX_SWING_LOW(x)		FIELD_PREP(GENMASK(6, 0), x)

/* PARF_PHY_CTRL register fields */
#define PHY_CTRL_PHY_TX0_TERM_OFFSET_MASK	GENMASK(20, 16)
#define PHY_CTRL_PHY_TX0_TERM_OFFSET(x)		FIELD_PREP(PHY_CTRL_PHY_TX0_TERM_OFFSET_MASK, x)
#define PHY_TEST_PWR_DOWN			BIT(0)

/* PARF_PHY_REFCLK register fields */
#define PHY_REFCLK_SSP_EN			BIT(16)
#define PHY_REFCLK_USE_PAD			BIT(12)

/* PARF_CONFIG_BITS register fields */
#define PHY_RX0_EQ(x)				FIELD_PREP(GENMASK(26, 24), x)

/* PARF_SLV_ADDR_SPACE_SIZE register value */
#define SLV_ADDR_SPACE_SZ			0x80000000

/* PARF_MHI_CLOCK_RESET_CTRL register fields */
#define AHB_CLK_EN				BIT(0)
#define MSTR_AXI_CLK_EN				BIT(1)
#define BYPASS					BIT(4)

/* PARF_AXI_MSTR_WR_ADDR_HALT register fields */
#define EN					BIT(31)

/* PARF_LTSSM register fields */
#define LTSSM_EN				BIT(8)

/* PARF_SLV_DBI_ELBI */
#define SLV_DBI_ELBI_ADDR_BASE			GENMASK(11, 0)

/* PARF_NO_SNOOP_OVERRIDE register fields */
#define WR_NO_SNOOP_OVERRIDE_EN			BIT(1)
#define RD_NO_SNOOP_OVERRIDE_EN			BIT(3)

/* PARF_DEVICE_TYPE register fields */
#define DEVICE_TYPE_RC				0x4

/* PARF_BDF_TO_SID_CFG fields */
#define BDF_TO_SID_BYPASS			BIT(0)

/* ELBI_SYS_CTRL register fields */
#define ELBI_SYS_CTRL_LT_ENABLE			BIT(0)
#define ELBI_SYS_CTRL_PME_TURNOFF_MSG		BIT(4)

/* AXI_MSTR_RESP_COMP_CTRL0 register fields */
#define CFG_REMOTE_RD_REQ_BRIDGE_SIZE_2K	0x4
#define CFG_REMOTE_RD_REQ_BRIDGE_SIZE_4K	0x5

/* AXI_MSTR_RESP_COMP_CTRL1 register fields */
#define CFG_BRIDGE_SB_INIT			BIT(0)

/* PCI_EXP_SLTCAP register fields */
#define PCIE_CAP_SLOT_POWER_LIMIT_VAL		FIELD_PREP(PCI_EXP_SLTCAP_SPLV, 250)
#define PCIE_CAP_SLOT_POWER_LIMIT_SCALE		FIELD_PREP(PCI_EXP_SLTCAP_SPLS, 1)
#define PCIE_CAP_SLOT_VAL			(PCI_EXP_SLTCAP_ABP | \
						PCI_EXP_SLTCAP_PCP | \
						PCI_EXP_SLTCAP_MRLSP | \
						PCI_EXP_SLTCAP_AIP | \
						PCI_EXP_SLTCAP_PIP | \
						PCI_EXP_SLTCAP_HPS | \
						PCI_EXP_SLTCAP_EIP | \
						PCIE_CAP_SLOT_POWER_LIMIT_VAL | \
						PCIE_CAP_SLOT_POWER_LIMIT_SCALE)

#define PERST_DELAY_US				1000

#define QCOM_PCIE_CRC8_POLYNOMIAL		(BIT(2) | BIT(1) | BIT(0))

#define QCOM_PCIE_LINK_SPEED_TO_BW(speed) \
		Mbps_to_icc(PCIE_SPEED2MBS_ENC(pcie_link_speed[speed]))

struct qcom_pcie_resources_1_0_0 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control *core;
	struct regulator *vdda;
};

#define QCOM_PCIE_2_1_0_MAX_RESETS		6
#define QCOM_PCIE_2_1_0_MAX_SUPPLY		3
struct qcom_pcie_resources_2_1_0 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control_bulk_data resets[QCOM_PCIE_2_1_0_MAX_RESETS];
	int num_resets;
	struct regulator_bulk_data supplies[QCOM_PCIE_2_1_0_MAX_SUPPLY];
};

#define QCOM_PCIE_2_3_2_MAX_SUPPLY		2
struct qcom_pcie_resources_2_3_2 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct regulator_bulk_data supplies[QCOM_PCIE_2_3_2_MAX_SUPPLY];
};

#define QCOM_PCIE_2_3_3_MAX_RESETS		7
struct qcom_pcie_resources_2_3_3 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control_bulk_data rst[QCOM_PCIE_2_3_3_MAX_RESETS];
};

#define QCOM_PCIE_2_4_0_MAX_RESETS		12
struct qcom_pcie_resources_2_4_0 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control_bulk_data resets[QCOM_PCIE_2_4_0_MAX_RESETS];
	int num_resets;
};

#define QCOM_PCIE_2_7_0_MAX_SUPPLIES		2
struct qcom_pcie_resources_2_7_0 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct regulator_bulk_data supplies[QCOM_PCIE_2_7_0_MAX_SUPPLIES];
	struct reset_control *rst;
};

struct qcom_pcie_resources_2_9_0 {
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control *rst;
};

union qcom_pcie_resources {
	struct qcom_pcie_resources_1_0_0 v1_0_0;
	struct qcom_pcie_resources_2_1_0 v2_1_0;
	struct qcom_pcie_resources_2_3_2 v2_3_2;
	struct qcom_pcie_resources_2_3_3 v2_3_3;
	struct qcom_pcie_resources_2_4_0 v2_4_0;
	struct qcom_pcie_resources_2_7_0 v2_7_0;
	struct qcom_pcie_resources_2_9_0 v2_9_0;
};

struct qcom_pcie;

struct qcom_pcie_ops {
	int (*get_resources)(struct qcom_pcie *pcie);
	int (*init)(struct qcom_pcie *pcie);
	int (*post_init)(struct qcom_pcie *pcie);
	void (*host_post_init)(struct qcom_pcie *pcie);
	void (*deinit)(struct qcom_pcie *pcie);
	void (*ltssm_enable)(struct qcom_pcie *pcie);
	int (*config_sid)(struct qcom_pcie *pcie);
};

 /**
  * struct qcom_pcie_cfg - Per SoC config struct
  * @ops: qcom PCIe ops structure
  * @override_no_snoop: Override NO_SNOOP attribute in TLP to enable cache
  * snooping
  * @firmware_managed: Set if the Root Complex is firmware managed
  */
struct qcom_pcie_cfg {
	const struct qcom_pcie_ops *ops;
	bool override_no_snoop;
	bool firmware_managed;
	bool no_l0s;
};

struct qcom_pcie_port {
	struct list_head list;
	struct gpio_desc *reset;
	struct phy *phy;
};

struct qcom_pcie {
	struct dw_pcie *pci;
	void __iomem *parf;			/* DT parf */
	void __iomem *mhi;
	union qcom_pcie_resources res;
	struct icc_path *icc_mem;
	struct icc_path *icc_cpu;
	const struct qcom_pcie_cfg *cfg;
	struct dentry *debugfs;
	struct list_head ports;
	struct mutex rc_lock;
	int domain;
	struct clk *phy_refgen_clk;
	struct pci_saved_state *rp_state;
	int rp_irq;
	bool rp_irq_disabled;
	struct gpio_desc *wake_gpio;
	int wake_irq;
	bool wake_irq_disabled;
	bool wake_irq_wake_enabled;
	atomic_long_t wake_irq_cnt;
	bool rp_resume_snap_logged;
	ktime_t perst_assert_time;
	bool perst_asserted;
	bool rc_suspended;
	bool rc_rpm_released;
	bool rc_rpm_forced;
	bool rc_icc_cpu_disabled;
	bool drv_suspended;
	u32 drv_clks_disabled_mask;
	u32 drv_msi_disabled_mask;
	unsigned long drv_suspend_cnt;
	struct notifier_block genpd_nb;
	bool suspended;
	bool link_down_suspend;
	bool use_pm_opp;
	bool pipe_clk_enabled;
};

#define to_qcom_pcie(x)		dev_get_drvdata((x)->dev)

static void qcom_perst_assert(struct qcom_pcie *pcie, bool assert)
{
	struct qcom_pcie_port *port;
	int val = assert ? 1 : 0;

	list_for_each_entry(port, &pcie->ports, list)
		gpiod_set_value_cansleep(port->reset, val);

	usleep_range(PERST_DELAY_US, PERST_DELAY_US + 500);
}

static bool rc2_515_compat = true;
module_param(rc2_515_compat, bool, 0644);
MODULE_PARM_DESC(rc2_515_compat,
		 "Align SM8250 RC2 PARF/AUX/LTSSM/ASPM with 5.15 pci-msm (default Y)");

static DEFINE_SPINLOCK(sm8250_rc_pm_lock);
static u32 sm8250_rc_present_mask;
static u32 sm8250_rc_late_mask;
static u32 sm8250_rc_collapsed_mask;

static bool qcom_pcie_is_sm8250(struct qcom_pcie *pcie)
{
	return pcie && pcie->pci && pcie->pci->dev &&
	       of_device_is_compatible(pcie->pci->dev->of_node,
				       "qcom,pcie-sm8250");
}

static bool qcom_pcie_is_sm8250_rc2_compat(struct qcom_pcie *pcie)
{
	return READ_ONCE(rc2_515_compat) && pcie && pcie->domain == 2 &&
	       qcom_pcie_is_sm8250(pcie);
}

static void qcom_pcie_finish_forced_rpm_resume(struct qcom_pcie *pcie)
{
	if (pcie->rc_rpm_forced) {
		pm_runtime_force_resume(pcie->pci->dev);
		pcie->rc_rpm_forced = false;
	}
}

static void qcom_pcie_put_clk(void *data)
{
	clk_put(data);
}

static void qcom_ep_reset_assert(struct qcom_pcie *pcie)
{
	qcom_perst_assert(pcie, true);
	if (!pcie->perst_asserted) {
		pcie->perst_assert_time = ktime_get_boottime();
		pcie->perst_asserted = true;
	}
}

static void qcom_ep_reset_deassert(struct qcom_pcie *pcie)
{
	/* Ensure that PERST has been asserted for at least 100 ms */
	msleep(PCIE_T_PVPERL_MS);
	qcom_perst_assert(pcie, false);
	pcie->perst_asserted = false;
}

static void qcom_ep_reset_deassert_fast(struct qcom_pcie *pcie)
{
	/*
	 * During normal deep sleep PERST# has already remained asserted well
	 * past T_PVPERL (100 ms), so 10 ms satisfies T_PERST-CLK without
	 * burning 100 ms per RC. If suspend aborted early, pad the remainder
	 * of T_PVPERL using boottime so endpoints finish reset before LTSSM.
	 */
	if (pcie->perst_asserted) {
		s64 elapsed_ms = ktime_ms_delta(ktime_get_boottime(),
						pcie->perst_assert_time);

		if (elapsed_ms < PCIE_T_PVPERL_MS)
			msleep(PCIE_T_PVPERL_MS -
			       (unsigned int)max_t(s64, elapsed_ms, 0));
		else
			usleep_range(10000, 12000);
	} else {
		usleep_range(10000, 12000);
	}
	qcom_perst_assert(pcie, false);
	pcie->perst_asserted = false;
}

static void qcom_pci_config_ecam(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct qcom_pcie *pcie = to_qcom_pcie(pci);
	u64 addr, addr_end;
	u32 val;

	writel_relaxed(lower_32_bits(pci->dbi_phys_addr), pcie->parf + PARF_ECAM_BASE);
	writel_relaxed(upper_32_bits(pci->dbi_phys_addr), pcie->parf + PARF_ECAM_BASE_HI);

	/*
	 * The only device on the root bus is a single Root Port. If we try to
	 * access any devices other than Device/Function 00.0 on Bus 0, the TLP
	 * will go outside of the controller to the PCI bus. But with CFG Shift
	 * Feature (ECAM) enabled in iATU, there is no guarantee that the
	 * response is going to be all F's. Hence, to make sure that the
	 * requester gets all F's response for accesses other than the Root
	 * Port, configure iATU to block the transactions starting from
	 * function 1 of the root bus to the end of the root bus (i.e., from
	 * dbi_base + 4KB to dbi_base + 1MB).
	 */
	addr = pci->dbi_phys_addr + SZ_4K;
	writel_relaxed(lower_32_bits(addr), pcie->parf + PARF_BLOCK_SLV_AXI_WR_BASE);
	writel_relaxed(upper_32_bits(addr), pcie->parf + PARF_BLOCK_SLV_AXI_WR_BASE_HI);

	writel_relaxed(lower_32_bits(addr), pcie->parf + PARF_BLOCK_SLV_AXI_RD_BASE);
	writel_relaxed(upper_32_bits(addr), pcie->parf + PARF_BLOCK_SLV_AXI_RD_BASE_HI);

	addr_end = pci->dbi_phys_addr + SZ_1M - 1;

	writel_relaxed(lower_32_bits(addr_end), pcie->parf + PARF_BLOCK_SLV_AXI_WR_LIMIT);
	writel_relaxed(upper_32_bits(addr_end), pcie->parf + PARF_BLOCK_SLV_AXI_WR_LIMIT_HI);

	writel_relaxed(lower_32_bits(addr_end), pcie->parf + PARF_BLOCK_SLV_AXI_RD_LIMIT);
	writel_relaxed(upper_32_bits(addr_end), pcie->parf + PARF_BLOCK_SLV_AXI_RD_LIMIT_HI);

	val = readl_relaxed(pcie->parf + PARF_SYS_CTRL);
	val |= PCIE_ECAM_BLOCKER_EN;
	writel_relaxed(val, pcie->parf + PARF_SYS_CTRL);
}

static int qcom_pcie_start_link(struct dw_pcie *pci)
{
	struct qcom_pcie *pcie = to_qcom_pcie(pci);

	qcom_pcie_common_set_equalization(pci);

	if (pcie_link_speed[pci->max_link_speed] == PCIE_SPEED_16_0GT)
		qcom_pcie_common_set_16gt_lane_margining(pci);

	/* Enable Link Training state machine */
	if (pcie->cfg->ops->ltssm_enable)
		pcie->cfg->ops->ltssm_enable(pcie);

	return 0;
}

static void qcom_pcie_clear_aspm_l0s(struct dw_pcie *pci)
{
	struct qcom_pcie *pcie = to_qcom_pcie(pci);
	u16 offset;
	u32 val;

	if (!pcie->cfg->no_l0s)
		return;

	offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);

	dw_pcie_dbi_ro_wr_en(pci);

	val = readl(pci->dbi_base + offset + PCI_EXP_LNKCAP);
	val &= ~PCI_EXP_LNKCAP_ASPM_L0S;
	writel(val, pci->dbi_base + offset + PCI_EXP_LNKCAP);

	dw_pcie_dbi_ro_wr_dis(pci);
}

static void qcom_pcie_clear_hpc(struct dw_pcie *pci)
{
	u16 offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	u32 val;

	dw_pcie_dbi_ro_wr_en(pci);

	val = readl(pci->dbi_base + offset + PCI_EXP_SLTCAP);
	val &= ~PCI_EXP_SLTCAP_HPC;
	writel(val, pci->dbi_base + offset + PCI_EXP_SLTCAP);

	dw_pcie_dbi_ro_wr_dis(pci);
}

static void qcom_pcie_configure_dbi_base(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;

	if (pci->dbi_phys_addr) {
		/*
		 * PARF_DBI_BASE_ADDR register is in CPU domain and require to
		 * be programmed with CPU physical address.
		 */
		writel(lower_32_bits(pci->dbi_phys_addr), pcie->parf +
							PARF_DBI_BASE_ADDR);
		writel(SLV_ADDR_SPACE_SZ, pcie->parf +
						PARF_SLV_ADDR_SPACE_SIZE);
	}
}

static void qcom_pcie_configure_dbi_atu_base(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;

	if (pci->dbi_phys_addr) {
		/*
		 * PARF_DBI_BASE_ADDR_V2 and PARF_ATU_BASE_ADDR registers are
		 * in CPU domain and require to be programmed with CPU
		 * physical addresses.
		 */
		writel(lower_32_bits(pci->dbi_phys_addr), pcie->parf +
							PARF_DBI_BASE_ADDR_V2);
		writel(upper_32_bits(pci->dbi_phys_addr), pcie->parf +
						PARF_DBI_BASE_ADDR_V2_HI);

		if (pci->atu_phys_addr) {
			writel(lower_32_bits(pci->atu_phys_addr), pcie->parf +
							PARF_ATU_BASE_ADDR);
			writel(upper_32_bits(pci->atu_phys_addr), pcie->parf +
							PARF_ATU_BASE_ADDR_HI);
		}

		writel(0x0, pcie->parf + PARF_SLV_ADDR_SPACE_SIZE_V2);
		writel(SLV_ADDR_SPACE_SZ, pcie->parf +
					PARF_SLV_ADDR_SPACE_SIZE_V2_HI);
	}
}

static void qcom_pcie_2_1_0_ltssm_enable(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	u32 val;

	if (!pci->elbi_base) {
		dev_err(pci->dev, "ELBI is not present\n");
		return;
	}
	/* enable link training */
	val = readl(pci->elbi_base + ELBI_SYS_CTRL);
	val |= ELBI_SYS_CTRL_LT_ENABLE;
	writel(val, pci->elbi_base + ELBI_SYS_CTRL);
}

static int qcom_pcie_get_resources_2_1_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_1_0 *res = &pcie->res.v2_1_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	bool is_apq = of_device_is_compatible(dev->of_node, "qcom,pcie-apq8064");
	int ret;

	res->supplies[0].supply = "vdda";
	res->supplies[1].supply = "vdda_phy";
	res->supplies[2].supply = "vdda_refclk";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(res->supplies),
				      res->supplies);
	if (ret)
		return ret;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	res->resets[0].id = "pci";
	res->resets[1].id = "axi";
	res->resets[2].id = "ahb";
	res->resets[3].id = "por";
	res->resets[4].id = "phy";
	res->resets[5].id = "ext";

	/* ext is optional on APQ8016 */
	res->num_resets = is_apq ? 5 : 6;
	ret = devm_reset_control_bulk_get_exclusive(dev, res->num_resets, res->resets);
	if (ret < 0)
		return ret;

	return 0;
}

static void qcom_pcie_deinit_2_1_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_1_0 *res = &pcie->res.v2_1_0;

	clk_bulk_disable_unprepare(res->num_clks, res->clks);
	reset_control_bulk_assert(res->num_resets, res->resets);

	writel(1, pcie->parf + PARF_PHY_CTRL);

	regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);
}

static int qcom_pcie_init_2_1_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_1_0 *res = &pcie->res.v2_1_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	/* reset the PCIe interface as uboot can leave it undefined state */
	ret = reset_control_bulk_assert(res->num_resets, res->resets);
	if (ret < 0) {
		dev_err(dev, "cannot assert resets\n");
		return ret;
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(res->supplies), res->supplies);
	if (ret < 0) {
		dev_err(dev, "cannot enable regulators\n");
		return ret;
	}

	ret = reset_control_bulk_deassert(res->num_resets, res->resets);
	if (ret < 0) {
		dev_err(dev, "cannot deassert resets\n");
		regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);
		return ret;
	}

	return 0;
}

static int qcom_pcie_post_init_2_1_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_1_0 *res = &pcie->res.v2_1_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	struct device_node *node = dev->of_node;
	u32 val;
	int ret;

	/* enable PCIe clocks and resets */
	val = readl(pcie->parf + PARF_PHY_CTRL);
	val &= ~PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);

	ret = clk_bulk_prepare_enable(res->num_clks, res->clks);
	if (ret)
		return ret;

	if (of_device_is_compatible(node, "qcom,pcie-ipq8064") ||
	    of_device_is_compatible(node, "qcom,pcie-ipq8064-v2")) {
		writel(PCS_DEEMPH_TX_DEEMPH_GEN1(24) |
			       PCS_DEEMPH_TX_DEEMPH_GEN2_3_5DB(24) |
			       PCS_DEEMPH_TX_DEEMPH_GEN2_6DB(34),
		       pcie->parf + PARF_PCS_DEEMPH);
		writel(PCS_SWING_TX_SWING_FULL(120) |
			       PCS_SWING_TX_SWING_LOW(120),
		       pcie->parf + PARF_PCS_SWING);
		writel(PHY_RX0_EQ(4), pcie->parf + PARF_CONFIG_BITS);
	}

	if (of_device_is_compatible(node, "qcom,pcie-ipq8064")) {
		/* set TX termination offset */
		val = readl(pcie->parf + PARF_PHY_CTRL);
		val &= ~PHY_CTRL_PHY_TX0_TERM_OFFSET_MASK;
		val |= PHY_CTRL_PHY_TX0_TERM_OFFSET(7);
		writel(val, pcie->parf + PARF_PHY_CTRL);
	}

	/* enable external reference clock */
	val = readl(pcie->parf + PARF_PHY_REFCLK);
	/* USE_PAD is required only for ipq806x */
	if (!of_device_is_compatible(node, "qcom,pcie-apq8064"))
		val &= ~PHY_REFCLK_USE_PAD;
	val |= PHY_REFCLK_SSP_EN;
	writel(val, pcie->parf + PARF_PHY_REFCLK);

	/* wait for clock acquisition */
	usleep_range(1000, 1500);

	/* Set the Max TLP size to 2K, instead of using default of 4K */
	writel(CFG_REMOTE_RD_REQ_BRIDGE_SIZE_2K,
	       pci->dbi_base + AXI_MSTR_RESP_COMP_CTRL0);
	writel(CFG_BRIDGE_SB_INIT,
	       pci->dbi_base + AXI_MSTR_RESP_COMP_CTRL1);

	qcom_pcie_clear_hpc(pcie->pci);

	return 0;
}

static int qcom_pcie_get_resources_1_0_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_1_0_0 *res = &pcie->res.v1_0_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;

	res->vdda = devm_regulator_get(dev, "vdda");
	if (IS_ERR(res->vdda))
		return PTR_ERR(res->vdda);

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	res->core = devm_reset_control_get_exclusive(dev, "core");
	return PTR_ERR_OR_ZERO(res->core);
}

static void qcom_pcie_deinit_1_0_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_1_0_0 *res = &pcie->res.v1_0_0;

	reset_control_assert(res->core);
	clk_bulk_disable_unprepare(res->num_clks, res->clks);
	regulator_disable(res->vdda);
}

static int qcom_pcie_init_1_0_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_1_0_0 *res = &pcie->res.v1_0_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	ret = reset_control_deassert(res->core);
	if (ret) {
		dev_err(dev, "cannot deassert core reset\n");
		return ret;
	}

	ret = clk_bulk_prepare_enable(res->num_clks, res->clks);
	if (ret) {
		dev_err(dev, "cannot prepare/enable clocks\n");
		goto err_assert_reset;
	}

	ret = regulator_enable(res->vdda);
	if (ret) {
		dev_err(dev, "cannot enable vdda regulator\n");
		goto err_disable_clks;
	}

	return 0;

err_disable_clks:
	clk_bulk_disable_unprepare(res->num_clks, res->clks);
err_assert_reset:
	reset_control_assert(res->core);

	return ret;
}

static int qcom_pcie_post_init_1_0_0(struct qcom_pcie *pcie)
{
	qcom_pcie_configure_dbi_base(pcie);

	if (IS_ENABLED(CONFIG_PCI_MSI)) {
		u32 val = readl(pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT);

		val |= EN;
		writel(val, pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT);
	}

	qcom_pcie_clear_hpc(pcie->pci);

	return 0;
}

static void qcom_pcie_2_3_2_ltssm_enable(struct qcom_pcie *pcie)
{
	u32 val;

	/* enable link training */
	val = readl(pcie->parf + PARF_LTSSM);
	val |= LTSSM_EN;
	writel(val, pcie->parf + PARF_LTSSM);
}

static int qcom_pcie_get_resources_2_3_2(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_2 *res = &pcie->res.v2_3_2;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	res->supplies[0].supply = "vdda";
	res->supplies[1].supply = "vddpe-3v3";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(res->supplies),
				      res->supplies);
	if (ret)
		return ret;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	return 0;
}

static void qcom_pcie_deinit_2_3_2(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_2 *res = &pcie->res.v2_3_2;

	clk_bulk_disable_unprepare(res->num_clks, res->clks);
	regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);
}

static int qcom_pcie_init_2_3_2(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_2 *res = &pcie->res.v2_3_2;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(res->supplies), res->supplies);
	if (ret < 0) {
		dev_err(dev, "cannot enable regulators\n");
		return ret;
	}

	ret = clk_bulk_prepare_enable(res->num_clks, res->clks);
	if (ret) {
		dev_err(dev, "cannot prepare/enable clocks\n");
		regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);
		return ret;
	}

	return 0;
}

static int qcom_pcie_post_init_2_3_2(struct qcom_pcie *pcie)
{
	u32 val;

	/* enable PCIe clocks and resets */
	val = readl(pcie->parf + PARF_PHY_CTRL);
	val &= ~PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);

	qcom_pcie_configure_dbi_base(pcie);

	/* MAC PHY_POWERDOWN MUX DISABLE  */
	val = readl(pcie->parf + PARF_SYS_CTRL);
	val &= ~MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN;
	writel(val, pcie->parf + PARF_SYS_CTRL);

	val = readl(pcie->parf + PARF_MHI_CLOCK_RESET_CTRL);
	val |= BYPASS;
	writel(val, pcie->parf + PARF_MHI_CLOCK_RESET_CTRL);

	val = readl(pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT_V2);
	val |= EN;
	writel(val, pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT_V2);

	qcom_pcie_clear_hpc(pcie->pci);

	return 0;
}

static int qcom_pcie_get_resources_2_4_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_4_0 *res = &pcie->res.v2_4_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	bool is_ipq = of_device_is_compatible(dev->of_node, "qcom,pcie-ipq4019");
	int ret;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	res->resets[0].id = "axi_m";
	res->resets[1].id = "axi_s";
	res->resets[2].id = "axi_m_sticky";
	res->resets[3].id = "pipe_sticky";
	res->resets[4].id = "pwr";
	res->resets[5].id = "ahb";
	res->resets[6].id = "pipe";
	res->resets[7].id = "axi_m_vmid";
	res->resets[8].id = "axi_s_xpu";
	res->resets[9].id = "parf";
	res->resets[10].id = "phy";
	res->resets[11].id = "phy_ahb";

	res->num_resets = is_ipq ? 12 : 6;

	ret = devm_reset_control_bulk_get_exclusive(dev, res->num_resets, res->resets);
	if (ret < 0)
		return ret;

	return 0;
}

static void qcom_pcie_deinit_2_4_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_4_0 *res = &pcie->res.v2_4_0;

	reset_control_bulk_assert(res->num_resets, res->resets);
	clk_bulk_disable_unprepare(res->num_clks, res->clks);
}

static int qcom_pcie_init_2_4_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_4_0 *res = &pcie->res.v2_4_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	ret = reset_control_bulk_assert(res->num_resets, res->resets);
	if (ret < 0) {
		dev_err(dev, "cannot assert resets\n");
		return ret;
	}

	usleep_range(10000, 12000);

	ret = reset_control_bulk_deassert(res->num_resets, res->resets);
	if (ret < 0) {
		dev_err(dev, "cannot deassert resets\n");
		return ret;
	}

	usleep_range(10000, 12000);

	ret = clk_bulk_prepare_enable(res->num_clks, res->clks);
	if (ret) {
		reset_control_bulk_assert(res->num_resets, res->resets);
		return ret;
	}

	return 0;
}

static int qcom_pcie_get_resources_2_3_3(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_3 *res = &pcie->res.v2_3_3;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	res->rst[0].id = "axi_m";
	res->rst[1].id = "axi_s";
	res->rst[2].id = "pipe";
	res->rst[3].id = "axi_m_sticky";
	res->rst[4].id = "sticky";
	res->rst[5].id = "ahb";
	res->rst[6].id = "sleep";

	ret = devm_reset_control_bulk_get_exclusive(dev, ARRAY_SIZE(res->rst), res->rst);
	if (ret < 0)
		return ret;

	return 0;
}

static void qcom_pcie_deinit_2_3_3(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_3 *res = &pcie->res.v2_3_3;

	clk_bulk_disable_unprepare(res->num_clks, res->clks);
}

static int qcom_pcie_init_2_3_3(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_3_3 *res = &pcie->res.v2_3_3;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	ret = reset_control_bulk_assert(ARRAY_SIZE(res->rst), res->rst);
	if (ret < 0) {
		dev_err(dev, "cannot assert resets\n");
		return ret;
	}

	usleep_range(2000, 2500);

	ret = reset_control_bulk_deassert(ARRAY_SIZE(res->rst), res->rst);
	if (ret < 0) {
		dev_err(dev, "cannot deassert resets\n");
		return ret;
	}

	/*
	 * Don't have a way to see if the reset has completed.
	 * Wait for some time.
	 */
	usleep_range(2000, 2500);

	ret = clk_bulk_prepare_enable(res->num_clks, res->clks);
	if (ret) {
		dev_err(dev, "cannot prepare/enable clocks\n");
		goto err_assert_resets;
	}

	return 0;

err_assert_resets:
	/*
	 * Not checking for failure, will anyway return
	 * the original failure in 'ret'.
	 */
	reset_control_bulk_assert(ARRAY_SIZE(res->rst), res->rst);

	return ret;
}

static int qcom_pcie_post_init_2_3_3(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	u16 offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	u32 val;

	val = readl(pcie->parf + PARF_PHY_CTRL);
	val &= ~PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);

	qcom_pcie_configure_dbi_atu_base(pcie);

	writel(MST_WAKEUP_EN | SLV_WAKEUP_EN | MSTR_ACLK_CGC_DIS
		| SLV_ACLK_CGC_DIS | CORE_CLK_CGC_DIS |
		AUX_PWR_DET | L23_CLK_RMV_DIS | L1_CLK_RMV_DIS,
		pcie->parf + PARF_SYS_CTRL);
	writel(0, pcie->parf + PARF_Q2A_FLUSH);

	writel(PCI_COMMAND_MASTER, pci->dbi_base + PCI_COMMAND);

	dw_pcie_dbi_ro_wr_en(pci);

	writel(PCIE_CAP_SLOT_VAL, pci->dbi_base + offset + PCI_EXP_SLTCAP);

	val = readl(pci->dbi_base + offset + PCI_EXP_LNKCAP);
	val &= ~PCI_EXP_LNKCAP_ASPMS;
	writel(val, pci->dbi_base + offset + PCI_EXP_LNKCAP);

	writel(PCI_EXP_DEVCTL2_COMP_TMOUT_DIS, pci->dbi_base + offset +
		PCI_EXP_DEVCTL2);

	dw_pcie_dbi_ro_wr_dis(pci);

	return 0;
}

static int qcom_pcie_get_resources_2_7_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	int ret;

	res->rst = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(res->rst))
		return PTR_ERR(res->rst);

	res->supplies[0].supply = "vdda";
	res->supplies[1].supply = "vddpe-3v3";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(res->supplies),
				      res->supplies);
	if (ret)
		return ret;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	return 0;
}

static int qcom_pcie_init_2_7_0(struct qcom_pcie *pcie);
static void qcom_pcie_deinit_2_7_0(struct qcom_pcie *pcie);

static int qcom_pcie_2_7_0_core_clks_enable(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	int i, ret;

	if (!qcom_pcie_is_sm8250(pcie))
		return clk_bulk_prepare_enable(res->num_clks, res->clks);

	/*
	 * On SM8250, keep the controller's "pipe" clock disabled until after
	 * QMP PHY power-on so gcc_pcie_X_pipe_clk_src stays muxed to XO
	 * across BCR reset and PHY initialization (matching 5.15).
	 */
	for (i = 0; i < res->num_clks; i++) {
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe"))
			continue;
		ret = clk_prepare_enable(res->clks[i].clk);
		if (ret) {
			while (--i >= 0) {
				if (res->clks[i].id &&
				    !strcmp(res->clks[i].id, "pipe"))
					continue;
				clk_disable_unprepare(res->clks[i].clk);
			}
			return ret;
		}
	}

	return 0;
}

static int qcom_pcie_sm8250_pipe_clk_enable(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	int i, ret;

	if (!qcom_pcie_is_sm8250(pcie) ||
	    pcie->cfg->ops->init != qcom_pcie_init_2_7_0 ||
	    pcie->pipe_clk_enabled)
		return 0;

	for (i = 0; i < res->num_clks; i++) {
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe")) {
			ret = clk_prepare_enable(res->clks[i].clk);
			if (ret)
				return ret;
			pcie->pipe_clk_enabled = true;
			break;
		}
	}

	return 0;
}

static void qcom_pcie_sm8250_pipe_clk_disable(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	int i;

	if (!qcom_pcie_is_sm8250(pcie) ||
	    pcie->cfg->ops->deinit != qcom_pcie_deinit_2_7_0 ||
	    !pcie->pipe_clk_enabled)
		return;

	for (i = 0; i < res->num_clks; i++) {
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe")) {
			clk_disable_unprepare(res->clks[i].clk);
			pcie->pipe_clk_enabled = false;
			break;
		}
	}
}

static void qcom_pcie_2_7_0_core_clks_disable(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	int i;

	if (!qcom_pcie_is_sm8250(pcie)) {
		clk_bulk_disable_unprepare(res->num_clks, res->clks);
		return;
	}

	qcom_pcie_sm8250_pipe_clk_disable(pcie);
	for (i = res->num_clks - 1; i >= 0; i--) {
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe"))
			continue;
		clk_disable_unprepare(res->clks[i].clk);
	}
}

static int qcom_pcie_init_2_7_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	u32 val;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(res->supplies), res->supplies);
	if (ret < 0) {
		dev_err(dev, "cannot enable regulators\n");
		return ret;
	}

	/* Deassert core BCR before enabling clocks if left asserted by rc_suspend */
	ret = reset_control_deassert(res->rst);
	if (ret) {
		dev_err(dev, "pre-clock reset deassert failed (%d)\n", ret);
		goto err_disable_regulators;
	}

	ret = qcom_pcie_2_7_0_core_clks_enable(pcie);
	if (ret < 0)
		goto err_disable_regulators;

	ret = reset_control_assert(res->rst);
	if (ret) {
		dev_err(dev, "reset assert failed (%d)\n", ret);
		goto err_disable_clocks;
	}

	usleep_range(1000, 1500);

	ret = reset_control_deassert(res->rst);
	if (ret) {
		dev_err(dev, "reset deassert failed (%d)\n", ret);
		goto err_disable_clocks;
	}

	/* Wait for reset to complete, required on SM8450 */
	usleep_range(1000, 1500);

	/* configure PCIe to RC mode */
	writel(DEVICE_TYPE_RC, pcie->parf + PARF_DEVICE_TYPE);

	/* enable PCIe clocks and resets */
	val = readl(pcie->parf + PARF_PHY_CTRL);
	val &= ~PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);

	qcom_pcie_configure_dbi_atu_base(pcie);

	if (qcom_pcie_is_sm8250_rc2_compat(pcie)) {
		writel(PARF_SYS_CTRL_SM8250_515, pcie->parf + PARF_SYS_CTRL);
	} else {
		val = readl(pcie->parf + PARF_SYS_CTRL);
		val &= ~(MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN | AUX_CLK_SYNC_DIS);
		writel(val, pcie->parf + PARF_SYS_CTRL);
	}

	val = readl(pcie->parf + PARF_MHI_CLOCK_RESET_CTRL);
	val |= BYPASS;
	writel(val, pcie->parf + PARF_MHI_CLOCK_RESET_CTRL);

	/* Enable L1 and L1SS */
	val = readl(pcie->parf + PARF_PM_CTRL);
	val &= ~REQ_NOT_ENTR_L1;
	writel(val, pcie->parf + PARF_PM_CTRL);

	pci->l1ss_support = !qcom_pcie_is_sm8250_rc2_compat(pcie);

	val = readl(pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT_V2);
	val |= EN;
	writel(val, pcie->parf + PARF_AXI_MSTR_WR_ADDR_HALT_V2);

	return 0;
err_disable_clocks:
	qcom_pcie_2_7_0_core_clks_disable(pcie);
err_disable_regulators:
	regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);

	return ret;
}

static int qcom_pcie_post_init_2_7_0(struct qcom_pcie *pcie)
{
	const struct qcom_pcie_cfg *pcie_cfg = pcie->cfg;

	if (pcie_cfg->override_no_snoop)
		writel(WR_NO_SNOOP_OVERRIDE_EN | RD_NO_SNOOP_OVERRIDE_EN,
				pcie->parf + PARF_NO_SNOOP_OVERRIDE);

	qcom_pcie_clear_hpc(pcie->pci);

	if (of_device_is_compatible(pcie->pci->dev->of_node, "qcom,pcie-sm8250")) {
		bool compat = qcom_pcie_is_sm8250_rc2_compat(pcie);
		u32 aux_clk = compat ? PCIE_AUX_CLK_FREQ_19P2MHZ_515 :
				       PCIE_AUX_CLK_FREQ_19P2MHZ;

		dw_pcie_dbi_ro_wr_en(pcie->pci);
		dw_pcie_writel_dbi(pcie->pci, PCIE_AUX_CLK_FREQ_REG, aux_clk);
		dw_pcie_dbi_ro_wr_dis(pcie->pci);
		if (pcie->domain == 2)
			dev_dbg(pcie->pci->dev,
				"RC2 init: 515_compat=%d sys_ctrl=0x%x aux_clk=0x%x l1ss=%d\n",
				 compat, readl_relaxed(pcie->parf + PARF_SYS_CTRL),
				 aux_clk, pcie->pci->l1ss_support);
	}

	return 0;
}

static int qcom_pcie_enable_aspm(struct pci_dev *pdev, void *userdata)
{
	/*
	 * Downstream devices need to be in D0 state before enabling PCI PM
	 * substates.
	 */
	pci_set_power_state_locked(pdev, PCI_D0);
	pci_enable_link_state_locked(pdev, PCIE_LINK_STATE_ALL);

	return 0;
}

static void qcom_pcie_host_post_init_2_7_0(struct qcom_pcie *pcie)
{
	struct dw_pcie_rp *pp = &pcie->pci->pp;

	if (qcom_pcie_is_sm8250_rc2_compat(pcie)) {
		dev_dbg(pcie->pci->dev,
			"RC2 host_post_init: skip L1/L1SS enable (515_compat=1)\n");
		return;
	}
	pci_walk_bus(pp->bridge->bus, qcom_pcie_enable_aspm, NULL);
}

static void qcom_pcie_deinit_2_7_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_7_0 *res = &pcie->res.v2_7_0;

	qcom_pcie_2_7_0_core_clks_disable(pcie);

	regulator_bulk_disable(ARRAY_SIZE(res->supplies), res->supplies);
}

static int qcom_pcie_config_sid_1_9_0(struct qcom_pcie *pcie)
{
	void __iomem *bdf_to_sid_base = pcie->parf + PARF_BDF_TO_SID_TABLE_N;
	struct device *dev = pcie->pci->dev;
	struct device_node *iommu_np;
	u8 qcom_pcie_crc8_table[CRC8_TABLE_SIZE];
	const __be32 *map;
	u32 iommu_cells, entry_cells, phandle, smmu_sid_base;
	int i, nr_cells, nr_map, size = 0;
	u32 val;

	map = of_get_property(dev->of_node, "iommu-map", &size);
	if (!map || !size)
		return 0;

	if (size % sizeof(*map)) {
		dev_err(dev, "Malformed iommu-map property\n");
		return -EINVAL;
	}
	nr_cells = size / sizeof(*map);

	/*
	 * Each iommu-map entry is: rid-base (1 cell), phandle (1 cell),
	 * IOMMU specifier (#iommu-cells cells), length (1 cell). Read
	 * #iommu-cells from the IOMMU provider referenced by the first
	 * entry to compute the per-entry stride.
	 */
	phandle = be32_to_cpu(map[1]);
	iommu_np = of_find_node_by_phandle(phandle);
	if (!iommu_np) {
		dev_err(dev, "Failed to find IOMMU node in iommu-map\n");
		return -ENODEV;
	}

	if (of_property_read_u32(iommu_np, "#iommu-cells", &iommu_cells))
		iommu_cells = 1;
	of_node_put(iommu_np);

	entry_cells = 3 + iommu_cells;

	/*
	 * Retain backward compatibility with DTs that describe iommu-map
	 * with 4-cell entries against an IOMMU declaring #iommu-cells = 2,
	 * matching the fallback in drivers/of/base.c::of_check_bad_map().
	 */
	if (iommu_cells == 2 && !(nr_cells % 4)) {
		bool legacy = true;

		for (i = 0; i < nr_cells; i += 4) {
			if (be32_to_cpu(map[i + 1]) != phandle ||
			    be32_to_cpu(map[i + 3]) != 1) {
				legacy = false;
				break;
			}
		}

		if (legacy) {
			dev_warn_once(dev, "iommu-map has 1-cell entries with #iommu-cells=2, using 1-cell\n");
			entry_cells = 4;
		}
	}

	if (nr_cells % entry_cells) {
		dev_err(dev, "Malformed iommu-map property\n");
		return -EINVAL;
	}
	nr_map = nr_cells / entry_cells;

	/* Enable BDF to SID translation by disabling bypass mode (default) */
	val = readl(pcie->parf + PARF_BDF_TO_SID_CFG);
	val &= ~BDF_TO_SID_BYPASS;
	writel(val, pcie->parf + PARF_BDF_TO_SID_CFG);

	crc8_populate_msb(qcom_pcie_crc8_table, QCOM_PCIE_CRC8_POLYNOMIAL);

	/* Registers need to be zero out first */
	memset_io(bdf_to_sid_base, 0, CRC8_TABLE_SIZE * sizeof(u32));

	/* Extract the SMMU SID base from the first entry of iommu-map */
	smmu_sid_base = be32_to_cpu(map[2]);

	/* Look for an available entry to hold the mapping */
	for (i = 0; i < nr_map; i++) {
		u32 bdf = be32_to_cpu(map[i * entry_cells]);
		u32 sid = be32_to_cpu(map[i * entry_cells + 2]);
		__be16 bdf_be = cpu_to_be16(bdf);
		u8 hash;

		hash = crc8(qcom_pcie_crc8_table, (u8 *)&bdf_be, sizeof(bdf_be), 0);

		val = readl(bdf_to_sid_base + hash * sizeof(u32));

		/* If the register is already populated, look for next available entry */
		while (val) {
			u8 current_hash = hash++;
			u8 next_mask = 0xff;

			/* If NEXT field is NULL then update it with next hash */
			if (!(val & next_mask)) {
				val |= (u32)hash;
				writel(val, bdf_to_sid_base + current_hash * sizeof(u32));
			}

			val = readl(bdf_to_sid_base + hash * sizeof(u32));
		}

		/* BDF [31:16] | SID [15:8] | NEXT [7:0] */
		val = bdf << 16 | (sid - smmu_sid_base) << 8 | 0;
		writel(val, bdf_to_sid_base + hash * sizeof(u32));
	}

	return 0;
}

static int qcom_pcie_get_resources_2_9_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_9_0 *res = &pcie->res.v2_9_0;
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;

	res->num_clks = devm_clk_bulk_get_all(dev, &res->clks);
	if (res->num_clks < 0) {
		dev_err(dev, "Failed to get clocks\n");
		return res->num_clks;
	}

	res->rst = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(res->rst))
		return PTR_ERR(res->rst);

	return 0;
}

static void qcom_pcie_deinit_2_9_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_9_0 *res = &pcie->res.v2_9_0;

	clk_bulk_disable_unprepare(res->num_clks, res->clks);
}

static int qcom_pcie_init_2_9_0(struct qcom_pcie *pcie)
{
	struct qcom_pcie_resources_2_9_0 *res = &pcie->res.v2_9_0;
	struct device *dev = pcie->pci->dev;
	int ret;

	ret = reset_control_assert(res->rst);
	if (ret) {
		dev_err(dev, "reset assert failed (%d)\n", ret);
		return ret;
	}

	/*
	 * Delay periods before and after reset deassert are working values
	 * from downstream Codeaurora kernel
	 */
	usleep_range(2000, 2500);

	ret = reset_control_deassert(res->rst);
	if (ret) {
		dev_err(dev, "reset deassert failed (%d)\n", ret);
		return ret;
	}

	usleep_range(2000, 2500);

	return clk_bulk_prepare_enable(res->num_clks, res->clks);
}

static int qcom_pcie_post_init_2_9_0(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	u16 offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	u32 val;
	int i;

	val = readl(pcie->parf + PARF_PHY_CTRL);
	val &= ~PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);

	qcom_pcie_configure_dbi_atu_base(pcie);

	writel(DEVICE_TYPE_RC, pcie->parf + PARF_DEVICE_TYPE);
	writel(BYPASS | MSTR_AXI_CLK_EN | AHB_CLK_EN,
		pcie->parf + PARF_MHI_CLOCK_RESET_CTRL);
	writel(GEN3_RELATED_OFF_RXEQ_RGRDLESS_RXTS |
		GEN3_RELATED_OFF_GEN3_ZRXDC_NONCOMPL,
		pci->dbi_base + GEN3_RELATED_OFF);

	writel(MST_WAKEUP_EN | SLV_WAKEUP_EN | MSTR_ACLK_CGC_DIS |
		SLV_ACLK_CGC_DIS | CORE_CLK_CGC_DIS |
		AUX_PWR_DET | L23_CLK_RMV_DIS | L1_CLK_RMV_DIS,
		pcie->parf + PARF_SYS_CTRL);

	writel(0, pcie->parf + PARF_Q2A_FLUSH);

	dw_pcie_dbi_ro_wr_en(pci);

	writel(PCIE_CAP_SLOT_VAL, pci->dbi_base + offset + PCI_EXP_SLTCAP);

	val = readl(pci->dbi_base + offset + PCI_EXP_LNKCAP);
	val &= ~PCI_EXP_LNKCAP_ASPMS;
	writel(val, pci->dbi_base + offset + PCI_EXP_LNKCAP);

	writel(PCI_EXP_DEVCTL2_COMP_TMOUT_DIS, pci->dbi_base + offset +
			PCI_EXP_DEVCTL2);

	dw_pcie_dbi_ro_wr_dis(pci);

	for (i = 0; i < 256; i++)
		writel(0, pcie->parf + PARF_BDF_TO_SID_TABLE_N + (4 * i));

	return 0;
}

static bool qcom_pcie_link_up_raw(struct dw_pcie *pci)
{
	u16 offset;
	u16 val;

	offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	val = readw(pci->dbi_base + offset + PCI_EXP_LNKSTA);

	return val & PCI_EXP_LNKSTA_DLLLA;
}

static bool qcom_pcie_link_up(struct dw_pcie *pci)
{
	if (READ_ONCE(pci->cfg_access_disabled))
		return false;

	return qcom_pcie_link_up_raw(pci);
}

static void qcom_pcie_phy_power_off(struct qcom_pcie *pcie)
{
	struct qcom_pcie_port *port;

	list_for_each_entry(port, &pcie->ports, list)
		phy_power_off(port->phy);
}

static int qcom_pcie_phy_power_on(struct qcom_pcie *pcie)
{
	struct qcom_pcie_port *port;
	int ret;

	list_for_each_entry(port, &pcie->ports, list) {
		ret = phy_set_mode_ext(port->phy, PHY_MODE_PCIE, PHY_MODE_PCIE_RC);
		if (ret)
			return ret;

		ret = phy_power_on(port->phy);
		if (ret) {
			qcom_pcie_phy_power_off(pcie);
			return ret;
		}
	}

	return 0;
}

static int qcom_pcie_host_init_common(struct dw_pcie_rp *pp, bool fast_perst,
				      bool defer_perst)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct qcom_pcie *pcie = to_qcom_pcie(pci);
	u16 offset;
	int ret;

	qcom_ep_reset_assert(pcie);

	ret = pcie->cfg->ops->init(pcie);
	if (ret)
		return ret;

	if (pp->ecam_enabled) {
		/*
		 * Override ELBI when ECAM is enabled, as when ECAM is enabled,
		 * ELBI moves under the 'config' space.
		 */
		offset = FIELD_GET(SLV_DBI_ELBI_ADDR_BASE, readl(pcie->parf + PARF_SLV_DBI_ELBI));
		pci->elbi_base = pci->dbi_base + offset;

		qcom_pci_config_ecam(pp);
	}

	ret = qcom_pcie_phy_power_on(pcie);
	if (ret)
		goto err_deinit;

	ret = qcom_pcie_sm8250_pipe_clk_enable(pcie);
	if (ret)
		goto err_disable_phy;

	if (pcie->cfg->ops->post_init) {
		ret = pcie->cfg->ops->post_init(pcie);
		if (ret)
			goto err_disable_phy;
	}

	qcom_pcie_clear_aspm_l0s(pcie->pci);

	if (!defer_perst) {
		if (fast_perst)
			qcom_ep_reset_deassert_fast(pcie);
		else
			qcom_ep_reset_deassert(pcie);
	}

	if (pcie->cfg->ops->config_sid) {
		ret = pcie->cfg->ops->config_sid(pcie);
		if (ret)
			goto err_assert_reset;
	}

	return 0;

err_assert_reset:
	qcom_ep_reset_assert(pcie);
err_disable_phy:
	qcom_pcie_sm8250_pipe_clk_disable(pcie);
	qcom_pcie_phy_power_off(pcie);
err_deinit:
	pcie->cfg->ops->deinit(pcie);

	return ret;
}

static int qcom_pcie_host_init(struct dw_pcie_rp *pp)
{
	return qcom_pcie_host_init_common(pp, false, false);
}

static void qcom_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct qcom_pcie *pcie = to_qcom_pcie(pci);

	qcom_ep_reset_assert(pcie);
	qcom_pcie_sm8250_pipe_clk_disable(pcie);
	qcom_pcie_phy_power_off(pcie);
	pcie->cfg->ops->deinit(pcie);
}

static void qcom_pcie_host_post_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct qcom_pcie *pcie = to_qcom_pcie(pci);

	if (pcie->cfg->ops->host_post_init)
		pcie->cfg->ops->host_post_init(pcie);
}

static const struct dw_pcie_host_ops qcom_pcie_dw_ops = {
	.init		= qcom_pcie_host_init,
	.deinit		= qcom_pcie_host_deinit,
	.post_init	= qcom_pcie_host_post_init,
};

/* Qcom IP rev.: 2.1.0	Synopsys IP rev.: 4.01a */
static const struct qcom_pcie_ops ops_2_1_0 = {
	.get_resources = qcom_pcie_get_resources_2_1_0,
	.init = qcom_pcie_init_2_1_0,
	.post_init = qcom_pcie_post_init_2_1_0,
	.deinit = qcom_pcie_deinit_2_1_0,
	.ltssm_enable = qcom_pcie_2_1_0_ltssm_enable,
};

/* Qcom IP rev.: 1.0.0	Synopsys IP rev.: 4.11a */
static const struct qcom_pcie_ops ops_1_0_0 = {
	.get_resources = qcom_pcie_get_resources_1_0_0,
	.init = qcom_pcie_init_1_0_0,
	.post_init = qcom_pcie_post_init_1_0_0,
	.deinit = qcom_pcie_deinit_1_0_0,
	.ltssm_enable = qcom_pcie_2_1_0_ltssm_enable,
};

/* Qcom IP rev.: 2.3.2	Synopsys IP rev.: 4.21a */
static const struct qcom_pcie_ops ops_2_3_2 = {
	.get_resources = qcom_pcie_get_resources_2_3_2,
	.init = qcom_pcie_init_2_3_2,
	.post_init = qcom_pcie_post_init_2_3_2,
	.deinit = qcom_pcie_deinit_2_3_2,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

/* Qcom IP rev.: 2.4.0	Synopsys IP rev.: 4.20a */
static const struct qcom_pcie_ops ops_2_4_0 = {
	.get_resources = qcom_pcie_get_resources_2_4_0,
	.init = qcom_pcie_init_2_4_0,
	.post_init = qcom_pcie_post_init_2_3_2,
	.deinit = qcom_pcie_deinit_2_4_0,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

/* Qcom IP rev.: 2.3.3	Synopsys IP rev.: 4.30a */
static const struct qcom_pcie_ops ops_2_3_3 = {
	.get_resources = qcom_pcie_get_resources_2_3_3,
	.init = qcom_pcie_init_2_3_3,
	.post_init = qcom_pcie_post_init_2_3_3,
	.deinit = qcom_pcie_deinit_2_3_3,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

/* Qcom IP rev.: 2.7.0	Synopsys IP rev.: 4.30a */
static const struct qcom_pcie_ops ops_2_7_0 = {
	.get_resources = qcom_pcie_get_resources_2_7_0,
	.init = qcom_pcie_init_2_7_0,
	.post_init = qcom_pcie_post_init_2_7_0,
	.deinit = qcom_pcie_deinit_2_7_0,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

/* Qcom IP rev.: 1.9.0 */
static const struct qcom_pcie_ops ops_1_9_0 = {
	.get_resources = qcom_pcie_get_resources_2_7_0,
	.init = qcom_pcie_init_2_7_0,
	.post_init = qcom_pcie_post_init_2_7_0,
	.host_post_init = qcom_pcie_host_post_init_2_7_0,
	.deinit = qcom_pcie_deinit_2_7_0,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
	.config_sid = qcom_pcie_config_sid_1_9_0,
};

/* Qcom IP rev.: 1.21.0  Synopsys IP rev.: 5.60a */
static const struct qcom_pcie_ops ops_1_21_0 = {
	.get_resources = qcom_pcie_get_resources_2_7_0,
	.init = qcom_pcie_init_2_7_0,
	.post_init = qcom_pcie_post_init_2_7_0,
	.host_post_init = qcom_pcie_host_post_init_2_7_0,
	.deinit = qcom_pcie_deinit_2_7_0,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

/* Qcom IP rev.: 2.9.0  Synopsys IP rev.: 5.00a */
static const struct qcom_pcie_ops ops_2_9_0 = {
	.get_resources = qcom_pcie_get_resources_2_9_0,
	.init = qcom_pcie_init_2_9_0,
	.post_init = qcom_pcie_post_init_2_9_0,
	.deinit = qcom_pcie_deinit_2_9_0,
	.ltssm_enable = qcom_pcie_2_3_2_ltssm_enable,
};

static const struct qcom_pcie_cfg cfg_1_0_0 = {
	.ops = &ops_1_0_0,
};

static const struct qcom_pcie_cfg cfg_1_9_0 = {
	.ops = &ops_1_9_0,
};

static const struct qcom_pcie_cfg cfg_sm8250 = {
	.ops = &ops_1_9_0,
	.no_l0s = true,
};

static const struct qcom_pcie_cfg cfg_1_34_0 = {
	.ops = &ops_1_9_0,
	.override_no_snoop = true,
	.no_l0s = true,
};

static const struct qcom_pcie_cfg cfg_2_1_0 = {
	.ops = &ops_2_1_0,
};

static const struct qcom_pcie_cfg cfg_2_3_2 = {
	.ops = &ops_2_3_2,
	.no_l0s = true,
};

static const struct qcom_pcie_cfg cfg_2_3_3 = {
	.ops = &ops_2_3_3,
};

static const struct qcom_pcie_cfg cfg_2_4_0 = {
	.ops = &ops_2_4_0,
};

static const struct qcom_pcie_cfg cfg_2_7_0 = {
	.ops = &ops_2_7_0,
};

static const struct qcom_pcie_cfg cfg_2_9_0 = {
	.ops = &ops_2_9_0,
};

static const struct qcom_pcie_cfg cfg_sc8280xp = {
	.ops = &ops_1_21_0,
	.no_l0s = true,
};

static const struct qcom_pcie_cfg cfg_fw_managed = {
	.firmware_managed = true,
};

static const struct dw_pcie_ops dw_pcie_ops = {
	.link_up = qcom_pcie_link_up,
	.start_link = qcom_pcie_start_link,
};

static int qcom_pcie_icc_init(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	int ret;

	pcie->icc_mem = devm_of_icc_get(pci->dev, "pcie-mem");
	if (IS_ERR(pcie->icc_mem))
		return PTR_ERR(pcie->icc_mem);

	pcie->icc_cpu = devm_of_icc_get(pci->dev, "cpu-pcie");
	if (IS_ERR(pcie->icc_cpu))
		return PTR_ERR(pcie->icc_cpu);
	/*
	 * Some Qualcomm platforms require interconnect bandwidth constraints
	 * to be set before enabling interconnect clocks.
	 *
	 * Set an initial peak bandwidth corresponding to single-lane Gen 1
	 * for the pcie-mem path.
	 */
	ret = icc_set_bw(pcie->icc_mem, 0, QCOM_PCIE_LINK_SPEED_TO_BW(1));
	if (ret) {
		dev_err(pci->dev, "Failed to set bandwidth for PCIe-MEM interconnect path: %d\n",
			ret);
		return ret;
	}

	/*
	 * Since the CPU-PCIe path is only used for activities like register
	 * access of the host controller and endpoint Config/BAR space access,
	 * HW team has recommended to use a minimal bandwidth of 1KBps just to
	 * keep the path active.
	 */
	ret = icc_set_bw(pcie->icc_cpu, 0, kBps_to_icc(1));
	if (ret) {
		dev_err(pci->dev, "Failed to set bandwidth for CPU-PCIe interconnect path: %d\n",
			ret);
		icc_set_bw(pcie->icc_mem, 0, 0);
		return ret;
	}

	return 0;
}

static void qcom_pcie_icc_opp_update(struct qcom_pcie *pcie)
{
	u32 offset, status, width, speed;
	struct dw_pcie *pci = pcie->pci;
	unsigned long freq_kbps;
	struct dev_pm_opp *opp;
	int ret, freq_mbps;

	offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	status = readw(pci->dbi_base + offset + PCI_EXP_LNKSTA);

	/* Only update constraints if link is up. */
	if (!(status & PCI_EXP_LNKSTA_DLLLA))
		return;

	speed = FIELD_GET(PCI_EXP_LNKSTA_CLS, status);
	width = FIELD_GET(PCI_EXP_LNKSTA_NLW, status);

	if (pcie->icc_mem) {
		ret = icc_set_bw(pcie->icc_mem, 0,
				 width * QCOM_PCIE_LINK_SPEED_TO_BW(speed));
		if (ret) {
			dev_err(pci->dev, "Failed to set bandwidth for PCIe-MEM interconnect path: %d\n",
				ret);
		}
	} else if (pcie->use_pm_opp) {
		freq_mbps = pcie_dev_speed_mbps(pcie_link_speed[speed]);
		if (freq_mbps < 0)
			return;

		freq_kbps = freq_mbps * KILO;
		opp = dev_pm_opp_find_freq_exact(pci->dev, freq_kbps * width,
						 true);
		if (!IS_ERR(opp)) {
			ret = dev_pm_opp_set_opp(pci->dev, opp);
			if (ret)
				dev_err(pci->dev, "Failed to set OPP for freq (%lu): %d\n",
					freq_kbps * width, ret);
			dev_pm_opp_put(opp);
		}
	}
}

static int qcom_pcie_link_transition_count(struct seq_file *s, void *data)
{
	struct qcom_pcie *pcie = (struct qcom_pcie *)dev_get_drvdata(s->private);

	mutex_lock(&pcie->rc_lock);
	if (pcie->wake_irq > 0)
		seq_printf(s, "WAKE# IRQ %d count: %ld (disabled=%d wake=%d)\n",
			   pcie->wake_irq, atomic_long_read(&pcie->wake_irq_cnt),
			   pcie->wake_irq_disabled, pcie->wake_irq_wake_enabled);
	seq_printf(s, "DRV: suspended=%d count=%lu\n",
		   pcie->drv_suspended, pcie->drv_suspend_cnt);
	if (pcie->rc_suspended || pcie->suspended || !pcie->mhi) {
		seq_puts(s, "RC suspended (counters unavailable)\n");
		mutex_unlock(&pcie->rc_lock);
		return 0;
	}
	seq_printf(s, "PARF: sys_ctrl=0x%08x pm_ctrl=0x%08x clkreq_ovr=0x%08x\n",
		   readl_relaxed(pcie->parf + PARF_SYS_CTRL),
		   readl_relaxed(pcie->parf + PARF_PM_CTRL),
		   readl_relaxed(pcie->parf + PARF_CLKREQ_OVERRIDE));

	seq_printf(s, "L0s transition count: %u\n",
		   readl_relaxed(pcie->mhi + PARF_DEBUG_CNT_PM_LINKST_IN_L0S));

	seq_printf(s, "L1 transition count: %u\n",
		   readl_relaxed(pcie->mhi + PARF_DEBUG_CNT_PM_LINKST_IN_L1));

	seq_printf(s, "L1.1 transition count: %u\n",
		   readl_relaxed(pcie->mhi + PARF_DEBUG_CNT_AUX_CLK_IN_L1SUB_L1));

	seq_printf(s, "L1.2 transition count: %u\n",
		   readl_relaxed(pcie->mhi + PARF_DEBUG_CNT_AUX_CLK_IN_L1SUB_L2));

	seq_printf(s, "L2 transition count: %u\n",
		   readl_relaxed(pcie->mhi + PARF_DEBUG_CNT_PM_LINKST_IN_L2));

	if (pcie->pci && pcie->pci->dbi_base) {
		struct dw_pcie *pci = pcie->pci;
		struct dw_pcie_rp *pp = &pci->pp;

		if (pp->has_msi_ctrl) {
			seq_printf(s, "MSI0 en=0x%08x mask=0x%08x status=0x%08x sw_mask=0x%08x addr=0x%08x_%08x\n",
				   dw_pcie_readl_dbi(pci, PCIE_MSI_INTR0_ENABLE),
				   dw_pcie_readl_dbi(pci, PCIE_MSI_INTR0_MASK),
				   dw_pcie_readl_dbi(pci, PCIE_MSI_INTR0_STATUS),
				   pp->irq_mask[0],
				   dw_pcie_readl_dbi(pci, PCIE_MSI_ADDR_HI),
				   dw_pcie_readl_dbi(pci, PCIE_MSI_ADDR_LO));
		} else {
			seq_puts(s, "MSI: external (msi-parent / GICv3 MBI)\n");
		}
	}
	mutex_unlock(&pcie->rc_lock);

	return 0;
}

static void qcom_pcie_init_debugfs(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	struct device *dev = pci->dev;
	char *name;

	name = devm_kasprintf(dev, GFP_KERNEL, "%pOFP", dev->of_node);
	if (!name)
		return;

	pcie->debugfs = debugfs_create_dir(name, NULL);
	debugfs_create_devm_seqfile(dev, "link_transition_count", pcie->debugfs,
				    qcom_pcie_link_transition_count);
}

static void qcom_pci_free_msi(void *ptr)
{
	struct dw_pcie_rp *pp = (struct dw_pcie_rp *)ptr;

	if (pp && pp->has_msi_ctrl)
		dw_pcie_free_msi(pp);
}

static int qcom_pcie_ecam_host_init(struct pci_config_window *cfg)
{
	struct device *dev = cfg->parent;
	struct dw_pcie_rp *pp;
	struct dw_pcie *pci;
	int ret;

	pci = devm_kzalloc(dev, sizeof(*pci), GFP_KERNEL);
	if (!pci)
		return -ENOMEM;

	pci->dev = dev;
	pp = &pci->pp;
	pci->dbi_base = cfg->win;
	pp->num_vectors = MSI_DEF_NUM_VECTORS;

	/*
	 * dw_pcie_msi_host_init() is called directly here, bypassing
	 * dw_pcie_host_init() where pp->lock is normally initialized.
	 */
	raw_spin_lock_init(&pp->lock);

	ret = dw_pcie_msi_host_init(pp);
	if (ret)
		return ret;

	pp->has_msi_ctrl = true;
	dw_pcie_msi_init(pp);

	return devm_add_action_or_reset(dev, qcom_pci_free_msi, pp);
}

static const struct pci_ecam_ops pci_qcom_ecam_ops = {
	.init		= qcom_pcie_ecam_host_init,
	.pci_ops	= {
		.map_bus	= pci_ecam_map_bus,
		.read		= pci_generic_config_read,
		.write		= pci_generic_config_write,
	}
};

static int qcom_pcie_parse_port(struct qcom_pcie *pcie, struct device_node *node)
{
	struct device *dev = pcie->pci->dev;
	struct qcom_pcie_port *port;
	struct gpio_desc *reset;
	struct phy *phy;
	int ret;

	reset = devm_fwnode_gpiod_get(dev, of_fwnode_handle(node),
				      "reset", GPIOD_OUT_HIGH, "PERST#");
	if (IS_ERR(reset))
		return PTR_ERR(reset);

	phy = devm_of_phy_get(dev, node, NULL);
	if (IS_ERR(phy))
		return PTR_ERR(phy);

	port = devm_kzalloc(dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	ret = phy_init(phy);
	if (ret)
		return ret;

	port->reset = reset;
	port->phy = phy;
	INIT_LIST_HEAD(&port->list);
	list_add_tail(&port->list, &pcie->ports);

	return 0;
}

static int qcom_pcie_parse_ports(struct qcom_pcie *pcie)
{
	struct device *dev = pcie->pci->dev;
	struct qcom_pcie_port *port, *tmp;
	int ret = -ENOENT;

	for_each_available_child_of_node_scoped(dev->of_node, of_port) {
		if (!of_node_is_type(of_port, "pci"))
			continue;
		ret = qcom_pcie_parse_port(pcie, of_port);
		if (ret)
			goto err_port_del;
	}

	return ret;

err_port_del:
	list_for_each_entry_safe(port, tmp, &pcie->ports, list) {
		phy_exit(port->phy);
		list_del(&port->list);
	}

	return ret;
}

static int qcom_pcie_parse_legacy_binding(struct qcom_pcie *pcie)
{
	struct device *dev = pcie->pci->dev;
	struct qcom_pcie_port *port;
	struct gpio_desc *reset;
	struct phy *phy;
	int ret;

	phy = devm_phy_optional_get(dev, "pciephy");
	if (IS_ERR(phy))
		return PTR_ERR(phy);

	reset = devm_gpiod_get_optional(dev, "perst", GPIOD_OUT_HIGH);
	if (IS_ERR(reset))
		return PTR_ERR(reset);

	ret = phy_init(phy);
	if (ret)
		return ret;

	port = devm_kzalloc(dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	port->reset = reset;
	port->phy = phy;
	INIT_LIST_HEAD(&port->list);
	list_add_tail(&port->list, &pcie->ports);

	return 0;
}

static irqreturn_t qcom_pcie_wake_irq(int irq, void *data)
{
	struct qcom_pcie *pcie = data;
	struct device *dev = pcie->pci->dev;
	long cnt;

	cnt = atomic_long_inc_return(&pcie->wake_irq_cnt);
	pm_wakeup_event(dev, 200);
	dev_info_ratelimited(dev, "PCIe WAKE# IRQ %d fired (cnt=%ld rc_suspended=%d)\n",
			     irq, cnt, READ_ONCE(pcie->rc_suspended));

	return IRQ_HANDLED;
}

static void qcom_pcie_wake_irq_set(struct qcom_pcie *pcie, bool enable)
{
	lockdep_assert_held(&pcie->rc_lock);

	if (pcie->wake_irq <= 0)
		return;

	if (enable) {
		if (pcie->wake_irq_disabled) {
			enable_irq(pcie->wake_irq);
			pcie->wake_irq_disabled = false;
		}
		if (!pcie->wake_irq_wake_enabled) {
			if (!enable_irq_wake(pcie->wake_irq))
				pcie->wake_irq_wake_enabled = true;
		}
	} else {
		if (pcie->wake_irq_wake_enabled) {
			disable_irq_wake(pcie->wake_irq);
			pcie->wake_irq_wake_enabled = false;
		}
		if (!pcie->wake_irq_disabled) {
			disable_irq(pcie->wake_irq);
			pcie->wake_irq_disabled = true;
		}
	}
}

static int qcom_pcie_setup_wake_irq(struct qcom_pcie *pcie)
{
	struct device *dev = pcie->pci->dev;
	struct gpio_desc *wake;
	const char *name;
	int irq, ret;

	wake = devm_gpiod_get_optional(dev, "wake", GPIOD_IN);
	if (IS_ERR(wake))
		return dev_err_probe(dev, PTR_ERR(wake), "failed to get wake-gpios\n");
	if (!wake)
		return 0;

	irq = gpiod_to_irq(wake);
	if (irq < 0) {
		dev_warn(dev, "failed to map wake-gpios to IRQ: %d\n", irq);
		return 0;
	}

	name = devm_kasprintf(dev, GFP_KERNEL, "%s-wake", dev_name(dev));
	device_init_wakeup(dev, true);

	ret = devm_request_irq(dev, irq, qcom_pcie_wake_irq,
			       IRQF_TRIGGER_FALLING,
			       name ? name : "qcom-pcie-wake", pcie);
	if (ret) {
		dev_warn(dev, "failed to request PCIe WAKE# IRQ %d: %d\n", irq, ret);
		device_init_wakeup(dev, false);
		return 0;
	}

	pcie->wake_gpio = wake;
	pcie->wake_irq = irq;
	ret = enable_irq_wake(irq);
	if (!ret)
		pcie->wake_irq_wake_enabled = true;
	else
		dev_warn(dev, "failed to enable wake on PCIe WAKE# IRQ %d: %d\n",
			 irq, ret);

	dev_info(dev, "registered PCIe WAKE# IRQ %d (raw_val=%d wake=%d)\n",
		 irq, gpiod_get_raw_value_cansleep(wake),
		 pcie->wake_irq_wake_enabled);
	return 0;
}

static int qcom_pcie_genpd_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct qcom_pcie *pcie = container_of(nb, struct qcom_pcie, genpd_nb);

	if (action != GENPD_NOTIFY_PRE_OFF)
		return NOTIFY_OK;

	/*
	 * Reject GDSC power-off unless the controller has actually been
	 * deinited (clocks/PHY gated). Collapsing GDSC while the link stays
	 * up resets the core and causes an SError on DBI reads during resume.
	 */
	if (READ_ONCE(pcie->suspended) || READ_ONCE(pcie->rc_suspended))
		return NOTIFY_OK;

	return notifier_from_errno(-EBUSY);
}

static int qcom_pcie_probe(struct platform_device *pdev)
{
	const struct qcom_pcie_cfg *pcie_cfg;
	unsigned long max_freq = ULONG_MAX;
	struct qcom_pcie_port *port, *tmp;
	struct device *dev = &pdev->dev;
	struct dev_pm_opp *opp;
	struct qcom_pcie *pcie;
	struct dw_pcie_rp *pp;
	struct resource *res;
	struct dw_pcie *pci;
	int ret;

	pcie_cfg = of_device_get_match_data(dev);
	if (!pcie_cfg) {
		dev_err(dev, "No platform data\n");
		return -ENODATA;
	}

	if (!pcie_cfg->firmware_managed && !pcie_cfg->ops) {
		dev_err(dev, "No platform ops\n");
		return -ENODATA;
	}

	pm_suspend_ignore_children(dev, true);
	pm_runtime_enable(dev);
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto err_pm_runtime_put;

	if (pcie_cfg->firmware_managed) {
		struct pci_host_bridge *bridge;
		struct pci_config_window *cfg;

		bridge = devm_pci_alloc_host_bridge(dev, 0);
		if (!bridge) {
			ret = -ENOMEM;
			goto err_pm_runtime_put;
		}

		/* Parse and map our ECAM configuration space area */
		cfg = pci_host_common_ecam_create(dev, bridge,
				&pci_qcom_ecam_ops);
		if (IS_ERR(cfg)) {
			ret = PTR_ERR(cfg);
			goto err_pm_runtime_put;
		}

		bridge->sysdata = cfg;
		bridge->ops = (struct pci_ops *)&pci_qcom_ecam_ops.pci_ops;
		bridge->msi_domain = true;

		ret = pci_host_probe(bridge);
		if (ret)
			goto err_pm_runtime_put;

		return 0;
	}

	pcie = devm_kzalloc(dev, sizeof(*pcie), GFP_KERNEL);
	if (!pcie) {
		ret = -ENOMEM;
		goto err_pm_runtime_put;
	}

	pci = devm_kzalloc(dev, sizeof(*pci), GFP_KERNEL);
	if (!pci) {
		ret = -ENOMEM;
		goto err_pm_runtime_put;
	}

	INIT_LIST_HEAD(&pcie->ports);
	mutex_init(&pcie->rc_lock);

	pci->dev = dev;
	pci->ops = &dw_pcie_ops;
	pp = &pci->pp;

	pcie->pci = pci;

	pcie->cfg = pcie_cfg;
	pcie->domain = of_get_pci_domain_nr(dev->of_node);

	pcie->parf = devm_platform_ioremap_resource_byname(pdev, "parf");
	if (IS_ERR(pcie->parf)) {
		ret = PTR_ERR(pcie->parf);
		goto err_pm_runtime_put;
	}

	/* MHI region is optional */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "mhi");
	if (res) {
		pcie->mhi = devm_ioremap_resource(dev, res);
		if (IS_ERR(pcie->mhi)) {
			ret = PTR_ERR(pcie->mhi);
			goto err_pm_runtime_put;
		}
	}

	/* OPP table is optional */
	ret = devm_pm_opp_of_add_table(dev);
	if (ret && ret != -ENODEV) {
		dev_err_probe(dev, ret, "Failed to add OPP table\n");
		goto err_pm_runtime_put;
	}

	/*
	 * Before the PCIe link is initialized, vote for highest OPP in the OPP
	 * table, so that we are voting for maximum voltage corner for the
	 * link to come up in maximum supported speed. At the end of the
	 * probe(), OPP will be updated using qcom_pcie_icc_opp_update().
	 */
	if (!ret) {
		opp = dev_pm_opp_find_freq_floor(dev, &max_freq);
		if (IS_ERR(opp)) {
			ret = PTR_ERR(opp);
			dev_err_probe(pci->dev, ret,
				      "Unable to find max freq OPP\n");
			goto err_pm_runtime_put;
		} else {
			ret = dev_pm_opp_set_opp(dev, opp);
		}

		dev_pm_opp_put(opp);
		if (ret) {
			dev_err_probe(pci->dev, ret,
				      "Failed to set OPP for freq %lu\n",
				      max_freq);
			goto err_pm_runtime_put;
		}

		pcie->use_pm_opp = true;
	} else {
		/* Skip ICC init if OPP is supported as it is handled by OPP */
		ret = qcom_pcie_icc_init(pcie);
		if (ret)
			goto err_pm_runtime_put;
	}

	ret = pcie->cfg->ops->get_resources(pcie);
	if (ret)
		goto err_pm_runtime_put;

	pp->ops = &qcom_pcie_dw_ops;

	ret = qcom_pcie_parse_ports(pcie);
	if (ret) {
		if (ret != -ENOENT) {
			dev_err_probe(pci->dev, ret,
				      "Failed to parse Root Port: %d\n", ret);
			goto err_pm_runtime_put;
		}

		/*
		 * In the case of properties not populated in Root Port node,
		 * fallback to the legacy method of parsing the Host Bridge
		 * node. This is to maintain DT backwards compatibility.
		 */
		ret = qcom_pcie_parse_legacy_binding(pcie);
		if (ret)
			goto err_pm_runtime_put;
	}

	if (pcie->domain == 2 &&
	    of_device_is_compatible(dev->of_node, "qcom,pcie-sm8250")) {
		struct device_node *phy_np = of_parse_phandle(dev->of_node, "phys", 0);

		if (phy_np) {
			struct clk *refgen = of_clk_get_by_name(phy_np, "refgen");

			of_node_put(phy_np);
			if (!IS_ERR(refgen)) {
				pcie->phy_refgen_clk = refgen;
				devm_add_action_or_reset(dev, qcom_pcie_put_clk, refgen);
			}
		}
	}

	platform_set_drvdata(pdev, pcie);

	ret = dw_pcie_host_init(pp);
	if (ret) {
		dev_err(dev, "cannot initialize host\n");
		goto err_phy_exit;
	}

	qcom_pcie_icc_opp_update(pcie);

	ret = qcom_pcie_setup_wake_irq(pcie);
	if (ret)
		dev_warn(dev, "PCIe WAKE# IRQ setup skipped: %d\n", ret);

	if (pcie->mhi)
		qcom_pcie_init_debugfs(pcie);

	pcie->genpd_nb.notifier_call = qcom_pcie_genpd_notify;
	if (dev->pm_domain) {
		ret = dev_pm_genpd_add_notifier(dev, &pcie->genpd_nb);
		if (ret && ret != -EOPNOTSUPP)
			dev_warn(dev, "genpd notifier registration failed: %d\n", ret);
	}

	if (qcom_pcie_is_sm8250(pcie) && pcie->domain >= 0 && pcie->domain < 32) {
		unsigned long flags;

		spin_lock_irqsave(&sm8250_rc_pm_lock, flags);
		sm8250_rc_present_mask |= BIT(pcie->domain);
		spin_unlock_irqrestore(&sm8250_rc_pm_lock, flags);
	}

	return 0;

err_phy_exit:
	list_for_each_entry_safe(port, tmp, &pcie->ports, list) {
		phy_exit(port->phy);
		list_del(&port->list);
	}
err_pm_runtime_put:
	pm_runtime_put(dev);
	pm_runtime_disable(dev);

	return ret;
}

struct qcom_pcie_ep_pm_check {
	bool has_ep;
	bool can_power_down;
};

static int qcom_pcie_check_ep_pm(struct pci_dev *pdev, void *data)
{
	struct qcom_pcie_ep_pm_check *chk = data;

	if (pci_is_bridge(pdev))
		return 0;

	chk->has_ep = true;
	if (device_may_wakeup(&pdev->dev) ||
	    pdev->skip_bus_pm ||
	    pdev->dev.pm_domain ||
	    (pdev->current_state != PCI_D3hot &&
	     pdev->current_state != PCI_D3cold)) {
		chk->can_power_down = false;
		return 1;
	}

	return 0;
}

static bool qcom_pcie_can_power_down_link(struct qcom_pcie *pcie)
{
	struct dw_pcie_rp *pp = &pcie->pci->pp;
	struct qcom_pcie_ep_pm_check chk = {
		.has_ep = false,
		.can_power_down = true,
	};

	if (!pp->bridge || !pp->bridge->bus)
		return false;

	pci_walk_bus(pp->bridge->bus, qcom_pcie_check_ep_pm, &chk);
	return chk.has_ep && chk.can_power_down;
}

static struct pci_dev *qcom_pcie_find_rp(struct qcom_pcie *pcie)
{
	struct dw_pcie_rp *pp = &pcie->pci->pp;
	struct pci_dev *dev;

	if (!pp->bridge || !pp->bridge->bus)
		return NULL;

	list_for_each_entry(dev, &pp->bridge->bus->devices, bus_list) {
		if (pci_is_pcie(dev) &&
		    pci_pcie_type(dev) == PCI_EXP_TYPE_ROOT_PORT)
			return dev;
	}

	return NULL;
}

static int qcom_pcie_suspend_noirq(struct device *dev)
{
	struct qcom_pcie *pcie;
	int ret = 0;

	pcie = dev_get_drvdata(dev);
	if (!pcie)
		return 0;

	if (READ_ONCE(pcie->rc_suspended) || READ_ONCE(pcie->drv_suspended))
		return 0;

	/*
	 * Set minimum bandwidth required to keep data path functional during
	 * suspend.
	 */
	if (pcie->icc_mem) {
		ret = icc_set_bw(pcie->icc_mem, 0, kBps_to_icc(1));
		if (ret) {
			dev_err(dev,
				"Failed to set bandwidth for PCIe-MEM interconnect path: %d\n",
				ret);
			return ret;
		}
	}

	/*
	 * Turn OFF the resources only for controllers without active PCIe
	 * devices. For controllers with active devices, the resources are kept
	 * ON and the link is expected to be in L0/L1 (sub)states.
	 *
	 * Turning OFF the resources for controllers with active PCIe devices
	 * will trigger access violation during the end of the suspend cycle,
	 * as kernel tries to access the PCIe devices config space for masking
	 * MSIs.
	 *
	 * Also, it is not desirable to put the link into L2/L3 state as that
	 * implies VDD supply will be removed and the devices may go into
	 * powerdown state. This will affect the lifetime of the storage devices
	 * like NVMe.
	 */
	if (!dw_pcie_link_up(pcie->pci)) {
		WRITE_ONCE(pcie->pci->cfg_access_disabled, true);
		smp_wmb();
		qcom_pcie_host_deinit(&pcie->pci->pp);
		WRITE_ONCE(pcie->suspended, true);
		pcie->link_down_suspend = false;
	} else if (qcom_pcie_can_power_down_link(pcie)) {
		struct dw_pcie *pci = pcie->pci;
		u32 val;

		writel(ELBI_SYS_CTRL_PME_TURNOFF_MSG,
		       pci->elbi_base + ELBI_SYS_CTRL);
		ret = readl_poll_timeout(pcie->parf + PARF_PM_STTS, val,
					 val & PM_LINKST_IN_L2, 1000,
					 QCOM_PCIE_L23_READY_TIMEOUT_US);
		if (ret) {
			dev_warn(dev, "L23_Ready timeout in suspend_noirq (PARF_PM_STTS=%#010x); aborting suspend\n",
				 val);
			qcom_pcie_icc_opp_update(pcie);
			return -EBUSY;
		}

		/* Assert PERST# before halting LTSSM (matches msm_pcie_disable) */
		qcom_ep_reset_assert(pcie);

		val = readl(pcie->parf + PARF_LTSSM);
		val &= ~LTSSM_EN;
		writel(val, pcie->parf + PARF_LTSSM);
		wmb();

		val = readl(pcie->parf + PARF_PHY_CTRL);
		val |= PHY_TEST_PWR_DOWN;
		writel(val, pcie->parf + PARF_PHY_CTRL);
		wmb();

		WRITE_ONCE(pci->cfg_access_disabled, true);
		smp_wmb();

		qcom_pcie_sm8250_pipe_clk_disable(pcie);
		qcom_pcie_phy_power_off(pcie);
		pcie->cfg->ops->deinit(pcie);
		WRITE_ONCE(pcie->suspended, true);
		pcie->link_down_suspend = true;
	}

	/*
	 * Only disable CPU-PCIe interconnect path if the suspend is non-S2RAM.
	 * Because on some platforms, DBI access can happen very late during the
	 * S2RAM and a non-active CPU-PCIe interconnect path may lead to NoC
	 * error.
	 */
	if (pm_suspend_target_state != PM_SUSPEND_MEM) {
		ret = icc_disable(pcie->icc_cpu);
		if (ret)
			dev_err(dev, "Failed to disable CPU-PCIe interconnect path: %d\n", ret);

		if (pcie->use_pm_opp)
			dev_pm_opp_set_opp(pcie->pci->dev, NULL);
	}
	return ret;
}

static int qcom_pcie_resume_noirq(struct device *dev)
{
	struct qcom_pcie *pcie;
	int ret;

	pcie = dev_get_drvdata(dev);
	if (!pcie)
		return 0;

	if (READ_ONCE(pcie->rc_suspended) || READ_ONCE(pcie->drv_suspended))
		return 0;

	if (pm_suspend_target_state != PM_SUSPEND_MEM) {
		ret = icc_enable(pcie->icc_cpu);
		if (ret) {
			dev_err(dev, "Failed to enable CPU-PCIe interconnect path: %d\n", ret);
			return ret;
		}
	}

	if (pcie->suspended) {
		struct dw_pcie *pci = pcie->pci;

		ret = qcom_pcie_host_init_common(&pci->pp,
						 pcie->link_down_suspend,
						 false);
		if (ret)
			return ret;

		WRITE_ONCE(pci->cfg_access_disabled, false);
		smp_wmb();

		if (pcie->link_down_suspend) {
			struct pci_dev *rp;

			ret = dw_pcie_setup_rc(&pci->pp);
			if (ret) {
				dev_err(dev, "resume dw_pcie_setup_rc failed: %d\n", ret);
				return ret;
			}

			ret = dw_pcie_start_link(pci);
			if (ret) {
				dev_err(dev, "resume start_link failed: %d\n", ret);
				return ret;
			}

			ret = dw_pcie_wait_for_link(pci);
			if (ret) {
				dev_err(dev, "resume wait_for_link failed: %d\n", ret);
				return ret;
			}

			rp = qcom_pcie_find_rp(pcie);
			if (rp) {
				if (rp->skip_bus_pm) {
					pci_restore_state(rp);
					pci_set_master(rp);
				}
				if (rp->aer_cap) {
					pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_COR_STATUS, ~0U);
					pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_UNCOR_STATUS, ~0U);
					pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_STATUS, ~0U);
				}
			}
			pcie->link_down_suspend = false;
		}
		WRITE_ONCE(pcie->suspended, false);
	}

	if (!READ_ONCE(pcie->pci->cfg_access_disabled))
		qcom_pcie_icc_opp_update(pcie);

	return 0;
}

static const struct of_device_id qcom_pcie_match[] = {
	{ .compatible = "qcom,pcie-apq8064", .data = &cfg_2_1_0 },
	{ .compatible = "qcom,pcie-apq8084", .data = &cfg_1_0_0 },
	{ .compatible = "qcom,pcie-ipq4019", .data = &cfg_2_4_0 },
	{ .compatible = "qcom,pcie-ipq5018", .data = &cfg_2_9_0 },
	{ .compatible = "qcom,pcie-ipq6018", .data = &cfg_2_9_0 },
	{ .compatible = "qcom,pcie-ipq8064", .data = &cfg_2_1_0 },
	{ .compatible = "qcom,pcie-ipq8064-v2", .data = &cfg_2_1_0 },
	{ .compatible = "qcom,pcie-ipq8074", .data = &cfg_2_3_3 },
	{ .compatible = "qcom,pcie-ipq8074-gen3", .data = &cfg_2_9_0 },
	{ .compatible = "qcom,pcie-ipq9574", .data = &cfg_2_9_0 },
	{ .compatible = "qcom,pcie-msm8996", .data = &cfg_2_3_2 },
	{ .compatible = "qcom,pcie-qcs404", .data = &cfg_2_4_0 },
	{ .compatible = "qcom,pcie-sa8255p", .data = &cfg_fw_managed },
	{ .compatible = "qcom,pcie-sa8540p", .data = &cfg_sc8280xp },
	{ .compatible = "qcom,pcie-sa8775p", .data = &cfg_1_34_0},
	{ .compatible = "qcom,pcie-sc7280", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sc8180x", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sc8280xp", .data = &cfg_sc8280xp },
	{ .compatible = "qcom,pcie-sdm845", .data = &cfg_2_7_0 },
	{ .compatible = "qcom,pcie-sdx55", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sm8150", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sm8250", .data = &cfg_sm8250 },
	{ .compatible = "qcom,pcie-sm8350", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sm8450-pcie0", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sm8450-pcie1", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-sm8550", .data = &cfg_1_9_0 },
	{ .compatible = "qcom,pcie-x1e80100", .data = &cfg_sc8280xp },
	{ }
};

static void qcom_fixup_class(struct pci_dev *dev)
{
	dev->class = PCI_CLASS_BRIDGE_PCI_NORMAL;
}
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x0101, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x0104, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x0106, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x0107, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x0302, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x1000, qcom_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_QCOM, 0x1001, qcom_fixup_class);

static int qcom_pcie_suspend_late(struct device *dev)
{
	struct qcom_pcie *pcie = dev_get_drvdata(dev);
	bool do_nudge = false;
	unsigned long flags;

	if (!pcie || !qcom_pcie_is_sm8250(pcie) ||
	    pcie->domain < 0 || pcie->domain >= 32)
		return 0;

	spin_lock_irqsave(&sm8250_rc_pm_lock, flags);
	sm8250_rc_late_mask |= BIT(pcie->domain);
	if (sm8250_rc_present_mask &&
	    (sm8250_rc_late_mask & sm8250_rc_present_mask) == sm8250_rc_present_mask) {
		if (sm8250_rc_collapsed_mask) {
			do_nudge = true;
			sm8250_rc_collapsed_mask = 0;
		}
	}
	spin_unlock_irqrestore(&sm8250_rc_pm_lock, flags);

	if (do_nudge) {
		int rc = qcom_fastrpc_adsp_nudge();

		dev_dbg(dev, "SM8250 post-RC-collapse ADSP nudge rc=%d\n", rc);
		msleep(15);
	}

	return 0;
}

static int qcom_pcie_resume_early(struct device *dev)
{
	struct qcom_pcie *pcie = dev_get_drvdata(dev);
	unsigned long flags;

	if (!pcie)
		return 0;

	if (qcom_pcie_is_sm8250(pcie) && pcie->domain >= 0 && pcie->domain < 32) {
		spin_lock_irqsave(&sm8250_rc_pm_lock, flags);
		sm8250_rc_late_mask &= ~BIT(pcie->domain);
		sm8250_rc_collapsed_mask &= ~BIT(pcie->domain);
		spin_unlock_irqrestore(&sm8250_rc_pm_lock, flags);
	}

	mutex_lock(&pcie->rc_lock);
	qcom_pcie_finish_forced_rpm_resume(pcie);
	mutex_unlock(&pcie->rc_lock);

	return 0;
}

static const struct dev_pm_ops qcom_pcie_pm_ops = {
	LATE_SYSTEM_SLEEP_PM_OPS(qcom_pcie_suspend_late, qcom_pcie_resume_early)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(qcom_pcie_suspend_noirq, qcom_pcie_resume_noirq)
};

static struct platform_driver qcom_pcie_driver = {
	.probe = qcom_pcie_probe,
	.driver = {
		.name = "qcom-pcie",
		.suppress_bind_attrs = true,
		.of_match_table = qcom_pcie_match,
		.pm = &qcom_pcie_pm_ops,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};

static struct qcom_pcie *qcom_pcie_from_ep(struct pci_dev *ep_pdev)
{
	struct pci_host_bridge *bridge;
	struct device *host_dev;

	if (!ep_pdev || !ep_pdev->bus)
		return NULL;

	bridge = pci_find_host_bridge(ep_pdev->bus);
	if (!bridge || !bridge->dev.parent)
		return NULL;

	host_dev = bridge->dev.parent;
	if (host_dev->driver != &qcom_pcie_driver.driver)
		return NULL;

	return dev_get_drvdata(host_dev);
}

static int qcom_pcie_sync_rp_mem_window(struct qcom_pcie *pcie,
					struct pci_dev *rp,
					const char *stage, bool snapshot)
{
	struct resource *res = &rp->resource[PCI_BRIDGE_MEM_WINDOW];
	struct pci_bus_region region;
	u32 cur, expected, after;
	int domain = pci_domain_nr(rp->bus);

	/* A bridge without an assigned non-prefetchable window needs no fixup. */
	if (!res->parent || !(res->flags & IORESOURCE_MEM))
		return 0;

	pcibios_resource_to_bus(rp->bus, &region, res);
	if (region.start > region.end || region.end > U32_MAX ||
	    !IS_ALIGNED(region.start, SZ_1M) ||
	    (region.end & (SZ_1M - 1)) != SZ_1M - 1)
		return -ERANGE;

	expected = ((region.start >> 16) & 0xfff0U) | (region.end & 0xfff00000U);
	if (pci_read_config_dword(rp, PCI_MEMORY_BASE, &cur) || cur == U32_MAX)
		return -EIO;

	if (cur == expected) {
		if (snapshot)
			dev_info(pcie->pci->dev, "RC%d %s RP mem window %#010x (%pR)\n",
				 domain, stage, cur, res);
		return 0;
	}

	if (pci_write_config_dword(rp, PCI_MEMORY_BASE, expected) ||
	    pci_read_config_dword(rp, PCI_MEMORY_BASE, &after))
		return -EIO;
	if (after != expected) {
		dev_err(pcie->pci->dev,
			"RC%d %s RP window expected %#010x read back %#010x\n",
			domain, stage, expected, after);
		return -EIO;
	}

	dev_info(pcie->pci->dev, "RC%d %s RP mem window synced: %#010x -> %#010x (%pR)\n",
		 domain, stage, cur, after, res);
	return 0;
}

int qcom_pcie_rc_suspend(struct pci_dev *ep_pdev, bool link_down)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);
	struct dw_pcie *pci;
	struct pci_dev *rp;
	u32 val, orig_root_cmd = 0;
	u16 orig_rtctl = 0;
	bool aer_masked = false;
	bool rtctl_saved = false;
	bool rp_irq_disabled_here = false;

	if (!pcie)
		return -ENODEV;

	pci = pcie->pci;

	mutex_lock(&pcie->rc_lock);
	if (pcie->rc_suspended) {
		if (link_down)
			qcom_pcie_wake_irq_set(pcie, false);
		mutex_unlock(&pcie->rc_lock);
		return 0;
	}

	rp = ep_pdev->bus->self;
	if (rp) {
		int rp_irq;

		/* Never block emergency link teardown on a config-space failure. */
		if (!link_down &&
		    qcom_pcie_sync_rp_mem_window(pcie, rp, "pre-suspend", !pcie->rp_state))
			dev_warn(pci->dev, "RP window needs verification on resume\n");
		if (!pcie->rp_state) {
			pci_save_state(rp);
			pcie->rp_state = pci_store_saved_state(rp);
			pci_load_saved_state(rp, NULL);
		}

		/*
		 * Mask Root Port AER & PME interrupts and synchronize/disable
		 * the Root Port IRQ before initiating L23 or asserting PERST#
		 * so no threaded AER/PME handler can touch RP config space
		 * after clocks are gated.
		 */
		if (rp->aer_cap) {
			u32 root_cmd = 0;

			pci_read_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_COMMAND,
					      &root_cmd);
			orig_root_cmd = root_cmd;
			aer_masked = true;
			root_cmd &= ~(PCI_ERR_ROOT_CMD_COR_EN |
				      PCI_ERR_ROOT_CMD_NONFATAL_EN |
				      PCI_ERR_ROOT_CMD_FATAL_EN);
			pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_COMMAND,
					       root_cmd);
			pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_STATUS,
					       ~0U);
		}
		if (!pcie_capability_read_word(rp, PCI_EXP_RTCTL, &orig_rtctl)) {
			rtctl_saved = true;
			pcie_capability_clear_word(rp, PCI_EXP_RTCTL,
						   PCI_EXP_RTCTL_PMEIE);
		}

		rp_irq = pci_irq_vector(rp, 0);
		if (rp_irq < 0)
			rp_irq = rp->irq;
		if (rp_irq > 0 && !pcie->rp_irq_disabled) {
			disable_irq(rp_irq);
			pcie->rp_irq = rp_irq;
			pcie->rp_irq_disabled = true;
			rp_irq_disabled_here = true;
		}
	}

	/*
	 * Graceful link suspend: broadcast PME_Turn_Off and wait up to 100 ms
	 * for L23_Ready (matching 5.15 msm_pcie_pm_suspend). Abort cleanly
	 * instead of tearing down an active endpoint if L23_Ready is missed.
	 */
	if (!link_down && dw_pcie_link_up(pci)) {
		int l23_ret;

		writel(ELBI_SYS_CTRL_PME_TURNOFF_MSG,
		       pci->elbi_base + ELBI_SYS_CTRL);
		l23_ret = readl_poll_timeout(pcie->parf + PARF_PM_STTS, val,
					     val & PM_LINKST_IN_L2, 1000,
					     QCOM_PCIE_L23_READY_TIMEOUT_US);
		if (l23_ret) {
			dev_warn(pci->dev,
				 "RC%d L23_Ready timeout (PARF_PM_STTS=%#010x); aborting RC suspend\n",
				 pci_domain_nr(ep_pdev->bus), val);
			if (rp) {
				if (aer_masked) {
					pci_write_config_dword(rp,
							       rp->aer_cap + PCI_ERR_ROOT_STATUS,
							       ~0U);
					pci_write_config_dword(rp,
							       rp->aer_cap + PCI_ERR_ROOT_COMMAND,
							       orig_root_cmd);
				}
				if (rtctl_saved)
					pcie_capability_write_word(rp, PCI_EXP_RTCTL,
								   orig_rtctl);
				if (rp_irq_disabled_here) {
					enable_irq(pcie->rp_irq);
					pcie->rp_irq_disabled = false;
				}
			}
			mutex_unlock(&pcie->rc_lock);
			return -EBUSY;
		}
	}

	if (link_down)
		qcom_pcie_wake_irq_set(pcie, false);

	/*
	 * Assert PERST# before clearing LTSSM_EN (matching 5.15 msm_pcie_disable)
	 * so the endpoint never observes a Surprise Link Down ahead of reset.
	 */
	qcom_ep_reset_assert(pcie);

	val = readl(pcie->parf + PARF_LTSSM);
	val &= ~LTSSM_EN;
	writel(val, pcie->parf + PARF_LTSSM);
	wmb();

	/* Switch CLKREQ# pin to GPIO pull-up sleep state (matches 5.15) */
	pinctrl_pm_select_sleep_state(pci->dev);

	/* Put PHY into test power-down before gating clocks (matches msm_pcie_disable) */
	val = readl(pcie->parf + PARF_PHY_CTRL);
	val |= PHY_TEST_PWR_DOWN;
	writel(val, pcie->parf + PARF_PHY_CTRL);
	wmb();

	WRITE_ONCE(pci->cfg_access_disabled, true);
	smp_wmb();

	qcom_pcie_sm8250_pipe_clk_disable(pcie);
	qcom_pcie_phy_power_off(pcie);
	if (qcom_pcie_is_sm8250(pcie) &&
	    pcie->cfg->ops->deinit == qcom_pcie_deinit_2_7_0 &&
	    pcie->res.v2_7_0.rst)
		reset_control_assert(pcie->res.v2_7_0.rst);
	pcie->cfg->ops->deinit(pcie);

	if (pcie->icc_mem)
		icc_set_bw(pcie->icc_mem, 0, 0);
	if (pcie->icc_cpu && !pcie->rc_icc_cpu_disabled) {
		if (!icc_disable(pcie->icc_cpu))
			pcie->rc_icc_cpu_disabled = true;
	}
	if (pcie->use_pm_opp)
		dev_pm_opp_set_opp(pci->dev, NULL);
	/* Mark rc_suspended before releasing runtime PM so GENPD_NOTIFY_PRE_OFF allows collapse */
	WRITE_ONCE(pcie->rc_suspended, true);
	smp_wmb();

	if (!pcie->rc_rpm_released) {
		if (pci->dev->power.is_prepared) {
			pm_runtime_put_noidle(pci->dev);
			pm_runtime_force_suspend(pci->dev);
			pcie->rc_rpm_forced = true;
		} else {
			pm_runtime_put_sync(pci->dev);
		}
		pcie->rc_rpm_released = true;
	}

	if (qcom_pcie_is_sm8250(pcie) && pcie->domain >= 0 && pcie->domain < 32) {
		unsigned long flags;

		spin_lock_irqsave(&sm8250_rc_pm_lock, flags);
		sm8250_rc_collapsed_mask |= BIT(pcie->domain);
		spin_unlock_irqrestore(&sm8250_rc_pm_lock, flags);
	}

	if (!link_down)
		qcom_pcie_wake_irq_set(pcie, true);
	dev_info(pci->dev, "RC%d suspended cleanly (link_down=%d rp_irq=%d wake_irq=%d compat=%d forced=%d)\n",
		 pci_domain_nr(ep_pdev->bus), link_down, pcie->rp_irq,
		 pcie->wake_irq_wake_enabled ? pcie->wake_irq : 0,
		 qcom_pcie_is_sm8250_rc2_compat(pcie),
		 pcie->rc_rpm_forced ? 1 : 0);
	mutex_unlock(&pcie->rc_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_suspend);

static int qcom_pcie_rc_wait_for_link(struct qcom_pcie *pcie)
{
	struct dw_pcie *pci = pcie->pci;
	u32 offset, val, ltssm;
	int retries;

	if (!qcom_pcie_is_sm8250_rc2_compat(pcie))
		return dw_pcie_wait_for_link(pci);

	/*
	 * SDX55M enforces a ~1.5 s WAKE# link-up watchdog. Normal Gen3 x2
	 * retrain finishes in <30 ms; cap stuck-POLL_ACTIVE wait at ~300 ms
	 * so mhi_pci_resume_link_and_audit() can retry well before ERRFATAL.
	 */
	for (retries = 0; retries < 60; retries++) {
		if (dw_pcie_link_up(pci))
			break;
		usleep_range(5000, 6000);
	}

	if (retries >= 60) {
		ltssm = dw_pcie_get_ltssm(pci);
		if (ltssm == DW_PCIE_LTSSM_DETECT_QUIET ||
		    ltssm == DW_PCIE_LTSSM_DETECT_ACT) {
			dev_info(pci->dev, "Device not found\n");
			return -ENODEV;
		}
		if (ltssm == DW_PCIE_LTSSM_POLL_ACTIVE ||
		    ltssm == DW_PCIE_LTSSM_POLL_COMPLIANCE) {
			dev_info(pci->dev, "Device found, but not active\n");
			return -EIO;
		}
		dev_info(pci->dev, "Phy link never came up\n");
		return -ETIMEDOUT;
	}

	if (pci->max_link_speed > 2)
		msleep(PCIE_RESET_CONFIG_WAIT_MS);

	offset = dw_pcie_find_capability(pci, PCI_CAP_ID_EXP);
	val = dw_pcie_readw_dbi(pci, offset + PCI_EXP_LNKSTA);
	dev_info(pci->dev, "PCIe Gen.%u x%u link up\n",
		 FIELD_GET(PCI_EXP_LNKSTA_CLS, val),
		 FIELD_GET(PCI_EXP_LNKSTA_NLW, val));

	return 0;
}

int qcom_pcie_rc_resume(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);
	struct dw_pcie *pci;
	struct pci_dev *rp;
	u32 val;
	int ret;

	if (!pcie)
		return -ENODEV;

	pci = pcie->pci;

	mutex_lock(&pcie->rc_lock);
	if (!pcie->rc_suspended) {
		mutex_unlock(&pcie->rc_lock);
		return 0;
	}

	qcom_pcie_finish_forced_rpm_resume(pcie);
	if (pcie->rc_rpm_released) {
		ret = pm_runtime_resume_and_get(pci->dev);
		if (ret < 0) {
			dev_err(pci->dev, "RC%d pm_runtime resume failed: %d\n",
				pci_domain_nr(ep_pdev->bus), ret);
			mutex_unlock(&pcie->rc_lock);
			return ret;
		}
		pcie->rc_rpm_released = false;
	}

	if (pcie->icc_cpu && pcie->rc_icc_cpu_disabled) {
		ret = icc_enable(pcie->icc_cpu);
		if (ret) {
			dev_err(pci->dev, "RC%d failed to re-enable CPU-PCIe icc: %d\n",
				pci_domain_nr(ep_pdev->bus), ret);
			goto err_rpm_put;
		}
		pcie->rc_icc_cpu_disabled = false;
	}

	if (pcie->icc_mem) {
		ret = icc_set_bw(pcie->icc_mem, 0, QCOM_PCIE_LINK_SPEED_TO_BW(1));
		if (ret) {
			dev_err(pci->dev, "RC%d failed to restore initial PCIe-MEM bw: %d\n",
				pci_domain_nr(ep_pdev->bus), ret);
			goto err_rpm_put;
		}
	}

	pinctrl_pm_select_default_state(pci->dev);

	ret = qcom_pcie_host_init_common(&pci->pp, true, true);
	if (ret) {
		dev_err(pci->dev, "RC%d host init failed: %d\n",
			pci_domain_nr(ep_pdev->bus), ret);
		goto err_icc_put;
	}

	WRITE_ONCE(pci->cfg_access_disabled, false);
	/* Ensure DBI/config access is enabled before setting up RC registers */
	smp_wmb();

	/*
	 * Program RC DBI, lane width, max speed, presets, and iATU while
	 * PERST# is still asserted (matching 5.15 msm_pcie_enable), then
	 * deassert PERST# and immediately enable LTSSM so an already-awake
	 * SDX55M cannot race link polling ahead of RC setup.
	 */
	ret = dw_pcie_setup_rc(&pci->pp);
	if (ret) {
		dev_err(pci->dev, "RC%d dw_pcie_setup_rc failed: %d\n",
			pci_domain_nr(ep_pdev->bus), ret);
		goto err_deinit;
	}

	qcom_ep_reset_deassert_fast(pcie);

	ret = dw_pcie_start_link(pci);
	if (ret) {
		dev_err(pci->dev, "RC%d start_link failed: %d\n",
			pci_domain_nr(ep_pdev->bus), ret);
		goto err_deinit;
	}

	ret = qcom_pcie_rc_wait_for_link(pcie);
	if (ret) {
		u32 elbi_stts = pci->elbi_base ? readl_relaxed(pci->elbi_base + 0x08) : 0;
		u32 aux_freq = dw_pcie_readl_dbi(pci, PCIE_AUX_CLK_FREQ_REG);
		unsigned long refgen_hz = pcie->phy_refgen_clk ?
					  clk_get_rate(pcie->phy_refgen_clk) : 0;

		dev_warn(pci->dev,
			 "RC%d link train timeout (%d) [compat=%d sys_ctrl=0x%08x pm_ctrl=0x%08x pm_stts=0x%08x phy_ctrl=0x%08x parf_ltssm=0x%08x dw_ltssm=0x%x elbi_stts=0x%08x aux_freq=0x%x refgen_hz=%lu]\n",
			 pci_domain_nr(ep_pdev->bus), ret,
			 qcom_pcie_is_sm8250_rc2_compat(pcie),
			 readl_relaxed(pcie->parf + PARF_SYS_CTRL),
			 readl_relaxed(pcie->parf + PARF_PM_CTRL),
			 readl_relaxed(pcie->parf + PARF_PM_STTS),
			 readl_relaxed(pcie->parf + PARF_PHY_CTRL),
			 readl_relaxed(pcie->parf + PARF_LTSSM),
			 dw_pcie_get_ltssm(pci), elbi_stts, aux_freq, refgen_hz);
		goto err_deinit;
	}

	rp = ep_pdev->bus->self;
	if (rp) {
		if (pcie->rp_state) {
			ret = pci_load_saved_state(rp, pcie->rp_state);
			if (ret)
				goto err_deinit;
			pci_restore_state(rp);
			pci_set_master(rp);
		}
		ret = qcom_pcie_sync_rp_mem_window(pcie, rp, "post-resume",
						   !pcie->rp_resume_snap_logged);
		if (ret) {
			dev_err(pci->dev, "RC%d RP memory window restore failed: %d\n",
				pci_domain_nr(ep_pdev->bus), ret);
			goto err_deinit;
		}
		pcie->rp_resume_snap_logged = true;
		rp->current_state = PCI_D0;
		if (rp->aer_cap) {
			pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_COR_STATUS, ~0U);
			pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_UNCOR_STATUS, ~0U);
			pci_write_config_dword(rp, rp->aer_cap + PCI_ERR_ROOT_STATUS, ~0U);
		}
		if (pcie->rp_irq_disabled) {
			enable_irq(pcie->rp_irq);
			pcie->rp_irq_disabled = false;
		}
	}

	if (qcom_pcie_is_sm8250(pcie) && pcie->domain >= 0 && pcie->domain < 32) {
		unsigned long flags;

		spin_lock_irqsave(&sm8250_rc_pm_lock, flags);
		sm8250_rc_collapsed_mask &= ~BIT(pcie->domain);
		spin_unlock_irqrestore(&sm8250_rc_pm_lock, flags);
	}

	qcom_pcie_icc_opp_update(pcie);
	qcom_pcie_wake_irq_set(pcie, true);
	WRITE_ONCE(pcie->rc_suspended, false);
	dev_info(pci->dev, "RC%d resumed and link up\n",
		 pci_domain_nr(ep_pdev->bus));
	mutex_unlock(&pcie->rc_lock);
	return 0;

err_deinit:
	WRITE_ONCE(pci->cfg_access_disabled, true);
	smp_wmb();
	qcom_ep_reset_assert(pcie);
	val = readl(pcie->parf + PARF_LTSSM);
	val &= ~LTSSM_EN;
	writel(val, pcie->parf + PARF_LTSSM);
	/* Ensure LTSSM disable completes before sleep pinctrl. */
	wmb();
	pinctrl_pm_select_sleep_state(pci->dev);
	writel(readl(pcie->parf + PARF_PHY_CTRL) | PHY_TEST_PWR_DOWN,
	       pcie->parf + PARF_PHY_CTRL);
	qcom_pcie_sm8250_pipe_clk_disable(pcie);
	qcom_pcie_phy_power_off(pcie);
	if (qcom_pcie_is_sm8250(pcie) &&
	    pcie->cfg->ops->deinit == qcom_pcie_deinit_2_7_0 &&
	    pcie->res.v2_7_0.rst)
		reset_control_assert(pcie->res.v2_7_0.rst);
	pcie->cfg->ops->deinit(pcie);
err_icc_put:
	if (pcie->icc_mem)
		icc_set_bw(pcie->icc_mem, 0, 0);
	if (pcie->icc_cpu && !pcie->rc_icc_cpu_disabled) {
		if (!icc_disable(pcie->icc_cpu))
			pcie->rc_icc_cpu_disabled = true;
	}
	if (pcie->use_pm_opp)
		dev_pm_opp_set_opp(pci->dev, NULL);
err_rpm_put:
	if (!pcie->rc_rpm_released) {
		if (pci->dev->power.is_prepared) {
			pm_runtime_put_noidle(pci->dev);
			pm_runtime_force_suspend(pci->dev);
			pcie->rc_rpm_forced = true;
		} else {
			pm_runtime_put_sync(pci->dev);
		}
		pcie->rc_rpm_released = true;
	}
	mutex_unlock(&pcie->rc_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_resume);

bool qcom_pcie_rc_515_compat(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);

	return qcom_pcie_is_sm8250_rc2_compat(pcie);
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_515_compat);

/*
 * Lightweight ADSP "pcie_drv" RPMSG client for SM8250 RC0 WoWLAN L1.2 hand-off.
 * Protocol matches 4.19/5.15 ADSP pcie_drv firmware (40-byte CMD, 28-byte ACK).
 */
#define QCOM_PCIE_DRV_MAJOR_VER		1
#define QCOM_PCIE_DRV_MINOR_VER		0
#define QCOM_PCIE_DRV_MSG_ID_ACK	0xa
#define QCOM_PCIE_DRV_MSG_ID_CMD	0xc
#define QCOM_PCIE_DRV_CMD_ENABLE	0xc0000000U
#define QCOM_PCIE_DRV_CMD_DISABLE	0xc0000001U
#define QCOM_PCIE_DRV_SEQ_RESV		0xffffU
#define QCOM_PCIE_DRV_TIMEOUT_MS	250U
#define QCOM_PCIE_DRV_L1SS_TIMEOUT_MS	10U

struct qcom_pcie_drv_header {
	u16 major_ver;
	u16 minor_ver;
	u16 msg_id;
	u16 seq;
	u16 reply_seq;
	u16 payload_size;
	u32 dev_id;
	u8 reserved[8];
} __packed;

struct qcom_pcie_drv_tre {
	u32 dword[4];
} __packed;

struct qcom_pcie_drv_msg {
	struct qcom_pcie_drv_header hdr;
	struct qcom_pcie_drv_tre pkt;
} __packed;

static bool rc0_drv_enable = true;
module_param(rc0_drv_enable, bool, 0644);
MODULE_PARM_DESC(rc0_drv_enable,
		 "Allow SM8250 RC0 ADSP pcie_drv hand-off during WoWLAN s2idle (default Y)");

static bool drv_diag;
module_param(drv_diag, bool, 0644);
MODULE_PARM_DESC(drv_diag, "Log RC0 ADSP pcie_drv suspend/resume diagnostics");

static struct {
	struct mutex lock;
	struct rpmsg_device *rpdev;
	struct completion ack_comp;
	u16 seq;
	u16 expected_seq;
	u32 ack_status;
} qcom_pcie_drv_ipc = {
	.lock = __MUTEX_INITIALIZER(qcom_pcie_drv_ipc.lock),
	.ack_comp = COMPLETION_INITIALIZER(qcom_pcie_drv_ipc.ack_comp),
};

static int qcom_pcie_drv_rpmsg_probe(struct rpmsg_device *rpdev)
{
	mutex_lock(&qcom_pcie_drv_ipc.lock);
	qcom_pcie_drv_ipc.rpdev = rpdev;
	mutex_unlock(&qcom_pcie_drv_ipc.lock);
	dev_info(&rpdev->dev, "qcom-pcie: ADSP pcie_drv RPMSG channel connected\n");
	return 0;
}

static void qcom_pcie_drv_rpmsg_remove(struct rpmsg_device *rpdev)
{
	mutex_lock(&qcom_pcie_drv_ipc.lock);
	if (qcom_pcie_drv_ipc.rpdev == rpdev)
		qcom_pcie_drv_ipc.rpdev = NULL;
	mutex_unlock(&qcom_pcie_drv_ipc.lock);
	dev_info(&rpdev->dev, "qcom-pcie: ADSP pcie_drv RPMSG channel disconnected\n");
}

static int qcom_pcie_drv_rpmsg_cb(struct rpmsg_device *rpdev, void *data,
				  int len, void *priv, u32 src)
{
	struct qcom_pcie_drv_header *hdr;
	u32 status;

	if (len < (int)sizeof(*hdr))
		return -EINVAL;
	hdr = data;
	if (hdr->msg_id != QCOM_PCIE_DRV_MSG_ID_ACK)
		return 0;
	if (hdr->payload_size != sizeof(status) ||
	    len < (int)(sizeof(*hdr) + sizeof(status)))
		return -EINVAL;
	memcpy(&status, (u8 *)data + sizeof(*hdr), sizeof(status));
	if (hdr->reply_seq != qcom_pcie_drv_ipc.expected_seq) {
		dev_warn(&rpdev->dev, "qcom-pcie: DRV ACK seq mismatch got=%u expect=%u\n",
			 hdr->reply_seq, qcom_pcie_drv_ipc.expected_seq);
		return -EINVAL;
	}
	qcom_pcie_drv_ipc.ack_status = status;
	complete(&qcom_pcie_drv_ipc.ack_comp);
	return 0;
}

static const struct rpmsg_device_id qcom_pcie_drv_rpmsg_ids[] = {
	{ .name = "pcie_drv" },
	{ },
};

static struct rpmsg_driver qcom_pcie_drv_rpmsg_driver = {
	.id_table = qcom_pcie_drv_rpmsg_ids,
	.probe = qcom_pcie_drv_rpmsg_probe,
	.remove = qcom_pcie_drv_rpmsg_remove,
	.callback = qcom_pcie_drv_rpmsg_cb,
	.drv = { .name = "qcom-pcie-drv-rpmsg" },
};

static int qcom_pcie_drv_send_cmd(struct device *dev, u32 dev_id, u32 cmd, u32 arg2)
{
	struct qcom_pcie_drv_msg msg = {};
	struct rpmsg_device *rpdev;
	int retries = 5, ret;

	mutex_lock(&qcom_pcie_drv_ipc.lock);
	rpdev = qcom_pcie_drv_ipc.rpdev;
	if (!rpdev) {
		mutex_unlock(&qcom_pcie_drv_ipc.lock);
		return -ENODEV;
	}
	reinit_completion(&qcom_pcie_drv_ipc.ack_comp);
	qcom_pcie_drv_ipc.expected_seq = qcom_pcie_drv_ipc.seq++;
	if (qcom_pcie_drv_ipc.seq == QCOM_PCIE_DRV_SEQ_RESV)
		qcom_pcie_drv_ipc.seq = 0;
	qcom_pcie_drv_ipc.ack_status = U32_MAX;

	msg.hdr.major_ver = QCOM_PCIE_DRV_MAJOR_VER;
	msg.hdr.minor_ver = QCOM_PCIE_DRV_MINOR_VER;
	msg.hdr.msg_id = QCOM_PCIE_DRV_MSG_ID_CMD;
	msg.hdr.seq = qcom_pcie_drv_ipc.expected_seq;
	msg.hdr.payload_size = sizeof(msg.pkt);
	msg.hdr.dev_id = dev_id;
	msg.pkt.dword[0] = cmd;
	msg.pkt.dword[1] = dev_id;
	msg.pkt.dword[2] = arg2;

	do {
		ret = rpmsg_trysend(rpdev->ept, &msg, sizeof(msg));
		if (ret != -EBUSY)
			break;
		usleep_range(5000, 6000);
	} while (--retries > 0);
	if (ret) {
		dev_err(dev, "RC%u DRV rpmsg_trysend(0x%x) failed: %d\n", dev_id, cmd, ret);
		mutex_unlock(&qcom_pcie_drv_ipc.lock);
		return ret;
	}
	if (!wait_for_completion_timeout(&qcom_pcie_drv_ipc.ack_comp,
					 msecs_to_jiffies(QCOM_PCIE_DRV_TIMEOUT_MS))) {
		dev_err(dev, "RC%u DRV cmd 0x%x ACK timeout (seq=%u)\n", dev_id, cmd, msg.hdr.seq);
		mutex_unlock(&qcom_pcie_drv_ipc.lock);
		return -ETIMEDOUT;
	}
	if (qcom_pcie_drv_ipc.ack_status) {
		dev_err(dev, "RC%u DRV cmd 0x%x rejected (status=%u)\n",
			dev_id, cmd, qcom_pcie_drv_ipc.ack_status);
		mutex_unlock(&qcom_pcie_drv_ipc.lock);
		return -EIO;
	}
	mutex_unlock(&qcom_pcie_drv_ipc.lock);
	return 0;
}

static bool qcom_pcie_drv_clk_suppressible(const char *id)
{
	/*
	 * Keep "pipe" enabled during DRV hand-off so gcc_pcie_0_pipe_clk_src
	 * (clk_regmap_phy_mux at 0x6b034) stays selected to the PHY source
	 * instead of switching back to XO while the link remains live in L1.2.
	 * Matches 5.15, which only switches pipe_clk_mux to XO on power-off.
	 */
	return id && (!strcmp(id, "tbu") || !strcmp(id, "ddrss_sf_tbu") ||
		      !strcmp(id, "pipe"));
}

bool qcom_pcie_rc_has_wake_irq(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);

	return pcie && pcie->wake_irq > 0 && pcie->wake_irq_wake_enabled;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_has_wake_irq);

bool qcom_pcie_rc_drv_ready(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie;

	if (!READ_ONCE(rc0_drv_enable))
		return false;
	if (!ep_pdev || !ep_pdev->bus || pci_domain_nr(ep_pdev->bus) != 0)
		return false;
	pcie = qcom_pcie_from_ep(ep_pdev);
	if (!pcie || !of_device_is_compatible(pcie->pci->dev->of_node, "qcom,pcie-sm8250"))
		return false;
	return READ_ONCE(qcom_pcie_drv_ipc.rpdev) != NULL;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_drv_ready);

int qcom_pcie_rc_drv_suspend(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);
	struct qcom_pcie_resources_2_7_0 *res;
	struct qcom_pcie_port *port;
	struct dw_pcie *pci;
	struct dw_pcie_rp *pp;
	struct pci_dev *rp;
	unsigned int num_ctrls, ctrl;
	int i, ret;

	if (!pcie || !qcom_pcie_rc_drv_ready(ep_pdev))
		return -ENODEV;

	pci = pcie->pci;
	pp = &pci->pp;
	res = &pcie->res.v2_7_0;

	mutex_lock(&pcie->rc_lock);
	if (pcie->drv_suspended) {
		mutex_unlock(&pcie->rc_lock);
		return 0;
	}
	if (pcie->rc_suspended || pcie->suspended) {
		mutex_unlock(&pcie->rc_lock);
		return -EBUSY;
	}

	rp = ep_pdev->bus->self;
	if (rp && rp->irq > 0 && !pcie->rp_irq_disabled) {
		pcie->rp_irq = rp->irq;
		disable_irq(pcie->rp_irq);
		pcie->rp_irq_disabled = true;
	}

	/* Quiesce MSI handlers before handing RC0 L1.2 control to ADSP DRV. */
	pcie->drv_msi_disabled_mask = 0;
	if (pp->has_msi_ctrl) {
		num_ctrls = min_t(unsigned int,
				  pp->num_vectors / MAX_MSI_IRQS_PER_CTRL,
				  MAX_MSI_CTRLS);
		for (ctrl = 0; ctrl < num_ctrls; ctrl++) {
			if (pp->msi_irq[ctrl] > 0) {
				disable_irq(pp->msi_irq[ctrl]);
				pcie->drv_msi_disabled_mask |= BIT(ctrl);
			}
		}
	}

	ret = qcom_pcie_drv_send_cmd(pci->dev, 0, QCOM_PCIE_DRV_CMD_ENABLE,
				     QCOM_PCIE_DRV_L1SS_TIMEOUT_MS);
	if (ret) {
		for (ctrl = 0; ctrl < MAX_MSI_CTRLS; ctrl++) {
			if ((pcie->drv_msi_disabled_mask & BIT(ctrl)) &&
			    pp->msi_irq[ctrl] > 0)
				enable_irq(pp->msi_irq[ctrl]);
		}
		pcie->drv_msi_disabled_mask = 0;
		if (pcie->rp_irq_disabled && pcie->rp_irq > 0) {
			enable_irq(pcie->rp_irq);
			pcie->rp_irq_disabled = false;
		}
		mutex_unlock(&pcie->rc_lock);
		return ret;
	}

	WRITE_ONCE(pci->cfg_access_disabled, true);
	smp_wmb();

	/*
	 * Gate non-suppressible RC clocks; "pipe" stays enabled via
	 * qcom_pcie_drv_clk_suppressible() to hold the PHY mux off XO.
	 */
	pcie->drv_clks_disabled_mask = 0;
	for (i = 0; i < res->num_clks && i < 32; i++) {
		if (!qcom_pcie_drv_clk_suppressible(res->clks[i].id)) {
			clk_disable_unprepare(res->clks[i].clk);
			pcie->drv_clks_disabled_mask |= BIT(i);
		}
	}

	list_for_each_entry(port, &pcie->ports, list)
		qcom_qmp_pcie_drv_suspend(port->phy);

	if (pcie->icc_mem)
		icc_set_bw(pcie->icc_mem, 0, 0);
	if (pcie->icc_cpu && !pcie->rc_icc_cpu_disabled) {
		if (!icc_disable(pcie->icc_cpu))
			pcie->rc_icc_cpu_disabled = true;
	}
	if (pcie->use_pm_opp)
		dev_pm_opp_set_opp(pci->dev, NULL);

	WRITE_ONCE(pcie->drv_suspended, true);
	pcie->drv_suspend_cnt++;
	if (READ_ONCE(drv_diag))
		dev_info(pci->dev, "RC0 DRV suspended (cnt=%lu clks=0x%x msi=0x%x)\n",
			 pcie->drv_suspend_cnt, pcie->drv_clks_disabled_mask,
			 pcie->drv_msi_disabled_mask);
	mutex_unlock(&pcie->rc_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_drv_suspend);

int qcom_pcie_rc_drv_resume(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);
	struct qcom_pcie_resources_2_7_0 *res;
	struct qcom_pcie_port *port, *resumed_port = NULL;
	struct dw_pcie *pci;
	struct dw_pcie_rp *pp;
	u32 val, enabled_clks_mask = 0;
	bool icc_cpu_enabled_here = false;
	bool icc_mem_set_here = false;
	int i, ret = 0, cmd_ret = 0;

	if (!pcie)
		return -ENODEV;

	pci = pcie->pci;
	pp = &pci->pp;
	res = &pcie->res.v2_7_0;

	mutex_lock(&pcie->rc_lock);
	if (!pcie->drv_suspended) {
		mutex_unlock(&pcie->rc_lock);
		return 0;
	}

	if (pcie->icc_cpu && pcie->rc_icc_cpu_disabled) {
		ret = icc_enable(pcie->icc_cpu);
		if (ret) {
			dev_err(pci->dev, "RC0 DRV resume icc_cpu enable failed: %d\n", ret);
			goto err_unlock;
		}
		pcie->rc_icc_cpu_disabled = false;
		icc_cpu_enabled_here = true;
	}
	if (pcie->icc_mem) {
		ret = icc_set_bw(pcie->icc_mem, 0, QCOM_PCIE_LINK_SPEED_TO_BW(2));
		if (ret) {
			dev_err(pci->dev, "RC0 DRV resume icc_mem vote failed: %d\n", ret);
			goto err_icc_cpu;
		}
		icc_mem_set_here = true;
	}

	list_for_each_entry(port, &pcie->ports, list) {
		ret = qcom_qmp_pcie_drv_resume(port->phy);
		if (ret) {
			dev_err(pci->dev, "RC0 DRV resume PHY failed: %d\n", ret);
			goto err_phy;
		}
		resumed_port = port;
	}

	/* Re-enable non-pipe clocks first, then pipe clock */
	for (i = 0; i < res->num_clks && i < 32; i++) {
		if (!(pcie->drv_clks_disabled_mask & BIT(i)))
			continue;
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe"))
			continue;
		ret = clk_prepare_enable(res->clks[i].clk);
		if (ret) {
			dev_err(pci->dev, "RC0 DRV resume clk %s failed: %d\n",
				res->clks[i].id, ret);
			goto err_clks;
		}
		pcie->drv_clks_disabled_mask &= ~BIT(i);
		enabled_clks_mask |= BIT(i);
	}
	for (i = 0; i < res->num_clks && i < 32; i++) {
		if (!(pcie->drv_clks_disabled_mask & BIT(i)))
			continue;
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe")) {
			ret = clk_prepare_enable(res->clks[i].clk);
			if (ret) {
				dev_err(pci->dev, "RC0 DRV resume pipe clk failed: %d\n", ret);
				goto err_clks;
			}
			pcie->drv_clks_disabled_mask &= ~BIT(i);
			enabled_clks_mask |= BIT(i);
		}
	}

	cmd_ret = qcom_pcie_drv_send_cmd(pci->dev, 0, QCOM_PCIE_DRV_CMD_DISABLE, 0);
	if (cmd_ret)
		dev_warn(pci->dev,
			 "RC0 DRV_DISABLE command failed (%d); clocks active, reopening RC0\n",
			 cmd_ret);

	/* 4.19/5.15 order: unconditionally ungate PARF_CLKREQ_OVERRIDE after DRV_DISABLE */
	val = readl_relaxed(pcie->parf + PARF_CLKREQ_OVERRIDE);
	val &= ~(PARF_CLKREQ_IN_ENABLE | PARF_CLKREQ_IN_VALUE);
	writel_relaxed(val, pcie->parf + PARF_CLKREQ_OVERRIDE);
	wmb();

	/*
	 * Confirm link is active via raw DBI before clearing
	 * cfg_access_disabled and reopening MSI or endpoint BAR0.
	 */
	{
		bool link_up = false;

		ret = read_poll_timeout(qcom_pcie_link_up_raw, link_up, link_up,
					500, 50000, false, pci);
		if (ret) {
			dev_err(pci->dev,
				"RC0 DRV resume link inactive after CLKREQ ungate (cmd_ret=%d pm_stts=0x%08x clkreq_ovr=0x%x)\n",
				cmd_ret,
				readl_relaxed(pcie->parf + PARF_PM_STTS),
				readl_relaxed(pcie->parf + PARF_CLKREQ_OVERRIDE));
			goto err_clks;
		}
	}

	WRITE_ONCE(pci->cfg_access_disabled, false);
	smp_wmb();

	if (pp->has_msi_ctrl)
		dw_pcie_msi_init(pp);

	qcom_pcie_icc_opp_update(pcie);
	WRITE_ONCE(pcie->drv_suspended, false);
	if (READ_ONCE(drv_diag) || cmd_ret)
		dev_info(pci->dev, "RC0 DRV resumed (cmd_ret=%d clkreq_ovr=0x%x)\n",
			 cmd_ret, readl_relaxed(pcie->parf + PARF_CLKREQ_OVERRIDE));
	mutex_unlock(&pcie->rc_lock);
	return 0;

err_clks:
	/* Gate back any clocks enabled during this failed resume (pipe first) */
	for (i = 0; i < res->num_clks && i < 32; i++) {
		if (!(enabled_clks_mask & BIT(i)))
			continue;
		if (res->clks[i].id && !strcmp(res->clks[i].id, "pipe")) {
			clk_disable_unprepare(res->clks[i].clk);
			pcie->drv_clks_disabled_mask |= BIT(i);
			enabled_clks_mask &= ~BIT(i);
		}
	}
	for (i = 0; i < res->num_clks && i < 32; i++) {
		if (!(enabled_clks_mask & BIT(i)))
			continue;
		clk_disable_unprepare(res->clks[i].clk);
		pcie->drv_clks_disabled_mask |= BIT(i);
	}
err_phy:
	if (resumed_port) {
		list_for_each_entry(port, &pcie->ports, list) {
			qcom_qmp_pcie_drv_suspend(port->phy);
			if (port == resumed_port)
				break;
		}
	}
	if (icc_mem_set_here)
		icc_set_bw(pcie->icc_mem, 0, 0);
err_icc_cpu:
	if (icc_cpu_enabled_here && !icc_disable(pcie->icc_cpu))
		pcie->rc_icc_cpu_disabled = true;
err_unlock:
	dev_err(pci->dev,
		"RC0 DRV resume aborted before register/config reopen (ret=%d clks_mask=0x%x)\n",
		ret, pcie->drv_clks_disabled_mask);
	mutex_unlock(&pcie->rc_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_drv_resume);

void qcom_pcie_rc_drv_enable_irqs(struct pci_dev *ep_pdev)
{
	struct qcom_pcie *pcie = qcom_pcie_from_ep(ep_pdev);
	struct dw_pcie_rp *pp;
	unsigned int ctrl;

	if (!pcie)
		return;

	pp = &pcie->pci->pp;
	mutex_lock(&pcie->rc_lock);
	for (ctrl = 0; ctrl < MAX_MSI_CTRLS; ctrl++) {
		if ((pcie->drv_msi_disabled_mask & BIT(ctrl)) && pp->msi_irq[ctrl] > 0)
			enable_irq(pp->msi_irq[ctrl]);
	}
	pcie->drv_msi_disabled_mask = 0;

	if (pcie->rp_irq_disabled && pcie->rp_irq > 0) {
		enable_irq(pcie->rp_irq);
		pcie->rp_irq_disabled = false;
	}
	mutex_unlock(&pcie->rc_lock);
}
EXPORT_SYMBOL_GPL(qcom_pcie_rc_drv_enable_irqs);

static int __init qcom_pcie_driver_init(void)
{
	int ret;

	ret = platform_driver_register(&qcom_pcie_driver);
	if (ret)
		return ret;

	ret = register_rpmsg_driver(&qcom_pcie_drv_rpmsg_driver);
	if (ret)
		pr_warn("qcom-pcie: pcie_drv rpmsg register failed: %d\n", ret);

	return 0;
}
device_initcall(qcom_pcie_driver_init);
