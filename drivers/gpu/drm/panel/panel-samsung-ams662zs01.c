// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMS662ZS01 1080x2400 60/120 Hz 8-bit DSC command-mode AMOLED panel
 * driver for the Realme GT Neo 3T (RMX3371, project 21623, SM8250-AC).
 *
 * The command sequences, PPS, timings and the under-display-fingerprint
 * brightness table come from the stock 21623 DTBO ("samsung ams662zs01 dsc
 * cmd 21623"). The driver structure follows panel-samsung-s6e3hc3.c and uses
 * the same OPLUS display / OFP bridge (oplus_display_ofp.c).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input/ft3658u.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/init.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>
#include <linux/sm8250_oplus_ofp.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_panel.h>

/* The levels above need the high brightness mode, like the fingerprint sensor */
#define AMS662ZS01_NORMAL_MAX	2047
#define AMS662ZS01_MAX		4095

struct samsung_ams662zs01 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_connector *connector;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vout_gpio;
	struct regulator_bulk_data supplies[3];
	struct mutex lock;
	bool prepared;
	bool hbm_active;	/* full brightness for the fingerprint sensor */
	bool hbm_between;	/* at the highest normal level, set_hbm() follows */
	ktime_t hbm_between_time;
	bool global_hbm;	/* last_bl is above the normal levels */
	bool aod;		/* low power mode of the always-on display */
	struct notifier_block ofp_nb;
	struct delayed_work esd_work;
	struct delayed_work on_work;
	bool display_on;	/* sent after the first frame */
	bool esd_valid;		/* the registers were right at least once */
	bool esd_off;
	int esd_fails;
	int esd_resets;
	int seed_written;	/* color mode the panel has now, -1 if unknown */
	bool splash_on;		/* still shows the picture of the bootloader */
	bool keep_level;	/* do not send the level of the bootloader again */
	u32 seed_mode;
	u32 osc_khz;
	u16 last_bl;
	int vrefresh;
};

/*
 * Stock wait after the brightness write in the HBM on/off sequences (us) at
 * 120 Hz. Stock waits twice as long at 60 Hz.
 */
static unsigned int hbm_delay_us = 10000;
module_param(hbm_delay_us, uint, 0644);

/* Stock 21623 oplus,dsi-fod-brightness: panel level -> dim layer alpha */
static const struct oplus_display_bl_alpha ams662zs01_fod_ba_lut[] = {
	{    0, 0xff }, {    4, 0xee }, {  256, 0xe5 }, {  266, 0xe4 },
	{  340, 0xdc }, {  430, 0xd2 }, {  506, 0xca }, {  580, 0xc2 },
	{  710, 0xb8 }, {  750, 0xb0 }, {  790, 0xab }, {  852, 0xa5 },
	{  894, 0xa0 }, {  982, 0x98 }, { 1052, 0x92 }, { 1120, 0x8b },
	{ 1178, 0x85 }, { 1224, 0x80 }, { 1292, 0x79 }, { 1344, 0x74 },
	{ 1392, 0x6f }, { 1430, 0x6a }, { 1500, 0x63 }, { 1554, 0x5e },
	{ 1590, 0x59 }, { 1648, 0x53 }, { 1674, 0x50 }, { 1732, 0x4a },
	{ 1778, 0x45 }, { 1828, 0x40 }, { 1856, 0x3d }, { 1880, 0x3a },
	{ 1894, 0x38 }, { 1956, 0x32 }, { 2006, 0x2c }, { 2047, 0x28 },
};

/* Stock 21623 PPS: DCS 0x9e plus 128 bytes, zero after the RC range table */
static const u8 ams662zs01_pps_cmd[1 + 128] = {
	0x9e, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09,
	0x60, 0x04, 0x38, 0x00, 0x1e, 0x02, 0x1c, 0x02,
	0x1c, 0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x02,
	0xe3, 0x00, 0x07, 0x00, 0x0c, 0x03, 0x50, 0x03,
	0x64, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20,
	0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a,
	0x38, 0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79,
	0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09,
	0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19,
	0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a,
	0xf6, 0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b,
	0xf4,
};

static unsigned int ams662zs01_hbm_delay_us(struct samsung_ams662zs01 *ctx)
{
	unsigned int delay_us = clamp(READ_ONCE(hbm_delay_us), 0U, 50000U);

	return ctx->vrefresh <= 60 ? delay_us * 2 : delay_us;
}

/* Stock qcom,mdss-dsi-timing-switch-command of the 60 and 120 Hz timings */
static void ams662zs01_write_rate(struct mipi_dsi_multi_context *dsi_ctx, int vrefresh)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (vrefresh <= 60)
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x60, 0x00, 0x00);
	else
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x60, 0x08, 0x00);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0xa5, 0xa5);
	if (vrefresh <= 60)
		mipi_dsi_msleep(dsi_ctx, 17);
}

/*
 * Stock qcom,mdss-dsi-hbm-{enter,exit}-switch-command, then the level. With
 * @between, ams662zs01_ofp_begin_hbm() has sent the part before the wait.
 */
