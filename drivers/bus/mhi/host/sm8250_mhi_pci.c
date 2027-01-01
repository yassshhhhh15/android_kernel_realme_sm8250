// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MHI PCI driver - MHI over PCI controller driver
 *
 * This module is a generic driver for registering MHI-over-PCI devices,
 * such as PCIe QCOM modems.
 *
 * Copyright (C) 2020 Linaro Ltd <loic.poulain@linaro.org>
 */

#include <linux/aer.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/esoc_client.h>
#include <linux/kernel_stat.h>
#include <linux/ktime.h>
#include <linux/mhi.h>
#include <linux/mhi_net_health.h>
#include <linux/module.h>
#include <linux/qcom_pcie_rc.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/ratelimit.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>

#include "internal.h"

#define MHI_PCI_DEFAULT_BAR_NUM 0

/* Build identity, printed by probe and exposed via MODULE_VERSION. */
#define MHI_PCI_BUILD_ID "sm8250-sdx55m-retained-link"

/*
 * System-sleep link handling for the ESOC-managed SDX55M:
 *   sys_link_mode: 0 = upstream (M3 + pci_disable_device, PCI core picks D-state)
 *                  1 = retain PCI D0; allow autonomous MHI idle in s2idle
 *                  2 = M3 + D3hot + RC power collapse with WAKE# IRQ (default)
 *
 * With PCIE2_WAKE_N (GPIO 87) wired as a wakeup IRQ on SM8250 RC2, SDX55M
 * can safely wake AP out of s2idle for EFS/QMI traffic while mode=2 eliminates
 * AER RxErr storms and cuts standby power in half. Keep ESOC power-off separate.
 * On resume failure, mhi_pci_link_recover_work retrains RC2 with bounded backoff
 * and escalates to qcom_esoc standard Warm-SSR if link recovery fails or budget
 * is exhausted.
 */
static unsigned int sys_link_mode = 2;
module_param(sys_link_mode, uint, 0644);
MODULE_PARM_DESC(sys_link_mode, "System sleep link mode: 0 upstream, 1 retain D0, 2 M3+RC suspend");

static bool sdx55_s2idle_skip_m3;
module_param(sdx55_s2idle_skip_m3, bool, 0644);
MODULE_PARM_DESC(sdx55_s2idle_skip_m3,
		 "Allow autonomous SDX55M idle instead of M3 on a retained s2idle link");

static unsigned int max_link_recover = 5;
module_param(max_link_recover, uint, 0644);
MODULE_PARM_DESC(max_link_recover, "Max automatic MHI/PCIe link recoveries per boot");

/*
 * Bring-up safety gates:
 *   max_stage: 1 = PCI claim + MSI + config/bridge audit (ZERO BAR0 MMIO)
 *              2 = + mhi_register_controller (SOC_HW_VERSION BAR0 read)
 *              3 = + mhi_prepare_for_power_up (DMA rings + BHIOFF read)
 *              4 = + mhi_async_power_up (BHI sbl1.mbn -> SBL -> SAHARA)
 *   defer_ms:  delay before bringup_work runs so msm_pcie_enumerate() exits
 *              pci_host_probe() and sets dev->enumerated/PCIE20_COMMAND_STATUS
 *              before any BAR0 MMIO access.
 *   enable_rpm: keep generic PCI D3hot autosuspend off by default on pci-msm.
 */
static unsigned int mhi_pci_max_stage = 4;
module_param_named(max_stage, mhi_pci_max_stage, uint, 0644);
MODULE_PARM_DESC(max_stage, "Bring-up stage cap (1..4, default 4)");

static unsigned int mhi_pci_defer_ms = 200;
module_param_named(defer_ms, mhi_pci_defer_ms, uint, 0644);
MODULE_PARM_DESC(defer_ms, "Delay (ms) before deferred MHI bring-up (default 200)");

static bool mhi_pci_enable_rpm;
module_param_named(enable_rpm, mhi_pci_enable_rpm, bool, 0644);
MODULE_PARM_DESC(enable_rpm, "Enable PCI runtime PM autosuspend (default N)");

/*
 * False-positive-guarded MHI TX/MSI deadman monitor:
 *   deadman_enable: enable periodic deadman sampling inside health_check
 *   deadman_action: 0 = log & freeze mhi_net TX trace only (default safe mode)
 *                   1 = report silent hang to qcom_esoc for controlled Warm-SSR
 *   deadman_suspect_ticks: consecutive 2s ticks without progress -> SUSPECT
 *   deadman_confirm_ticks: consecutive 2s ticks without progress -> CONFIRMED
 */
static bool mhi_pci_deadman_enable = true;
module_param_named(deadman_enable, mhi_pci_deadman_enable, bool, 0644);
MODULE_PARM_DESC(deadman_enable, "Enable MHI TX/MSI deadman monitor (default Y)");

static unsigned int mhi_pci_deadman_action;
module_param_named(deadman_action, mhi_pci_deadman_action, uint, 0644);
MODULE_PARM_DESC(deadman_action, "Deadman action on CONFIRMED: 0=log+freeze only, 1=report ESOC silent hang");

static unsigned int mhi_pci_deadman_suspect_ticks = 3;
module_param_named(deadman_suspect_ticks, mhi_pci_deadman_suspect_ticks, uint, 0644);
MODULE_PARM_DESC(deadman_suspect_ticks, "Consecutive 2s stall samples before SUSPECT (default 3 = 6s)");

static unsigned int mhi_pci_deadman_confirm_ticks = 10;
module_param_named(deadman_confirm_ticks, mhi_pci_deadman_confirm_ticks, uint, 0644);
MODULE_PARM_DESC(deadman_confirm_ticks, "Consecutive 2s stall samples before CONFIRMED (default 10 = 20s)");

static unsigned int deadman_state;
static unsigned int deadman_suspect_cnt;
static unsigned int deadman_confirmed_cnt;
static unsigned int deadman_esoc_reports;
module_param(deadman_state, uint, 0444);
MODULE_PARM_DESC(deadman_state, "Deadman state: 0=HEALTHY 1=SUSPECT 2=CONFIRMED 3=RECOVERING 4=FAILED_LATCHED");
module_param(deadman_suspect_cnt, uint, 0444);
MODULE_PARM_DESC(deadman_suspect_cnt, "Total deadman transitions into SUSPECT");
module_param(deadman_confirmed_cnt, uint, 0444);
MODULE_PARM_DESC(deadman_confirmed_cnt, "Total deadman transitions into CONFIRMED");
module_param(deadman_esoc_reports, uint, 0444);
MODULE_PARM_DESC(deadman_esoc_reports, "Total silent-hang reports escalated to qcom_esoc");

#define MHI_POST_RESET_DELAY_MS 2000

#define HEALTH_CHECK_PERIOD (HZ * 2)

/**
 * struct mhi_pci_dev_info - MHI PCI device specific information
 * @config: MHI controller configuration
 * @name: name of the PCI module
 * @fw: firmware path (if any)
 * @edl: emergency download mode firmware path (if any)
 * @bar_num: PCI base address register to use for MHI MMIO register space
 * @dma_data_width: DMA transfer word size (32 or 64 bits)
 * @mru_default: default MRU size for MBIM network packets
 * @sideband_wake: Devices using dedicated sideband GPIO for wakeup instead
 *		   of inband wake support (such as sdx24)
 */
struct mhi_pci_dev_info {
	const struct mhi_controller_config *config;
	const char *name;
	const char *fw;
	const char *edl;
	unsigned int bar_num;
	unsigned int dma_data_width;
	unsigned int mru_default;
	bool sideband_wake;
};

#define MHI_CHANNEL_CONFIG_UL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
		.auto_queue = true,			\
	}

#define MHI_EVENT_CONFIG_CTRL(ev_ring, el_count) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 0,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_CTRL,	\
		.hardware_event = false,	\
		.client_managed = false,	\
		.offload_channel = false,	\
	}

#define MHI_CHANNEL_CONFIG_HW_UL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_ENABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = true,		\
	}						\

#define MHI_CHANNEL_CONFIG_HW_DL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_AMSS),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_ENABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = true,		\
	}

#define MHI_CHANNEL_CONFIG_UL_SBL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_SBL),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL_SBL(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_SBL),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_CHANNEL_CONFIG_UL_FP(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_TO_DEVICE,			\
		.ee_mask = BIT(MHI_EE_FP),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}						\

#define MHI_CHANNEL_CONFIG_DL_FP(ch_num, ch_name, el_count, ev_ring) \
	{						\
		.num = ch_num,				\
		.name = ch_name,			\
		.num_elements = el_count,		\
		.event_ring = ev_ring,			\
		.dir = DMA_FROM_DEVICE,			\
		.ee_mask = BIT(MHI_EE_FP),		\
		.pollcfg = 0,				\
		.doorbell = MHI_DB_BRST_DISABLE,	\
		.lpm_notify = false,			\
		.offload_channel = false,		\
		.doorbell_mode_switch = false,		\
	}

#define MHI_EVENT_CONFIG_DATA(ev_ring, el_count) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 5,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_DATA,	\
		.hardware_event = false,	\
		.client_managed = false,	\
		.offload_channel = false,	\
	}

#define MHI_EVENT_CONFIG_HW_DATA(ev_ring, el_count, ch_num) \
	{					\
		.num_elements = el_count,	\
		.irq_moderation_ms = 1,		\
		.irq = (ev_ring) + 1,		\
		.priority = 1,			\
		.mode = MHI_DB_BRST_DISABLE,	\
		.data_type = MHI_ER_DATA,	\
		.hardware_event = true,		\
		.client_managed = false,	\
		.offload_channel = false,	\
		.channel = ch_num,		\
	}

/*
 * SDX55M (17cb:0306) MHI channel/event tables.
 * Generated by tools/generate_sdx55m_mhi_tables.py from the boot-27 DTB
 * qcom,mhi@0/mhi_channels and .../mhi_events nodes.  The stock 4.19 MHI
 * core parsed those same nodes; see MODEM_FIX_REPORT.md section 6.
 */
static const struct mhi_channel_config sdx55m_mhi_channels[] = {
	{
		.num = 0, .name = "LOOPBACK",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 1, .name = "LOOPBACK",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 2, .name = "SAHARA",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 3, .name = "SAHARA",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 4, .name = "DIAG",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 5, .name = "DIAG",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 8, .name = "QDSS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 9, .name = "QDSS",
		.num_elements = 128, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 10, .name = "EFS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 11, .name = "EFS",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = true,
		.type = 0,
	},
	{
		.num = 14, .name = "QMI0",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 15, .name = "QMI0",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 16, .name = "QMI1",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 17, .name = "QMI1",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 18, .name = "IP_CTRL",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 19, .name = "IP_CTRL",
		.num_elements = 64, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 20, .name = "IPCR",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 21, .name = "IPCR",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 22, .name = "TF",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 23, .name = "TF",
		.num_elements = 64, .local_elements = 0, .event_ring = 2,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 25, .name = "BL",
		.num_elements = 32, .local_elements = 0, .event_ring = 1,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_SBL), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = true, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 26, .name = "DCI",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 27, .name = "DCI",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 32, .name = "DUN",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 33, .name = "DUN",
		.num_elements = 64, .local_elements = 0, .event_ring = 3,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 50, .name = "ADSP_0",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 51, .name = "ADSP_1",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 52, .name = "SLPI_0",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 53, .name = "SLPI_1",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 70, .name = "ADSP_2",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 71, .name = "ADSP_3",
		.num_elements = 64, .local_elements = 0, .event_ring = 4,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 72, .name = "SLPI_2",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 73, .name = "SLPI_3",
		.num_elements = 64, .local_elements = 0, .event_ring = 5,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 80, .name = "AUDIO_VOICE_0",
		.num_elements = 32, .local_elements = 0, .event_ring = 0,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 100, .name = "IP_HW0",
		.num_elements = 512, .local_elements = 0, .event_ring = 7,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = true, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 101, .name = "IP_HW0",
		.num_elements = 512, .local_elements = 0, .event_ring = 8,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 102, .name = "IP_HW_ADPL",
		.num_elements = 1, .local_elements = 0, .event_ring = 9,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 103, .name = "IP_HW_QDSS",
		.num_elements = 128, .local_elements = 0, .event_ring = 10,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 104, .name = "IP_HW0_RSC",
		.num_elements = 512, .local_elements = 3078, .event_ring = 8,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_ENABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = MHI_CH_TYPE_INBOUND_COALESCED,
	},
	{
		.num = 105, .name = "IP_HW_MHIP_0",
		.num_elements = 1, .local_elements = 0, .event_ring = 11,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 106, .name = "IP_HW_MHIP_0",
		.num_elements = 1, .local_elements = 0, .event_ring = 12,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 107, .name = "IP_HW_MHIP_1",
		.num_elements = 1, .local_elements = 0, .event_ring = 13,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 108, .name = "IP_HW_MHIP_1",
		.num_elements = 1, .local_elements = 0, .event_ring = 14,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = true, .offload_channel = true,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 109, .name = "RMNET_CTL",
		.num_elements = 128, .local_elements = 0, .event_ring = 15,
		.dir = DMA_TO_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
	{
		.num = 110, .name = "RMNET_CTL",
		.num_elements = 128, .local_elements = 0, .event_ring = 16,
		.dir = DMA_FROM_DEVICE, .ee_mask = BIT(MHI_EE_AMSS), .pollcfg = 0,
		.doorbell = MHI_DB_BRST_DISABLE, .lpm_notify = false, .offload_channel = false,
		.doorbell_mode_switch = false, .auto_queue = false, .wake_capable = false,
		.type = 0,
	},
};

