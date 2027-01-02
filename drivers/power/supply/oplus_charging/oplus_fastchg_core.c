// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO/OnePlus SM8250 2S Fast Charging Coordinator
 * and ColorOS 17 /sys/class/oplus_chg/ HAL Bridge for Linux 5.15.197.
 */
#include <linux/alarmtimer.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "oplus_fastchg.h"
#include "oplus_bms_api.h"

#define OPLUS_MONITOR_INTERVAL_MS		2000

bool oplus_enable_mp2650_ctrl = true;
module_param_named(enable_mp2650_ctrl, oplus_enable_mp2650_ctrl, bool, 0644);
MODULE_PARM_DESC(enable_mp2650_ctrl, "Enable MP2650 2S charger register control (default: 1)");

bool oplus_enable_svooc = true;
module_param_named(enable_svooc, oplus_enable_svooc, bool, 0644);
MODULE_PARM_DESC(enable_svooc, "Enable RK826 SuperVOOC/VOOC handshake (default: 1)");

int oplus_svooc_max_lvl = 15;
module_param_named(svooc_max_lvl, oplus_svooc_max_lvl, int, 0644);
MODULE_PARM_DESC(svooc_max_lvl, "Max RK826 current level index 1..15 (12=6.5A, 15=8A), above 12 only for high watt devices");

static unsigned int plc_timeout_ms;
module_param(plc_timeout_ms, uint, 0644);
MODULE_PARM_DESC(plc_timeout_ms, "PLC request timeout in ms (0 disables timeout)");

struct oplus_fastchg_state g_oplus_chg = {
	.plc.soc = OPLUS_PLC_SOC_MIN,
	.plc_status = OPLUS_PLC_STATUS_DISABLE,
	.mmi_charging_enable = true,
	.allow_i2c_reading = true,
	.limit_soc = 100,
	.recharge_soc = 95,
	.rechg_soc = 95,
};

static struct class *oplus_chg_class;
static struct device *oplus_dev_battery;
static struct device *oplus_dev_usb;
static struct device *oplus_dev_ac;
static struct device *oplus_dev_common;
static struct delayed_work oplus_monitor_work;
static struct alarm limit_alarm;
static struct wakeup_source *limit_ws;
static atomic_t oplus_unloading = ATOMIC_INIT(0);
static atomic_t oplus_suspending = ATOMIC_INIT(0);

/* ---------------- Power Supply Telemetry Reader ---------------- */
static int psy_read_int(struct power_supply *psy, enum power_supply_property prop, int *out)
{
	union power_supply_propval val = { 0 };
	int ret;

	if (!psy)
		return -ENODEV;
	ret = power_supply_get_property(psy, prop, &val);
	if (ret)
		return ret;
	*out = val.intval;
	return 0;
}

int oplus_chg_read_telemetry_ex(struct oplus_chg_telemetry *t, bool force_sync)
{
	struct oplus_bms_snapshot snap;
	struct power_supply *bms = NULL, *batt = NULL, *usb = NULL, *pc = NULL;
	int uv = 0, ua = 0, val = 0;
	int ret_v = -ENODEV, ret_t = -ENODEV, ret_soc = -ENODEV;
	int bms_rc;

	memset(t, 0, sizeof(*t));
	memset(&snap, 0, sizeof(snap));

	bms_rc = force_sync ? oplus_bms_sync_refresh(&snap) :
			      oplus_bms_poll_snapshot(&snap);
	if (!bms_rc && snap.valid) {
		t->bms_ts_ns = snap.timestamp_ns;
		t->soc = snap.soc;
		t->vpack_mv = snap.vpack_mv;
		t->cells_valid = snap.cells_valid;
		t->cell1_mv = snap.cell1_mv;
		t->cell2_mv = snap.cell2_mv;
		t->vcell_max_mv = snap.vcell_max_mv;
		t->vcell_min_mv = snap.vcell_min_mv;
		t->cell_diff_mv = snap.cell_diff_mv;
		t->vcell_mv = snap.vcell_max_mv;
		t->ibatt_ma = snap.ibatt_ma;
		t->temp_deci = snap.temp_deci;
		t->fcc_uah = snap.fcc_uah;
		t->rm_uah = snap.rm_uah;
		t->cycle_count = snap.cycle_count;
		ret_v = 0;
		ret_t = 0;
		ret_soc = 0;
	} else {
		bms = power_supply_get_by_name("bms");
		batt = power_supply_get_by_name("battery");
		ret_v = psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv);
		if (!ret_v) {
			if (uv > 0 && uv < 5000000)
				uv *= OPLUS_CELL_COUNT;
			t->vpack_mv = uv / 1000;
			t->vcell_mv = t->vpack_mv / OPLUS_CELL_COUNT;
			t->vcell_max_mv = t->vcell_mv;
			t->vcell_min_mv = t->vcell_mv;
		}
		ret_t = psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_TEMP, &t->temp_deci);
		ret_soc = psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_CAPACITY, &t->soc);

		if (!psy_read_int(bms, POWER_SUPPLY_PROP_CURRENT_NOW, &ua))
			t->ibatt_ma = -(ua / 1000);
		else if (!psy_read_int(batt, POWER_SUPPLY_PROP_CURRENT_NOW, &val))
			t->ibatt_ma = -val;

		psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_CHARGE_FULL, &t->fcc_uah);
		if (psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_CHARGE_COUNTER, &t->rm_uah))
			psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_CHARGE_NOW, &t->rm_uah);
		psy_read_int(bms ? bms : batt, POWER_SUPPLY_PROP_CYCLE_COUNT, &t->cycle_count);
	}

	if (!batt)
		batt = power_supply_get_by_name("battery");
	usb = power_supply_get_by_name("usb");
	pc = power_supply_get_by_name("pc_port");

	if (!psy_read_int(batt, POWER_SUPPLY_PROP_STATUS, &val))
		t->batt_status = val;

	if (usb) {
		psy_read_int(usb, POWER_SUPPLY_PROP_ONLINE, &t->usb_online);
		psy_read_int(usb, POWER_SUPPLY_PROP_PRESENT, &t->usb_present);
		psy_read_int(usb, POWER_SUPPLY_PROP_TYPE, &t->usb_type);
		if (!psy_read_int(usb, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv))
			t->usb_vbus_mv = uv / 1000;
		if (!psy_read_int(usb, POWER_SUPPLY_PROP_CURRENT_NOW, &ua))
			t->usb_ibus_ma = ua / 1000;
	}
	if (pc)
		psy_read_int(pc, POWER_SUPPLY_PROP_ONLINE, &t->pc_port_online);

	if (t->pc_port_online && t->usb_type == POWER_SUPPLY_TYPE_USB &&
	    !psy_read_int(usb, POWER_SUPPLY_PROP_USB_TYPE, &val) &&
	    val == POWER_SUPPLY_USB_TYPE_PD &&
	    !psy_read_int(usb, POWER_SUPPLY_PROP_CURRENT_MAX, &val))
		t->pd_usb_icl_ma = min(val / 1000, OPLUS_ICL_CDP_MA);

	if (bms)
		power_supply_put(bms);
	if (batt)
		power_supply_put(batt);
	if (usb)
		power_supply_put(usb);
	if (pc)
		power_supply_put(pc);

	t->valid = (!ret_v && !ret_t && !ret_soc &&
		    t->vpack_mv >= OPLUS_VPACK_MIN_PLAUSIBLE_MV &&
		    t->vpack_mv <= OPLUS_VPACK_MAX_PLAUSIBLE_MV &&
		    t->temp_deci >= OPLUS_TEMP_MIN_PLAUSIBLE_DECI &&
		    t->temp_deci <= OPLUS_TEMP_MAX_PLAUSIBLE_DECI);

	return t->valid ? 0 : -EIO;
}

int oplus_chg_read_telemetry(struct oplus_chg_telemetry *t)
{
	return oplus_chg_read_telemetry_ex(t, false);
}

void oplus_chg_notify_hal_uevent(void)
{
	if (oplus_dev_battery)
		kobject_uevent(&oplus_dev_battery->kobj, KOBJ_CHANGE);
	if (oplus_dev_usb)
		kobject_uevent(&oplus_dev_usb->kobj, KOBJ_CHANGE);
	if (oplus_dev_common)
		kobject_uevent(&oplus_dev_common->kobj, KOBJ_CHANGE);
}

