// SPDX-License-Identifier: GPL-2.0-only
// Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree:
//   Copyright (c) 2015-2017, The Linux Foundation. All rights reserved.
//   Copyright (c) 2024 Caleb Connolly <caleb@postmarketos.org>
//
// Samsung AMB655X (1080x2400 120 Hz DSC AMOLED, OnePlus 8T / 9R).

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/sm8250_oplus_ofp.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#define AMB655X_UNCOMPRESSED_DIAG 0

struct samsung_amb655x {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_connector *connector;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[3];
	struct mutex lock;
	bool prepared;
	bool hbm_active;
	bool boot_splash_active;
	bool need_display_on;
	bool first_frame_done;
	u16 last_bl;
};

#define AMB655X_DEFAULT_BRIGHTNESS	360	/* Stock 19805 dtbo 0x168 */

static unsigned int hbm_on_delay_us = 18000;
module_param(hbm_on_delay_us, uint, 0644);
static unsigned int hbm_off_delay_us;
module_param(hbm_off_delay_us, uint, 0644);

static const struct oplus_display_bl_alpha amb655x_fod_ba_lut[] = {
	{    0, 0xff }, {    2, 0xf1 }, {    4, 0xec }, {    6, 0xeb },
	{    8, 0xea }, {   12, 0xe9 }, {   20, 0xe4 }, {   40, 0xdb },
	{   60, 0xd3 }, {   90, 0xcb }, {  140, 0xbf }, {  200, 0xb3 },
	{  300, 0xa8 }, {  454, 0x95 }, {  600, 0x85 }, {  800, 0x73 },
	{ 1000, 0x67 }, { 1200, 0x57 }, { 1600, 0x40 }, { 2047, 0x2b },
};

static int samsung_amb655x_set_hbm_locked(struct samsung_amb655x *ctx, bool enable)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	unsigned int delay_us;
	u16 restore_bl;

	if (!ctx->prepared)
		return -ENODEV;
	if (ctx->hbm_active == enable)
		return 0;

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (enable) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x07);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x44);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0xe0);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x0c, 0xa8);
		delay_us = clamp(READ_ONCE(hbm_on_delay_us), 0U, 50000U);
		if (!dsi_ctx.accum_err && delay_us)
			usleep_range(delay_us, delay_us + 50);
		if (!dsi_ctx.accum_err)
			WRITE_ONCE(ctx->hbm_active, true);
	} else {
		u8 bl_cmd[3];

		restore_bl = READ_ONCE(ctx->last_bl);
		bl_cmd[0] = MIPI_DCS_SET_DISPLAY_BRIGHTNESS;
		bl_cmd[1] = restore_bl >> 8;
		bl_cmd[2] = restore_bl & 0xff;
		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, bl_cmd, sizeof(bl_cmd));
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x4c);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x20);
		delay_us = clamp(READ_ONCE(hbm_off_delay_us), 0U, 50000U);
		if (!dsi_ctx.accum_err && delay_us)
			usleep_range(delay_us, delay_us + 50);
		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, bl_cmd, sizeof(bl_cmd));
		if (!dsi_ctx.accum_err)
			WRITE_ONCE(ctx->hbm_active, false);
	}
	return dsi_ctx.accum_err;
}

static struct device_node *amb655x_ofp_get_of_node(void *priv)
{
	struct samsung_amb655x *ctx = priv;

	return (ctx && ctx->dsi) ? ctx->dsi->dev.of_node : NULL;
}

static struct drm_connector *amb655x_ofp_get_connector(void *priv)
{
	struct samsung_amb655x *ctx = priv;
	return ctx ? READ_ONCE(ctx->connector) : NULL;
}

static bool amb655x_ofp_is_prepared(void *priv)
{
	struct samsung_amb655x *ctx = priv;
	bool prepared;
	if (!ctx)
		return false;
	mutex_lock(&ctx->lock);
	prepared = ctx->prepared;
	mutex_unlock(&ctx->lock);
	return prepared;
}

static bool amb655x_ofp_is_hbm_active(void *priv)
{
	struct samsung_amb655x *ctx = priv;
	return ctx ? READ_ONCE(ctx->hbm_active) : false;
}