static void ams662zs01_write_hbm(struct samsung_ams662zs01 *ctx,
				 struct mipi_dsi_multi_context *dsi_ctx,
				 bool enable, bool between, u16 level)
{
	unsigned int delay_us = ams662zs01_hbm_delay_us(ctx);

	if (between) {
		s64 us = ktime_us_delta(ktime_get(), ctx->hbm_between_time);

		delay_us = us < delay_us ? delay_us - us : 0;
	}

	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (!between) {
		if (!enable)
			mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0x20);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x51, 0x07, 0xff);
	}
	if (!dsi_ctx->accum_err && delay_us)
		usleep_range(delay_us, delay_us + 50);
	if (enable) {
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x91, 0x02, 0x00);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x02, 0x90);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x90, 0x1c);
		oplus_display_wait_level();
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0xe0);
		mipi_dsi_dcs_write_var_seq_multi(dsi_ctx, 0x51, level >> 8, level & 0xff);
	} else {
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x91, 0x02, 0x01);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xb0, 0x02, 0x90);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x90, 0x18);
	}
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0xa5, 0xa5);
	/* The dim layer is visible until now, so the level comes last */
	if (!enable) {
		oplus_display_wait_level();
		mipi_dsi_dcs_write_var_seq_multi(dsi_ctx, 0x51, level >> 8, level & 0xff);
	}
}

/* Stock qcom,mdss-dsi-aod-high-mode-command (50 nit) and nolp-command */
static void ams662zs01_write_aod(struct mipi_dsi_multi_context *dsi_ctx, bool enable)
{
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (enable) {
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x91, 0x01);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0x24);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xbb, 0x1d);
	} else {
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x91, 0x02);
		mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0x53, 0x20);
	}
	mipi_dsi_dcs_write_seq_multi(dsi_ctx, 0xf0, 0xa5, 0xa5);
}

static bool aod_low_power = true;
module_param(aod_low_power, bool, 0644);
MODULE_PARM_DESC(aod_low_power, "Use the low power mode of the panel in the always-on display");

/* The composer has set LP1 or LP2, OFF is also not zero */
static bool ams662zs01_wants_aod(struct samsung_ams662zs01 *ctx)
{
	struct drm_connector *connector = READ_ONCE(ctx->connector);
	u32 lp = connector && connector->state ? connector->state->sde_lp : 0;

	return READ_ONCE(aod_low_power) && (lp == 1 || lp == 2);
}

static int samsung_ams662zs01_set_hbm_locked(struct samsung_ams662zs01 *ctx, bool enable)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u16 level = enable ? AMS662ZS01_MAX : ctx->last_bl;
	bool global_hbm = !ctx->aod && ctx->last_bl > AMS662ZS01_NORMAL_MAX;
	bool between = ctx->hbm_between;

	if (!ctx->prepared)
		return -ENODEV;
	if (ctx->hbm_active == enable && !between)
		return 0;

	WRITE_ONCE(ctx->hbm_between, false);
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	/* The high brightness mode does not work from the low power mode */
	if (enable && ctx->aod && !between)
		ams662zs01_write_aod(&dsi_ctx, false);
	/* Only the level changes if the mode is also on for the brightness */
	if (!between && (enable ? ctx->global_hbm : global_hbm)) {
		oplus_display_wait_level();
		mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, 0x51, level >> 8, level & 0xff);
	} else {
		ams662zs01_write_hbm(ctx, &dsi_ctx, enable || global_hbm, between, level);
	}

	if (!enable) {
		ctx->global_hbm = global_hbm;
		WRITE_ONCE(ctx->hbm_active, false);
		if (ctx->aod)
			ams662zs01_write_aod(&dsi_ctx, true);
	} else if (!dsi_ctx.accum_err) {
		WRITE_ONCE(ctx->hbm_active, true);
	}

	return dsi_ctx.accum_err;
}

static int ams662zs01_set_level_locked(struct samsung_ams662zs01 *ctx, u16 level)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	bool global_hbm = level > AMS662ZS01_NORMAL_MAX;
	int ret;

	WRITE_ONCE(ctx->last_bl, level);
	/* The low power mode has its own brightness */
	if (!ctx->prepared || ctx->hbm_active || ctx->hbm_between || ctx->aod)
		return 0;

	if (global_hbm != ctx->global_hbm) {
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		ams662zs01_write_hbm(ctx, &dsi_ctx, global_hbm, false, level);
		if (!dsi_ctx.accum_err)
			ctx->global_hbm = global_hbm;
		return dsi_ctx.accum_err;
	}

	ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, level);
	return ret < 0 ? ret : 0;
}

static void ams662zs01_start_esd(struct samsung_ams662zs01 *ctx, unsigned int ms);
#define AMS662ZS01_ESD_INTERVAL_MS	5000

static int ams662zs01_set_aod_locked(struct samsung_ams662zs01 *ctx, bool enable)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	if (!ctx->prepared || ctx->aod == enable)
		return 0;

	/* With the fingerprint light on, its end sets the mode */
	if (!ctx->hbm_active && !ctx->hbm_between) {
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		ams662zs01_write_aod(&dsi_ctx, enable);
		if (dsi_ctx.accum_err)
			return dsi_ctx.accum_err;
		/* Both commands also turn the high brightness mode off */
		ctx->global_hbm = false;
	}
	ctx->aod = enable;
	if (!enable)
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_INTERVAL_MS);

	return enable ? 0 : ams662zs01_set_level_locked(ctx, ctx->last_bl);
}

