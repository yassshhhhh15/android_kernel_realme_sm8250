// SPDX-License-Identifier: GPL-2.0-only
/*
 * MP2650 2S buck-boost charger & DA9313 2S-to-1S switched-cap divider
 * sub-drivers for OPPO SM8250 (PEDM00 / 20061, SM8250, Linux 5.15.197).
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/proc_fs.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "oplus_fastchg.h"

/* ---------------- MP2650 Register Map ---------------- */
#define MP2650_REG_ICL1			0x00
#define MP2650_REG_ICL1_MASK		0x7f
#define MP2650_REG_VINDPM		0x01
#define MP2650_REG_FCC			0x02
#define MP2650_REG_PRE_TERM		0x03
#define MP2650_REG_VFLOAT		0x04
#define MP2650_REG_VFLOAT_MASK		0x7e
#define MP2650_REG_VFLOAT_SHIFT		1
#define MP2650_REG_VFLOAT_OFFSET_0P1MV	37125
#define MP2650_REG_VFLOAT_STEP_0P1MV	125
#define MP2650_REG_RECHG_MASK		BIT(0)
#define MP2650_REG_THERM_IR		0x05
#define MP2650_REG_OTG_VOLT		0x06
#define MP2650_REG_OTG_CURR_CELL	0x07
#define MP2650_REG_CTRL0		0x08
#define MP2650_REG_CTRL0_LEARN_EN	BIT(3)
#define MP2650_REG_CTRL0_CHG_EN		BIT(4)
#define MP2650_REG_CTRL0_OTG_EN		BIT(5)
#define MP2650_REG_CTRL0_WTD_RST	BIT(6)
#define MP2650_REG_CTRL0_REG_RST	BIT(7)
#define MP2650_REG_TIMER		0x09
#define MP2650_REG_TIMER_CHG_EN		BIT(3)
#define MP2650_REG_TIMER_WTD_MASK	(BIT(5) | BIT(4))
#define MP2650_REG_TIMER_WTD_40S	BIT(4)
#define MP2650_REG_TIMER_TERM_EN	BIT(6)
#define MP2650_REG_MISC			0x0b
#define MP2650_REG_MISC_PROCHOT_MASK	(BIT(1) | BIT(0))
#define MP2650_REG_MISC_FREQ_MASK	(BIT(4) | BIT(3))
#define MP2650_REG_MISC_FREQ_800K	BIT(3)
#define MP2650_REG_ICL2			0x0f
#define MP2650_REG_ILIM2_DUR1		0x10
#define MP2650_REG_ILIM2_DUR2		0x11
#define MP2650_REG_STATUS		0x13
#define MP2650_REG_STATUS_VIN_PG	BIT(1)
#define MP2650_REG_FAULT		0x14
#define MP2650_OTG_VBUS_GUARD_MV	2500
#define MP2650_REG_VBUS_L		0x1c
#define MP2650_REG_VBUS_H		0x1d
#define MP2650_REG_IBUS_L		0x1e
#define MP2650_REG_IBUS_H		0x1f
#define MP2650_REG_VSYS_RIPPLE		0x2d
#define MP2650_REG_VSYS_SKIP		0x31
#define MP2650_REG_BURST_MODE		0x3e
#define MP2650_REG_OTG_WORKAROUND	0x3f
#define MP2650_REG_UNLOCK		0x53

struct oplus_mp2650_dev {
	struct i2c_client *client;
	struct device *dev;
	struct mutex i2c_lock;
	int otg_en_gpio;
	struct pinctrl *pinctrl;
	struct pinctrl_state *otg_en_active;
	struct pinctrl_state *otg_en_sleep;
	struct regulator_dev *vbus_rdev;
	struct iio_channel *port_temp[OPLUS_PORT_SENSORS];
	atomic_t suspended;
};

static struct oplus_mp2650_dev *g_mp2650;

bool allow_otg_boost = true;
module_param(allow_otg_boost, bool, 0644);
MODULE_PARM_DESC(allow_otg_boost,
		 "Allow MP2650 2S OTG 5V boost without ColorOS otg_switch (default: 1)");

static int mp2650_read_byte(struct oplus_mp2650_dev *mp, u8 reg, u8 *val)
{
	int ret, retry;

	if (!mp || !mp->client)
		return -ENODEV;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_smbus_read_byte_data(mp->client, reg);
		if (ret >= 0) {
			*val = (u8)ret;
			return 0;
		}
		usleep_range(5000, 6000);
	}
	return ret;
}

static int mp2650_write_byte(struct oplus_mp2650_dev *mp, u8 reg, u8 val)
{
	int ret, retry;

	if (!mp || !mp->client)
		return -ENODEV;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_smbus_write_byte_data(mp->client, reg, val);
		if (ret >= 0)
			return 0;
		usleep_range(5000, 6000);
	}
	return ret;
}

static int mp2650_update_bits_locked(struct oplus_mp2650_dev *mp, u8 reg,
				     u8 mask, u8 val)
{
	u8 cur = 0;
	int ret;

	ret = mp2650_read_byte(mp, reg, &cur);
	if (ret)
		return ret;
	cur = (cur & ~mask) | (val & mask);
	return mp2650_write_byte(mp, reg, cur);
}

