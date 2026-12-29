// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S6E3HC3 1440x3216 120 Hz 10-bit DSC command-mode AMOLED panel
 * driver for OPPO Find X3 (Project 20061, SM8250-AC).
 *
 * Derived from stock 20061 DTBO (oplus20061_samsung_1440_3216_dsc_cmd_dvt_id07)
 * and wired into the shared OPLUS display / OFP bridge (oplus_display_ofp.c).
 */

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

struct samsung_s6e3hc3 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_connector *connector;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vout_gpio;
	struct regulator_bulk_data supplies[4];
	struct mutex lock;
	bool prepared;
	bool hbm_active;
	bool boot_splash_active;
	bool need_display_on;
	bool first_frame_done;
	u16 boot_splash_w;
	u16 boot_splash_h;
	u16 last_bl;
};

#define S6E3HC3_DEFAULT_BRIGHTNESS	400	/* Stock 20061 dtbo 0x190 */

/* Stock 20061 S6E3HC3 HBM DCS post-wait timings (us), live-tunable via sysfs */
static unsigned int hbm_on_delay_us = 9000;
module_param(hbm_on_delay_us, uint, 0644);
static unsigned int hbm_off_delay_us;
module_param(hbm_off_delay_us, uint, 0644);

/* Stock 20061 S6E3HC3 oplus,dsi-fod-brightness 23-point LUT (0..2047 -> 255..36) */
static const struct oplus_display_bl_alpha s6e3hc3_fod_ba_lut[] = {
	{    0, 0xff }, {    2, 0xf2 }, {    4, 0xed }, {    6, 0xec },
	{    8, 0xea }, {   10, 0xe9 }, {   20, 0xe4 }, {   40, 0xdc },
	{   60, 0xd4 }, {   90, 0xca }, {  140, 0xc0 }, {  200, 0xb4 },
	{  300, 0xa4 }, {  450, 0x93 }, {  600, 0x81 }, {  750, 0x77 },
	{  900, 0x69 }, { 1050, 0x60 }, { 1200, 0x54 }, { 1400, 0x49 },
	{ 1600, 0x3c }, { 1800, 0x32 }, { 2047, 0x24 },
};

static int samsung_s6e3hc3_set_hbm_locked(struct samsung_s6e3hc3 *ctx, bool enable)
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
		/* Stock 20061 dvt-common07 (60/120 Hz overlay) qcom,mdss-dsi-hbm-on-command */
		/* ELVSS dim off */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x0c, 0x63);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

		/* HBM on (single 9 ms post-wait after 0x53 0xE0) */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0xe0);
		delay_us = clamp(READ_ONCE(hbm_on_delay_us), 0U, 50000U);
		if (!dsi_ctx.accum_err && delay_us)
			usleep_range(delay_us, delay_us + 50);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x0f, 0x1f);

		/* ELVSS dim off + dly on */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x0c, 0x63);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0x20);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

		/* Loading OFF */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0xb6, 0x1d);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x05);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

		/* AOR 1.6% */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x01, 0xbd);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0xb9, 0x65);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x00, 0xac, 0x00, 0xac, 0x00, 0xac);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		if (!dsi_ctx.accum_err)
			WRITE_ONCE(ctx->hbm_active, true);
	} else {
		u8 bl_cmd[3];

		/* Stock 20061 dvt-common07 exit: AOR 16% restore -> HBM off -> backlight */
		restore_bl = READ_ONCE(ctx->last_bl);
		bl_cmd[0] = MIPI_DCS_SET_DISPLAY_BRIGHTNESS;
		bl_cmd[1] = restore_bl >> 8;
		bl_cmd[2] = restore_bl & 0xff;

		/* AOR 16% restore */
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x01, 0xbd);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x02);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0xb9, 0x65);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x01, 0x5e, 0x01, 0x5e, 0x01, 0x5e);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

		/* HBM off */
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

static struct device_node *s6e3hc3_ofp_get_of_node(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;

	return (ctx && ctx->dsi) ? ctx->dsi->dev.of_node : NULL;
}

