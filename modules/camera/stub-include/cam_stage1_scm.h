#ifndef _CAM_STAGE1_SCM_H
#define _CAM_STAGE1_SCM_H
/*
 * Stage-1 E5: <linux/qcom_scm.h> resolves to the pinned GKI header, which
 * lacks the vendor camera extensions declared in the vendor msm-kernel
 * header (qcom_scm.h:260,275-276). The vendor include dir cannot take
 * precedence (kbuild searches GKI first). Declare the two missing
 * prototypes here with identical signatures; Kbuild force-includes this
 * header (-include). Only primitive types are involved, so no CRC-relevant
 * type exposure changes. Link/CRC provenance: qcom-scm.ko in the E5D9
 * ramdisk exports both with matching CRCs (see ABI manifest).
 */
#include <linux/types.h>

extern int qcom_scm_smmu_notify_secure_lut(u64 dev_id, bool secure);
extern int qcom_scm_camera_protect_phy_lanes(bool protect, u64 regmask);
#endif
