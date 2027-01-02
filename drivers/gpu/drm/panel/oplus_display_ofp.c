// SPDX-License-Identifier: GPL-2.0-only
/*
 * Panel-agnostic OPLUS /dev/oplus_display ioctl bridge, /sys/kernel/oplus_display
 * sysfs nodes, and optical fingerprint (OFP) HW dim-layer state machine for SM8250.
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/oplus_devinfo.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_vblank.h>

static DEFINE_MUTEX(oplus_disp_lock);
static DEFINE_MUTEX(oplus_ofp_ctrl_lock);
static DEFINE_MUTEX(oplus_hbm_hw_lock);
static DEFINE_SPINLOCK(oplus_fod_state_lock);

static const struct oplus_display_panel_desc *g_panel_desc;
static void *g_panel_priv;
static u32 oplus_current_fps;
static struct kobject *oplus_disp_kobj;
static bool oplus_disp_misc_registered;
static struct proc_dir_entry *oplus_devinfo_lcd;

static int oplus_kernel_power_status = OPLUS_DISPLAY_POWER_OFF;
static int oplus_request_power_status;
static unsigned int oplus_hbm_mode;
static unsigned int oplus_dc_real_bl;	/* what the PCC makes of the DC level */
static unsigned int oplus_pcc_red = 32768;
static bool oplus_pcc_updated;
static DECLARE_WAIT_QUEUE_HEAD(oplus_pcc_wait);
static unsigned int oplus_hbm_max;
/* Request of user space, which also counts after the display was off */
static unsigned int oplus_dimlayer_hbm;
static bool oplus_aod_hold;	/* the finger has just left in the AOD */
static unsigned int oplus_last_brightness;	/* not zero */
static unsigned int oplus_panel_alpha;
static unsigned int oplus_dimlayer_bl_en;
static unsigned int oplus_closebl_flag;
static unsigned int oplus_seed_mode;
static bool oplus_seed_set;
static unsigned int oplus_aod_light_mode;
static unsigned int oplus_shutdownflag;
static unsigned int oplus_fp_type = 0x04;
static unsigned int oplus_longrui_aod;
static bool oplus_ui_ready_sent;
static bool oplus_fp_pressed;
static bool oplus_fod_dim_active;
static bool oplus_fod_want_hbm;
static bool oplus_fod_dim_applied;
static int oplus_last_hbm_err;

/* The commands of a step follow right after the kickoff of its frame */
static struct {
	bool pending;
	bool want_hbm;
	bool begin;
	ktime_t at;	/* when the level has to change, 0 for at once */
	ktime_t refresh;	/* the last one before the kickoff */
	unsigned int period_us;
	int ret;
} oplus_step;

/* A level that comes too late has to wait until the frame is sent */
static struct kthread_worker *oplus_step_worker;
static struct pm_qos_request oplus_step_qos;

/*
 * The panel changes its level at once, but shows a frame from the next refresh
 * on, when its transfer also begins.
 */
static int light_offset_us = -1000;
module_param(light_offset_us, int, 0644);
MODULE_PARM_DESC(light_offset_us,
		 "Time of the fingerprint light relative to the refresh that shows its frame");

/* Two steps are visible as a change of the brightness after unlocking */
static bool light_one_step = true;
module_param(light_one_step, bool, 0644);
MODULE_PARM_DESC(light_one_step, "Turn the fingerprint light on and off in one step like 4.19");

static bool light_off_wait;
module_param(light_off_wait, bool, 0644);
MODULE_PARM_DESC(light_off_wait,
		 "Wait for a refresh before the first frame without the fingerprint light");

static int oplus_interpolate(int x, int xa, int xb, int ya, int yb)
{
	int bf, factor, plus;

	if (xb == xa)
		return ya;
	bf = 2 * (yb - ya) * (x - xa) / (xb - xa);
	factor = bf / 2;
	plus = bf % 2;
	return ya + factor + plus;
}

static u32 oplus_get_brightness(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);

	if (!desc || !desc->get_brightness)
		return 0;
	return desc->get_brightness(priv);
}

/* The brightness is made with the PCC now */
bool oplus_display_dc_active(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);

	return desc && desc->dc_level && READ_ONCE(oplus_dimlayer_bl_en) &&
	       READ_ONCE(oplus_dc_real_bl) && oplus_get_brightness() == desc->dc_level;
}
EXPORT_SYMBOL_GPL(oplus_display_dc_active);

/* The composer has set LP1 or LP2, OFF is also not zero */
bool oplus_display_in_aod(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	struct drm_connector *conn = desc && desc->get_connector ?
				     desc->get_connector(READ_ONCE(g_panel_priv)) : NULL;
	u32 lp = conn && conn->state ? conn->state->sde_lp : 0;

	return lp == 1 || lp == 2;
}
EXPORT_SYMBOL_GPL(oplus_display_in_aod);

static bool oplus_is_hbm_active(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);

	if (!desc || !desc->is_hbm_active)
		return false;
	return desc->is_hbm_active(priv);
}

/*
 * The always-on display only uses the light while the finger is on the sensor,
 * and until the display is on if that wakes it up. Without a brightness the dim
 * layer would be black, so do not turn the light on then.
 */
static bool oplus_wants_dimlayer(void)
{
	if (!READ_ONCE(oplus_dimlayer_hbm))
		return false;
	if (oplus_display_in_aod())
		return READ_ONCE(oplus_aod_hold);
	return oplus_get_brightness() || oplus_is_hbm_active();
}

static unsigned int oplus_bl_to_alpha(unsigned int brightness)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	unsigned int override_alpha = READ_ONCE(oplus_panel_alpha);
	size_t i, n;
	int alpha;

	if (override_alpha)
		return min(override_alpha, 255U);
	if (!desc || !desc->fod_lut || !desc->fod_lut_len)
		return 0;

	n = desc->fod_lut_len;
	for (i = 0; i < n; i++) {
		if (desc->fod_lut[i].brightness >= brightness)
			break;
	}
	if (i == 0)
		alpha = desc->fod_lut[0].alpha;
	else if (i >= n)
		alpha = desc->fod_lut[n - 1].alpha;
	else
		alpha = oplus_interpolate((int)brightness,
					  (int)desc->fod_lut[i - 1].brightness,
					  (int)desc->fod_lut[i].brightness,
					  (int)desc->fod_lut[i - 1].alpha,
					  (int)desc->fod_lut[i].alpha);

	return clamp(alpha, 0, 255);
}

/*
 * The alpha is made for the high brightness mode. Get the same brightness at the
 * highest normal level, which is the last entry of the table.
 */
static unsigned int oplus_alpha_between(unsigned int alpha)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	unsigned int max;

	if (!desc || !desc->fod_lut || !desc->fod_lut_len)
		return alpha;
	max = 255 - min(desc->fod_lut[desc->fod_lut_len - 1].alpha, 254U);

	return 255 - min(DIV_ROUND_CLOSEST((255 - alpha) * 255, max), 255U);
}

static bool oplus_is_hbm_between(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);

	return desc && desc->is_hbm_between && desc->is_hbm_between(READ_ONCE(g_panel_priv));
}

static unsigned int oplus_hbm_steps(bool enable)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	unsigned int steps;

	steps = desc && desc->hbm_steps ? desc->hbm_steps(READ_ONCE(g_panel_priv), enable) : 0;

	return READ_ONCE(light_one_step) ? min(steps, 1U) : steps;
}

