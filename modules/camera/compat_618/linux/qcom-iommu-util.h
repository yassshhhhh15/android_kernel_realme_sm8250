/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_COMPAT_618_QCOM_IOMMU_UTIL_H_
#define _CAM_COMPAT_618_QCOM_IOMMU_UTIL_H_
#include <linux/iommu.h>
#include <linux/dma-mapping.h>
#include <soc/qcom/secure_buffer.h>

#ifndef IOMMU_SYS_CACHE
#define IOMMU_SYS_CACHE			(0)
#define IOMMU_SYS_CACHE_NWA		(0)
#endif
#define IOMMU_USE_UPSTREAM_HINT		(IOMMU_SYS_CACHE)
#define IOMMU_USE_LLC_NWA		(IOMMU_SYS_CACHE_NWA)

#define IOMMU_FAULT_TRANSLATION		(1 << 2)
#define IOMMU_FAULT_PERMISSION		(1 << 3)
#define IOMMU_FAULT_EXTERNAL		(1 << 4)
#define IOMMU_FAULT_TRANSACTION_STALLED	(1 << 5)

struct qcom_iommu_fault_ids {
	u32 bid;
	u32 pid;
	u32 mid;
};

static inline int qcom_iommu_get_fault_ids(struct iommu_domain *domain,
					   struct qcom_iommu_fault_ids *f_ids)
{
	return -ENODEV;
}
#endif