static int ams662zs01_ofp_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct samsung_ams662zs01 *ctx = container_of(nb, struct samsung_ams662zs01, ofp_nb);
	int ret;

	if (event != SM8250_OFP_AOD_ON && event != SM8250_OFP_AOD_OFF)
		return NOTIFY_OK;

	mutex_lock(&ctx->lock);
	ret = ams662zs01_set_aod_locked(ctx, event == SM8250_OFP_AOD_ON &&
					ams662zs01_wants_aod(ctx));
	mutex_unlock(&ctx->lock);
	if (ret)
		dev_warn(&ctx->dsi->dev, "failed to set the AOD mode: %d\n", ret);

	return NOTIFY_OK;
}

static bool esd_check = true;
module_param(esd_check, bool, 0644);
MODULE_PARM_DESC(esd_check, "Reset the display if the panel does not work any more");

#define AMS662ZS01_ESD_RETRY_MS		500
#define AMS662ZS01_ESD_MAX_FAILS	3
#define AMS662ZS01_ESD_MAX_RESETS	3

static void ams662zs01_start_esd(struct samsung_ams662zs01 *ctx, unsigned int ms)
{
	if (READ_ONCE(esd_check) && !ctx->esd_off)
		mod_delayed_work(system_freezable_wq, &ctx->esd_work, msecs_to_jiffies(ms));
}

/* Stock qcom,mdss-dsi-panel-status-command and -value */
static bool ams662zs01_panel_works(struct samsung_ams662zs01 *ctx)
{
	static const u8 regs[][2] = {
		{ 0x0a, 0x9f }, { 0x05, 0x00 }, { 0x03, 0x01 }, { 0x0e, 0x80 },
	};
	unsigned long flags = ctx->dsi->mode_flags;
	bool ok = true;
	int i;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	for (i = 0; i < ARRAY_SIZE(regs) && ok; i++) {
		u8 val = 0;
		ssize_t ret = mipi_dsi_dcs_read(ctx->dsi, regs[i][0], &val, 1);

		ok = ret == 1 && val == regs[i][1];
		if (!ok)
			dev_dbg(&ctx->dsi->dev, "status %#x is %#x (%zd)\n",
				regs[i][0], val, ret);
	}
	ctx->dsi->mode_flags = flags;

	return ok;
}

static void ams662zs01_reset_display(struct samsung_ams662zs01 *ctx)
{
	struct drm_connector *connector = READ_ONCE(ctx->connector);
	struct drm_modeset_acquire_ctx acquire_ctx;
	int ret = 0;

	if (!connector)
		return;

	DRM_MODESET_LOCK_ALL_BEGIN(connector->dev, acquire_ctx, 0, ret);
	if (connector->state && connector->state->crtc)
		ret = drm_atomic_helper_reset_crtc(connector->state->crtc, &acquire_ctx);
	DRM_MODESET_LOCK_ALL_END(connector->dev, acquire_ctx, ret);
	if (ret)
		dev_err(&ctx->dsi->dev, "failed to reset the display: %d\n", ret);
}

static void ams662zs01_esd_work(struct work_struct *work)
{
	struct samsung_ams662zs01 *ctx =
		container_of(to_delayed_work(work), struct samsung_ams662zs01, esd_work);
	bool reset = false;

	mutex_lock(&ctx->lock);
	/* It starts again when the display turns on or leaves the AOD */
	if (!ctx->prepared || ctx->aod)
		goto unlock;

	if (ctx->hbm_active || ctx->hbm_between) {
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_INTERVAL_MS);
	} else if (ams662zs01_panel_works(ctx)) {
		ctx->esd_valid = true;
		ctx->esd_fails = 0;
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_INTERVAL_MS);
	} else if (++ctx->esd_fails < AMS662ZS01_ESD_MAX_FAILS) {
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_RETRY_MS);
	} else if (!ctx->esd_valid || ctx->esd_resets >= AMS662ZS01_ESD_MAX_RESETS) {
		dev_warn(&ctx->dsi->dev, "the panel status is of no use, check turned off\n");
		ctx->esd_off = true;
	} else {
		dev_err(&ctx->dsi->dev, "the panel does not work any more, reset\n");
		ctx->esd_fails = 0;
		ctx->esd_resets++;
		reset = true;
	}
unlock:
	mutex_unlock(&ctx->lock);

	/* This turns the panel off and on, which also starts the check again */
	if (reset)
		ams662zs01_reset_display(ctx);
}

static struct drm_connector *ams662zs01_ofp_get_connector(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;

	return ctx ? READ_ONCE(ctx->connector) : NULL;
}

static bool ams662zs01_ofp_is_prepared(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;
	bool prepared;

	if (!ctx)
		return false;
	mutex_lock(&ctx->lock);
	prepared = ctx->prepared;
	mutex_unlock(&ctx->lock);
	return prepared;
}

static bool ams662zs01_ofp_is_hbm_active(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;

	return ctx ? READ_ONCE(ctx->hbm_active) : false;
}

static int ams662zs01_ofp_set_hbm(void *priv, bool enable)
{
	struct samsung_ams662zs01 *ctx = priv;
	int ret = -ENODEV;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	if (ctx->prepared)
		ret = samsung_ams662zs01_set_hbm_locked(ctx, enable);
	mutex_unlock(&ctx->lock);
	return ret;
}

static bool ams662zs01_ofp_is_hbm_between(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;

	return ctx && READ_ONCE(ctx->hbm_between);
}

