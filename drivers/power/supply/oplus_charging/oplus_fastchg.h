/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_FASTCHG_H_
#define _OPLUS_FASTCHG_H_

#include <linux/atomic.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "oplus_bms_api.h"
#include "oplus_plc.h"

/* OPLUS charger subtype enum (matches ColorOS 17 charger-V6 HAL) */
enum oplus_charger_subtype {
	OPLUS_CHG_SUBTYPE_DEFAULT = 0,
	OPLUS_CHG_SUBTYPE_VOOC = 1,
	OPLUS_CHG_SUBTYPE_SVOOC = 2,
	OPLUS_CHG_SUBTYPE_PD = 3,
	OPLUS_CHG_SUBTYPE_QC = 4,
	OPLUS_CHG_SUBTYPE_PPS = 5,
};

/* OPLUS VOOC project type (SM8250 DT: qcom,vooc_project = <3>) */
#define OPLUS_VOOC_PROJECT_65W_2S		3
#define OPLUS_VOOC_PROJECT_80W_2S		7
#define OPLUS_UI_POWER_SHOW_LIMIT_MW	33000

/* SM8250 2S pack hard safety limits (from PEDM00/20061 effective DT) */
#define OPLUS_CELL_COUNT			2
#define OPLUS_VFLOAT_NORMAL_MV		4435	/* 8870 mV pack */
#define OPLUS_VFLOAT_WARM_MV		4130	/* 8260 mV pack */
#define OPLUS_VFLOAT_COLD_MV		3980	/* 7960 mV pack */
#define OPLUS_VPACK_HARD_OVP_MV		9150	/* 4575 mV/cell hard stop (2S 4.45V + IR drop headroom) */
#define OPLUS_VCELL_HARD_OVP_MV		4550	/* Per-cell hard OVP from BQ28Z610 DAStatus1 */
#define OPLUS_VCELL_MAX_DIFF_MV		350	/* Max allowed 2S cell imbalance */
#define OPLUS_VOOC_CHECK_CHARGER_OUT_MS	3000	/* Stock 4.19 oplus_vooc_check_charger_out delay */
#define OPLUS_VPACK_MIN_PLAUSIBLE_MV	5000
#define OPLUS_VPACK_MAX_PLAUSIBLE_MV	9500

/* End of charge, the charger chip does not do it. Values of the vendor kernel */
#define OPLUS_VFULL_NORMAL_MV		4385
#define OPLUS_VFULL_WARM_MV		4080
#define OPLUS_VFULL_OVER_MV		18	/* above the float voltage */
#define OPLUS_ITERM_MA			135
#define OPLUS_FULL_SECS			30
#define OPLUS_FULL_IDLE_SECS		60	/* the system takes all of the input */
#define OPLUS_RECHG_MV			100	/* below the float voltage */
#define OPLUS_RECHG_COOL_MV		200
#define OPLUS_RECHG_SECS		25
#define OPLUS_CHG_MAX_SECS		36000

#define OPLUS_TEMP_MIN_CHARGE_DECI	(-20)	/* -2.0 C hard cutoff */
#define OPLUS_TEMP_COLD_DECI		0	/*  0.0 C */
#define OPLUS_TEMP_LITTLE_COLD_DECI	50	/*  5.0 C */
#define OPLUS_TEMP_COOL_DECI		120	/* 12.0 C */
#define OPLUS_TEMP_WARM_DECI		450	/* 45.0 C */
#define OPLUS_TEMP_MAX_CHARGE_DECI	530	/* 53.0 C hard cutoff */
#define OPLUS_TEMP_MIN_PLAUSIBLE_DECI	(-300)
#define OPLUS_TEMP_MAX_PLAUSIBLE_DECI	800

#define OPLUS_FCC_COLD_MA			300
#define OPLUS_FCC_WARM_MA			600
#define OPLUS_FCC_NORMAL_5V_MA		1100
#define OPLUS_FCC_PD_COOL_MA		1450
#define OPLUS_FCC_PD_NORMAL_MA		2000
#define OPLUS_ICL_SDP_MA			500

