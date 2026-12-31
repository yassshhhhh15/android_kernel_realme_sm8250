/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ColorOS SDM / libsdedrm DSI connector capabilities for SM8250 devices.
 */

#include <drm/display/drm_dsc.h>
#include <drm/drm_edid.h>

static void sm8250_dsi_put_connector_caps(struct drm_device *dev, void *data)
{
	drm_property_blob_put(data);
}

static int sm8250_dsi_add_blob(struct drm_connector *connector,
			       const char *name, const char *data, size_t len)
{
	struct drm_device *dev = connector->dev;
	struct drm_property_blob *blob;
	struct drm_property *property;
	int ret;

	blob = drm_property_create_blob(dev, len, data);
	if (IS_ERR(blob))
		return PTR_ERR(blob);
	ret = drmm_add_action_or_reset(dev, sm8250_dsi_put_connector_caps, blob);
	if (ret)
		return ret;
	property = drm_property_create(dev, DRM_MODE_PROP_BLOB |
				       DRM_MODE_PROP_IMMUTABLE, name, 0);
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&connector->base, property, blob->base.id);
	return 0;
}

static int sm8250_dsi_add_connector_caps(struct msm_dsi *dsi,
					 struct drm_connector *connector)
{
	static const struct drm_prop_enum_list lp_modes[] = {
		{ 0, "ON" }, { 1, "LP1" }, { 2, "LP2" }, { 5, "OFF" },
	};
	struct drm_device *dev = connector->dev;
	struct device_node *dsi_np = dsi->pdev ? dsi->pdev->dev.of_node : NULL;
	struct device_node *panel_np = NULL;
	struct drm_dsc_config *dsc;
	struct drm_display_mode mode = { };
	struct drm_property *property;
	const char *panel_name = "samsung amb655x fhd cmd mode dsc dsi panel";
	u64 bit_clk_rate = 1100000000ULL;
	u32 transfer_time_us = 12000;
	u32 refresh_rates[4] = { };
	u32 sdm_modes[40] = { };
	int nr_rates = 0, nr_mode_vals = 0;
	char caps[1024];
	int i, len, ret;

	if (!of_machine_is_compatible("qcom,sm8250") ||
	    dsi->id != DSI_0 || connector->connector_type != DRM_MODE_CONNECTOR_DSI)
		return 0;

	if (dsi_np) {
		panel_np = of_get_child_by_name(dsi_np, "panel");
		if (panel_np) {
			of_property_read_string(panel_np, "oplus,sdm-panel-name", &panel_name);
			of_property_read_u64(panel_np, "oplus,sdm-bit-clk-rate", &bit_clk_rate);
			of_property_read_u32(panel_np, "oplus,sdm-transfer-time-us", &transfer_time_us);
			nr_rates = of_property_read_variable_u32_array(
				panel_np, "oplus,sdm-refresh-rates",
				refresh_rates, 1, ARRAY_SIZE(refresh_rates));
			if (nr_rates < 0)
				nr_rates = 0;
			nr_mode_vals = of_property_read_variable_u32_array(
				panel_np, "oplus,sdm-modes",
				sdm_modes, 5, ARRAY_SIZE(sdm_modes));
			if (nr_mode_vals < 5 || (nr_mode_vals % 5) != 0)
				nr_mode_vals = 0;
			of_node_put(panel_np);
		}
	}

	len = scnprintf(caps, sizeof(caps),
			"display type=primary\ndisplay config=single display\n"
			"panel name=%s\npanel mode=%s\n"
			"qsync support=false\ndfps support=false\n",
			panel_name, msm_dsi_is_cmd_mode(dsi) ? "command" : "video");
	ret = sm8250_dsi_add_blob(connector, "capabilities", caps, len);
	if (ret)
		return ret;