static struct drm_connector *s6e3hc3_ofp_get_connector(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;

	return ctx ? READ_ONCE(ctx->connector) : NULL;
}

static bool s6e3hc3_ofp_is_prepared(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;
	bool prepared;

	if (!ctx)
		return false;
	mutex_lock(&ctx->lock);
	prepared = ctx->prepared;
	mutex_unlock(&ctx->lock);
	return prepared;
}

static bool s6e3hc3_ofp_is_hbm_active(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;

	return ctx ? READ_ONCE(ctx->hbm_active) : false;
}

static int s6e3hc3_ofp_set_hbm(void *priv, bool enable)
{
	struct samsung_s6e3hc3 *ctx = priv;
	int ret = -ENODEV;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	if (ctx->prepared)
		ret = samsung_s6e3hc3_set_hbm_locked(ctx, enable);
	mutex_unlock(&ctx->lock);
	return ret;
}

static u32 s6e3hc3_ofp_get_brightness(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;

	return ctx ? READ_ONCE(ctx->last_bl) : 0;
}

static int samsung_s6e3hc3_send_display_on_locked(struct samsung_s6e3hc3 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	u16 br = READ_ONCE(ctx->last_bl);
	u8 bl_cmd[3] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, br >> 8, br & 0xff };

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (br > 0)
		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, bl_cmd, sizeof(bl_cmd));
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	if (!dsi_ctx.accum_err) {
		WRITE_ONCE(ctx->need_display_on, false);
		dev_info_once(&dsi->dev, "handoff: post_on display on, brightness=%u\n", br);
	}
	return dsi_ctx.accum_err;
}

static int s6e3hc3_ofp_post_first_frame(void *priv)
{
	struct samsung_s6e3hc3 *ctx = priv;
	int ret = 0;

	if (!ctx || !READ_ONCE(ctx->need_display_on))
		return 0;

	mutex_lock(&ctx->lock);
	if (ctx->prepared && ctx->need_display_on) {
		ctx->first_frame_done = true;
		ret = samsung_s6e3hc3_send_display_on_locked(ctx);
	}
	mutex_unlock(&ctx->lock);
	return ret;
}

static int s6e3hc3_ofp_set_brightness(void *priv, u32 val)
{
	struct samsung_s6e3hc3 *ctx = priv;
	int ret = 0;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	WRITE_ONCE(ctx->last_bl, (u16)val);
	if (ctx->prepared && !ctx->hbm_active) {
		if (ctx->need_display_on) {
			if (ctx->first_frame_done && val > 0)
				ret = samsung_s6e3hc3_send_display_on_locked(ctx);
		} else {
			ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, (u16)val);
		}
	}
	mutex_unlock(&ctx->lock);
	return ret < 0 ? ret : 0;
}

static void samsung_s6e3hc3_write_te_b9(struct mipi_dsi_multi_context *ctx,
					int vrefresh)
{
	/* TE / B9 frequency-dependent framing (120 Hz: 0x02, 60 Hz: 0x05) */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x22, 0xb9);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0xa1, 0xb1);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x3a, 0xb9);
	if (vrefresh <= 60)
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x05);
	else
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x26, 0xb9);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x24, 0xb9);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x21);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x38, 0xb9);
	if (vrefresh <= 60)
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x05);
	else
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x02);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x2a, 0xb9);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0xa5, 0xa5);
}

static void samsung_s6e3hc3_write_fps_reg(struct mipi_dsi_multi_context *ctx,
					  int vrefresh)
{
	/* Refresh rate transition (120 Hz: 0x60=0x00/0xbd=0x10; 60 Hz: 0x60=0x01/0xbd=0x00) */
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x16, 0xf2);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf2, 0x1b, 0x50);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xbd, 0x21, 0x02);
	if (vrefresh <= 60) {
		mipi_dsi_dcs_write_seq_multi(ctx, 0x60, 0x01);
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x10, 0xbd);
		mipi_dsi_dcs_write_seq_multi(ctx, 0xbd, 0x00);
	} else {
		mipi_dsi_dcs_write_seq_multi(ctx, 0x60, 0x00);
		mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x00, 0x10, 0xbd);
		mipi_dsi_dcs_write_seq_multi(ctx, 0xbd, 0x10);
	}
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0xa5, 0xa5);
}