static int amb655x_ofp_set_hbm(void *priv, bool enable)
{
	struct samsung_amb655x *ctx = priv;
	int ret = -ENODEV;
	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	if (ctx->prepared)
		ret = samsung_amb655x_set_hbm_locked(ctx, enable);
	mutex_unlock(&ctx->lock);
	return ret;
}

static u32 amb655x_ofp_get_brightness(void *priv)
{
	struct samsung_amb655x *ctx = priv;
	return ctx ? READ_ONCE(ctx->last_bl) : 0;
}

static int samsung_amb655x_send_display_on_locked(struct samsung_amb655x *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	u16 br = READ_ONCE(ctx->last_bl);
	u8 bl_cmd[3] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, br >> 8, br & 0xff };

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (br > 0)
		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, bl_cmd, sizeof(bl_cmd));
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9F, 0x5A, 0x5A);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_ENTER_NORMAL_MODE);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9F, 0xA5, 0xA5);
	if (!dsi_ctx.accum_err) {
		WRITE_ONCE(ctx->need_display_on, false);
		dev_info_once(&dsi->dev, "handoff: post_on display on, brightness=%u\n", br);
	}
	return dsi_ctx.accum_err;
}

static int amb655x_ofp_post_first_frame(void *priv)
{
	struct samsung_amb655x *ctx = priv;
	int ret = 0;

	if (!ctx || !READ_ONCE(ctx->need_display_on))
		return 0;

	mutex_lock(&ctx->lock);
	if (ctx->prepared && ctx->need_display_on) {
		ctx->first_frame_done = true;
		ret = samsung_amb655x_send_display_on_locked(ctx);
	}
	mutex_unlock(&ctx->lock);
	return ret;
}

static int amb655x_ofp_set_brightness(void *priv, u32 val)
{
	struct samsung_amb655x *ctx = priv;
	int ret = 0;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	WRITE_ONCE(ctx->last_bl, (u16)val);
	if (ctx->prepared && !ctx->hbm_active) {
		if (ctx->need_display_on) {
			if (ctx->first_frame_done && val > 0)
				ret = samsung_amb655x_send_display_on_locked(ctx);
		} else {
			ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, (u16)val);
		}
	}
	mutex_unlock(&ctx->lock);
	return ret < 0 ? ret : 0;
}

static int amb655x_ofp_set_refresh_rate(void *priv, int vrefresh)
{
	struct samsung_amb655x *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx;
	u8 cmd_val = (vrefresh <= 60) ? 0x00 : 0x10;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return -ENODEV;
	}

	dsi_ctx = (struct mipi_dsi_multi_context){ .dsi = ctx->dsi };
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	dev_info(&ctx->dsi->dev, "AMB655X seamless %d Hz 0x60=0x%02x\n",
		 vrefresh <= 60 ? 60 : 120, cmd_val);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (vrefresh <= 60)
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x00);
	else
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	if (vrefresh <= 60)
		mipi_dsi_msleep(&dsi_ctx, 12);
	mutex_unlock(&ctx->lock);
	return dsi_ctx.accum_err;
}

static int amb655x_ofp_set_seed(void *priv, u32 mode)
{
	struct samsung_amb655x *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	if (!ctx->prepared || ctx->hbm_active) {
		mutex_unlock(&ctx->lock);
		return 0;
	}
	dsi_ctx = (struct mipi_dsi_multi_context){ .dsi = ctx->dsi };
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	switch (mode) {
	case 101:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x27);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 102:
	case 100:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x07);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 0:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0x90);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1,
					     0xa8, 0x0d, 0x04, 0x35, 0xd2, 0x12, 0x0b,
					     0x00, 0xb3, 0x46, 0xea, 0xd2, 0xc7, 0x0e,
					     0xc3, 0xe5, 0xec, 0x17, 0xff, 0xff, 0xff);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	default:
		break;
	}
	mutex_unlock(&ctx->lock);
	return dsi_ctx.accum_err;
}