/* Temperature of the USB connector in degrees Celsius, limits of the vendor kernel */
#define OPLUS_PORT_SENSORS		2
#define OPLUS_PORT_TEMP_MAX		57
#define OPLUS_PORT_TEMP_RECOVER		55
#define OPLUS_PORT_BATT_HOT		50	/* then the limit follows the battery */
#define OPLUS_PORT_BATT_GAP		7
#define OPLUS_PORT_RISE_GAP		15	/* above the battery, and rising */
#define OPLUS_PORT_RISE			3
#define OPLUS_PORT_TEMP_VALID_MIN	30
#define OPLUS_PORT_TEMP_VALID_MAX	100
#define OPLUS_ICL_CDP_MA			1500
#define OPLUS_ICL_DCP_MA			2000
#define OPLUS_ICL_PD_9V_MA		2000
#define OPLUS_ICL_BYPASS_MAX_MA		2500
#define OPLUS_ICL_VOOC_5V_MA		3000

#define OPLUS_VOOC_ALLOW_TEMP_MIN_DECI	0	/*  0.0 C */
#define OPLUS_VOOC_ALLOW_TEMP_MAX_DECI	500	/* 50.0 C */
#define OPLUS_VOOC_NORMAL_HIGH_TEMP_DECI	430	/* 43.0 C */
#define OPLUS_VOOC_ALLOW_SOC_MIN		1
#define OPLUS_VOOC_ALLOW_SOC_MAX		90

/* BQ28Z610 / BQ27541 VOOC device_type bit (stock oplus_bq27541.h: 0) */
#define OPLUS_DEVICE_TYPE_FOR_VOOC_BQ27541	0

/* RK826 D+/D- switch modes */
#define OPLUS_SWITCH_NORMAL_MODE		0
#define OPLUS_SWITCH_VOOC_MODE		1

/* DA9313 work modes */
#define OPLUS_DA9313_MODE_FIXED		0
#define OPLUS_DA9313_MODE_AUTO		1

struct oplus_chg_telemetry {
	bool valid;
	bool cells_valid;
	u64 bms_ts_ns;
	int soc;		/* 0..100 % */
	int vpack_mv;		/* mV (2S pack) */
	int vcell_mv;		/* mV (max cell or pack / 2) */
	int cell1_mv;		/* mV (BQ28Z610 DAStatus1 cell 1) */
	int cell2_mv;		/* mV (BQ28Z610 DAStatus1 cell 2) */
	int vcell_max_mv;
	int vcell_min_mv;
	int cell_diff_mv;
	int ibatt_ma;		/* mA (positive = charging) */
	int temp_deci;		/* 0.1 degC */
	int fcc_uah;
	int rm_uah;
	int cycle_count;
	int batt_status;	/* POWER_SUPPLY_STATUS_* */
	int usb_online;
	int usb_present;
	int usb_type;		/* POWER_SUPPLY_TYPE_* */
	int usb_vbus_mv;
	int usb_ibus_ma;
	int pc_port_online;
	int pd_usb_icl_ma;
};

struct oplus_fastchg_state {
	struct mutex lock;

	/* Module parameters / user controls */
	bool mmi_charging_enable;
	bool usb_port_hot;	/* charging stopped to protect the connector */
	int cool_down;
	int normal_cool_down;
	bool limit_enabled;
	bool limit_force;
	bool limit_cutoff;
	int limit_soc;
	int recharge_soc;
	int limit_caller;
	int limit_samples;
	u64 limit_sample_ns;

	/* End of charge */
	bool batt_full;
	bool chg_overtime;	/* until the charger is unplugged */
	u64 full_sample_ns;
	u64 full_since_ns;
	u64 rechg_since_ns;
	u64 chg_time_ns;

	struct oplus_plc_request plc;
	bool plc_bypass_active;
	int plc_status;
	unsigned long plc_last_feed;

	/* V11 hints, independent of the enforced charge-limit tuple. */
	int chg_path;
	int rechg_soc;
	bool rechg_enabled;
	bool rechg_tuple;
	int boot_completed;
	int otg_switch;
	bool otg_active;

	/* Hardware readiness */
	bool mp2650_ready;
	bool da9313_ready;
	bool rk826_ready;
	int vooc_project;

