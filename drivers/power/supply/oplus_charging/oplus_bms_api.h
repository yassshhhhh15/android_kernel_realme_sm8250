/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared cross-module ABI contract between oplus_bq28z610_bms (boot ramdisk)
 * and oplus_fastchg (vendor) for zero-blocking i2c-3 bus gating and 2S
 * per-cell telemetry.
 */
#ifndef _OPLUS_BMS_API_H_
#define _OPLUS_BMS_API_H_

#include <linux/types.h>

struct oplus_bms_snapshot {
	bool valid;
	bool cells_valid;
	u64 timestamp_ns;	/* ktime_get_boottime_ns() */
	int soc;		/* 0..100 % */
	int vpack_mv;		/* mV (2S pack total) */
	int cell1_mv;		/* mV (BQ28Z610 DAStatus1 cell 1) */
	int cell2_mv;		/* mV (BQ28Z610 DAStatus1 cell 2) */
	int vcell_max_mv;	/* max(cell1, cell2), fallback vpack/2 */
	int vcell_min_mv;	/* min(cell1, cell2), fallback vpack/2 */
	int cell_diff_mv;	/* abs(cell1 - cell2), 0 if !cells_valid */
	int ibatt_ma;		/* mA (positive = charging) */
	int temp_deci;		/* 0.1 degC */
	int soh;		/* percent, -1 until sampled */
	int design_mah;
	int hmac;		/* 1 matched, 0 mismatched, negative unavailable */
	int fcc_uah;
	int rm_uah;
	int cycle_count;
	/* Read-only gauge battinfo (BQ28Z610 VDM 0x70 / MAC 0x75). */
	int qmax1;		/* cell1 Qmax, -1 unavailable */
	int qmax2;		/* cell2 Qmax, -1 unavailable */
	int battinfo_valid;	/* 1 if VDM battinfo read succeeded */
	int ui_soh;		/* gauge-stored UI SOH, -1 unavailable */
	int ui_cc;		/* gauge-stored UI cycle count, -1 unavailable */
	int used_flag;		/* gauge-stored used flag, -1 unavailable */
	int first_usage_date;	/* raw packed date, -1 unavailable */
	int manu_date;		/* raw packed manufacture date, -1 unavailable */
	int battinfo_err;	/* 0 ok, else last VDM read error */
	u8 battinfo_hdr[2];
	u8 battinfo_chk[4];
	u8 battinfo_raw[26];
	u16 flags;
	u16 device_type;
};

/*
 * Control whether normal power_supply / IIO readers are permitted to issue
 * live I2C transactions on the shared gauge/RK826 bus.  When set to false,
 * this function waits for any in-flight gauge I2C transfer to finish before
 * returning, and subsequent sysfs/IIO reads serve the cached snapshot with
 * zero I2C traffic and zero blocking.
 */
void oplus_bms_set_allow_reading(bool allow);
bool oplus_bms_get_allow_reading(void);

/*
 * Synchronously refresh all pack + per-cell registers in one serialized I2C
 * burst (intended for RK826 0x58/0x53 windows and normal-mode polling) and
 * copy the updated snapshot to @out if non-NULL.
 */
int oplus_bms_sync_refresh(struct oplus_bms_snapshot *out);

/* Normal monitor polling respects both cache age and MCU bus ownership. */
int oplus_bms_poll_snapshot(struct oplus_bms_snapshot *out);

/*
 * Return the most recent cached telemetry snapshot without touching I2C.
 */
int oplus_bms_get_cached_snapshot(struct oplus_bms_snapshot *out);

/*
 * Lightweight lockless fastchg status bridge for qpnp-smb5-main.ko:
 * avoids false PM8150B single-cell OVP/Full during active SuperVOOC and
 * supplies real-time charger VBUS (mV) for battery/charge_now.
 */
void oplus_bms_set_fastchg_state(bool sv_active, int chg_vbus_mv);
void oplus_bms_get_fastchg_state(bool *sv_active, int *chg_vbus_mv);

#endif /* _OPLUS_BMS_API_H_ */