static int mp2650_update_bits(u8 reg, u8 mask, u8 val)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	int ret;

	if (!mp || atomic_read(&mp->suspended))
		return -ENODEV;

	mutex_lock(&mp->i2c_lock);
	ret = mp2650_update_bits_locked(mp, reg, mask, val);
	mutex_unlock(&mp->i2c_lock);
	return ret;
}

int oplus_mp2650_set_icl_ma(int ma)
{
	u8 code;
	int ret;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	ma = clamp(ma, 100, 3000);
	code = (u8)(ma / 50);

	mutex_lock(&g_mp2650->i2c_lock);
	ret = mp2650_update_bits_locked(g_mp2650, MP2650_REG_ICL1,
					MP2650_REG_ICL1_MASK, code);
	if (!ret)
		ret = mp2650_update_bits_locked(g_mp2650, MP2650_REG_ICL2,
						MP2650_REG_ICL1_MASK, code);
	mutex_unlock(&g_mp2650->i2c_lock);
	if (!ret)
		g_oplus_chg.last_icl_ma = ma;
	return ret;
}

int oplus_mp2650_set_fcc_ma(int ma)
{
	u8 code;
	int ret;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	ma = clamp(ma, 100, OPLUS_FCC_PD_NORMAL_MA);
	code = (u8)(ma / 50);

	ret = mp2650_update_bits(MP2650_REG_FCC, 0xff, code);
	if (!ret)
		g_oplus_chg.last_fcc_ma = ma;
	return ret;
}

int oplus_mp2650_set_vfloat_mv(int mv_per_cell)
{
	int tmp;
	int ret;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	/* Hard 2S cell float clamp: never exceed 4435 mV/cell (8870 mV pack) */
	if (mv_per_cell > 5000)
		mv_per_cell /= 2;
	mv_per_cell = clamp(mv_per_cell, 3900, OPLUS_VFLOAT_NORMAL_MV);

	tmp = (mv_per_cell * 10 - MP2650_REG_VFLOAT_OFFSET_0P1MV) /
	      MP2650_REG_VFLOAT_STEP_0P1MV;
	if (tmp < 0)
		tmp = 0;
	if (tmp > 0x3f)
		tmp = 0x3f;

	ret = mp2650_update_bits(MP2650_REG_VFLOAT, MP2650_REG_VFLOAT_MASK,
				 (u8)(tmp << MP2650_REG_VFLOAT_SHIFT));
	if (!ret)
		g_oplus_chg.last_vfloat_mv = mv_per_cell;
	return ret;
}

int oplus_mp2650_set_vindpm_mv(int mv)
{
	u8 code;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	mv = clamp(mv, 3800, 14000);
	code = (u8)(mv / 100);
	return mp2650_update_bits(MP2650_REG_VINDPM, 0xff, code);
}

int oplus_mp2650_enable_charging(bool enable)
{
	int ret;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	ret = mp2650_update_bits(MP2650_REG_CTRL0, MP2650_REG_CTRL0_CHG_EN,
				 enable ? MP2650_REG_CTRL0_CHG_EN : 0);
	if (!ret)
		g_oplus_chg.mp2650_chg_enabled = enable;
	return ret;
}

int oplus_mp2650_suspend_charger(bool suspend)
{
	int ret;

	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	ret = mp2650_update_bits(MP2650_REG_CTRL0, MP2650_REG_CTRL0_LEARN_EN,
				 suspend ? MP2650_REG_CTRL0_LEARN_EN : 0);
	if (!ret)
		g_oplus_chg.mp2650_suspended = suspend;
	return ret;
}

/* Returns the temperature in degrees Celsius, or a negative error */
int oplus_mp2650_get_port_temp(int sensor)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	int ret, val;

	if (!mp || !mp->port_temp[sensor])
		return -ENODEV;

	ret = iio_read_channel_processed(mp->port_temp[sensor], &val);
	if (ret < 0)
		return ret;

	/* Below zero is not of interest here, and an open sensor reads as -40 */
	return max(val, 0) / 1000;
}

int oplus_mp2650_kick_wdt(void)
{
	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	return mp2650_update_bits(MP2650_REG_CTRL0, MP2650_REG_CTRL0_WTD_RST,
				  MP2650_REG_CTRL0_WTD_RST);
}

int oplus_mp2650_set_vsys_threshold(u8 val)
{
	if (!g_mp2650 || !oplus_enable_mp2650_ctrl)
		return 0;

	return mp2650_update_bits(MP2650_REG_VSYS_SKIP, 0xff, val);
}

int oplus_mp2650_burst_mode_enable(bool enable)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	int ret;

	if (!mp || !oplus_enable_mp2650_ctrl || atomic_read(&mp->suspended))
		return 0;

	mutex_lock(&mp->i2c_lock);
	ret = mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x95);
	if (!ret)
		ret = mp2650_write_byte(mp, MP2650_REG_BURST_MODE,
					enable ? 0x00 : 0x80);
	if (!ret)
		ret = mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x00);
	mutex_unlock(&mp->i2c_lock);
	return ret;
}

