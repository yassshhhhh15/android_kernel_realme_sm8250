// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2019-2020 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/msi.h>
#include <linux/pci.h>
#include <linux/pm_domain.h>
#include <linux/qcom_pcie_rc.h>
#include <linux/suspend.h>
#include <linux/of.h>
#include <linux/time.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "pci.h"
#include "core.h"
#include "hif.h"
#include "mhi.h"
#include "debug.h"
#include "pcic.h"
#include "qmi.h"

#define ATH11K_PCI_BAR_NUM		0
#define ATH11K_PCI_DMA_MASK		36
#define ATH11K_PCI_COHERENT_DMA_MASK	32

#define TCSR_SOC_HW_VERSION		0x0224
#define TCSR_SOC_HW_VERSION_MAJOR_MASK	GENMASK(11, 8)
#define TCSR_SOC_HW_VERSION_MINOR_MASK	GENMASK(7, 0)

#define QCA6390_DEVICE_ID		0x1101
#define QCN9074_DEVICE_ID		0x1104
#define WCN6855_DEVICE_ID		0x1103

#define TCSR_SOC_HW_SUB_VER	0x1910010

static const struct pci_device_id ath11k_pci_id_table[] = {
	{ PCI_VDEVICE(QCOM, QCA6390_DEVICE_ID) },
	{ PCI_VDEVICE(QCOM, WCN6855_DEVICE_ID) },
	{ PCI_VDEVICE(QCOM, QCN9074_DEVICE_ID) },
	{}
};

MODULE_DEVICE_TABLE(pci, ath11k_pci_id_table);

static int ath11k_pci_bus_wake_up(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	if (unlikely(test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags)))
		return -EHOSTDOWN;

	return mhi_device_get_sync(ab_pci->mhi_ctrl->mhi_dev);
}

static void ath11k_pci_bus_release(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	/* Always balance a successful mhi_device_get_sync(). */
	mhi_device_put(ab_pci->mhi_ctrl->mhi_dev);
}

static u32 ath11k_pci_get_window_start(struct ath11k_base *ab, u32 offset)
{
	if (!ab->hw_params.static_window_map)
		return ATH11K_PCI_WINDOW_START;

	if ((offset ^ HAL_SEQ_WCSS_UMAC_OFFSET) < ATH11K_PCI_WINDOW_RANGE_MASK)
		/* if offset lies within DP register range, use 3rd window */
		return 3 * ATH11K_PCI_WINDOW_START;
	else if ((offset ^ HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(ab)) <
		 ATH11K_PCI_WINDOW_RANGE_MASK)
		 /* if offset lies within CE register range, use 2nd window */
		return 2 * ATH11K_PCI_WINDOW_START;
	else
		return ATH11K_PCI_WINDOW_START;
}

