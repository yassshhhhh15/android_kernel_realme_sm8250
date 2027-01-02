// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 OPLUS Linux 6.18 Charging Power-Supply Bridge.
 *
 * Bridges:
 *  - PM8150B USBIN (0x1300) read-only APSD / PLUGIN registers (via SPMI regmap)
 *  - Mainline qcom_pmic_typec / TCPM source power_supply (tcpm-source-psy-*)
 *  - MP2650 2S buck-boost charger live VBUS/IBUS/VIN_PG telemetry
 *  - BQ28Z610 2S gauge telemetry (oplus_bq28z610_bms)
 *
 * Publishes standard Android power_supply devices ("usb", "pc_port", "battery")
 * for android.hardware.health@2.1, android.hardware.usb@1.2-service-qti, and
 * oplus_fastchg_core. NEVER writes to PM8150B single-cell charger registers.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/usb/tcpm.h>
#include <linux/workqueue.h>

#include "oplus_bms_api.h"
#include "oplus_fastchg.h"

/* PM8150B USBIN (0x1300) read-only status registers */
#define PM8150B_APSD_STATUS_REG			0x07
#define PM8150B_APSD_DTC_DONE_BIT		BIT(0)
#define PM8150B_APSD_ENUM_DONE_BIT		BIT(4)

#define PM8150B_APSD_RESULT_REG			0x08
#define PM8150B_APSD_QC3_BIT			BIT(6)
#define PM8150B_APSD_QC2_BIT			BIT(5)
#define PM8150B_APSD_FLOAT_BIT			BIT(4)
#define PM8150B_APSD_DCP_BIT			BIT(3)
#define PM8150B_APSD_CDP_BIT			BIT(2)
#define PM8150B_APSD_OCP_BIT			BIT(1)
#define PM8150B_APSD_SDP_BIT			BIT(0)

#define PM8150B_USBIN_INT_RT_STS_REG		0x10
#define PM8150B_USBIN_PLUGIN_RT_STS_BIT		BIT(4)

#define PM8150B_TYPEC_MISC_STATUS_REG		0x150b
#define PM8150B_TYPEC_VBUS_DETECT_BIT		BIT(5)

#define BQ28Z610_FLAG_FC			BIT(9)

#define BRIDGE_POLL_MS				2000
#define BRIDGE_FAST_POLL_MS			150
#define BRIDGE_APSD_WAIT_MS			1500
#define BRIDGE_SDP_SETTLE_MS			350
#define BRIDGE_PD_SETTLE_MS			600

struct oplus_psy_bridge {
	struct device *dev;
	struct regmap *regmap;
	u32 usbin_base;
	struct mutex lock;

	struct power_supply_desc usb_desc;
	struct power_supply *usb_psy;
	struct power_supply *pc_psy;
	struct power_supply *batt_psy;

	struct notifier_block psy_nb;
	struct delayed_work poll_work;

	/* Cached live USB / PD / APSD state */
	unsigned long plugin_jiffies;
	unsigned long pd_since_jiffies;
	bool apsd_pending;
	bool pd_settling;
	bool usb_present;
	bool usb_online;
	bool pc_online;
	enum power_supply_type usb_psy_type;
	enum power_supply_usb_type usb_sub_type;
	int vbus_mv;
	int vmax_mv;
	int ibus_ma;
	int imax_ma;
	int bypass_icl_ma;
	bool tcpm_pd_active;
	int tcpm_pd_icl_ma;
	u8 apsd_status;
	u8 apsd_result;
	u8 usbin_rt_sts;
	int last_batt_status;
	int last_soc;
};

/* Serialize external users with publication and removal of the bridge. */
static DEFINE_MUTEX(bridge_lock);
static struct oplus_psy_bridge *g_bridge;

static bool bridge_pmic_present(struct oplus_psy_bridge *b, u8 *rt_sts)
{
	unsigned int val;

	*rt_sts = 0;
	if (!b || !b->regmap)
		return false;

	if (!regmap_read(b->regmap, b->usbin_base + PM8150B_USBIN_INT_RT_STS_REG, &val))
		*rt_sts = val;
	if (*rt_sts & PM8150B_USBIN_PLUGIN_RT_STS_BIT)
		return true;

	return !regmap_read(b->regmap, PM8150B_TYPEC_MISC_STATUS_REG, &val) &&
	       (val & PM8150B_TYPEC_VBUS_DETECT_BIT);
}