static unsigned int ams662zs01_ofp_hbm_steps(void *priv, bool enable)
{
	struct samsung_ams662zs01 *ctx = priv;
	u16 level;

	if (!ctx || !READ_ONCE(ctx->prepared) || !READ_ONCE(ctx->display_on))
		return 0;
	/* The mode is already on for the brightness */
	if (enable)
		return READ_ONCE(ctx->global_hbm) ? 1 : 2;

	level = READ_ONCE(ctx->last_bl);
	return READ_ONCE(ctx->aod) || !level || level > AMS662ZS01_NORMAL_MAX ? 1 : 2;
}

static int ams662zs01_ofp_begin_hbm(void *priv, bool enable)
{
	struct samsung_ams662zs01 *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx;
	int ret = -ENODEV;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared)
		goto unlock;
	ret = 0;
	if (ctx->hbm_between || ctx->hbm_active == enable)
		goto unlock;

	dsi_ctx = (struct mipi_dsi_multi_context){ .dsi = ctx->dsi };
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (enable && ctx->aod) {
		oplus_display_wait_level();
		ams662zs01_write_aod(&dsi_ctx, false);
	}
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	/* Does nothing if it has waited before */
	oplus_display_wait_level();
	if (!enable)
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x07, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	ctx->hbm_between_time = ktime_get();
	WRITE_ONCE(ctx->hbm_between, true);
	WRITE_ONCE(ctx->hbm_active, false);
	ctx->global_hbm = false;
	ret = dsi_ctx.accum_err;
unlock:
	mutex_unlock(&ctx->lock);

	return ret;
}

static ktime_t ams662zs01_ofp_hbm_ready_time(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;

	return ktime_add_us(READ_ONCE(ctx->hbm_between_time), ams662zs01_hbm_delay_us(ctx));
}

static unsigned int ams662zs01_ofp_refresh_us(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;
	int vrefresh = READ_ONCE(ctx->vrefresh);

	/* The low power mode of the always-on display has 30 Hz */
	if (READ_ONCE(ctx->aod) && !READ_ONCE(ctx->hbm_active) && !READ_ONCE(ctx->hbm_between))
		vrefresh = 30;

	return vrefresh > 0 ? USEC_PER_SEC / vrefresh : 0;
}

static u32 ams662zs01_ofp_get_brightness(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;

	return ctx ? READ_ONCE(ctx->last_bl) : 0;
}

static int ams662zs01_ofp_set_brightness(void *priv, u32 val)
{
	struct samsung_ams662zs01 *ctx = priv;
	int ret;

	if (!ctx)
		return -ENODEV;
	mutex_lock(&ctx->lock);
	ret = ams662zs01_set_level_locked(ctx, min_t(u32, val, AMS662ZS01_MAX));
	mutex_unlock(&ctx->lock);
	return ret;
}

static int ams662zs01_ofp_set_refresh_rate(void *priv, int vrefresh)
{
	struct samsung_ams662zs01 *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return -ENODEV;
	}

	dsi_ctx = (struct mipi_dsi_multi_context){ .dsi = ctx->dsi };
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ams662zs01_write_rate(&dsi_ctx, vrefresh);
	if (!dsi_ctx.accum_err)
		ctx->vrefresh = vrefresh;
	mutex_unlock(&ctx->lock);
	return dsi_ctx.accum_err;
}

/* Stock 21623 qcom,mdss-dsi-seed-{0,1,2,3,off}-command */
static int ams662zs01_write_seed_locked(struct samsung_ams662zs01 *ctx, u32 mode,
					bool use_hs)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	unsigned long saved_flags = ctx->dsi->mode_flags;

	if (use_hs)
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	else
		ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	switch (mode) {
	case 0:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x03, 0x8f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f, 0x05);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xce);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x18, 0x68);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x68,
					     0xe2, 0x1a, 0x1a, 0x1a, 0x82, 0x04, 0xf0,
					     0x80, 0x00, 0x00, 0x00, 0x00, 0xff, 0x90);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xc6);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x21, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0x06);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x62);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62,
					     0xe5, 0x02, 0x00, 0x1e, 0xf2, 0x04, 0x0b,
					     0x06, 0xe5, 0x28, 0xf3, 0xf7, 0xf8, 0x08,
					     0xff, 0xea, 0xf4, 0x02, 0xff, 0xff, 0xff);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x01, 0x00);
		mipi_dsi_msleep(&dsi_ctx, 24);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 1:
	case 3:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x03, 0x8f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f, 0x25);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xce);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x18, 0x68);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x68,
					     0xe2, 0x1a, 0x1a, 0x1a, 0x82, 0x04, 0xf0,
					     0x80, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xc6);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x21, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0x06);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x62);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62,
					     0xd3, 0x01, 0x00, 0x19, 0xfd, 0x00, 0x0b,
					     0x04, 0xe2, 0x21, 0xe5, 0xe4, 0xde, 0x06,
					     0xec, 0xfa, 0xfd, 0x01, 0xff, 0xff, 0xff);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x01, 0x00);
		mipi_dsi_msleep(&dsi_ctx, 24);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	case 2:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x03, 0x8f);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8f, 0x05);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xce);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x18, 0x68);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x68,
					     0xe2, 0x1a, 0x1a, 0x1a, 0x82, 0x04, 0xf0,
					     0x80, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x28, 0xf2);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0xc6);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x21, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0x06);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01, 0x62);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62,
					     0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00,
					     0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00,
					     0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x2c, 0x01, 0x00);
		mipi_dsi_msleep(&dsi_ctx, 24);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	default:
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0x00);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
		break;
	}

	ctx->dsi->mode_flags = saved_flags;
	if (dsi_ctx.accum_err)
		dev_warn(&ctx->dsi->dev, "ams662zs01 seed mode %u failed: %d\n",
			 mode, dsi_ctx.accum_err);
	ctx->seed_written = dsi_ctx.accum_err ? -1 : (int)mode;

	return dsi_ctx.accum_err;
}