static inline void ath11k_pci_select_window(struct ath11k_pci *ab_pci, u32 offset)
{
	struct ath11k_base *ab = ab_pci->ab;

	u32 window = FIELD_GET(ATH11K_PCI_WINDOW_VALUE_MASK, offset);

	lockdep_assert_held(&ab_pci->window_lock);

	if (window != ab_pci->register_window) {
		iowrite32(ATH11K_PCI_WINDOW_ENABLE_BIT | window,
			  ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
		ioread32(ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
		ab_pci->register_window = window;
	}
}

static void
ath11k_pci_window_write32(struct ath11k_base *ab, u32 offset, u32 value)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	u32 window_start;

	guard(rcu)();
	if (unlikely(test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags)))
		return;

	window_start = ath11k_pci_get_window_start(ab, offset);

	if (window_start == ATH11K_PCI_WINDOW_START) {
		spin_lock_bh(&ab_pci->window_lock);
		ath11k_pci_select_window(ab_pci, offset);
		iowrite32(value, ab->mem + window_start +
			  (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
		spin_unlock_bh(&ab_pci->window_lock);
	} else {
		iowrite32(value, ab->mem + window_start +
			  (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
	}
}

static u32 ath11k_pci_window_read32(struct ath11k_base *ab, u32 offset)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	u32 window_start, val;

	guard(rcu)();
	if (unlikely(test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags)))
		return 0xffffffffU;

	window_start = ath11k_pci_get_window_start(ab, offset);

	if (window_start == ATH11K_PCI_WINDOW_START) {
		spin_lock_bh(&ab_pci->window_lock);
		ath11k_pci_select_window(ab_pci, offset);
		val = ioread32(ab->mem + window_start +
			       (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
		spin_unlock_bh(&ab_pci->window_lock);
	} else {
		val = ioread32(ab->mem + window_start +
			       (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
	}

	return val;
}

int ath11k_pci_get_msi_irq(struct ath11k_base *ab, unsigned int vector)
{
	struct pci_dev *pci_dev = to_pci_dev(ab->dev);

	return pci_irq_vector(pci_dev, vector);
}

static const struct ath11k_pci_ops ath11k_pci_ops_qca6390 = {
	.wakeup = ath11k_pci_bus_wake_up,
	.release = ath11k_pci_bus_release,
	.get_msi_irq = ath11k_pci_get_msi_irq,
	.window_write32 = ath11k_pci_window_write32,
	.window_read32 = ath11k_pci_window_read32,
};

static const struct ath11k_pci_ops ath11k_pci_ops_qcn9074 = {
	.wakeup = NULL,
	.release = NULL,
	.get_msi_irq = ath11k_pci_get_msi_irq,
	.window_write32 = ath11k_pci_window_write32,
	.window_read32 = ath11k_pci_window_read32,
};

static const struct ath11k_msi_config msi_config_one_msi = {
	.total_vectors = 1,
	.total_users = 4,
	.users = (struct ath11k_msi_user[]) {
		{ .name = "MHI", .num_vectors = 3, .base_vector = 0 },
		{ .name = "CE", .num_vectors = 1, .base_vector = 0 },
		{ .name = "WAKE", .num_vectors = 1, .base_vector = 0 },
		{ .name = "DP", .num_vectors = 1, .base_vector = 0 },
	},
};

static inline void ath11k_pci_select_static_window(struct ath11k_pci *ab_pci)
{
	u32 umac_window;
	u32 ce_window;
	u32 window;

	guard(rcu)();
	if (test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab_pci->ab->dev_flags))
		return;

	umac_window = FIELD_GET(ATH11K_PCI_WINDOW_VALUE_MASK, HAL_SEQ_WCSS_UMAC_OFFSET);
	ce_window = FIELD_GET(ATH11K_PCI_WINDOW_VALUE_MASK, HAL_CE_WFSS_CE_REG_BASE);
	window = (umac_window << 12) | (ce_window << 6);

	iowrite32(ATH11K_PCI_WINDOW_ENABLE_BIT | window,
		  ab_pci->ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
}

static void ath11k_pci_restore_window(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	guard(rcu)();
	if (test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags))
		return;

	spin_lock_bh(&ab_pci->window_lock);

	iowrite32(ATH11K_PCI_WINDOW_ENABLE_BIT | ab_pci->register_window,
		  ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
	ioread32(ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);

	spin_unlock_bh(&ab_pci->window_lock);
}

static void ath11k_pci_soc_global_reset(struct ath11k_base *ab)
{
	u32 val, delay;

	val = ath11k_pcic_read32(ab, PCIE_SOC_GLOBAL_RESET);

	val |= PCIE_SOC_GLOBAL_RESET_V;

	ath11k_pcic_write32(ab, PCIE_SOC_GLOBAL_RESET, val);
	/* Flush the posted write to the device */
	ath11k_pcic_read32(ab, PCIE_SOC_GLOBAL_RESET);

	/* TODO: exact time to sleep is uncertain */
	delay = 10;
	mdelay(delay);

	/* Need to toggle V bit back otherwise stuck in reset status */
	val &= ~PCIE_SOC_GLOBAL_RESET_V;

	ath11k_pcic_write32(ab, PCIE_SOC_GLOBAL_RESET, val);
	/* Flush the posted write to the device */
	ath11k_pcic_read32(ab, PCIE_SOC_GLOBAL_RESET);

	mdelay(delay);

	val = ath11k_pcic_read32(ab, PCIE_SOC_GLOBAL_RESET);
	if (val == 0xffffffff)
		ath11k_warn(ab, "link down error during global reset\n");

	/* Restore window register as its content is cleared during
	 * hardware global reset, such that it aligns with host cache.
	 */
	ath11k_pci_restore_window(ab);
}

static void ath11k_pci_clear_dbg_registers(struct ath11k_base *ab)
{
	u32 val;

	/* read cookie */
	val = ath11k_pcic_read32(ab, PCIE_Q6_COOKIE_ADDR);
	ath11k_dbg(ab, ATH11K_DBG_PCI, "pcie_q6_cookie_addr 0x%x\n", val);

	val = ath11k_pcic_read32(ab, WLAON_WARM_SW_ENTRY);
	ath11k_dbg(ab, ATH11K_DBG_PCI, "wlaon_warm_sw_entry 0x%x\n", val);

	/* TODO: exact time to sleep is uncertain */
	mdelay(10);

	/* write 0 to WLAON_WARM_SW_ENTRY to prevent Q6 from
	 * continuing warm path and entering dead loop.
	 */
	ath11k_pcic_write32(ab, WLAON_WARM_SW_ENTRY, 0);
	mdelay(10);

	val = ath11k_pcic_read32(ab, WLAON_WARM_SW_ENTRY);
	ath11k_dbg(ab, ATH11K_DBG_PCI, "wlaon_warm_sw_entry 0x%x\n", val);

	/* A read clear register. clear the register to prevent
	 * Q6 from entering wrong code path.
	 */
	val = ath11k_pcic_read32(ab, WLAON_SOC_RESET_CAUSE_REG);
	ath11k_dbg(ab, ATH11K_DBG_PCI, "soc reset cause %d\n", val);
}

static int ath11k_pci_set_link_reg(struct ath11k_base *ab,
				   u32 offset, u32 value, u32 mask)
{
	u32 v;
	int i;

	v = ath11k_pcic_read32(ab, offset);
	if ((v & mask) == value)
		return 0;

	for (i = 0; i < 10; i++) {
		ath11k_pcic_write32(ab, offset, (v & ~mask) | value);

		v = ath11k_pcic_read32(ab, offset);
		if ((v & mask) == value)
			return 0;

		mdelay(2);
	}

	ath11k_warn(ab, "failed to set pcie link register 0x%08x: 0x%08x != 0x%08x\n",
		    offset, v & mask, value);

	return -ETIMEDOUT;
}

static int ath11k_pci_fix_l1ss(struct ath11k_base *ab)
{
	int ret;

	ret = ath11k_pci_set_link_reg(ab,
				      PCIE_QSERDES_COM_SYSCLK_EN_SEL_REG(ab),
				      PCIE_QSERDES_COM_SYSCLK_EN_SEL_VAL,
				      PCIE_QSERDES_COM_SYSCLK_EN_SEL_MSK);
	if (ret) {
		ath11k_warn(ab, "failed to set sysclk: %d\n", ret);
		return ret;
	}

	ret = ath11k_pci_set_link_reg(ab,
				      PCIE_PCS_OSC_DTCT_CONFIG1_REG(ab),
				      PCIE_PCS_OSC_DTCT_CONFIG1_VAL,
				      PCIE_PCS_OSC_DTCT_CONFIG_MSK);
	if (ret) {
		ath11k_warn(ab, "failed to set dtct config1 error: %d\n", ret);
		return ret;
	}

	ret = ath11k_pci_set_link_reg(ab,
				      PCIE_PCS_OSC_DTCT_CONFIG2_REG(ab),
				      PCIE_PCS_OSC_DTCT_CONFIG2_VAL,
				      PCIE_PCS_OSC_DTCT_CONFIG_MSK);
	if (ret) {
		ath11k_warn(ab, "failed to set dtct config2: %d\n", ret);
		return ret;
	}

	ret = ath11k_pci_set_link_reg(ab,
				      PCIE_PCS_OSC_DTCT_CONFIG4_REG(ab),
				      PCIE_PCS_OSC_DTCT_CONFIG4_VAL,
				      PCIE_PCS_OSC_DTCT_CONFIG_MSK);
	if (ret) {
		ath11k_warn(ab, "failed to set dtct config4: %d\n", ret);
		return ret;
	}

	return 0;
}

static void ath11k_pci_enable_ltssm(struct ath11k_base *ab)
{
	u32 val;
	int i;

	val = ath11k_pcic_read32(ab, PCIE_PCIE_PARF_LTSSM);

	/* PCIE link seems very unstable after the Hot Reset*/
	for (i = 0; val != PARM_LTSSM_VALUE && i < 5; i++) {
		if (val == 0xffffffff)
			mdelay(5);

		ath11k_pcic_write32(ab, PCIE_PCIE_PARF_LTSSM, PARM_LTSSM_VALUE);
		val = ath11k_pcic_read32(ab, PCIE_PCIE_PARF_LTSSM);
	}

	ath11k_dbg(ab, ATH11K_DBG_PCI, "ltssm 0x%x\n", val);

	val = ath11k_pcic_read32(ab, GCC_GCC_PCIE_HOT_RST);
	val |= GCC_GCC_PCIE_HOT_RST_VAL;
	ath11k_pcic_write32(ab, GCC_GCC_PCIE_HOT_RST, val);
	val = ath11k_pcic_read32(ab, GCC_GCC_PCIE_HOT_RST);

	ath11k_dbg(ab, ATH11K_DBG_PCI, "pcie_hot_rst 0x%x\n", val);

	mdelay(5);
}

static void ath11k_pci_clear_all_intrs(struct ath11k_base *ab)
{
	/* This is a WAR for PCIE Hotreset.
	 * When target receive Hotreset, but will set the interrupt.
	 * So when download SBL again, SBL will open Interrupt and
	 * receive it, and crash immediately.
	 */
	ath11k_pcic_write32(ab, PCIE_PCIE_INT_ALL_CLEAR, PCIE_INT_CLEAR_ALL);
}

static void ath11k_pci_set_wlaon_pwr_ctrl(struct ath11k_base *ab)
{
	u32 val;

	val = ath11k_pcic_read32(ab, WLAON_QFPROM_PWR_CTRL_REG);
	val &= ~QFPROM_PWR_CTRL_VDD4BLOW_MASK;
	ath11k_pcic_write32(ab, WLAON_QFPROM_PWR_CTRL_REG, val);
}

static void ath11k_pci_force_wake(struct ath11k_base *ab)
{
	ath11k_pcic_write32(ab, PCIE_SOC_WAKE_PCIE_LOCAL_REG, 1);
	mdelay(5);
}

static void ath11k_pci_sw_reset(struct ath11k_base *ab, bool power_on)
{
	if (power_on && of_machine_is_compatible("qcom,sm8250"))
		msleep(20);
	else
		mdelay(100);

	if (power_on) {
		ath11k_pci_enable_ltssm(ab);
		ath11k_pci_clear_all_intrs(ab);
		ath11k_pci_set_wlaon_pwr_ctrl(ab);
		if (ab->hw_params.fix_l1ss)
			ath11k_pci_fix_l1ss(ab);
	}

	ath11k_mhi_clear_vector(ab);
	ath11k_pci_clear_dbg_registers(ab);
	ath11k_pci_soc_global_reset(ab);
	ath11k_mhi_set_mhictrl_reset(ab);
}

static void ath11k_pci_init_qmi_ce_config(struct ath11k_base *ab)
{
	struct ath11k_qmi_ce_cfg *cfg = &ab->qmi.ce_cfg;

	cfg->tgt_ce = ab->hw_params.target_ce_config;
	cfg->tgt_ce_len = ab->hw_params.target_ce_count;

	cfg->svc_to_ce_map = ab->hw_params.svc_to_ce_map;
	cfg->svc_to_ce_map_len = ab->hw_params.svc_to_ce_map_len;
	ab->qmi.service_ins_id = ab->hw_params.qmi_service_ins_id;

	ath11k_ce_get_shadow_config(ab, &cfg->shadow_reg_v2,
				    &cfg->shadow_reg_v2_len);
}

static void ath11k_pci_msi_config(struct ath11k_pci *ab_pci, bool enable)
{
	struct pci_dev *dev = ab_pci->pdev;
	u16 control;

	pci_read_config_word(dev, dev->msi_cap + PCI_MSI_FLAGS, &control);

	if (enable)
		control |= PCI_MSI_FLAGS_ENABLE;
	else
		control &= ~PCI_MSI_FLAGS_ENABLE;

	pci_write_config_word(dev, dev->msi_cap + PCI_MSI_FLAGS, control);
}

static void ath11k_pci_msi_enable(struct ath11k_pci *ab_pci)
{
	ath11k_pci_msi_config(ab_pci, true);
}

static void ath11k_pci_msi_disable(struct ath11k_pci *ab_pci)
{
	ath11k_pci_msi_config(ab_pci, false);
}

static int ath11k_pci_alloc_msi(struct ath11k_pci *ab_pci)
{
	struct ath11k_base *ab = ab_pci->ab;
	const struct ath11k_msi_config *msi_config = ab->pci.msi.config;
	struct pci_dev *pci_dev = ab_pci->pdev;
	struct msi_desc *msi_desc;
	int num_vectors;
	int ret;

	num_vectors = pci_alloc_irq_vectors(pci_dev,
					    msi_config->total_vectors,
					    msi_config->total_vectors,
					    PCI_IRQ_MSI);
	if (num_vectors == msi_config->total_vectors) {
		set_bit(ATH11K_FLAG_MULTI_MSI_VECTORS, &ab->dev_flags);
	} else {
		num_vectors = pci_alloc_irq_vectors(ab_pci->pdev,
						    1,
						    1,
						    PCI_IRQ_MSI);
		if (num_vectors < 0) {
			ret = -EINVAL;
			goto reset_msi_config;
		}
		clear_bit(ATH11K_FLAG_MULTI_MSI_VECTORS, &ab->dev_flags);
		ab->pci.msi.config = &msi_config_one_msi;
		ath11k_dbg(ab, ATH11K_DBG_PCI, "request one msi vector\n");
	}
	ath11k_info(ab, "MSI vectors: %d\n", num_vectors);

	ath11k_pci_msi_disable(ab_pci);

	msi_desc = irq_get_msi_desc(ab_pci->pdev->irq);
	if (!msi_desc) {
		ath11k_err(ab, "msi_desc is NULL!\n");
		ret = -EINVAL;
		goto free_msi_vector;
	}

	ab->pci.msi.ep_base_data = msi_desc->msg.data;

	pci_read_config_dword(pci_dev, pci_dev->msi_cap + PCI_MSI_ADDRESS_LO,
			      &ab->pci.msi.addr_lo);

	if (msi_desc->pci.msi_attrib.is_64) {
		pci_read_config_dword(pci_dev, pci_dev->msi_cap + PCI_MSI_ADDRESS_HI,
				      &ab->pci.msi.addr_hi);
	} else {
		ab->pci.msi.addr_hi = 0;
	}

	ath11k_dbg(ab, ATH11K_DBG_PCI, "msi base data is %d\n", ab->pci.msi.ep_base_data);

	return 0;

free_msi_vector:
	pci_free_irq_vectors(ab_pci->pdev);

reset_msi_config:
	return ret;
}

static void ath11k_pci_free_msi(struct ath11k_pci *ab_pci)
{
	pci_free_irq_vectors(ab_pci->pdev);
}

static int ath11k_pci_config_msi_data(struct ath11k_pci *ab_pci)
{
	struct msi_desc *msi_desc;

	msi_desc = irq_get_msi_desc(ab_pci->pdev->irq);
	if (!msi_desc) {
		ath11k_err(ab_pci->ab, "msi_desc is NULL!\n");
		pci_free_irq_vectors(ab_pci->pdev);
		return -EINVAL;
	}

	ab_pci->ab->pci.msi.ep_base_data = msi_desc->msg.data;

	ath11k_dbg(ab_pci->ab, ATH11K_DBG_PCI, "after request_irq msi_ep_base_data %d\n",
		   ab_pci->ab->pci.msi.ep_base_data);

	return 0;
}

static int ath11k_pci_claim(struct ath11k_pci *ab_pci, struct pci_dev *pdev)
{
	struct ath11k_base *ab = ab_pci->ab;
	u16 device_id;
	int ret = 0;

	pci_read_config_word(pdev, PCI_DEVICE_ID, &device_id);
	if (device_id != ab_pci->dev_id)  {
		ath11k_err(ab, "pci device id mismatch: 0x%x 0x%x\n",
			   device_id, ab_pci->dev_id);
		ret = -EIO;
		goto out;
	}

	ret = pci_assign_resource(pdev, ATH11K_PCI_BAR_NUM);
	if (ret) {
		ath11k_err(ab, "failed to assign pci resource: %d\n", ret);
		goto out;
	}

	ret = pci_enable_device(pdev);
	if (ret) {
		ath11k_err(ab, "failed to enable pci device: %d\n", ret);
		goto out;
	}

	ret = pci_request_region(pdev, ATH11K_PCI_BAR_NUM, "ath11k_pci");
	if (ret) {
		ath11k_err(ab, "failed to request pci region: %d\n", ret);
		goto disable_device;
	}

	ret = dma_set_mask(&pdev->dev,
			   DMA_BIT_MASK(ATH11K_PCI_DMA_MASK));
	if (ret) {
		ath11k_err(ab, "failed to set pci dma mask to %d: %d\n",
			   ATH11K_PCI_DMA_MASK, ret);
		goto release_region;
	}

	ab_pci->dma_mask = DMA_BIT_MASK(ATH11K_PCI_DMA_MASK);

	ret = dma_set_coherent_mask(&pdev->dev,
				    DMA_BIT_MASK(ATH11K_PCI_COHERENT_DMA_MASK));
	if (ret) {
		ath11k_err(ab, "failed to set pci coherent dma mask to %d: %d\n",
			   ATH11K_PCI_COHERENT_DMA_MASK, ret);
		goto release_region;
	}

	pci_set_master(pdev);

	ab->mem_len = pci_resource_len(pdev, ATH11K_PCI_BAR_NUM);
	ab->mem = pci_iomap(pdev, ATH11K_PCI_BAR_NUM, 0);
	if (!ab->mem) {
		ath11k_err(ab, "failed to map pci bar %d\n", ATH11K_PCI_BAR_NUM);
		ret = -EIO;
		goto release_region;
	}

	ab->mem_ce = ab->mem;

	ath11k_dbg(ab, ATH11K_DBG_BOOT, "pci_mem 0x%p\n", ab->mem);
	return 0;

release_region:
	pci_release_region(pdev, ATH11K_PCI_BAR_NUM);
disable_device:
	pci_disable_device(pdev);
out:
	return ret;
}

static void ath11k_pci_free_region(struct ath11k_pci *ab_pci)
{
	struct ath11k_base *ab = ab_pci->ab;
	struct pci_dev *pci_dev = ab_pci->pdev;

	pci_iounmap(pci_dev, ab->mem);
	ab->mem = NULL;
	pci_release_region(pci_dev, ATH11K_PCI_BAR_NUM);
	if (pci_is_enabled(pci_dev))
		pci_disable_device(pci_dev);
}

static void ath11k_pci_clear_l1ss(struct pci_dev *pdev)
{
	int pos;
	u32 val;

	if (!pdev)
		return;

	pos = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_L1SS);
	if (!pos)
		return;

	if (pci_read_config_dword(pdev, pos + PCI_L1SS_CTL1, &val))
		return;

	if (val & PCI_L1SS_CTL1_L1SS_MASK) {
		val &= ~PCI_L1SS_CTL1_L1SS_MASK;
		pci_write_config_dword(pdev, pos + PCI_L1SS_CTL1, val);
	}
}

static bool sm8250_aspm_l1ss = true;
module_param(sm8250_aspm_l1ss, bool, 0644);
MODULE_PARM_DESC(sm8250_aspm_l1ss,
		 "On SM8250 QCA6390 keep PCIe ASPM L1/L1SS enabled and disable only L0s (default Y)");

static void ath11k_pci_aspm_disable(struct ath11k_pci *ab_pci)
{
	struct ath11k_base *ab = ab_pci->ab;

	pcie_capability_read_word(ab_pci->pdev, PCI_EXP_LNKCTL,
				  &ab_pci->link_ctl);

	ath11k_dbg(ab, ATH11K_DBG_PCI, "link_ctl 0x%04x L0s %d L1 %d\n",
		   ab_pci->link_ctl,
		   u16_get_bits(ab_pci->link_ctl, PCI_EXP_LNKCTL_ASPM_L0S),
		   u16_get_bits(ab_pci->link_ctl, PCI_EXP_LNKCTL_ASPM_L1));

	/* disable L0s and L1 during firmware boot */
	pcie_capability_clear_word(ab_pci->pdev, PCI_EXP_LNKCTL,
				   PCI_EXP_LNKCTL_ASPMC);

	if (of_machine_is_compatible("qcom,sm8250")) {
		if (READ_ONCE(sm8250_aspm_l1ss)) {
			pci_disable_link_state(ab_pci->pdev, PCIE_LINK_STATE_L0S);
			ab_pci->link_ctl &= ~PCI_EXP_LNKCTL_ASPM_L0S;
		} else {
			struct pci_dev *bridge = ab_pci->pdev->bus ?
						 ab_pci->pdev->bus->self : NULL;

			pci_disable_link_state(ab_pci->pdev, PCIE_LINK_STATE_ALL);
			ath11k_pci_clear_l1ss(ab_pci->pdev);
			ath11k_pci_clear_l1ss(bridge);
		}
	}

	set_bit(ATH11K_PCI_ASPM_RESTORE, &ab_pci->flags);
}

static void ath11k_pci_aspm_restore(struct ath11k_pci *ab_pci)
{
	u16 aspm_val;

	if (of_machine_is_compatible("qcom,sm8250") && !READ_ONCE(sm8250_aspm_l1ss)) {
		clear_bit(ATH11K_PCI_ASPM_RESTORE, &ab_pci->flags);
		return;
	}

	if (test_and_clear_bit(ATH11K_PCI_ASPM_RESTORE, &ab_pci->flags)) {
		aspm_val = ab_pci->link_ctl & PCI_EXP_LNKCTL_ASPMC;
		if (of_machine_is_compatible("qcom,sm8250"))
			aspm_val &= ~PCI_EXP_LNKCTL_ASPM_L0S;
		pcie_capability_clear_and_set_word(ab_pci->pdev, PCI_EXP_LNKCTL,
						   PCI_EXP_LNKCTL_ASPMC,
						   aspm_val);
		if (of_machine_is_compatible("qcom,sm8250") &&
		    READ_ONCE(sm8250_aspm_l1ss))
			pci_enable_link_state(ab_pci->pdev,
					      PCIE_LINK_STATE_ALL & ~PCIE_LINK_STATE_L0S);
	}
}

#ifdef CONFIG_DEV_COREDUMP
static int ath11k_pci_coredump_calculate_size(struct ath11k_base *ab, u32 *dump_seg_sz)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	struct mhi_controller *mhi_ctrl = ab_pci->mhi_ctrl;
	struct image_info *rddm_img, *fw_img;
	struct ath11k_tlv_dump_data *dump_tlv;
	enum ath11k_fw_crash_dump_type mem_type;
	u32 len = 0, rddm_tlv_sz = 0, paging_tlv_sz = 0;
	struct ath11k_dump_file_data *file_data;
	int i;

	rddm_img = mhi_ctrl->rddm_image;
	if (!rddm_img) {
		ath11k_err(ab, "No RDDM dump found\n");
		return 0;
	}

	fw_img = mhi_ctrl->fbc_image;

	for (i = 0; i < fw_img->entries ; i++) {
		if (!fw_img->mhi_buf[i].buf)
			continue;

		paging_tlv_sz += fw_img->mhi_buf[i].len;
	}
	dump_seg_sz[FW_CRASH_DUMP_PAGING_DATA] = paging_tlv_sz;

	for (i = 0; i < rddm_img->entries; i++) {
		if (!rddm_img->mhi_buf[i].buf)
			continue;

		rddm_tlv_sz += rddm_img->mhi_buf[i].len;
	}
	dump_seg_sz[FW_CRASH_DUMP_RDDM_DATA] = rddm_tlv_sz;

	for (i = 0; i < ab->qmi.mem_seg_count; i++) {
		mem_type = ath11k_coredump_get_dump_type(ab->qmi.target_mem[i].type);

		if (mem_type == FW_CRASH_DUMP_NONE)
			continue;

		if (mem_type == FW_CRASH_DUMP_TYPE_MAX) {
			ath11k_dbg(ab, ATH11K_DBG_PCI,
				   "target mem region type %d not supported",
				   ab->qmi.target_mem[i].type);
			continue;
		}

		if (!ab->qmi.target_mem[i].anyaddr)
			continue;

		dump_seg_sz[mem_type] += ab->qmi.target_mem[i].size;
	}

	for (i = 0; i < FW_CRASH_DUMP_TYPE_MAX; i++) {
		if (!dump_seg_sz[i])
			continue;

		len += sizeof(*dump_tlv) + dump_seg_sz[i];
	}

	if (len)
		len += sizeof(*file_data);

	return len;
}

#define ATH11K_MAX_RDDM_TABLE_SIZE	6
#define ATH11K_MAX_SFR_LEN		2048

struct ath11k_rddm_table_info {
	u64 base_address;
	u64 actual_phys_address;
	u64 size;
	char description[20];
	char file_name[20];
};

struct ath11k_rddm_header {
	u32 version;
	u32 header_size;
	struct ath11k_rddm_table_info table_info[ATH11K_MAX_RDDM_TABLE_SIZE];
};

static void ath11k_pci_dump_q6_sfr(struct ath11k_base *ab,
				   struct image_info *rddm_img)
{
	struct mhi_buf *mhi_buf;
	struct ath11k_rddm_header *hdr;
	u32 data_entries, table_size, n, seg_idx = 0;
	u64 seg_off, rem_seg_len, skip_len, copy_len, copied = 0;
	bool found = false;

	if (!rddm_img || !rddm_img->mhi_buf || rddm_img->entries < 2) {
		ath11k_warn(ab, "Q6-SFR skip: invalid rddm_image entries=%d\n",
			    rddm_img ? rddm_img->entries : -1);
		return;
	}

	/* Last entry in rddm_img is the BHIe vector table; data is 0..entries-2. */
	data_entries = (u32)(rddm_img->entries - 1);
	mhi_buf = rddm_img->mhi_buf;
	if (!mhi_buf[0].buf || mhi_buf[0].len < 8) {
		ath11k_warn(ab, "Q6-SFR skip: seg0 invalid len=%zu\n",
			    mhi_buf[0].len);
		return;
	}

	hdr = (struct ath11k_rddm_header *)mhi_buf[0].buf;
	if (hdr->header_size < 8 ||
	    hdr->header_size > sizeof(*hdr) ||
	    hdr->header_size > mhi_buf[0].len) {
		ath11k_warn(ab, "Q6-SFR invalid rddm_header: ver=0x%x hdr_sz=%u seg0_len=%zu\n",
			    hdr->version, hdr->header_size, mhi_buf[0].len);
		return;
	}

	table_size = (hdr->header_size - 8) / sizeof(struct ath11k_rddm_table_info);
	if (!table_size || table_size > ATH11K_MAX_RDDM_TABLE_SIZE) {
		ath11k_warn(ab, "Q6-SFR invalid table_size=%u hdr_sz=%u\n",
			    table_size, hdr->header_size);
		return;
	}

	seg_off = hdr->header_size;
	rem_seg_len = mhi_buf[0].len - hdr->header_size;

	for (n = 0; n < table_size; n++) {
		struct ath11k_rddm_table_info *ti = &hdr->table_info[n];
		size_t fn_len = strnlen(ti->file_name, sizeof(ti->file_name));

		if (fn_len == strlen("Q6-SFR.bin") &&
		    !strncmp(ti->file_name, "Q6-SFR.bin", fn_len)) {
			u8 *sfr_buf;
			u32 out_len;

			found = true;
			if (!ti->size) {
				ath11k_warn(ab, "Q6-SFR.bin is empty\n");
				return;
			}

			copy_len = min_t(u64, ti->size, ATH11K_MAX_SFR_LEN);
			sfr_buf = kzalloc(copy_len + 1, GFP_KERNEL);
			if (!sfr_buf)
				return;

			while (copied < copy_len) {
				u64 chunk;

				while (!rem_seg_len) {
					seg_idx++;
					if (seg_idx >= data_entries ||
					    !mhi_buf[seg_idx].buf) {
						ath11k_warn(ab, "Q6-SFR truncated at seg=%u/%u copied=%llu/%llu\n",
							    seg_idx, data_entries,
							    copied, copy_len);
						goto emit_sfr;
					}
					seg_off = 0;
					rem_seg_len = mhi_buf[seg_idx].len;
				}
				chunk = min_t(u64, copy_len - copied, rem_seg_len);
				memcpy(sfr_buf + copied,
				       (u8 *)mhi_buf[seg_idx].buf + seg_off,
				       chunk);
				copied += chunk;
				seg_off += chunk;
				rem_seg_len -= chunk;
			}
emit_sfr:
			for (out_len = 0; out_len < copied; out_len++) {
				u8 c = sfr_buf[out_len];

				if (c == '\0')
					break;
				if (c < 0x20 || c > 0x7e)
					sfr_buf[out_len] = ' ';
			}
			sfr_buf[out_len] = '\0';
			ath11k_err(ab, "Q6-SFR (file_sz=%llu copied=%llu): %s\n",
				   ti->size, copied, sfr_buf);
			kfree(sfr_buf);
			return;
		}

		skip_len = ti->size;
		while (skip_len) {
			u64 step;

			while (!rem_seg_len) {
				seg_idx++;
				if (seg_idx >= data_entries ||
				    !mhi_buf[seg_idx].buf) {
					ath11k_warn(ab, "Q6-SFR skip overflow at entry=%u seg=%u/%u\n",
						    n, seg_idx, data_entries);
					return;
				}
				seg_off = 0;
				rem_seg_len = mhi_buf[seg_idx].len;
			}
			step = min_t(u64, skip_len, rem_seg_len);
			skip_len -= step;
			seg_off += step;
			rem_seg_len -= step;
		}
	}

	if (!found)
		ath11k_warn(ab, "Q6-SFR.bin not found in %u RDDM table entries\n",
			    table_size);
}

static void ath11k_pci_coredump_download(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	struct mhi_controller *mhi_ctrl = ab_pci->mhi_ctrl;
	struct image_info *rddm_img, *fw_img;
	struct timespec64 timestamp;
	int i, len, mem_idx, rddm_ret;
	enum ath11k_fw_crash_dump_type mem_type;
	struct ath11k_dump_file_data *file_data;
	struct ath11k_tlv_dump_data *dump_tlv;
	size_t hdr_len = sizeof(*file_data);
	void *buf;
	u32 dump_seg_sz[FW_CRASH_DUMP_TYPE_MAX] = {};

	rddm_ret = ath11k_mhi_coredump(mhi_ctrl, false);
	if (!rddm_ret)
		ath11k_pci_dump_q6_sfr(ab, mhi_ctrl->rddm_image);
	else
		ath11k_warn(ab, "RDDM image download did not complete: %d\n",
			    rddm_ret);

	len = ath11k_pci_coredump_calculate_size(ab, dump_seg_sz);
	if (!len) {
		ath11k_warn(ab, "No crash dump data found for devcoredump");
		return;
	}

	rddm_img = mhi_ctrl->rddm_image;
	fw_img = mhi_ctrl->fbc_image;

	/* dev_coredumpv() requires vmalloc data */
	buf = vzalloc(len);
	if (!buf)
		return;

	ab->dump_data = buf;
	ab->ath11k_coredump_len = len;
	file_data = ab->dump_data;
	strscpy(file_data->df_magic, "ATH11K-FW-DUMP", sizeof(file_data->df_magic));
	file_data->len = cpu_to_le32(len);
	file_data->version = cpu_to_le32(ATH11K_FW_CRASH_DUMP_V2);
	file_data->chip_id = cpu_to_le32(ab_pci->dev_id);
	file_data->qrtr_id = cpu_to_le32(ab_pci->ab->qmi.service_ins_id);
	file_data->bus_id = cpu_to_le32(pci_domain_nr(ab_pci->pdev->bus));
	guid_gen(&file_data->guid);
	ktime_get_real_ts64(&timestamp);
	file_data->tv_sec = cpu_to_le64(timestamp.tv_sec);
	file_data->tv_nsec = cpu_to_le64(timestamp.tv_nsec);
	buf += hdr_len;
	dump_tlv = buf;
	dump_tlv->type = cpu_to_le32(FW_CRASH_DUMP_PAGING_DATA);
	dump_tlv->tlv_len = cpu_to_le32(dump_seg_sz[FW_CRASH_DUMP_PAGING_DATA]);
	buf += COREDUMP_TLV_HDR_SIZE;

	/* append all segments together as they are all part of a single contiguous
	 * block of memory
	 */
	for (i = 0; i < fw_img->entries ; i++) {
		if (!fw_img->mhi_buf[i].buf)
			continue;

		memcpy_fromio(buf, (void const __iomem *)fw_img->mhi_buf[i].buf,
			      fw_img->mhi_buf[i].len);
		buf += fw_img->mhi_buf[i].len;
	}

	dump_tlv = buf;
	dump_tlv->type = cpu_to_le32(FW_CRASH_DUMP_RDDM_DATA);
	dump_tlv->tlv_len = cpu_to_le32(dump_seg_sz[FW_CRASH_DUMP_RDDM_DATA]);
	buf += COREDUMP_TLV_HDR_SIZE;

	/* append all segments together as they are all part of a single contiguous
	 * block of memory
	 */
	for (i = 0; i < rddm_img->entries; i++) {
		if (!rddm_img->mhi_buf[i].buf)
			continue;

		memcpy_fromio(buf, (void const __iomem *)rddm_img->mhi_buf[i].buf,
			      rddm_img->mhi_buf[i].len);
		buf += rddm_img->mhi_buf[i].len;
	}

	mem_idx = FW_CRASH_DUMP_REMOTE_MEM_DATA;
	for (; mem_idx < FW_CRASH_DUMP_TYPE_MAX; mem_idx++) {
		if (mem_idx == FW_CRASH_DUMP_NONE)
			continue;

		for (i = 0; i < ab->qmi.mem_seg_count; i++) {
			mem_type = ath11k_coredump_get_dump_type
						(ab->qmi.target_mem[i].type);

			if (mem_type != mem_idx)
				continue;

			if (!ab->qmi.target_mem[i].anyaddr) {
				ath11k_dbg(ab, ATH11K_DBG_PCI,
					   "Skipping mem region type %d",
					   ab->qmi.target_mem[i].type);
				continue;
			}

			dump_tlv = buf;
			dump_tlv->type = cpu_to_le32(mem_idx);
			dump_tlv->tlv_len = cpu_to_le32(dump_seg_sz[mem_idx]);
			buf += COREDUMP_TLV_HDR_SIZE;

			memcpy_fromio(buf, ab->qmi.target_mem[i].iaddr,
				      ab->qmi.target_mem[i].size);

			buf += ab->qmi.target_mem[i].size;
		}
	}

	queue_work(ab->workqueue, &ab->dump_work);
}
#endif

static int ath11k_pci_power_up(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	int ret;

	if (READ_ONCE(ab_pci->drv_suspended)) {
		ret = qcom_pcie_rc_drv_resume(ab_pci->pdev);
		if (ret) {
			ath11k_err(ab, "cannot power up: RC0 DRV resume failed: %d\n",
				   ret);
			return ret;
		}
		WRITE_ONCE(ab_pci->drv_suspended, false);
		clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
		qcom_pcie_rc_drv_enable_irqs(ab_pci->pdev);
	}

	ab_pci->register_window = 0;
	clear_bit(ATH11K_FLAG_DEVICE_INIT_DONE, &ab->dev_flags);
	ath11k_pci_sw_reset(ab_pci->ab, true);

	/* Disable ASPM during firmware download due to problems switching
	 * to AMSS state.
	 */
	ath11k_pci_aspm_disable(ab_pci);

	ath11k_pci_msi_enable(ab_pci);

	ret = ath11k_mhi_start(ab_pci);
	if (ret) {
		ath11k_err(ab, "failed to start mhi: %d\n", ret);
		return ret;
	}

	if (ab->hw_params.static_window_map)
		ath11k_pci_select_static_window(ab_pci);

	return 0;
}

static void ath11k_pci_power_down(struct ath11k_base *ab, bool is_suspend)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	/* restore aspm in case firmware bootup fails */
	ath11k_pci_aspm_restore(ab_pci);

	ath11k_pci_force_wake(ab_pci->ab);

	ath11k_pci_msi_disable(ab_pci);

	ath11k_mhi_stop(ab_pci, is_suspend);
	clear_bit(ATH11K_FLAG_DEVICE_INIT_DONE, &ab->dev_flags);
	ath11k_pci_sw_reset(ab_pci->ab, false);
}

static void ath11k_pci_log_mhi_state(struct ath11k_pci *ab_pci, const char *tag,
				     int ret)
{
	struct ath11k_base *ab = ab_pci->ab;
	struct pci_dev *pdev = ab_pci->pdev;
	struct mhi_controller *mhi = ab_pci->mhi_ctrl;
	u16 cmd = 0xffff, pmcsr = 0xffff, msi_ctl = 0xffff, lnksta = 0xffff;

	pci_read_config_word(pdev, PCI_COMMAND, &cmd);
	if (pdev->pm_cap)
		pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &pmcsr);
	if (pdev->msi_cap)
		pci_read_config_word(pdev, pdev->msi_cap + PCI_MSI_FLAGS, &msi_ctl);
	pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &lnksta);

	ath11k_info(ab,
		    "wow-diag %s: ret=%d pci(cmd=0x%04x pmcsr=0x%04x msi=0x%04x lnk=0x%04x) mhi(dev=%d hw=%d pm=0x%x ee=%d hwee=%d wake=%d M0=%u M2=%u M3=%u)\n",
		    tag, ret, cmd, pmcsr, msi_ctl, lnksta,
		    mhi ? (int)mhi->dev_state : -1,
		    mhi ? (int)mhi_get_mhi_state(mhi) : -1,
		    mhi ? mhi->pm_state : 0,
		    mhi ? (int)mhi->ee : -1,
		    mhi ? (int)mhi_get_exec_env(mhi) : -1,
		    mhi ? atomic_read(&mhi->dev_wake) : -1,
		    mhi ? mhi->M0 : 0, mhi ? mhi->M2 : 0, mhi ? mhi->M3 : 0);
}

static int ath11k_pci_hif_suspend(struct ath11k_base *ab)
{
	struct ath11k_pci *ar_pci = ath11k_pci_priv(ab);
	int ret;

	ret = ath11k_mhi_suspend(ar_pci);
	ath11k_pci_log_mhi_state(ar_pci, "hif_suspend", ret);
	return ret;
}

static int ath11k_pci_hif_resume(struct ath11k_base *ab)
{
	struct ath11k_pci *ar_pci = ath11k_pci_priv(ab);
	int ret;

	ath11k_pci_log_mhi_state(ar_pci, "hif_resume_pre", 0);
	ret = ath11k_mhi_resume(ar_pci);
	ath11k_pci_log_mhi_state(ar_pci, "hif_resume_post", ret);
	if (ret)
		return ret;

	if (!ab->hw_params.static_window_map) {
		spin_lock_bh(&ar_pci->window_lock);
		ar_pci->register_window = ~0U;
		spin_unlock_bh(&ar_pci->window_lock);
	} else {
		ath11k_pci_select_static_window(ar_pci);
	}

	return 0;
}

static void ath11k_pci_hif_ce_irq_enable(struct ath11k_base *ab)
{
	ath11k_pcic_ce_irqs_enable(ab);
}

static void ath11k_pci_hif_ce_irq_disable(struct ath11k_base *ab)
{
	ath11k_pcic_ce_irq_disable_sync(ab);
}

static int ath11k_pci_start(struct ath11k_base *ab)
{
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	/* TODO: for now don't restore ASPM in case of single MSI
	 * vector as MHI register reading in M2 causes system hang.
	 * On SM8250 QCA6390, restoring PCIe ASPM L0s/L1 causes TX queue
	 * flush timeouts and AP disconnects.
	 */
	if (of_machine_is_compatible("qcom,sm8250") && !READ_ONCE(sm8250_aspm_l1ss))
		ath11k_info(ab, "leaving PCI ASPM disabled on SM8250\n");
	else if (test_bit(ATH11K_FLAG_MULTI_MSI_VECTORS, &ab->dev_flags))
		ath11k_pci_aspm_restore(ab_pci);
	else
		ath11k_info(ab, "leaving PCI ASPM disabled to avoid MHI M2 problems\n");

	ath11k_pcic_start(ab);

	return 0;
}

static const struct ath11k_hif_ops ath11k_pci_hif_ops = {
	.start = ath11k_pci_start,
	.stop = ath11k_pcic_stop,
	.read32 = ath11k_pcic_read32,
	.write32 = ath11k_pcic_write32,
	.read = ath11k_pcic_read,
	.power_down = ath11k_pci_power_down,
	.power_up = ath11k_pci_power_up,
	.suspend = ath11k_pci_hif_suspend,
	.resume = ath11k_pci_hif_resume,
	.irq_enable = ath11k_pcic_ext_irq_enable,
	.irq_disable = ath11k_pcic_ext_irq_disable,
	.get_msi_address =  ath11k_pcic_get_msi_address,
	.get_user_msi_vector = ath11k_pcic_get_user_msi_assignment,
	.map_service_to_pipe = ath11k_pcic_map_service_to_pipe,
	.ce_irq_enable = ath11k_pci_hif_ce_irq_enable,
	.ce_irq_disable = ath11k_pci_hif_ce_irq_disable,
	.get_ce_msi_idx = ath11k_pcic_get_ce_msi_idx,
#ifdef CONFIG_DEV_COREDUMP
	.coredump_download = ath11k_pci_coredump_download,
#endif
};

static void ath11k_pci_read_hw_version(struct ath11k_base *ab, u32 *major, u32 *minor)
{
	u32 soc_hw_version;

	soc_hw_version = ath11k_pcic_read32(ab, TCSR_SOC_HW_VERSION);
	*major = FIELD_GET(TCSR_SOC_HW_VERSION_MAJOR_MASK,
			   soc_hw_version);
	*minor = FIELD_GET(TCSR_SOC_HW_VERSION_MINOR_MASK,
			   soc_hw_version);

	ath11k_dbg(ab, ATH11K_DBG_PCI, "tcsr_soc_hw_version major %d minor %d\n",
		   *major, *minor);
}

static int ath11k_pci_set_irq_affinity_hint(struct ath11k_pci *ab_pci,
					    const struct cpumask *m)
{
	if (test_bit(ATH11K_FLAG_MULTI_MSI_VECTORS, &ab_pci->ab->dev_flags))
		return 0;

	return irq_set_affinity_and_hint(ab_pci->pdev->irq, m);
}

static ssize_t ath11k_wlan_misc_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	return 0;
}

