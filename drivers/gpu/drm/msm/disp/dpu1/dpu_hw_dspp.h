/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 */

#ifndef _DPU_HW_DSPP_H
#define _DPU_HW_DSPP_H

struct dpu_hw_dspp;

/**
 * struct dpu_hw_pcc_coeff - PCC coefficient structure for each color
 *                            component.
 * @r: red coefficient.
 * @g: green coefficient.
 * @b: blue coefficient.
 */

struct dpu_hw_pcc_coeff {
	__u32 r;
	__u32 g;
	__u32 b;
};

/**
 * struct dpu_hw_pcc - pcc feature structure
 * @r: red coefficients.
 * @g: green coefficients.
 * @b: blue coefficients.
 */
struct dpu_hw_pcc_cfg {
	struct dpu_hw_pcc_coeff r;
	struct dpu_hw_pcc_coeff g;
	struct dpu_hw_pcc_coeff b;
};

struct dpu_hw_pcc_v4_coeff {
	__u32 c;
	__u32 r;
	__u32 g;
	__u32 b;
	__u32 rg;
	__u32 gb;
	__u32 rb;
	__u32 rgb;
};

struct dpu_hw_pcc_v4_cfg {
	__u64 flags;
	struct dpu_hw_pcc_v4_coeff r;
	struct dpu_hw_pcc_v4_coeff g;
	struct dpu_hw_pcc_v4_coeff b;
	__u32 r_rr;
	__u32 r_gg;
	__u32 r_bb;
	__u32 g_rr;
	__u32 g_gg;
	__u32 g_bb;
	__u32 b_rr;
	__u32 b_gg;
	__u32 b_bb;
};

#define DPU_GAMUT_3D_MODE_17		1
#define DPU_GAMUT_3D_MODE_5		2
#define DPU_GAMUT_3D_MODE_13		3
#define DPU_GAMUT_3D_MODE17_TBL_SZ	1229
#define DPU_GAMUT_3D_MODE5_TBL_SZ	32
#define DPU_GAMUT_3D_MODE13_TBL_SZ	550
#define DPU_GAMUT_3D_SCALE_OFF_SZ	16
#define DPU_GAMUT_3D_TBL_NUM		4
#define DPU_GAMUT_3D_SCALE_OFF_TBL_NUM	3
#define DPU_GAMUT_3D_MAP_EN		BIT(0)

struct dpu_hw_gamut_v4_col {
	__u32 c2_c1;
	__u32 c0;
};

struct dpu_hw_gamut_v4_cfg {
	__u64 flags;
	__u32 mode;
	__u32 scale_off[DPU_GAMUT_3D_SCALE_OFF_TBL_NUM][DPU_GAMUT_3D_SCALE_OFF_SZ];
	struct dpu_hw_gamut_v4_col col[DPU_GAMUT_3D_TBL_NUM][DPU_GAMUT_3D_MODE17_TBL_SZ];
};

#define DPU_PGC_TBL_LEN			512
#define DPU_PGC_8B_ROUND		BIT(0)

struct dpu_hw_gc_v1_cfg {
	__u64 flags;
	__u32 c0[DPU_PGC_TBL_LEN];
	__u32 c1[DPU_PGC_TBL_LEN];
	__u32 c2[DPU_PGC_TBL_LEN];
};

#define DPU_IGC_TBL_LEN			256
#define DPU_IGC_DITHER_ENABLE		BIT(0)

struct dpu_hw_igc_v3_cfg {
	__u64 flags;
	__u32 c0[DPU_IGC_TBL_LEN];
	__u32 c1[DPU_IGC_TBL_LEN];
	__u32 c2[DPU_IGC_TBL_LEN];
	__u32 strength;
	__u32 c0_last;
	__u32 c1_last;
	__u32 c2_last;
};

/**
 * struct dpu_hw_dspp_ops - interface to the dspp hardware driver functions
 * Caller must call the init function to get the dspp context for each dspp
 * Assumption is these functions will be called after clocks are enabled
 */
struct dpu_hw_dspp_ops {
	/**
	 * setup_pcc - setup dspp pcc
	 * @ctx: Pointer to dspp context
	 * @cfg: Pointer to configuration
	 */
	void (*setup_pcc)(struct dpu_hw_dspp *ctx, struct dpu_hw_pcc_cfg *cfg);
	void (*setup_pcc_v4)(struct dpu_hw_dspp *ctx, const struct dpu_hw_pcc_v4_cfg *cfg);
	void (*setup_gamut_v42)(struct dpu_hw_dspp *ctx, const struct dpu_hw_gamut_v4_cfg *cfg);
	void (*setup_gc_v18)(struct dpu_hw_dspp *ctx, const struct dpu_hw_gc_v1_cfg *cfg);
	void (*setup_igc_v31)(struct dpu_hw_dspp *ctx, const struct dpu_hw_igc_v3_cfg *cfg);

};

/**
 * struct dpu_hw_dspp - dspp description
 * @base: Hardware block base structure
 * @hw: Block hardware details
 * @idx: DSPP index
 * @cap: Pointer to layer_cfg
 * @ops: Pointer to operations possible for this DSPP
 */
struct dpu_hw_dspp {
	struct dpu_hw_blk base;
	struct dpu_hw_blk_reg_map hw;
	struct dpu_hw_blk_reg_map hw_top;

	/* dspp */
	int idx;
	const struct dpu_dspp_cfg *cap;

	/* Ops */
	struct dpu_hw_dspp_ops ops;
};

/**
 * dpu_hw_dspp - convert base object dpu_hw_base to container
 * @hw: Pointer to base hardware block
 * return: Pointer to hardware block container
 */
static inline struct dpu_hw_dspp *to_dpu_hw_dspp(struct dpu_hw_blk *hw)
{
	return container_of(hw, struct dpu_hw_dspp, base);
}

struct dpu_hw_dspp *dpu_hw_dspp_init(struct drm_device *dev,
				     const struct dpu_dspp_cfg *cfg,
				     void __iomem *addr);
void dpu_hw_dspp_read_opmodes(struct dpu_hw_dspp *ctx,
			      u32 *pcc, u32 *gamut, u32 *gc, u32 *igc);

#endif /*_DPU_HW_DSPP_H */