bool oplus_psy_bridge_is_hw_present(void)
{
	u8 rt_sts;

	guard(mutex)(&bridge_lock);
	return !READ_ONCE(g_oplus_chg.otg_active) &&
	       (bridge_pmic_present(g_bridge, &rt_sts) || oplus_mp2650_is_vin_pg());
}

void oplus_psy_bridge_kick_refresh(void)
{
	guard(mutex)(&bridge_lock);
	if (g_bridge)
		mod_delayed_work(system_freezable_wq, &g_bridge->poll_work, 0);
}

int oplus_psy_bridge_bypass_icl_ma(void)
{
	guard(mutex)(&bridge_lock);
	if (!g_bridge)
		return 0;

	guard(mutex)(&g_bridge->lock);
	return g_bridge->bypass_icl_ma;
}

bool oplus_psy_bridge_get_tcpm_pd_icl_ma(int *icl_ma)
{
	guard(mutex)(&bridge_lock);
	if (!g_bridge)
		return false;

	guard(mutex)(&g_bridge->lock);
	if (!g_bridge->tcpm_pd_active)
		return false;
	if (icl_ma)
		*icl_ma = g_bridge->tcpm_pd_icl_ma;
	return true;
}

bool oplus_psy_bridge_get_tcpm_pd_voltage(int *vmax_mv, bool *settling)
{
	guard(mutex)(&bridge_lock);
	if (!g_bridge)
		return false;

	guard(mutex)(&g_bridge->lock);
	if (!g_bridge->tcpm_pd_active)
		return false;
	if (vmax_mv)
		*vmax_mv = g_bridge->vmax_mv;
	if (settling)
		*settling = g_bridge->pd_settling;
	return true;
}

bool oplus_psy_bridge_get_online_state(bool *usb_online, bool *pc_online,
				       int *psy_type)
{
	guard(mutex)(&bridge_lock);
	if (!g_bridge)
		return false;

	guard(mutex)(&g_bridge->lock);
	if (usb_online)
		*usb_online = g_bridge->usb_online;
	if (pc_online)
		*pc_online = g_bridge->pc_online;
	if (psy_type)
		*psy_type = g_bridge->usb_psy_type;
	return true;
}

int oplus_psy_bridge_dump_summary(char *buf, size_t len)
{
	struct oplus_psy_bridge *b;

	guard(mutex)(&bridge_lock);
	b = g_bridge;
	if (!b)
		return scnprintf(buf, len, "bridge: not bound\n");

	guard(mutex)(&b->lock);
	return scnprintf(buf, len,
			 "bridge: present=%d online=%d pc=%d pending=%d usb_type=%d rt=%#x apsd=%#x/%#x vbus=%dmV ibus=%dmA\n",
			 b->usb_present, b->usb_online, b->pc_online, b->apsd_pending,
			 b->usb_sub_type, b->usbin_rt_sts, b->apsd_status,
			 b->apsd_result, b->vbus_mv, b->ibus_ma);
}

/* ---------------- Dynamic TCPM Source PSY Lookup ---------------- */
struct tcpm_find_ctx {
	struct power_supply *psy;
};

static int match_tcpm_psy(struct power_supply *psy, void *data)
{
	struct tcpm_find_ctx *ctx = data;
	struct power_supply *ref;

	if (!psy || !psy->desc || !psy->desc->name)
		return 0;
	if (strncmp(psy->desc->name, "tcpm-source-psy-", 16))
		return 0;

	ref = power_supply_get_by_name(psy->desc->name);
	if (ref) {
		ctx->psy = ref;
		return 1;
	}
	return 0;
}

static struct power_supply *find_tcpm_psy(void)
{
	struct tcpm_find_ctx ctx = { };

	power_supply_for_each_psy(&ctx, match_tcpm_psy);
	return ctx.psy;
}

static int read_psy_int(struct power_supply *psy,
			enum power_supply_property prop, int *val)
{
	union power_supply_propval pv = { 0 };
	int rc;

	if (!psy)
		return -ENODEV;
	rc = power_supply_get_property(psy, prop, &pv);
	if (rc)
		return rc;
	*val = pv.intval;
	return 0;
}

