/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ColorOS SDM / libsdedrm plane capabilities and input_fence property for SM8250.
 */

static void sm8250_dpu_put_plane_caps(struct drm_device *dev, void *data)
{
	drm_property_blob_put(data);
}

static int sm8250_dpu_add_plane_caps(struct drm_plane *plane,
				     const struct dpu_sspp_cfg *pipe)
{
	struct drm_device *dev = plane->dev;
	const struct dpu_mdss_cfg *catalog = _dpu_plane_get_kms(plane)->catalog;
	struct drm_property_blob *blob;
	struct drm_property *property;
	unsigned int i, j, upscale = 1, downscale = 1;
	bool first = true;
	u64 max_pipe_bw_kbps;
	size_t len, size;
	int pipe_index = -1;
	int ret;
	char *caps;

	if (!of_machine_is_compatible("qcom,sm8250"))
		return 0;

	if (!pipe || pipe->sblk->scaler_blk.len) {
		upscale = MAX_UPSCALE_RATIO;
		downscale = MAX_DOWNSCALE_RATIO;
	}
	if (pipe && pipe->type == SSPP_TYPE_VIG)
		pipe_index = pipe->id - SSPP_VIG0;
	else if (pipe && pipe->type == SSPP_TYPE_DMA)
		pipe_index = pipe->id - SSPP_DMA0;

	size = 384 + plane->format_count * plane->modifier_count * 24;
	caps = kmalloc(size, GFP_KERNEL);
	if (!caps)
		return -ENOMEM;

	len = scnprintf(caps, size,
			"max_linewidth=%u\nmax_upscale=%u\nmax_downscale=%u\n"
			"max_horizontal_deci=0\nmax_vertical_deci=0\npipe_idx=%d\n",
			catalog->caps->max_linewidth, upscale, downscale, pipe_index);
	max_pipe_bw_kbps = (pipe && pipe->sblk->max_per_pipe_bw) ?
			   pipe->sblk->max_per_pipe_bw : 4500000ULL;
	len += scnprintf(caps + len, size - len,
			 "max_per_pipe_bw=%llu\nmax_per_pipe_bw_high=%llu\n",
			 max_pipe_bw_kbps * 1000ULL, max_pipe_bw_kbps * 1000ULL);

	len += scnprintf(caps + len, size - len, "pixel_formats=");
	for (i = 0; i < plane->format_count; i++) {
		u32 format = plane->format_types[i];

		if (format == DRM_FORMAT_P010)
			continue;

		for (j = 0; j < plane->modifier_count; j++) {
			u64 modifier = plane->modifiers[j];

			if (!dpu_plane_format_mod_supported(plane, format, modifier))
				continue;

			len += scnprintf(caps + len, size - len, "%s%c%c%c%c",
					 first ? "" : " ", format & 0xff,
					 (format >> 8) & 0xff, (format >> 16) & 0xff,
					 (format >> 24) & 0xff);
			if (modifier)
				len += scnprintf(caps + len, size - len, "/%llX/%llX",
						 modifier >> 56,
						 modifier & GENMASK_ULL(55, 0));
			first = false;
		}
	}
	len += scnprintf(caps + len, size - len, "\n");

	blob = drm_property_create_blob(dev, len, caps);
	kfree(caps);
	if (IS_ERR(blob))
		return PTR_ERR(blob);

	ret = drmm_add_action_or_reset(dev, sm8250_dpu_put_plane_caps, blob);
	if (ret)
		return ret;

	property = drm_property_create(dev, DRM_MODE_PROP_BLOB |
				       DRM_MODE_PROP_IMMUTABLE, "capabilities", 0);
	if (!property)
		return -ENOMEM;

	drm_object_attach_property(&plane->base, property, blob->base.id);

	property = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
					     "input_fence", 0, INT_MAX);
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&plane->base, property, 0);
	return 0;
}