static struct mhi_event_config sdx55m_mhi_events[] = {
	{
		.num_elements = 32, .irq_moderation_ms = 0, .irq = 1,
		.channel = U32_MAX, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_CTRL, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 2,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 3,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 256, .irq_moderation_ms = 0, .irq = 4,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 512, .irq_moderation_ms = 5, .irq = 0,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 512, .irq_moderation_ms = 5, .irq = 0,
		.channel = U32_MAX, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 64, .irq_moderation_ms = 0, .irq = 0,
		.channel = U32_MAX, .priority = 2, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = false, .client_managed = false, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 0, .irq = 5,
		.channel = 100, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 2048, .irq_moderation_ms = 0, .irq = 6,
		.channel = 101, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 102, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 5, .irq = 7,
		.channel = 103, .priority = 1, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 105, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 106, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 107, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 0, .irq_moderation_ms = 0, .irq = 0,
		.channel = 108, .priority = 1, .mode = MHI_DB_BRST_ENABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = true, .offload_channel = true,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 1, .irq = 8,
		.channel = 109, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
	{
		.num_elements = 1024, .irq_moderation_ms = 0, .irq = 9,
		.channel = 110, .priority = 0, .mode = MHI_DB_BRST_DISABLE,
		.data_type = MHI_ER_DATA, .hardware_event = true, .client_managed = false, .offload_channel = false,
	},
};

static const struct mhi_controller_config sdx55m_mhi_config = {
	.max_channels = 111,
	.timeout_ms = 2000,
	.buf_len = 0x8000,
	.num_channels = ARRAY_SIZE(sdx55m_mhi_channels),
	.ch_cfg = sdx55m_mhi_channels,
	.num_events = ARRAY_SIZE(sdx55m_mhi_events),
	.event_cfg = sdx55m_mhi_events,
};

static const struct mhi_channel_config modem_qcom_v1_mhi_channels[] = {
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 16, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 16, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 4, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 4, 0),
	MHI_CHANNEL_CONFIG_UL(14, "QMI", 4, 0),
	MHI_CHANNEL_CONFIG_DL(15, "QMI", 4, 0),
	MHI_CHANNEL_CONFIG_UL(20, "IPCR", 8, 0),
	MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(21, "IPCR", 8, 0),
	MHI_CHANNEL_CONFIG_UL_FP(34, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_DL_FP(35, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0", 128, 3),
};

static struct mhi_event_config modem_qcom_v1_mhi_events[] = {
	/* first ring is control+data ring */
	MHI_EVENT_CONFIG_CTRL(0, 64),
	/* DIAG dedicated event ring */
	MHI_EVENT_CONFIG_DATA(1, 128),
	/* Hardware channels request dedicated hardware event rings */
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 2048, 101)
};

static const struct mhi_controller_config modem_qcom_v1_mhiv_config = {
	.max_channels = 128,
	.timeout_ms = 8000,
	.num_channels = ARRAY_SIZE(modem_qcom_v1_mhi_channels),
	.ch_cfg = modem_qcom_v1_mhi_channels,
	.num_events = ARRAY_SIZE(modem_qcom_v1_mhi_events),
	.event_cfg = modem_qcom_v1_mhi_events,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx65_info = {
	.name = "qcom-sdx65m",
	.fw = "qcom/sdx65m/xbl.elf",
	.edl = "qcom/sdx65m/edl.mbn",
	.config = &modem_qcom_v1_mhiv_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = false,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx55_info = {
	.name = "sm8250-sdx55m",
	/* /vendor/firmware_mnt/image is in firmware_class.path */
	.fw = "sdx55m/sbl1.mbn",
	.edl = "sdx55m/edl.mbn",
	.config = &sdx55m_mhi_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_pci_dev_info mhi_qcom_sdx24_info = {
	.name = "qcom-sdx24",
	.edl = "qcom/prog_firehose_sdx24.mbn",
	.config = &modem_qcom_v1_mhiv_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = true,
};

static const struct mhi_channel_config mhi_quectel_em1xx_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "NMEA", 32, 0),
	MHI_CHANNEL_CONFIG_DL(1, "NMEA", 32, 0),
	MHI_CHANNEL_CONFIG_UL_SBL(2, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_DL_SBL(3, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	/* The EDL firmware is a flash-programmer exposing firehose protocol */
	MHI_CHANNEL_CONFIG_UL_FP(34, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_DL_FP(35, "FIREHOSE", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_quectel_em1xx_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101)
};

static const struct mhi_controller_config modem_quectel_em1xx_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_quectel_em1xx_channels),
	.ch_cfg = mhi_quectel_em1xx_channels,
	.num_events = ARRAY_SIZE(mhi_quectel_em1xx_events),
	.event_cfg = mhi_quectel_em1xx_events,
};

static const struct mhi_pci_dev_info mhi_quectel_em1xx_info = {
	.name = "quectel-em1xx",
	.edl = "qcom/prog_firehose_sdx24.mbn",
	.config = &modem_quectel_em1xx_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = true,
};

static const struct mhi_channel_config mhi_foxconn_sdx55_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "LOOPBACK", 32, 0),
	MHI_CHANNEL_CONFIG_DL(1, "LOOPBACK", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 32, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_foxconn_sdx55_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101)
};

static const struct mhi_controller_config modem_foxconn_sdx55_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_foxconn_sdx55_channels),
	.ch_cfg = mhi_foxconn_sdx55_channels,
	.num_events = ARRAY_SIZE(mhi_foxconn_sdx55_events),
	.event_cfg = mhi_foxconn_sdx55_events,
};

static const struct mhi_pci_dev_info mhi_foxconn_sdx55_info = {
	.name = "foxconn-sdx55",
	.fw = "qcom/sdx55m/sbl1.mbn",
	.edl = "qcom/sdx55m/edl.mbn",
	.config = &modem_foxconn_sdx55_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_channel_config mhi_mv31_channels[] = {
	MHI_CHANNEL_CONFIG_UL(0, "LOOPBACK", 64, 0),
	MHI_CHANNEL_CONFIG_DL(1, "LOOPBACK", 64, 0),
	/* MBIM Control Channel */
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 64, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 64, 0),
	/* MBIM Data Channel */
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 512, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 512, 3),
};

static struct mhi_event_config mhi_mv31_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 256),
	MHI_EVENT_CONFIG_DATA(1, 256),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 1024, 101),
};

static const struct mhi_controller_config modem_mv31_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_mv31_channels),
	.ch_cfg = mhi_mv31_channels,
	.num_events = ARRAY_SIZE(mhi_mv31_events),
	.event_cfg = mhi_mv31_events,
};

static const struct mhi_pci_dev_info mhi_mv31_info = {
	.name = "cinterion-mv31",
	.config = &modem_mv31_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
};

static const struct mhi_channel_config mhi_telit_fn980_hw_v1_channels[] = {
	MHI_CHANNEL_CONFIG_UL(14, "QMI", 32, 0),
	MHI_CHANNEL_CONFIG_DL(15, "QMI", 32, 0),
	MHI_CHANNEL_CONFIG_UL(20, "IPCR", 16, 0),
	MHI_CHANNEL_CONFIG_DL_AUTOQUEUE(21, "IPCR", 16, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0", 128, 1),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0", 128, 2),
};

static struct mhi_event_config mhi_telit_fn980_hw_v1_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_HW_DATA(1, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(2, 2048, 101)
};

static struct mhi_controller_config modem_telit_fn980_hw_v1_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_telit_fn980_hw_v1_channels),
	.ch_cfg = mhi_telit_fn980_hw_v1_channels,
	.num_events = ARRAY_SIZE(mhi_telit_fn980_hw_v1_events),
	.event_cfg = mhi_telit_fn980_hw_v1_events,
};

static const struct mhi_pci_dev_info mhi_telit_fn980_hw_v1_info = {
	.name = "telit-fn980-hwv1",
	.fw = "qcom/sdx55m/sbl1.mbn",
	.edl = "qcom/sdx55m/edl.mbn",
	.config = &modem_telit_fn980_hw_v1_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.mru_default = 32768,
	.sideband_wake = false,
};

static const struct mhi_channel_config mhi_telit_fn990_channels[] = {
	MHI_CHANNEL_CONFIG_UL_SBL(2, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_DL_SBL(3, "SAHARA", 32, 0),
	MHI_CHANNEL_CONFIG_UL(4, "DIAG", 64, 1),
	MHI_CHANNEL_CONFIG_DL(5, "DIAG", 64, 1),
	MHI_CHANNEL_CONFIG_UL(12, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_DL(13, "MBIM", 32, 0),
	MHI_CHANNEL_CONFIG_UL(32, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_DL(33, "DUN", 32, 0),
	MHI_CHANNEL_CONFIG_HW_UL(100, "IP_HW0_MBIM", 128, 2),
	MHI_CHANNEL_CONFIG_HW_DL(101, "IP_HW0_MBIM", 128, 3),
};

static struct mhi_event_config mhi_telit_fn990_events[] = {
	MHI_EVENT_CONFIG_CTRL(0, 128),
	MHI_EVENT_CONFIG_DATA(1, 128),
	MHI_EVENT_CONFIG_HW_DATA(2, 1024, 100),
	MHI_EVENT_CONFIG_HW_DATA(3, 2048, 101)
};

static const struct mhi_controller_config modem_telit_fn990_config = {
	.max_channels = 128,
	.timeout_ms = 20000,
	.num_channels = ARRAY_SIZE(mhi_telit_fn990_channels),
	.ch_cfg = mhi_telit_fn990_channels,
	.num_events = ARRAY_SIZE(mhi_telit_fn990_events),
	.event_cfg = mhi_telit_fn990_events,
};

static const struct mhi_pci_dev_info mhi_telit_fn990_info = {
	.name = "telit-fn990",
	.config = &modem_telit_fn990_config,
	.bar_num = MHI_PCI_DEFAULT_BAR_NUM,
	.dma_data_width = 32,
	.sideband_wake = false,
	.mru_default = 32768,
};

static const struct pci_device_id mhi_pci_id_table[] = {
	/* Telit FN980 hardware revision v1 */
	{ PCI_DEVICE_SUB(PCI_VENDOR_ID_QCOM, 0x0306, 0x1C5D, 0x2000),
		.driver_data = (kernel_ulong_t) &mhi_telit_fn980_hw_v1_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0306),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx55_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0304),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx24_info },
	/* Telit FN990 */
	{ PCI_DEVICE_SUB(PCI_VENDOR_ID_QCOM, 0x0308, 0x1c5d, 0x2010),
		.driver_data = (kernel_ulong_t) &mhi_telit_fn990_info },
	{ PCI_DEVICE(0x1eac, 0x1001), /* EM120R-GL (sdx24) */
		.driver_data = (kernel_ulong_t) &mhi_quectel_em1xx_info },
	{ PCI_DEVICE(0x1eac, 0x1002), /* EM160R-GL (sdx24) */
		.driver_data = (kernel_ulong_t) &mhi_quectel_em1xx_info },
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x0308),
		.driver_data = (kernel_ulong_t) &mhi_qcom_sdx65_info },
	/* T99W175 (sdx55), Both for eSIM and Non-eSIM */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0ab),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* DW5930e (sdx55), With eSIM, It's also T99W175 */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0b0),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* DW5930e (sdx55), Non-eSIM, It's also T99W175 */
	{ PCI_DEVICE(PCI_VENDOR_ID_FOXCONN, 0xe0b1),
		.driver_data = (kernel_ulong_t) &mhi_foxconn_sdx55_info },
	/* MV31-W (Cinterion) */
	{ PCI_DEVICE(0x1269, 0x00b3),
		.driver_data = (kernel_ulong_t) &mhi_mv31_info },
	{  }
};
MODULE_DEVICE_TABLE(pci, mhi_pci_id_table);
MODULE_VERSION("sm8250-sdx55m-r9");

enum mhi_pci_device_status {
	MHI_PCI_DEV_STARTED,
	MHI_PCI_DEV_SUSPENDED,
	MHI_PCI_DEV_REGISTERED,
	MHI_PCI_DEV_PREPARED,
	MHI_PCI_DEV_RPM_ACTIVE,
	MHI_PCI_DEV_LINK_SUSPENDED,
	MHI_PCI_DEV_SYS_LINK_OFF,
	MHI_PCI_DEV_ESOC_TRANSITION,
	MHI_PCI_DEV_LINK_DOWN_GUARD,
	MHI_PCI_DEV_HW_CRASHED,
	MHI_PCI_DEV_REMOVING,
};

enum mhi_pci_deadman_state {
	MHI_DEADMAN_HEALTHY = 0,
	MHI_DEADMAN_SUSPECT = 1,
	MHI_DEADMAN_CONFIRMED = 2,
	MHI_DEADMAN_RECOVERING = 3,
	MHI_DEADMAN_FAILED_LATCHED = 4,
};

struct mhi_pci_deadman_ctx {
	spinlock_t lock;
	enum mhi_pci_deadman_state state;
	bool baseline_valid;
	u32 stall_ticks;
	u32 last_net_gen;
	u64 last_tx_done_total;
	u64 last_rx_packets;
	u64 last_hw_msi_total;
	u32 confirm_gen;
	char report_reason[64];
};

struct mhi_pci_device {
	struct mhi_controller mhi_cntrl;
	const struct mhi_controller_config *cfg;
	struct pci_saved_state *pci_state;
	struct work_struct recovery_work;
	struct delayed_work bringup_work;
	struct delayed_work amss_ready_work;
	atomic_t amss_poll_tries;
	struct timer_list health_check_timer;
	struct mutex pm_mutex;
	struct esoc_client_hook esoc_hook;
	bool esoc_hook_registered;
	bool s2idle_retained; /* protected by pm_mutex */
	int sys_resume_early_err; /* protected by pm_mutex */
	unsigned long status;
	struct work_struct link_recover_work;
	struct work_struct deadman_report_work;
	atomic_t link_recover_cnt;
	atomic_t recovery_gen;
	atomic_t mdm_crash_seq;
	struct pci_saved_state *sys_pci_state;
	struct mhi_pci_deadman_ctx deadman;
};

static DEFINE_SPINLOCK(mhi_net_health_lock);
static const struct mhi_net_health_ops *mhi_net_health_ops_ptr;
static void *mhi_net_health_priv;