static ssize_t ath11k_wlan_misc_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	return count;
}

static long ath11k_wlan_misc_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	return 0;
}

static const struct file_operations ath11k_wlan_misc_fops = {
	.owner = THIS_MODULE,
	.read = ath11k_wlan_misc_read,
	.write = ath11k_wlan_misc_write,
	.unlocked_ioctl = ath11k_wlan_misc_ioctl,
	.compat_ioctl = ath11k_wlan_misc_ioctl,
};

static struct miscdevice ath11k_wlan_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wlan",
	.fops = &ath11k_wlan_misc_fops,
};

static bool ath11k_wlan_misc_registered;

static void ath11k_pci_register_wlan_dev(struct ath11k_base *ab)
{
	int ret;

	if (!of_machine_is_compatible("qcom,sm8250") ||
	    ath11k_wlan_misc_registered)
		return;

	ret = misc_register(&ath11k_wlan_miscdev);
	if (ret)
		ath11k_warn(ab, "failed to register /dev/wlan miscdev: %d\n", ret);
	else
		ath11k_wlan_misc_registered = true;
}

static void ath11k_pci_unregister_wlan_dev(void)
{
	if (ath11k_wlan_misc_registered) {
		misc_deregister(&ath11k_wlan_miscdev);
		ath11k_wlan_misc_registered = false;
	}
}