void oplus_chg_notify_psy_changed(void)
{
	struct power_supply *psy;

	oplus_psy_bridge_kick_refresh();
	psy = power_supply_get_by_name("usb");
	if (psy) {
		power_supply_changed(psy);
		power_supply_put(psy);
	}
	psy = power_supply_get_by_name("battery");
	if (psy) {
		power_supply_changed(psy);
		power_supply_put(psy);
	}
}

void oplus_chg_kick_monitor_now(void)
{
	if (atomic_read(&oplus_unloading) || atomic_read(&oplus_suspending))
		return;
	mod_delayed_work(system_freezable_wq, &oplus_monitor_work, msecs_to_jiffies(100));
}

void oplus_chg_kick_monitor_immediate(void)
{
	if (atomic_read(&oplus_unloading) || atomic_read(&oplus_suspending))
		return;
	mod_delayed_work(system_freezable_wq, &oplus_monitor_work, 0);
}

void oplus_chg_sync_bms_state(void)
{
	int vbus_mv = 0;

	if (g_oplus_chg.mp2650_ready) {
		int v = oplus_mp2650_get_vbus_mv();

		if (v > 0)
			vbus_mv = v;
	}
	if (!vbus_mv)
		vbus_mv = g_oplus_chg.telem.usb_vbus_mv;
	oplus_bms_set_fastchg_state(g_oplus_chg.sv_active ||
				    g_oplus_chg.sv_ing ||
				    g_oplus_chg.sv_transition_keep,
				    vbus_mv);
}

/* The monitor and RK826 may consume the same cached measurement. */
void oplus_chg_eval_limit_locked(const struct oplus_chg_telemetry *t)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;

	lockdep_assert_held(&chg->lock);
	if (!chg->limit_enabled || chg->limit_soc >= 100) {
		chg->limit_samples = 0;
		WRITE_ONCE(chg->limit_cutoff, false);
		return;
	}
	if (!t->valid || !t->bms_ts_ns || t->bms_ts_ns < chg->limit_sample_ns)
		return;

	if (t->soc < chg->limit_soc) {
		chg->limit_samples = 0;
		if (t->soc < chg->recharge_soc)
			WRITE_ONCE(chg->limit_cutoff, false);
	} else if (t->soc > chg->limit_soc || chg->limit_force || chg->sv_active) {
		WRITE_ONCE(chg->limit_cutoff, true);
	} else if (!chg->limit_cutoff && t->bms_ts_ns != chg->limit_sample_ns &&
		   ++chg->limit_samples >= 3) {
		WRITE_ONCE(chg->limit_cutoff, true);
	}
	chg->limit_sample_ns = t->bms_ts_ns;
}

/* The compatibility battery supply may return defaults without a gauge. */
static bool oplus_plc_sample_valid(const struct oplus_chg_telemetry *t)
{
	return t->valid && t->bms_ts_ns &&
	       ktime_get_boottime_ns() - t->bms_ts_ns <=
			2ULL * OPLUS_MONITOR_INTERVAL_MS * NSEC_PER_MSEC;
}

static bool oplus_chg_held(u64 *since, bool cond, u64 now, unsigned int secs)
{
	if (!cond) {
		*since = 0;
		return false;
	}
	if (!*since)
		*since = now;

	return now - *since >= (u64)secs * NSEC_PER_SEC;
}

/*
 * The termination of the charger chip is off, as it also counts the current of
 * the system. Without this the battery would stay at the float voltage for as
 * long as the charger is connected.
 */
static void oplus_chg_eval_full_locked(const struct oplus_chg_telemetry *t)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	bool warm = t->temp_deci >= OPLUS_TEMP_WARM_DECI;
	int vfloat = warm ? OPLUS_VFLOAT_WARM_MV : OPLUS_VFLOAT_NORMAL_MV;
	int vfull = warm ? OPLUS_VFULL_WARM_MV : OPLUS_VFULL_NORMAL_MV;
	u64 now = t->bms_ts_ns, last = chg->full_sample_ns;
	bool taper, full;
	int vrechg;

	lockdep_assert_held(&chg->lock);
	if (chg->otg_active || chg->sv_active || chg->sv_ing ||
	    (!t->usb_present && !chg->sv_transition_keep)) {
		WRITE_ONCE(chg->batt_full, false);
		WRITE_ONCE(chg->chg_overtime, false);
		chg->full_sample_ns = 0;
		chg->full_since_ns = 0;
		chg->rechg_since_ns = 0;
		chg->chg_time_ns = 0;
		return;
	}
	if (!oplus_plc_sample_valid(t) || now <= last)
		return;
	chg->full_sample_ns = now;

	if (chg->batt_full) {
		vrechg = vfloat - (t->temp_deci < OPLUS_TEMP_LITTLE_COLD_DECI ?
				   OPLUS_RECHG_COOL_MV : OPLUS_RECHG_MV);
		if (oplus_chg_held(&chg->rechg_since_ns, t->vcell_mv <= vrechg, now,
				   OPLUS_RECHG_SECS)) {
			pr_info("oplus_fastchg: charge again at %d mV\n", t->vcell_mv);
			WRITE_ONCE(chg->batt_full, false);
			chg->full_since_ns = 0;
		}
		return;
	}

	/* Also not the time after a pause, e.g. with a hot battery */
	if (!chg->mp2650_ready || !chg->mp2650_chg_enabled) {
		chg->full_since_ns = 0;
		return;
	}
	if (last)
		chg->chg_time_ns += now - last;
	if (!chg->chg_overtime &&
	    chg->chg_time_ns >= (u64)OPLUS_CHG_MAX_SECS * NSEC_PER_SEC) {
		pr_warn("oplus_fastchg: not full after %d hours, stop\n",
			OPLUS_CHG_MAX_SECS / 3600);
		WRITE_ONCE(chg->chg_overtime, true);
	}

	taper = t->vcell_mv > vfull && t->ibatt_ma <= OPLUS_ITERM_MA;
	full = t->vcell_mv >= vfloat + OPLUS_VFULL_OVER_MV;
	if (oplus_chg_held(&chg->full_since_ns, taper || full, now,
			   full || t->ibatt_ma > 0 ? OPLUS_FULL_SECS : OPLUS_FULL_IDLE_SECS)) {
		pr_info("oplus_fastchg: full at %d mV %d mA soc %d\n",
			t->vcell_mv, t->ibatt_ma, t->soc);
		WRITE_ONCE(chg->batt_full, true);
		chg->rechg_since_ns = 0;
		chg->chg_time_ns = 0;
	}
}

static void oplus_chg_eval_plc_locked(const struct oplus_chg_telemetry *t)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	unsigned int timeout = READ_ONCE(plc_timeout_ms);
	bool online, expired;

	lockdep_assert_held(&chg->lock);
	online = !chg->otg_active && (t->usb_present || chg->sv_active ||
				      chg->sv_transition_keep);
	expired = timeout && time_after_eq(jiffies, chg->plc_last_feed +
					    msecs_to_jiffies(timeout));
	chg->plc_status = oplus_plc_status(&chg->plc, online, oplus_plc_sample_valid(t),
					   t->soc, chg->plc_bypass_active, expired);
	WRITE_ONCE(chg->plc_bypass_active, chg->plc_status == OPLUS_PLC_STATUS_ENABLE);
}

/* ---------------- JEITA / Thermal / 2S Safety Policy ---------------- */
static int oplus_bypass_icl(const struct oplus_chg_telemetry *t, int target)
{
	int budget;

	if (!oplus_plc_sample_valid(t) || !t->usb_online || t->pc_port_online ||
	    g_oplus_chg.sv_active ||
	    g_oplus_chg.sv_transition_keep ||
	    (t->usb_type != POWER_SUPPLY_TYPE_USB_PD &&
	     t->usb_type != POWER_SUPPLY_TYPE_USB_DCP))
		return target;

	budget = oplus_psy_bridge_bypass_icl_ma();
	if (budget <= 0)
		return target;

	if (t->usb_type == POWER_SUPPLY_TYPE_USB_PD &&
	    t->temp_deci >= OPLUS_TEMP_COOL_DECI &&
	    t->temp_deci < OPLUS_TEMP_WARM_DECI &&
	    g_oplus_chg.normal_cool_down <= 0 && g_oplus_chg.cool_down <= 0)
		target = OPLUS_ICL_BYPASS_MAX_MA;

	return min(target, budget);
}