int mhi_pci_register_net_health_ops(const struct mhi_net_health_ops *ops,
				    void *priv)
{
	unsigned long flags;

	if (!ops || !ops->query)
		return -EINVAL;

	spin_lock_irqsave(&mhi_net_health_lock, flags);
	mhi_net_health_ops_ptr = ops;
	mhi_net_health_priv = priv;
	spin_unlock_irqrestore(&mhi_net_health_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(mhi_pci_register_net_health_ops);

void mhi_pci_unregister_net_health_ops(const struct mhi_net_health_ops *ops,
				       void *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&mhi_net_health_lock, flags);
	if (mhi_net_health_ops_ptr == ops && mhi_net_health_priv == priv) {
		mhi_net_health_ops_ptr = NULL;
		mhi_net_health_priv = NULL;
	}
	spin_unlock_irqrestore(&mhi_net_health_lock, flags);
}
EXPORT_SYMBOL_GPL(mhi_pci_unregister_net_health_ops);

static int mhi_pci_query_net_health(struct mhi_net_tx_health *out)
{
	unsigned long flags;
	int ret = -ENODEV;

	spin_lock_irqsave(&mhi_net_health_lock, flags);
	if (mhi_net_health_ops_ptr && mhi_net_health_ops_ptr->query)
		ret = mhi_net_health_ops_ptr->query(mhi_net_health_priv, out);
	spin_unlock_irqrestore(&mhi_net_health_lock, flags);
	return ret;
}

static void mhi_pci_freeze_net_trace(void)
{
	unsigned long flags;

	spin_lock_irqsave(&mhi_net_health_lock, flags);
	if (mhi_net_health_ops_ptr && mhi_net_health_ops_ptr->freeze_trace)
		mhi_net_health_ops_ptr->freeze_trace(mhi_net_health_priv);
	spin_unlock_irqrestore(&mhi_net_health_lock, flags);
}

static u64 mhi_pci_sum_msi_irqs(struct mhi_controller *mhi_cntrl)
{
	u64 total = 0;
	u32 i;

	if (!mhi_cntrl->irq || !mhi_cntrl->nr_irqs)
		return 0;

	for (i = 0; i < mhi_cntrl->nr_irqs; i++) {
		if (mhi_cntrl->irq[i] > 0)
			total += kstat_irqs_usr(mhi_cntrl->irq[i]);
	}
	return total;
}

static u64 mhi_pci_sum_ip_hw0_msi_irqs(struct mhi_controller *mhi_cntrl,
				       u64 *ul_msi_out, u64 *dl_msi_out)
{
	u64 ul_msi = 0, dl_msi = 0;
	u32 i;

	if (mhi_cntrl->mhi_event && mhi_cntrl->irq && mhi_cntrl->nr_irqs) {
		for (i = 0; i < mhi_cntrl->total_ev_rings; i++) {
			struct mhi_event *ev = &mhi_cntrl->mhi_event[i];
			u64 cnt;

			if (ev->offload_ev || !ev->hw_ring)
				continue;
			if (ev->chan != 100 && ev->chan != 101)
				continue;
			if (ev->irq >= mhi_cntrl->nr_irqs ||
			    mhi_cntrl->irq[ev->irq] <= 0)
				continue;

			cnt = kstat_irqs_usr(mhi_cntrl->irq[ev->irq]);
			if (ev->chan == 100)
				ul_msi += cnt;
			else
				dl_msi += cnt;
		}
	}

	if (ul_msi_out)
		*ul_msi_out = ul_msi;
	if (dl_msi_out)
		*dl_msi_out = dl_msi;
	return ul_msi + dl_msi;
}

static long mhi_pci_ring_ptr_idx(const struct mhi_ring *ring, void *ptr)
{
	if (!ring || !ring->base || !ring->el_size || !ptr)
		return -1;
	if (ptr < ring->base || ptr >= ring->base + ring->len)
		return -1;
	return (long)((u8 *)ptr - (u8 *)ring->base) / (long)ring->el_size;
}

static long mhi_pci_ring_dma_idx(const struct mhi_ring *ring, dma_addr_t addr)
{
	if (!ring || !ring->el_size || !ring->len)
		return -1;
	if (addr < ring->iommu_base || addr >= ring->iommu_base + ring->len)
		return -1;
	return (long)(addr - ring->iommu_base) / (long)ring->el_size;
}

static void mhi_pci_log_ip_hw0_ring_snap(struct mhi_controller *mhi_cntrl,
					 const char *tag)
{
	struct device *dev = mhi_cntrl->cntrl_dev;
	struct mhi_ctxt *ctxt = READ_ONCE(mhi_cntrl->mhi_ctxt);
	struct mhi_chan *ch_ul, *ch_dl;
	struct mhi_event *ev_ul = NULL, *ev_dl = NULL;
	long ul_rp, ul_wp, ul_crp = -1, ul_cwp = -1;
	long dl_rp, dl_wp, dl_crp = -1, dl_cwp = -1;
	long er_ul_lrp = -1, er_ul_drp = -1, er_ul_wp = -1;
	long er_dl_lrp = -1, er_dl_drp = -1, er_dl_wp = -1;
	u64 ul_msi = 0, dl_msi = 0;
	bool has_head = false;
	size_t head_bi_len = 0, head_hdr_len = 0;
	unsigned int head_skb_len = 0, head_data_len = 0, head_headlen = 0;
	unsigned int head_gso_type = 0;
	u8 head_ip_summed = 0, head_nr_frags = 0;
	u8 head_hdr[48];
	unsigned long flags;

	if (!mhi_cntrl->mhi_chan || mhi_cntrl->max_chan <= 101)
		return;

	ch_ul = &mhi_cntrl->mhi_chan[100];
	ch_dl = &mhi_cntrl->mhi_chan[101];
	ul_rp = mhi_pci_ring_ptr_idx(&ch_ul->tre_ring, READ_ONCE(ch_ul->tre_ring.rp));
	ul_wp = mhi_pci_ring_ptr_idx(&ch_ul->tre_ring, READ_ONCE(ch_ul->tre_ring.wp));
	dl_rp = mhi_pci_ring_ptr_idx(&ch_dl->tre_ring, READ_ONCE(ch_dl->tre_ring.rp));
	dl_wp = mhi_pci_ring_ptr_idx(&ch_dl->tre_ring, READ_ONCE(ch_dl->tre_ring.wp));

	if (ctxt && ctxt->chan_ctxt) {
		ul_crp = mhi_pci_ring_dma_idx(&ch_ul->tre_ring,
					      le64_to_cpu(ctxt->chan_ctxt[100].rp));
		ul_cwp = mhi_pci_ring_dma_idx(&ch_ul->tre_ring,
					      le64_to_cpu(ctxt->chan_ctxt[100].wp));
		dl_crp = mhi_pci_ring_dma_idx(&ch_dl->tre_ring,
					      le64_to_cpu(ctxt->chan_ctxt[101].rp));
		dl_cwp = mhi_pci_ring_dma_idx(&ch_dl->tre_ring,
					      le64_to_cpu(ctxt->chan_ctxt[101].wp));
	}

	if (mhi_cntrl->mhi_event && ctxt && ctxt->er_ctxt) {
		if (ch_ul->er_index < mhi_cntrl->total_ev_rings)
			ev_ul = &mhi_cntrl->mhi_event[ch_ul->er_index];
		if (ch_dl->er_index < mhi_cntrl->total_ev_rings)
			ev_dl = &mhi_cntrl->mhi_event[ch_dl->er_index];
		if (ev_ul) {
			er_ul_lrp = mhi_pci_ring_ptr_idx(&ev_ul->ring,
							 READ_ONCE(ev_ul->ring.rp));
			er_ul_drp = mhi_pci_ring_dma_idx(&ev_ul->ring,
							 le64_to_cpu(ctxt->er_ctxt[ev_ul->er_index].rp));
			er_ul_wp = mhi_pci_ring_dma_idx(&ev_ul->ring,
							le64_to_cpu(ctxt->er_ctxt[ev_ul->er_index].wp));
		}
		if (ev_dl) {
			er_dl_lrp = mhi_pci_ring_ptr_idx(&ev_dl->ring,
							 READ_ONCE(ev_dl->ring.rp));
			er_dl_drp = mhi_pci_ring_dma_idx(&ev_dl->ring,
							 le64_to_cpu(ctxt->er_ctxt[ev_dl->er_index].rp));
			er_dl_wp = mhi_pci_ring_dma_idx(&ev_dl->ring,
							le64_to_cpu(ctxt->er_ctxt[ev_dl->er_index].wp));
		}
	}

	write_lock_irqsave(&ch_ul->lock, flags);
	if (ch_ul->ch_state == MHI_CH_STATE_ENABLED &&
	    ch_ul->tre_ring.base && ch_ul->buf_ring.base &&
	    ch_ul->tre_ring.rp != ch_ul->tre_ring.wp &&
	    ch_ul->buf_ring.rp != ch_ul->buf_ring.wp) {
		struct mhi_buf_info *bi = ch_ul->buf_ring.rp;
		struct sk_buff *skb = (!bi->pre_mapped && bi->cb_buf) ?
			(struct sk_buff *)bi->cb_buf : NULL;

		has_head = true;
		head_bi_len = bi->len;
		head_hdr_len = min_t(size_t, sizeof(head_hdr), bi->len);
		if (skb) {
			head_skb_len = skb->len;
			head_data_len = skb->data_len;
			head_headlen = skb_headlen(skb);
			head_ip_summed = skb->ip_summed;
			head_nr_frags = skb_shinfo(skb)->nr_frags;
			head_gso_type = skb_shinfo(skb)->gso_type;
			head_hdr_len = min_t(size_t, head_hdr_len, head_headlen);
		}
		if (bi->v_addr && head_hdr_len)
			memcpy(head_hdr, bi->v_addr, head_hdr_len);
		else
			head_hdr_len = 0;
	}
	write_unlock_irqrestore(&ch_ul->lock, flags);

	mhi_pci_sum_ip_hw0_msi_irqs(mhi_cntrl, &ul_msi, &dl_msi);

	dev_warn(dev,
		 "%s: %s IP_HW0 snap ch100(st=%d db=%u rp=%ld wp=%ld ctxt=%ld/%ld) ch101(st=%d db=%u rp=%ld wp=%ld ctxt=%ld/%ld) er%u(lrp=%ld drp=%ld wp=%ld msi=%llu) er%u(lrp=%ld drp=%ld wp=%ld msi=%llu)\n",
		 MHI_PCI_BUILD_ID, tag,
		 ch_ul->ch_state, ch_ul->db_cfg.db_mode ? 1 : 0,
		 ul_rp, ul_wp, ul_crp, ul_cwp,
		 ch_dl->ch_state, ch_dl->db_cfg.db_mode ? 1 : 0,
		 dl_rp, dl_wp, dl_crp, dl_cwp,
		 ch_ul->er_index, er_ul_lrp, er_ul_drp, er_ul_wp, ul_msi,
		 ch_dl->er_index, er_dl_lrp, er_dl_drp, er_dl_wp, dl_msi);
	if (has_head) {
		dev_warn(dev,
			 "%s: %s IP_HW0 head skb bi_len=%zu skb_len=%u data_len=%u headlen=%u ip_summed=%u nr_frags=%u gso=0x%x\n",
			 MHI_PCI_BUILD_ID, tag, head_bi_len, head_skb_len,
			 head_data_len, head_headlen, head_ip_summed,
			 head_nr_frags, head_gso_type);
		if (head_hdr_len)
			dev_warn(dev, "%s: %s IP_HW0 head hdr(%zu): %*ph\n",
				 MHI_PCI_BUILD_ID, tag, head_hdr_len,
				 (int)head_hdr_len, head_hdr);
	}
}

static void mhi_pci_deadman_reset_baseline(struct mhi_pci_device *mhi_pdev,
					   bool clear_latched)
{
	unsigned long flags;

	spin_lock_irqsave(&mhi_pdev->deadman.lock, flags);
	mhi_pdev->deadman.baseline_valid = false;
	mhi_pdev->deadman.stall_ticks = 0;
	if (clear_latched || mhi_pdev->deadman.state != MHI_DEADMAN_FAILED_LATCHED) {
		mhi_pdev->deadman.state = MHI_DEADMAN_HEALTHY;
		deadman_state = MHI_DEADMAN_HEALTHY;
	}
	spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);
}

static bool mhi_pci_modem_hw_crashed(const struct mhi_pci_device *mhi_pdev)
{
	return atomic_read(&esoc_mdm_crashed) ||
	       test_bit(MHI_PCI_DEV_HW_CRASHED, &mhi_pdev->status);
}

static int mhi_pci_read_reg(struct mhi_controller *mhi_cntrl,
			    void __iomem *addr, u32 *out)
{
	struct mhi_pci_device *mhi_pdev = container_of(mhi_cntrl,
						       struct mhi_pci_device,
						       mhi_cntrl);

	if (unlikely(mhi_pci_modem_hw_crashed(mhi_pdev) ||
		     test_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status) ||
		     test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) ||
		     test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status))) {
		*out = U32_MAX;
		return -EIO;
	}
	*out = readl(addr);
	return 0;
}

static void mhi_pci_write_reg(struct mhi_controller *mhi_cntrl,
			      void __iomem *addr, u32 val)
{
	struct mhi_pci_device *mhi_pdev = container_of(mhi_cntrl,
						       struct mhi_pci_device,
						       mhi_cntrl);

	if (unlikely(mhi_pci_modem_hw_crashed(mhi_pdev) ||
		     test_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status) ||
		     test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) ||
		     test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)))
		return;
	writel(val, addr);
}

#define MHI_AMSS_POLL_INTERVAL_MS	50
#define MHI_AMSS_POLL_MAX_TRIES		300

struct mhi_amss_probe_state {
	bool has_ipcr;
	bool has_efs;
	bool has_ip_hw0;
	bool has_rmnet_ctl;
};

static int mhi_pci_check_amss_child(struct device *dev, void *data)
{
	struct mhi_amss_probe_state *st = data;
	struct mhi_device *mhi_dev = to_mhi_device(dev);

	if (!mhi_dev || !mhi_dev->name || !READ_ONCE(dev->driver))
		return 0;

	if (!strcmp(mhi_dev->name, "IPCR"))
		st->has_ipcr = true;
	else if (!strcmp(mhi_dev->name, "EFS"))
		st->has_efs = true;
	else if (!strcmp(mhi_dev->name, "IP_HW0"))
		st->has_ip_hw0 = true;
	else if (!strcmp(mhi_dev->name, "RMNET_CTL"))
		st->has_rmnet_ctl = true;

	return 0;
}

static void mhi_pci_amss_ready_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(to_delayed_work(work),
						       struct mhi_pci_device,
						       amss_ready_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	struct mhi_amss_probe_state st = { 0 };
	struct net_device *ndev;
	bool has_net;
	int tries;

	if (!test_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status) ||
	    !test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status) ||
	    mhi_pci_modem_hw_crashed(mhi_pdev) ||
	    !mhi_cntrl->mhi_dev)
		return;

	if (READ_ONCE(mhi_cntrl->ee) != MHI_EE_AMSS)
		return;

	device_for_each_child(&mhi_cntrl->mhi_dev->dev, &st,
			      mhi_pci_check_amss_child);

	ndev = dev_get_by_name(&init_net, "rmnet_mhi0");
	has_net = (ndev != NULL);
	if (ndev)
		dev_put(ndev);

	tries = atomic_inc_return(&mhi_pdev->amss_poll_tries);
	if (st.has_ipcr && st.has_efs && st.has_ip_hw0 &&
	    st.has_rmnet_ctl && has_net) {
		dev_info(&pdev->dev,
			 "%s: AMSS channels ready (ipcr/efs/ip_hw0/rmnet_ctl + rmnet_mhi0) after %d poll(s)\n",
			 MHI_PCI_BUILD_ID, tries);
		esoc_set_amss_ready(0, true);
		return;
	}

	if (tries < MHI_AMSS_POLL_MAX_TRIES) {
		schedule_delayed_work(&mhi_pdev->amss_ready_work,
				      msecs_to_jiffies(MHI_AMSS_POLL_INTERVAL_MS));
		return;
	}

	dev_warn(&pdev->dev,
		 "%s: AMSS channel readiness timed out (ipcr=%d efs=%d ip_hw0=%d rmnet_ctl=%d net=%d)\n",
		 MHI_PCI_BUILD_ID, st.has_ipcr, st.has_efs,
		 st.has_ip_hw0, st.has_rmnet_ctl, has_net);
}

static void mhi_pci_status_cb(struct mhi_controller *mhi_cntrl,
			      enum mhi_callback cb)
{
	struct mhi_pci_device *mhi_pdev = container_of(mhi_cntrl,
						       struct mhi_pci_device,
						       mhi_cntrl);
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);

	switch (cb) {
	case MHI_CB_FATAL_ERROR:
	case MHI_CB_SYS_ERROR:
		dev_warn(&pdev->dev, "firmware crashed (%u)\n", cb);
		cancel_delayed_work(&mhi_pdev->amss_ready_work);
		esoc_set_amss_ready(0, false);
		pm_runtime_forbid(&pdev->dev);
		break;
	case MHI_CB_EE_MISSION_MODE:
		pm_runtime_allow(&pdev->dev);
		atomic_set(&mhi_pdev->amss_poll_tries, 0);
		schedule_delayed_work(&mhi_pdev->amss_ready_work, 0);
		break;
	default:
		break;
	}
}

static void mhi_pci_wake_get_nop(struct mhi_controller *mhi_cntrl, bool force)
{
	/* no-op */
}

static void mhi_pci_wake_put_nop(struct mhi_controller *mhi_cntrl, bool override)
{
	/* no-op */
}

static void mhi_pci_wake_toggle_nop(struct mhi_controller *mhi_cntrl)
{
	/* no-op */
}

static bool mhi_pci_is_alive(struct mhi_controller *mhi_cntrl)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	u16 vendor = 0;

	if (pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor))
		return false;

	if (vendor == (u16) ~0 || vendor == 0)
		return false;

	return true;
}