int oplus_mp2650_get_vbus_mv(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	u8 lo = 0, hi = 0;
	int ret;

	if (!mp || atomic_read(&mp->suspended))
		return -ENODEV;

	mutex_lock(&mp->i2c_lock);
	ret = mp2650_read_byte(mp, MP2650_REG_VBUS_L, &lo);
	if (!ret)
		ret = mp2650_read_byte(mp, MP2650_REG_VBUS_H, &hi);
	mutex_unlock(&mp->i2c_lock);
	if (ret)
		return ret;

	return (hi * 100) + ((lo >> 6) * 25);
}

int oplus_mp2650_get_ibus_ma(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	u8 lo = 0, hi = 0;
	int ret;

	if (!mp || atomic_read(&mp->suspended))
		return -ENODEV;

	mutex_lock(&mp->i2c_lock);
	ret = mp2650_read_byte(mp, MP2650_REG_IBUS_L, &lo);
	if (!ret)
		ret = mp2650_read_byte(mp, MP2650_REG_IBUS_H, &hi);
	mutex_unlock(&mp->i2c_lock);
	if (ret)
		return ret;

	/* 25 mA/LSB in high byte + 6.25 mA/step in low[7:6] */
	return (hi * 25) + (((lo >> 6) * 625) / 100);
}

static void mp2650_set_otg_en_gpio(struct oplus_mp2650_dev *mp, bool enable)
{
	if (!mp || !gpio_is_valid(mp->otg_en_gpio))
		return;

	if (enable) {
		gpio_direction_output(mp->otg_en_gpio, 1);
		if (!IS_ERR_OR_NULL(mp->pinctrl) && !IS_ERR_OR_NULL(mp->otg_en_active))
			pinctrl_select_state(mp->pinctrl, mp->otg_en_active);
	} else {
		gpio_direction_output(mp->otg_en_gpio, 0);
		if (!IS_ERR_OR_NULL(mp->pinctrl) && !IS_ERR_OR_NULL(mp->otg_en_sleep))
			pinctrl_select_state(mp->pinctrl, mp->otg_en_sleep);
	}
}

int oplus_mp2650_otg_enable(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	u8 status_reg = 0;
	u8 reg3f = 0;
	int vbus_mv;
	int ret, retry;

	if (!mp || !oplus_enable_mp2650_ctrl)
		return 0;

	if (g_oplus_chg.otg_active)
		return 0;

	if (!allow_otg_boost && !g_oplus_chg.otg_switch) {
		dev_info_ratelimited(mp->dev,
			"mp2650: OTG boost gated off (allow_otg_boost=0, otg_switch=0)\n");
		return -EPERM;
	}

	if (atomic_read(&mp->suspended))
		return -EBUSY;

	/* Fail-closed VBUS collision interlock before asserting 2S OTG 5V boost */
	mutex_lock(&mp->i2c_lock);
	ret = mp2650_read_byte(mp, MP2650_REG_STATUS, &status_reg);
	mutex_unlock(&mp->i2c_lock);
	if (ret) {
		dev_warn(mp->dev,
			 "mp2650: refusing OTG boost; status read failed (%d)\n", ret);
		return ret;
	}
	if (status_reg & MP2650_REG_STATUS_VIN_PG) {
		dev_warn(mp->dev,
			 "mp2650: refusing OTG boost with external VIN present (status=0x%02x)\n",
			 status_reg);
		return -EBUSY;
	}

	vbus_mv = oplus_mp2650_get_vbus_mv();
	if (vbus_mv < 0) {
		dev_warn(mp->dev,
			 "mp2650: refusing OTG boost; VBUS read failed (%d)\n", vbus_mv);
		return vbus_mv;
	}
	if (vbus_mv >= MP2650_OTG_VBUS_GUARD_MV) {
		dev_warn(mp->dev,
			 "mp2650: refusing OTG boost with VBUS=%dmV >= %dmV\n",
			 vbus_mv, MP2650_OTG_VBUS_GUARD_MV);
		return -EBUSY;
	}

	dev_info(mp->dev, "mp2650: enabling 2S OTG 5V boost (vbus=%dmV, status=0x%02x)\n",
		 vbus_mv, status_reg);

	oplus_mp2650_burst_mode_enable(true);

	/* Disable WDT while OTG boost is active (stock mp2650_otg_enable) */
	mp2650_update_bits(MP2650_REG_TIMER, MP2650_REG_TIMER_WTD_MASK, 0);

	mutex_lock(&mp->i2c_lock);
	mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x95);
	mp2650_write_byte(mp, MP2650_REG_OTG_WORKAROUND, 0x20);
	mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x00);
	mutex_unlock(&mp->i2c_lock);

	mp2650_set_otg_en_gpio(mp, true);

	/* OTG current limit 1.25A (0x05 in bits 3:0) */
	mp2650_update_bits(MP2650_REG_OTG_CURR_CELL, 0x0f, 0x05);
	ret = mp2650_update_bits(MP2650_REG_CTRL0, MP2650_REG_CTRL0_OTG_EN,
				 MP2650_REG_CTRL0_OTG_EN);
	if (ret) {
		dev_err(mp->dev, "mp2650: failed to set REG08 OTG_EN: %d\n", ret);
		mp2650_set_otg_en_gpio(mp, false);
		return ret;
	}

	msleep(10);

	/* Clear REG3F bit 5 (stock MP2650 OTG errata) */
	mutex_lock(&mp->i2c_lock);
	for (retry = 0; retry < 3; retry++) {
		if (mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x95))
			continue;
		if (mp2650_write_byte(mp, MP2650_REG_OTG_WORKAROUND, 0x00))
			continue;
		if (!mp2650_read_byte(mp, MP2650_REG_OTG_WORKAROUND, &reg3f) &&
		    reg3f == 0)
			break;
	}
	mp2650_write_byte(mp, MP2650_REG_UNLOCK, 0x00);
	mutex_unlock(&mp->i2c_lock);

	g_oplus_chg.otg_active = true;
	return 0;
}