static void ath11k_pci_cache_sm8250_fw(struct ath11k_pci *ab_pci,
				       const struct firmware *amss_fw)
{
	struct ath11k_base *ab = ab_pci->ab;
	const struct firmware *m3_fw, *bdf_fw;

	if (!of_machine_is_compatible("qcom,sm8250") ||
	    ab->hw_rev != ATH11K_HW_QCA6390_HW20) {
		release_firmware(amss_fw);
		return;
	}

	if (amss_fw && !ab->fw.amss_fw) {
		ab->fw.amss_fw = amss_fw;
		ab->fw.amss_data = amss_fw->data;
		ab->fw.amss_len = amss_fw->size;
		if (ab_pci->mhi_ctrl) {
			ab_pci->mhi_ctrl->fw_data = amss_fw->data;
			ab_pci->mhi_ctrl->fw_sz = amss_fw->size;
			ab_pci->mhi_ctrl->fw_image = NULL;
		}
	} else {
		release_firmware(amss_fw);
	}

	if (!ab->fw.m3_fw) {
		m3_fw = ath11k_core_firmware_request(ab, ATH11K_M3_FILE);
		if (!IS_ERR(m3_fw)) {
			ab->fw.m3_fw = m3_fw;
			ab->fw.m3_data = m3_fw->data;
			ab->fw.m3_len = m3_fw->size;
		}
	}

	if (!ab->fw.bdf_fw) {
		bdf_fw = ath11k_core_firmware_request(ab, ATH11K_DEFAULT_BOARD_FILE);
		if (!IS_ERR(bdf_fw))
			ab->fw.bdf_fw = bdf_fw;
	}

	ath11k_info(ab, "cached SM8250 firmware in RAM (amss=%zu m3=%zu bdf=%zu)\n",
		    ab->fw.amss_len, ab->fw.m3_len,
		    ab->fw.bdf_fw ? ab->fw.bdf_fw->size : 0);
}