static int mhi_pci_claim(struct mhi_controller *mhi_cntrl,
			 unsigned int bar_num, u64 dma_mask)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	err = pcim_enable_device(pdev);
	if (err) {
		dev_err(&pdev->dev, "failed to enable pci device: %d\n", err);
		return err;
	}

	mhi_cntrl->regs = pcim_iomap_region(pdev, bar_num, pci_name(pdev));
	if (IS_ERR(mhi_cntrl->regs)) {
		err = PTR_ERR(mhi_cntrl->regs);
		dev_err(&pdev->dev, "failed to map pci region: %d\n", err);
		return err;
	}
	mhi_cntrl->reg_len = pci_resource_len(pdev, bar_num);

	err = dma_set_mask_and_coherent(&pdev->dev, dma_mask);
	if (err) {
		dev_err(&pdev->dev, "Cannot set proper DMA mask\n");
		return err;
	}

	pci_set_master(pdev);

	return 0;
}

static int mhi_pci_get_irqs(struct mhi_controller *mhi_cntrl,
			    const struct mhi_controller_config *mhi_cntrl_config)
{
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int nr_vectors, i;
	int *irq;

	/*
	 * Alloc one MSI vector for BHI + one vector per event ring, ideally...
	 * No explicit pci_free_irq_vectors required, done by pcim_release.
	 */
	mhi_cntrl->nr_irqs = 1 + mhi_cntrl_config->num_events;

	dev_info(&pdev->dev,
		 "%s: requesting up to %d MSI vectors (1 BHI + %d event rings)\n",
		 MHI_PCI_BUILD_ID, mhi_cntrl->nr_irqs,
		 mhi_cntrl_config->num_events);
	nr_vectors = pci_alloc_irq_vectors(pdev, 1, mhi_cntrl->nr_irqs,
					   PCI_IRQ_MSI);
	dev_info(&pdev->dev, "%s: pci_alloc_irq_vectors(1..%d) = %d\n",
		 MHI_PCI_BUILD_ID, mhi_cntrl->nr_irqs, nr_vectors);
	if (nr_vectors < 0) {
		/*
		 * pci-msm's MSI domain positions a multi-vector allocation with
		 * align_mask = nvec - 1 and ENOSPCs when the aligned window does
		 * not fit.  This driver supports a single shared vector, so retry
		 * with that before giving up.
		 */
		int err = nr_vectors;

		dev_err(&pdev->dev,
			"%s: MSI allocation of %d vectors failed: %d; retrying with 1 shared vector\n",
			MHI_PCI_BUILD_ID, mhi_cntrl->nr_irqs, err);
		nr_vectors = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
		dev_err(&pdev->dev,
			"%s: shared pci_alloc_irq_vectors(1..1) = %d\n",
			MHI_PCI_BUILD_ID, nr_vectors);
		if (nr_vectors < 0) {
			dev_err(&pdev->dev,
				"Error allocating MSI vectors %d (shared fallback %d)\n",
				err, nr_vectors);
			return nr_vectors;
		}
	}

	if (nr_vectors < mhi_cntrl->nr_irqs) {
		dev_warn(&pdev->dev, "using shared MSI\n");

		/* Patch msi vectors, use only one (shared) */
		for (i = 0; i < mhi_cntrl_config->num_events; i++)
			mhi_cntrl_config->event_cfg[i].irq = 0;
		mhi_cntrl->nr_irqs = 1;
	}

	irq = devm_kcalloc(&pdev->dev, mhi_cntrl->nr_irqs, sizeof(int), GFP_KERNEL);
	if (!irq)
		return -ENOMEM;

	for (i = 0; i < mhi_cntrl->nr_irqs; i++) {
		int vector = i >= nr_vectors ? (nr_vectors - 1) : i;

		irq[i] = pci_irq_vector(pdev, vector);
		if (irq[i] < 0) {
			dev_err(&pdev->dev,
				"%s: pci_irq_vector(%d) = %d\n",
				MHI_PCI_BUILD_ID, vector, irq[i]);
			return irq[i];
		}
	}

	mhi_cntrl->irq = irq;
	dev_info(&pdev->dev, "%s: %d MSI vector(s), irq[0]=%d\n",
		 MHI_PCI_BUILD_ID, mhi_cntrl->nr_irqs, irq[0]);

	return 0;
}

static int mhi_pci_runtime_get(struct mhi_controller *mhi_cntrl)
{
	/* The runtime_get() MHI callback means:
	 *    Do whatever is requested to leave M3.
	 */
	return pm_runtime_get(mhi_cntrl->cntrl_dev);
}

static void mhi_pci_runtime_put(struct mhi_controller *mhi_cntrl)
{
	/* The runtime_put() MHI callback means:
	 *    Device can be moved in M3 state.
	 */
	pm_runtime_mark_last_busy(mhi_cntrl->cntrl_dev);
	pm_runtime_put(mhi_cntrl->cntrl_dev);
}

static void mhi_pci_recovery_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(work, struct mhi_pci_device,
						       recovery_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	if (system_state != SYSTEM_RUNNING || mhi_pci_modem_hw_crashed(mhi_pdev))
		return;

	dev_warn(&pdev->dev, "device recovery started\n");

	timer_delete(&mhi_pdev->health_check_timer);
	cancel_delayed_work_sync(&mhi_pdev->amss_ready_work);
	esoc_set_amss_ready(0, false);
	pm_runtime_forbid(&pdev->dev);

	/* Clean up MHI state (always clear PREPARED to prevent double unprepare) */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, false);
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	pci_set_power_state(pdev, PCI_D0);
	pci_load_saved_state(pdev, mhi_pdev->pci_state);
	pci_restore_state(pdev);

	if (!mhi_pci_is_alive(mhi_cntrl))
		goto err_try_reset;

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err)
		goto err_try_reset;
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);

	err = mhi_async_power_up(mhi_cntrl);
	if (err)
		goto err_unprepare;

	dev_dbg(&pdev->dev, "Recovery completed\n");

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	return;

err_unprepare:
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);
err_try_reset:
	err = pci_reset_function(pdev);
	if (err)
		dev_err(&pdev->dev, "Recovery failed: %d\n", err);
}

static bool mhi_pci_deadman_eligible(struct mhi_pci_device *mhi_pdev)
{
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	return system_state == SYSTEM_RUNNING &&
	       test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status) &&
	       !test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status) &&
	       !mhi_pci_modem_hw_crashed(mhi_pdev) &&
	       mhi_cntrl->ee == MHI_EE_AMSS &&
	       mhi_cntrl->dev_state == MHI_STATE_M0;
}

static void mhi_pci_deadman_sample(struct mhi_pci_device *mhi_pdev)
{
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct device *dev = mhi_cntrl->cntrl_dev;
	struct mhi_net_tx_health h;
	unsigned long flags;
	unsigned int suspect_th, confirm_th, action;
	u64 msi_total, hw_msi_total, ul_msi = 0, dl_msi = 0;
	u64 tx_done_total;
	s64 outstanding;
	bool ring_stalled;
	bool log_suspect = false;
	bool log_confirmed = false;
	bool schedule_report = false;
	u32 ticks_now = 0;

	if (!READ_ONCE(mhi_pci_deadman_enable))
		return;

	if (!mhi_pci_deadman_eligible(mhi_pdev)) {
		mhi_pci_deadman_reset_baseline(mhi_pdev, false);
		return;
	}

	if (mhi_pci_query_net_health(&h)) {
		mhi_pci_deadman_reset_baseline(mhi_pdev, false);
		return;
	}

	msi_total = mhi_pci_sum_msi_irqs(mhi_cntrl);
	hw_msi_total = mhi_pci_sum_ip_hw0_msi_irqs(mhi_cntrl, &ul_msi, &dl_msi);
	tx_done_total = h.tx_complete_ok + h.tx_complete_err + h.tx_enotconn_cnt;
	outstanding = (s64)(h.tx_submit_ok - tx_done_total);
	ring_stalled = h.carrier_on &&
		       h.tx_submit_ok > 0 &&
		       (h.ul_ring_full || h.ul_free_desc == 0 || outstanding > 0);

	suspect_th = max_t(unsigned int, READ_ONCE(mhi_pci_deadman_suspect_ticks), 1U);
	confirm_th = max_t(unsigned int, READ_ONCE(mhi_pci_deadman_confirm_ticks),
			   suspect_th + 1);
	action = READ_ONCE(mhi_pci_deadman_action);

	spin_lock_irqsave(&mhi_pdev->deadman.lock, flags);
	if (mhi_pdev->deadman.state == MHI_DEADMAN_RECOVERING ||
	    mhi_pdev->deadman.state == MHI_DEADMAN_FAILED_LATCHED) {
		spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);
		return;
	}

	/*
	 * Track IP_HW0 data-plane progress (UL completions, DL RX, HW ER 7/8
	 * MSI IRQs) rather than total MHI MSI count so live QRTR/QMI control
	 * interrupts cannot mask a frozen IP_HW0 data path.
	 */
	if (!ring_stalled || !mhi_pdev->deadman.baseline_valid ||
	    mhi_pdev->deadman.last_net_gen != h.net_generation ||
	    mhi_pdev->deadman.last_tx_done_total != tx_done_total ||
	    mhi_pdev->deadman.last_rx_packets != h.rx_packets ||
	    mhi_pdev->deadman.last_hw_msi_total != hw_msi_total) {
		mhi_pdev->deadman.baseline_valid = true;
		mhi_pdev->deadman.last_net_gen = h.net_generation;
		mhi_pdev->deadman.last_tx_done_total = tx_done_total;
		mhi_pdev->deadman.last_rx_packets = h.rx_packets;
		mhi_pdev->deadman.last_hw_msi_total = hw_msi_total;
		mhi_pdev->deadman.stall_ticks = 0;
		mhi_pdev->deadman.state = MHI_DEADMAN_HEALTHY;
		deadman_state = MHI_DEADMAN_HEALTHY;
		spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);
		return;
	}

	mhi_pdev->deadman.stall_ticks++;
	ticks_now = mhi_pdev->deadman.stall_ticks;

	if (mhi_pdev->deadman.state == MHI_DEADMAN_HEALTHY &&
	    ticks_now >= suspect_th) {
		mhi_pdev->deadman.state = MHI_DEADMAN_SUSPECT;
		deadman_state = MHI_DEADMAN_SUSPECT;
		deadman_suspect_cnt++;
		log_suspect = true;
	} else if (mhi_pdev->deadman.state == MHI_DEADMAN_SUSPECT &&
		   ticks_now >= confirm_th) {
		mhi_pdev->deadman.state = MHI_DEADMAN_CONFIRMED;
		deadman_state = MHI_DEADMAN_CONFIRMED;
		deadman_confirmed_cnt++;
		log_confirmed = true;
		if (action >= 1 && mhi_pdev->esoc_hook_registered) {
			mhi_pdev->deadman.state = MHI_DEADMAN_RECOVERING;
			deadman_state = MHI_DEADMAN_RECOVERING;
			mhi_pdev->deadman.confirm_gen =
				atomic_read(&mhi_pdev->recovery_gen);
			strscpy(mhi_pdev->deadman.report_reason,
				"mhi_ul_ring_msi_stall",
				sizeof(mhi_pdev->deadman.report_reason));
			schedule_report = true;
		}
	}
	spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);

	if (log_suspect) {
		dev_warn(dev,
			 "%s: deadman SUSPECT ticks=%u ul_free=%d out=%lld tx_sub=%llu tx_comp=%llu rx=%llu hw_msi=%llu(ul=%llu,dl=%llu) all_msi=%llu pending=%d\n",
			 MHI_PCI_BUILD_ID, ticks_now, h.ul_free_desc,
			 outstanding, h.tx_submit_ok, h.tx_complete_ok,
			 h.rx_packets, hw_msi_total, ul_msi, dl_msi,
			 msi_total, atomic_read(&mhi_cntrl->pending_pkts));
		mhi_pci_log_ip_hw0_ring_snap(mhi_cntrl, "deadman-suspect");
	}

	if (log_confirmed) {
		mhi_pci_freeze_net_trace();
		dev_err(dev,
			"%s: deadman CONFIRMED ticks=%u action=%u ul_free=%d out=%lld tx_sub=%llu tx_comp=%llu rx=%llu hw_msi=%llu(ul=%llu,dl=%llu) all_msi=%llu pending=%d (tx_trace frozen)\n",
			MHI_PCI_BUILD_ID, ticks_now, action, h.ul_free_desc,
			outstanding, h.tx_submit_ok, h.tx_complete_ok,
			h.rx_packets, hw_msi_total, ul_msi, dl_msi,
			msi_total, atomic_read(&mhi_cntrl->pending_pkts));
		mhi_pci_log_ip_hw0_ring_snap(mhi_cntrl, "deadman-confirmed");
	}

	if (schedule_report)
		queue_work(system_long_wq, &mhi_pdev->deadman_report_work);
}

static void mhi_pci_deadman_report_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(work, struct mhi_pci_device,
						       deadman_report_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct device *dev = mhi_cntrl->cntrl_dev;
	unsigned long flags;
	enum mhi_ee_type ee;
	u32 confirm_gen;
	char reason[64];
	int err;

	spin_lock_irqsave(&mhi_pdev->deadman.lock, flags);
	confirm_gen = mhi_pdev->deadman.confirm_gen;
	strscpy(reason, mhi_pdev->deadman.report_reason, sizeof(reason));
	spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);

	if (confirm_gen != atomic_read(&mhi_pdev->recovery_gen) ||
	    !mhi_pci_deadman_eligible(mhi_pdev)) {
		dev_info(dev, "%s: deadman report aborted (gen/state changed)\n",
			 MHI_PCI_BUILD_ID);
		mhi_pci_deadman_reset_baseline(mhi_pdev, false);
		return;
	}

	ee = mhi_get_exec_env(mhi_cntrl);
	dev_err(dev, "%s: escalating silent hang (%s, ee=%d) to qcom_esoc\n",
		MHI_PCI_BUILD_ID, reason, ee);

	/* Invoke ESOC outside pm_mutex to avoid AB-BA lock inversion with poff_lock. */
	err = esoc_report_silent_hang(0, reason);
	if (!err) {
		deadman_esoc_reports++;
		return;
	}

	if (err == -EAGAIN || err == -EBUSY || err == -EALREADY) {
		dev_warn(dev, "%s: esoc_report_silent_hang(%s) deferred (%d); resetting deadman baseline\n",
			 MHI_PCI_BUILD_ID, reason, err);
		mhi_pci_deadman_reset_baseline(mhi_pdev, false);
		return;
	}

	dev_err(dev, "%s: esoc_report_silent_hang(%s) returned %d; latching FAILED_LATCHED\n",
		MHI_PCI_BUILD_ID, reason, err);
	spin_lock_irqsave(&mhi_pdev->deadman.lock, flags);
	mhi_pdev->deadman.state = MHI_DEADMAN_FAILED_LATCHED;
	deadman_state = MHI_DEADMAN_FAILED_LATCHED;
	spin_unlock_irqrestore(&mhi_pdev->deadman.lock, flags);
}

