/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_COMPAT_618_QCOM_SCM_H_
#define _CAM_COMPAT_618_QCOM_SCM_H_
#include <linux/firmware/qcom/qcom_scm.h>

static inline int qcom_scm_smmu_notify_secure_lut(u64 dev_id, bool secure)
{
	return 0;
}

static inline int qcom_scm_camera_protect_phy_lanes(bool protect, u64 regmask)
{
	return 0;
}
#endif