static int s6e3hc3_ofp_set_refresh_rate(void *priv, int vrefresh)
{
	struct samsung_s6e3hc3 *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx;
	int target_hz = (vrefresh <= 60) ? 60 : 120;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return -ENODEV;
	}

	dsi_ctx = (struct mipi_dsi_multi_context){ .dsi = ctx->dsi };
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	dev_info(&ctx->dsi->dev, "S6E3HC3 seamless %d Hz\n", target_hz);
	samsung_s6e3hc3_write_te_b9(&dsi_ctx, target_hz);
	samsung_s6e3hc3_write_fps_reg(&dsi_ctx, target_hz);
	mutex_unlock(&ctx->lock);
	return dsi_ctx.accum_err;
}

static int s6e3hc3_ofp_get_dsc_slice(void *priv,
				     const struct drm_display_mode *mode,
				     u16 *slice_width, u16 *slice_height)
{
	if (!mode || !slice_width || !slice_height)
		return -EINVAL;
	if (mode->hdisplay == 1080 && mode->vdisplay == 2412) {
		*slice_width = 540;
		*slice_height = 36;
		return 0;
	}
	if (mode->hdisplay == 1440 && mode->vdisplay == 3216) {
		*slice_width = 720;
		*slice_height = 24;
		return 0;
	}
	return -EINVAL;
}

static int s6e3hc3_ofp_set_seed(void *priv, u32 mode)
{
	struct samsung_s6e3hc3 *ctx = priv;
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
	case 102:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0xb6, 0x1d);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x25);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xa5, 0x1f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f,
					     0xe2, 0x00, 0x00, 0x00, 0x92, 0x2c, 0x6a, 0x80);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xad, 0x1f);
		if (mode == 101)
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f,
						     0x00, 0x00, 0x00, 0x00, 0xff, 0x90);
		else
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f,
						     0x7d, 0x64, 0x7e, 0x65, 0xff, 0x90);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xb5, 0x1f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x49, 0x00, 0x10);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xba, 0x1f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x05, 0xff, 0x10, 0x00, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xc1, 0x1f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x00, 0x00, 0x00, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0xc5, 0x1f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x03, 0xff, 0x21, 0x3c);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 100:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x02, 0xb6, 0x1d);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x05);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 0:
	case 1:
	case 2:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x05);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x01, 0x1d);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d,
					     0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00,
					     0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00,
					     0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	default:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	}
	mutex_unlock(&ctx->lock);
	return dsi_ctx.accum_err;
}

static const struct oplus_display_panel_desc s6e3hc3_oplus_desc = {
	.version = "s6e3hc3",
	.manufacture = "samsung",
	.panel_name = "oplus20061_samsung_1440_3216_dsc_cmd_dvt_id07",
	.max_brightness = 2047,
	.bpp = 10,
	.dsc_enabled = 1,
	.fps = 120,
	.fod_lut = s6e3hc3_fod_ba_lut,
	.fod_lut_len = ARRAY_SIZE(s6e3hc3_fod_ba_lut),
	.sync_hbm_with_commit = true,
	.hbm_exit_wait_vblank = true,
	.get_of_node = s6e3hc3_ofp_get_of_node,
	.get_connector = s6e3hc3_ofp_get_connector,
	.is_prepared = s6e3hc3_ofp_is_prepared,
	.is_hbm_active = s6e3hc3_ofp_is_hbm_active,
	.set_hbm = s6e3hc3_ofp_set_hbm,
	.get_brightness = s6e3hc3_ofp_get_brightness,
	.set_brightness = s6e3hc3_ofp_set_brightness,
	.set_refresh_rate = s6e3hc3_ofp_set_refresh_rate,
	.set_seed = s6e3hc3_ofp_set_seed,
	.get_dsc_slice = s6e3hc3_ofp_get_dsc_slice,
	.post_first_frame = s6e3hc3_ofp_post_first_frame,
};

