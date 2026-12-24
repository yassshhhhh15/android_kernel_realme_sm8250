// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 */

#include <drm/drm_managed.h>

#include "dpu_hwio.h"
#include "dpu_hw_catalog.h"
#include "dpu_hw_lm.h"
#include "dpu_hw_dspp.h"
#include "dpu_kms.h"


/* DSPP_PCC */
#define PCC_EN BIT(0)
#define PCC_DIS 0
#define PCC_C_OFF 0x04
#define PCC_R_OFF 0x10
#define PCC_G_OFF 0x1C
#define PCC_B_OFF 0x28
#define PCC_RG_OFF 0x34
#define PCC_RB_OFF 0x40
#define PCC_GB_OFF 0x4C
#define PCC_RGB_OFF 0x58
#define PCC_RR_OFF 0x64
#define PCC_GG_OFF 0x70
#define PCC_BB_OFF 0x7C
#define PCC_RED_R_OFF 0x10
#define PCC_RED_G_OFF 0x1C
#define PCC_RED_B_OFF 0x28
#define PCC_GREEN_R_OFF 0x14
#define PCC_GREEN_G_OFF 0x20
#define PCC_GREEN_B_OFF 0x2C
#define PCC_BLUE_R_OFF 0x18
#define PCC_BLUE_G_OFF 0x24
#define PCC_BLUE_B_OFF 0x30

static void dpu_setup_dspp_pcc(struct dpu_hw_dspp *ctx,
		struct dpu_hw_pcc_cfg *cfg)
{

	u32 base;

	if (!ctx) {
		DRM_ERROR("invalid ctx %p\n", ctx);
		return;
	}

	base = ctx->cap->sblk->pcc.base;

	if (!base) {
		DRM_ERROR("invalid ctx %p pcc base 0x%x\n", ctx, base);
		return;
	}

	if (!cfg) {
		DRM_DEBUG_DRIVER("disable pcc feature\n");
		DPU_REG_WRITE(&ctx->hw, base, PCC_DIS);
		return;
	}

	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_R_OFF, cfg->r.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_G_OFF, cfg->r.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_B_OFF, cfg->r.b);

	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_R_OFF, cfg->g.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_G_OFF, cfg->g.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_B_OFF, cfg->g.b);

	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_R_OFF, cfg->b.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_G_OFF, cfg->b.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_B_OFF, cfg->b.b);

	DPU_REG_WRITE(&ctx->hw, base, PCC_EN);
}

static void dpu_setup_dspp_pcc_v4(struct dpu_hw_dspp *ctx,
		const struct dpu_hw_pcc_v4_cfg *cfg)
{
	u32 base;
	const struct dpu_hw_pcc_v4_coeff *coeffs[3];
	u32 rr[3], gg[3], bb[3];
	int i;

	if (!ctx)
		return;

	base = ctx->cap->sblk->pcc.base;
	if (!base)
		return;

	if (!cfg) {
		DPU_REG_WRITE(&ctx->hw, base, PCC_DIS);
		return;
	}

	coeffs[0] = &cfg->r;
	coeffs[1] = &cfg->g;
	coeffs[2] = &cfg->b;
	rr[0] = cfg->r_rr; gg[0] = cfg->r_gg; bb[0] = cfg->r_bb;
	rr[1] = cfg->g_rr; gg[1] = cfg->g_gg; bb[1] = cfg->g_bb;
	rr[2] = cfg->b_rr; gg[2] = cfg->b_gg; bb[2] = cfg->b_bb;

	for (i = 0; i < 3; i++) {
		u32 pbase = base + i * sizeof(u32);

		DPU_REG_WRITE(&ctx->hw, pbase + PCC_C_OFF, coeffs[i]->c);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_R_OFF, coeffs[i]->r);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_G_OFF, coeffs[i]->g);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_B_OFF, coeffs[i]->b);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_RG_OFF, coeffs[i]->rg);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_RB_OFF, coeffs[i]->rb);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_GB_OFF, coeffs[i]->gb);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_RGB_OFF, coeffs[i]->rgb);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_RR_OFF, rr[i]);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_GG_OFF, gg[i]);
		DPU_REG_WRITE(&ctx->hw, pbase + PCC_BB_OFF, bb[i]);
	}

	DPU_REG_WRITE(&ctx->hw, base, PCC_EN);
}

/**
 * dpu_hw_dspp_init() - Initializes the DSPP hw driver object.
 * should be called once before accessing every DSPP.
 * @dev:  Corresponding device for devres management
 * @cfg:  DSPP catalog entry for which driver object is required
 * @addr: Mapped register io address of MDP
 * Return: pointer to structure or ERR_PTR
 */
struct dpu_hw_dspp *dpu_hw_dspp_init(struct drm_device *dev,
				     const struct dpu_dspp_cfg *cfg,
				     void __iomem *addr)
{
	struct dpu_hw_dspp *c;

	if (!addr)
		return ERR_PTR(-EINVAL);

	c = drmm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	c->hw.blk_addr = addr + cfg->base;
	c->hw.log_mask = DPU_DBG_MASK_DSPP;

	/* Assign ops */
	c->idx = cfg->id;
	c->cap = cfg;
	if (c->cap->sblk->pcc.base) {
		c->ops.setup_pcc = dpu_setup_dspp_pcc;
		c->ops.setup_pcc_v4 = dpu_setup_dspp_pcc_v4;
	}

	return c;
}