/* The brightness that the user sees */
static unsigned int oplus_get_real_brightness(void)
{
	if (oplus_display_dc_active())
		return READ_ONCE(oplus_dc_real_bl);
	return oplus_get_brightness() ?: READ_ONCE(oplus_last_brightness);
}

static unsigned int oplus_get_dim_alpha(void)
{
	if (!READ_ONCE(g_panel_desc) ||
	    (!oplus_is_hbm_active() && !READ_ONCE(oplus_fod_dim_active)) ||
	    READ_ONCE(oplus_kernel_power_status) != OPLUS_DISPLAY_POWER_ON)
		return 0;
	return oplus_bl_to_alpha(oplus_get_real_brightness());
}

void sm8250_ofp_get_fod_state(bool *fp_pressed, bool *dim_active,
			      u32 *dim_alpha, bool *want_hbm, bool *sync_hbm)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	unsigned long flags;
	bool pressed, dim, hbm, power_on, between = false;
	unsigned int alpha;

	spin_lock_irqsave(&oplus_fod_state_lock, flags);
	power_on = oplus_kernel_power_status == OPLUS_DISPLAY_POWER_ON;
	pressed = oplus_fp_pressed;
	dim = oplus_fod_dim_active && power_on;
	hbm = oplus_fod_want_hbm && power_on;
	spin_unlock_irqrestore(&oplus_fod_state_lock, flags);

	/* Keep the dim layer for one more step when the light turns off */
	if (power_on && !oplus_is_hbm_between()) {
		if (hbm && dim && !oplus_is_hbm_active()) {
			between = oplus_hbm_steps(true) == 2;
		} else if (!hbm && !dim && oplus_is_hbm_active() &&
			   READ_ONCE(oplus_fod_dim_applied) && oplus_hbm_steps(false) == 2) {
			between = true;
			dim = true;
		}
	}

	if (fp_pressed)
		*fp_pressed = pressed;
	if (dim_active)
		*dim_active = dim;
	if (dim_alpha) {
		alpha = dim ? oplus_bl_to_alpha(oplus_get_real_brightness()) : 0;
		*dim_alpha = between ? oplus_alpha_between(alpha) : alpha;
	}
	if (want_hbm)
		*want_hbm = hbm;
	if (sync_hbm)
		*sync_hbm = desc && desc->sync_hbm_with_commit;
}
EXPORT_SYMBOL_GPL(sm8250_ofp_get_fod_state);

void sm8250_ofp_get_fod_dim(bool *fp_pressed, bool *dim_active, u32 *dim_alpha)
{
	sm8250_ofp_get_fod_state(fp_pressed, dim_active, dim_alpha, NULL, NULL);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_get_fod_dim);

static unsigned int oplus_get_dim_dc_alpha(void)
{
	if (!READ_ONCE(g_panel_desc) || oplus_is_hbm_active() ||
	    READ_ONCE(oplus_kernel_power_status) != OPLUS_DISPLAY_POWER_ON)
		return 0;
	if (!READ_ONCE(oplus_dimlayer_bl_en))
		return 0;
	return oplus_bl_to_alpha(oplus_get_brightness());
}

static void oplus_wait_crtc_vblanks(struct drm_crtc *crtc, unsigned int count)
{
	if (!count)
		return;
	if (!crtc || drm_crtc_vblank_get(crtc)) {
		msleep(count * 9);
		return;
	}
	while (count--)
		drm_crtc_wait_one_vblank(crtc);
	drm_crtc_vblank_put(crtc);
}

static void oplus_wait_vblanks(unsigned int count)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	struct drm_connector *conn = (desc && desc->get_connector) ? desc->get_connector(priv) : NULL;
	struct drm_crtc *crtc = NULL;
	struct drm_modeset_acquire_ctx acquire_ctx;
	int ret;

	if (!count)
		return;
	if (!conn || !conn->dev) {
		msleep(count * 9);
		return;
	}

	drm_modeset_acquire_init(&acquire_ctx, 0);
retry:
	ret = drm_modeset_lock(&conn->dev->mode_config.connection_mutex, &acquire_ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&acquire_ctx);
		goto retry;
	}
	if (!ret && conn->state && conn->state->crtc &&
	    conn->state->crtc->state && conn->state->crtc->state->active)
		crtc = conn->state->crtc;
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);

	oplus_wait_crtc_vblanks(crtc, count);
}

void oplus_display_pcc_update(u32 red)
{
	if (READ_ONCE(oplus_pcc_red) == red)
		return;
	WRITE_ONCE(oplus_pcc_red, red);
	WRITE_ONCE(oplus_pcc_updated, true);
	wake_up(&oplus_pcc_wait);
}
EXPORT_SYMBOL_GPL(oplus_display_pcc_update);

/* Without this the display is bright for a moment if DC dimming turns on */
void oplus_display_wait_dc(u32 old, u32 level)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	u32 limit;

	if (!desc || !desc->dc_level || level != desc->dc_level || !old ||
	    old >= desc->dc_level)
		return;

	limit = old >= desc->dc_sync_level || old == 4 ? desc->dc_pcc_max : desc->dc_pcc_min;
	if (READ_ONCE(oplus_pcc_red) < limit)
		return;

	if (wait_event_timeout(oplus_pcc_wait, READ_ONCE(oplus_pcc_updated),
			       msecs_to_jiffies(17)))
		oplus_wait_vblanks(1);
	WRITE_ONCE(oplus_pcc_updated, false);
}
EXPORT_SYMBOL_GPL(oplus_display_wait_dc);

static int oplus_commit_crtc(void);

/* The second step needs a frame, which the composer may not have */
static void oplus_hbm_step_work_fn(struct work_struct *work)
{
	if (oplus_is_hbm_between())
		oplus_commit_crtc();
}
static DECLARE_WORK(oplus_hbm_step_work, oplus_hbm_step_work_fn);

/* Called by the panel driver right before the command that changes the level */
void oplus_display_wait_level(void)
{
	s64 us;

	if (!oplus_step.at)
		return;
	us = ktime_us_delta(oplus_step.at, ktime_get());
	oplus_step.at = 0;
	if (us > 0 && us < 50000)
		usleep_range(us, us + 20);
}
EXPORT_SYMBOL_GPL(oplus_display_wait_level);

/* Level of the frame that the panel gets with the next refresh after @now */
static ktime_t oplus_level_time(ktime_t now)
{
	s64 us = ktime_us_delta(now, oplus_step.refresh);
	s64 n = us > 0 ? div_u64(us, oplus_step.period_us) + 1 : 1;

	return ktime_add_us(oplus_step.refresh, n * oplus_step.period_us +
			    clamp(READ_ONCE(light_offset_us), -16000, 16000));
}

static void oplus_step_wait_refresh(struct drm_crtc *crtc)
{
	ktime_t now, refresh;

	oplus_wait_crtc_vblanks(crtc, 1);
	drm_crtc_vblank_count_and_time(crtc, &refresh);
	now = ktime_get();
	/* Without a working interrupt the time is old */
	if (ktime_after(refresh, now) ||
	    ktime_us_delta(now, refresh) > 2 * oplus_step.period_us)
		refresh = now;
	oplus_step.refresh = refresh;
}

/* The panel needs some time at the normal level before the next one */
#define OPLUS_STEP_MARGIN_US	1000