int oplus_mp2650_otg_disable(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	int ret;

	if (!mp || !oplus_enable_mp2650_ctrl)
		return 0;

	if (!g_oplus_chg.otg_active) {
		mp2650_set_otg_en_gpio(mp, false);
		return 0;
	}

	dev_info(mp->dev, "mp2650: disabling 2S OTG 5V boost\n");

	mp2650_set_otg_en_gpio(mp, false);
	ret = mp2650_update_bits(MP2650_REG_CTRL0, MP2650_REG_CTRL0_OTG_EN, 0);
	mp2650_update_bits(MP2650_REG_TIMER, MP2650_REG_TIMER_WTD_MASK,
			   MP2650_REG_TIMER_WTD_40S);

	g_oplus_chg.otg_active = false;
	return ret;
}

int oplus_mp2650_otg_is_enabled(void)
{
	return g_oplus_chg.otg_active ? 1 : 0;
}

bool oplus_mp2650_is_vin_pg(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	u8 status_reg = 0;
	int ret;

	if (!mp || atomic_read(&mp->suspended))
		return false;

	mutex_lock(&mp->i2c_lock);
	ret = mp2650_read_byte(mp, MP2650_REG_STATUS, &status_reg);
	mutex_unlock(&mp->i2c_lock);
	if (ret)
		return false;

	return !!(status_reg & MP2650_REG_STATUS_VIN_PG);
}

static int mp2650_vbus_reg_enable(struct regulator_dev *rdev)
{
	return oplus_mp2650_otg_enable();
}

static int mp2650_vbus_reg_disable(struct regulator_dev *rdev)
{
	return oplus_mp2650_otg_disable();
}

static int mp2650_vbus_reg_is_enabled(struct regulator_dev *rdev)
{
	return oplus_mp2650_otg_is_enabled();
}

static const struct regulator_ops mp2650_vbus_reg_ops = {
	.enable = mp2650_vbus_reg_enable,
	.disable = mp2650_vbus_reg_disable,
	.is_enabled = mp2650_vbus_reg_is_enabled,
};

static const struct regulator_desc mp2650_vbus_rdesc = {
	.name = "mp2650-vbus",
	.ops = &mp2650_vbus_reg_ops,
	.owner = THIS_MODULE,
	.type = REGULATOR_VOLTAGE,
	.fixed_uV = 5000000,
	.n_voltages = 1,
};

int oplus_mp2650_hw_init(void)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	int ret;

	if (!mp || !oplus_enable_mp2650_ctrl)
		return 0;

	if (gpio_is_valid(mp->otg_en_gpio) && gpio_get_value(mp->otg_en_gpio) == 1) {
		dev_info(mp->dev, "mp2650: OTG active, skipping hardware init\n");
		return 0;
	}

	/* Conservative, stock-aligned 2S initialization */
	ret = oplus_mp2650_set_vfloat_mv(OPLUS_VFLOAT_NORMAL_MV);
	if (ret)
		return ret;

	/* 2-cell mode (bits 7:6 = 00), prechg threshold 7.2V (bits 5:4 = 11), OTG 1.25A */
	mp2650_update_bits(MP2650_REG_OTG_CURR_CELL, 0xff, 0x35);
	/* Precharge 480mA (0x08 << 4), termination 200mA (0x02) */
	mp2650_update_bits(MP2650_REG_PRE_TERM, 0xff, 0x82);
	/* Recharge offset 100mV */
	mp2650_update_bits(MP2650_REG_VFLOAT, MP2650_REG_RECHG_MASK, 0);
	/* 800 kHz switching frequency + PROCHOT/PSYS disabled (stock 4.19 mp2650_set_prochot_psys_cfg) */
	mp2650_update_bits(MP2650_REG_MISC,
			   MP2650_REG_MISC_FREQ_MASK | MP2650_REG_MISC_PROCHOT_MASK,
			   MP2650_REG_MISC_FREQ_800K);
	/* Keep Ilimi2 duration shortest + VSYS ripple fix (stock MP2762/MP2650 errata) */
	mp2650_update_bits(MP2650_REG_ILIM2_DUR1, 0xff, 0x01);
	mp2650_update_bits(MP2650_REG_ILIM2_DUR2, 0xff, 0xff);
	mp2650_update_bits(MP2650_REG_VSYS_RIPPLE, 0xff, 0x0f);
	/* VINDPM 4.4V */
	oplus_mp2650_set_vindpm_mv(4400);
	/* 40s hardware WDT; termination & safety timer disabled (stock 4.19 mp2650_hardware_init) */
	mp2650_update_bits(MP2650_REG_TIMER,
			   MP2650_REG_TIMER_WTD_MASK | MP2650_REG_TIMER_TERM_EN |
			   MP2650_REG_TIMER_CHG_EN,
			   MP2650_REG_TIMER_WTD_40S);

	/* Start conservatively at 500mA ICL / 500mA FCC until monitor evaluates */
	oplus_mp2650_set_icl_ma(OPLUS_ICL_SDP_MA);
	oplus_mp2650_set_fcc_ma(500);
	oplus_mp2650_suspend_charger(false);
	oplus_mp2650_enable_charging(!READ_ONCE(g_oplus_chg.limit_cutoff) &&
				     !READ_ONCE(g_oplus_chg.plc_bypass_active) &&
				     !READ_ONCE(g_oplus_chg.batt_full) &&
				     !READ_ONCE(g_oplus_chg.chg_overtime) &&
				     oplus_chg_enabled());
	oplus_mp2650_kick_wdt();

	dev_info(mp->dev, "mp2650: 2S hardware init complete (vfloat=%dmV, wdt=40s)\n",
		 OPLUS_VFLOAT_NORMAL_MV);
	return 0;
}