static void health_check(struct timer_list *t)
{
	struct mhi_pci_device *mhi_pdev = timer_container_of(mhi_pdev, t, health_check_timer);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	if (unlikely(mhi_pci_modem_hw_crashed(mhi_pdev))) {
		dev_err_once(mhi_cntrl->cntrl_dev,
			     "%s: modem crashed (esoc_mdm_crashed=%d), stopping health_check\n",
			     MHI_PCI_BUILD_ID, atomic_read(&esoc_mdm_crashed));
		return;
	}

	if (system_state != SYSTEM_RUNNING ||
	    !test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status))
		return;

	if (!mhi_pci_is_alive(mhi_cntrl)) {
		if (mhi_pdev->esoc_hook_registered) {
			dev_err(mhi_cntrl->cntrl_dev,
				"%s: link dead, scheduling link recovery\n",
				MHI_PCI_BUILD_ID);
			queue_work(system_long_wq, &mhi_pdev->link_recover_work);
			return;
		}
		dev_err(mhi_cntrl->cntrl_dev, "Device died\n");
		queue_work(system_long_wq, &mhi_pdev->recovery_work);
		return;
	}

	mhi_pci_deadman_sample(mhi_pdev);

	/* reschedule in two seconds */
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
}

/*
 * mhi_register_controller() -> parse_config() returns -EINVAL from
 * parse_ch_cfg()/parse_ev_cfg() without printing details for most rules.
 * Re-apply those rules here first, name the offending entry, and print a
 * digest of the table so the loaded build is unambiguous in dmesg.
 */
static int mhi_pci_validate_config(struct device *dev,
				   const struct mhi_controller_config *cfg)
{
	char digest[1024];
	unsigned int i, zero = 0, len = 0;
	u32 max_chan;

	if (!cfg || !cfg->ch_cfg || !cfg->event_cfg) {
		dev_err(dev, "%s: controller config missing\n", MHI_PCI_BUILD_ID);
		return -EINVAL;
	}

	max_chan = cfg->max_channels;
	for (i = 0; i < cfg->num_channels; i++) {
		const struct mhi_channel_config *ch = &cfg->ch_cfg[i];

		if (len < sizeof(digest))
			len += scnprintf(digest + len, sizeof(digest) - len,
					 "%u:%u ", ch->num, ch->num_elements);

		if (ch->num >= max_chan) {
			dev_err(dev, "mhi_pci cfg: chan %u (%s) >= max_channels %u\n",
				ch->num, ch->name, max_chan);
			return -EINVAL;
		}
		if (!ch->num_elements) {
			dev_err(dev, "mhi_pci cfg: chan %u (%s) num_elements == 0\n",
				ch->num, ch->name);
			zero++;
		}
		if (ch->auto_queue && ch->dir != DMA_FROM_DEVICE) {
			dev_err(dev, "mhi_pci cfg: chan %u (%s) auto_queue without DMA_FROM_DEVICE\n",
				ch->num, ch->name);
			return -EINVAL;
		}
		if ((ch->dir == DMA_BIDIRECTIONAL || ch->dir == DMA_NONE) &&
		    !ch->offload_channel) {
			dev_err(dev, "mhi_pci cfg: chan %u (%s) dir %d without offload_channel\n",
				ch->num, ch->name, ch->dir);
			return -EINVAL;
		}
		if (!ch->offload_channel &&
		    ch->doorbell != MHI_DB_BRST_DISABLE &&
		    ch->doorbell != MHI_DB_BRST_ENABLE) {
			dev_err(dev, "mhi_pci cfg: chan %u (%s) invalid doorbell %d\n",
				ch->num, ch->name, ch->doorbell);
			return -EINVAL;
		}
	}

	for (i = 0; i < cfg->num_events; i++) {
		const struct mhi_event_config *ev = &cfg->event_cfg[i];

		if (ev->channel != U32_MAX && ev->channel >= max_chan) {
			dev_err(dev, "mhi_pci cfg: event %u channel %u >= max_channels %u\n",
				i, ev->channel, max_chan);
			return -EINVAL;
		}
		if (ev->mode != MHI_DB_BRST_DISABLE &&
		    ev->mode != MHI_DB_BRST_ENABLE) {
			dev_err(dev, "mhi_pci cfg: event %u invalid brstmode %d\n",
				i, ev->mode);
			return -EINVAL;
		}
		if (ev->data_type != MHI_ER_DATA && ev->data_type != MHI_ER_CTRL) {
			dev_err(dev, "mhi_pci cfg: event %u unsupported data_type %d\n",
				i, ev->data_type);
			return -EINVAL;
		}
	}

	if (zero) {
		dev_err(dev, "mhi_pci cfg: %u channel(s) have a zero-length TRE ring\n",
			zero);
		return -EINVAL;
	}

	dev_info(dev, "%s: cfg %u channels, %u events, max_channels %u, validated\n",
		 MHI_PCI_BUILD_ID, cfg->num_channels, cfg->num_events, max_chan);
	dev_info(dev, "%s: chan:elems %s\n", MHI_PCI_BUILD_ID, digest);
	return 0;
}

/*
 * Verify PCI config space of both endpoint and upstream root port BEFORE
 * touching BAR0 MMIO, to avoid an unrecoverable AXI bus hang if the link,
 * bridge memory window, or command bits are not enabled.
 */
static int mhi_pci_audit_link(struct pci_dev *pdev, bool quiet_retry)
{
	struct pci_dev *bridge = pdev->bus ? pdev->bus->self : NULL;
	u16 vid = 0, did = 0, ep_cmd = 0, ep_sta = 0;
	u16 br_cmd = 0, mem_base = 0, mem_limit = 0;
	resource_size_t bar0 = pci_resource_start(pdev, MHI_PCI_DEFAULT_BAR_NUM);
	resource_size_t bar0_len = pci_resource_len(pdev, MHI_PCI_DEFAULT_BAR_NUM);
	u32 win_base = 0, win_limit = 0;
	int rc;

	rc = pci_read_config_word(pdev, PCI_VENDOR_ID, &vid);
	rc |= pci_read_config_word(pdev, PCI_DEVICE_ID, &did);
	rc |= pci_read_config_word(pdev, PCI_COMMAND, &ep_cmd);
	rc |= pci_read_config_word(pdev, PCI_STATUS, &ep_sta);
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
				"%s: EP config not ready (rc=%d ep=%04x:%04x expect=%04x:%04x); refusing BAR0 MMIO\n",
				MHI_PCI_BUILD_ID, rc, vid, did,
				pdev->vendor, pdev->device);
		return -EIO;
	}

	if ((ep_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
	    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
		if (!quiet_retry)
			dev_err(&pdev->dev,
				"%s: EP cmd=0x%04x missing MEM|MASTER; refusing BAR0 MMIO\n",
				MHI_PCI_BUILD_ID, ep_cmd);
		return -EIO;
	}
	if (bridge) {
		if ((br_cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
		    (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
			if (!quiet_retry)
				dev_err(&pdev->dev,
					"%s: bridge cmd=0x%04x missing MEM|MASTER; refusing BAR0 MMIO\n",
					MHI_PCI_BUILD_ID, br_cmd);
			return -EIO;
		}
		if (bar0_len == 0 || win_base > win_limit || bar0 < win_base ||
		    (bar0 + bar0_len - 1) > win_limit) {
			if (!quiet_retry)
				dev_err(&pdev->dev,
					"%s: BAR0 %pa+%pa outside bridge window 0x%08x..0x%08x; refusing BAR0 MMIO\n",
					MHI_PCI_BUILD_ID, &bar0, &bar0_len,
					win_base, win_limit);
			return -EIO;
		}
	}

	dev_info(&pdev->dev,
		 "%s: audit ok ep=%04x:%04x cmd=0x%04x sta=0x%04x bar0=%pa+%pa br_cmd=0x%04x win=0x%08x..0x%08x\n",
		 MHI_PCI_BUILD_ID, vid, did, ep_cmd, ep_sta, &bar0, &bar0_len,
		 br_cmd, win_base, win_limit);
	return 0;
}

/*
 * Shared RC2 resume + EP readiness helper for both ESOC power_on (Warm-SSR)
 * and system resume. Caller must hold mhi_pdev->pm_mutex.
 * When abort_on_crash is true (self-initiated sys_resume / link_recover_work),
 * abort immediately with -ESHUTDOWN if MDM2AP_ERRFATAL / qcom_esoc marks the
 * modem crashed so we never race against or mask a real HW crash.
 */
static int mhi_pci_resume_link_and_audit(struct mhi_pci_device *mhi_pdev,
					 bool is_esoc_pon, bool abort_on_crash)
{
	static const unsigned int esoc_backoff_ms[] = { 250, 400, 600, 1000, 1500 };
	static const unsigned int sys_backoff_ms[] = { 50, 100, 150 };
	const unsigned int *backoff;
	size_t max_tries, i;
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);
	struct pci_saved_state *saved;
	int status_bit = is_esoc_pon ? MHI_PCI_DEV_LINK_SUSPENDED :
				       MHI_PCI_DEV_SYS_LINK_OFF;
	int err = 0;

	if (is_esoc_pon) {
		backoff = esoc_backoff_ms;
		max_tries = ARRAY_SIZE(esoc_backoff_ms);
		saved = mhi_pdev->pci_state;
	} else {
		backoff = sys_backoff_ms;
		max_tries = ARRAY_SIZE(sys_backoff_ms);
		saved = mhi_pdev->sys_pci_state ? mhi_pdev->sys_pci_state :
						  mhi_pdev->pci_state;
	}

	if (test_bit(status_bit, &mhi_pdev->status)) {
		if (is_esoc_pon)
			msleep(200);
		for (i = 0; i < max_tries; i++) {
			if (abort_on_crash && mhi_pci_modem_hw_crashed(mhi_pdev)) {
				dev_warn(&pdev->dev,
					 "%s: %s RC%d resume aborted before try %zu/%zu: modem hw crash (esoc_mdm_crashed=%d)\n",
					 MHI_PCI_BUILD_ID,
					 is_esoc_pon ? "esoc" : "sys",
					 pci_domain_nr(pdev->bus),
					 i + 1, max_tries,
					 atomic_read(&esoc_mdm_crashed));
				return -ESHUTDOWN;
			}
			err = qcom_pcie_rc_resume(pdev);
			if (!err)
				break;
			if (abort_on_crash && mhi_pci_modem_hw_crashed(mhi_pdev)) {
				dev_warn(&pdev->dev,
					 "%s: %s RC%d resume aborted after try %zu/%zu: modem hw crash (esoc_mdm_crashed=%d)\n",
					 MHI_PCI_BUILD_ID,
					 is_esoc_pon ? "esoc" : "sys",
					 pci_domain_nr(pdev->bus),
					 i + 1, max_tries,
					 atomic_read(&esoc_mdm_crashed));
				return -ESHUTDOWN;
			}
			dev_warn(&pdev->dev,
				 "%s: %s RC%d resume try %zu/%zu failed: %d (backoff %ums)\n",
				 MHI_PCI_BUILD_ID,
				 is_esoc_pon ? "esoc" : "sys",
				 pci_domain_nr(pdev->bus),
				 i + 1, max_tries, err, backoff[i]);
			msleep(backoff[i]);
		}
		if (err) {
			dev_err(&pdev->dev,
				"%s: %s RC%d resume exhausted %zu tries: %d\n",
				MHI_PCI_BUILD_ID,
				is_esoc_pon ? "esoc" : "sys",
				pci_domain_nr(pdev->bus), max_tries, err);
			return err;
		}
		/* Clear link-off bit immediately so we never re-resume an active RC */
		clear_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
		dev_info(&pdev->dev, "%s: %s PCIe RC%d resumed cleanly\n",
			 MHI_PCI_BUILD_ID, is_esoc_pon ? "esoc" : "sys",
			 pci_domain_nr(pdev->bus));
	}

	/*
	 * RC is now active; restore PCI config and wait up to 500ms for EP
	 * readiness (17cb:0306 + MEM|MASTER + bridge BAR0 window).
	 */
	for (i = 0; i < 10; i++) {
		if (abort_on_crash && mhi_pci_modem_hw_crashed(mhi_pdev)) {
			dev_warn(&pdev->dev,
				 "%s: %s RC%d audit aborted: modem hw crash (esoc_mdm_crashed=%d)\n",
				 MHI_PCI_BUILD_ID,
				 is_esoc_pon ? "esoc" : "sys",
				 pci_domain_nr(pdev->bus),
				 atomic_read(&esoc_mdm_crashed));
			return -ESHUTDOWN;
		}
		pci_set_power_state(pdev, PCI_D0);
		if (saved)
			pci_load_saved_state(pdev, saved);
		pci_restore_state(pdev);
		pci_set_master(pdev);

		err = mhi_pci_audit_link(pdev, i < 9);
		if (!err)
			return 0;
		msleep(50);
	}

	return err ? err : -EIO;
}

static void mhi_pci_esoc_mdm_crash(void *priv)
{
	struct mhi_pci_device *mhi_pdev = priv;
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);

	/*
	 * Bump mdm_crash_seq before raising HW_CRASHED / esoc_mdm_crashed so
	 * mhi_pci_do_power_on()'s barrier + seq re-check cannot wipe a crash
	 * that lands concurrently with clearing the flags.
	 */
	atomic_inc(&mhi_pdev->mdm_crash_seq);
	smp_mb();
	set_bit(MHI_PCI_DEV_HW_CRASHED, &mhi_pdev->status);
	atomic_set(&esoc_mdm_crashed, 1);
	smp_wmb();
	atomic_inc(&mhi_pdev->recovery_gen);
	cancel_delayed_work(&mhi_pdev->amss_ready_work);
	esoc_set_amss_ready(0, false);
	timer_delete(&mhi_pdev->health_check_timer);
	mhi_pci_freeze_net_trace();
	dev_err(&pdev->dev,
		"%s: esoc mdm_crash hook -> blocked BAR0 MMIO & stopped health_check\n",
		MHI_PCI_BUILD_ID);
}

static void mhi_pci_suspend_rc_link(struct mhi_pci_device *mhi_pdev,
				    unsigned int flags, bool force_linkdown)
{
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);
	int err;

	if (!test_and_set_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)) {
		bool mdm_down = !!(flags & ESOC_HOOK_MDM_DOWN);
		bool link_down = force_linkdown || mdm_down ||
				 mhi_pci_modem_hw_crashed(mhi_pdev) ||
				 !pci_device_is_present(pdev);

		if (!link_down) {
			pci_clear_master(pdev);
			pci_set_power_state(pdev, PCI_D3hot);
		}
		err = qcom_pcie_rc_suspend(pdev, link_down);
		if (err) {
			dev_err(&pdev->dev,
				"%s: qcom_pcie_rc_suspend failed: %d\n",
				MHI_PCI_BUILD_ID, err);
			clear_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		} else {
			clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
			dev_info(&pdev->dev,
				 "%s: PCIe RC%d suspended cleanly\n",
				 MHI_PCI_BUILD_ID, pci_domain_nr(pdev->bus));
		}
	}
}