static void ath11k_pci_delayed_core_init(struct work_struct *work)
{
	struct ath11k_pci *ab_pci = container_of(to_delayed_work(work),
						 struct ath11k_pci,
						 delayed_init_work);
	struct ath11k_base *ab = ab_pci->ab;
	const struct firmware *fw = NULL;
	int ret;

	if (test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags))
		return;

	ret = firmware_request_nowarn(&fw, ab_pci->amss_path, ab->dev);
	if (ret == -ENOENT && time_before(jiffies, ab_pci->delayed_init_deadline)) {
		schedule_delayed_work(&ab_pci->delayed_init_work,
				      msecs_to_jiffies(500));
		return;
	}
	if (!ret)
		ath11k_pci_cache_sm8250_fw(ab_pci, fw);

	ret = ath11k_core_init(ab);
	if (ret) {
		ath11k_err(ab, "delayed ath11k_core_init failed: %d\n", ret);
		return;
	}
	ab_pci->core_inited = true;
	ath11k_pci_register_wlan_dev(ab);
	ath11k_qmi_fwreset_from_cold_boot(ab);
}

static void ath11k_pci_deferred_resume_work(struct work_struct *work);
static void ath11k_pci_kick_deferred_resume(struct wiphy *wiphy);
static void ath11k_pci_attach_pm_domain(struct ath11k_pci *ab_pci);
static void ath11k_pci_detach_pm_domain(struct ath11k_pci *ab_pci);