static void oplus_step_prepare(struct drm_crtc *crtc, bool between)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	int vrefresh = drm_mode_vrefresh(&crtc->state->adjusted_mode);
	ktime_t ready;
	int i;

	oplus_step.period_us = desc->refresh_us ? desc->refresh_us(priv) : 0;
	if (!oplus_step.period_us)
		oplus_step.period_us = USEC_PER_SEC / (vrefresh > 0 ? vrefresh : 120);

	oplus_step_wait_refresh(crtc);
	if (!between || !desc->hbm_ready_time)
		return;

	ready = ktime_add_us(desc->hbm_ready_time(priv), OPLUS_STEP_MARGIN_US);
	for (i = 0; i < 3 && ktime_before(oplus_level_time(ktime_get()), ready); i++)
		oplus_step_wait_refresh(crtc);
}

static int oplus_ofp_hbm_step(bool want_hbm, bool begin)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	int ret;

	mutex_lock(&oplus_hbm_hw_lock);
	ret = begin ? desc->begin_hbm(priv, want_hbm) : desc->set_hbm(priv, want_hbm);
	oplus_step.at = 0;
	if (!ret && !begin && !want_hbm && READ_ONCE(oplus_seed_set) && desc->set_seed)
		desc->set_seed(priv, READ_ONCE(oplus_seed_mode));
	mutex_unlock(&oplus_hbm_hw_lock);

	pr_info("oplus_ofp: %s(%s) bl=%u fp=%d rc=%d\n",
		want_hbm ? "HBM_ENTER" : "HBM_EXIT", begin ? "begin" : "end",
		oplus_get_brightness(), READ_ONCE(oplus_fp_pressed), ret);
	if (begin)
		queue_work(system_highpri_wq, &oplus_hbm_step_work);

	return ret;
}

static void oplus_step_work_fn(struct kthread_work *work)
{
	cpu_latency_qos_update_request(&oplus_step_qos, 0);
	oplus_step.ret = oplus_ofp_hbm_step(oplus_step.want_hbm, oplus_step.begin);
	cpu_latency_qos_update_request(&oplus_step_qos, PM_QOS_DEFAULT_VALUE);
}
static DEFINE_KTHREAD_WORK(oplus_step_work, oplus_step_work_fn);

static void oplus_step_init(void)
{
	struct kthread_worker *worker;

	if (oplus_step_worker)
		return;
	worker = kthread_run_worker(0, "oplus_ofp");
	if (IS_ERR(worker)) {
		pr_err("oplus_ofp: no thread for the light: %ld\n", PTR_ERR(worker));
		return;
	}
	sched_set_fifo(worker->task);
	cpu_latency_qos_add_request(&oplus_step_qos, PM_QOS_DEFAULT_VALUE);
	oplus_step_worker = worker;
}

static int oplus_ofp_commit_hbm(struct drm_crtc *crtc, bool want_hbm,
				bool want_dim, bool dim_applied, bool after_tx)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	bool dim_missing = want_dim && !dim_applied;
	bool prepared, cur_hbm;
	ktime_t t0;
	int ret = 0;

	if (!after_tx && desc && desc->sync_hbm_with_commit && desc->set_hbm &&
	    desc->begin_hbm && (!desc->is_prepared || desc->is_prepared(priv))) {
		bool active = oplus_is_hbm_active(), between = oplus_is_hbm_between();
		/* Only sm8250_ofp_get_fod_state() asks for the layer without the mode */
		bool begin = !between && !dim_missing && want_dim && want_hbm != active &&
			     (!want_hbm || oplus_hbm_steps(true) == 2);
		bool direct = want_hbm && !active && !dim_missing && want_dim &&
			      oplus_hbm_steps(true) == 1;

		if (begin || between || direct) {
			if (dim_missing)
				want_hbm = READ_ONCE(oplus_hbm_mode) != 0;
			oplus_step_prepare(crtc, between);
			if (!dim_missing) {
				oplus_step.want_hbm = want_hbm;
				oplus_step.begin = begin;
				oplus_step.pending = true;
				WRITE_ONCE(oplus_fod_dim_applied, want_dim);
				WRITE_ONCE(oplus_last_hbm_err, -EINPROGRESS);
				return -EINPROGRESS;
			}
			ret = oplus_ofp_hbm_step(want_hbm, begin) ?: -ENOSPC;
			WRITE_ONCE(oplus_fod_dim_applied, false);
			WRITE_ONCE(oplus_last_hbm_err, ret);
			return ret;
		}
	}

	/*
	 * LM programming only stages the mask. The panel still displays the
	 * previous frame until the command-mode transfer completes. Defer
	 * only the rising FOD edge, never HBM-off or an ordinary HBM request.
	 */
	if (!after_tx && desc && desc->sync_hbm_with_commit && want_hbm &&
	    want_dim && dim_applied && !oplus_is_hbm_active()) {
		WRITE_ONCE(oplus_fod_dim_applied, false);
		WRITE_ONCE(oplus_last_hbm_err, -EINPROGRESS);
		return -EINPROGRESS;
	}

	WRITE_ONCE(oplus_fod_dim_applied, want_dim && dim_applied);
	if (dim_missing) {
		pr_warn_ratelimited("oplus_ofp: FOD dim layer unavailable, refusing FOD HBM\n");
		want_hbm = READ_ONCE(oplus_hbm_mode) != 0;
	}

	if (!desc || !desc->set_hbm) {
		ret = dim_missing ? -ENOSPC : 0;
		WRITE_ONCE(oplus_last_hbm_err, ret);
		return ret;
	}

	if (!desc->sync_hbm_with_commit) {
		if (!dim_missing)
			return 0;
		if (!want_hbm && oplus_is_hbm_active()) {
			mutex_lock(&oplus_hbm_hw_lock);
			prepared = desc->is_prepared ? desc->is_prepared(priv) : false;
			if (prepared && oplus_is_hbm_active())
				desc->set_hbm(priv, false);
			mutex_unlock(&oplus_hbm_hw_lock);
		}
		WRITE_ONCE(oplus_last_hbm_err, -ENOSPC);
		return -ENOSPC;
	}

	if (!dim_missing && want_hbm == oplus_is_hbm_active()) {
		WRITE_ONCE(oplus_last_hbm_err, 0);
		return 0;
	}

	mutex_lock(&oplus_hbm_hw_lock);
	prepared = desc->is_prepared ? desc->is_prepared(priv) : false;
	if (!prepared) {
		ret = want_hbm ? -ENODEV : 0;
		WRITE_ONCE(oplus_last_hbm_err, ret);
		mutex_unlock(&oplus_hbm_hw_lock);
		return ret;
	}

	cur_hbm = oplus_is_hbm_active();
	if (want_hbm != cur_hbm) {
		t0 = ktime_get();
		if (want_hbm) {
			if (!after_tx)
				oplus_wait_crtc_vblanks(crtc, 1);
			ret = desc->set_hbm(priv, true);
			pr_info("oplus_ofp: %s bl=%u alpha=%u dim=%d applied=%d fp=%d rc=%d dt=%lldus\n",
				after_tx ? "HBM_ENTER(dim-tx)" : "HBM_ENTER(sync)",
				oplus_get_brightness(), oplus_get_dim_alpha(),
				want_dim, dim_applied, READ_ONCE(oplus_fp_pressed),
				ret, ktime_us_delta(ktime_get(), t0));
		} else {
			if (desc->hbm_exit_wait_vblank)
				oplus_wait_crtc_vblanks(crtc, 1);
			ret = desc->set_hbm(priv, false);
			/*
			 * The preceding vblank aligns the DCS writes, but does
			 * not latch the restored brightness. Keep the masked
			 * frame in panel GRAM until the next scan boundary
			 * before kicking off the first unmasked frame.
			 * If the level was the last command, the frame has to
			 * follow at once, so that both take effect together.
			 */
			if (!ret && desc->hbm_exit_wait_vblank &&
			    (!desc->hbm_exit_level_last || READ_ONCE(light_off_wait)))
				oplus_wait_crtc_vblanks(crtc, 1);
			if (!ret && READ_ONCE(oplus_seed_set) && desc->set_seed)
				desc->set_seed(priv, READ_ONCE(oplus_seed_mode));
			pr_info("oplus_ofp: HBM_EXIT(sync) bl=%u dim=%d applied=%d fp=%d rc=%d dt=%lldus\n",
				oplus_get_brightness(), want_dim, dim_applied,
				READ_ONCE(oplus_fp_pressed), ret,
				ktime_us_delta(ktime_get(), t0));
		}
	}
	if (dim_missing && !ret)
		ret = -ENOSPC;
	WRITE_ONCE(oplus_last_hbm_err, ret);
	mutex_unlock(&oplus_hbm_hw_lock);
	return ret;
}