static void mhi_pci_do_power_off(struct mhi_pci_device *mhi_pdev,
				 unsigned int flags, bool cancel_recover_works,
				 bool from_esoc)
{
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	bool crashed = !!(flags & ESOC_HOOK_MDM_CRASH);
	bool force_linkdown = !from_esoc || crashed;
	bool graceful;

	dev_info(&pdev->dev, "%s: power_off (flags=0x%x crashed=%d from_esoc=%d)\n",
		 MHI_PCI_BUILD_ID, flags, crashed, from_esoc);

	set_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
	atomic_inc(&mhi_pdev->recovery_gen);

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	cancel_delayed_work_sync(&mhi_pdev->amss_ready_work);
	esoc_set_amss_ready(0, false);
	timer_delete_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	if (cancel_recover_works) {
		cancel_work_sync(&mhi_pdev->link_recover_work);
		cancel_work_sync(&mhi_pdev->deadman_report_work);
	}

	mutex_lock(&mhi_pdev->pm_mutex);
	mhi_pci_deadman_reset_baseline(mhi_pdev, false);

	/*
	 * Block local BAR0 MMIO during link teardown without polluting the
	 * global esoc_mdm_crashed flag when called from self-initiated link
	 * recovery. Only a genuine ESOC crash hook marks HW_CRASHED / global
	 * esoc_mdm_crashed=1.
	 */
	if (force_linkdown) {
		set_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
		smp_wmb();
	}
	if (from_esoc && crashed) {
		set_bit(MHI_PCI_DEV_HW_CRASHED, &mhi_pdev->status);
		atomic_set(&esoc_mdm_crashed, 1);
		smp_wmb();
	}

	graceful = !force_linkdown &&
		   !mhi_pci_modem_hw_crashed(mhi_pdev) &&
		   pci_device_is_present(pdev);

	if (graceful) {
		/*
		 * Graceful shutdown (e.g. PON_RETRY): issue MHI_STATE_RESET
		 * while the link is still up so SDX55M stops DMA cleanly, then
		 * cut PCIe RC2 before freeing/unmapping MHI ring contexts.
		 */
		if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
			mhi_power_down(mhi_cntrl, true);

		mhi_pci_suspend_rc_link(mhi_pdev, flags, force_linkdown);

		if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
			mhi_unprepare_after_power_down(mhi_cntrl);
	} else {
		/*
		 * Crash / silent-hang / forced link-down: mhi_power_down(..., false)
		 * skips MHI_STATE_RESET and immediately unmaps SKB/ring SMMU IOVAs.
		 * Suspend PCIe RC2 (asserting PERST# and cutting PHY/clocks) FIRST
		 * so an active SDX55M cannot DMA into unmapped IOVAs and trigger a
		 * fatal arm-smmu context fault BUG_ON.
		 */
		mhi_pci_suspend_rc_link(mhi_pdev, flags, force_linkdown);

		if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
			mhi_power_down(mhi_cntrl, false);

		if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
			mhi_unprepare_after_power_down(mhi_cntrl);
	}

	mutex_unlock(&mhi_pdev->pm_mutex);
}

static void mhi_pci_esoc_power_off(void *priv, unsigned int flags)
{
	struct mhi_pci_device *mhi_pdev = priv;

	mhi_pci_do_power_off(mhi_pdev, flags, true, true);
}

static int mhi_pci_do_power_on(struct mhi_pci_device *mhi_pdev,
			       unsigned int flags, bool from_esoc)
{
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err, start_crash_seq;

	mutex_lock(&mhi_pdev->pm_mutex);

	start_crash_seq = atomic_read(&mhi_pdev->mdm_crash_seq);
	if (!from_esoc && mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(&pdev->dev,
			 "%s: link recovery power_on aborted: modem hw crashed (esoc_mdm_crashed=%d)\n",
			 MHI_PCI_BUILD_ID, atomic_read(&esoc_mdm_crashed));
		clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return -ESHUTDOWN;
	}

	if (test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    (!test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) &&
	     delayed_work_pending(&mhi_pdev->bringup_work))) {
		clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
		dev_info(&pdev->dev,
			 "%s: esoc power_on: already active/bringing up, skipping\n",
			 MHI_PCI_BUILD_ID);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	set_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
	atomic_inc(&mhi_pdev->recovery_gen);
	dev_info(&pdev->dev, "%s: %s power_on (flags=0x%x)\n",
		 MHI_PCI_BUILD_ID, from_esoc ? "esoc" : "link_recover", flags);

	/*
	 * Keep BAR0 MMIO blocked until RC2 resume and EP/bridge audit both
	 * pass. Self-initiated link recovery aborts immediately if a real HW
	 * crash (MDM2AP_ERRFATAL / qcom_esoc) arrives at any point.
	 */
	err = mhi_pci_resume_link_and_audit(mhi_pdev, true, !from_esoc);
	if (err) {
		if (!test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status)) {
			if (!qcom_pcie_rc_suspend(pdev, true))
				set_bit(MHI_PCI_DEV_LINK_SUSPENDED,
					&mhi_pdev->status);
		}
		if (from_esoc) {
			atomic_set(&esoc_mdm_crashed, 1);
			smp_wmb();
		} else {
			set_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
			smp_wmb();
		}
		clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return err;
	}

	if ((!from_esoc && mhi_pci_modem_hw_crashed(mhi_pdev)) ||
	    atomic_read(&mhi_pdev->mdm_crash_seq) != start_crash_seq)
		goto abort_crash_post_audit;

	/*
	 * Only qcom_esoc's power_on hook (after a real ESOC_PWR_ON reset) may
	 * clear HW_CRASHED / global esoc_mdm_crashed. Re-check mdm_crash_seq
	 * after a full barrier so a concurrent crash hook cannot be cleared.
	 * Self-initiated link recovery only lifts its local LINK_DOWN_GUARD.
	 */
	if (from_esoc) {
		clear_bit(MHI_PCI_DEV_HW_CRASHED, &mhi_pdev->status);
		atomic_set(&esoc_mdm_crashed, 0);
		smp_mb();
		if (unlikely(atomic_read(&mhi_pdev->mdm_crash_seq) !=
			     start_crash_seq)) {
			set_bit(MHI_PCI_DEV_HW_CRASHED, &mhi_pdev->status);
			atomic_set(&esoc_mdm_crashed, 1);
			goto abort_crash_post_audit;
		}
	}
	clear_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
	smp_wmb();

	if (!test_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status)) {
		err = mhi_register_controller(mhi_cntrl, mhi_pdev->cfg);
		if (err) {
			dev_err(&pdev->dev,
				"%s: mhi_register_controller failed: %d\n",
				MHI_PCI_BUILD_ID, err);
			goto err_guard_bar0;
		}
		set_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status);
	}

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_prepare_for_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		goto err_guard_bar0;
	}
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);

	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_async_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
			mhi_unprepare_after_power_down(mhi_cntrl);
		goto err_guard_bar0;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
	mhi_pci_deadman_reset_baseline(mhi_pdev, true);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	dev_info(&pdev->dev, "%s: %s power_on completed (async BHI -> SAHARA)\n",
		 MHI_PCI_BUILD_ID, from_esoc ? "esoc" : "link_recover");

	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;

err_guard_bar0:
	clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
	set_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
	if (from_esoc)
		atomic_set(&esoc_mdm_crashed, 1);
	smp_wmb();
	mutex_unlock(&mhi_pdev->pm_mutex);
	return err;

abort_crash_post_audit:
	dev_warn(&pdev->dev,
		 "%s: %s aborted post-audit: modem hw crashed (esoc_mdm_crashed=%d)\n",
		 MHI_PCI_BUILD_ID,
		 from_esoc ? "esoc power_on" : "link recovery",
		 atomic_read(&esoc_mdm_crashed));
	if (!test_and_set_bit(MHI_PCI_DEV_LINK_SUSPENDED,
			      &mhi_pdev->status)) {
		if (qcom_pcie_rc_suspend(pdev, true))
			clear_bit(MHI_PCI_DEV_LINK_SUSPENDED,
				  &mhi_pdev->status);
	}
	set_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
	clear_bit(MHI_PCI_DEV_ESOC_TRANSITION, &mhi_pdev->status);
	smp_wmb();
	mutex_unlock(&mhi_pdev->pm_mutex);
	return -ESHUTDOWN;
}

static int mhi_pci_esoc_power_on(void *priv, unsigned int flags)
{
	struct mhi_pci_device *mhi_pdev = priv;

	return mhi_pci_do_power_on(mhi_pdev, flags, true);
}

static void mhi_pci_link_recover_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(work, struct mhi_pci_device,
						       link_recover_work);
	struct pci_dev *pdev = to_pci_dev(mhi_pdev->mhi_cntrl.cntrl_dev);
	int n, err;

	if (system_state != SYSTEM_RUNNING || !mhi_pdev->esoc_hook_registered ||
	    test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status))
		return;

	if (mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(&pdev->dev,
			 "%s: link recovery skipped: modem hw crashed (esoc_mdm_crashed=%d)\n",
			 MHI_PCI_BUILD_ID, atomic_read(&esoc_mdm_crashed));
		return;
	}

	n = atomic_inc_return(&mhi_pdev->link_recover_cnt);
	if (n > max_link_recover) {
		dev_err_once(&pdev->dev,
			     "%s: link recovery budget exhausted (%u); escalating to qcom_esoc\n",
			     MHI_PCI_BUILD_ID, max_link_recover);
		esoc_report_silent_hang(0, "pcie_link_recover_budget_exhausted");
		return;
	}

	dev_warn(&pdev->dev, "%s: link recovery attempt %d/%u\n",
		 MHI_PCI_BUILD_ID, n, max_link_recover);

	/*
	 * Tear down MHI and force RC2 down as link-down (using local
	 * LINK_DOWN_GUARD, not global esoc_mdm_crashed), then retrain and
	 * power MHI up unless a real HW crash fires mid-recovery.
	 */
	mhi_pci_do_power_off(mhi_pdev, ESOC_HOOK_MDM_DOWN, false, false);
	msleep(100);
	if (mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(&pdev->dev,
			 "%s: link recovery attempt %d aborted before power_on: modem hw crashed\n",
			 MHI_PCI_BUILD_ID, n);
		return;
	}

	err = mhi_pci_do_power_on(mhi_pdev, 0, false);
	if (err == -ESHUTDOWN || mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(&pdev->dev,
			 "%s: link recovery attempt %d aborted (%d): modem hw crashed; deferring to qcom_esoc\n",
			 MHI_PCI_BUILD_ID, n, err);
	} else if (err) {
		dev_err(&pdev->dev,
			"%s: link recovery attempt %d failed: %d; escalating to qcom_esoc\n",
			MHI_PCI_BUILD_ID, n, err);
		esoc_report_silent_hang(0, "pcie_link_recover_failed");
	} else {
		dev_info(&pdev->dev,
			 "%s: link recovery attempt %d: MHI power-up issued\n",
			 MHI_PCI_BUILD_ID, n);
	}
}

static struct dev_pm_domain mhi_pci_pm_domain;
static struct dev_pm_domain mhi_pci_rp_pm_domain;

static void mhi_pci_attach_pm_domain(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct pci_dev *rp = pdev->bus ? pdev->bus->self : NULL;

	if (!mhi_pdev || !mhi_pdev->esoc_hook_registered || !sys_link_mode)
		return;
	if (pdev->dev.pm_domain != &mhi_pci_pm_domain) {
		if (pdev->dev.pm_domain) {
			dev_warn(&pdev->dev,
				 "%s: dev already has pm_domain=%ps, keeping existing\n",
				 MHI_PCI_BUILD_ID, pdev->dev.pm_domain);
		} else {
			pdev->dev.pm_domain = &mhi_pci_pm_domain;
			dev_info(&pdev->dev,
				 "%s: attached mhi_pci_pm_domain (sys_link_mode=%u)\n",
				 MHI_PCI_BUILD_ID, sys_link_mode);
		}
	}
	if (rp && rp->dev.pm_domain != &mhi_pci_rp_pm_domain) {
		if (rp->dev.pm_domain) {
			dev_warn(&rp->dev,
				 "%s: rp already has pm_domain=%ps, keeping existing\n",
				 MHI_PCI_BUILD_ID, rp->dev.pm_domain);
		} else {
			rp->dev.pm_domain = &mhi_pci_rp_pm_domain;
			dev_info(&rp->dev,
				 "%s: attached mhi_pci_rp_pm_domain (RC%d)\n",
				 MHI_PCI_BUILD_ID, pci_domain_nr(pdev->bus));
		}
	}
}

static void mhi_pci_detach_pm_domain(struct pci_dev *pdev)
{
	struct pci_dev *rp = pdev->bus ? pdev->bus->self : NULL;

	if (pdev->dev.pm_domain == &mhi_pci_pm_domain)
		pdev->dev.pm_domain = NULL;
	if (rp && rp->dev.pm_domain == &mhi_pci_rp_pm_domain)
		rp->dev.pm_domain = NULL;
}