static int compute_batt_status(struct oplus_psy_bridge *b,
			       const struct oplus_bms_snapshot *snap)
{
	if ((!b->usb_online && !b->pc_online) || g_oplus_chg.otg_active)
		return POWER_SUPPLY_STATUS_DISCHARGING;

	if (snap && snap->valid) {
		if (snap->soc >= 100 ||
		    ((snap->flags & BQ28Z610_FLAG_FC) && snap->ibatt_ma <= 100))
			return POWER_SUPPLY_STATUS_FULL;
		/* With a warm battery the charge ends early */
		if (READ_ONCE(g_oplus_chg.batt_full) && snap->temp_deci < OPLUS_TEMP_WARM_DECI)
			return POWER_SUPPLY_STATUS_FULL;
	}

	if (!oplus_chg_enabled() || READ_ONCE(g_oplus_chg.limit_cutoff) ||
	    READ_ONCE(g_oplus_chg.plc_bypass_active))
		return POWER_SUPPLY_STATUS_NOT_CHARGING;

	/* During direct-charge SuperVOOC/VOOC, MP2650 is intentionally suspended */
	if (g_oplus_chg.sv_active || g_oplus_chg.sv_ing)
		return POWER_SUPPLY_STATUS_CHARGING;

	if (g_oplus_chg.mp2650_ready && !g_oplus_chg.mp2650_chg_enabled)
		return POWER_SUPPLY_STATUS_NOT_CHARGING;

	return POWER_SUPPLY_STATUS_CHARGING;
}