static const struct oplus_display_panel_desc amb655x_oplus_desc = {
	.version = "amb655x", .manufacture = "samsung",
	.panel_name = "oplus20828samsung_amb655x_1080_2400_cmd",
	.max_brightness = 2047, .bpp = 8, .dsc_enabled = 1, .fps = 120,
	.fod_lut = amb655x_fod_ba_lut, .fod_lut_len = ARRAY_SIZE(amb655x_fod_ba_lut),
	.get_of_node = amb655x_ofp_get_of_node,
	.get_connector = amb655x_ofp_get_connector,
	.is_prepared = amb655x_ofp_is_prepared,
	.is_hbm_active = amb655x_ofp_is_hbm_active,
	.set_hbm = amb655x_ofp_set_hbm,
	.get_brightness = amb655x_ofp_get_brightness,
	.set_brightness = amb655x_ofp_set_brightness,
	.set_refresh_rate = amb655x_ofp_set_refresh_rate,
	.set_seed = amb655x_ofp_set_seed,
	.post_first_frame = amb655x_ofp_post_first_frame,
};

static inline
struct samsung_amb655x *to_samsung_amb655x(struct drm_panel *panel)
{
	return container_of(panel, struct samsung_amb655x, panel);
}

static void samsung_amb655x_reset(struct samsung_amb655x *amb655x)
{
	gpiod_set_value_cansleep(amb655x->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(amb655x->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(amb655x->reset_gpio, 0);
	usleep_range(10000, 11000);
}

/*
 * Same fill as msm dsi_populate_dsc_params. Must run before the first PPS
 * write: prepare_prev_first sends on() before the host has computed RC.
 */
static int samsung_amb655x_fill_dsc(struct drm_dsc_config *dsc)
{
	int ret;

	dsc->pic_width = 1080;
	dsc->pic_height = 2400;
	dsc->simple_422 = 0;
	dsc->convert_rgb = 1;
	dsc->vbr_enable = 0;

	drm_dsc_set_const_params(dsc);
	drm_dsc_set_rc_buf_thresh(dsc);

	ret = drm_dsc_setup_rc_params(dsc, DRM_DSC_1_1_PRE_SCR);
	if (ret)
		return ret;

	dsc->initial_scale_value = drm_dsc_initial_scale_value(dsc);
	dsc->line_buf_depth = dsc->bits_per_component + 1;

	return drm_dsc_compute_rc_parameters(dsc);
}

static int samsung_amb655x_on(struct samsung_amb655x *amb655x)
{
	struct {
		u8 cmd;
		struct drm_dsc_picture_parameter_set pps;
	} __packed pps_cmd;
	struct mipi_dsi_device *dsi = amb655x->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (AMB655X_UNCOMPRESSED_DIAG) {
		dev_err(&dsi->dev,
			"AMB655X uncompressed diagnostic: skip PPS/DSC\n");
		/* Same 0xF0 unlock as the DSC path; 0x9D without it is ignored. */
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0x9d, 0x00);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
		goto skip_dsc;
	}

	ret = samsung_amb655x_fill_dsc(&amb655x->dsc);
	if (ret)
		return ret;

	/* Downstream: DCS long write 0x9E + 128-byte PPS, then 0x9D = 1. */
	pps_cmd.cmd = 0x9e;
	drm_dsc_pps_payload_pack(&pps_cmd.pps, &amb655x->dsc);
	{
		const u8 *pps = (const u8 *)&pps_cmd.pps;
		int i;

		dev_info(&dsi->dev,
			 "DSC chunk=%u slice=%ux%u count=%u bpp=%u dec=%u slice_bpg=%u scale_inc=%u\n",
			 amb655x->dsc.slice_chunk_size,
			 amb655x->dsc.slice_width,
			 amb655x->dsc.slice_height,
			 amb655x->dsc.slice_count,
			 amb655x->dsc.bits_per_pixel,
			 amb655x->dsc.initial_dec_delay,
			 amb655x->dsc.slice_bpg_offset,
			 amb655x->dsc.scale_increment_interval);
		for (i = 0; i < 128; i += 16)
			dev_info(&dsi->dev, "DSC PPS %02x: %16ph\n", i, pps + i);
	}

	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_buffer_multi(&ctx, &pps_cmd, sizeof(pps_cmd));
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9d, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

skip_dsc:
	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 11);

	/* VLIN CURRENT LIMIT */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x04);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xd5, 0x24, 0x9e, 0x9e, 0x00, 0x20);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/* OSC Select */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x16);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xd1, 0x22);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xd6, 0x11);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/* TE ON */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_SET_TEAR_ON, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/* TSP Setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xdf, 0x83, 0x00, 0x10);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xe6, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_set_column_address_multi(&ctx, 0x0000, 1080 - 1);
	mipi_dsi_dcs_set_page_address_multi(&ctx, 0x0000, 2400 - 1);

	/* FD Setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xd5, 0x8d);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xd5, 0x05);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/*
	 * FFC Function. Restored for #51: analog is CCF 1.1 G again and
	 * DPU mixer/CTL now match ABL. Skip was only valid for 825 M HS.
	 */
	dev_info(&dsi->dev, "AMB655X 1100 Mbps FFC\n");
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xe4, 0xa6, 0x75, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xe9,
				      0x11, 0x75, 0xa6, 0x75,
				      0xa3, 0x4b, 0x17, 0xac,
				      0x4b, 0x17, 0xac, 0x00,
				      0x19, 0x19);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_msleep(&ctx, 61);

	/* Dimming Setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x06);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb7, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x05);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb7, 0x13);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb7, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);

	/* Refresh rate transition: 120 Hz (0x60=0x10, default) vs 60 Hz (0x60=0x00). */
	{
		int vrefresh = 120;

		if (amb655x->connector && amb655x->connector->state &&
		    amb655x->connector->state->crtc &&
		    amb655x->connector->state->crtc->state) {
			int r = drm_mode_vrefresh(
				&amb655x->connector->state->crtc->state->adjusted_mode);
			if (r > 0)
				vrefresh = r;
		}
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
		if (vrefresh <= 60) {
			dev_info(&dsi->dev, "AMB655X 60 Hz 0x60=0x00\n");
			mipi_dsi_dcs_write_seq_multi(&ctx, 0x60, 0x00);
		} else {
			dev_info(&dsi->dev, "AMB655X 120 Hz 0x60=0x10\n");
			mipi_dsi_dcs_write_seq_multi(&ctx, 0x60, 0x10);
		}
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
		if (vrefresh <= 60)
			mipi_dsi_msleep(&ctx, 12);
	}

	/* ACL Mode */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	if (amb655x->panel.backlight)
		WRITE_ONCE(amb655x->last_bl, backlight_get_brightness(amb655x->panel.backlight));
	mipi_dsi_msleep(&ctx, 110);

	/* Defer 0x29 (DISPLAY_ON) until first real frame flushes (OP16 post_on_backlight). */
	return ctx.accum_err;
}