static void mhi_pci_bringup_work(struct work_struct *work)
{
	struct mhi_pci_device *mhi_pdev = container_of(to_delayed_work(work),
						       struct mhi_pci_device,
						       bringup_work);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	struct pci_dev *pdev = to_pci_dev(mhi_cntrl->cntrl_dev);
	int err;

	if (!mhi_pdev->esoc_hook_registered) {
		err = esoc_register_client_hook_by_id(0, &mhi_pdev->esoc_hook);
		if (!err) {
			mhi_pdev->esoc_hook_registered = true;
			mhi_pci_attach_pm_domain(pdev);
			dev_info(&pdev->dev,
				 "%s: registered esoc0 client hook (deferred)\n",
				 MHI_PCI_BUILD_ID);
		} else {
			dev_warn(&pdev->dev,
				 "%s: deferred esoc0 hook registration failed: %d\n",
				 MHI_PCI_BUILD_ID, err);
		}
	}

	mutex_lock(&mhi_pdev->pm_mutex);

	if (test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return;
	}

	dev_info(&pdev->dev,
		 "%s: deferred bringup start (max_stage=%u defer_ms=%u rpm=%d)\n",
		 MHI_PCI_BUILD_ID, mhi_pci_max_stage, mhi_pci_defer_ms,
		 mhi_pci_enable_rpm);

	err = mhi_pci_audit_link(pdev, false);
	if (err)
		goto out_unlock;

	/*
	 * On mainline qcom-pcie (6.18), PCIe2 enumerates 17cb:0306 at ~1s
	 * while PCIe0 (QCA6390) is still probing and before /vendor/firmware_mnt
	 * is mounted. Save clean EP config state and keep RC2 untouched until
	 * esoc0 runs its normal power_off -> PMX55 warm reset -> power_on
	 * sequence once mdm_helper/pm-service initiates modem boot.
	 */
	if (mhi_pdev->esoc_hook_registered) {
		pci_save_state(pdev);
		kfree(mhi_pdev->pci_state);
		mhi_pdev->pci_state = pci_store_saved_state(pdev);
		pci_load_saved_state(pdev, NULL);

		set_bit(MHI_PCI_DEV_LINK_DOWN_GUARD, &mhi_pdev->status);
		smp_wmb();
		dev_info(&pdev->dev,
			 "%s: saved PCI state, deferring RC%d teardown/bringup to esoc0\n",
			 MHI_PCI_BUILD_ID, pci_domain_nr(pdev->bus));
		goto out_unlock;
	}

	atomic_set(&esoc_mdm_crashed, 0);
	smp_wmb();

	if (mhi_pci_max_stage <= 1) {
		dev_info(&pdev->dev, "%s: stopping after stage 1 (no BAR0 MMIO)\n",
			 MHI_PCI_BUILD_ID);
		goto out_unlock;
	}

	dev_info(&pdev->dev, "%s: stage 2: calling mhi_register_controller\n",
		 MHI_PCI_BUILD_ID);
	err = mhi_register_controller(mhi_cntrl, mhi_pdev->cfg);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_register_controller failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		goto out_unlock;
	}
	set_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status);
	dev_info(&pdev->dev, "%s: stage 2 ok: %s serial=0x%x\n",
		 MHI_PCI_BUILD_ID, dev_name(&mhi_cntrl->mhi_dev->dev),
		 mhi_cntrl->serial_number);

	if (mhi_pci_max_stage <= 2) {
		dev_info(&pdev->dev, "%s: stopping after stage 2\n",
			 MHI_PCI_BUILD_ID);
		goto out_unlock;
	}

	dev_info(&pdev->dev, "%s: stage 3: calling mhi_prepare_for_power_up\n",
		 MHI_PCI_BUILD_ID);
	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_prepare_for_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		goto out_unlock;
	}
	set_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status);
	dev_info(&pdev->dev, "%s: stage 3 ok: bhi_off=0x%lx\n",
		 MHI_PCI_BUILD_ID,
		 (unsigned long)(mhi_cntrl->bhi - mhi_cntrl->regs));

	if (mhi_pci_max_stage <= 3) {
		dev_info(&pdev->dev, "%s: stopping after stage 3\n",
			 MHI_PCI_BUILD_ID);
		goto out_unlock;
	}

	/*
	 * Flashless SDX55M loads sbl1.mbn over BHI and pauses in MHI_EE_SBL
	 * waiting for mdm_helper over SAHARA. Use mhi_async_power_up() instead
	 * of mhi_sync_power_up() (which times out waiting for MHI_EE_AMSS and
	 * tears down the controller).
	 */
	dev_info(&pdev->dev, "%s: stage 4: calling mhi_async_power_up\n",
		 MHI_PCI_BUILD_ID);
	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_async_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
			mhi_unprepare_after_power_down(mhi_cntrl);
		goto out_unlock;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mhi_pci_deadman_reset_baseline(mhi_pdev, true);
	dev_info(&pdev->dev, "%s: stage 4 ok: async power-up queued (BHI -> SBL -> SAHARA)\n",
		 MHI_PCI_BUILD_ID);

	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);

	if (mhi_pci_enable_rpm && (pdev->pme_support & (1 << PCI_D3hot))) {
		pm_runtime_set_autosuspend_delay(&pdev->dev, 2000);
		pm_runtime_use_autosuspend(&pdev->dev);
		pm_runtime_mark_last_busy(&pdev->dev);
		pm_runtime_put_noidle(&pdev->dev);
		set_bit(MHI_PCI_DEV_RPM_ACTIVE, &mhi_pdev->status);
	}

out_unlock:
	mutex_unlock(&mhi_pdev->pm_mutex);
}

static int mhi_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	const struct mhi_pci_dev_info *info = (struct mhi_pci_dev_info *) id->driver_data;
	const struct mhi_controller_config *mhi_cntrl_config;
	struct mhi_pci_device *mhi_pdev;
	struct mhi_controller *mhi_cntrl;
	int err;

	dev_info(&pdev->dev, "%s: probe start (%s)\n",
		 MHI_PCI_BUILD_ID, info->name);

	/* mhi_pdev.mhi_cntrl must be zero-initialized */
	mhi_pdev = devm_kzalloc(&pdev->dev, sizeof(*mhi_pdev), GFP_KERNEL);
	if (!mhi_pdev)
		return -ENOMEM;

	INIT_WORK(&mhi_pdev->recovery_work, mhi_pci_recovery_work);
	INIT_WORK(&mhi_pdev->link_recover_work, mhi_pci_link_recover_work);
	INIT_WORK(&mhi_pdev->deadman_report_work, mhi_pci_deadman_report_work);
	atomic_set(&mhi_pdev->link_recover_cnt, 0);
	atomic_set(&mhi_pdev->recovery_gen, 0);
	atomic_set(&mhi_pdev->mdm_crash_seq, 0);
	spin_lock_init(&mhi_pdev->deadman.lock);
	INIT_DELAYED_WORK(&mhi_pdev->bringup_work, mhi_pci_bringup_work);
	INIT_DELAYED_WORK(&mhi_pdev->amss_ready_work, mhi_pci_amss_ready_work);
	atomic_set(&mhi_pdev->amss_poll_tries, 0);
	timer_setup(&mhi_pdev->health_check_timer, health_check, 0);
	mutex_init(&mhi_pdev->pm_mutex);

	mhi_cntrl_config = info->config;
	mhi_pdev->cfg = mhi_cntrl_config;
	mhi_cntrl = &mhi_pdev->mhi_cntrl;

	mhi_cntrl->cntrl_dev = &pdev->dev;
	mhi_cntrl->iova_start = 0;
	mhi_cntrl->iova_stop = (dma_addr_t)DMA_BIT_MASK(info->dma_data_width);
	mhi_cntrl->fw_image = info->fw;
	mhi_cntrl->edl_image = info->edl;

	mhi_cntrl->read_reg = mhi_pci_read_reg;
	mhi_cntrl->write_reg = mhi_pci_write_reg;
	mhi_cntrl->status_cb = mhi_pci_status_cb;
	mhi_cntrl->runtime_get = mhi_pci_runtime_get;
	mhi_cntrl->runtime_put = mhi_pci_runtime_put;
	mhi_cntrl->mru = info->mru_default;

	if (info->sideband_wake) {
		mhi_cntrl->wake_get = mhi_pci_wake_get_nop;
		mhi_cntrl->wake_put = mhi_pci_wake_put_nop;
		mhi_cntrl->wake_toggle = mhi_pci_wake_toggle_nop;
	}

	err = mhi_pci_claim(mhi_cntrl, info->bar_num, DMA_BIT_MASK(info->dma_data_width));
	if (err) {
		dev_err(&pdev->dev, "%s: mhi_pci_claim failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		return err;
	}
	dev_info(&pdev->dev, "%s: BAR%d mapped, len=%zu\n",
		 MHI_PCI_BUILD_ID, info->bar_num, mhi_cntrl->reg_len);

	err = mhi_pci_get_irqs(mhi_cntrl, mhi_cntrl_config);
	if (err) {
		dev_err(&pdev->dev, "%s: mhi_pci_get_irqs failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		return err;
	}

	pci_set_drvdata(pdev, mhi_pdev);

	/* Have stored pci confspace at hand for restore in sudden PCI error.
	 * cache the state locally and discard the PCI core one.
	 */
	pci_save_state(pdev);
	mhi_pdev->pci_state = pci_store_saved_state(pdev);
	pci_load_saved_state(pdev, NULL);

	if (qcom_pcie_rc_515_compat(pdev)) {
		pci_disable_link_state(pdev, PCIE_LINK_STATE_ALL);
		dev_info(&pdev->dev,
			 "%s: disabled L0s/L1/L1SS on RC2 (rc2_515_compat=1)\n",
			 MHI_PCI_BUILD_ID);
	} else {
		pci_disable_link_state(pdev, PCIE_LINK_STATE_L0S);
	}

	err = mhi_pci_validate_config(&pdev->dev, mhi_cntrl_config);
	if (err) {
		dev_err(&pdev->dev,
			"%s: controller config rejected by validation: %d\n",
			MHI_PCI_BUILD_ID, err);
		return err;
	}

	mhi_pdev->esoc_hook.name = "sm8250_mhi_pci";
	mhi_pdev->esoc_hook.priv = mhi_pdev;
	mhi_pdev->esoc_hook.prio = ESOC_MHI_HOOK;
	mhi_pdev->esoc_hook.esoc_link_power_on = mhi_pci_esoc_power_on;
	mhi_pdev->esoc_hook.esoc_link_power_off = mhi_pci_esoc_power_off;
	mhi_pdev->esoc_hook.esoc_link_mdm_crash = mhi_pci_esoc_mdm_crash;
	err = esoc_register_client_hook_by_id(0, &mhi_pdev->esoc_hook);
	if (!err) {
		mhi_pdev->esoc_hook_registered = true;
		mhi_pci_attach_pm_domain(pdev);
		dev_info(&pdev->dev, "%s: registered esoc0 client hook\n",
			 MHI_PCI_BUILD_ID);
	} else {
		dev_info(&pdev->dev,
			 "%s: esoc0 client hook deferred (%d), will retry in bringup_work\n",
			 MHI_PCI_BUILD_ID, err);
	}

	/*
	 * Defer BAR0 MMIO + MHI registration/power-up until after
	 * msm_pcie_enumerate() finishes pci_host_probe(), sets dev->enumerated,
	 * and releases enumerate_lock.
	 */
	dev_info(&pdev->dev,
		 "%s: probe handoff ok, scheduling bringup_work in %u ms (max_stage=%u)\n",
		 MHI_PCI_BUILD_ID, mhi_pci_defer_ms, mhi_pci_max_stage);
	schedule_delayed_work(&mhi_pdev->bringup_work,
			      msecs_to_jiffies(mhi_pci_defer_ms));

	return 0;
}

static void mhi_pci_remove(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	set_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status);
	atomic_inc(&mhi_pdev->recovery_gen);

	if (mhi_pdev->esoc_hook_registered) {
		esoc_unregister_client_hook_by_id(0, &mhi_pdev->esoc_hook);
		mhi_pdev->esoc_hook_registered = false;
	}

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	mhi_pci_detach_pm_domain(pdev);
	cancel_delayed_work_sync(&mhi_pdev->amss_ready_work);
	esoc_set_amss_ready(0, false);
	timer_delete_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	cancel_work_sync(&mhi_pdev->link_recover_work);
	cancel_work_sync(&mhi_pdev->deadman_report_work);

	mutex_lock(&mhi_pdev->pm_mutex);

	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, true);

	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	/* balancing bringup put_noidle */
	if (test_and_clear_bit(MHI_PCI_DEV_RPM_ACTIVE, &mhi_pdev->status))
		pm_runtime_get_noresume(&pdev->dev);

	if (test_and_clear_bit(MHI_PCI_DEV_REGISTERED, &mhi_pdev->status))
		mhi_unregister_controller(mhi_cntrl);

	kfree(mhi_pdev->sys_pci_state);
	mhi_pdev->sys_pci_state = NULL;
	kfree(mhi_pdev->pci_state);
	mhi_pdev->pci_state = NULL;

	mutex_unlock(&mhi_pdev->pm_mutex);
}

static void mhi_pci_shutdown(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	set_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status);
	atomic_inc(&mhi_pdev->recovery_gen);

	cancel_delayed_work_sync(&mhi_pdev->bringup_work);
	cancel_delayed_work_sync(&mhi_pdev->amss_ready_work);
	esoc_set_amss_ready(0, false);
	timer_delete_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	cancel_work_sync(&mhi_pdev->link_recover_work);
	cancel_work_sync(&mhi_pdev->deadman_report_work);

	mutex_lock(&mhi_pdev->pm_mutex);

	/*
	 * Match 4.19 mhi_qcom: esoc reboot notifier may have already reset or
	 * powered down SDX55M; avoid graceful BAR MMIO, unregister, and D3hot.
	 */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status))
		mhi_power_down(mhi_cntrl, false);
	if (test_and_clear_bit(MHI_PCI_DEV_PREPARED, &mhi_pdev->status))
		mhi_unprepare_after_power_down(mhi_cntrl);

	mutex_unlock(&mhi_pdev->pm_mutex);
}

static void mhi_pci_reset_prepare(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	dev_info(&pdev->dev, "reset\n");

	timer_delete(&mhi_pdev->health_check_timer);

	/* Clean up MHI state */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, false);
		mhi_unprepare_after_power_down(mhi_cntrl);
	}

	/* cause internal device reset */
	mhi_soc_reset(mhi_cntrl);

	/* Be sure device reset has been executed */
	msleep(MHI_POST_RESET_DELAY_MS);
}

static void mhi_pci_reset_done(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	/* Restore initial known working PCI state */
	pci_load_saved_state(pdev, mhi_pdev->pci_state);
	pci_restore_state(pdev);

	/* Is device status available ? */
	if (!mhi_pci_is_alive(mhi_cntrl)) {
		dev_err(&pdev->dev, "reset failed\n");
		return;
	}

	err = mhi_prepare_for_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_prepare_for_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		return;
	}

	err = mhi_async_power_up(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev,
			"%s: mhi_async_power_up failed: %d\n",
			MHI_PCI_BUILD_ID, err);
		mhi_unprepare_after_power_down(mhi_cntrl);
		return;
	}

	set_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status);
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
}

static pci_ers_result_t mhi_pci_error_detected(struct pci_dev *pdev,
					       pci_channel_state_t state)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	dev_err(&pdev->dev, "PCI error detected, state = %u\n", state);

	if (state == pci_channel_io_perm_failure)
		return PCI_ERS_RESULT_DISCONNECT;

	/* Clean up MHI state */
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, false);
		mhi_unprepare_after_power_down(mhi_cntrl);
	} else {
		/* Nothing to do */
		return PCI_ERS_RESULT_RECOVERED;
	}

	pci_disable_device(pdev);

	return PCI_ERS_RESULT_NEED_RESET;
}

static pci_ers_result_t mhi_pci_slot_reset(struct pci_dev *pdev)
{
	if (pci_enable_device(pdev)) {
		dev_err(&pdev->dev, "Cannot re-enable PCI device after reset.\n");
		return PCI_ERS_RESULT_DISCONNECT;
	}

	return PCI_ERS_RESULT_RECOVERED;
}

static void mhi_pci_io_resume(struct pci_dev *pdev)
{
	struct mhi_pci_device *mhi_pdev = pci_get_drvdata(pdev);

	dev_err(&pdev->dev, "PCI slot reset done\n");

	queue_work(system_long_wq, &mhi_pdev->recovery_work);
}

static const struct pci_error_handlers mhi_pci_err_handler = {
	.error_detected = mhi_pci_error_detected,
	.slot_reset = mhi_pci_slot_reset,
	.resume = mhi_pci_io_resume,
	.reset_prepare = mhi_pci_reset_prepare,
	.reset_done = mhi_pci_reset_done,
};

static int  __maybe_unused mhi_pci_runtime_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	if (test_and_set_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status))
		return 0;

	timer_delete(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
			mhi_cntrl->ee != MHI_EE_AMSS)
		goto pci_suspend; /* Nothing to do at MHI level */

	/* Transition to M3 state */
	err = mhi_pm_suspend(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev, "failed to suspend device: %d\n", err);
		clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status);
		return -EBUSY;
	}

pci_suspend:
	pci_disable_device(pdev);
	pci_wake_from_d3(pdev, true);

	return 0;
}

static int __maybe_unused mhi_pci_runtime_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	if (test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_REMOVING, &mhi_pdev->status))
		return 0;

	if (!test_and_clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status))
		return 0;

	err = pci_enable_device(pdev);
	if (err)
		goto err_recovery;

	pci_set_master(pdev);
	pci_wake_from_d3(pdev, false);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
			mhi_cntrl->ee != MHI_EE_AMSS)
		return 0; /* Nothing to do at MHI level */

	/* Exit M3, transition to M0 state */
	err = mhi_pm_resume(mhi_cntrl);
	if (err) {
		dev_err(&pdev->dev, "failed to resume device: %d\n", err);
		goto err_recovery;
	}

	/* Resume health check */
	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);

	/* It can be a remote wakeup (no mhi runtime_get), update access time */
	pm_runtime_mark_last_busy(dev);

	return 0;