static void oplus_psy_bridge_refresh(struct oplus_psy_bridge *b)
{
	struct power_supply *tcpm = NULL;
	struct oplus_bms_snapshot snap = { };
	unsigned int regval = 0;
	u8 apsd_sts = 0, apsd_res = 0, rt_sts;
	int tcpm_online = 0, tcpm_utype = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	int tcpm_vnow_uv = 0, tcpm_vmax_uv = 0, tcpm_imax_ua = 0;
	int tcpm_limit_ua = 0, bypass_icl_ma = 0, tcpm_pd_icl_ma = 0;
	int mp_vbus_mv = 0, mp_ibus_ma = 0;
	bool mp_vin_pg = false, pmic_present, hw_vbus_known;
	bool present, online = false, pc_on = false, pending = false;
	bool otg, hold, pd_usb = false, tcpm_pd = false;
	bool pd_settling = false, pd_settle_done = false;
	bool apsd_done, enum_done, apsd_expired, sdp_settled;
	enum power_supply_type ptype;
	enum power_supply_usb_type utype;
	int vbus_mv, vmax_mv, next_vbus_mv, next_vmax_mv, imax_ma, bstat, soc;
	bool changed = false;

	/* 1. Read-only PM8150B USBIN / APSD / Type-C status */
	if (b->regmap) {
		if (!regmap_read(b->regmap, b->usbin_base + PM8150B_APSD_STATUS_REG, &regval))
			apsd_sts = regval;
		if (!regmap_read(b->regmap, b->usbin_base + PM8150B_APSD_RESULT_REG, &regval))
			apsd_res = regval;
	}
	pmic_present = bridge_pmic_present(b, &rt_sts);

	/* 2. Query mainline TCPM source power_supply */
	tcpm = find_tcpm_psy();
	if (tcpm) {
		read_psy_int(tcpm, POWER_SUPPLY_PROP_ONLINE, &tcpm_online);
		read_psy_int(tcpm, POWER_SUPPLY_PROP_USB_TYPE, &tcpm_utype);
		read_psy_int(tcpm, POWER_SUPPLY_PROP_VOLTAGE_NOW, &tcpm_vnow_uv);
		read_psy_int(tcpm, POWER_SUPPLY_PROP_VOLTAGE_MAX, &tcpm_vmax_uv);
		read_psy_int(tcpm, POWER_SUPPLY_PROP_CURRENT_MAX, &tcpm_imax_ua);
		/* For PPS, CURRENT_MAX can exceed the negotiated operating current. */
		if (tcpm_utype == POWER_SUPPLY_USB_TYPE_PD ||
		    tcpm_utype == POWER_SUPPLY_USB_TYPE_PD_PPS) {
			tcpm_pd = true;
			if (tcpm_online > 0)
				read_psy_int(tcpm, POWER_SUPPLY_PROP_CURRENT_NOW,
					     &tcpm_limit_ua);
		}
		pd_usb = tcpm_source_usb_comm_capable(tcpm);
		power_supply_put(tcpm);
	}

	/* 3. Query MP2650 live hardware VBUS/IBUS/VIN_PG */
	if (g_oplus_chg.mp2650_ready) {
		mp_vbus_mv = oplus_mp2650_get_vbus_mv();
		mp_ibus_ma = oplus_mp2650_get_ibus_ma();
		mp_vin_pg = oplus_mp2650_is_vin_pg();
		if (mp_vbus_mv < 0)
			mp_vbus_mv = 0;
		if (mp_ibus_ma < 0)
			mp_ibus_ma = 0;
	}

	/* 4. Resolve VBUS presence (mask out when OTG 5V boost is active) */
	otg = READ_ONCE(g_oplus_chg.otg_active);
	hold = !otg && READ_ONCE(g_oplus_chg.sv_transition_keep);
	hw_vbus_known = (b->regmap != NULL) || g_oplus_chg.mp2650_ready;
	present = !otg &&
		  (pmic_present || mp_vin_pg || mp_vbus_mv >= 3800 ||
		   (!hw_vbus_known && tcpm_online > 0));

	if (!present) {
		b->plugin_jiffies = 0;
	} else if (!b->plugin_jiffies) {
		b->plugin_jiffies = jiffies;
	}

	apsd_done = !!(apsd_sts & PM8150B_APSD_DTC_DONE_BIT);
	enum_done = !!(apsd_sts & PM8150B_APSD_ENUM_DONE_BIT);
	apsd_expired = b->plugin_jiffies &&
		       time_after_eq(jiffies,
				     b->plugin_jiffies + msecs_to_jiffies(BRIDGE_APSD_WAIT_MS));
	sdp_settled = enum_done ||
		      (b->plugin_jiffies &&
		       time_after_eq(jiffies,
				     b->plugin_jiffies + msecs_to_jiffies(BRIDGE_SDP_SETTLE_MS)));

	vbus_mv = mp_vbus_mv > 0 ? mp_vbus_mv : (tcpm_vnow_uv / 1000);
	vmax_mv = tcpm_vmax_uv > 0 ? (tcpm_vmax_uv / 1000) : 5000;

	/*
	 * 5. A PD data connection takes priority even over a pending VOOC handshake.
	 *    Wait for PM8150B APSD completion before declaring online as USB/SDP
	 *    so wall/SuperVOOC chargers never transiently emit PlugType=2 (USB)
	 *    and pop up the Android USB mode selection dialog.
	 */
	if (!present && !hold) {
		online = false;
		ptype = POWER_SUPPLY_TYPE_UNKNOWN;
		utype = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		imax_ma = 0;
		pc_on = false;
	} else if (present && pd_usb) {
		/* Report the cable through pc_port only, as for a PD-SDP host. */
		online = false;
		pc_on = true;
		ptype = POWER_SUPPLY_TYPE_USB;
		utype = POWER_SUPPLY_USB_TYPE_PD;
		imax_ma = tcpm_imax_ua > 0 ? min(tcpm_imax_ua / 1000, OPLUS_ICL_CDP_MA) :
			  OPLUS_ICL_SDP_MA;
	} else if (hold || g_oplus_chg.sv_active || g_oplus_chg.sv_ing) {
		bool is_svooc = (g_oplus_chg.protocol_type == OPLUS_CHG_SUBTYPE_SVOOC);

		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_DCP;
		utype = POWER_SUPPLY_USB_TYPE_DCP;
		vmax_mv = is_svooc ? 10000 : 5000;
		imax_ma = (g_oplus_chg.adapter_power_mw > 0 && vmax_mv > 0) ?
			  (g_oplus_chg.adapter_power_mw * 1000 / vmax_mv) : 6500;
		pc_on = false;
	} else if (tcpm_utype == POWER_SUPPLY_USB_TYPE_PD ||
		   tcpm_utype == POWER_SUPPLY_USB_TYPE_PD_PPS ||
		   vbus_mv >= 7500) {
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_PD;
		utype = (tcpm_utype == POWER_SUPPLY_USB_TYPE_PD_PPS) ?
			POWER_SUPPLY_USB_TYPE_PD_PPS : POWER_SUPPLY_USB_TYPE_PD;
		imax_ma = tcpm_imax_ua > 0 ? (tcpm_imax_ua / 1000) : OPLUS_ICL_PD_9V_MA;
		pc_on = false;
	} else if (apsd_done && (apsd_res & PM8150B_APSD_FLOAT_BIT) && !apsd_expired) {
		/* Wait for Type-C negotiation before giving RK826 the data pair. */
		pending = true;
		ptype = POWER_SUPPLY_TYPE_UNKNOWN;
		utype = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		imax_ma = OPLUS_ICL_SDP_MA;
	} else if (apsd_done && (apsd_res & (PM8150B_APSD_DCP_BIT | PM8150B_APSD_QC2_BIT |
					     PM8150B_APSD_QC3_BIT | PM8150B_APSD_FLOAT_BIT |
					     PM8150B_APSD_OCP_BIT))) {
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_DCP;
		utype = POWER_SUPPLY_USB_TYPE_DCP;
		imax_ma = OPLUS_ICL_DCP_MA;
		pc_on = false;
	} else if (apsd_done && (apsd_res & PM8150B_APSD_CDP_BIT)) {
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_CDP;
		utype = POWER_SUPPLY_USB_TYPE_CDP;
		imax_ma = OPLUS_ICL_CDP_MA;
		pc_on = false;
	} else if (apsd_done && (apsd_res & PM8150B_APSD_SDP_BIT)) {
		if (!sdp_settled) {
			online = false;
			pending = true;
			ptype = POWER_SUPPLY_TYPE_UNKNOWN;
			utype = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			imax_ma = OPLUS_ICL_SDP_MA;
			pc_on = false;
		} else {
			online = true;
			ptype = POWER_SUPPLY_TYPE_USB;
			utype = POWER_SUPPLY_USB_TYPE_SDP;
			imax_ma = OPLUS_ICL_SDP_MA;
			pc_on = true;
		}
	} else if (!apsd_done && !apsd_expired) {
		online = false;
		pending = true;
		ptype = POWER_SUPPLY_TYPE_UNKNOWN;
		utype = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		imax_ma = OPLUS_ICL_SDP_MA;
		pc_on = false;
	} else if (tcpm_imax_ua >= 1500000) {
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_DCP;
		utype = POWER_SUPPLY_USB_TYPE_C;
		imax_ma = tcpm_imax_ua / 1000;
		pc_on = false;
	} else if (enum_done) {
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB;
		utype = POWER_SUPPLY_USB_TYPE_SDP;
		imax_ma = OPLUS_ICL_SDP_MA;
		pc_on = true;
	} else {
		/* Unclassified / floating wall charger after APSD timeout: treat as AC, not PC USB */
		online = true;
		ptype = POWER_SUPPLY_TYPE_USB_DCP;
		utype = POWER_SUPPLY_USB_TYPE_DCP;
		imax_ma = tcpm_imax_ua > 0 ? (tcpm_imax_ua / 1000) : 1000;
		pc_on = false;
	}

	/* Never infer a PD contract from high VBUS or a latched VOOC rating. */
	if (present && online && !pc_on && !hold && !g_oplus_chg.sv_active &&
	    !g_oplus_chg.sv_ing) {
		if (ptype == POWER_SUPPLY_TYPE_USB_PD && tcpm_pd) {
			if (tcpm_online > 0 && tcpm_limit_ua > 0 &&
			    tcpm_imax_ua > 0)
				tcpm_pd_icl_ma = min(tcpm_limit_ua, tcpm_imax_ua) / 1000;
			else if (tcpm_online > 0 && tcpm_limit_ua > 0)
				tcpm_pd_icl_ma = tcpm_limit_ua / 1000;
			imax_ma = tcpm_pd_icl_ma > 0 ? tcpm_pd_icl_ma :
				  OPLUS_ICL_SDP_MA;
			bypass_icl_ma = tcpm_pd_icl_ma;
		} else {
			tcpm_pd = false;
			if (ptype == POWER_SUPPLY_TYPE_USB_DCP)
				bypass_icl_ma = min(imax_ma, OPLUS_ICL_DCP_MA);
		}
	} else {
		tcpm_pd = false;
	}

	if (!tcpm_pd) {
		b->pd_since_jiffies = 0;
	} else {
		if (!b->pd_since_jiffies)
			b->pd_since_jiffies = jiffies;
		pd_settling = vmax_mv < 7500 && vbus_mv < 7500 &&
			      time_before(jiffies,
					  b->pd_since_jiffies +
					  msecs_to_jiffies(BRIDGE_PD_SETTLE_MS));
	}

	oplus_bms_get_cached_snapshot(&snap);

	next_vbus_mv = present ? vbus_mv : 0;
	next_vmax_mv = present ? vmax_mv : 0;

	mutex_lock(&b->lock);
	if (b->usb_present != present || b->usb_online != online ||
	    b->usb_psy_type != ptype || b->usb_sub_type != utype ||
	    b->pc_online != pc_on || (pc_on && b->imax_ma != imax_ma) ||
	    b->vmax_mv != next_vmax_mv ||
	    (b->vbus_mv >= 7500) != (next_vbus_mv >= 7500) ||
	    b->bypass_icl_ma != bypass_icl_ma ||
	    b->tcpm_pd_active != tcpm_pd ||
	    b->tcpm_pd_icl_ma != tcpm_pd_icl_ma)
		changed = true;

	b->apsd_pending = pending;
	pd_settle_done = b->pd_settling && !pd_settling;
	b->pd_settling = pd_settling;
	b->usb_present = present;
	b->usb_online = online;
	b->pc_online = pc_on;
	b->usb_psy_type = ptype;
	b->usb_sub_type = utype;
	b->usb_desc.type = ptype;
	b->vbus_mv = next_vbus_mv;
	b->vmax_mv = next_vmax_mv;
	b->ibus_ma = present ? mp_ibus_ma : 0;
	b->imax_ma = imax_ma;
	b->bypass_icl_ma = bypass_icl_ma;
	b->tcpm_pd_active = tcpm_pd;
	b->tcpm_pd_icl_ma = tcpm_pd_icl_ma;
	b->apsd_status = apsd_sts;
	b->apsd_result = apsd_res;
	b->usbin_rt_sts = rt_sts;

	bstat = compute_batt_status(b, &snap);
	soc = snap.valid ? snap.soc : b->last_soc;
	if (b->last_batt_status != bstat || b->last_soc != soc)
		changed = true;
	b->last_batt_status = bstat;
	b->last_soc = soc;
	mutex_unlock(&b->lock);

	if (changed) {
		if (b->usb_psy)
			power_supply_changed(b->usb_psy);
		if (b->pc_psy)
			power_supply_changed(b->pc_psy);
		if (b->batt_psy)
			power_supply_changed(b->batt_psy);
		oplus_chg_kick_monitor_immediate();
	} else if (pd_settle_done) {
		oplus_chg_kick_monitor_immediate();
	}
}