	/* Active charging state */
	bool sv_active;		/* SuperVOOC/VOOC handshake active */
	bool sv_ing;		/* SuperVOOC/VOOC high-power charging */
	bool sv_to_normal;	/* Exited SVOOC to normal taper (4.19 fastchg_to_normal) */
	bool sv_to_warm;	/* Exited SVOOC due to warm temp (4.19 fastchg_to_warm) */
	bool sv_dummy_started;	/* Recoverable SVOOC drop (4.19 fastchg_dummy_started) */
	bool sv_transition_keep;/* 3s 10V->5V transition hold (4.19 check_charger_out) */
	bool allow_i2c_reading;	/* False during RK826 private window */
	int fast_chg_type;	/* Adapter ID or subtype */
	int protocol_type;	/* enum oplus_charger_subtype */
	int adapter_power_mw;	/* 0, 10000, 18000, 30000, 50000, 65000 */
	int ui_power_mw;	/* Displayed wattage in mW */
	int notify_code;	/* OPLUS battery_notify_code bitmask */
	int last_vfloat_mv;
	int last_fcc_ma;
	int last_icl_ma;
	bool mp2650_suspended;
	bool mp2650_chg_enabled;

	struct oplus_chg_telemetry telem;
};

extern struct oplus_fastchg_state g_oplus_chg;
extern bool oplus_enable_mp2650_ctrl;
extern bool oplus_enable_svooc;
extern int oplus_svooc_max_lvl;
extern bool allow_otg_boost;

/* What the phone supports, the project comes from the device tree */
static inline int oplus_device_power_mw(void)
{
	return g_oplus_chg.vooc_project == OPLUS_VOOC_PROJECT_80W_2S ? 80000 : 65000;
}

static inline bool oplus_chg_enabled(void)
{
	return g_oplus_chg.mmi_charging_enable && !READ_ONCE(g_oplus_chg.usb_port_hot);
}

/* Core telemetry & uevent helpers */
void oplus_chg_eval_limit_locked(const struct oplus_chg_telemetry *t);
int oplus_chg_read_telemetry(struct oplus_chg_telemetry *t);
int oplus_chg_read_telemetry_ex(struct oplus_chg_telemetry *t, bool force_sync);
void oplus_chg_notify_hal_uevent(void);
void oplus_chg_notify_psy_changed(void);
void oplus_chg_kick_monitor_now(void);
void oplus_chg_kick_monitor_immediate(void);
void oplus_chg_sync_bms_state(void);

/* PM8150B / TCPM / MP2650 PSY bridge helpers */
bool oplus_psy_bridge_is_hw_present(void);
void oplus_psy_bridge_kick_refresh(void);
int oplus_psy_bridge_bypass_icl_ma(void);
bool oplus_psy_bridge_get_tcpm_pd_icl_ma(int *icl_ma);
bool oplus_psy_bridge_get_tcpm_pd_voltage(int *vmax_mv, bool *settling);
bool oplus_psy_bridge_get_online_state(bool *usb_online, bool *pc_online,
				       int *psy_type);
int oplus_psy_bridge_dump_summary(char *buf, size_t len);

/* MP2650 API */
int oplus_mp2650_init(void);
void oplus_mp2650_exit(void);
int oplus_mp2650_hw_init(void);
int oplus_mp2650_set_icl_ma(int ma);
int oplus_mp2650_set_fcc_ma(int ma);
int oplus_mp2650_set_vfloat_mv(int mv_per_cell);
int oplus_mp2650_set_vindpm_mv(int mv);
int oplus_mp2650_enable_charging(bool enable);
int oplus_mp2650_suspend_charger(bool suspend);
int oplus_mp2650_kick_wdt(void);
int oplus_mp2650_set_vsys_threshold(u8 val);
int oplus_mp2650_burst_mode_enable(bool enable);
int oplus_mp2650_get_vbus_mv(void);
int oplus_mp2650_get_ibus_ma(void);
int oplus_mp2650_get_port_temp(int sensor);
bool oplus_mp2650_is_vin_pg(void);
int oplus_mp2650_otg_enable(void);
int oplus_mp2650_otg_disable(void);
int oplus_mp2650_otg_is_enabled(void);
int oplus_mp2650_dump_summary(char *buf, size_t len);

/* DA9313 API */
int oplus_da9313_init(void);
void oplus_da9313_exit(void);
int oplus_da9313_set_work_mode(int mode);
int oplus_da9313_dump_summary(char *buf, size_t len);

/* RK826 SuperVOOC/VOOC API */
int oplus_rk826_init(void);
void oplus_rk826_exit(void);
void oplus_rk826_evaluate_switch(const struct oplus_chg_telemetry *t);
void oplus_rk826_abort_fastchg(const char *reason);
int oplus_rk826_dump_summary(char *buf, size_t len);

#endif /* _OPLUS_FASTCHG_H_ */