static int ams662zs01_ofp_set_seed(void *priv, u32 mode)
{
	struct samsung_ams662zs01 *ctx = priv;
	int ret = 0;

	if (!ctx)
		return -ENODEV;

	/* The vendor HAL adds 100 to some of the modes */
	if (mode >= 100)
		mode -= 100;

	mutex_lock(&ctx->lock);
	ctx->seed_mode = mode;
	/* Writing the same mode again takes 24 ms and shows on the display */
	if (ctx->prepared && !ctx->hbm_active && !ctx->hbm_between &&
	    ctx->seed_written != (int)mode)
		ret = ams662zs01_write_seed_locked(ctx, mode, true);
	mutex_unlock(&ctx->lock);

	return ret;
}

/* Stock qcom,mdss-dsi-osc-clk-mode{0,1}-command, for a bit clock of 830 MHz */
static int ams662zs01_write_osc_locked(struct samsung_ams662zs01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x2a, 0xc5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x0d, 0x10, 0x80, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x2e, 0xc5);
	if (ctx->osc_khz == 182300)
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x70, 0x74);
	else
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x6f, 0x39);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0xa5, 0xa5);

	return dsi_ctx.accum_err;
}

static int ams662zs01_ofp_set_osc_clock(void *priv, u32 khz)
{
	struct samsung_ams662zs01 *ctx = priv;
	int ret = 0;

	if (khz != 180300 && khz != 182300)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->osc_khz = khz;
	/* Otherwise it is set when the display turns on */
	if (ctx->prepared) {
		ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		ret = ams662zs01_write_osc_locked(ctx);
	}
	mutex_unlock(&ctx->lock);

	return ret;
}

/* After a reset the memory of the panel is not empty, so wait for a frame */
#define AMS662ZS01_ON_TIMEOUT_MS	200

/* Time of manufacture, one byte each for year and month, day, hour, minute, second */
static int ams662zs01_ofp_read_serial(void *priv, u64 *serial)
{
	struct samsung_ams662zs01 *ctx = priv;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	unsigned long flags;
	u8 val[13] = {};
	const u8 *d = &val[7];
	ssize_t len = 0;
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared || !ctx->display_on || ctx->aod)
		ret = -ENODEV;
	else if (ctx->hbm_active || ctx->hbm_between)
		ret = -EBUSY;
	if (ret)
		goto unlock;

	flags = ctx->dsi->mode_flags;
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	if (!dsi_ctx.accum_err)
		len = mipi_dsi_dcs_read(ctx->dsi, 0xd8, val, sizeof(val));
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	ctx->dsi->mode_flags = flags;

	/* The panel sometimes returns dummy data */
	if (dsi_ctx.accum_err)
		ret = dsi_ctx.accum_err;
	else if (len != sizeof(val) || !(d[0] >> 4) || !(d[0] & 0xf) ||
		 (d[0] & 0xf) > 12 || !(d[1] & 0x1f))
		ret = -EIO;
	else
		*serial = (u64)(d[0] >> 4) << 56 | (u64)(d[0] & 0xf) << 48 |
			  (u64)(d[1] & 0x1f) << 40 | (u64)(d[2] & 0x1f) << 32 |
			  (u64)(d[3] & 0x3f) << 24 | (u64)(d[4] & 0x3f) << 16 |
			  (u64)d[5] << 8;
unlock:
	mutex_unlock(&ctx->lock);

	return ret;
}

static int ams662zs01_turn_on_locked(struct samsung_ams662zs01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	if (!ctx->prepared || ctx->display_on)
		return 0;

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	if (!dsi_ctx.accum_err)
		ctx->display_on = true;

	return dsi_ctx.accum_err;
}

static int ams662zs01_ofp_post_first_frame(void *priv)
{
	struct samsung_ams662zs01 *ctx = priv;
	int ret;

	if (READ_ONCE(ctx->display_on))
		return 0;

	mutex_lock(&ctx->lock);
	ret = ams662zs01_turn_on_locked(ctx);
	mutex_unlock(&ctx->lock);

	return ret;
}

/* Never stay dark if there is no frame */
static void ams662zs01_on_work(struct work_struct *work)
{
	struct samsung_ams662zs01 *ctx =
		container_of(to_delayed_work(work), struct samsung_ams662zs01, on_work);

	ams662zs01_ofp_post_first_frame(ctx);
}