	dsc = msm_dsi_get_dsc_config(dsi);
	if (msm_dsi_is_cmd_mode(dsi) && dsc && dsc->pic_width && dsc->pic_height) {
		const char *topo = dsc->slice_count >= 2 ?
				   "sde_dualpipe_dscmerge" : "sde_singlepipe_dsc";

		len = 0;
		if (nr_mode_vals >= 5) {
			int nr_modes = nr_mode_vals / 5;
			u32 switch_mask = (1U << nr_modes) - 1;

			for (i = 0; i < nr_mode_vals; i += 5) {
				len += scnprintf(caps + len, sizeof(caps) - len,
						 "mode_name=%ux%ux%ucmd\n"
						 "bit_clk_rate=%llu\n"
						 "topology=%s\n"
						 "mdp_transfer_time_us=%u\n"
						 "allowed_mode_switch=%u\n",
						 sdm_modes[i], sdm_modes[i + 1],
						 sdm_modes[i + 2],
						 (u64)sdm_modes[i + 3] * 1000ULL,
						 topo, sdm_modes[i + 4], switch_mask);
			}
		} else if (nr_rates > 0) {
			u32 switch_mask = (1U << nr_rates) - 1;

			for (i = 0; i < nr_rates; i++) {
				len += scnprintf(caps + len, sizeof(caps) - len,
						 "mode_name=%ux%ux%ucmd\n"
						 "bit_clk_rate=%llu\n"
						 "topology=%s\n"
						 "mdp_transfer_time_us=%u\n"
						 "allowed_mode_switch=%u\n",
						 dsc->pic_width, dsc->pic_height,
						 refresh_rates[i], bit_clk_rate,
						 topo, transfer_time_us, switch_mask);
			}
		} else {
			mode.hdisplay = dsc->pic_width;
			mode.vdisplay = dsc->pic_height;
			drm_mode_set_name(&mode);
			len = scnprintf(caps, sizeof(caps),
					"mode_name=%s\nbit_clk_rate=%llu\n"
					"topology=%s\nmdp_transfer_time_us=%u\n"
					"allowed_mode_switch=1\n",
					mode.name, bit_clk_rate,
					topo, transfer_time_us);
		}
		ret = sm8250_dsi_add_blob(connector, "mode_properties", caps, len);
		if (ret)
			return ret;
	}

	{
		static const u32 default_hdr_props[11] = {
			1, 0x3d13, 0x4042, 0x84d0, 0x3e80, 0x33c2, 0x86c4, 0x1d4c, 0xbb8,
			0x5265c0, 0x7d0,
		};
		ret = sm8250_dsi_add_blob(connector, "hdr_properties",
					  (const char *)default_hdr_props,
					  sizeof(default_hdr_props));
		if (ret)
			return ret;
	}

	if (strstr(panel_name, "ams662zs01")) {
		static const u8 ams662zs01_edid[128] = {
			0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
			0x44, 0x6d, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
			0x1b, 0x10, 0x01, 0x03, 0x80, 0x07, 0x0f, 0x78,
			0x0a, 0x0d, 0xc9, 0xa0, 0x57, 0x47, 0x98, 0x27,
			0x12, 0x48, 0x4c, 0x00, 0x00, 0x00, 0x01, 0x01,
			0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
			0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x15, 0x34,
			0x38, 0x64, 0x40, 0x60, 0x20, 0x90, 0x32, 0x0a,
			0x52, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x09, 0x36, 0x38, 0x64, 0x40, 0x60, 0x20, 0x90,
			0x32, 0x0a, 0x52, 0x04, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x15, 0x34, 0x38, 0x4e, 0x42, 0x60,
			0x20, 0x90, 0x1c, 0x0a, 0x52, 0x84, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe,
			0x00, 0x73, 0x61, 0x6d, 0x73, 0x75, 0x6e, 0x67,
			0x20, 0x61, 0x6d, 0x73, 0x36, 0x36, 0x00, 0x19,
		};
		const struct drm_edid *drm_edid;

		drm_edid = drm_edid_alloc(ams662zs01_edid, sizeof(ams662zs01_edid));
		if (drm_edid) {
			drm_edid_connector_update(connector, drm_edid);
			drm_edid_free(drm_edid);
		}
	}

	property = drm_property_create(dev, DRM_MODE_PROP_BLOB,
				       "SDE_PP_DITHER_V1", 0);
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&connector->base, property, 0);

	/* The composer tells the always-on display with LP1 and LP2 */
	property = drm_property_create_enum(dev, 0, "LP", lp_modes, ARRAY_SIZE(lp_modes));
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&connector->base, property, 0);

	property = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
					     "RETIRE_FENCE", 0, U64_MAX);
	if (!property)
		return -ENOMEM;
	drm_object_attach_property(&connector->base, property, 0);
	return 0;
}