static int samsung_amb655x_off(struct samsung_amb655x *amb655x)
{
	struct mipi_dsi_device *dsi = amb655x->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);

	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_msleep(&ctx, 20);

	mipi_dsi_dcs_set_display_off_multi(&ctx);
	mipi_dsi_msleep(&ctx, 20);

	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);

	mipi_dsi_msleep(&ctx, 150);

	return ctx.accum_err;
}

static int samsung_amb655x_prepare(struct drm_panel *panel)
{
	struct samsung_amb655x *ctx = to_samsung_amb655x(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	mutex_lock(&ctx->lock);

	/*
	 * Always take a ref. Probe also enables boot-on rails; skipping here
	 * left vddio/avdd at refcount 0 after the first unprepare (fb blank),
	 * and TE/wait_for_idle then timed out.
	 */
	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		mutex_unlock(&ctx->lock);
		return ret;
	}

	if (ctx->boot_splash_active) {
		struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
		int vrefresh = 120;

		ctx->boot_splash_active = false;
		if (ctx->connector && ctx->connector->state &&
		    ctx->connector->state->crtc &&
		    ctx->connector->state->crtc->state) {
			int r = drm_mode_vrefresh(
				&ctx->connector->state->crtc->state->adjusted_mode);
			if (r > 0)
				vrefresh = r;
		}
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_TEAR_ON,
					     MIPI_DSI_DCS_TEAR_MODE_VBLANK);
		if (vrefresh <= 60)
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x00);
		else
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x10);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		if (!dsi_ctx.accum_err) {
			ctx->prepared = true;
			ctx->hbm_active = false;
			WRITE_ONCE(ctx->need_display_on, false);
			ctx->first_frame_done = true;
			dev_info(dev, "handoff: seamless cont_splash adopted (1080x2400@%d)\n",
				 vrefresh);
			mutex_unlock(&ctx->lock);
			oplus_display_set_power_status(OPLUS_DISPLAY_POWER_ON);
			return 0;
		}
	}

	samsung_amb655x_reset(ctx);

	ret = samsung_amb655x_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		mutex_unlock(&ctx->lock);
		return ret;
	}

	msleep(28);
	ctx->prepared = true;
	ctx->hbm_active = false;
	ctx->first_frame_done = false;
	WRITE_ONCE(ctx->need_display_on, true);

	if (panel->backlight)
		WRITE_ONCE(ctx->last_bl, backlight_get_brightness(panel->backlight));

	mutex_unlock(&ctx->lock);
	oplus_display_set_power_status(OPLUS_DISPLAY_POWER_ON);
	return 0;
}