int sm8250_ofp_pre_kickoff_hbm(struct drm_crtc *crtc, bool want_hbm,
			       bool want_dim, bool dim_applied)
{
	return oplus_ofp_commit_hbm(crtc, want_hbm, want_dim, dim_applied, false);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_pre_kickoff_hbm);

/* Returns -EINPROGRESS if dim_tx_done() has to follow after the transfer */
int sm8250_ofp_post_kickoff_hbm(struct drm_crtc *crtc)
{
	int ret;

	if (!oplus_step.pending)
		return -EINPROGRESS;

	oplus_step.pending = false;
	oplus_step.at = oplus_level_time(ktime_get());
	if (oplus_step_worker) {
		kthread_queue_work(oplus_step_worker, &oplus_step_work);
		kthread_flush_work(&oplus_step_work);
		ret = oplus_step.ret;
	} else {
		ret = oplus_ofp_hbm_step(oplus_step.want_hbm, oplus_step.begin);
	}
	WRITE_ONCE(oplus_last_hbm_err, ret);

	return ret;
}
EXPORT_SYMBOL_GPL(sm8250_ofp_post_kickoff_hbm);

int sm8250_ofp_dim_tx_done(struct drm_crtc *crtc, int status)
{
	unsigned long flags;
	bool requested;

	spin_lock_irqsave(&oplus_fod_state_lock, flags);
	requested = oplus_kernel_power_status == OPLUS_DISPLAY_POWER_ON &&
		    oplus_fod_want_hbm && oplus_fod_dim_active;
	spin_unlock_irqrestore(&oplus_fod_state_lock, flags);

	if (status || !requested) {
		int ret = status ?: -ECANCELED;

		WRITE_ONCE(oplus_fod_dim_applied, false);
		WRITE_ONCE(oplus_last_hbm_err, ret);
		return ret;
	}

	return oplus_ofp_commit_hbm(crtc, true, true, true, true);
}
EXPORT_SYMBOL_GPL(sm8250_ofp_dim_tx_done);

static int oplus_commit_crtc(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	struct drm_connector *conn = (desc && desc->get_connector) ? desc->get_connector(priv) : NULL;
	struct drm_device *dev;
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_state *state;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	int ret = -ENODEV;

	if (!conn || !conn->dev)
		return -ENODEV;
	dev = conn->dev;

	drm_modeset_acquire_init(&acquire_ctx, 0);
retry:
	ret = drm_modeset_lock(&dev->mode_config.connection_mutex, &acquire_ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&acquire_ctx);
		goto retry;
	}
	if (ret)
		goto out_fini;

	crtc = conn->state ? conn->state->crtc : NULL;
	if (!crtc) {
		ret = -ENODEV;
		goto out_drop;
	}

	state = drm_atomic_state_alloc(dev);
	if (!state) {
		ret = -ENOMEM;
		goto out_drop;
	}
	state->acquire_ctx = &acquire_ctx;

	crtc_state = drm_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		drm_atomic_state_put(state);
		if (ret == -EDEADLK) {
			drm_modeset_backoff(&acquire_ctx);
			goto retry;
		}
		goto out_drop;
	}

	if (!crtc_state->active || !crtc_state->enable) {
		ret = -ENODEV;
		drm_atomic_state_put(state);
		goto out_drop;
	}

	ret = drm_atomic_commit(state);
	drm_atomic_state_put(state);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&acquire_ctx);
		goto retry;
	}

out_drop:
	drm_modeset_drop_locks(&acquire_ctx);
out_fini:
	drm_modeset_acquire_fini(&acquire_ctx);
	return ret;
}

static void oplus_update_fod_state(bool dim_active, bool want_hbm)
{
	unsigned long flags;

	spin_lock_irqsave(&oplus_fod_state_lock, flags);
	WRITE_ONCE(oplus_fod_dim_active, dim_active);
	WRITE_ONCE(oplus_fod_want_hbm, want_hbm);
	spin_unlock_irqrestore(&oplus_fod_state_lock, flags);
}