static void oplus_apply_mp2650_policy(const struct oplus_chg_telemetry *t)
{
	int target_vfloat = OPLUS_VFLOAT_NORMAL_MV;
	int target_fcc = OPLUS_FCC_NORMAL_5V_MA;
	int target_icl = OPLUS_ICL_SDP_MA;
	int pd_icl_ma = 0;
	int pd_cap_ma = 0;
	bool allow_chg = true;
	bool is_hv_pd = false;
	bool has_tcpm_pd = false;
	int notify = 0;

	if (!g_oplus_chg.mp2650_ready)
		return;

	/* Do not fight MP2650 while 2S OTG 5V boost is active */
	if (g_oplus_chg.otg_active)
		return;

	oplus_mp2650_kick_wdt();

	/* The MCU owns the handshake input limit and direct-charge suspend. */
	if (g_oplus_chg.sv_active &&
	    (!g_oplus_chg.sv_ing || g_oplus_chg.protocol_type == OPLUS_CHG_SUBTYPE_SVOOC))
		return;

	if (!t->valid) {
		/* Fail-safe on stale/implausible gauge telemetry */
		oplus_mp2650_set_icl_ma(OPLUS_ICL_SDP_MA);
		oplus_mp2650_set_fcc_ma(300);
		oplus_mp2650_enable_charging(false);
		g_oplus_chg.notify_code = BIT(5);
		return;
	}

	/* Hard thermal & voltage cutoffs */
	if (t->temp_deci < OPLUS_TEMP_MIN_CHARGE_DECI) {
		allow_chg = false;
		notify |= BIT(3); /* cold */
	} else if (t->temp_deci > OPLUS_TEMP_MAX_CHARGE_DECI) {
		allow_chg = false;
		notify |= BIT(4); /* hot */
	}

	if (t->vpack_mv >= OPLUS_VPACK_HARD_OVP_MV ||
	    (t->cells_valid &&
	     (t->vcell_max_mv >= OPLUS_VCELL_HARD_OVP_MV ||
	      t->cell_diff_mv >= OPLUS_VCELL_MAX_DIFF_MV))) {
		allow_chg = false;
		notify |= BIT(2); /* bat_ovp / cell_imbalance */
	}

	if (!oplus_chg_enabled())
		allow_chg = false;

	if (g_oplus_chg.limit_cutoff || g_oplus_chg.plc_bypass_active)
		allow_chg = false;

	/* The system goes on with the input */
	if (g_oplus_chg.batt_full || g_oplus_chg.chg_overtime)
		allow_chg = false;

	g_oplus_chg.notify_code = notify;

	if (!t->usb_present) {
		/* Preserve state during active SVOOC or 3s 10V->5V transition hold */
		if (g_oplus_chg.sv_active || g_oplus_chg.sv_transition_keep)
			return;
		g_oplus_chg.adapter_power_mw = 0;
		g_oplus_chg.ui_power_mw = 0;
		g_oplus_chg.protocol_type = OPLUS_CHG_SUBTYPE_DEFAULT;
		g_oplus_chg.fast_chg_type = OPLUS_CHG_SUBTYPE_DEFAULT;
		oplus_mp2650_set_icl_ma(OPLUS_ICL_SDP_MA);
		if (!allow_chg)
			oplus_mp2650_enable_charging(false);
		oplus_mp2650_suspend_charger(false);
		return;
	}

	/* Draw nothing through a hot connector, the system runs from the battery */
	if (g_oplus_chg.usb_port_hot) {
		oplus_mp2650_enable_charging(false);
		oplus_mp2650_suspend_charger(true);
		return;
	}

	is_hv_pd = (t->usb_type == POWER_SUPPLY_TYPE_USB_PD && t->usb_vbus_mv >= 7500);

	/* JEITA float voltage & FCC table (SM8250 2S DT) */
	if (t->temp_deci < OPLUS_TEMP_COLD_DECI) {
		target_vfloat = OPLUS_VFLOAT_COLD_MV;
		target_fcc = OPLUS_FCC_COLD_MA;
	} else if (t->temp_deci < OPLUS_TEMP_COOL_DECI) {
		target_vfloat = OPLUS_VFLOAT_NORMAL_MV;
		target_fcc = is_hv_pd ? OPLUS_FCC_PD_COOL_MA : OPLUS_FCC_NORMAL_5V_MA;
	} else if (t->temp_deci < OPLUS_TEMP_WARM_DECI) {
		target_vfloat = OPLUS_VFLOAT_NORMAL_MV;
		target_fcc = is_hv_pd ? OPLUS_FCC_PD_NORMAL_MA : OPLUS_FCC_NORMAL_5V_MA;
	} else {
		target_vfloat = OPLUS_VFLOAT_WARM_MV;
		target_fcc = OPLUS_FCC_WARM_MA;
	}

	/* Input current limit based on verified source type */
	if (t->pd_usb_icl_ma > 0)
		target_icl = t->pd_usb_icl_ma;
	else if (t->pc_port_online || t->usb_type == POWER_SUPPLY_TYPE_USB)
		target_icl = OPLUS_ICL_SDP_MA;
	else if (t->usb_type == POWER_SUPPLY_TYPE_USB_CDP)
		target_icl = OPLUS_ICL_CDP_MA;
	else if (is_hv_pd)
		target_icl = OPLUS_ICL_PD_9V_MA;
	else if (t->usb_type == POWER_SUPPLY_TYPE_USB_DCP ||
		 t->usb_type == POWER_SUPPLY_TYPE_USB_PD)
		target_icl = OPLUS_ICL_DCP_MA;

	/* Honor ColorOS thermal cool_down */
	if (g_oplus_chg.normal_cool_down > 0)
		target_fcc = min(target_fcc, max(300, target_fcc - g_oplus_chg.normal_cool_down * 200));

	if (t->usb_type == POWER_SUPPLY_TYPE_USB_PD &&
	    oplus_psy_bridge_get_tcpm_pd_icl_ma(&pd_icl_ma)) {
		has_tcpm_pd = true;
		pd_cap_ma = pd_icl_ma > 0 ? pd_icl_ma : OPLUS_ICL_SDP_MA;
	}

	/* Update non-VOOC HAL state (preserve latched VOOC/SVOOC info per 4.19 until real unplug) */
	if (!g_oplus_chg.sv_active && !g_oplus_chg.sv_to_normal &&
	    !g_oplus_chg.sv_to_warm && !g_oplus_chg.sv_dummy_started) {
		if (is_hv_pd) {
			int eff_icl = has_tcpm_pd ?
				      min(OPLUS_ICL_PD_9V_MA, pd_cap_ma) :
				      OPLUS_ICL_PD_9V_MA;
			int pd_power_mw = eff_icl * 9;

			g_oplus_chg.protocol_type = OPLUS_CHG_SUBTYPE_PD;
			g_oplus_chg.fast_chg_type = OPLUS_CHG_SUBTYPE_PD;
			g_oplus_chg.adapter_power_mw = pd_power_mw;
			g_oplus_chg.ui_power_mw = pd_power_mw;
		} else if (t->usb_type == POWER_SUPPLY_TYPE_USB_DCP ||
			   t->usb_type == POWER_SUPPLY_TYPE_USB_PD) {
			int eff_icl = has_tcpm_pd ?
				      min(OPLUS_ICL_DCP_MA, pd_cap_ma) :
				      OPLUS_ICL_DCP_MA;

			g_oplus_chg.protocol_type = OPLUS_CHG_SUBTYPE_DEFAULT;
			g_oplus_chg.fast_chg_type = OPLUS_CHG_SUBTYPE_DEFAULT;
			g_oplus_chg.adapter_power_mw = eff_icl * 5;
			g_oplus_chg.ui_power_mw = 0;
		} else {
			g_oplus_chg.protocol_type = OPLUS_CHG_SUBTYPE_DEFAULT;
			g_oplus_chg.fast_chg_type = OPLUS_CHG_SUBTYPE_DEFAULT;
			g_oplus_chg.adapter_power_mw = 2500;
			g_oplus_chg.ui_power_mw = 0;
		}
	}

	/* Only grant extra system headroom after CHG_EN is cleared. */
	if (!allow_chg) {
		if (oplus_mp2650_enable_charging(false)) {
			oplus_mp2650_set_icl_ma(OPLUS_ICL_SDP_MA);
			return;
		}
		if (!notify && oplus_chg_enabled() &&
		    (g_oplus_chg.plc_bypass_active || g_oplus_chg.limit_cutoff))
			target_icl = oplus_bypass_icl(t, target_icl);
	}

	/* Respect the live TCPM PD contract during ordinary PD charging. */
	if (has_tcpm_pd)
		target_icl = min(target_icl, pd_cap_ma);

	oplus_mp2650_set_vfloat_mv(target_vfloat);
	/* Do not resume pack charging with a stale bypass input limit. */
	if (oplus_mp2650_set_icl_ma(target_icl))
		return;
	oplus_mp2650_set_fcc_ma(target_fcc);
	oplus_mp2650_suspend_charger(false);
	if (allow_chg)
		oplus_mp2650_enable_charging(true);
}