int oplus_mp2650_dump_summary(char *buf, size_t len)
{
	struct oplus_mp2650_dev *mp = g_mp2650;
	u8 r00 = 0, r01 = 0, r02 = 0, r04 = 0, r08 = 0, r09 = 0, r0b = 0, r13 = 0, r14 = 0;

	if (!mp)
		return scnprintf(buf, len, "mp2650: not bound\n");

	mutex_lock(&mp->i2c_lock);
	mp2650_read_byte(mp, MP2650_REG_ICL1, &r00);
	mp2650_read_byte(mp, MP2650_REG_VINDPM, &r01);
	mp2650_read_byte(mp, MP2650_REG_FCC, &r02);
	mp2650_read_byte(mp, MP2650_REG_VFLOAT, &r04);
	mp2650_read_byte(mp, MP2650_REG_CTRL0, &r08);
	mp2650_read_byte(mp, MP2650_REG_TIMER, &r09);
	mp2650_read_byte(mp, MP2650_REG_MISC, &r0b);
	mp2650_read_byte(mp, MP2650_REG_STATUS, &r13);
	mp2650_read_byte(mp, MP2650_REG_FAULT, &r14);
	mutex_unlock(&mp->i2c_lock);

	return scnprintf(buf, len,
		"mp2650: bound=1 ctrl=%d vbus=%dmV ibus=%dmA icl=%dmA fcc=%dmA vfloat=%dmV "
		"susp=%d en=%d regs[00=%02x 01=%02x 02=%02x 04=%02x 08=%02x 09=%02x 0b=%02x 13=%02x 14=%02x]\n",
		oplus_enable_mp2650_ctrl ? 1 : 0,
		oplus_mp2650_get_vbus_mv(), oplus_mp2650_get_ibus_ma(),
		g_oplus_chg.last_icl_ma, g_oplus_chg.last_fcc_ma, g_oplus_chg.last_vfloat_mv,
		g_oplus_chg.mp2650_suspended ? 1 : 0, g_oplus_chg.mp2650_chg_enabled ? 1 : 0,
		r00, r01, r02, r04, r08, r09, r0b, r13, r14);
}