static int oplus_apply_ofp_state_locked(bool commit_planes)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	bool want_dim = oplus_wants_dimlayer() || READ_ONCE(oplus_fp_pressed);
	bool want_hbm = want_dim || (READ_ONCE(oplus_hbm_mode) != 0);
	bool cur_dim = READ_ONCE(oplus_fod_dim_active);
	bool cur_hbm = oplus_is_hbm_active();
	bool prepared = (desc && desc->is_prepared) ? desc->is_prepared(priv) : false;
	ktime_t t0 = ktime_get();
	int ret = 0;

	if (!desc || !prepared) {
		if (!want_dim && (cur_dim || READ_ONCE(oplus_fod_want_hbm))) {
			oplus_update_fod_state(false, false);
			WRITE_ONCE(oplus_fod_dim_applied, false);
		}
		return (want_hbm || want_dim) ? -ENODEV : 0;
	}

	if (desc->sync_hbm_with_commit) {
		oplus_update_fod_state(want_dim, want_hbm);
		if (want_hbm != cur_hbm || want_dim != cur_dim || commit_planes) {
			WRITE_ONCE(oplus_last_hbm_err, 0);
			ret = oplus_commit_crtc();
			/* The caller needs the result of the second step */
			if (!ret && oplus_is_hbm_between())
				ret = oplus_commit_crtc();
			if (ret) {
				pr_warn("oplus_ofp: sync commit failed rc=%d want_hbm=%d want_dim=%d\n",
					ret, want_hbm, want_dim);
				oplus_update_fod_state(cur_dim, cur_hbm);
				return ret;
			}
			ret = READ_ONCE(oplus_last_hbm_err);
			if (ret) {
				if (want_dim && !READ_ONCE(oplus_fod_dim_applied)) {
					oplus_update_fod_state(false, oplus_is_hbm_active());
					/* A timed-out transfer may still latch the mask. */
					if (ret != -ENOSPC)
						oplus_commit_crtc();
				} else if (want_hbm && !oplus_is_hbm_active()) {
					oplus_update_fod_state(false, false);
					if (READ_ONCE(oplus_fod_dim_applied)) {
						oplus_commit_crtc();
						WRITE_ONCE(oplus_fod_dim_applied, false);
					}
				}
				return ret;
			}
		}
		return 0;
	}

	if (want_hbm && !cur_hbm) {
		oplus_wait_vblanks(1);
		if (desc->set_hbm) {
			mutex_lock(&oplus_hbm_hw_lock);
			ret = desc->set_hbm(priv, true);
			mutex_unlock(&oplus_hbm_hw_lock);
		}
		if (ret) {
			pr_err("oplus_ofp: HBM_ENTER failed rc=%d bl=%u dim=%d fp=%d\n",
			       ret, oplus_get_brightness(), want_dim,
			       READ_ONCE(oplus_fp_pressed));
			return ret;
		}
		if (want_dim && !cur_dim) {
			oplus_update_fod_state(true, want_hbm);
			ret = oplus_commit_crtc();
			commit_planes = false;
			if (ret || !READ_ONCE(oplus_fod_dim_applied)) {
				bool keep_hbm = READ_ONCE(oplus_hbm_mode) != 0;

				pr_warn("oplus_ofp: HBM_ENTER dim commit failed rc=%d applied=%d, rolling back\n",
					ret, READ_ONCE(oplus_fod_dim_applied));
				oplus_update_fod_state(false, keep_hbm);
				if (!keep_hbm && desc->set_hbm && oplus_is_hbm_active()) {
					mutex_lock(&oplus_hbm_hw_lock);
					desc->set_hbm(priv, false);
					mutex_unlock(&oplus_hbm_hw_lock);
				}
				return ret ? ret : -ENOSPC;
			}
		} else {
			oplus_update_fod_state(cur_dim, want_hbm);
		}
		pr_info("oplus_ofp: HBM_ENTER bl=%u alpha=%u dim=%d fp=%d dt=%lldus\n",
			oplus_get_brightness(), oplus_get_dim_alpha(),
			want_dim, READ_ONCE(oplus_fp_pressed),
			ktime_us_delta(ktime_get(), t0));
	} else if (!want_hbm && cur_hbm) {
		int hbm_ret = 0;

		if (desc->hbm_exit_wait_vblank)
			oplus_wait_vblanks(1);
		if (desc->set_hbm) {
			mutex_lock(&oplus_hbm_hw_lock);
			hbm_ret = desc->set_hbm(priv, false);
			if (!hbm_ret && READ_ONCE(oplus_seed_set) && desc->set_seed)
				desc->set_seed(priv, READ_ONCE(oplus_seed_mode));
			mutex_unlock(&oplus_hbm_hw_lock);
		}
		if (!want_dim && cur_dim) {
			oplus_update_fod_state(false, false);
			ret = oplus_commit_crtc();
			commit_planes = false;
		} else {
			oplus_update_fod_state(cur_dim, false);
		}
		pr_info("oplus_ofp: HBM_EXIT bl=%u dim=%d fp=%d rc=%d dt=%lldus\n",
			oplus_get_brightness(), want_dim,
			READ_ONCE(oplus_fp_pressed), hbm_ret ? hbm_ret : ret,
			ktime_us_delta(ktime_get(), t0));
		if (hbm_ret && !ret)
			ret = hbm_ret;
	} else if (want_dim != cur_dim) {
		oplus_update_fod_state(want_dim, want_hbm);
		ret = oplus_commit_crtc();
		commit_planes = false;
		if (ret)
			oplus_update_fod_state(cur_dim, want_hbm);
	}

	if (commit_planes) {
		int c_ret = oplus_commit_crtc();

		if (c_ret && !ret)
			ret = c_ret;
	}
	return ret;
}

static void oplus_ofp_update_work(struct work_struct *work)
{
	mutex_lock(&oplus_ofp_ctrl_lock);
	WRITE_ONCE(oplus_aod_hold, false);
	oplus_apply_ofp_state_locked(false);
	mutex_unlock(&oplus_ofp_ctrl_lock);
}
static DECLARE_DELAYED_WORK(oplus_ofp_work, oplus_ofp_update_work);

/* May be called from a commit, so the light has to wait for the work */
void oplus_display_brightness_changed(u32 old, u32 level)
{
	if (level)
		WRITE_ONCE(oplus_last_brightness, level);
	if (!old && level && READ_ONCE(oplus_dimlayer_hbm))
		mod_delayed_work(system_wq, &oplus_ofp_work, 0);
}
EXPORT_SYMBOL_GPL(oplus_display_brightness_changed);

/* Time for the display to turn on after the finger has left in the AOD */
#define OPLUS_AOD_HOLD_MS	400

static void oplus_ofp_set_dimlayer_hbm(unsigned int val)
{
	val = !!val;
	mutex_lock(&oplus_ofp_ctrl_lock);
	WRITE_ONCE(oplus_dimlayer_hbm, val);
	oplus_apply_ofp_state_locked(false);
	mutex_unlock(&oplus_ofp_ctrl_lock);
}

static void oplus_ofp_set_hbm_mode(unsigned int val)
{
	mutex_lock(&oplus_ofp_ctrl_lock);
	WRITE_ONCE(oplus_hbm_mode, val);
	oplus_apply_ofp_state_locked(false);
	mutex_unlock(&oplus_ofp_ctrl_lock);
}

static void oplus_ofp_set_fp_press(bool pressed)
{
	mutex_lock(&oplus_ofp_ctrl_lock);
	if (pressed) {
		unsigned long flags;
		int ret;
		bool hbm_ok, dim_ok;

		spin_lock_irqsave(&oplus_fod_state_lock, flags);
		WRITE_ONCE(oplus_fp_pressed, true);
		spin_unlock_irqrestore(&oplus_fod_state_lock, flags);
		ret = oplus_apply_ofp_state_locked(true);
		hbm_ok = oplus_is_hbm_active();
		dim_ok = READ_ONCE(oplus_fod_dim_applied);
		if (ret || !hbm_ok || !dim_ok) {
			pr_warn("oplus_ofp: withholding UI_READY (rc=%d hbm=%d dim_applied=%d)\n",
				ret, hbm_ok, dim_ok);
			mutex_unlock(&oplus_ofp_ctrl_lock);
			return;
		}
		oplus_wait_vblanks(1);

		mutex_lock(&oplus_disp_lock);
		if (!oplus_ui_ready_sent) {
			oplus_ui_ready_sent = true;
			mutex_unlock(&oplus_disp_lock);
			sm8250_ofp_notify(SM8250_OFP_UI_READY);
		} else {
			mutex_unlock(&oplus_disp_lock);
		}
	} else {
		mutex_lock(&oplus_disp_lock);
		if (oplus_ui_ready_sent) {
			oplus_ui_ready_sent = false;
			mutex_unlock(&oplus_disp_lock);
			sm8250_ofp_notify(SM8250_OFP_UI_DISAPPEAR);
		} else {
			mutex_unlock(&oplus_disp_lock);
		}
		{
			unsigned long flags;

			if (oplus_display_in_aod() && oplus_is_hbm_active()) {
				WRITE_ONCE(oplus_aod_hold, true);
				mod_delayed_work(system_wq, &oplus_ofp_work,
						 msecs_to_jiffies(OPLUS_AOD_HOLD_MS));
			}
			spin_lock_irqsave(&oplus_fod_state_lock, flags);
			WRITE_ONCE(oplus_fp_pressed, false);
			spin_unlock_irqrestore(&oplus_fod_state_lock, flags);
		}
		oplus_apply_ofp_state_locked(true);
	}
	mutex_unlock(&oplus_ofp_ctrl_lock);
}

static struct notifier_block oplus_ofp_aod_off_nb;

/*
 * Runs after the commit, so it can make a new one. At the end of the always-on
 * display the light has to come first, which also ends the low power mode of the
 * panel. Otherwise the normal brightness is visible in between.
 */