static inline struct samsung_s6e3hc3 *to_samsung_s6e3hc3(struct drm_panel *panel)
{
	return container_of(panel, struct samsung_s6e3hc3, panel);
}

static void samsung_s6e3hc3_reset(struct samsung_s6e3hc3 *ctx)
{
	/* Stock qcom,mdss-dsi-reset-sequence = <1 10 0 5 1 10> (active-low gpiod) */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int samsung_s6e3hc3_fill_dsc(struct drm_dsc_config *dsc, u16 width, u16 height)
{
	int ret;

	dsc->pic_width = width;
	dsc->pic_height = height;
	if (width == 1080 && height == 2412) {
		dsc->slice_width = 540;
		dsc->slice_height = 36;
	} else {
		dsc->slice_width = 720;
		dsc->slice_height = 24;
	}
	dsc->slice_count = width / dsc->slice_width;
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

static int samsung_s6e3hc3_on(struct samsung_s6e3hc3 *s6e3hc3)
{
	struct drm_dsc_picture_parameter_set pps;
	u8 pps_cmd[90];
	struct mipi_dsi_device *dsi = s6e3hc3->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	u16 width = 1080, height = 2412;
	int vrefresh = 120;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (s6e3hc3->connector && s6e3hc3->connector->state &&
	    s6e3hc3->connector->state->crtc &&
	    s6e3hc3->connector->state->crtc->state) {
		const struct drm_display_mode *m =
			&s6e3hc3->connector->state->crtc->state->adjusted_mode;
		int r = drm_mode_vrefresh(m);

		if (m->hdisplay && m->vdisplay) {
			width = m->hdisplay;
			height = m->vdisplay;
		}
		if (r > 0)
			vrefresh = r;
	}

	ret = samsung_s6e3hc3_fill_dsc(&s6e3hc3->dsc, width, height);
	if (ret)
		return ret;

	/*
	 * Dynamically pack 0x9E + 89B PPS from s6e3hc3->dsc so the panel
	 * decoder matches DPU1's DRM_DSC_1_1_PRE_SCR hardware encoder
	 * parameters byte-for-byte, then enable DSC (0x9D=1).
	 */
	drm_dsc_pps_payload_pack(&pps, &s6e3hc3->dsc);
	pps_cmd[0] = 0x9e;
	memcpy(&pps_cmd[1], &pps, sizeof(pps_cmd) - 1);
	dev_info(&dsi->dev,
		 "S6E3HC3 DSC chunk=%u slice=%ux%u bpc=%u bpp=%u first_bpg=%u dec=%u nfl=%u slice_bpg=%u scale_inc=%u\n",
		 s6e3hc3->dsc.slice_chunk_size,
		 s6e3hc3->dsc.slice_width,
		 s6e3hc3->dsc.slice_height,
		 s6e3hc3->dsc.bits_per_component,
		 s6e3hc3->dsc.bits_per_pixel >> 4,
		 s6e3hc3->dsc.first_line_bpg_offset,
		 s6e3hc3->dsc.initial_dec_delay,
		 s6e3hc3->dsc.nfl_bpg_offset,
		 s6e3hc3->dsc.slice_bpg_offset,
		 s6e3hc3->dsc.scale_increment_interval);

	mipi_dsi_dcs_write_buffer_multi(&ctx, pps_cmd, sizeof(pps_cmd));
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9d, 0x01);

	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 5);

	samsung_s6e3hc3_write_te_b9(&ctx, vrefresh);
	mipi_dsi_msleep(&ctx, 120);

	dev_info(&dsi->dev, "S6E3HC3 %d Hz mode\n", vrefresh <= 60 ? 60 : 120);
	samsung_s6e3hc3_write_fps_reg(&ctx, vrefresh);

	/* Common display control, TE ON, CASET/PASET */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_SET_TEAR_ON, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb9, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_set_column_address_multi(&ctx, 0x0000, width - 1);
	mipi_dsi_dcs_set_page_address_multi(&ctx, 0x0000, height - 1);

	/* Loading effect & dimming control */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x02, 0xb6, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x1d, 0x05);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/* Panel HW scaler: 0xC3=0x89 + stock coefficients for FHD+, 0x00 for WQHD+ */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	if (width == 1080 && height == 2412) {
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3, 0x89);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x24, 0xc3);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3,
			0xfd, 0x00, 0xfd, 0x00, 0xfd, 0x00, 0xfd, 0x00,
			0xfd, 0x00, 0xfd, 0x00, 0xfd, 0x00, 0xfd, 0x00, 0xfd);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x3a, 0xc3);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3,
			0xb0, 0x00, 0xb0, 0x00, 0xb0, 0x00, 0xb0, 0x00,
			0xb0, 0x00, 0xb0, 0x00, 0xb0, 0x00, 0xb0, 0x00, 0xb0);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x50, 0xc3);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3,
			0x43, 0x00, 0x43, 0x00, 0x43, 0x00, 0x43, 0x00,
			0x43, 0x00, 0x43, 0x00, 0x43, 0x00, 0x43, 0x00, 0x43);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x61, 0xc3);
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3,
			0xcc, 0xcc, 0xcc, 0xcc, 0xc0,
			0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x00,
			0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x00, 0xfe, 0x00, 0xfe);
	} else {
		mipi_dsi_dcs_write_seq_multi(&ctx, 0xc3, 0x00);
	}
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x0d, 0x63);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x63, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x0c, 0x63);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x63, 0x20);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);

	/* ACL off */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	/* Stock DVT ID07 gamma/LTPO calibration table */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x2b, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf6, 0x60, 0x63, 0x69);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x56, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x1f,
				     0x01, 0x17, 0x01, 0x18, 0x06, 0x88, 0x06, 0x89,
				     0x0a, 0xe2, 0x0a, 0xe3, 0x11, 0xf5, 0x1b, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x6a, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x1f,
				     0x01, 0x17, 0x03, 0x44, 0x04, 0x5a, 0x05, 0x71,
				     0x06, 0x88, 0x07, 0x9e, 0x08, 0xb5, 0x09, 0xcb,
				     0x0a, 0xe2, 0x0b, 0xf9, 0x0d, 0x0f, 0x0e, 0x26,
				     0x0f, 0x3c, 0x10, 0x53);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x52, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x1f, 0x02);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x00, 0x54, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x1f, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	if (s6e3hc3->panel.backlight)
		WRITE_ONCE(s6e3hc3->last_bl, backlight_get_brightness(s6e3hc3->panel.backlight));

	/* Defer 0x29 (DISPLAY_ON) until first real frame flushes (OP16 post_on_backlight). */
	return ctx.accum_err;
}