static int oplus_mp2650_probe(struct i2c_client *client)
{
	struct oplus_mp2650_dev *mp;
	struct regulator_config rcfg = { };
	static const char * const port_names[OPLUS_PORT_SENSORS] = {
		"usb_temp", "usb_supplementary_temp",
	};
	u8 status_reg = 0;
	int ret, i;

	mp = devm_kzalloc(&client->dev, sizeof(*mp), GFP_KERNEL);
	if (!mp)
		return -ENOMEM;

	mp->client = client;
	mp->dev = &client->dev;
	mp->otg_en_gpio = -EINVAL;
	mutex_init(&mp->i2c_lock);
	atomic_set(&mp->suspended, 0);
	i2c_set_clientdata(client, mp);

	for (i = 0; i < OPLUS_PORT_SENSORS; i++) {
		mp->port_temp[i] = devm_iio_channel_get(&client->dev, port_names[i]);
		if (PTR_ERR(mp->port_temp[i]) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		/* Not all boards describe them */
		if (IS_ERR(mp->port_temp[i]))
			mp->port_temp[i] = NULL;
	}

	/* Verify I2C communication before claiming ready */
	ret = mp2650_read_byte(mp, MP2650_REG_STATUS, &status_reg);
	if (ret) {
		dev_err(&client->dev, "mp2650 I2C probe read failed: %d\n", ret);
		return ret;
	}

	mp->otg_en_gpio = of_get_named_gpio(client->dev.of_node,
					    "qcom,mps_otg_en-gpio", 0);
	if (gpio_is_valid(mp->otg_en_gpio)) {
		if (devm_gpio_request_one(&client->dev, mp->otg_en_gpio,
					  GPIOF_OUT_INIT_LOW, "oplus-mps-otg-en"))
			mp->otg_en_gpio = -EINVAL;
	}
	mp->pinctrl = devm_pinctrl_get(&client->dev);
	if (!IS_ERR_OR_NULL(mp->pinctrl)) {
		mp->otg_en_active = pinctrl_lookup_state(mp->pinctrl,
							 "mps_otg_en_active");
		mp->otg_en_sleep = pinctrl_lookup_state(mp->pinctrl,
							"mps_otg_en_sleep");
	}
	mp2650_set_otg_en_gpio(mp, false);

	g_mp2650 = mp;
	g_oplus_chg.mp2650_ready = true;

	if (oplus_enable_mp2650_ctrl)
		oplus_mp2650_hw_init();

	rcfg.dev = &client->dev;
	rcfg.of_node = client->dev.of_node;
	rcfg.driver_data = mp;
	rcfg.init_data = of_get_regulator_init_data(&client->dev,
						    client->dev.of_node,
						    &mp2650_vbus_rdesc);
	mp->vbus_rdev = devm_regulator_register(&client->dev,
						&mp2650_vbus_rdesc, &rcfg);
	if (IS_ERR(mp->vbus_rdev)) {
		ret = PTR_ERR(mp->vbus_rdev);
		dev_err(&client->dev, "mp2650 vbus regulator register failed: %d\n", ret);
		g_oplus_chg.mp2650_ready = false;
		g_mp2650 = NULL;
		return ret;
	}

	dev_info(&client->dev, "mp2650 probed cleanly (status=0x%02x, ctrl=%d, vbus_reg=ok)\n",
		 status_reg, oplus_enable_mp2650_ctrl ? 1 : 0);
	oplus_chg_kick_monitor_now();
	return 0;
}

static void oplus_mp2650_remove(struct i2c_client *client)
{
	if (g_oplus_chg.otg_active)
		oplus_mp2650_otg_disable();
	g_oplus_chg.mp2650_ready = false;
	g_mp2650 = NULL;
}

static void oplus_mp2650_shutdown(struct i2c_client *client)
{
	if (g_mp2650 && oplus_enable_mp2650_ctrl) {
		if (g_oplus_chg.otg_active)
			oplus_mp2650_otg_disable();
		oplus_mp2650_suspend_charger(false);
		oplus_mp2650_set_icl_ma(OPLUS_ICL_SDP_MA);
	}
}

static const struct of_device_id oplus_mp2650_of_match[] = {
	{ .compatible = "oplus,mp2650-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_mp2650_of_match);

static const struct i2c_device_id oplus_mp2650_id[] = {
	{ "mp2650-charger", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, oplus_mp2650_id);

static int __maybe_unused oplus_mp2650_pm_suspend(struct device *dev)
{
	struct oplus_mp2650_dev *mp = dev_get_drvdata(dev);

	if (mp) {
		mutex_lock(&mp->i2c_lock);
		atomic_set(&mp->suspended, 1);
		mutex_unlock(&mp->i2c_lock);
	}
	return 0;
}

static int __maybe_unused oplus_mp2650_pm_resume(struct device *dev)
{
	struct oplus_mp2650_dev *mp = dev_get_drvdata(dev);

	if (mp)
		atomic_set(&mp->suspended, 0);
	return 0;
}

static const struct dev_pm_ops oplus_mp2650_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(oplus_mp2650_pm_suspend, oplus_mp2650_pm_resume)
};

static struct i2c_driver oplus_mp2650_driver = {
	.driver = {
		.name = "oplus-mp2650-charger",
		.of_match_table = oplus_mp2650_of_match,
		.pm = &oplus_mp2650_pm_ops,
	},
	.probe = oplus_mp2650_probe,
	.remove = oplus_mp2650_remove,
	.shutdown = oplus_mp2650_shutdown,
	.id_table = oplus_mp2650_id,
};

/* ---------------- DA9313 2S-to-1S Divider ---------------- */
#define DA9313_REG_HWID			0x01
#define DA9313_REG_PVC_CTRL		0x04
#define DA9313_REG_PVC_MODE_MASK	BIT(1)
#define DA9313_REG_PVC_MODE_FIXED	0
#define DA9313_REG_PVC_MODE_AUTO	BIT(1)
#define MAX77932_PVC_MODE_MASK		BIT(0)
#define MAX77932_PVC_MODE_FIXED		BIT(0)
#define MAX77932_PVC_MODE_AUTO		0
#define MAX77938_REG_PVC_CTRL		0x06

/*
 * "oplus,charge_pump-divider": the same socket can hold one of four parts.
 * Two of them share each level of the ID pin and differ in an ID register.
 */
#define DIVIDER_REG_ID_LOW		0x31
#define DIVIDER_REG_ID_HIGH		0x16
#define DIVIDER_ID_UNKNOWN		0x00
#define DIVIDER_ID_DA9313		0x81
#define DIVIDER_ID_SD77313		0xf2
#define DIVIDER_ID_MAX77932		0x60
#define DIVIDER_ID_MAX77938		0x63

struct oplus_da9313_dev {
	struct i2c_client *client;
	struct device *dev;
	struct mutex i2c_lock;
	struct proc_dir_entry *proc_dir;
	struct proc_dir_entry *proc_mode;
	int hwid;
	int work_mode;
	bool is_charge_pump;
};

static struct oplus_da9313_dev *g_da9313;

static int da9313_update_bits(struct oplus_da9313_dev *da, u8 reg, u8 mask, u8 val)
{
	int cur, ret;

	if (!da || !da->client)
		return -ENODEV;

	mutex_lock(&da->i2c_lock);
	cur = i2c_smbus_read_byte_data(da->client, reg);
	if (cur < 0) {
		mutex_unlock(&da->i2c_lock);
		return cur;
	}
	cur = (cur & ~mask) | (val & mask);
	/* The DA9313 must never have bit 0 of this register cleared. */
	if (da->is_charge_pump && da->hwid == DIVIDER_ID_DA9313 &&
	    reg == DA9313_REG_PVC_CTRL)
		cur |= BIT(0);
	ret = i2c_smbus_write_byte_data(da->client, reg, (u8)cur);
	mutex_unlock(&da->i2c_lock);
	return ret;
}

int oplus_da9313_set_work_mode(int mode)
{
	struct oplus_da9313_dev *da = g_da9313;
	int ret = 0;

	if (!da || !g_oplus_chg.allow_i2c_reading)
		return 0;

	/* Never write to a divider that could not be identified. */
	if (da->is_charge_pump && da->hwid == DIVIDER_ID_UNKNOWN)
		return 0;

	mode = mode ? OPLUS_DA9313_MODE_AUTO : OPLUS_DA9313_MODE_FIXED;

	if (da->hwid == 0x60) {
		ret = da9313_update_bits(da, DA9313_REG_PVC_CTRL,
					 MAX77932_PVC_MODE_MASK,
					 mode ? MAX77932_PVC_MODE_AUTO : MAX77932_PVC_MODE_FIXED);
	} else if (da->hwid == 0x63) {
		ret = da9313_update_bits(da, MAX77938_REG_PVC_CTRL,
					 MAX77932_PVC_MODE_MASK,
					 mode ? MAX77932_PVC_MODE_AUTO : MAX77932_PVC_MODE_FIXED);
	} else {
		ret = da9313_update_bits(da, DA9313_REG_PVC_CTRL,
					 DA9313_REG_PVC_MODE_MASK,
					 mode ? DA9313_REG_PVC_MODE_AUTO : DA9313_REG_PVC_MODE_FIXED);
	}
	if (!ret)
		da->work_mode = mode;
	return ret;
}

static ssize_t da9313_work_mode_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	char tmp[8];
	int len;

	len = scnprintf(tmp, sizeof(tmp), "%d\n",
			g_da9313 ? g_da9313->work_mode : 1);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t da9313_work_mode_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	char kbuf[8];
	int val = 1;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtoint(kbuf, 0, &val))
		return -EINVAL;
	oplus_da9313_set_work_mode(val);
	return count;
}

static const struct proc_ops da9313_work_mode_fops = {
	.proc_read = da9313_work_mode_read,
	.proc_write = da9313_work_mode_write,
	.proc_lseek = default_llseek,
};

int oplus_da9313_dump_summary(char *buf, size_t len)
{
	if (!g_da9313)
		return scnprintf(buf, len, "da9313: not bound\n");
	return scnprintf(buf, len, "da9313: bound=1 hwid=0x%02x work_mode=%d\n",
			 g_da9313->hwid, g_da9313->work_mode);
}

static int divider_read_id(struct oplus_da9313_dev *da, u8 reg, int id_a, int id_b)
{
	int val = i2c_smbus_read_byte_data(da->client, reg);

	return (val == id_a || val == id_b) ? val : DIVIDER_ID_UNKNOWN;
}

static int divider_detect(struct oplus_da9313_dev *da)
{
	struct pinctrl_state *active, *sleep;
	struct device *dev = da->dev;
	struct pinctrl *pinctrl;
	int gpio, high, low;

	gpio = of_get_named_gpio(dev->of_node, "oplus,charge_pump-hwid-gpio", 0);
	if (gpio == -EPROBE_DEFER)
		return gpio;
	if (!gpio_is_valid(gpio))
		return divider_read_id(da, DIVIDER_REG_ID_LOW,
				       DIVIDER_ID_DA9313, DIVIDER_ID_SD77313);

	pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pinctrl))
		return PTR_ERR(pinctrl) == -EPROBE_DEFER ?
			-EPROBE_DEFER : DIVIDER_ID_UNKNOWN;
	active = pinctrl_lookup_state(pinctrl, "charge_pump_hwid_active");
	sleep = pinctrl_lookup_state(pinctrl, "charge_pump_hwid_sleep");
	if (IS_ERR(active) || IS_ERR(sleep))
		return DIVIDER_ID_UNKNOWN;

	/* The ID pin is strapped if it ignores both our pull-up and pull-down. */
	pinctrl_select_state(pinctrl, active);
	usleep_range(10000, 11000);
	high = gpio_get_value(gpio);
	pinctrl_select_state(pinctrl, sleep);
	usleep_range(10000, 11000);
	low = gpio_get_value(gpio);

	if (!high && !low)
		return divider_read_id(da, DIVIDER_REG_ID_LOW,
				       DIVIDER_ID_DA9313, DIVIDER_ID_SD77313);
	if (high && low)
		return divider_read_id(da, DIVIDER_REG_ID_HIGH,
				       DIVIDER_ID_MAX77932, DIVIDER_ID_MAX77938);
	return DIVIDER_ID_UNKNOWN;
}