static int oplus_ofp_aod_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event != (nb == &oplus_ofp_aod_off_nb ? SM8250_OFP_AOD_OFF : SM8250_OFP_AOD_ON))
		return NOTIFY_OK;

	mutex_lock(&oplus_ofp_ctrl_lock);
	oplus_apply_ofp_state_locked(false);
	mutex_unlock(&oplus_ofp_ctrl_lock);

	return NOTIFY_OK;
}

/* Before and after the panel driver */
static struct notifier_block oplus_ofp_aod_off_nb = {
	.notifier_call = oplus_ofp_aod_notify,
	.priority = 1,
};

static struct notifier_block oplus_ofp_aod_on_nb = {
	.notifier_call = oplus_ofp_aod_notify,
	.priority = -1,
};

void oplus_display_set_power_status(int status)
{
	unsigned long flags;

	mutex_lock(&oplus_disp_lock);
	spin_lock_irqsave(&oplus_fod_state_lock, flags);
	oplus_kernel_power_status = status;
	if (status == OPLUS_DISPLAY_POWER_OFF) {
		WRITE_ONCE(oplus_fp_pressed, false);
		WRITE_ONCE(oplus_aod_hold, false);
		WRITE_ONCE(oplus_fod_dim_active, false);
		WRITE_ONCE(oplus_fod_want_hbm, false);
		WRITE_ONCE(oplus_fod_dim_applied, false);
		WRITE_ONCE(oplus_last_hbm_err, 0);
		spin_unlock_irqrestore(&oplus_fod_state_lock, flags);
		if (oplus_ui_ready_sent) {
			oplus_ui_ready_sent = false;
			mutex_unlock(&oplus_disp_lock);
			sm8250_ofp_notify(SM8250_OFP_UI_DISAPPEAR);
			sm8250_ofp_notify(SM8250_OFP_SCR_OFF);
			return;
		}
		mutex_unlock(&oplus_disp_lock);
		sm8250_ofp_notify(SM8250_OFP_SCR_OFF);
		return;
	}
	/* Called from a commit, whose frame then has the dim layer */
	if (status == OPLUS_DISPLAY_POWER_ON && oplus_wants_dimlayer()) {
		WRITE_ONCE(oplus_fod_dim_active, true);
		WRITE_ONCE(oplus_fod_want_hbm, true);
	}
	spin_unlock_irqrestore(&oplus_fod_state_lock, flags);
	mutex_unlock(&oplus_disp_lock);
	if (status == OPLUS_DISPLAY_POWER_ON)
		sm8250_ofp_notify(SM8250_OFP_SCR_ON);
}
EXPORT_SYMBOL_GPL(oplus_display_set_power_status);

static ssize_t power_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	int ks, rs;

	mutex_lock(&oplus_disp_lock);
	ks = oplus_kernel_power_status;
	rs = oplus_request_power_status;
	mutex_unlock(&oplus_disp_lock);
	return sysfs_emit(buf, "kernel power :%d   request power :%d\n", ks, rs);
}

static ssize_t power_status_store(struct kobject *kobj, struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 10, &val) || val < 0 || val > 6)
		return -EINVAL;
	mutex_lock(&oplus_disp_lock);
	oplus_request_power_status = val;
	mutex_unlock(&oplus_disp_lock);
	return count;
}

static ssize_t hbm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(oplus_hbm_mode));
}

static ssize_t hbm_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	oplus_ofp_set_hbm_mode(val);
	return count;
}

static ssize_t dimlayer_hbm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(oplus_dimlayer_hbm));
}

static ssize_t dimlayer_hbm_store(struct kobject *kobj, struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	oplus_ofp_set_dimlayer_hbm(val);
	return count;
}

static ssize_t notify_fppress_store(struct kobject *kobj, struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	oplus_ofp_set_fp_press(val != 0);
	return count;
}

static ssize_t notify_fppress_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(oplus_ui_ready_sent) ? 1 : 0);
}

#define OPLUS_DISP_U32_ATTR(_name, _var) \
static ssize_t _name##_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf) \
{ return sysfs_emit(buf, "%u\n", READ_ONCE(_var)); } \
static ssize_t _name##_store(struct kobject *kobj, struct kobj_attribute *attr, \
			     const char *buf, size_t count) \
{ unsigned int v; if (kstrtouint(buf, 10, &v)) return -EINVAL; WRITE_ONCE(_var, v); return count; } \
static struct kobj_attribute oplus_attr_##_name = __ATTR(_name, 0664, _name##_show, _name##_store)

static ssize_t max_brightness_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);

	return sysfs_emit(buf, "%u\n", desc ? desc->max_brightness : 2047U);
}

static ssize_t panel_pwr_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(oplus_kernel_power_status));
}

static ssize_t esd_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}

static ssize_t dim_alpha_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", oplus_get_dim_alpha());
}

static ssize_t dim_alpha_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(oplus_panel_alpha, val);
	return count;
}

static ssize_t dim_dc_alpha_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", oplus_get_dim_dc_alpha());
}

static struct kobj_attribute oplus_attr_power_status = __ATTR(power_status, 0664, power_status_show, power_status_store);
static struct kobj_attribute oplus_attr_hbm = __ATTR(hbm, 0664, hbm_show, hbm_store);
static struct kobj_attribute oplus_attr_dimlayer_hbm = __ATTR(dimlayer_hbm, 0664, dimlayer_hbm_show, dimlayer_hbm_store);
static struct kobj_attribute oplus_attr_notify_fppress = __ATTR(notify_fppress, 0664, notify_fppress_show, notify_fppress_store);
static struct kobj_attribute oplus_attr_dim_alpha = __ATTR(dim_alpha, 0664, dim_alpha_show, dim_alpha_store);
static struct kobj_attribute oplus_attr_dim_dc_alpha = __ATTR(dim_dc_alpha, 0664, dim_dc_alpha_show, dim_alpha_store);
static struct kobj_attribute oplus_attr_max_brightness = __ATTR(max_brightness, 0444, max_brightness_show, NULL);
static struct kobj_attribute oplus_attr_panel_pwr = __ATTR(panel_pwr, 0444, panel_pwr_show, NULL);
static struct kobj_attribute oplus_attr_esd_status = __ATTR(esd_status, 0444, esd_status_show, NULL);

OPLUS_DISP_U32_ATTR(dimlayer_bl_en, oplus_dimlayer_bl_en);
static int oplus_display_apply_seed_mode(u32 val)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	int ret = 0;

	WRITE_ONCE(oplus_seed_mode, val);
	WRITE_ONCE(oplus_seed_set, true);
	if (!desc || !desc->set_seed)
		return 0;
	mutex_lock(&oplus_hbm_hw_lock);
	if ((!desc->is_prepared || desc->is_prepared(priv)) && !oplus_is_hbm_active())
		ret = desc->set_seed(priv, val);
	mutex_unlock(&oplus_hbm_hw_lock);
	return ret;
}

static ssize_t seed_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{ return sysfs_emit(buf, "%u\n", READ_ONCE(oplus_seed_mode)); }

static ssize_t seed_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	oplus_display_apply_seed_mode(val);
	return count;
}

static struct kobj_attribute oplus_attr_seed = __ATTR(seed, 0664, seed_show, seed_store);
OPLUS_DISP_U32_ATTR(aod_light_mode_set, oplus_aod_light_mode);
OPLUS_DISP_U32_ATTR(shutdownflag, oplus_shutdownflag);
OPLUS_DISP_U32_ATTR(dc_real_backlight, oplus_dc_real_bl);