static int samsung_s6e3hc3_off(struct samsung_s6e3hc3 *s6e3hc3)
{
	struct mipi_dsi_device *dsi = s6e3hc3->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off_multi(&ctx);
	mipi_dsi_msleep(&ctx, 10);
	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 120);

	return ctx.accum_err;
}

static int samsung_s6e3hc3_prepare(struct drm_panel *panel)
{
	struct samsung_s6e3hc3 *ctx = to_samsung_s6e3hc3(panel);
	struct device *dev = &ctx->dsi->dev;
	u16 width = 1080, height = 2412;
	int vrefresh = 120;
	int ret;

	mutex_lock(&ctx->lock);

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret) {
		dev_err(dev, "Failed to enable panel regulators: %d\n", ret);
		mutex_unlock(&ctx->lock);
		return ret;
	}
	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 1);

	if (ctx->connector && ctx->connector->state &&
	    ctx->connector->state->crtc &&
	    ctx->connector->state->crtc->state) {
		const struct drm_display_mode *m =
			&ctx->connector->state->crtc->state->adjusted_mode;
		int r = drm_mode_vrefresh(m);

		if (m->hdisplay && m->vdisplay) {
			width = m->hdisplay;
			height = m->vdisplay;
		}
		if (r > 0)
			vrefresh = r;
	}

	if (ctx->boot_splash_active) {
		u16 hw_h = oplus_display_get_boot_splash_height();

		ctx->boot_splash_active = false;
		if (hw_h == 2412) {
			ctx->boot_splash_w = 1080;
			ctx->boot_splash_h = 2412;
		} else if (hw_h == 3216) {
			ctx->boot_splash_w = 1440;
			ctx->boot_splash_h = 3216;
		}
		if (ctx->boot_splash_w == width && ctx->boot_splash_h == height) {
			struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
			struct drm_dsc_picture_parameter_set pps;
			u8 pps_cmd[90];

			if (!samsung_s6e3hc3_fill_dsc(&ctx->dsc, width, height)) {
				drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
				pps_cmd[0] = 0x9e;
				memcpy(&pps_cmd[1], &pps, sizeof(pps_cmd) - 1);
				ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
				mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, pps_cmd, sizeof(pps_cmd));
				mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d, 0x01);
				mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
				mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_TEAR_ON,
							     MIPI_DSI_DCS_TEAR_MODE_VBLANK);
				mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
				mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0x0000, width - 1);
				mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0x0000, height - 1);
				samsung_s6e3hc3_write_te_b9(&dsi_ctx, vrefresh);
				samsung_s6e3hc3_write_fps_reg(&dsi_ctx, vrefresh);
				if (!dsi_ctx.accum_err) {
					ctx->prepared = true;
					ctx->hbm_active = false;
					WRITE_ONCE(ctx->need_display_on, false);
					ctx->first_frame_done = true;
					dev_info(dev, "handoff: seamless cont_splash adopted (%ux%u@%d, hw_h=%u)\n",
						 width, height, vrefresh, hw_h);
					mutex_unlock(&ctx->lock);
					oplus_display_set_power_status(OPLUS_DISPLAY_POWER_ON);
					return 0;
				}
			}
		} else {
			struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

			dev_info(dev, "handoff: splash mode switch %ux%u -> %ux%u (deferring 0x29)\n",
				 ctx->boot_splash_w, ctx->boot_splash_h, width, height);
			ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx,
						     MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
						     0x00, 0x00);
			mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
			mipi_dsi_msleep(&dsi_ctx, 22);
		}
	}

	dev_info_once(dev, "handoff: starting panel reset\n");
	samsung_s6e3hc3_reset(ctx);

	ret = samsung_s6e3hc3_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize S6E3HC3 panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		mutex_unlock(&ctx->lock);
		return ret;
	}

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

