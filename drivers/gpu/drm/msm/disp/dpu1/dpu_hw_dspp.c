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

/* DSPP_GAMUT v4.2 */
#define GAMUT_TABLE_SEL_OFF		0x04
#define GAMUT_UPPER_COLOR_OFF		0x08
#define GAMUT_LOWER_COLOR_OFF		0x0c
#define GAMUT_SCALEA_OFFSET_OFF		0x10
#define GAMUT_SCALEB_OFFSET_OFF		0xe0
#define GAMUT_TABLE0_SEL		BIT(12)
#define GAMUT_MAP_EN			BIT(1)
#define GAMUT_EN			BIT(0)
#define GAMUT_MODE_13B_OFF		640
#define GAMUT_MODE_5_OFF		1248
#define GAMUT_MODE_17_OP		0
#define GAMUT_MODE_5_OP			1
#define GAMUT_MODE_13A_OP		2
#define GAMUT_MODE_13B_OP		3

static void dpu_setup_dspp_gamut_v42(struct dpu_hw_dspp *ctx,
				     const struct dpu_hw_gamut_v4_cfg *cfg)
{
	u32 base, op_mode, tbl_len, tbl_off, scale_off, i, j;

	if (!ctx)
		return;
	base = ctx->cap->sblk->gamut.base;
	if (!base)
		return;
	if (!cfg) {
		DPU_REG_WRITE(&ctx->hw, base, 0);
		return;
	}

	op_mode = DPU_REG_READ(&ctx->hw, base);
	switch (cfg->mode) {
	case DPU_GAMUT_3D_MODE_17:
		tbl_len = DPU_GAMUT_3D_MODE17_TBL_SZ;
		tbl_off = 0;
		scale_off = GAMUT_SCALEA_OFFSET_OFF;
		op_mode = GAMUT_MODE_17_OP << 2;
		break;
	case DPU_GAMUT_3D_MODE_13:
		op_mode = (op_mode & (BIT(4) - 1)) >> 2;
		op_mode = (op_mode == GAMUT_MODE_13A_OP) ? GAMUT_MODE_13B_OP : GAMUT_MODE_13A_OP;
		tbl_len = DPU_GAMUT_3D_MODE13_TBL_SZ;
		tbl_off = (op_mode == GAMUT_MODE_13A_OP) ? 0 : GAMUT_MODE_13B_OFF;
		scale_off = (op_mode == GAMUT_MODE_13A_OP) ?
			    GAMUT_SCALEA_OFFSET_OFF : GAMUT_SCALEB_OFFSET_OFF;
		op_mode <<= 2;
		break;
	case DPU_GAMUT_3D_MODE_5:
		tbl_len = DPU_GAMUT_3D_MODE5_TBL_SZ;
		tbl_off = GAMUT_MODE_5_OFF;
		scale_off = GAMUT_SCALEB_OFFSET_OFF;
		op_mode = GAMUT_MODE_5_OP << 2;
		break;
	default:
		return;
	}

	if (cfg->flags & DPU_GAMUT_3D_MAP_EN)
		op_mode |= GAMUT_MAP_EN;
	op_mode |= GAMUT_EN;

	for (i = 0; i < DPU_GAMUT_3D_TBL_NUM; i++) {
		u32 reg = (GAMUT_TABLE0_SEL << i) | (tbl_off & (BIT(11) - 1));

		DPU_REG_WRITE(&ctx->hw, base + GAMUT_TABLE_SEL_OFF, reg);
		for (j = 0; j < tbl_len; j++) {
			DPU_REG_WRITE(&ctx->hw, base + GAMUT_LOWER_COLOR_OFF, cfg->col[i][j].c2_c1);
			DPU_REG_WRITE(&ctx->hw, base + GAMUT_UPPER_COLOR_OFF, cfg->col[i][j].c0);
		}
	}

	if (op_mode & GAMUT_MAP_EN) {
		for (i = 0; i < DPU_GAMUT_3D_SCALE_OFF_TBL_NUM; i++) {
			u32 tbl_base = base + scale_off +
				       i * DPU_GAMUT_3D_SCALE_OFF_SZ * sizeof(u32);

			for (j = 0; j < DPU_GAMUT_3D_SCALE_OFF_SZ; j++) {
				u32 v = cfg->scale_off[i][j];

				v = ((v & 0x1ffff000U) << 3) | (v & 0xfffU);
				DPU_REG_WRITE(&ctx->hw, tbl_base + j * sizeof(u32), v);
			}
		}
	}

	DPU_REG_WRITE(&ctx->hw, base, op_mode);
	pr_info_once("dpu_dspp: GAMUT v4.2 programmed idx=%d mode=%u op=0x%x\n",
		     ctx->idx, cfg->mode, op_mode);
}

/* DSPP_GC v1.8 */
#define GC_C0_OFF			0x04
#define GC_C0_INDEX_OFF			0x08
#define GC_LUT_SWAP_OFF			0x1c
#define GC_EN				BIT(0)
#define GC_8B_ROUND_EN			BIT(1)