/* Per-part settings from the stock charge pump driver. */
static void divider_hw_config(struct oplus_da9313_dev *da)
{
	switch (da->hwid) {
	case DIVIDER_ID_MAX77932:
		da9313_update_bits(da, 0x05, BIT(0) | BIT(4) | BIT(5),
				   BIT(4) | BIT(5));
		da9313_update_bits(da, 0x06, BIT(5), BIT(5));
		da9313_update_bits(da, 0x07, BIT(3), BIT(3));
		da9313_update_bits(da, 0x08, BIT(1), BIT(1));
		da9313_update_bits(da, 0x09, BIT(0) | BIT(2), BIT(0) | BIT(2));
		break;
	case DIVIDER_ID_MAX77938:
		da9313_update_bits(da, 0x08, BIT(4) | BIT(5), BIT(4) | BIT(5));
		break;
	case DIVIDER_ID_SD77313:
		da9313_update_bits(da, 0x10, BIT(2) | BIT(3) | BIT(4) | BIT(5),
				   BIT(2));
		break;
	default:
		break;
	}
}

static int oplus_da9313_probe(struct i2c_client *client)
{
	struct oplus_da9313_dev *da;
	int reg01;

	da = devm_kzalloc(&client->dev, sizeof(*da), GFP_KERNEL);
	if (!da)
		return -ENOMEM;

	da->client = client;
	da->dev = &client->dev;
	mutex_init(&da->i2c_lock);
	i2c_set_clientdata(client, da);

	reg01 = i2c_smbus_read_byte_data(client, DA9313_REG_HWID);
	if (reg01 < 0) {
		dev_err(&client->dev, "da9313 I2C probe read failed: %d\n", reg01);
		return reg01;
	}
	da->is_charge_pump = of_device_is_compatible(client->dev.of_node,
						     "oplus,charge_pump-divider");
	if (da->is_charge_pump) {
		da->hwid = divider_detect(da);
		if (da->hwid < 0)
			return da->hwid;
		if (da->hwid == DIVIDER_ID_UNKNOWN)
			dev_err(&client->dev, "unknown divider, leaving it alone\n");
	} else {
		da->hwid = reg01;
	}
	da->work_mode = OPLUS_DA9313_MODE_AUTO;

	g_da9313 = da;
	g_oplus_chg.da9313_ready = true;
	/*
	 * The stock driver leaves the work mode of the MAX77938 and SD77313 at
	 * its reset value.
	 */
	if (!da->is_charge_pump || da->hwid == DIVIDER_ID_DA9313 ||
	    da->hwid == DIVIDER_ID_MAX77932)
		oplus_da9313_set_work_mode(OPLUS_DA9313_MODE_AUTO);
	if (da->is_charge_pump)
		divider_hw_config(da);

	da->proc_dir = proc_mkdir(da->is_charge_pump ? "oplus_charge_pump" : "da9313",
				  NULL);
	if (da->proc_dir)
		da->proc_mode = proc_create_data("work_mode", 0644,
						 da->proc_dir,
						 &da9313_work_mode_fops, da);

	dev_info(&client->dev, "da9313 probed cleanly (hwid=0x%02x, mode=AUTO)\n",
		 da->hwid);
	return 0;
}