static int samsung_s6e3hc3_unprepare(struct drm_panel *panel)
{
	struct samsung_s6e3hc3 *ctx = to_samsung_s6e3hc3(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	oplus_display_set_power_status(OPLUS_DISPLAY_POWER_OFF);

	mutex_lock(&ctx->lock);
	ctx->prepared = false;
	ctx->hbm_active = false;
	WRITE_ONCE(ctx->need_display_on, false);
	ctx->first_frame_done = false;

	ret = samsung_s6e3hc3_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize S6E3HC3 panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 0);

	ret = regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	mutex_unlock(&ctx->lock);
	if (ret) {
		dev_err(dev, "Failed to disable panel regulators: %d\n", ret);
		return ret;
	}

	return 0;
}

static const struct drm_display_mode samsung_s6e3hc3_modes[] = {
	{
		/* 120 Hz FHD+ (stock timing@sdc_fhd_120): 825.6 Mbps fixed DSI HS */
		.clock = (1080 + 64 + 2 + 48) * (2412 + 2 + 2 + 8) * 120 / 1000,
		.hdisplay = 1080, .hsync_start = 1080 + 64, .hsync_end = 1080 + 64 + 2, .htotal = 1080 + 64 + 2 + 48,
		.vdisplay = 2412, .vsync_start = 2412 + 2, .vsync_end = 2412 + 2 + 2, .vtotal = 2412 + 2 + 2 + 8,
		.width_mm = 70, .height_mm = 156,
		.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	},
	{
		/* 60 Hz FHD+ (stock timing@sdc_fhd_60): 825.6 Mbps fixed DSI HS */
		.clock = (1080 + 64 + 8 + 48) * (2412 + 8 + 4 + 12) * 60 / 1000,
		.hdisplay = 1080, .hsync_start = 1080 + 64, .hsync_end = 1080 + 64 + 8, .htotal = 1080 + 64 + 8 + 48,
		.vdisplay = 2412, .vsync_start = 2412 + 8, .vsync_end = 2412 + 8 + 4, .vtotal = 2412 + 8 + 4 + 12,
		.width_mm = 70, .height_mm = 156,
		.type = DRM_MODE_TYPE_DRIVER,
	},
	{
		/* 120 Hz WQHD+ (stock timing@sdc_wqhd_120): 1372 Mbps fixed DSI HS */
		.clock = (1440 + 100 + 12 + 48) * (3216 + 8 + 8 + 8) * 120 / 1000,
		.hdisplay = 1440, .hsync_start = 1440 + 100, .hsync_end = 1440 + 100 + 12, .htotal = 1440 + 100 + 12 + 48,
		.vdisplay = 3216, .vsync_start = 3216 + 8, .vsync_end = 3216 + 8 + 8, .vtotal = 3216 + 8 + 8 + 8,
		.width_mm = 70, .height_mm = 156,
		.type = DRM_MODE_TYPE_DRIVER,
	},
	{
		/* 60 Hz WQHD+ (stock timing@sdc_wqhd_60): 1372 Mbps fixed DSI HS */
		.clock = (1440 + 88 + 4 + 48) * (3216 + 8 + 8 + 8) * 60 / 1000,
		.hdisplay = 1440, .hsync_start = 1440 + 88, .hsync_end = 1440 + 88 + 4, .htotal = 1440 + 88 + 4 + 48,
		.vdisplay = 3216, .vsync_start = 3216 + 8, .vsync_end = 3216 + 8 + 8, .vtotal = 3216 + 8 + 8 + 8,
		.width_mm = 70, .height_mm = 156,
		.type = DRM_MODE_TYPE_DRIVER,
	},
};