/* Dirt or moisture in the connector can heat it up a lot */
static bool oplus_port_too_hot(int temp, int last, int batt)
{
	int limit = batt > OPLUS_PORT_BATT_HOT ? batt + OPLUS_PORT_BATT_GAP :
						 OPLUS_PORT_TEMP_MAX;

	/* Outside of this the sensor is not connected, or there is no danger */
	if (temp < OPLUS_PORT_TEMP_VALID_MIN || temp >= OPLUS_PORT_TEMP_VALID_MAX)
		return false;
	if (temp >= limit)
		return true;

	return last > 0 && temp - batt >= OPLUS_PORT_RISE_GAP &&
	       temp - last >= OPLUS_PORT_RISE;
}

static void oplus_check_port_temp(const struct oplus_chg_telemetry *t)
{
	static int last[OPLUS_PORT_SENSORS];
	bool present = t->usb_present || READ_ONCE(g_oplus_chg.sv_active) ||
		       READ_ONCE(g_oplus_chg.sv_transition_keep);
	int batt = t->valid ? t->temp_deci / 10 : 25;
	int i, j, temp, hottest = 0;

	if (!present && !g_oplus_chg.usb_port_hot) {
		memset(last, 0, sizeof(last));
		return;
	}

	for (i = 0; i < OPLUS_PORT_SENSORS; i++) {
		/* Trust only a value that stays */
		for (j = 0; j < 3; j++) {
			temp = oplus_mp2650_get_port_temp(i);
			if (temp < 0 || !oplus_port_too_hot(temp, last[i], batt))
				break;
			usleep_range(10000, 11000);
		}
		if (j == 3 && present && !g_oplus_chg.usb_port_hot) {
			pr_err("oplus_fastchg: USB port sensor %d at %d C, battery %d C, charging stopped\n",
			       i, temp, batt);
			WRITE_ONCE(g_oplus_chg.usb_port_hot, true);
		}
		if (temp >= 0) {
			last[i] = temp;
			if (temp < OPLUS_PORT_TEMP_VALID_MAX)
				hottest = max(hottest, temp);
		}
	}

	/* Stay off until the cable has been removed and the port is cool again */
	if (g_oplus_chg.usb_port_hot && !present && hottest < OPLUS_PORT_TEMP_RECOVER) {
		pr_info("oplus_fastchg: USB port at %d C, charging allowed again\n", hottest);
		WRITE_ONCE(g_oplus_chg.usb_port_hot, false);
	}
}

static void oplus_decimal_reset(void);

static void oplus_monitor_work_fn(struct work_struct *work)
{
	struct oplus_chg_telemetry t;
	int prev_proto, prev_plc, prev_power, prev_ui_power;
	bool prev_cutoff, prev_hot, prev_full, plc_changed;

	if (atomic_read(&oplus_unloading) || atomic_read(&oplus_suspending))
		return;

	/*
	 * oplus_bq28z610_bms enforces zero-blocking allow_reading cache gating
	 * internally, so monitor work can safely read cached telemetry even
	 * during the RK826 private SVOOC window without touching i2c-3.
	 */
	oplus_chg_read_telemetry_ex(&t, false);
	prev_hot = READ_ONCE(g_oplus_chg.usb_port_hot);
	oplus_check_port_temp(&t);
	mutex_lock(&g_oplus_chg.lock);
	prev_proto = g_oplus_chg.protocol_type;
	prev_plc = g_oplus_chg.plc_status;
	prev_power = g_oplus_chg.adapter_power_mw;
	prev_ui_power = g_oplus_chg.ui_power_mw;
	prev_cutoff = g_oplus_chg.limit_cutoff;
	prev_full = g_oplus_chg.batt_full;
	if (t.bms_ts_ns && t.bms_ts_ns < g_oplus_chg.telem.bms_ts_ns)
		t = g_oplus_chg.telem;
	oplus_chg_eval_limit_locked(&t);
	oplus_chg_eval_plc_locked(&t);
	oplus_chg_eval_full_locked(&t);
	g_oplus_chg.telem = t;
	oplus_apply_mp2650_policy(&t);
	plc_changed = prev_plc != g_oplus_chg.plc_status;
	mutex_unlock(&g_oplus_chg.lock);

	/* Start again with the next charger */
	if (!t.usb_online && !READ_ONCE(g_oplus_chg.sv_transition_keep))
		oplus_decimal_reset();

	oplus_rk826_evaluate_switch(&t);
	oplus_chg_sync_bms_state();

	if (plc_changed || prev_cutoff != READ_ONCE(g_oplus_chg.limit_cutoff) ||
	    prev_hot != READ_ONCE(g_oplus_chg.usb_port_hot) ||
	    prev_full != READ_ONCE(g_oplus_chg.batt_full))
		oplus_chg_notify_psy_changed();
	if (plc_changed || prev_proto != g_oplus_chg.protocol_type ||
	    prev_power != g_oplus_chg.adapter_power_mw ||
	    prev_ui_power != g_oplus_chg.ui_power_mw)
		oplus_chg_notify_hal_uevent();

	if (!atomic_read(&oplus_unloading) && !atomic_read(&oplus_suspending))
		queue_delayed_work(system_freezable_wq, &oplus_monitor_work,
				   msecs_to_jiffies(OPLUS_MONITOR_INTERVAL_MS));
}

/* No I2C in the alarm callback. PM_POST_SUSPEND restarts the monitor. */
static void oplus_limit_alarm_fn(struct alarm *alarm, ktime_t now)
{
	if (limit_ws)
		__pm_wakeup_event(limit_ws, 1500);
}

static void oplus_arm_limit_alarm(void)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	int seconds;

	mutex_lock(&chg->lock);
	if (((chg->limit_enabled && chg->limit_soc < 100) || chg->plc.enabled) &&
	    chg->telem.usb_present && !chg->otg_active) {
		/* Poll less often while waiting for the pack to discharge. */
		seconds = chg->limit_cutoff && !chg->plc.enabled ? 120 : 20;
		alarm_start_relative(&limit_alarm, ktime_set(seconds, 0));
	} else if (chg->telem.usb_present && !chg->otg_active) {
		/* To see when the battery is full, later if it has to charge again */
		seconds = chg->mp2650_chg_enabled ? 60 : 600;
		alarm_start_relative(&limit_alarm, ktime_set(seconds, 0));
	}
	mutex_unlock(&chg->lock);
}

static int oplus_fastchg_pm_notify(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		atomic_set(&oplus_suspending, 1);
		smp_wmb();
		cancel_delayed_work_sync(&oplus_monitor_work);
		if (action == PM_SUSPEND_PREPARE)
			oplus_arm_limit_alarm();
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		alarm_cancel(&limit_alarm);
		atomic_set(&oplus_suspending, 0);
		smp_wmb();
		if (!atomic_read(&oplus_unloading))
			mod_delayed_work(system_freezable_wq, &oplus_monitor_work,
					 msecs_to_jiffies(200));
		break;
	default:
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block oplus_fastchg_pm_nb = {
	.notifier_call = oplus_fastchg_pm_notify,
};

static bool oplus_live_online(bool *ac_online)
{
	bool usb_on, pc_on;
	int psy_type;
	bool hold = READ_ONCE(g_oplus_chg.sv_transition_keep);

	if (READ_ONCE(g_oplus_chg.otg_active)) {
		if (ac_online)
			*ac_online = false;
		return false;
	}

	if (!oplus_psy_bridge_get_online_state(&usb_on, &pc_on, &psy_type)) {
		usb_on = READ_ONCE(g_oplus_chg.telem.usb_online);
		pc_on = READ_ONCE(g_oplus_chg.telem.pc_port_online);
		psy_type = READ_ONCE(g_oplus_chg.telem.usb_type);
	}

	if (ac_online)
		*ac_online = hold ||
			     (usb_on && !pc_on &&
			      psy_type != POWER_SUPPLY_TYPE_USB);
	return hold || usb_on || pc_on;
}

/* ---------------- /sys/class/oplus_chg/battery ---------------- */
static ssize_t charge_technology_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	int proj = g_oplus_chg.vooc_project ? g_oplus_chg.vooc_project : OPLUS_VOOC_PROJECT_65W_2S;

	return sysfs_emit(buf, "%d\n", proj);
}
static DEVICE_ATTR_RO(charge_technology);