static int samsung_amb655x_unprepare(struct drm_panel *panel)
{
	struct samsung_amb655x *amb655x = to_samsung_amb655x(panel);
	struct device *dev = &amb655x->dsi->dev;
	int ret;

	oplus_display_set_power_status(OPLUS_DISPLAY_POWER_OFF);

	mutex_lock(&amb655x->lock);
	amb655x->prepared = false;
	amb655x->hbm_active = false;
	WRITE_ONCE(amb655x->need_display_on, false);
	amb655x->first_frame_done = false;

	ret = samsung_amb655x_off(amb655x);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(amb655x->reset_gpio, 1);

	ret = regulator_bulk_disable(ARRAY_SIZE(amb655x->supplies),
				     amb655x->supplies);
	mutex_unlock(&amb655x->lock);
	if (ret) {
		dev_err(dev, "Failed to disable regulators: %d\n", ret);
		return ret;
	}

	return 0;
}

static const struct drm_display_mode samsung_amb655x_modes[] = {
	{
		/* 120 Hz (stock timing@1, default): 1100 Mbps fixed DSI HS */
		.clock = (1080 + 136 + 24 + 24) * (2400 + 4 + 4 + 8) * 120 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 136,
		.hsync_end = 1080 + 136 + 24,
		.htotal = 1080 + 136 + 24 + 24,
		.vdisplay = 2400,
		.vsync_start = 2400 + 4,
		.vsync_end = 2400 + 4 + 4,
		.vtotal = 2400 + 4 + 4 + 8,
		.width_mm = 70,
		.height_mm = 151,
		.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	},
	{
		/* 60 Hz (stock timing@0: vfp=1208 vpw=4 vbp=8): 1100 Mbps fixed DSI HS */
		.clock = (1080 + 136 + 24 + 24) * (2400 + 1208 + 4 + 8) * 60 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 136,
		.hsync_end = 1080 + 136 + 24,
		.htotal = 1080 + 136 + 24 + 24,
		.vdisplay = 2400,
		.vsync_start = 2400 + 1208,
		.vsync_end = 2400 + 1208 + 4,
		.vtotal = 2400 + 1208 + 4 + 8,
		.width_mm = 70,
		.height_mm = 151,
		.type = DRM_MODE_TYPE_DRIVER,
	},
};

static int samsung_amb655x_get_modes(struct drm_panel *panel,
				     struct drm_connector *connector)
{
	struct samsung_amb655x *ctx = to_samsung_amb655x(panel);
	int i, count = 0;

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(samsung_amb655x_modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev,
					  &samsung_amb655x_modes[i]);
		if (!mode)
			return -ENOMEM;

		snprintf(mode->name, DRM_DISPLAY_MODE_LEN, "%dx%dx%dcmd",
			 mode->hdisplay, mode->vdisplay, drm_mode_vrefresh(mode));
		mode->type = samsung_amb655x_modes[i].type;
		connector->display_info.width_mm = mode->width_mm;
		connector->display_info.height_mm = mode->height_mm;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static const struct drm_panel_funcs samsung_amb655x_panel_funcs = {
	.prepare = samsung_amb655x_prepare,
	.unprepare = samsung_amb655x_unprepare,
	.get_modes = samsung_amb655x_get_modes,
};

static int samsung_amb655x_bl_update_status(struct backlight_device *bl)
{
	struct samsung_amb655x *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->lock);
	WRITE_ONCE(ctx->last_bl, brightness);
	if (ctx->prepared && !ctx->hbm_active) {
		if (ctx->need_display_on) {
			if (ctx->first_frame_done && brightness > 0)
				ret = samsung_amb655x_send_display_on_locked(ctx);
		} else {
			ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
									brightness);
			if (ret > 0)
				ret = 0;
		}
	}
	mutex_unlock(&ctx->lock);

	return ret < 0 ? ret : 0;
}