/* ---------------- "usb" Power Supply ---------------- */
static enum power_supply_property bridge_usb_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_TYPE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int bridge_usb_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct oplus_psy_bridge *b = power_supply_get_drvdata(psy);

	mutex_lock(&b->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = b->usb_present ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = b->usb_online ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_TYPE:
		val->intval = b->usb_psy_type;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = b->usb_sub_type;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = b->vbus_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = b->vmax_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = b->ibus_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = b->imax_ma * 1000;
		break;
	default:
		mutex_unlock(&b->lock);
		return -EINVAL;
	}
	mutex_unlock(&b->lock);
	return 0;
}

/* ---------------- "pc_port" Power Supply ---------------- */
static enum power_supply_property bridge_pc_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_TYPE,
};

static int bridge_pc_get_prop(struct power_supply *psy,
			      enum power_supply_property psp,
			      union power_supply_propval *val)
{
	struct oplus_psy_bridge *b = power_supply_get_drvdata(psy);

	mutex_lock(&b->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = b->pc_online ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_TYPE:
		val->intval = POWER_SUPPLY_TYPE_USB;
		break;
	default:
		mutex_unlock(&b->lock);
		return -EINVAL;
	}
	mutex_unlock(&b->lock);
	return 0;
}

static const struct power_supply_desc bridge_pc_desc = {
	.name = "pc_port",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = bridge_pc_props,
	.num_properties = ARRAY_SIZE(bridge_pc_props),
	.get_property = bridge_pc_get_prop,
};