/* Set by the vendor framework if the panel disturbs the radio */
static unsigned int oplus_osc_clock;

static int oplus_display_set_osc_clock(unsigned int khz)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	int ret;

	if (!desc || !desc->set_osc_clock)
		return 0;
	ret = desc->set_osc_clock(READ_ONCE(g_panel_priv), khz);
	if (!ret)
		WRITE_ONCE(oplus_osc_clock, khz);
	return ret;
}

static ssize_t dynamic_osc_clock_show(struct kobject *kobj, struct kobj_attribute *attr,
				      char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(oplus_osc_clock));
}

static ssize_t dynamic_osc_clock_store(struct kobject *kobj, struct kobj_attribute *attr,
				       const char *buf, size_t count)
{
	unsigned int khz;
	int ret;

	if (kstrtouint(buf, 10, &khz))
		return -EINVAL;
	ret = oplus_display_set_osc_clock(khz);
	return ret ? ret : count;
}
static struct kobj_attribute oplus_attr_dynamic_osc_clock =
	__ATTR(dynamic_osc_clock, 0664, dynamic_osc_clock_show, dynamic_osc_clock_store);

/* Reads the serial number once and then keeps it. 0 if the display is off. */
static int oplus_display_get_serial(u64 *serial)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	static u64 cached;
	int i, ret;

	if (!desc || !desc->read_serial)
		return -EOPNOTSUPP;

	*serial = READ_ONCE(cached);
	if (*serial)
		return 0;

	for (i = 0; i < 10; i++) {
		if (i)
			msleep(20);
		ret = desc->read_serial(priv, serial);
		if (!ret) {
			WRITE_ONCE(cached, *serial);
			return 0;
		}
		*serial = 0;
		if (ret == -ENODEV)
			return 0;
	}

	return ret;
}

static ssize_t panel_serial_number_show(struct kobject *kobj, struct kobj_attribute *attr,
					char *buf)
{
	u64 serial;
	int ret = oplus_display_get_serial(&serial);

	if (ret || !serial)
		return ret;
	return sysfs_emit(buf, "Get panel serial number: %llx\n", serial);
}
static struct kobj_attribute oplus_attr_panel_serial_number = __ATTR_RO(panel_serial_number);

static struct attribute *oplus_disp_attrs[] = {
	&oplus_attr_power_status.attr, &oplus_attr_hbm.attr,
	&oplus_attr_dimlayer_hbm.attr, &oplus_attr_notify_fppress.attr,
	&oplus_attr_dim_alpha.attr, &oplus_attr_dim_dc_alpha.attr,
	&oplus_attr_dimlayer_bl_en.attr, &oplus_attr_max_brightness.attr,
	&oplus_attr_seed.attr, &oplus_attr_aod_light_mode_set.attr,
	&oplus_attr_panel_pwr.attr, &oplus_attr_esd_status.attr,
	&oplus_attr_shutdownflag.attr, &oplus_attr_dynamic_osc_clock.attr,
	&oplus_attr_dc_real_backlight.attr, &oplus_attr_panel_serial_number.attr, NULL,
};

struct oplus_panel_info_uapi {
	char version[32];
	char manufacture[32];
};

struct oplus_panel_name_uapi {
	char name[50];
};

struct oplus_panel_serial_uapi {
	char serial_number[40];
};

struct oplus_softiris_color_uapi {
	u32 color_vivid_status;
	u32 color_srgb_status;
	u32 color_softiris_status;
	u32 color_dual_panel_status;
	u32 color_dual_brightness_status;
	u32 color_oplus_calibrate_status;
	u32 color_samsung_status;
	u32 color_loading_status;
	u32 color_2nit_status;
	u32 color_nature_profession_status;
};

static int oplus_disp_open(struct inode *inode, struct file *filp)
{
	return 0;
}

static long oplus_disp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	void __user *argp = (void __user *)arg;
	unsigned int nr = _IOC_NR(cmd);
	u32 val = 0;

	if (_IOC_TYPE(cmd) != 'o')
		return -ENOTTY;

	switch (nr) {
	case 0x03:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		oplus_display_apply_seed_mode(val); return 0;
	case 0x04:
		val = READ_ONCE(oplus_seed_mode);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x08:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_aod_light_mode, val); return 0;
	case 0x09:
		val = READ_ONCE(oplus_aod_light_mode);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x0A:
		return 0;
	case 0x0B: case 0x2F: case 0x38:
		val = desc ? desc->max_brightness : 2047U;
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x0C: {
		struct oplus_panel_info_uapi info = {};
		strscpy(info.version, (desc && desc->version) ? desc->version : "unknown", sizeof(info.version));
		strscpy(info.manufacture, (desc && desc->manufacture) ? desc->manufacture : "unknown", sizeof(info.manufacture));
		return copy_to_user(argp, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case 0x0D:
		val = 0; return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x0E: {
		/* As in the vendor kernel, the text fills the 40 bytes without a NUL */
		char text[sizeof(struct oplus_panel_serial_uapi) + 8] = {};
		u64 serial;
		int ret = oplus_display_get_serial(&serial);

		if (ret)
			return ret == -EOPNOTSUPP ? -ENOTTY : ret;
		if (serial)
			scnprintf(text, sizeof(text), "Get panel serial number: %llx\n", serial);
		return copy_to_user(argp, text, sizeof(struct oplus_panel_serial_uapi)) ?
			-EFAULT : 0;
	}
	case 0x0F:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		oplus_ofp_set_hbm_mode(val); return 0;
	case 0x10:
		val = READ_ONCE(oplus_hbm_mode);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x11: case 0x13:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_panel_alpha, val); return 0;
	case 0x12:
		val = oplus_get_dim_alpha();
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x14:
		val = oplus_get_dim_dc_alpha();
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x17:
		val = desc ? desc->dsc_enabled : 1;
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x18:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		mutex_lock(&oplus_disp_lock); oplus_request_power_status = (int)val; mutex_unlock(&oplus_disp_lock);
		return 0;
	case 0x19:
		val = (u32)READ_ONCE(oplus_kernel_power_status);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x1B:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_closebl_flag, val); return 0;
	case 0x1C:
		val = READ_ONCE(oplus_closebl_flag);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x1F:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		oplus_ofp_set_dimlayer_hbm(val); return 0;
	case 0x20:
		val = READ_ONCE(oplus_dimlayer_hbm);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x21:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_dimlayer_bl_en, val); return 0;
	case 0x22:
		val = READ_ONCE(oplus_dimlayer_bl_en);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x27:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		return oplus_display_set_osc_clock(val);
	case 0x28:
		val = READ_ONCE(oplus_osc_clock);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x29:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		oplus_ofp_set_fp_press(val != 0); return 0;
	case 0x2A:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		if (desc && desc->set_brightness)
			desc->set_brightness(priv, min(val, desc->max_brightness));
		return 0;
	case 0x2B:
		val = oplus_get_brightness();
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x2C: case 0x59: case 0x5B:
		return 0;
	case 0x2D: case 0x5A: case 0x5C: case 0x69:
		val = 0; return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x37:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_dc_real_bl, val); return 0;
	case 0x3B:
		val = desc ? desc->bpp : 8;
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x3C: {
		struct oplus_panel_name_uapi pname = {};
		strscpy(pname.name, (desc && desc->panel_name) ? desc->panel_name : "unknown", sizeof(pname.name));
		return copy_to_user(argp, &pname, sizeof(pname)) ? -EFAULT : 0;
	}
	case 0x53: {
		struct oplus_softiris_color_uapi st = {};
		struct device_node *np = (desc && desc->get_of_node) ?
					 desc->get_of_node(priv) : NULL;
		size_t out_sz = min_t(size_t, _IOC_SIZE(cmd), sizeof(st));

		if (np) {
			st.color_vivid_status =
				of_property_read_bool(np, "oplus,color_vivid_status");
			st.color_srgb_status =
				of_property_read_bool(np, "oplus,color_srgb_status");
			st.color_softiris_status =
				of_property_read_bool(np, "oplus,color_softiris_status");
		}
		if (out_sz && copy_to_user(argp, &st, out_sz))
			return -EFAULT;
		return 0;
	}
	case 0x64:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_fp_type, val); return 0;
	case 0x65:
		val = READ_ONCE(oplus_fp_type);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0x70:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_hbm_max, val); return 0;
	case 0x71:
		val = READ_ONCE(oplus_hbm_max);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0xBC:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_shutdownflag, val); return 0;
	case 0xBD:
		if (copy_from_user(&val, argp, sizeof(val))) return -EFAULT;
		WRITE_ONCE(oplus_longrui_aod, val); return 0;
	case 0xBE:
		val = READ_ONCE(oplus_longrui_aod);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	case 0xBF:
		val = READ_ONCE(oplus_current_fps) ?: (desc ? desc->fps : 120);
		return copy_to_user(argp, &val, sizeof(val)) ? -EFAULT : 0;
	default:
		pr_debug("oplus_ofp: unhandled ioctl nr=%#x cmd=%#x\n", nr, cmd);
		return -ENOTTY;
	}
}

