/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _VIDC_MSM_BUS_COMPAT_H_
#define _VIDC_MSM_BUS_COMPAT_H_

#include <linux/device.h>
#include <linux/interconnect.h>
#include <linux/limits.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

/* 4.19 Kona msm-bus-ids.h constants */
#define VIDC_419_BUS_MASTER_AMPSS_M0    1
#define VIDC_419_BUS_MASTER_VIDEO_P0    63
#define VIDC_419_BUS_MASTER_LLCC        129
#define VIDC_419_BUS_SLAVE_EBI_CH0      512
#define VIDC_419_BUS_SLAVE_VENUS_CFG    596
#define VIDC_419_BUS_SLAVE_LLCC         770

/* 5.15 qcom,kona.h interconnect node IDs (qnoc_kona) */
#define VIDC_515_ICC_MASTER_APPSS_PROC  2
#define VIDC_515_ICC_MASTER_LLCC        3
#define VIDC_515_ICC_MASTER_VIDEO_P0    28
#define VIDC_515_ICC_MASTER_CRYPTO      31
#define VIDC_515_ICC_SLAVE_EBI1         512
#define VIDC_515_ICC_SLAVE_VENUS_CFG    549
#define VIDC_515_ICC_SLAVE_LLCC         558

struct msm_bus_client_handle {
	struct icc_path *path;
	char name[32];
	int src_id;
	int dst_id;
};

static inline struct msm_bus_client_handle *
vidc_icc_bus_register(struct device *dev, u32 mas, u32 slv, const char *name)
{
	struct msm_bus_client_handle *cl;
	int src = -1, dst = -1;

	cl = kzalloc(sizeof(*cl), GFP_KERNEL);
	if (!cl)
		return ERR_PTR(-ENOMEM);

	strscpy(cl->name, name ? name : "vidc-bus", sizeof(cl->name));

	if (mas == VIDC_419_BUS_MASTER_AMPSS_M0 &&
	    slv == VIDC_419_BUS_SLAVE_VENUS_CFG) {
		src = VIDC_515_ICC_MASTER_APPSS_PROC;
		dst = VIDC_515_ICC_SLAVE_VENUS_CFG;
	} else if (mas == VIDC_419_BUS_MASTER_LLCC &&
		   slv == VIDC_419_BUS_SLAVE_EBI_CH0) {
		src = VIDC_515_ICC_MASTER_LLCC;
		dst = VIDC_515_ICC_SLAVE_EBI1;
	} else if (mas == VIDC_419_BUS_MASTER_VIDEO_P0 &&
		   slv == VIDC_419_BUS_SLAVE_LLCC) {
		src = VIDC_515_ICC_MASTER_VIDEO_P0;
		dst = VIDC_515_ICC_SLAVE_LLCC;
	} else if (mas == VIDC_419_BUS_MASTER_VIDEO_P0 &&
		   slv == VIDC_419_BUS_SLAVE_EBI_CH0) {
		src = VIDC_515_ICC_MASTER_VIDEO_P0;
		dst = VIDC_515_ICC_SLAVE_EBI1;
	}

	cl->src_id = src;
	cl->dst_id = dst;

	if (dev && name) {
		struct icc_path *path = of_icc_get(dev, name);
		if (IS_ERR_OR_NULL(path)) {
			cl->path = NULL;
		} else {
			cl->path = path;
			pr_info("msm_vidc: of_icc_get(%s) ok\n", cl->name);
		}
	} else {
		cl->path = NULL;
	}
	return cl;
}

static inline struct msm_bus_client_handle *
msm_bus_scale_register(u32 mas, u32 slv, char *name, bool active_only)
{
	return vidc_icc_bus_register(NULL, mas, slv, name);
}

static inline void msm_bus_scale_unregister(struct msm_bus_client_handle *cl)
{
	if (!cl)
		return;
	if (cl->path) {
		icc_set_bw(cl->path, 0, 0);
		icc_put(cl->path);
		cl->path = NULL;
	}
	kfree(cl);
}

static inline int msm_bus_scale_update_bw(struct msm_bus_client_handle *cl,
					  u64 ab, u64 ib)
{
	u64 ab_kbps, ib_kbps;
	u32 avg, peak;
	int rc;

	if (!cl || !cl->path)
		return 0;

	/* hfi_common passes Bps (ab_kbps * 1000); 5.15 icc_set_bw expects kBps */
	ab_kbps = ab ? ((ab / 1000) ? (ab / 1000) : 1) : 0;
	ib_kbps = ib ? ((ib / 1000) ? (ib / 1000) : 1) : 0;
	avg = (ab_kbps > U32_MAX) ? U32_MAX : (u32)ab_kbps;
	peak = ib_kbps ? ((ib_kbps > U32_MAX) ? U32_MAX : (u32)ib_kbps) : avg;
	rc = icc_set_bw(cl->path, avg, peak);
	pr_info("msm_vidc: icc_set_bw(%s, avg=%u peak=%u kBps) rc=%d\n",
		cl->name, avg, peak, rc);
	return rc;
}

#endif