static int ath11k_pci_probe(struct pci_dev *pdev,
			    const struct pci_device_id *pci_dev)
{
	struct ath11k_base *ab;
	struct ath11k_pci *ab_pci;
	u32 soc_hw_version_major, soc_hw_version_minor;
	int ret;
	u32 sub_version;

	ab = ath11k_core_alloc(&pdev->dev, sizeof(*ab_pci), ATH11K_BUS_PCI);

	if (!ab) {
		dev_err(&pdev->dev, "failed to allocate ath11k base\n");
		return -ENOMEM;
	}

	ab->dev = &pdev->dev;
	pci_set_drvdata(pdev, ab);
	ab_pci = ath11k_pci_priv(ab);
	ab_pci->dev_id = pci_dev->device;
	ab_pci->ab = ab;
	ab_pci->pdev = pdev;
	ab->hif.ops = &ath11k_pci_hif_ops;
	ab->fw_mode = ATH11K_FIRMWARE_MODE_NORMAL;
	pci_set_drvdata(pdev, ab);
	spin_lock_init(&ab_pci->window_lock);

	/* Set fixed_mem_region to true for platforms support reserved memory
	 * from DT. If memory is reserved from DT for FW, ath11k driver need not
	 * allocate memory.
	 */
	if (of_property_present(ab->dev->of_node, "memory-region"))
		set_bit(ATH11K_FLAG_FIXED_MEM_RGN, &ab->dev_flags);

	ret = ath11k_pci_claim(ab_pci, pdev);
	if (ret) {
		ath11k_err(ab, "failed to claim device: %d\n", ret);
		goto err_free_core;
	}

	ath11k_dbg(ab, ATH11K_DBG_BOOT, "pci probe %04x:%04x %04x:%04x\n",
		   pdev->vendor, pdev->device,
		   pdev->subsystem_vendor, pdev->subsystem_device);

	ab->id.vendor = pdev->vendor;
	ab->id.device = pdev->device;
	ab->id.subsystem_vendor = pdev->subsystem_vendor;
	ab->id.subsystem_device = pdev->subsystem_device;

	switch (pci_dev->device) {
	case QCA6390_DEVICE_ID:
		ret = ath11k_pcic_register_pci_ops(ab, &ath11k_pci_ops_qca6390);
		if (ret) {
			ath11k_err(ab, "failed to register PCI ops: %d\n", ret);
			goto err_pci_free_region;
		}

		ath11k_pci_read_hw_version(ab, &soc_hw_version_major,
					   &soc_hw_version_minor);
		switch (soc_hw_version_major) {
		case 2:
			ab->hw_rev = ATH11K_HW_QCA6390_HW20;
			break;
		default:
			dev_err(&pdev->dev, "Unsupported QCA6390 SOC hardware version: %d %d\n",
				soc_hw_version_major, soc_hw_version_minor);
			ret = -EOPNOTSUPP;
			goto err_pci_free_region;
		}

		break;
	case QCN9074_DEVICE_ID:
		ret = ath11k_pcic_register_pci_ops(ab, &ath11k_pci_ops_qcn9074);
		if (ret) {
			ath11k_err(ab, "failed to register PCI ops: %d\n", ret);
			goto err_pci_free_region;
		}
		ab->hw_rev = ATH11K_HW_QCN9074_HW10;
		break;
	case WCN6855_DEVICE_ID:
		ret = ath11k_pcic_register_pci_ops(ab, &ath11k_pci_ops_qca6390);
		if (ret) {
			ath11k_err(ab, "failed to register PCI ops: %d\n", ret);
			goto err_pci_free_region;
		}
		ab->id.bdf_search = ATH11K_BDF_SEARCH_BUS_AND_BOARD;
		ath11k_pci_read_hw_version(ab, &soc_hw_version_major,
					   &soc_hw_version_minor);
		switch (soc_hw_version_major) {
		case 2:
			switch (soc_hw_version_minor) {
			case 0x00:
			case 0x01:
				ab->hw_rev = ATH11K_HW_WCN6855_HW20;
				break;
			case 0x10:
			case 0x11:
				sub_version = ath11k_pcic_read32(ab, TCSR_SOC_HW_SUB_VER);
				ath11k_dbg(ab, ATH11K_DBG_PCI, "sub_version 0x%x\n",
					   sub_version);
				switch (sub_version) {
				case 0x1019A0E1:
				case 0x1019B0E1:
				case 0x1019C0E1:
				case 0x1019D0E1:
					ab->hw_rev = ATH11K_HW_QCA2066_HW21;
					break;
				case 0x001e60e1:
					ab->hw_rev = ATH11K_HW_QCA6698AQ_HW21;
					break;
				default:
					ab->hw_rev = ATH11K_HW_WCN6855_HW21;
				}
				break;
			default:
				goto unsupported_wcn6855_soc;
			}
			break;
		default:
unsupported_wcn6855_soc:
			dev_err(&pdev->dev, "Unsupported WCN6855 SOC hardware version: %d %d\n",
				soc_hw_version_major, soc_hw_version_minor);
			ret = -EOPNOTSUPP;
			goto err_pci_free_region;
		}

		break;
	default:
		dev_err(&pdev->dev, "Unknown PCI device found: 0x%x\n",
			pci_dev->device);
		ret = -EOPNOTSUPP;
		goto err_pci_free_region;
	}

	ret = ath11k_pcic_init_msi_config(ab);
	if (ret) {
		ath11k_err(ab, "failed to init msi config: %d\n", ret);
		goto err_pci_free_region;
	}

	ret = ath11k_pci_alloc_msi(ab_pci);
	if (ret) {
		ath11k_err(ab, "failed to enable msi: %d\n", ret);
		goto err_pci_free_region;
	}

	ret = ath11k_core_pre_init(ab);
	if (ret)
		goto err_pci_disable_msi;

	ret = ath11k_pci_set_irq_affinity_hint(ab_pci, cpumask_of(0));
	if (ret) {
		ath11k_err(ab, "failed to set irq affinity %d\n", ret);
		goto err_pci_disable_msi;
	}

	ret = ath11k_mhi_register(ab_pci);
	if (ret) {
		ath11k_err(ab, "failed to register mhi: %d\n", ret);
		goto err_irq_affinity_cleanup;
	}

	ret = ath11k_hal_srng_init(ab);
	if (ret)
		goto err_mhi_unregister;

	ret = ath11k_ce_alloc_pipes(ab);
	if (ret) {
		ath11k_err(ab, "failed to allocate ce pipes: %d\n", ret);
		goto err_hal_srng_deinit;
	}

	ath11k_pci_init_qmi_ce_config(ab);

	ret = ath11k_pcic_config_irq(ab);
	if (ret) {
		ath11k_err(ab, "failed to config irq: %d\n", ret);
		goto err_ce_free;
	}

	/* kernel may allocate a dummy vector before request_irq and
	 * then allocate a real vector when request_irq is called.
	 * So get msi_data here again to avoid spurious interrupt
	 * as msi_data will configured to srngs.
	 */
	INIT_DELAYED_WORK(&ab_pci->delayed_init_work,
			  ath11k_pci_delayed_core_init);
	INIT_DELAYED_WORK(&ab_pci->deferred_resume_work,
			  ath11k_pci_deferred_resume_work);

	ret = ath11k_pci_config_msi_data(ab_pci);
	if (ret) {
		ath11k_err(ab, "failed to config msi_data: %d\n", ret);
		goto err_free_irq;
	}

	device_enable_async_suspend(&pdev->dev);
	if (of_machine_is_compatible("qcom,sm8250"))
		ath11k_pci_attach_pm_domain(ab_pci);

	if (of_machine_is_compatible("qcom,sm8250") && ab_pci->amss_path[0]) {
		const struct firmware *fw = NULL;
		int fw_ret;

		fw_ret = firmware_request_nowarn(&fw, ab_pci->amss_path, ab->dev);
		if (fw_ret == -ENOENT) {
			ath11k_info(ab, "deferring core init until %s is mounted\n",
				    ab_pci->amss_path);
			ab_pci->delayed_init_deadline =
				jiffies + msecs_to_jiffies(45000);
			schedule_delayed_work(&ab_pci->delayed_init_work,
					      msecs_to_jiffies(1000));
			return 0;
		}
		if (!fw_ret)
			ath11k_pci_cache_sm8250_fw(ab_pci, fw);
	}

	ret = ath11k_core_init(ab);
	if (ret) {
		ath11k_err(ab, "failed to init core: %d\n", ret);
		goto err_free_irq;
	}
	ab_pci->core_inited = true;
	ath11k_pci_register_wlan_dev(ab);
	ath11k_qmi_fwreset_from_cold_boot(ab);
	return 0;

err_free_irq:
	ath11k_pci_detach_pm_domain(ab_pci);
	/* __free_irq() expects the caller to have cleared the affinity hint */
	ath11k_pci_set_irq_affinity_hint(ab_pci, NULL);
	ath11k_pcic_free_irq(ab);

err_ce_free:
	ath11k_ce_free_pipes(ab);

err_hal_srng_deinit:
	ath11k_hal_srng_deinit(ab);

err_mhi_unregister:
	ath11k_mhi_unregister(ab_pci);

err_irq_affinity_cleanup:
	ath11k_pci_set_irq_affinity_hint(ab_pci, NULL);

err_pci_disable_msi:
	ath11k_pci_free_msi(ab_pci);

err_pci_free_region:
	ath11k_pci_free_region(ab_pci);

err_free_core:
	ath11k_core_free(ab);

	return ret;
}

static void ath11k_pci_remove(struct pci_dev *pdev)
{
	struct ath11k_base *ab = pci_get_drvdata(pdev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	set_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags);
	ath11k_pci_detach_pm_domain(ab_pci);
	cancel_delayed_work_sync(&ab_pci->delayed_init_work);
	ath11k_pci_unregister_wlan_dev();

	ath11k_pci_set_irq_affinity_hint(ab_pci, NULL);

	if (!ab_pci->core_inited)
		goto qmi_fail;

	if (test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags)) {
		ath11k_pci_power_down(ab, false);
		ath11k_debugfs_soc_destroy(ab);
		ath11k_qmi_deinit_service(ab);
		ath11k_core_pm_notifier_unregister(ab);
		goto qmi_fail;
	}

	cancel_work_sync(&ab->reset_work);
	cancel_work_sync(&ab->dump_work);
	ath11k_core_deinit(ab);

qmi_fail:
	ath11k_fw_destroy(ab);
	ath11k_mhi_unregister(ab_pci);

	ath11k_pcic_free_irq(ab);
	ath11k_pci_free_msi(ab_pci);
	ath11k_pci_free_region(ab_pci);

	ath11k_hal_srng_deinit(ab);
	ath11k_ce_free_pipes(ab);
	ath11k_core_free(ab);
}

static void ath11k_pci_shutdown(struct pci_dev *pdev)
{
	struct ath11k_base *ab = pci_get_drvdata(pdev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);

	ath11k_pci_set_irq_affinity_hint(ab_pci, NULL);

	spin_lock_bh(&ab->base_lock);
	set_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags);
	spin_unlock_bh(&ab->base_lock);

	if (ab->num_radios && ab->pdevs[0].ar && ab->pdevs[0].ar->hw &&
	    ab->pdevs[0].ar->hw->wiphy)
		WRITE_ONCE(ab->pdevs[0].ar->hw->wiphy->kick_deferred_resume, NULL);

	if (ab_pci->pm_nb_registered) {
		unregister_pm_notifier(&ab_pci->pm_nb);
		ab_pci->pm_nb_registered = false;
	}
	cancel_delayed_work_sync(&ab_pci->delayed_init_work);
	disable_delayed_work_sync(&ab_pci->deferred_resume_work);
	cancel_work_sync(&ab->reset_work);
	cancel_work_sync(&ab->dump_work);

	if (ab_pci->core_inited && !READ_ONCE(ab_pci->rc_suspended))
		ath11k_pci_power_down(ab, false);
}

static __maybe_unused int ath11k_pci_pm_suspend(struct device *dev)
{
	struct ath11k_base *ab = dev_get_drvdata(dev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	int ret;

	if (!ab_pci->core_inited || test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags)) {
		ath11k_dbg(ab, ATH11K_DBG_BOOT, "boot skipping pci suspend as qmi is not initialised\n");
		return 0;
	}

	if (READ_ONCE(ab_pci->deferred_resume))
		return 0;

	if (ath11k_core_reset_in_progress(ab)) {
		ath11k_warn(ab, "deferring pci suspend while recovery is in progress\n");
		return -EBUSY;
	}

	ret = ath11k_core_suspend(ab);
	if (ret)
		ath11k_warn(ab, "failed to suspend core: %d\n", ret);

	return 0;
}

static __maybe_unused int ath11k_pci_pm_resume(struct device *dev)
{
	struct ath11k_base *ab = dev_get_drvdata(dev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	int ret;

	if (!ab_pci->core_inited || test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags)) {
		ath11k_dbg(ab, ATH11K_DBG_BOOT, "boot skipping pci resume as qmi is not initialised\n");
		return 0;
	}

	if (READ_ONCE(ab_pci->deferred_resume))
		return 0;

	ret = ath11k_core_resume(ab);
	if (ret)
		ath11k_warn(ab, "failed to resume core: %d\n", ret);

	return ret;
}