static const struct oplus_display_panel_desc ams662zs01_oplus_desc = {
	.version = "AMS662ZS01",
	.manufacture = "samsung1024",
	.panel_name = "oplus21623samsung_ams662zs01_1080_2400_cmd",
	.max_brightness = AMS662ZS01_MAX,
	.bpp = 8,
	.dsc_enabled = 1,
	.fps = 120,
	.fod_lut = ams662zs01_fod_ba_lut,
	.fod_lut_len = ARRAY_SIZE(ams662zs01_fod_ba_lut),
	/* Stock oplus,dc-apollo-* */
	.dc_level = 1100,
	.dc_sync_level = 711,
	.dc_pcc_max = 32760,
	.dc_pcc_min = 21600,
	/* Stock oplus,mdss-dsi-osc-clk-mode0-rate */
	.osc_khz = 180300,
	.sync_hbm_with_commit = true,
	.hbm_exit_wait_vblank = true,
	.hbm_exit_level_last = true,
	.get_connector = ams662zs01_ofp_get_connector,
	.is_prepared = ams662zs01_ofp_is_prepared,
	.is_hbm_active = ams662zs01_ofp_is_hbm_active,
	.hbm_steps = ams662zs01_ofp_hbm_steps,
	.is_hbm_between = ams662zs01_ofp_is_hbm_between,
	.begin_hbm = ams662zs01_ofp_begin_hbm,
	.hbm_ready_time = ams662zs01_ofp_hbm_ready_time,
	.refresh_us = ams662zs01_ofp_refresh_us,
	.set_hbm = ams662zs01_ofp_set_hbm,
	.get_brightness = ams662zs01_ofp_get_brightness,
	.set_brightness = ams662zs01_ofp_set_brightness,
	.set_refresh_rate = ams662zs01_ofp_set_refresh_rate,
	.set_seed = ams662zs01_ofp_set_seed,
	.set_osc_clock = ams662zs01_ofp_set_osc_clock,
	.read_serial = ams662zs01_ofp_read_serial,
	.post_first_frame = ams662zs01_ofp_post_first_frame,
};

static inline struct samsung_ams662zs01 *to_samsung_ams662zs01(struct drm_panel *panel)
{
	return container_of(panel, struct samsung_ams662zs01, panel);
}

static void samsung_ams662zs01_reset(struct samsung_ams662zs01 *ctx)
{
	/* Stock qcom,mdss-dsi-reset-sequence = <1 10 0 2 1 5> (active-low gpiod) */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
}

static int samsung_ams662zs01_fill_dsc(struct drm_dsc_config *dsc)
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

static int samsung_ams662zs01_on(struct samsung_ams662zs01 *ams662zs01)
{
	struct mipi_dsi_device *dsi = ams662zs01->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	ret = samsung_ams662zs01_fill_dsc(&ams662zs01->dsc);
	if (ret)
		return ret;

	/* Stock qcom,mdss-dsi-on-command */
	mipi_dsi_dcs_write_buffer_multi(&ctx, ams662zs01_pps_cmd,
					sizeof(ams662zs01_pps_cmd));
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xc2, 0x14);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9d, 0x01);

	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 121);

	mipi_dsi_dcs_set_tear_on_multi(&ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_set_column_address_multi(&ctx, 0x0000, 1080 - 1);
	mipi_dsi_dcs_set_page_address_multi(&ctx, 0x0000, 2400 - 1);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x27, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	ams662zs01->vrefresh = 120;
	if (ams662zs01->connector && ams662zs01->connector->state &&
	    ams662zs01->connector->state->crtc &&
	    ams662zs01->connector->state->crtc->state) {
		int vrefresh = drm_mode_vrefresh(
			&ams662zs01->connector->state->crtc->state->adjusted_mode);

		if (vrefresh > 0)
			ams662zs01->vrefresh = vrefresh;
	}
	ams662zs01_write_rate(&ctx, ams662zs01->vrefresh);

	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);

	return ctx.accum_err;
}

static int samsung_ams662zs01_off(struct samsung_ams662zs01 *ams662zs01)
{
	struct mipi_dsi_device *dsi = ams662zs01->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	/* Stock qcom,mdss-dsi-off-command */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x91, 0x02);
	mipi_dsi_dcs_write_seq_multi(&ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_set_display_off_multi(&ctx);
	mipi_dsi_msleep(&ctx, 11);
	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 121);

	return ctx.accum_err;
}

/*
 * The bootloader has set up the panel, and it still shows the picture. Right
 * after the DSI host has started, the panel does not always answer.
 */
#define AMS662ZS01_READ_TRIES	10

static bool samsung_ams662zs01_is_on(struct samsung_ams662zs01 *ctx)
{
	const u8 on = BIT(4) | BIT(2);	/* out of sleep mode, display on */
	u8 mode = 0;
	int ret, i;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	for (i = 1; i <= AMS662ZS01_READ_TRIES; i++) {
		ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);
		if (!ret)
			break;
		usleep_range(2000, 2100);
	}
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	dev_info(&ctx->dsi->dev, "power mode after the bootloader: %#x (%d), try %d\n",
		 mode, ret, i);

	return !ret && (mode & on) == on;
}

/* Keep the brightness of the bootloader until user space sets a level */
static void samsung_ams662zs01_keep_level(struct samsung_ams662zs01 *ctx,
					  struct backlight_device *bl)
{
	u16 level = 0;
	int ret;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_get_display_brightness_large(ctx->dsi, &level);
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	dev_info(&ctx->dsi->dev, "level after the bootloader: %u (%d)\n", level, ret);

	if (bl && !ret && level && level <= AMS662ZS01_NORMAL_MAX)
		bl->props.brightness = level;
	ctx->keep_level = true;
}