static int samsung_s6e3hc3_get_modes(struct drm_panel *panel,
				     struct drm_connector *connector)
{
	struct samsung_s6e3hc3 *ctx = to_samsung_s6e3hc3(panel);
	int i, count = 0;

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(samsung_s6e3hc3_modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, &samsung_s6e3hc3_modes[i]);
		if (!mode)
			return -ENOMEM;

		snprintf(mode->name, DRM_DISPLAY_MODE_LEN, "%dx%dx%dcmd",
			 mode->hdisplay, mode->vdisplay, drm_mode_vrefresh(mode));
		mode->type = samsung_s6e3hc3_modes[i].type;
		connector->display_info.width_mm = mode->width_mm;
		connector->display_info.height_mm = mode->height_mm;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static const struct drm_panel_funcs samsung_s6e3hc3_panel_funcs = {
	.prepare = samsung_s6e3hc3_prepare,
	.unprepare = samsung_s6e3hc3_unprepare,
	.get_modes = samsung_s6e3hc3_get_modes,
};

static int samsung_s6e3hc3_bl_update_status(struct backlight_device *bl)
{
	struct samsung_s6e3hc3 *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->lock);
	WRITE_ONCE(ctx->last_bl, brightness);
	if (ctx->prepared && !ctx->hbm_active) {
		if (ctx->need_display_on) {
			if (ctx->first_frame_done && brightness > 0)
				ret = samsung_s6e3hc3_send_display_on_locked(ctx);
		} else {
			ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, brightness);
			if (ret >= 0 && brightness)
				dev_info_once(&ctx->dsi->dev, "handoff: backlight update=%u\n",
					      brightness);
			if (ret > 0)
				ret = 0;
		}
	}
	mutex_unlock(&ctx->lock);

	return ret < 0 ? ret : 0;
}