err_recovery:
	/* Do not fail to not mess up our PCI device state, the device likely
	 * lost power (d3cold) and we simply need to reset it from the recovery
	 * procedure, trigger the recovery asynchronously to prevent system
	 * suspend exit delaying.
	 */
	queue_work(system_long_wq, &mhi_pdev->recovery_work);
	pm_runtime_mark_last_busy(dev);

	return 0;
}

static unsigned int mhi_pci_effective_sys_link_mode(struct pci_dev *pdev)
{
	unsigned int mode = READ_ONCE(sys_link_mode);

	if (mode >= 2 && !qcom_pcie_rc_has_wake_irq(pdev)) {
		dev_warn_once(&pdev->dev,
			      "%s: RC%d WAKE# IRQ unavailable; falling back from sys_link_mode=%u to retained PCI D0\n",
			      MHI_PCI_BUILD_ID, pci_domain_nr(pdev->bus), mode);
		return 1;
	}

	return mode;
}

static bool mhi_pci_retain_sdx55(struct pci_dev *pdev,
				 struct mhi_pci_device *mhi_pdev)
{
	struct pci_dev *bridge = pdev->bus->self;

	return mhi_pdev->cfg == &sdx55m_mhi_config &&
	       pm_suspend_target_state == PM_SUSPEND_TO_IDLE &&
	       mhi_pci_effective_sys_link_mode(pdev) == 1 &&
	       READ_ONCE(sdx55_s2idle_skip_m3) &&
	       pdev->current_state == PCI_D0 &&
	       pdev->dev.pm_domain == &mhi_pci_pm_domain &&
	       bridge && bridge->dev.pm_domain == &mhi_pci_rp_pm_domain;
}

static int mhi_pci_esoc_sys_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	int err;

	atomic_inc(&mhi_pdev->recovery_gen);
	cancel_work_sync(&mhi_pdev->link_recover_work);
	cancel_work_sync(&mhi_pdev->deadman_report_work);
	mutex_lock(&mhi_pdev->pm_mutex);

	if (!test_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status) ||
	    test_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status) ||
	    mhi_cntrl->ee != MHI_EE_AMSS || mhi_pci_modem_hw_crashed(mhi_pdev)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	timer_delete_sync(&mhi_pdev->health_check_timer);
	cancel_work_sync(&mhi_pdev->recovery_work);
	mhi_pci_deadman_reset_baseline(mhi_pdev, false);

	/*
	 * SDX55M can signal ERRFATAL from M3 before host resume even with
	 * RC2 retained. Only s2idle with both PCI PM domains held permits
	 * leaving the transport live. Do not force an extra M0 wake vote.
	 */
	mhi_pdev->s2idle_retained = false;
	if (mhi_pci_retain_sdx55(pdev, mhi_pdev)) {
		read_lock_bh(&mhi_cntrl->pm_lock);
		if ((mhi_cntrl->pm_state == MHI_PM_M0 ||
		     mhi_cntrl->pm_state == MHI_PM_M2) &&
		    !atomic_read(&mhi_cntrl->dev_wake) &&
		    !atomic_read(&mhi_cntrl->pending_pkts))
			mhi_pdev->s2idle_retained = true;
		read_unlock_bh(&mhi_cntrl->pm_lock);
		if (!mhi_pdev->s2idle_retained) {
			mod_timer(&mhi_pdev->health_check_timer,
				  jiffies + HEALTH_CHECK_PERIOD);
			mutex_unlock(&mhi_pdev->pm_mutex);
			return -EBUSY;
		}
		set_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status);
		dev_info_once(dev, "s2idle: retaining SDX55M transport without M3\n");
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	err = mhi_pm_suspend(mhi_cntrl);
	if (err) {
		static DEFINE_RATELIMIT_STATE(m3_snap_rs, 30 * HZ, 1);

		dev_err(dev, "%s: M3 suspend failed: %d (dev_wake=%d pending=%d pm=0x%x dev=%u)\n",
			MHI_PCI_BUILD_ID, err,
			atomic_read(&mhi_cntrl->dev_wake),
			atomic_read(&mhi_cntrl->pending_pkts),
			mhi_cntrl->pm_state, mhi_cntrl->dev_state);
		if (err == -EBUSY && atomic_read(&mhi_cntrl->pending_pkts) > 0 &&
		    __ratelimit(&m3_snap_rs))
			mhi_pci_log_ip_hw0_ring_snap(mhi_cntrl, "m3-ebusy");
		mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return -EBUSY;
	}
	set_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status);

	if (mhi_pci_effective_sys_link_mode(pdev) == 1) {
		dev_info_once(dev, "system sleep: MHI M3, retaining PCI D0 and RC link\n");
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	/*
	 * Cache PCI config space locally. When mhi_pci_pm_domain is attached,
	 * clear PCI core's state_saved so no core helper attempts config
	 * restore while RC2 is powered down (BUG-008).
	 * Defer D3hot + RC2 power collapse to .suspend_late() so early
	 * dpm_suspend() aborts never bounce RC2 across <100 ms windows.
	 */
	mhi_pdev->sys_resume_early_err = 0;
	pci_save_state(pdev);
	kfree(mhi_pdev->sys_pci_state);
	mhi_pdev->sys_pci_state = pci_store_saved_state(pdev);
	if (dev->pm_domain == &mhi_pci_pm_domain)
		pci_load_saved_state(pdev, NULL);

	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;
}

static int mhi_pci_esoc_sys_suspend_late(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	int err;

	mutex_lock(&mhi_pdev->pm_mutex);
	if (!test_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status) ||
	    mhi_pdev->s2idle_retained ||
	    test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) ||
	    mhi_pci_modem_hw_crashed(mhi_pdev) ||
	    mhi_pci_effective_sys_link_mode(pdev) < 2) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	if (pm_wakeup_pending()) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return -EBUSY;
	}

	pci_set_power_state(pdev, PCI_D3hot);
	err = qcom_pcie_rc_suspend(pdev, false);
	if (err) {
		dev_err(dev,
			"%s: sys_late RC%d suspend failed: %d; returning to D0 for resume\n",
			MHI_PCI_BUILD_ID, pci_domain_nr(pdev->bus), err);
		pci_set_power_state(pdev, PCI_D0);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return -EBUSY;
	}
	set_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status);
	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;
}

static int mhi_pci_esoc_sys_resume_early(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	int err = 0;

	mutex_lock(&mhi_pdev->pm_mutex);
	mhi_pdev->sys_resume_early_err = 0;
	if (!test_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status) ||
	    mhi_pdev->s2idle_retained) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}
	if (mhi_pci_modem_hw_crashed(mhi_pdev)) {
		if (test_and_clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status))
			set_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}
	if (test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) ||
	    to_pci_dev(dev)->current_state != PCI_D0) {
		err = mhi_pci_resume_link_and_audit(mhi_pdev, false, true);
		mhi_pdev->sys_resume_early_err = err;
	}
	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;
}

static int mhi_pci_esoc_sys_resume(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;
	bool retained;
	int err = 0;

	mutex_lock(&mhi_pdev->pm_mutex);

	if (!test_and_clear_bit(MHI_PCI_DEV_SUSPENDED, &mhi_pdev->status)) {
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	retained = mhi_pdev->s2idle_retained;
	mhi_pdev->s2idle_retained = false;
	err = mhi_pdev->sys_resume_early_err;
	mhi_pdev->sys_resume_early_err = 0;
	if (mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(dev,
			 "%s: sys resume skipped: modem hw crashed (esoc_mdm_crashed=%d)\n",
			 MHI_PCI_BUILD_ID, atomic_read(&esoc_mdm_crashed));
		if (test_and_clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status))
			set_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}

	atomic_inc(&mhi_pdev->recovery_gen);
	mhi_pci_deadman_reset_baseline(mhi_pdev, false);

	/* A retained endpoint never lost its config. Do not replay an old
	 * boot snapshot (including MSI state) over a live M3 controller.
	 */
	if (err)
		goto recover;
	if (test_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status) ||
	    to_pci_dev(dev)->current_state != PCI_D0)
		err = mhi_pci_resume_link_and_audit(mhi_pdev, false, true);
	else
		err = mhi_pci_audit_link(to_pci_dev(dev), false);
	if (err || mhi_pci_modem_hw_crashed(mhi_pdev))
		goto recover;

	/* Pair M0 only with a completed M3, after the usual link audit. */
	if (!retained)
		err = mhi_pm_resume(mhi_cntrl);
	if (err) {
		dev_err(dev, "%s: M0 resume failed: %d\n", MHI_PCI_BUILD_ID, err);
		goto recover;
	}

	mod_timer(&mhi_pdev->health_check_timer, jiffies + HEALTH_CHECK_PERIOD);
	mutex_unlock(&mhi_pdev->pm_mutex);
	return 0;

recover:
	if (test_and_clear_bit(MHI_PCI_DEV_SYS_LINK_OFF, &mhi_pdev->status))
		set_bit(MHI_PCI_DEV_LINK_SUSPENDED, &mhi_pdev->status);
	if (err == -ESHUTDOWN || mhi_pci_modem_hw_crashed(mhi_pdev)) {
		dev_warn(dev,
			 "%s: sys resume recovery skipped: modem hw crashed (esoc_mdm_crashed=%d)\n",
			 MHI_PCI_BUILD_ID, atomic_read(&esoc_mdm_crashed));
		mutex_unlock(&mhi_pdev->pm_mutex);
		return 0;
	}
	mutex_unlock(&mhi_pdev->pm_mutex);
	queue_work(system_long_wq, &mhi_pdev->link_recover_work);
	return 0;
}

static int  __maybe_unused mhi_pci_suspend(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	int ret;

	/*
	 * When mhi_pci_pm_domain overrides pci_dev_pm_ops, __device_suspend()
	 * does not runtime-resume a runtime-suspended PCI endpoint before
	 * invoking .suspend().
	 */
	if (dev->pm_domain == &mhi_pci_pm_domain && pm_runtime_suspended(dev)) {
		ret = pm_runtime_resume(dev);
		if (ret < 0)
			return ret;
	}

	pm_runtime_disable(dev);
	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		ret = mhi_pci_esoc_sys_suspend(dev);
	else
		ret = mhi_pci_runtime_suspend(dev);
	if (ret)
		pm_runtime_enable(dev);
	return ret;
}

static int __maybe_unused mhi_pci_suspend_late(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);

	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		return mhi_pci_esoc_sys_suspend_late(dev);
	return 0;
}

static int __maybe_unused mhi_pci_resume_early(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);

	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		return mhi_pci_esoc_sys_resume_early(dev);
	return 0;
}

static int __maybe_unused mhi_pci_resume(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	int ret;

	/* Depending the platform, device may have lost power (d3cold), we need
	 * to resume it now to check its state and recover when necessary.
	 */
	if (mhi_pdev->esoc_hook_registered && sys_link_mode)
		ret = mhi_pci_esoc_sys_resume(dev);
	else
		ret = mhi_pci_runtime_resume(dev);
	pm_runtime_enable(dev);

	return ret;
}

static int __maybe_unused mhi_pci_freeze(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);
	struct mhi_controller *mhi_cntrl = &mhi_pdev->mhi_cntrl;

	/* We want to stop all operations, hibernation does not guarantee that
	 * device will be in the same state as before freezing, especially if
	 * the intermediate restore kernel reinitializes MHI device with new
	 * context.
	 */
	flush_work(&mhi_pdev->recovery_work);
	if (test_and_clear_bit(MHI_PCI_DEV_STARTED, &mhi_pdev->status)) {
		mhi_power_down(mhi_cntrl, true);
		mhi_unprepare_after_power_down(mhi_cntrl);
	}

	return 0;
}

static int __maybe_unused mhi_pci_restore(struct device *dev)
{
	struct mhi_pci_device *mhi_pdev = dev_get_drvdata(dev);

	/* Reinitialize the device */
	queue_work(system_long_wq, &mhi_pdev->recovery_work);

	return 0;
}

static const struct dev_pm_ops mhi_pci_pm_ops = {
	SET_RUNTIME_PM_OPS(mhi_pci_runtime_suspend, mhi_pci_runtime_resume, NULL)
#ifdef CONFIG_PM_SLEEP
	.suspend = mhi_pci_suspend,
	.resume = mhi_pci_resume,
	.suspend_late = mhi_pci_suspend_late,
	.resume_early = mhi_pci_resume_early,
	.freeze = mhi_pci_freeze,
	.thaw = mhi_pci_restore,
	.poweroff = mhi_pci_freeze,
	.restore = mhi_pci_restore,
#endif
};

/*
 * Override dev->bus->pm (pci_dev_pm_ops) on SM8250 ESOC-managed SDX55M so the
 * PCI core never runs pci_pm_resume_noirq() / pci_pm_resume() against a
 * powered-down RC2 (cfg_access=false), eliminating D3hot/D3cold -> D0 errors
 * and ~61 ms noirq BAR restore busy-waiting on every s2idle wakeup (BUG-008).
 */
#ifdef CONFIG_PM_SLEEP
static int mhi_pci_rp_pm_noop(struct device *dev)
{
	return 0;
}
#endif

static struct dev_pm_domain mhi_pci_rp_pm_domain = {
	.ops = {
#ifdef CONFIG_PM_SLEEP
		.suspend = mhi_pci_rp_pm_noop,
		.resume = mhi_pci_rp_pm_noop,
		.suspend_late = mhi_pci_rp_pm_noop,
		.resume_early = mhi_pci_rp_pm_noop,
		.suspend_noirq = mhi_pci_rp_pm_noop,
		.resume_noirq = mhi_pci_rp_pm_noop,
#endif
	},
};

static struct dev_pm_domain mhi_pci_pm_domain = {
	.ops = {
		SET_RUNTIME_PM_OPS(mhi_pci_runtime_suspend,
				   mhi_pci_runtime_resume, NULL)
#ifdef CONFIG_PM_SLEEP
		.suspend = mhi_pci_suspend,
		.resume = mhi_pci_resume,
		.suspend_late = mhi_pci_suspend_late,
		.resume_early = mhi_pci_resume_early,
		.freeze = mhi_pci_freeze,
		.thaw = mhi_pci_restore,
		.poweroff = mhi_pci_freeze,
		.restore = mhi_pci_restore,
#endif
	},
};

static struct pci_driver mhi_pci_driver = {
	.name		= "mhi-pci-generic",
	.id_table	= mhi_pci_id_table,
	.probe		= mhi_pci_probe,
	.remove		= mhi_pci_remove,
	.shutdown	= mhi_pci_shutdown,
	.err_handler	= &mhi_pci_err_handler,
	.driver.pm	= &mhi_pci_pm_ops
};
module_pci_driver(mhi_pci_driver);

MODULE_AUTHOR("Loic Poulain <loic.poulain@linaro.org>");
MODULE_DESCRIPTION("Modem Host Interface (MHI) PCI controller driver");
MODULE_LICENSE("GPL");