/* ---------------- "battery" Power Supply ---------------- */
static enum power_supply_property bridge_batt_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
};

static int bridge_batt_get_prop(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct oplus_psy_bridge *b = power_supply_get_drvdata(psy);
	struct oplus_bms_snapshot snap = { };
	int rc;

	rc = oplus_bms_get_cached_snapshot(&snap);
	if (rc || !snap.valid)
		oplus_bms_poll_snapshot(&snap);

	mutex_lock(&b->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = compute_batt_status(b, &snap);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		if (snap.valid && snap.temp_deci > OPLUS_TEMP_MAX_CHARGE_DECI)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (snap.valid && snap.temp_deci < OPLUS_TEMP_MIN_CHARGE_DECI)
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (snap.valid && snap.vpack_mv >= OPLUS_VPACK_HARD_OVP_MV)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = snap.valid ? snap.soc : 50;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		if (!snap.valid)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (snap.soc >= 100)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else if (snap.soc >= 80)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else if (snap.soc >= 20)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (snap.soc >= 5)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = snap.valid ? (snap.vpack_mv * 1000) : 7600000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* Signed mA like the vendor driver, negative = charging */
		val->intval = snap.valid ? -snap.ibatt_ma : 0;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = snap.valid ? snap.temp_deci : 250;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (!snap.valid || snap.fcc_uah <= 0) {
			mutex_unlock(&b->lock);
			return -ENODATA;
		}
		val->intval = snap.fcc_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (!snap.valid) {
			mutex_unlock(&b->lock);
			return -ENODATA;
		}
		val->intval = snap.design_mah * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = snap.valid ? snap.rm_uah : 0;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		{
			bool sv_active = false;
			int vbus_mv = 0;

			oplus_bms_get_fastchg_state(&sv_active, &vbus_mv);
			if (sv_active)
				val->intval = 10000;
			else if (b->usb_present && b->vbus_mv > 0)
				val->intval = b->vbus_mv;
			else if (b->usb_present && vbus_mv > 0)
				val->intval = vbus_mv;
			else
				val->intval = 0;
		}
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = (snap.valid && snap.cycle_count >= 0) ? snap.cycle_count : 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = (g_oplus_chg.last_fcc_ma > 0 ?
			       g_oplus_chg.last_fcc_ma : OPLUS_FCC_NORMAL_5V_MA) * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		val->intval = OPLUS_VFLOAT_NORMAL_MV * OPLUS_CELL_COUNT * 1000;
		break;
	default:
		mutex_unlock(&b->lock);
		return -EINVAL;
	}
	mutex_unlock(&b->lock);
	return 0;
}