static __maybe_unused int ath11k_pci_pm_suspend_late(struct device *dev)
{
	struct ath11k_base *ab = dev_get_drvdata(dev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	struct ath11k *ar;
	int ret;

	if (!ab_pci->core_inited)
		return 0;

	if (READ_ONCE(ab_pci->deferred_resume))
		return 0;

	if (test_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags))
		return 0;

	if (ath11k_core_reset_in_progress(ab)) {
		ath11k_warn(ab, "deferring pci suspend_late while recovery is in progress\n");
		return -EBUSY;
	}

	ret = ath11k_core_suspend_late(ab);
	if (ret)
		ath11k_warn(ab, "failed to late suspend core: %d\n", ret);

	/* Only collapse RC0 when the radio actually powered off (non-WoW). */
	ar = ab->num_radios ? ab->pdevs[0].ar : NULL;
	if (ab_pci->pm_domain_attached && ab->actual_pm_policy != ATH11K_PM_WOW &&
	    ar && ar->state == ATH11K_STATE_OFF) {
		struct pci_dev *pdev = ab_pci->pdev;

		if (pci_save_state(pdev)) {
			ath11k_warn(ab, "cannot save PCI state, leaving link up\n");
			return 0;
		}
		kfree(ab_pci->sys_pci_state);
		ab_pci->sys_pci_state = pci_store_saved_state(pdev);
		pci_load_saved_state(pdev, NULL);
		if (!ab_pci->sys_pci_state) {
			ath11k_warn(ab, "cannot store PCI state, leaving link up\n");
			return 0;
		}

		set_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
		/* Drain register accesses that passed the gate before D3. */
		synchronize_rcu();
		pci_set_power_state(pdev, PCI_D3hot);

		ret = qcom_pcie_rc_suspend(pdev, false);
		if (!ret) {
			WRITE_ONCE(ab_pci->rc_suspended, true);
			WRITE_ONCE(ab_pci->deferred_resume, true);
			WRITE_ONCE(ab_pci->deferred_resume_retries, 0);
			if (ar && ar->hw && ar->hw->wiphy) {
				WRITE_ONCE(ar->hw->wiphy->kick_deferred_resume,
					   ath11k_pci_kick_deferred_resume);
				WRITE_ONCE(ar->hw->wiphy->defer_resume, true);
			}
		} else {
			ath11k_warn(ab, "qcom_pcie_rc_suspend failed: %d\n", ret);
			pci_set_power_state(pdev, PCI_D0);
			if (ab_pci->sys_pci_state)
				pci_load_saved_state(pdev, ab_pci->sys_pci_state);
			pci_restore_state(pdev);
			pci_set_master(pdev);
			clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
		}
	} else if ((ab->actual_pm_policy == ATH11K_PM_WOW ||
		    (ar && ar->state == ATH11K_STATE_ON && ar->wow.wow_suspended)) &&
		   qcom_pcie_rc_drv_ready(ab_pci->pdev) &&
		   !pm_wakeup_pending()) {
		ret = mhi_pm_wait_m2(ab_pci->mhi_ctrl, 300);
		if (ret) {
			ath11k_info(ab,
				    "RC0 DRV skipped: mhi0 not in M2 (ret=%d state=%d wake=%d pkts=%d)\n",
				    ret, READ_ONCE(ab_pci->mhi_ctrl->dev_state),
				    atomic_read(&ab_pci->mhi_ctrl->dev_wake),
				    atomic_read(&ab_pci->mhi_ctrl->pending_pkts));
		} else {
			set_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
			synchronize_rcu();
			if (pm_wakeup_pending() || mhi_pm_wait_m2(ab_pci->mhi_ctrl, 0)) {
				clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
			} else {
				ret = qcom_pcie_rc_drv_suspend(ab_pci->pdev);
				if (!ret) {
					WRITE_ONCE(ab_pci->drv_suspended, true);
				} else {
					ath11k_warn(ab,
						    "qcom_pcie_rc_drv_suspend failed (%d), keeping RC0 active\n",
						    ret);
					clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
				}
			}
		}
	}

	/* Similar to ath11k_pci_pm_suspend(), we return success here
	 * even error happens, to allow system suspend/hibernation survive.
	 */
	return 0;
}

static __maybe_unused int ath11k_pci_pm_resume_early(struct device *dev)
{
	struct ath11k_base *ab = dev_get_drvdata(dev);
	struct ath11k_pci *ab_pci = ath11k_pci_priv(ab);
	int ret;

	if (!ab_pci->core_inited)
		return 0;

	if (READ_ONCE(ab_pci->deferred_resume))
		return 0;

	if (READ_ONCE(ab_pci->drv_suspended)) {
		ret = qcom_pcie_rc_drv_resume(ab_pci->pdev);
		if (ret) {
			ath11k_err(ab, "qcom_pcie_rc_drv_resume failed: %d (keeping RC0 gated)\n",
				   ret);
			return ret;
		}
		WRITE_ONCE(ab_pci->drv_suspended, false);
		clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
		qcom_pcie_rc_drv_enable_irqs(ab_pci->pdev);
	}

	ret = ath11k_core_resume_early(ab);
	if (ret)
		ath11k_warn(ab, "failed to early resume core: %d\n", ret);

	return ret;
}

static __maybe_unused int ath11k_pci_pm_noop(struct device *dev)
{
	return 0;
}

static int ath11k_pci_resume_mhi_child(struct device *dev, void *data)
{
	int ret = 0;

	device_lock(dev);
	if (dev->driver && dev->driver->pm && dev->driver->pm->resume_early)
		ret = dev->driver->pm->resume_early(dev);
	device_unlock(dev);

	return ret;
}

#define ATH11K_DEFERRED_RESUME_DELAY_MS	500

static int ath11k_pci_audit_link(struct pci_dev *pdev, bool quiet_retry)
{
	struct pci_dev *bridge = pdev->bus ? pdev->bus->self : NULL;
	u16 vid = 0, did = 0, ep_cmd = 0, br_cmd = 0;
	u16 mem_base = 0, mem_limit = 0;
	resource_size_t bar0 = pci_bus_address(pdev, 0);
	resource_size_t bar0_len = pci_resource_len(pdev, 0);
	u32 win_base = 0, win_limit = 0;
	u32 low = 0, high = 0;
	int rc;

	if (!bridge)
		return -ENODEV;

	rc = pci_read_config_word(pdev, PCI_VENDOR_ID, &vid);
	rc |= pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0, &low);
	if ((low & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64)
		rc |= pci_read_config_dword(pdev, PCI_BASE_ADDRESS_1, &high);
	rc |= pci_read_config_word(pdev, PCI_DEVICE_ID, &did);
	rc |= pci_read_config_word(pdev, PCI_COMMAND, &ep_cmd);
	if (bridge) {
		rc |= pci_read_config_word(bridge, PCI_COMMAND, &br_cmd);
		rc |= pci_read_config_word(bridge, PCI_MEMORY_BASE, &mem_base);
		rc |= pci_read_config_word(bridge, PCI_MEMORY_LIMIT, &mem_limit);
		win_base = ((u32)(mem_base & 0xfff0)) << 16;
		win_limit = (((u32)(mem_limit & 0xfff0)) << 16) | 0xfffff;
	}

	if (rc || vid == 0xffff || vid == 0 ||
	    (pdev->vendor && vid != pdev->vendor) ||
	    (pdev->device && did != pdev->device)) {
		if (!quiet_retry)
			dev_err(&pdev->dev,
				"RC0 audit failed: EP %04x:%04x (expect %04x:%04x) rc=%d\n",
				vid, did, pdev->vendor, pdev->device, rc);
		return -EIO;
	}

	/* A cached resource alone cannot prove that BAR0 was restored. */
	if (!bar0 || (low & PCI_BASE_ADDRESS_SPACE_IO) ||
	    (((u64)high << 32) | (low & PCI_BASE_ADDRESS_MEM_MASK)) != bar0 ||
	    ep_cmd == U16_MAX || br_cmd == U16_MAX ||
	    mem_base == U16_MAX || mem_limit == U16_MAX) {
		if (!quiet_retry)
			dev_err(&pdev->dev,
				"invalid BAR0 %08x:%08x expected %pa cmd %04x/%04x window %04x/%04x\n",
				high, low, &bar0, ep_cmd, br_cmd, mem_base, mem_limit);
		return -EIO;
	}

	if ((ep_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
	    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
		if (!quiet_retry)
			dev_err(&pdev->dev,
				"RC0 audit failed: EP cmd=0x%04x missing MEM|MASTER\n",
				ep_cmd);
		return -EIO;
	}

	if (bridge) {
		if ((br_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
		    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
			if (!quiet_retry)
				dev_err(&pdev->dev,
					"RC0 audit failed: RP cmd=0x%04x missing MEM|MASTER\n",
					br_cmd);
			return -EIO;
		}
		if (!bar0_len || win_base > win_limit || bar0 < win_base ||
		    bar0 > win_limit || bar0_len - 1 > win_limit - bar0) {
			if (!quiet_retry)
				dev_err(&pdev->dev,
					"RC0 audit failed: BAR0 %pa+%pa outside 0x%08x..0x%08x\n",
					&bar0, &bar0_len, win_base, win_limit);
			return -EIO;
		}
	}

	return 0;
}

#define ATH11K_DEFERRED_RESUME_MAX_RETRIES	3
#define ATH11K_DEFERRED_RESUME_RETRY_MS		1000
#define ATH11K_DEFERRED_RESUME_KICK_MS		2000

static void ath11k_pci_schedule_retry(struct ath11k_pci *ab_pci)
{
	struct ath11k_base *ab = ab_pci->ab;
	u8 retries = READ_ONCE(ab_pci->deferred_resume_retries);

	if (READ_ONCE(ab_pci->pm_suspending) ||
	    test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags))
		return;

	if (retries < ATH11K_DEFERRED_RESUME_MAX_RETRIES) {
		retries++;
		WRITE_ONCE(ab_pci->deferred_resume_retries, retries);
		ath11k_warn(ab, "scheduling deferred RC0 resume retry %u/%u in %u ms\n",
			    retries, ATH11K_DEFERRED_RESUME_MAX_RETRIES,
			    retries * ATH11K_DEFERRED_RESUME_RETRY_MS);
		queue_delayed_work(system_unbound_wq,
				   &ab_pci->deferred_resume_work,
				   msecs_to_jiffies(retries * ATH11K_DEFERRED_RESUME_RETRY_MS));
	} else {
		ath11k_err(ab, "deferred RC0 resume retries (%u) exhausted; awaiting wake or Wi-Fi request\n",
			   ATH11K_DEFERRED_RESUME_MAX_RETRIES);
	}
}

static void ath11k_pci_kick_deferred_resume(struct wiphy *wiphy)
{
	struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(wiphy);
	struct ath11k *ar = hw ? hw->priv : NULL;
	struct ath11k_base *ab = ar ? ar->ab : NULL;
	struct ath11k_pci *ab_pci;

	if (!ab)
		return;
	ab_pci = ath11k_pci_priv(ab);
	if (!READ_ONCE(ab_pci->deferred_resume) ||
	    READ_ONCE(ab_pci->deferred_resume_running) ||
	    READ_ONCE(ab_pci->pm_suspending) ||
	    test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags))
		return;

	if (delayed_work_pending(&ab_pci->deferred_resume_work)) {
		if (!READ_ONCE(ab_pci->deferred_resume_retries))
			mod_delayed_work(system_unbound_wq,
					 &ab_pci->deferred_resume_work, 0);
		return;
	}

	if (time_before(jiffies, READ_ONCE(ab_pci->deferred_resume_kick_jiffies)))
		return;

	WRITE_ONCE(ab_pci->deferred_resume_kick_jiffies,
		   jiffies + msecs_to_jiffies(ATH11K_DEFERRED_RESUME_KICK_MS));
	WRITE_ONCE(ab_pci->deferred_resume_retries, 0);
	ath11k_info(ab, "user request kicked deferred RC0 resume\n");
	queue_delayed_work(system_unbound_wq, &ab_pci->deferred_resume_work, 0);
}

