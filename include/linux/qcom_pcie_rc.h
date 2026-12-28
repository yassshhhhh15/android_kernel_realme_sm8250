/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_QCOM_PCIE_RC_H
#define _LINUX_QCOM_PCIE_RC_H

#include <linux/errno.h>
#include <linux/pci.h>

#if IS_ENABLED(CONFIG_PCIE_QCOM)
int qcom_pcie_rc_suspend(struct pci_dev *ep_pdev, bool link_down);
int qcom_pcie_rc_resume(struct pci_dev *ep_pdev);
bool qcom_pcie_rc_has_wake_irq(struct pci_dev *ep_pdev);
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
#endif

#endif /* _LINUX_QCOM_PCIE_RC_H */