static ssize_t fast_charge_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	bool online = false;
	bool vooc_keep = (g_oplus_chg.sv_to_normal || g_oplus_chg.sv_to_warm ||
			  g_oplus_chg.sv_dummy_started) &&
			 (g_oplus_chg.telem.batt_status != POWER_SUPPLY_STATUS_FULL);
	int fast;

	oplus_live_online(&online);
	fast = (online &&
		(g_oplus_chg.sv_ing || g_oplus_chg.sv_active || vooc_keep ||
		 g_oplus_chg.protocol_type == OPLUS_CHG_SUBTYPE_PD)) ? 1 : 0;
	return sysfs_emit(buf, "%d\n", fast);
}
static DEVICE_ATTR_RO(fast_charge);

static ssize_t voocchg_ing_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.sv_ing ? 1 : 0);
}
static DEVICE_ATTR_RO(voocchg_ing);

static ssize_t ppschg_ing_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(ppschg_ing);

static ssize_t ppschg_power_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(ppschg_power);

static ssize_t authenticate_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	/* OPLUS distinguishes pack presence/NTC from the HMAC result. */
	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.temp_deci != -400 &&
			  (!snap.cells_valid || snap.cell_diff_mv < OPLUS_VCELL_MAX_DIFF_MV));
}
static DEVICE_ATTR_RO(authenticate);

static ssize_t gauge_vbat_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.vcell_mv);
}
static DEVICE_ATTR_RO(gauge_vbat);

static ssize_t chip_soc_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.soc);
}
static DEVICE_ATTR_RO(chip_soc);

static ssize_t battery_soh_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid || snap.soh < 0)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.soh);
}
static DEVICE_ATTR_RO(battery_soh);

static ssize_t battery_qmax_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid ||
	    snap.qmax1 < 0 || snap.qmax2 < 0)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.qmax1 + snap.qmax2);
}
static DEVICE_ATTR_RO(battery_qmax);

static ssize_t battery_battinfo_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid)
		return -ENODATA;
	return sysfs_emit(buf,
			  "valid=%d ui_soh=%d ui_cc=%d used_flag=%d first_usage_date=%d manu_date=0x%04x qmax1=%d qmax2=%d err=%d hdr=%02x,%02x chk=%02x,%02x,%02x,%02x raw=%*ph\n",
			  snap.battinfo_valid, snap.ui_soh, snap.ui_cc,
			  snap.used_flag, snap.first_usage_date,
			  (u16)snap.manu_date, snap.qmax1, snap.qmax2,
			  snap.battinfo_err, snap.battinfo_hdr[0], snap.battinfo_hdr[1],
			  snap.battinfo_chk[0], snap.battinfo_chk[1],
			  snap.battinfo_chk[2], snap.battinfo_chk[3],
			  (int)sizeof(snap.battinfo_raw), snap.battinfo_raw);
}
static DEVICE_ATTR_RO(battery_battinfo);

static ssize_t design_capacity_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.design_mah);
}
static DEVICE_ATTR_RO(design_capacity);

static ssize_t smartchg_soh_support_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	return sysfs_emit(buf, "%d\n", !oplus_bms_get_cached_snapshot(&snap) &&
			  snap.valid && snap.soh > 0);
}
static DEVICE_ATTR_RO(smartchg_soh_support);

/*
 * ColorOS charger V11 reads these UI fields independently of the
 * writable charge-limit control.  Report only values present in the BMS
 * cache instead of substituting a nominal battery health value.
 */
static ssize_t battery_ui_cc_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid ||
	    snap.cycle_count < 0)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.cycle_count);
}
static DEVICE_ATTR_RO(battery_ui_cc);

static ssize_t battery_ui_soh_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid || snap.soh < 0)
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", snap.soh);
}
static DEVICE_ATTR_RO(battery_ui_soh);

static ssize_t battery_used_flag_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid ||
	    snap.cycle_count < 0)
		return -ENODATA;

	/* The gauge exposes completed cycles, not replacement history. */
	return sysfs_emit(buf, "%d\n", snap.cycle_count > 0);
}
static DEVICE_ATTR_RO(battery_used_flag);

/* Bits 15-9 are the years since 1980, 8-5 the month and 4-0 the day */
static ssize_t oplus_emit_batt_date(char *buf, int date)
{
	int month = (date >> 5) & 0xf;
	int day = date & 0x1f;

	if (date < 0 || !month || month > 12 || !day)
		return -ENODATA;
	return sysfs_emit(buf, "%d-%02d-%02d\n", ((date >> 9) & 0x7f) + 1980, month, day);
}

static ssize_t battery_manu_date_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid)
		return -ENODATA;
	return oplus_emit_batt_date(buf, snap.manu_date);
}
static DEVICE_ATTR_RO(battery_manu_date);

static ssize_t battery_first_usage_date_show(struct device *dev,
					     struct device_attribute *attr, char *buf)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid || !snap.battinfo_valid)
		return -ENODATA;
	return oplus_emit_batt_date(buf, snap.first_usage_date);
}
static DEVICE_ATTR_RO(battery_first_usage_date);

static ssize_t chg_path_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(g_oplus_chg.chg_path));
}

static ssize_t chg_path_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	char input[64];
	char *value, *caller;
	int parsed, callname;

	if (!count || count >= sizeof(input) || memchr(buf, '\0', count))
		return -EINVAL;

	memcpy(input, buf, count);
	input[count] = '\0';
	value = strim(input);
	if (!*value)
		return -EINVAL;
	if (!strncmp(value, "chgpath=", 8))
		value += 8;
	/* V11 appends callname directly, without a separator. */
	caller = strstr(value, "callname=");
	if (caller) {
		*caller = '\0';
		if (kstrtoint(caller + strlen("callname="), 10, &callname))
			return -EINVAL;
	}
	if (kstrtoint(value, 10, &parsed))
		return -EINVAL;

	WRITE_ONCE(g_oplus_chg.chg_path, clamp(parsed, 0, 2));
	return count;
}
static DEVICE_ATTR_RW(chg_path);

static ssize_t rechg_soc_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;

	guard(mutex)(&chg->lock);
	if (chg->rechg_tuple)
		return sysfs_emit(buf, "%d,%d\n", chg->rechg_enabled, chg->rechg_soc);
	return sysfs_emit(buf, "%d\n", chg->rechg_soc);
}

static ssize_t rechg_soc_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	char input[32], *cursor, *first;
	int enabled = 0, soc;

	if (!count || count >= sizeof(input) || memchr(buf, 0, count))
		return -EINVAL;
	memcpy(input, buf, count);
	input[count] = 0;
	cursor = strim(input);
	first = strsep(&cursor, ",");

	/* Keep legacy percentage writes separate from V11 enable,threshold. */
	if (cursor) {
		if (kstrtoint(first, 10, &enabled) || (enabled != 0 && enabled != 1) ||
		    kstrtoint(cursor, 10, &soc) || soc < 0 || soc > 100 ||
		    (enabled && soc == 100))
			return -EINVAL;
	} else {
		if (kstrtoint(first, 10, &soc))
			return -EINVAL;
		soc = clamp(soc, 0, 99);
	}

	guard(mutex)(&chg->lock);
	chg->rechg_tuple = !!cursor;
	chg->rechg_enabled = enabled;
	chg->rechg_soc = soc;
	return count;
}
static DEVICE_ATTR_RW(rechg_soc);

static ssize_t battery_fcc_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.fcc_uah / 1000);
}
static DEVICE_ATTR_RO(battery_fcc);

static ssize_t battery_rm_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.rm_uah / 1000);
}
static DEVICE_ATTR_RO(battery_rm);

static ssize_t battery_cc_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.cycle_count);
}
static DEVICE_ATTR_RO(battery_cc);

static ssize_t battery_notify_code_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.notify_code);
}
static DEVICE_ATTR_RO(battery_notify_code);