static const struct backlight_ops samsung_amb655x_bl_ops = {
	.update_status = samsung_amb655x_bl_update_status,
};

static struct backlight_device *
samsung_amb655x_create_backlight(struct samsung_amb655x *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	u32 def_bl = AMB655X_DEFAULT_BRIGHTNESS;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 2047,
	};

	of_property_read_u32(dev->of_node, "oplus,default-brightness", &def_bl);
	if (def_bl > props.max_brightness)
		def_bl = props.max_brightness;
	props.brightness = def_bl;
	ctx->last_bl = def_bl;

	return devm_backlight_device_register(dev, "panel0-backlight", dev, ctx,
					      &samsung_amb655x_bl_ops, &props);
}

static int samsung_amb655x_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct samsung_amb655x *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vdd";
	ctx->supplies[2].supply = "avdd";

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to get panel regulators\n");

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		dev_err(dev, "Failed to enable regulators: %d\n", ret);

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	{
		const char *splash = saved_command_line ?
			strstr(saved_command_line, "msm_drm.dsi_display0=") : NULL;

		if (splash && splash[21] && splash[21] != ' ' &&
		    strncmp(splash + 21, "none", 4) != 0)
			ctx->boot_splash_active = true;
	}

	if (ctx->reset_gpio)
		dev_info_once(dev, "handoff: probe kept reset deasserted (splash=%d)\n",
			      ctx->boot_splash_active);

	ctx->dsi = dsi;
	ctx->last_bl = AMB655X_DEFAULT_BRIGHTNESS;
	mutex_init(&ctx->lock);
	mipi_dsi_set_drvdata(dsi, ctx);
	oplus_display_register_panel(&amb655x_oplus_desc, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;

	drm_panel_init(&ctx->panel, dev, &samsung_amb655x_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = samsung_amb655x_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	if (AMB655X_UNCOMPRESSED_DIAG)
		dsi->dsc = NULL;
	else
		dsi->dsc = &ctx->dsc;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;

	/* TODO: Pass slice_per_pkt = 2 */
	ctx->dsc.slice_height = 30;
	/* Vendor 2 x 540. #22 1 x 1080 changed snow texture (PPS is
	 * live) but the panel decoder is 2-slice. #23 restores this
	 * with 2:2:1 and full pic_width per engine (CAF).
	 */
	ctx->dsc.slice_width = 540;
	/*
	 * TODO: hdisplay should be read from the selected mode once
	 * it is passed back to drm_panel (in prepare?)
	 */
	WARN_ON(1080 % ctx->dsc.slice_width);
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	ctx->dsc.block_pred_enable = true;

	ret = samsung_amb655x_fill_dsc(&ctx->dsc);
	if (ret)
		return ret;

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void samsung_amb655x_remove(struct mipi_dsi_device *dsi)
{
	struct samsung_amb655x *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	oplus_display_unregister_panel(ctx);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id samsung_amb655x_of_match[] = {
	{ .compatible = "samsung,amb655x" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, samsung_amb655x_of_match);

static struct mipi_dsi_driver samsung_amb655x_driver = {
	.probe = samsung_amb655x_probe,
	.remove = samsung_amb655x_remove,
	.driver = {
		.name = "panel-samsung-amb655x",
		.of_match_table = samsung_amb655x_of_match,
	},
};
module_mipi_dsi_driver(samsung_amb655x_driver);

MODULE_AUTHOR("Caleb Connolly <caleb@postmarketos.org>");
MODULE_DESCRIPTION("DRM driver for Samsung AMB655X DSC DSI panel");
MODULE_LICENSE("GPL");