static const struct backlight_ops samsung_s6e3hc3_bl_ops = {
	.update_status = samsung_s6e3hc3_bl_update_status,
};

static struct backlight_device *
samsung_s6e3hc3_create_backlight(struct samsung_s6e3hc3 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	u32 def_bl = S6E3HC3_DEFAULT_BRIGHTNESS;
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
					      &samsung_s6e3hc3_bl_ops, &props);
}

static int samsung_s6e3hc3_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct samsung_s6e3hc3 *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vout";
	ctx->supplies[2].supply = "vdd";
	ctx->supplies[3].supply = "avdd";

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get panel regulators\n");

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		dev_err(dev, "Failed to enable panel regulators: %d\n", ret);

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	{
		const char *splash = saved_command_line ?
			strstr(saved_command_line, "msm_drm.dsi_display0=") : NULL;

		if (splash && splash[21] && splash[21] != ' ' &&
		    strncmp(splash + 21, "none", 4) != 0) {
			ctx->boot_splash_active = true;
			if (strstr(splash, "1440_3216")) {
				ctx->boot_splash_w = 1440;
				ctx->boot_splash_h = 3216;
			} else if (strstr(splash, "1080_2412")) {
				ctx->boot_splash_w = 1080;
				ctx->boot_splash_h = 2412;
			}
		}
	}

	if (ctx->reset_gpio)
		dev_info_once(dev, "handoff: probe kept reset deasserted (splash=%d %ux%u)\n",
			      ctx->boot_splash_active,
			      ctx->boot_splash_w, ctx->boot_splash_h);

	ctx->vout_gpio = devm_gpiod_get_optional(dev, "vout", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vout_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->vout_gpio),
				     "Failed to get vout-gpios\n");

	ctx->dsi = dsi;
	ctx->last_bl = S6E3HC3_DEFAULT_BRIGHTNESS;
	mutex_init(&ctx->lock);
	mipi_dsi_set_drvdata(dsi, ctx);
	oplus_display_register_panel(&s6e3hc3_oplus_desc, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;

	drm_panel_init(&ctx->panel, dev, &samsung_s6e3hc3_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = samsung_s6e3hc3_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight)) {
		oplus_display_unregister_panel(ctx);
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");
	}

	drm_panel_add(&ctx->panel);

	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 36;
	ctx->dsc.slice_width = 540;
	WARN_ON(1080 % ctx->dsc.slice_width);
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;

	ret = samsung_s6e3hc3_fill_dsc(&ctx->dsc, 1080, 2412);
	if (ret) {
		oplus_display_unregister_panel(ctx);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach S6E3HC3 to DSI host: %d\n", ret);
		oplus_display_unregister_panel(ctx);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void samsung_s6e3hc3_remove(struct mipi_dsi_device *dsi)
{
	struct samsung_s6e3hc3 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach S6E3HC3 from DSI host: %d\n", ret);

	oplus_display_unregister_panel(ctx);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id samsung_s6e3hc3_of_match[] = {
	{ .compatible = "samsung,s6e3hc3" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, samsung_s6e3hc3_of_match);

static struct mipi_dsi_driver samsung_s6e3hc3_driver = {
	.probe = samsung_s6e3hc3_probe,
	.remove = samsung_s6e3hc3_remove,
	.driver = {
		.name = "panel-samsung-s6e3hc3",
		.of_match_table = samsung_s6e3hc3_of_match,
	},
};
module_mipi_dsi_driver(samsung_s6e3hc3_driver);

MODULE_DESCRIPTION("DRM driver for Samsung S6E3HC3 1440x3216 10-bit DSC DSI panel");
MODULE_LICENSE("GPL");