/* ColorOS picks its brightness config by the manufacture of the panel */
static int oplus_devinfo_lcd_show(struct seq_file *s, void *data)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);

	if (desc && desc->version)
		seq_printf(s, "Device version:\t\t%s\n", desc->version);
	if (desc && desc->manufacture)
		seq_printf(s, "Device manufacture:\t\t%s\n", desc->manufacture);
	return 0;
}

static void oplus_display_create_devinfo_lcd(void)
{
	struct proc_dir_entry *dir;

	if (oplus_devinfo_lcd)
		return;
	dir = oplus_devinfo_get_dir() ?: proc_mkdir("devinfo", NULL);
	if (dir)
		oplus_devinfo_lcd = proc_create_single("lcd", 0444, dir,
						       oplus_devinfo_lcd_show);
}

static const struct file_operations oplus_disp_fops = {
	.owner = THIS_MODULE,
	.open = oplus_disp_open,
	.unlocked_ioctl = oplus_disp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice oplus_disp_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "oplus_display",
	.mode = 0666,
	.fops = &oplus_disp_fops,
};

int oplus_display_register_panel(const struct oplus_display_panel_desc *desc, void *priv)
{
	int i;

	mutex_lock(&oplus_disp_lock);
	WRITE_ONCE(g_panel_priv, priv);
	WRITE_ONCE(g_panel_desc, desc);
	WRITE_ONCE(oplus_current_fps, desc ? desc->fps : 120);
	WRITE_ONCE(oplus_osc_clock, desc ? desc->osc_khz : 0);
	if (desc && desc->begin_hbm)
		oplus_step_init();

	oplus_display_create_devinfo_lcd();

	if (!oplus_disp_kobj) {
		struct kobject *kobj = kobject_create_and_add("oplus_display", kernel_kobj);
		if (kobj) {
			for (i = 0; oplus_disp_attrs[i]; i++) {
				if (!sysfs_create_file(kobj, oplus_disp_attrs[i]))
					sysfs_file_change_owner(kobj, oplus_disp_attrs[i]->name,
								KUIDT_INIT(1000), KGIDT_INIT(1003));
			}
			oplus_disp_kobj = kobj;
		}
	}

	if (!oplus_disp_misc_registered) {
		if (!misc_register(&oplus_disp_miscdev)) {
			oplus_disp_misc_registered = true;
			sm8250_ofp_register_client(&oplus_ofp_aod_off_nb);
			sm8250_ofp_register_client(&oplus_ofp_aod_on_nb);
		} else {
			pr_err("oplus_ofp: failed to register /dev/oplus_display\n");
		}
	}
	mutex_unlock(&oplus_disp_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(oplus_display_register_panel);

void oplus_display_unregister_panel(void *priv)
{
	mutex_lock(&oplus_disp_lock);
	if (g_panel_priv == priv) {
		WRITE_ONCE(g_panel_desc, NULL);
		WRITE_ONCE(g_panel_priv, NULL);
	}
	mutex_unlock(&oplus_disp_lock);
}
EXPORT_SYMBOL_GPL(oplus_display_unregister_panel);

bool oplus_display_supports_seamless_fps(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);

	return desc && desc->set_refresh_rate;
}
EXPORT_SYMBOL_GPL(oplus_display_supports_seamless_fps);

int oplus_display_set_refresh_rate(int vrefresh)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	int ret;

	if (!desc || !desc->set_refresh_rate)
		return -EOPNOTSUPP;

	ret = desc->set_refresh_rate(priv, vrefresh);
	if (!ret && vrefresh > 0)
		WRITE_ONCE(oplus_current_fps, (u32)vrefresh);
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_display_set_refresh_rate);

int oplus_display_get_dsc_slice(const struct drm_display_mode *mode,
				u16 *slice_width, u16 *slice_height)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);

	if (!mode || !slice_width || !slice_height)
		return -EINVAL;
	if (!desc || !desc->get_dsc_slice)
		return -EOPNOTSUPP;

	return desc->get_dsc_slice(priv, mode, slice_width, slice_height);
}
EXPORT_SYMBOL_GPL(oplus_display_get_dsc_slice);

bool oplus_display_is_softiris_supported(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	struct device_node *np;

	if (!desc || !desc->get_of_node)
		return false;
	np = desc->get_of_node(priv);
	return np && of_property_read_bool(np, "pxlw,soft-iris-enable");
}
EXPORT_SYMBOL_GPL(oplus_display_is_softiris_supported);

int oplus_display_post_first_frame(void)
{
	const struct oplus_display_panel_desc *desc = READ_ONCE(g_panel_desc);
	void *priv = READ_ONCE(g_panel_priv);
	int ret;

	if (!desc || !desc->post_first_frame)
		return 0;

	ret = desc->post_first_frame(priv);
	if (!ret && READ_ONCE(oplus_seed_set) && desc->set_seed) {
		mutex_lock(&oplus_hbm_hw_lock);
		if ((!desc->is_prepared || desc->is_prepared(priv)) && !oplus_is_hbm_active())
			desc->set_seed(priv, READ_ONCE(oplus_seed_mode));
		mutex_unlock(&oplus_hbm_hw_lock);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_display_post_first_frame);

static u16 g_boot_splash_height;

void oplus_display_set_boot_splash_height(u16 height)
{
	WRITE_ONCE(g_boot_splash_height, height);
}
EXPORT_SYMBOL_GPL(oplus_display_set_boot_splash_height);

u16 oplus_display_get_boot_splash_height(void)
{
	return READ_ONCE(g_boot_splash_height);
}
EXPORT_SYMBOL_GPL(oplus_display_get_boot_splash_height);

MODULE_DESCRIPTION("Shared OPLUS /dev/oplus_display and OFP HW dim-layer bridge");
MODULE_LICENSE("GPL");
