/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Stage-1 E5 stub: the camera tree's cam_smmu_api.h includes
 * <linux/msm_ion.h> unconditionally, but the kernel-internal ION header
 * exists in neither the pinned GKI tree nor the vendor msm-kernel source
 * (only the UAPI linux/msm_ion.h remains). On the 5.15 dma-buf path the
 * camera sources consume zero symbols from this header (verified by grep:
 * no ion_client/ion_map/ION_HEAP consumers), so an empty stub preserves
 * the build without changing any compiled code.
 */
#ifndef _STAGE1_STUB_LINUX_MSM_ION_H
#define _STAGE1_STUB_LINUX_MSM_ION_H
#endif