static ssize_t mmi_charging_enable_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.mmi_charging_enable ? 1 : 0);
}

static ssize_t mmi_charging_enable_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	int val = 1;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	g_oplus_chg.mmi_charging_enable = (val != 0);
	if (!g_oplus_chg.mmi_charging_enable)
		oplus_rk826_abort_fastchg("mmi_disable");
	oplus_chg_kick_monitor_now();
	return count;
}
static DEVICE_ATTR_RW(mmi_charging_enable);

static ssize_t cool_down_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.cool_down);
}

static ssize_t cool_down_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	int val = 0;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	g_oplus_chg.cool_down = clamp(val, 0, 12);
	return count;
}
static DEVICE_ATTR_RW(cool_down);

static ssize_t normal_cool_down_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.normal_cool_down);
}

static ssize_t normal_cool_down_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	int val = 0;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	g_oplus_chg.normal_cool_down = clamp(val, 0, 10);
	oplus_chg_kick_monitor_now();
	return count;
}
static DEVICE_ATTR_RW(normal_cool_down);

static ssize_t normal_current_now_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.last_fcc_ma);
}
static DEVICE_ATTR_RO(normal_current_now);

static ssize_t battery_type_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "oplus,bq27541-battery");
	const char *type = "BLP831-2S-4500mAh";
	int len;

	of_property_read_string(np, "oplus,battery-type", &type);
	len = sysfs_emit(buf, "%s\n", type);
	of_node_put(np);

	return len;
}
static DEVICE_ATTR_RO(battery_type);

static struct attribute *oplus_battery_attrs[] = {
	&dev_attr_charge_technology.attr,
	&dev_attr_fast_charge.attr,
	&dev_attr_voocchg_ing.attr,
	&dev_attr_ppschg_ing.attr,
	&dev_attr_ppschg_power.attr,
	&dev_attr_authenticate.attr,
	&dev_attr_gauge_vbat.attr,
	&dev_attr_chip_soc.attr,
	&dev_attr_battery_fcc.attr,
	&dev_attr_design_capacity.attr,
	&dev_attr_battery_soh.attr,
	&dev_attr_battery_qmax.attr,
	&dev_attr_battery_battinfo.attr,
	&dev_attr_smartchg_soh_support.attr,
	&dev_attr_battery_rm.attr,
	&dev_attr_battery_cc.attr,
	&dev_attr_battery_notify_code.attr,
	&dev_attr_mmi_charging_enable.attr,
	&dev_attr_cool_down.attr,
	&dev_attr_normal_cool_down.attr,
	&dev_attr_normal_current_now.attr,
	&dev_attr_battery_type.attr,
	&dev_attr_chg_path.attr,
	&dev_attr_battery_ui_cc.attr,
	&dev_attr_battery_ui_soh.attr,
	&dev_attr_battery_used_flag.attr,
	&dev_attr_battery_manu_date.attr,
	&dev_attr_battery_first_usage_date.attr,
	&dev_attr_rechg_soc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_battery);

/* ---------------- /sys/class/oplus_chg/usb ---------------- */
static ssize_t fast_chg_type_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	if (!oplus_live_online(NULL))
		return sysfs_emit(buf, "%d\n", OPLUS_CHG_SUBTYPE_DEFAULT);
	return sysfs_emit(buf, "%d\n", g_oplus_chg.fast_chg_type);
}
static DEVICE_ATTR_RO(fast_chg_type);

static ssize_t online_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", oplus_live_online(NULL) ? 1 : 0);
}
static DEVICE_ATTR_RO(online);

static int oplus_get_effective_ibus_ma(void)
{
	int ibus;

	/*
	 * During SuperVOOC 10V direct charge, MP2650 is bypassed (susp=1), so
	 * its IBUS ADC only reads ~20mA quiescent draw. In 2S direct charge,
	 * adapter input current closely tracks pack charging current.
	 */
	if (g_oplus_chg.sv_ing &&
	    g_oplus_chg.protocol_type == OPLUS_CHG_SUBTYPE_SVOOC)
		return max(0, g_oplus_chg.telem.ibatt_ma);

	ibus = g_oplus_chg.mp2650_ready ? oplus_mp2650_get_ibus_ma() : -ENODEV;
	if (ibus < 0)
		ibus = g_oplus_chg.telem.usb_ibus_ma;
	return max(0, ibus);
}

static ssize_t input_current_now_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", oplus_get_effective_ibus_ma());
}
static DEVICE_ATTR_RO(input_current_now);

static ssize_t otg_online_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.otg_active ? 1 : 0);
}
static DEVICE_ATTR_RO(otg_online);

static ssize_t otg_switch_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.otg_switch);
}

static ssize_t otg_switch_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	int val = 0;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	g_oplus_chg.otg_switch = val ? 1 : 0;
	if (!g_oplus_chg.otg_switch && g_oplus_chg.otg_active && !allow_otg_boost)
		oplus_mp2650_otg_disable();
	return count;
}
static DEVICE_ATTR_RW(otg_switch);

static ssize_t primal_type_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.telem.usb_type);
}
static DEVICE_ATTR_RO(primal_type);

static ssize_t usb_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	/* Android warns about a hot connector if bit 0 is set */
	return sysfs_emit(buf, "%d\n", READ_ONCE(g_oplus_chg.usb_port_hot) ? 1 : 0);
}
static DEVICE_ATTR_RO(usb_status);

static struct attribute *oplus_usb_attrs[] = {
	&dev_attr_fast_chg_type.attr,
	&dev_attr_online.attr,
	&dev_attr_input_current_now.attr,
	&dev_attr_otg_online.attr,
	&dev_attr_otg_switch.attr,
	&dev_attr_primal_type.attr,
	&dev_attr_usb_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_usb);

/* ---------------- /sys/class/oplus_chg/ac ---------------- */
static ssize_t ac_online_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	bool ac_on = false;

	oplus_live_online(&ac_on);
	return sysfs_emit(buf, "%d\n", ac_on ? 1 : 0);
}
static struct device_attribute dev_attr_ac_online =
	__ATTR(online, 0444, ac_online_show, NULL);

static ssize_t ac_type_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "Mains\n");
}
static struct device_attribute dev_attr_ac_type =
	__ATTR(type, 0444, ac_type_show, NULL);

static struct attribute *oplus_ac_attrs[] = {
	&dev_attr_ac_online.attr,
	&dev_attr_ac_type.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_ac);

/* ---------------- /sys/class/oplus_chg/common ---------------- */
static ssize_t adapter_power_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	if (!oplus_live_online(NULL))
		return sysfs_emit(buf, "0\n");
	return sysfs_emit(buf, "%d\n", g_oplus_chg.adapter_power_mw);
}
static DEVICE_ATTR_RO(adapter_power);

static ssize_t device_power_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", oplus_device_power_mw());
}
static DEVICE_ATTR_RO(device_power);

static ssize_t ui_power_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	int pwr = g_oplus_chg.ui_power_mw;

	if (!oplus_live_online(NULL))
		return sysfs_emit(buf, "0\n");
	if (pwr < OPLUS_UI_POWER_SHOW_LIMIT_MW &&
	    g_oplus_chg.protocol_type != OPLUS_CHG_SUBTYPE_PD)
		pwr = 0;
	return sysfs_emit(buf, "%d\n", pwr);
}
static DEVICE_ATTR_RO(ui_power);

static ssize_t cpa_power_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	if (!oplus_live_online(NULL))
		return sysfs_emit(buf, "0\n");
	return sysfs_emit(buf, "%d\n",
			  min(g_oplus_chg.adapter_power_mw, oplus_device_power_mw()));
}
static DEVICE_ATTR_RO(cpa_power);

static ssize_t protocol_type_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	if (!oplus_live_online(NULL))
		return sysfs_emit(buf, "%d\n", OPLUS_CHG_SUBTYPE_DEFAULT);
	return sysfs_emit(buf, "%d\n", g_oplus_chg.protocol_type);
}
static DEVICE_ATTR_RO(protocol_type);

static ssize_t boot_completed_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", g_oplus_chg.boot_completed);
}

static ssize_t boot_completed_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	int val = 0;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	g_oplus_chg.boot_completed = val ? 1 : 0;
	return count;
}
static DEVICE_ATTR_RW(boot_completed);