static int samsung_ams662zs01_prepare(struct drm_panel *panel)
{
	struct samsung_ams662zs01 *ctx = to_samsung_ams662zs01(panel);
	struct device *dev = &ctx->dsi->dev;
	bool splash = ctx->splash_on;
	int ret;

	mutex_lock(&ctx->lock);

	/* The supplies are already on for the picture of the bootloader */
	if (splash)
		ret = 0;
	else
		ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	ctx->splash_on = false;
	if (ret) {
		dev_err(dev, "Failed to enable panel regulators: %d\n", ret);
		mutex_unlock(&ctx->lock);
		return ret;
	}
	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 1);

	/*
	 * A reset turns the display off for a moment. If the panel is still on, do
	 * not send anything, like the 4.19 vendor driver.
	 */
	if (splash && samsung_ams662zs01_is_on(ctx)) {
		ctx->prepared = true;
		ctx->vrefresh = 120;
		ctx->hbm_active = false;
		ctx->hbm_between = false;
		ctx->global_hbm = false;
		ctx->aod = false;
		ctx->seed_written = -1;
		samsung_ams662zs01_keep_level(ctx, panel->backlight);
		if (panel->backlight)
			ctx->last_bl = backlight_get_brightness(panel->backlight);
		WRITE_ONCE(ctx->display_on, true);
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_INTERVAL_MS);
		goto unlock;
	}

	samsung_ams662zs01_reset(ctx);

	ret = samsung_ams662zs01_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize AMS662ZS01 panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		mutex_unlock(&ctx->lock);
		return ret;
	}

	ctx->prepared = true;
	WRITE_ONCE(ctx->display_on, false);
	ctx->keep_level = false;
	mod_delayed_work(system_wq, &ctx->on_work,
			 msecs_to_jiffies(AMS662ZS01_ON_TIMEOUT_MS));
	ctx->hbm_active = false;
	ctx->hbm_between = false;
	ctx->global_hbm = false;
	ctx->aod = false;

	if (panel->backlight) {
		u16 br = backlight_get_brightness(panel->backlight);

		ctx->last_bl = br;
		if (br > 0)
			ams662zs01_set_level_locked(ctx, br);
	}

	/* The vendor HAL may never set mode 0, which is the default */
	ams662zs01_write_seed_locked(ctx, ctx->seed_mode, false);
	ams662zs01_write_osc_locked(ctx);

	/* The display can also turn on for the always-on display */
	if (ams662zs01_wants_aod(ctx))
		ams662zs01_set_aod_locked(ctx, true);
	else
		ams662zs01_start_esd(ctx, AMS662ZS01_ESD_INTERVAL_MS);

unlock:
	mutex_unlock(&ctx->lock);
	oplus_display_set_power_status(OPLUS_DISPLAY_POWER_ON);
	ft3658u_panel_notify(true);
	return 0;
}

static int samsung_ams662zs01_unprepare(struct drm_panel *panel)
{
	struct samsung_ams662zs01 *ctx = to_samsung_ams662zs01(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ft3658u_panel_notify(false);
	oplus_display_set_power_status(OPLUS_DISPLAY_POWER_OFF);

	/* Not the sync version, the reset by this work also gets here */
	cancel_delayed_work(&ctx->esd_work);
	cancel_delayed_work(&ctx->on_work);
	mutex_lock(&ctx->lock);
	ctx->prepared = false;
	ctx->hbm_active = false;
	ctx->hbm_between = false;
	ctx->global_hbm = false;
	ctx->aod = false;

	ret = samsung_ams662zs01_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize AMS662ZS01 panel: %d\n", ret);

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

static const struct drm_display_mode samsung_ams662zs01_modes[] = {
	{
		.clock = (1080 + 50 + 10 + 40) * (2400 + 21 + 2 + 9) * 120 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 50,
		.hsync_end = 1080 + 50 + 10,
		.htotal = 1080 + 50 + 10 + 40,
		.vdisplay = 2400,
		.vsync_start = 2400 + 21,
		.vsync_end = 2400 + 21 + 2,
		.vtotal = 2400 + 21 + 2 + 9,
		.width_mm = 70,
		.height_mm = 153,
		.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	},
	{
		/* Stock 60 Hz timing: same vertical timing, longer line */
		.clock = (1080 + 540 + 10 + 40) * (2400 + 21 + 2 + 9) * 60 / 1000,
		.hdisplay = 1080,
		.hsync_start = 1080 + 540,
		.hsync_end = 1080 + 540 + 10,
		.htotal = 1080 + 540 + 10 + 40,
		.vdisplay = 2400,
		.vsync_start = 2400 + 21,
		.vsync_end = 2400 + 21 + 2,
		.vtotal = 2400 + 21 + 2 + 9,
		.width_mm = 70,
		.height_mm = 153,
		.type = DRM_MODE_TYPE_DRIVER,
	},
};

static int samsung_ams662zs01_get_modes(struct drm_panel *panel,
				     struct drm_connector *connector)
{
	struct samsung_ams662zs01 *ctx = to_samsung_ams662zs01(panel);
	int i, count = 0;

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(samsung_ams662zs01_modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, &samsung_ams662zs01_modes[i]);
		if (!mode)
			return -ENOMEM;

		snprintf(mode->name, DRM_DISPLAY_MODE_LEN, "%dx%dx%dcmd",
			 mode->hdisplay, mode->vdisplay, drm_mode_vrefresh(mode));
		mode->type = samsung_ams662zs01_modes[i].type;
		mode->flags |= DRM_MODE_FLAG_CMD_MODE_PANEL;
		connector->display_info.width_mm = mode->width_mm;
		connector->display_info.height_mm = mode->height_mm;
		drm_mode_probed_add(connector, mode);
		count++;
	}

	return count;
}

static const struct drm_panel_funcs samsung_ams662zs01_panel_funcs = {
	.prepare = samsung_ams662zs01_prepare,
	.unprepare = samsung_ams662zs01_unprepare,
	.get_modes = samsung_ams662zs01_get_modes,
};

static int samsung_ams662zs01_bl_update_status(struct backlight_device *bl)
{
	struct samsung_ams662zs01 *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	u16 old;
	int ret = 0;

	oplus_display_wait_dc(READ_ONCE(ctx->last_bl), brightness);

	mutex_lock(&ctx->lock);
	old = ctx->last_bl;
	/* The first call only enables the backlight, which is already on */
	if (!ctx->keep_level || brightness != old)
		ret = ams662zs01_set_level_locked(ctx, brightness);
	ctx->keep_level = false;
	mutex_unlock(&ctx->lock);
	oplus_display_brightness_changed(old, brightness);

	return ret;
}

static const struct backlight_ops samsung_ams662zs01_bl_ops = {
	.update_status = samsung_ams662zs01_bl_update_status,
};

static struct backlight_device *
samsung_ams662zs01_create_backlight(struct samsung_ams662zs01 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1024,
		.max_brightness = AMS662ZS01_MAX,
	};

	return devm_backlight_device_register(dev, "panel0-backlight", dev, ctx,
					      &samsung_ams662zs01_bl_ops, &props);
}

