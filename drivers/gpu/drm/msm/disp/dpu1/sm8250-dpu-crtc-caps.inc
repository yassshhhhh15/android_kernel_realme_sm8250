/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ColorOS SDM / libsdedrm CRTC capabilities and sync properties for SM8250.
 */

#include <linux/soc/qcom/ubwc.h>

static void sm8250_dpu_put_crtc_caps(struct drm_device *dev, void *data)
{
	drm_property_blob_put(data);
}

static int sm8250_dpu_add_crtc_caps(struct drm_crtc *crtc, struct dpu_kms *kms)
{
	static const char * const sde_crtc_blob_props[] = {
		"SDE_DSPP_PCC_V4",
		"SDE_DSPP_IGC_V3",
		"SDE_DSPP_GAMUT_V4",
		"SDE_DSPP_GC_V1",
		"SDE_DSPP_PA_HSIC_V1",
		"SDE_DSPP_PA_SIXZONE_V1",
		"SDE_DSPP_PA_MEMCOL_SKIN_V1",
		"SDE_DSPP_PA_MEMCOL_SKY_V1",
		"SDE_DSPP_PA_MEMCOL_FOLIAGE_V1",
		"SDE_DSPP_PA_MEMCOL_PROT_V1",
		"SDE_DSPP_PA_DITHER_V1",
		"SDE_LM_GC_V1",
	};
	static const char * const sde_crtc_noop_props[] = {
		"SDE_DSPP_AD_V4_MODE",
		"SDE_DSPP_AD_V4_INIT",
		"SDE_DSPP_AD_V4_CFG",
		"SDE_DSPP_AD_V4_INPUT",
		"SDE_DSPP_AD_V4_ROI",
		"SDE_DSPP_AD_V4_BACKLIGHT",
		"SDE_DSPP_AD_V4_ASSERTIVENESS",
		"SDE_DSPP_AD_V4_STRENGTH",
		"SDE_DSPP_HIST_CTRL_V1",
		"SDE_DSPP_HIST_IRQ_V1",
		"SDE_DSPP_VLUT_V1",
		"sv_bl_scale",
		"bl_scale",
	};
	const struct dpu_mdss_cfg *catalog = kms->catalog;
	const struct dpu_caps *caps = catalog->caps;
	const struct dpu_perf_cfg *perf = catalog->perf;
	const struct qcom_ubwc_cfg_data *mdss = kms->mdss;
	struct drm_device *dev = crtc->dev;
	struct drm_property_blob *blob;
	struct drm_property *property;
	char data[1536];
	int i, len, ret;

	if (!of_machine_is_compatible("qcom,sm8250"))
		return 0;

	len = scnprintf(data, sizeof(data),
			"hw_version=%u\nmax_linewidth=%u\nmax_blendstages=%u\n"
			"qseed_type=qseed3lite\nhas_src_split=%u\n"
			"has_hdr=1\nhas_hdr_plus=0\n"
			"max_bandwidth_low=%llu\nmax_bandwidth_high=%llu\n"
			"min_core_ib=%llu\nmin_llcc_ib=%llu\nmin_dram_ib=%llu\n"
			"max_mdp_clk=%llu\nmin_prefill_lines=%u\n"
			"undersized_prefill_lines=%u\nxtra_prefill_lines=%u\n"
			"macrotile_prefill_lines=%u\nyuv_nv12_prefill_lines=%u\n"
			"linear_prefill_lines=%u\ndownscaling_prefill_lines=%u\n"
			"core_ib_ff=6.0\ncore_clk_ff=1.0\n"
			"comp_ratio_rt=NV12/5/1/1.23 AB24/5/1/1.23 XB24/5/1/1.23 AB30/5/1/1.23 XB30/5/1/1.23\n"
			"comp_ratio_nrt=NV12/5/1/1.25 AB24/5/1/1.25 XB24/5/1/1.25 AB30/5/1/1.25 XB30/5/1/1.25\n"
			"dest_scale_prefill_lines=2\namortizable_threshold=25\n"
			"num_mnoc_ports=2\naxi_bus_width=32\n"
			"smart_dma_rev=smart_dma_v2p5\n"
			/* Oplus reports SDE_MAX_DIM_LAYERS - 1 */
			"dim_layer_v1_max_layers=6\n"
			"sec_ui_blendstage=%u\n",
			readl_relaxed(kms->mmio), caps->max_mixer_width,
			caps->max_mixer_blendstages, caps->has_src_split,
			(u64)perf->max_bw_low * 1000, (u64)perf->max_bw_high * 1000,
			(u64)perf->min_core_ib * 1000, (u64)perf->min_llcc_ib * 1000,
			(u64)perf->min_dram_ib * 1000, kms->perf.max_core_clk_rate,
			perf->min_prefill_lines, perf->undersized_prefill_lines,
			perf->xtra_prefill_lines, perf->macrotile_prefill_lines,
			perf->yuv_nv12_prefill_lines, perf->linear_prefill_lines,
			perf->downscaling_prefill_lines,
			caps->max_mixer_blendstages);
	if (mdss && mdss->ubwc_enc_version) {
		len += scnprintf(data + len, sizeof(data) - len,
				 "UBWC version=%u\nUBWC macrotile_mode=%u\n"
				 "UBWC highest banking bit=%u\nUBWC swizzle=%u\n"
				 "DDR version=%s\n",
				 mdss->ubwc_enc_version, mdss->macrotile_mode,
				 mdss->highest_bank_bit, mdss->ubwc_swizzle,
				 mdss->highest_bank_bit == 15 ? "DDR4" : "DDR5");
	}

	blob = drm_property_create_blob(dev, len, data);
	if (IS_ERR(blob))
		return PTR_ERR(blob);

	ret = drmm_add_action_or_reset(dev, sm8250_dpu_put_crtc_caps, blob);
	if (ret)
		return ret;

	property = drm_property_create(dev, DRM_MODE_PROP_BLOB |
				       DRM_MODE_PROP_IMMUTABLE, "capabilities", 0);
	if (!property)
		return -ENOMEM;

	drm_object_attach_property(&crtc->base, property, blob->base.id);

	property = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
					     "output_fence", 0, U64_MAX);
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&crtc->base, property, 0);

	for (i = 0; i < ARRAY_SIZE(sde_crtc_blob_props); i++) {
		property = drm_property_create(dev, DRM_MODE_PROP_BLOB,
					       sde_crtc_blob_props[i], 0);
		if (!property)
			return -ENOMEM;
		drm_object_attach_property(&crtc->base, property, 0);
	}

	for (i = 0; i < ARRAY_SIZE(sde_crtc_noop_props); i++) {
		property = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
						     sde_crtc_noop_props[i],
						     0, U64_MAX);
		if (!property)
			return -ENOMEM;
		drm_object_attach_property(&crtc->base, property, 0);
	}
	return 0;
}