static ssize_t chg_up_limit_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	ssize_t len;

	mutex_lock(&chg->lock);
	len = sysfs_emit(buf, "%d,%d,%d,%d,%d\n", chg->limit_enabled,
			 chg->limit_soc, chg->limit_force, chg->recharge_soc,
			 chg->limit_caller);
	mutex_unlock(&chg->lock);
	return len;
}

static ssize_t chg_up_limit_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	int args[5] = {};
	char input[128], *cursor, *token;
	int n = 0;
	bool was_cutoff, changed;

	if (!count || count >= sizeof(input) || memchr(buf, 0, count))
		return -EINVAL;
	memcpy(input, buf, count);
	input[count] = 0;
	cursor = input;
	while ((token = strsep(&cursor, ","))) {
		if (n == ARRAY_SIZE(args) || kstrtoint(strim(token), 10, &args[n]))
			return -EINVAL;
		n++;
	}

	/* Legacy single percentage, or enable,limit,force,recharge,caller. */
	if (n == 1) {
		args[1] = clamp(args[0], 50, 100);
		args[0] = args[1] < 100;
		args[2] = 1;
	}
	if ((args[0] != 0 && args[0] != 1) || (args[2] != 0 && args[2] != 1))
		return -EINVAL;
	if (!args[0] && !args[1])
		args[1] = 100;
	if (args[1] < 50 || args[1] > 100)
		return -EINVAL;
	if (!args[3])
		args[3] = max(50, args[1] - 5);
	if (args[3] < 1 || args[3] > args[1])
		return -EINVAL;

	mutex_lock(&chg->lock);
	was_cutoff = chg->limit_cutoff;
	if (chg->limit_soc != args[1] || chg->limit_enabled != args[0] ||
	    chg->limit_force != args[2] || chg->recharge_soc != args[3]) {
		chg->limit_samples = 0;
		chg->limit_sample_ns = 0;
		if (args[1] > chg->limit_soc)
			WRITE_ONCE(chg->limit_cutoff, false);
	}
	chg->limit_enabled = args[0];
	chg->limit_soc = args[1];
	chg->limit_force = args[2];
	chg->recharge_soc = args[3];
	chg->limit_caller = args[4];
	oplus_chg_eval_limit_locked(&chg->telem);
	changed = was_cutoff != chg->limit_cutoff;
	mutex_unlock(&chg->lock);

	oplus_chg_kick_monitor_now();
	if (changed)
		oplus_chg_notify_psy_changed();
	return count;
}
static DEVICE_ATTR_RW(chg_up_limit);

static ssize_t chg_diag_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	int len = 0;
	const struct oplus_chg_telemetry *t = &g_oplus_chg.telem;

	len += scnprintf(buf + len, PAGE_SIZE - len,
		"oplus_fastchg: valid=%d soc=%d%% vpack=%dmV vcell=%dmV (cells_ok=%d c1=%dmV c2=%dmV diff=%dmV) "
		"ibatt=%dmA temp=%d(0.1C) usb_present=%d usb_online=%d usb_type=%d pc=%d vbus_pmic=%dmV\n",
		t->valid ? 1 : 0, t->soc, t->vpack_mv, t->vcell_mv,
		t->cells_valid ? 1 : 0, t->cell1_mv, t->cell2_mv, t->cell_diff_mv,
		t->ibatt_ma, t->temp_deci, t->usb_present, t->usb_online, t->usb_type,
		t->pc_port_online, t->usb_vbus_mv);
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"full: batt_full=%d overtime=%d chg_secs=%llu\n",
		g_oplus_chg.batt_full, g_oplus_chg.chg_overtime,
		div_u64(g_oplus_chg.chg_time_ns, NSEC_PER_SEC));
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"hal: tech=%d proto=%d fast_chg_type=0x%x adapter_mw=%d ui_mw=%d mmi_en=%d notify=0x%x\n",
		g_oplus_chg.vooc_project ? g_oplus_chg.vooc_project : OPLUS_VOOC_PROJECT_65W_2S,
		g_oplus_chg.protocol_type, g_oplus_chg.fast_chg_type,
		g_oplus_chg.adapter_power_mw, g_oplus_chg.ui_power_mw,
		g_oplus_chg.mmi_charging_enable ? 1 : 0, g_oplus_chg.notify_code);
	len += oplus_psy_bridge_dump_summary(buf + len, PAGE_SIZE - len);
	len += oplus_mp2650_dump_summary(buf + len, PAGE_SIZE - len);
	len += oplus_da9313_dump_summary(buf + len, PAGE_SIZE - len);
	len += oplus_rk826_dump_summary(buf + len, PAGE_SIZE - len);
	return len;
}
static DEVICE_ATTR_RO(chg_diag);

static ssize_t plc_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;

	guard(mutex)(&chg->lock);
	return sysfs_emit(buf, "status=%d\nswitch=%d\nsoc=%d\ncallname=%d\nbuck=%d\n",
			  chg->plc_status, chg->plc.enabled, chg->plc.soc,
			  chg->plc.callname, chg->plc.buck);
}

static ssize_t plc_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct oplus_fastchg_state *chg = &g_oplus_chg;
	bool abort, changed;
	int ret, previous;

	mutex_lock(&chg->lock);
	ret = oplus_plc_parse(&chg->plc, buf, count);
	if (ret) {
		mutex_unlock(&chg->lock);
		return ret;
	}
	previous = chg->plc_status;
	chg->plc_last_feed = jiffies;
	oplus_chg_eval_plc_locked(&chg->telem);
	abort = chg->plc_bypass_active;
	changed = previous != chg->plc_status;
	mutex_unlock(&chg->lock);

	/* RK826 can take the coordinator lock while holding proto_lock. */
	if (abort)
		oplus_rk826_abort_fastchg("plc_bypass");
	oplus_chg_kick_monitor_now();
	if (changed) {
		oplus_chg_notify_psy_changed();
		oplus_chg_notify_hal_uevent();
	}
	return count;
}
static DEVICE_ATTR_RW(plc);

static struct attribute *oplus_common_attrs[] = {
	&dev_attr_adapter_power.attr,
	&dev_attr_device_power.attr,
	&dev_attr_ui_power.attr,
	&dev_attr_cpa_power.attr,
	&dev_attr_protocol_type.attr,
	&dev_attr_boot_completed.attr,
	&dev_attr_chg_up_limit.attr,
	&dev_attr_plc.attr,
	&dev_attr_chg_diag.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_common);

static int oplus_create_oplus_chg_sysfs(void)
{
	oplus_chg_class = class_create("oplus_chg");
	if (IS_ERR(oplus_chg_class))
		return PTR_ERR(oplus_chg_class);

	oplus_dev_battery = device_create_with_groups(oplus_chg_class, NULL, 0,
						    NULL, oplus_battery_groups, "battery");
	if (IS_ERR(oplus_dev_battery))
		goto err_batt;

	oplus_dev_usb = device_create_with_groups(oplus_chg_class, NULL, 0,
						NULL, oplus_usb_groups, "usb");
	if (IS_ERR(oplus_dev_usb))
		goto err_usb;

	oplus_dev_ac = device_create_with_groups(oplus_chg_class, NULL, 0,
					       NULL, oplus_ac_groups, "ac");
	if (IS_ERR(oplus_dev_ac))
		goto err_ac;

	oplus_dev_common = device_create_with_groups(oplus_chg_class, NULL, 0,
						   NULL, oplus_common_groups, "common");
	if (IS_ERR(oplus_dev_common))
		goto err_common;

	return 0;

err_common:
	device_unregister(oplus_dev_ac);
err_ac:
	device_unregister(oplus_dev_usb);
err_usb:
	device_unregister(oplus_dev_battery);
err_batt:
	class_destroy(oplus_chg_class);
	oplus_chg_class = NULL;
	return -ENOMEM;
}

static void oplus_destroy_oplus_chg_sysfs(void)
{
	if (!oplus_chg_class)
		return;
	if (!IS_ERR_OR_NULL(oplus_dev_common))
		device_unregister(oplus_dev_common);
	if (!IS_ERR_OR_NULL(oplus_dev_ac))
		device_unregister(oplus_dev_ac);
	if (!IS_ERR_OR_NULL(oplus_dev_usb))
		device_unregister(oplus_dev_usb);
	if (!IS_ERR_OR_NULL(oplus_dev_battery))
		device_unregister(oplus_dev_battery);
	class_destroy(oplus_chg_class);
	oplus_chg_class = NULL;
}

static struct proc_dir_entry *oplus_proc_charger_dir;

