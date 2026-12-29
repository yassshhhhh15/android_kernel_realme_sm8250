/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_QCOM_PCIE_RC_H
#define _LINUX_QCOM_PCIE_RC_H

#include <linux/errno.h>
#include <linux/pci.h>

struct phy;

#if IS_ENABLED(CONFIG_PCIE_QCOM)
int qcom_pcie_rc_suspend(struct pci_dev *ep_pdev, bool link_down);
int qcom_pcie_rc_resume(struct pci_dev *ep_pdev);
bool qcom_pcie_rc_has_wake_irq(struct pci_dev *ep_pdev);
bool qcom_pcie_rc_515_compat(struct pci_dev *ep_pdev);
bool qcom_pcie_rc_drv_ready(struct pci_dev *ep_pdev);
int qcom_pcie_rc_drv_suspend(struct pci_dev *ep_pdev);
int qcom_pcie_rc_drv_resume(struct pci_dev *ep_pdev);
void qcom_pcie_rc_drv_enable_irqs(struct pci_dev *ep_pdev);
#else
static inline int qcom_pcie_rc_suspend(struct pci_dev *ep_pdev, bool link_down)
{
	return -ENODEV;
}

static inline int qcom_pcie_rc_resume(struct pci_dev *ep_pdev)
{
	return -ENODEV;
}

static inline bool qcom_pcie_rc_has_wake_irq(struct pci_dev *ep_pdev)
{
	return false;
}

static inline bool qcom_pcie_rc_515_compat(struct pci_dev *ep_pdev)
{
	return false;
}

static inline bool qcom_pcie_rc_drv_ready(struct pci_dev *ep_pdev)
{
	return false;
}

static inline int qcom_pcie_rc_drv_suspend(struct pci_dev *ep_pdev)
{
	return -ENODEV;
}

static inline int qcom_pcie_rc_drv_resume(struct pci_dev *ep_pdev)
{
	return -ENODEV;
}

static inline void qcom_pcie_rc_drv_enable_irqs(struct pci_dev *ep_pdev)
{
}
#endif

#if IS_ENABLED(CONFIG_PHY_QCOM_QMP_PCIE)
int qcom_qmp_pcie_drv_suspend(struct phy *phy);
int qcom_qmp_pcie_drv_resume(struct phy *phy);
#else
static inline int qcom_qmp_pcie_drv_suspend(struct phy *phy)
{
	return -ENODEV;
}

static inline int qcom_qmp_pcie_drv_resume(struct phy *phy)
{
	return -ENODEV;
}
#endif

#if IS_ENABLED(CONFIG_QCOM_FASTRPC)
int qcom_fastrpc_adsp_nudge(void);
#else
static inline int qcom_fastrpc_adsp_nudge(void)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_QCOM_PCIE_RC_H */