static void oplus_da9313_remove(struct i2c_client *client)
{
	if (g_da9313) {
		proc_remove(g_da9313->proc_mode);
		proc_remove(g_da9313->proc_dir);
	}
	g_oplus_chg.da9313_ready = false;
	g_da9313 = NULL;
}

static const struct of_device_id oplus_da9313_of_match[] = {
	{ .compatible = "oplus,da9313-divider" },
	{ .compatible = "oplus,charge_pump-divider" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_da9313_of_match);

static const struct i2c_device_id oplus_da9313_id[] = {
	{ "da9313-divider", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, oplus_da9313_id);

static struct i2c_driver oplus_da9313_driver = {
	.driver = {
		.name = "oplus-da9313-divider",
		.of_match_table = oplus_da9313_of_match,
	},
	.probe = oplus_da9313_probe,
	.remove = oplus_da9313_remove,
	.id_table = oplus_da9313_id,
};

int oplus_mp2650_init(void)
{
	return i2c_add_driver(&oplus_mp2650_driver);
}

void oplus_mp2650_exit(void)
{
	i2c_del_driver(&oplus_mp2650_driver);
}

int oplus_da9313_init(void)
{
	return i2c_add_driver(&oplus_da9313_driver);
}

void oplus_da9313_exit(void)
{
	i2c_del_driver(&oplus_da9313_driver);
}