/*
 * ColorOS shows the battery level with two decimals at the start of SuperVOOC
 * charging. It reads the first and the current value in 0.01 percent. All
 * values here are in 0.001 percent, times and limits are those of the vendor.
 */
#define OPLUS_DECIMAL_TIME_MS		(24 * MSEC_PER_SEC)
#define OPLUS_DECIMAL_MAX_SPEED		500	/* per second */

static DEFINE_MUTEX(oplus_decimal_lock);
static struct {
	bool active;
	bool done;
	int first;
	int now;
	u64 start_ms;
	u64 last_ms;
} oplus_decimal;

static void oplus_decimal_start(const struct oplus_chg_telemetry *t, u64 now_ms)
{
	int level = t->soc * 1000;

	if (t->soc < 100 && t->fcc_uah > 0 && t->rm_uah > 0)
		level += div64_u64(100000ULL * t->rm_uah, t->fcc_uah) % 1000;

	oplus_decimal.active = true;
	oplus_decimal.first = level;
	oplus_decimal.now = level;
	oplus_decimal.start_ms = now_ms;
	oplus_decimal.last_ms = now_ms;
}

static void oplus_decimal_advance(const struct oplus_chg_telemetry *t, u64 now_ms)
{
	u64 elapsed = now_ms - oplus_decimal.last_ms;
	u64 speed = 0;

	if (now_ms - oplus_decimal.start_ms > OPLUS_DECIMAL_TIME_MS) {
		oplus_decimal.active = false;
		oplus_decimal.done = true;
		return;
	}

	/* A current of the full capacity charges 100 percent in an hour */
	if (t->ibatt_ma > 0 && t->fcc_uah > 0)
		speed = div64_u64(100000000ULL * t->ibatt_ma, 3600ULL * t->fcc_uah);
	speed = min_t(u64, speed, OPLUS_DECIMAL_MAX_SPEED);

	oplus_decimal.now = min_t(u64, oplus_decimal.now +
				  div_u64(speed * elapsed, MSEC_PER_SEC), 100000);
	oplus_decimal.last_ms = now_ms;
}

static void oplus_decimal_reset(void)
{
	mutex_lock(&oplus_decimal_lock);
	memset(&oplus_decimal, 0, sizeof(oplus_decimal));
	mutex_unlock(&oplus_decimal_lock);
}

static int oplus_ui_soc_decimal_show(struct seq_file *m, void *v)
{
	struct oplus_chg_telemetry t;
	u64 now_ms = ktime_to_ms(ktime_get_boottime());
	bool svooc;

	mutex_lock(&g_oplus_chg.lock);
	t = g_oplus_chg.telem;
	svooc = g_oplus_chg.sv_active &&
		g_oplus_chg.protocol_type == OPLUS_CHG_SUBTYPE_SVOOC;
	mutex_unlock(&g_oplus_chg.lock);

	mutex_lock(&oplus_decimal_lock);
	if (oplus_decimal.active)
		oplus_decimal_advance(&t, now_ms);
	else if (svooc && t.valid && !oplus_decimal.done)
		oplus_decimal_start(&t, now_ms);

	seq_printf(m, "%d, %d", oplus_decimal.active ? oplus_decimal.first / 10 : 0,
		   oplus_decimal.active ? oplus_decimal.now / 10 : 0);
	mutex_unlock(&oplus_decimal_lock);

	return 0;
}

static int oplus_hmac_proc_show(struct seq_file *m, void *v)
{
	struct oplus_bms_snapshot snap;

	if (oplus_bms_get_cached_snapshot(&snap) || !snap.valid)
		return -ENODATA;
	if (snap.hmac < 0)
		return snap.hmac;
	seq_putc(m, snap.hmac ? '1' : '0');
	return 0;
}

static int oplus_hmac_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_hmac_proc_show, NULL);
}

static const struct proc_ops oplus_hmac_proc_ops = {
	.proc_open = oplus_hmac_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int oplus_ibus_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", oplus_get_effective_ibus_ma());
	return 0;
}

static int oplus_ibus_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_ibus_proc_show, NULL);
}

static const struct proc_ops oplus_ibus_proc_ops = {
	.proc_open = oplus_ibus_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int oplus_zero_proc_show(struct seq_file *m, void *v)
{
	seq_puts(m, "0\n");
	return 0;
}

static int oplus_zero_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_zero_proc_show, NULL);
}

static const struct proc_ops oplus_zero_proc_ops = {
	.proc_open = oplus_zero_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void oplus_create_charger_proc(void)
{
	proc_create_single("ui_soc_decimal", 0444, NULL, oplus_ui_soc_decimal_show);

	oplus_proc_charger_dir = proc_mkdir("charger", NULL);
	if (!oplus_proc_charger_dir)
		return;
	proc_create("hmac", 0444, oplus_proc_charger_dir, &oplus_hmac_proc_ops);
	proc_create("input_current_now", 0444, oplus_proc_charger_dir, &oplus_ibus_proc_ops);
	proc_create("passedchg", 0444, oplus_proc_charger_dir, &oplus_zero_proc_ops);
	proc_create("passedchg_reset_count", 0444, oplus_proc_charger_dir, &oplus_zero_proc_ops);
}

static void oplus_destroy_charger_proc(void)
{
	remove_proc_entry("ui_soc_decimal", NULL);
	if (!oplus_proc_charger_dir)
		return;
	remove_proc_entry("passedchg_reset_count", oplus_proc_charger_dir);
	remove_proc_entry("passedchg", oplus_proc_charger_dir);
	remove_proc_entry("input_current_now", oplus_proc_charger_dir);
	remove_proc_entry("hmac", oplus_proc_charger_dir);
	proc_remove(oplus_proc_charger_dir);
	oplus_proc_charger_dir = NULL;
}

static int __init oplus_fastchg_module_init(void)
{
	int ret;

	mutex_init(&g_oplus_chg.lock);
	INIT_DELAYED_WORK(&oplus_monitor_work, oplus_monitor_work_fn);

	ret = oplus_create_oplus_chg_sysfs();
	if (ret) {
		pr_err("oplus_fastchg: failed to create /sys/class/oplus_chg: %d\n", ret);
		return ret;
	}
	oplus_create_charger_proc();

	ret = oplus_da9313_init();
	if (ret)
		pr_warn("oplus_fastchg: da9313 driver register rc=%d\n", ret);

	ret = oplus_mp2650_init();
	if (ret)
		pr_warn("oplus_fastchg: mp2650 driver register rc=%d\n", ret);

	ret = oplus_rk826_init();
	if (ret)
		pr_warn("oplus_fastchg: rk826 driver register rc=%d\n", ret);

	alarm_init(&limit_alarm, ALARM_BOOTTIME, oplus_limit_alarm_fn);
	limit_ws = wakeup_source_register(oplus_dev_battery, "oplus_charge_limit");
	register_pm_notifier(&oplus_fastchg_pm_nb);
	queue_delayed_work(system_freezable_wq, &oplus_monitor_work, msecs_to_jiffies(500));
	pr_info("oplus_fastchg: initialized (mp2650_ctrl=%d svooc=%d max_lvl=%d)\n",
		oplus_enable_mp2650_ctrl ? 1 : 0, oplus_enable_svooc ? 1 : 0,
		oplus_svooc_max_lvl);
	return 0;
}

static void __exit oplus_fastchg_module_exit(void)
{
	atomic_set(&oplus_unloading, 1);
	smp_wmb();
	unregister_pm_notifier(&oplus_fastchg_pm_nb);
	alarm_cancel(&limit_alarm);
	wakeup_source_unregister(limit_ws);
	cancel_delayed_work_sync(&oplus_monitor_work);
	oplus_rk826_exit();
	oplus_mp2650_exit();
	oplus_da9313_exit();
	cancel_delayed_work_sync(&oplus_monitor_work);
	oplus_bms_set_fastchg_state(false, 0);
	oplus_destroy_charger_proc();
	oplus_destroy_oplus_chg_sysfs();
	pr_info("oplus_fastchg: unloaded\n");
}

module_init(oplus_fastchg_module_init);
module_exit(oplus_fastchg_module_exit);

MODULE_AUTHOR("OPPO SM8250 5.15 Bring-up");
MODULE_DESCRIPTION("OPPO/OnePlus SM8250 MP2650 + DA9313 + RK826 SuperVOOC/VOOC + ColorOS 17 HAL bridge");
MODULE_LICENSE("GPL v2");