static void dpu_setup_dspp_gc_v18(struct dpu_hw_dspp *ctx,
				  const struct dpu_hw_gc_v1_cfg *cfg)
{
	u32 base, c0_off, c1_off, c2_off, i, op_mode;

	if (!ctx)
		return;
	base = ctx->cap->sblk->gc.base;
	if (!base)
		return;
	if (!cfg) {
		DPU_REG_WRITE(&ctx->hw, base, 0);
		return;
	}

	c0_off = base + GC_C0_INDEX_OFF;
	c1_off = c0_off + sizeof(u32) * 2;
	c2_off = c1_off + sizeof(u32) * 2;
	DPU_REG_WRITE(&ctx->hw, c0_off, 0);
	DPU_REG_WRITE(&ctx->hw, c1_off, 0);
	DPU_REG_WRITE(&ctx->hw, c2_off, 0);

	c0_off = base + GC_C0_OFF;
	c1_off = c0_off + sizeof(u32) * 2;
	c2_off = c1_off + sizeof(u32) * 2;
	for (i = 0; i < DPU_PGC_TBL_LEN; i++) {
		DPU_REG_WRITE(&ctx->hw, c0_off, cfg->c0[i]);
		DPU_REG_WRITE(&ctx->hw, c1_off, cfg->c1[i]);
		DPU_REG_WRITE(&ctx->hw, c2_off, cfg->c2[i]);
	}

	DPU_REG_WRITE(&ctx->hw, base + GC_LUT_SWAP_OFF, BIT(0));
	op_mode = GC_EN | ((cfg->flags & DPU_PGC_8B_ROUND) ? GC_8B_ROUND_EN : 0);
	DPU_REG_WRITE(&ctx->hw, base, op_mode);
	pr_info_once("dpu_dspp: GC v1.8 programmed idx=%d op=0x%x\n", ctx->idx, op_mode);
}

/* DSPP_IGC v3.1 (LUT writes go through DSPP_TOP at mdp + 0x300) */
#define DSPP_TOP_SM8250_OFF		0x300
#define IGC_OPMODE_OFF			0x0
#define IGC_DITHER_OFF			0x7e0
#define IGC_C0_OFF			0x0
#define IGC_DATA_MASK			(BIT(12) - 1)
#define IGC_INDEX_UPDATE		BIT(25)
#define IGC_DSPP_SEL_MASK(n)		((0xfU & ~(1U << (n))) << 28)
#define IGC_EN				BIT(0)
#define IGC_DITHER_DATA_MASK		(BIT(4) - 1)

static void dpu_setup_dspp_igc_v31(struct dpu_hw_dspp *ctx,
				   const struct dpu_hw_igc_v3_cfg *cfg)
{
	const u32 *tbl[3];
	u32 base, dspp_sel, i, j;

	if (!ctx || !ctx->hw_top.blk_addr)
		return;
	base = ctx->cap->sblk->igc.base;
	if (!cfg) {
		DPU_REG_WRITE(&ctx->hw, base + IGC_OPMODE_OFF, 0);
		return;
	}

	dspp_sel = IGC_DSPP_SEL_MASK(ctx->idx - DSPP_0);
	tbl[0] = cfg->c0;
	tbl[1] = cfg->c1;
	tbl[2] = cfg->c2;
	for (i = 0; i < 3; i++) {
		u32 off = IGC_C0_OFF + i * sizeof(u32);

		for (j = 0; j < DPU_IGC_TBL_LEN; j++) {
			u32 v = (tbl[i][j] & IGC_DATA_MASK) | dspp_sel;

			if (j == 0)
				v |= IGC_INDEX_UPDATE;
			DPU_REG_WRITE(&ctx->hw_top, off, v);
		}
	}

	if (cfg->flags & DPU_IGC_DITHER_ENABLE)
		DPU_REG_WRITE(&ctx->hw, base + IGC_DITHER_OFF,
			      cfg->strength & IGC_DITHER_DATA_MASK);
	DPU_REG_WRITE(&ctx->hw, base + IGC_OPMODE_OFF, IGC_EN);
	pr_info_once("dpu_dspp: IGC v3.1 programmed idx=%d\n", ctx->idx);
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
	if (c->cap->sblk->gamut.base && c->cap->sblk->gamut.version == 0x40002)
		c->ops.setup_gamut_v42 = dpu_setup_dspp_gamut_v42;
	if (c->cap->sblk->gc.base && c->cap->sblk->gc.version == 0x10008)
		c->ops.setup_gc_v18 = dpu_setup_dspp_gc_v18;
	if (c->cap->sblk->igc.version == 0x30001) {
		c->hw_top.blk_addr = addr + DSPP_TOP_SM8250_OFF;
		c->hw_top.log_mask = DPU_DBG_MASK_DSPP;
		c->ops.setup_igc_v31 = dpu_setup_dspp_igc_v31;
	}

	return c;
}

void dpu_hw_dspp_read_opmodes(struct dpu_hw_dspp *ctx,
			      u32 *pcc, u32 *gamut, u32 *gc, u32 *igc)
{
	*pcc = *gamut = *gc = *igc = 0;
	if (!ctx || !ctx->cap || !ctx->cap->sblk)
		return;
	if (ctx->cap->sblk->pcc.base)
		*pcc = DPU_REG_READ(&ctx->hw, ctx->cap->sblk->pcc.base);
	if (ctx->cap->sblk->gamut.base)
		*gamut = DPU_REG_READ(&ctx->hw, ctx->cap->sblk->gamut.base);
	if (ctx->cap->sblk->gc.base)
		*gc = DPU_REG_READ(&ctx->hw, ctx->cap->sblk->gc.base);
	if (ctx->cap->sblk->igc.version == 0x30001)
		*igc = DPU_REG_READ(&ctx->hw, ctx->cap->sblk->igc.base + IGC_OPMODE_OFF);
}