static bool samsung_ams662zs01_has_splash(void)
{
	static const char param[] = "msm_drm.dsi_display0=";
	const char *display = strstr(saved_command_line, param);

	if (!display)
		return false;
	display += strlen(param);

	return strncmp(display, "none", 4) && strstr(display, "ams662zs01");
}

static void samsung_ams662zs01_drop_splash(void *data)
{
	struct samsung_ams662zs01 *ctx = data;

	if (ctx->splash_on)
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
}

static int samsung_ams662zs01_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct samsung_ams662zs01 *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vdd";
	ctx->supplies[2].supply = "vout";

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get panel regulators\n");

	/*
	 * The panel has its own memory and keeps showing the last picture without
	 * the host. Leave it alone until the first frame is there.
	 */
	if (samsung_ams662zs01_has_splash()) {
		ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to enable panel regulators\n");
		ctx->splash_on = true;
		ret = devm_add_action_or_reset(dev, samsung_ams662zs01_drop_splash, ctx);
		if (ret)
			return ret;
	}

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", ctx->splash_on ?
						  GPIOD_OUT_LOW : GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->vout_gpio = devm_gpiod_get_optional(dev, "vout", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vout_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->vout_gpio),
				     "Failed to get vout-gpios\n");

	ctx->dsi = dsi;
	ctx->last_bl = 1024;
	ctx->osc_khz = ams662zs01_oplus_desc.osc_khz;
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->esd_work, ams662zs01_esd_work);
	INIT_DELAYED_WORK(&ctx->on_work, ams662zs01_on_work);
	mipi_dsi_set_drvdata(dsi, ctx);
	oplus_display_register_panel(&ams662zs01_oplus_desc, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;

	drm_panel_init(&ctx->panel, dev, &samsung_ams662zs01_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = samsung_ams662zs01_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight)) {
		oplus_display_unregister_panel(ctx);
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");
	}

	drm_panel_add(&ctx->panel);

	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 30;
	ctx->dsc.slice_width = 540;
	WARN_ON(1080 % ctx->dsc.slice_width);
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;

	ret = samsung_ams662zs01_fill_dsc(&ctx->dsc);
	if (ret) {
		oplus_display_unregister_panel(ctx);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach AMS662ZS01 to DSI host: %d\n", ret);
		oplus_display_unregister_panel(ctx);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	ctx->ofp_nb.notifier_call = ams662zs01_ofp_notify;
	sm8250_ofp_register_client(&ctx->ofp_nb);

	return 0;
}

static void samsung_ams662zs01_remove(struct mipi_dsi_device *dsi)
{
	struct samsung_ams662zs01 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	sm8250_ofp_unregister_client(&ctx->ofp_nb);
	ctx->esd_off = true;
	cancel_delayed_work_sync(&ctx->esd_work);
	cancel_delayed_work_sync(&ctx->on_work);
	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach AMS662ZS01 from DSI host: %d\n", ret);

	oplus_display_unregister_panel(ctx);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id samsung_ams662zs01_of_match[] = {
	{ .compatible = "samsung,ams662zs01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, samsung_ams662zs01_of_match);

static struct mipi_dsi_driver samsung_ams662zs01_driver = {
	.probe = samsung_ams662zs01_probe,
	.remove = samsung_ams662zs01_remove,
	.driver = {
		.name = "panel-samsung-ams662zs01",
		.of_match_table = samsung_ams662zs01_of_match,
	},
};
module_mipi_dsi_driver(samsung_ams662zs01_driver);

MODULE_DESCRIPTION("DRM driver for Samsung AMS662ZS01 1080x2400 DSC DSI panel");
MODULE_LICENSE("GPL");