static void ath11k_pci_deferred_resume_work(struct work_struct *work)
{
	struct ath11k_pci *ab_pci = container_of(work, struct ath11k_pci,
						 deferred_resume_work.work);
	struct ath11k_base *ab = ab_pci->ab;
	struct pci_dev *pdev = ab_pci->pdev;
	struct ath11k *ar;
	int ret = 0, i;

	if (!READ_ONCE(ab_pci->deferred_resume) ||
	    READ_ONCE(ab_pci->pm_suspending) ||
	    test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags))
		return;

	WRITE_ONCE(ab_pci->deferred_resume_running, true);
	/* Firmware may finish after a timeout. Never start a second MHI
	 * instance while the first is still waiting for restart_completed.
	 */
	if (ab_pci->resume_core_pending)
		goto resume_core;


	if (READ_ONCE(ab_pci->rc_suspended)) {
		for (i = 0; i < 3; i++) {
			ret = qcom_pcie_rc_resume(pdev);
			if (!ret)
				break;
			ath11k_warn(ab, "qcom_pcie_rc_resume try %d/3 failed: %d\n",
				    i + 1, ret);
			msleep(50);
		}
		if (ret) {
			ath11k_err(ab, "RC0 resume failed (%d); keeping BAR0 guarded\n", ret);
			goto retry;
		}

		for (i = 0; i < 10; i++) {
			ret = pci_set_power_state(pdev, PCI_D0);
			if (!ret)
				ret = pci_load_saved_state(pdev, ab_pci->sys_pci_state);
			if (!ret) {
				pci_restore_state(pdev);
				pci_set_master(pdev);
				ret = ath11k_pci_audit_link(pdev, i < 9);
			}
			if (!ret)
				break;
			msleep(50);
		}
		if (ret) {
			ath11k_err(ab, "RC0 link audit failed (%d); parking RC0 off\n", ret);
			ret = qcom_pcie_rc_suspend(pdev, true);
			if (ret)
				ath11k_err(ab, "RC park failed: %d, BAR0 still blocked\n", ret);
			goto retry;
		}

		WRITE_ONCE(ab_pci->rc_suspended, false);
		clear_bit_unlock(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
	}

	ret = ath11k_core_resume_early(ab);
	if (ret) {
		ath11k_warn(ab, "deferred power up failed: %d\n", ret);
		ath11k_pci_msi_disable(ab_pci);
		ath11k_pci_aspm_restore(ab_pci);
		goto park;
	}

	if (ab_pci->mhi_ctrl && ab_pci->mhi_ctrl->mhi_dev) {
		ret = device_for_each_child(&ab_pci->mhi_ctrl->mhi_dev->dev, NULL,
					    ath11k_pci_resume_mhi_child);
		if (ret) {
			ath11k_warn(ab, "deferred MHI child resume failed: %d\n", ret);
			/* Undo the successful HIF start before another cold boot. */
			ath11k_pci_power_down(ab, true);
			goto park;
		}
	}

	ab_pci->resume_core_pending = true;
resume_core:
	ret = ath11k_core_resume(ab);
	if (ret) {
		ath11k_warn(ab, "deferred core resume failed: %d\n", ret);
		goto retry;
	}

	ab_pci->resume_core_pending = false;
	WRITE_ONCE(ab_pci->deferred_resume_retries, 0);
	WRITE_ONCE(ab_pci->deferred_resume, false);
	ar = ab->num_radios ? ab->pdevs[0].ar : NULL;
	if (ar && ar->hw && ar->hw->wiphy) {
		ret = wiphy_resume_deferred(ar->hw->wiphy);
		if (ret)
			ath11k_warn(ab, "wiphy resume failed: %d\n", ret);
	}
	WRITE_ONCE(ab_pci->deferred_resume_running, false);
	return;

park:
	set_bit(ATH11K_FLAG_RC_SUSPENDED, &ab->dev_flags);
	synchronize_rcu();
	WRITE_ONCE(ab_pci->rc_suspended, true);
	ret = qcom_pcie_rc_suspend(pdev, true);
	if (ret)
		ath11k_err(ab, "failed to park RC after power up error: %d\n", ret);
retry:
	ath11k_pci_schedule_retry(ab_pci);
	WRITE_ONCE(ab_pci->deferred_resume_running, false);
}

static int ath11k_pci_pm_notify(struct notifier_block *nb,
				unsigned long action, void *unused)
{
	struct ath11k_pci *ab_pci = container_of(nb, struct ath11k_pci, pm_nb);
	struct ath11k_base *ab = ab_pci->ab;

	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		WRITE_ONCE(ab_pci->pm_suspending, true);
		/* A kick racing the flag check must not requeue after the drain. */
		disable_delayed_work_sync(&ab_pci->deferred_resume_work);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		enable_delayed_work(&ab_pci->deferred_resume_work);
		WRITE_ONCE(ab_pci->pm_suspending, false);
		if (test_and_clear_bit(ATH11K_FLAG_WOW_RESET_PENDING,
				       &ab->dev_flags)) {
			spin_lock_bh(&ab->base_lock);
			if (!test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags) &&
			    !READ_ONCE(ab->is_reset))
				queue_work(ab->workqueue_aux, &ab->reset_work);
			spin_unlock_bh(&ab->base_lock);
		} else if (READ_ONCE(ab_pci->deferred_resume) &&
		    !test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags)) {
			WRITE_ONCE(ab_pci->deferred_resume_retries, 0);
			queue_delayed_work(system_unbound_wq,
					   &ab_pci->deferred_resume_work,
					   msecs_to_jiffies(ATH11K_DEFERRED_RESUME_DELAY_MS));
		}
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct dev_pm_domain ath11k_pci_rp_pm_domain = {
	.ops = {
#ifdef CONFIG_PM_SLEEP
		.suspend = ath11k_pci_pm_noop,
		.resume = ath11k_pci_pm_noop,
		.suspend_late = ath11k_pci_pm_noop,
		.resume_early = ath11k_pci_pm_noop,
		.suspend_noirq = ath11k_pci_pm_noop,
		.resume_noirq = ath11k_pci_pm_noop,
#endif
	},
};

static struct dev_pm_domain ath11k_pci_pm_domain = {
	.ops = {
#ifdef CONFIG_PM_SLEEP
		.suspend = ath11k_pci_pm_suspend,
		.resume = ath11k_pci_pm_resume,
		.suspend_late = ath11k_pci_pm_suspend_late,
		.resume_early = ath11k_pci_pm_resume_early,
		.suspend_noirq = ath11k_pci_pm_noop,
		.resume_noirq = ath11k_pci_pm_noop,
#endif
	},
};

static void ath11k_pci_attach_pm_domain(struct ath11k_pci *ab_pci)
{
	struct pci_dev *pdev = ab_pci->pdev;
	struct pci_dev *rp = pdev->bus ? pdev->bus->self : NULL;

	if (pdev->dev.pm_domain || (rp && rp->dev.pm_domain))
		return;

	ab_pci->pm_nb.notifier_call = ath11k_pci_pm_notify;
	if (register_pm_notifier(&ab_pci->pm_nb)) {
		dev_warn(&pdev->dev, "PM notifier unavailable, disabling deferred resume\n");
		return;
	}
	ab_pci->pm_nb_registered = true;
	pdev->dev.pm_domain = &ath11k_pci_pm_domain;
	if (rp)
		rp->dev.pm_domain = &ath11k_pci_rp_pm_domain;
	ab_pci->pm_domain_attached = true;
}

static void ath11k_pci_detach_pm_domain(struct ath11k_pci *ab_pci)
{
	struct ath11k_base *ab = ab_pci->ab;
	struct pci_dev *pdev = ab_pci->pdev;
	struct pci_dev *rp = pdev->bus ? pdev->bus->self : NULL;

	if (ab && ab->num_radios && ab->pdevs[0].ar && ab->pdevs[0].ar->hw &&
	    ab->pdevs[0].ar->hw->wiphy)
		WRITE_ONCE(ab->pdevs[0].ar->hw->wiphy->kick_deferred_resume, NULL);

	if (ab_pci->pm_nb_registered) {
		unregister_pm_notifier(&ab_pci->pm_nb);
		ab_pci->pm_nb_registered = false;
	}
	disable_delayed_work_sync(&ab_pci->deferred_resume_work);
	if (pdev->dev.pm_domain == &ath11k_pci_pm_domain)
		pdev->dev.pm_domain = NULL;
	if (rp && rp->dev.pm_domain == &ath11k_pci_rp_pm_domain)
		rp->dev.pm_domain = NULL;
	ab_pci->pm_domain_attached = false;
	kfree(ab_pci->sys_pci_state);
	ab_pci->sys_pci_state = NULL;
}

static const struct dev_pm_ops __maybe_unused ath11k_pci_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(ath11k_pci_pm_suspend,
				ath11k_pci_pm_resume)
	SET_LATE_SYSTEM_SLEEP_PM_OPS(ath11k_pci_pm_suspend_late,
				     ath11k_pci_pm_resume_early)
};

static struct pci_driver ath11k_pci_driver = {
	.name = "ath11k_pci",
	.id_table = ath11k_pci_id_table,
	.probe = ath11k_pci_probe,
	.remove = ath11k_pci_remove,
	.shutdown = ath11k_pci_shutdown,
#ifdef CONFIG_PM
	.driver.pm = &ath11k_pci_pm_ops,
#endif
};

static int ath11k_pci_init(void)
{
	int ret;

	ret = pci_register_driver(&ath11k_pci_driver);
	if (ret)
		pr_err("failed to register ath11k pci driver: %d\n",
		       ret);

	return ret;
}
module_init(ath11k_pci_init);

static void ath11k_pci_exit(void)
{
	pci_unregister_driver(&ath11k_pci_driver);
}

module_exit(ath11k_pci_exit);

MODULE_DESCRIPTION("Driver support for Qualcomm Technologies PCIe 802.11ax WLAN devices");
MODULE_LICENSE("Dual BSD/GPL");

/* firmware files */
MODULE_FIRMWARE(ATH11K_FW_DIR "/QCA6390/hw2.0/*");
MODULE_FIRMWARE(ATH11K_FW_DIR "/QCN9074/hw1.0/*");
MODULE_FIRMWARE(ATH11K_FW_DIR "/WCN6855/hw2.0/*");
MODULE_FIRMWARE(ATH11K_FW_DIR "/WCN6855/hw2.1/*");