static const struct power_supply_desc bridge_batt_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = bridge_batt_props,
	.num_properties = ARRAY_SIZE(bridge_batt_props),
	.get_property = bridge_batt_get_prop,
};

static int bridge_psy_notifier(struct notifier_block *nb,
			       unsigned long event, void *data)
{
	struct oplus_psy_bridge *b = container_of(nb, struct oplus_psy_bridge, psy_nb);
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;

	if (!strncmp(psy->desc->name, "tcpm-source-psy-", 16))
		mod_delayed_work(system_freezable_wq, &b->poll_work, 0);
	else if (!strcmp(psy->desc->name, "bms"))
		mod_delayed_work(system_freezable_wq, &b->poll_work,
				 msecs_to_jiffies(100));

	return NOTIFY_OK;
}

static void bridge_poll_work_fn(struct work_struct *work)
{
	struct oplus_psy_bridge *b =
		container_of(work, struct oplus_psy_bridge, poll_work.work);
	unsigned int next_ms;

	oplus_psy_bridge_refresh(b);
	next_ms = (b->apsd_pending || b->pd_settling) ?
		  BRIDGE_FAST_POLL_MS : BRIDGE_POLL_MS;
	queue_delayed_work(system_freezable_wq, &b->poll_work,
			   msecs_to_jiffies(next_ms));
}

static int oplus_psy_bridge_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct oplus_psy_bridge *b;
	struct power_supply_config cfg = { };
	int rc;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->dev = dev;
	b->usbin_base = 0x1300;
	if (of_property_read_u32(dev->of_node, "qcom,usbin-base", &b->usbin_base))
		of_property_read_u32(dev->of_node, "reg", &b->usbin_base);

	if (of_property_present(dev->of_node, "qcom,typec")) {
		struct device_node *typec_np = of_parse_phandle(dev->of_node, "qcom,typec", 0);
		struct platform_device *typec_pdev;

		if (typec_np) {
			typec_pdev = of_find_device_by_node(typec_np);
			of_node_put(typec_np);
			if (!typec_pdev)
				return -EPROBE_DEFER;
			b->regmap = typec_pdev->dev.parent ?
				    dev_get_regmap(typec_pdev->dev.parent, NULL) : NULL;
			put_device(&typec_pdev->dev);
			if (!b->regmap)
				return -EPROBE_DEFER;
		}
	} else {
		b->regmap = dev_get_regmap(dev->parent, NULL);
	}
	if (!b->regmap)
		dev_warn(dev, "PM8150B regmap unavailable; APSD fallback to TCPM/MP2650\n");

	mutex_init(&b->lock);
	b->usb_psy_type = POWER_SUPPLY_TYPE_UNKNOWN;
	b->usb_sub_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	b->last_batt_status = -1;
	b->last_soc = -1;

	b->usb_desc.name = "usb";
	b->usb_desc.type = POWER_SUPPLY_TYPE_UNKNOWN;
	b->usb_desc.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
				BIT(POWER_SUPPLY_USB_TYPE_SDP) |
				BIT(POWER_SUPPLY_USB_TYPE_CDP) |
				BIT(POWER_SUPPLY_USB_TYPE_DCP) |
				BIT(POWER_SUPPLY_USB_TYPE_C) |
				BIT(POWER_SUPPLY_USB_TYPE_PD) |
				BIT(POWER_SUPPLY_USB_TYPE_PD_PPS);
	b->usb_desc.properties = bridge_usb_props;
	b->usb_desc.num_properties = ARRAY_SIZE(bridge_usb_props);
	b->usb_desc.get_property = bridge_usb_get_prop;

	cfg.drv_data = b;
	cfg.fwnode = dev_fwnode(dev);

	b->usb_psy = devm_power_supply_register(dev, &b->usb_desc, &cfg);
	if (IS_ERR(b->usb_psy))
		return dev_err_probe(dev, PTR_ERR(b->usb_psy), "failed to register usb psy\n");

	b->pc_psy = devm_power_supply_register(dev, &bridge_pc_desc, &cfg);
	if (IS_ERR(b->pc_psy))
		return dev_err_probe(dev, PTR_ERR(b->pc_psy), "failed to register pc_port psy\n");

	b->batt_psy = devm_power_supply_register(dev, &bridge_batt_desc, &cfg);
	if (IS_ERR(b->batt_psy))
		return dev_err_probe(dev, PTR_ERR(b->batt_psy), "failed to register battery psy\n");

	INIT_DELAYED_WORK(&b->poll_work, bridge_poll_work_fn);
	oplus_psy_bridge_refresh(b);
	b->psy_nb.notifier_call = bridge_psy_notifier;
	rc = power_supply_reg_notifier(&b->psy_nb);
	if (rc)
		dev_warn(dev, "power_supply_reg_notifier failed: %d\n", rc);

	platform_set_drvdata(pdev, b);
	mutex_lock(&bridge_lock);
	g_bridge = b;
	mutex_unlock(&bridge_lock);
	queue_delayed_work(system_freezable_wq, &b->poll_work, msecs_to_jiffies(500));

	dev_info(dev, "SM8250 6.18 charging PSY bridge online (usbin=0x%x present=%d type=%d vbus=%dmV apsd=0x%02x)\n",
		 b->usbin_base, b->usb_present ? 1 : 0, b->usb_psy_type,
		 b->vbus_mv, b->apsd_result);
	return 0;
}

static void oplus_psy_bridge_remove(struct platform_device *pdev)
{
	struct oplus_psy_bridge *b = platform_get_drvdata(pdev);

	mutex_lock(&bridge_lock);
	if (g_bridge == b)
		g_bridge = NULL;
	mutex_unlock(&bridge_lock);
	power_supply_unreg_notifier(&b->psy_nb);
	cancel_delayed_work_sync(&b->poll_work);
}

static const struct of_device_id oplus_psy_bridge_of_match[] = {
	{ .compatible = "oplus,sm8250-usbin-bridge" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_psy_bridge_of_match);

static int oplus_psy_bridge_resume(struct device *dev)
{
	struct oplus_psy_bridge *b = dev_get_drvdata(dev);

	if (b)
		mod_delayed_work(system_freezable_wq, &b->poll_work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(oplus_psy_bridge_pm_ops,
				NULL, oplus_psy_bridge_resume);

static struct platform_driver oplus_psy_bridge_driver = {
	.driver = {
		.name = "oplus-sm8250-usbin-bridge",
		.of_match_table = oplus_psy_bridge_of_match,
		.pm = pm_sleep_ptr(&oplus_psy_bridge_pm_ops),
	},
	.probe = oplus_psy_bridge_probe,
	.remove = oplus_psy_bridge_remove,
};
module_platform_driver(oplus_psy_bridge_driver);

MODULE_DESCRIPTION("SM8250 6.18 PM8150B/TCPM/MP2650/BQ28Z610 Power Supply Bridge");
MODULE_LICENSE("GPL");
