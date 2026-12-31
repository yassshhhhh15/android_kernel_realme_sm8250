// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2012 Simon Budig, <simon.budig@kernelconcepts.de>
 * Daniel Wagener <daniel.wagener@kernelconcepts.de> (M09 firmware support)
 * Lothar Waßmann <LW@KARO-electronics.de> (DT support)
 * Dario Binacchi <dario.binacchi@amarulasolutions.com> (regmap support)
 */

/*
 * This is a driver for the EDT "Polytouch" family of touch controllers
 * based on the FocalTech FT5x06 line of chips.
 *
 * Development of this driver has been sponsored by Glyn:
 *    http://www.glyn.com/Products/Displays
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/input/ft3658u.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/ratelimit.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <linux/unaligned.h>

#define WORK_REGISTER_THRESHOLD		0x00
#define WORK_REGISTER_REPORT_RATE	0x08
#define WORK_REGISTER_GAIN		0x30
#define WORK_REGISTER_OFFSET		0x31
#define WORK_REGISTER_NUM_X		0x33
#define WORK_REGISTER_NUM_Y		0x34

#define PMOD_REGISTER_ACTIVE		0x00
#define PMOD_REGISTER_HIBERNATE		0x03

#define M09_REGISTER_THRESHOLD		0x80
#define M09_REGISTER_GAIN		0x92
#define M09_REGISTER_OFFSET		0x93
#define M09_REGISTER_NUM_X		0x94
#define M09_REGISTER_NUM_Y		0x95

#define M12_REGISTER_REPORT_RATE	0x88

#define EV_REGISTER_THRESHOLD		0x40
#define EV_REGISTER_GAIN		0x41
#define EV_REGISTER_OFFSET_Y		0x45
#define EV_REGISTER_OFFSET_X		0x46

#define NO_REGISTER			0xff

#define WORK_REGISTER_OPMODE		0x3c
#define FACTORY_REGISTER_OPMODE		0x01
#define PMOD_REGISTER_OPMODE		0xa5

#define TOUCH_EVENT_DOWN		0x00
#define TOUCH_EVENT_UP			0x01
#define TOUCH_EVENT_ON			0x02
#define TOUCH_EVENT_RESERVED		0x03

#define FT3658U_REG_SMOOTH_LEVEL	0x85
#define FT3658U_REG_CHARGER_MODE	0x8b
#define FT3658U_REG_EDGE_MODE		0x8c
#define FT3658U_REG_SENSITIVE_LEVEL	0xba
#define FT3658U_REG_GAME_MODE		0xc3
#define FT3658U_REG_HEADSET_MODE	0xc4
#define FT3658U_GAME_240HZ		0x01
#define FT3658U_GAME_180HZ		0x12
#define FT3658U_GAME_720HZ		0x02
#define FT3658U_REG_GESTURE_EN		0xd0
#define FT3658U_REG_GESTURE_CONFIG1	0xd1
#define FT3658U_REG_GESTURE_CONFIG2	0xd2
#define FT3658U_REG_GESTURE_OUTPUT	0xd3
#define FT3658U_REG_GESTURE_CONFIG4	0xd6
#define FT3658U_REG_FOD_EN		0xcf
#define FT3658U_FOD_EN			BIT(1)
#define FT3658U_REG_FOD_INFO		0xe1
#define FT3658U_EVENT_FOD		0x26
#define FT3658U_GESTURE_POINTS		6
#define FT3658U_GESTURE_MIN_MS		50	/* between two gestures */
#define FT3658U_SCALE			8	/* steps per pixel */
#define FT3658U_GESTURE_LEN		(2 + FT3658U_GESTURE_POINTS * 4)
#define FT3658U_WAKE_MS			1000

#define EDT_NAME_LEN			23
#define EDT_SWITCH_MODE_RETRIES		10
#define EDT_SWITCH_MODE_DELAY		5 /* msec */
#define EDT_RAW_DATA_RETRIES		100
#define EDT_RAW_DATA_DELAY		1000 /* usec */

#define EDT_DEFAULT_NUM_X		1024
#define EDT_DEFAULT_NUM_Y		1024

#define M06_REG_CMD(factory) ((factory) ? 0xf3 : 0xfc)
#define M06_REG_ADDR(factory, addr) ((factory) ? (addr) & 0x7f : (addr) & 0x3f)

enum edt_pmode {
	EDT_PMODE_NOT_SUPPORTED,
	EDT_PMODE_HIBERNATE,
	EDT_PMODE_POWEROFF,
};

enum edt_ver {
	EDT_M06,
	EDT_M09,
	EDT_M12,
	EV_FT,
	GENERIC_FT,
};

struct edt_reg_addr {
	int reg_threshold;
	int reg_report_rate;
	int reg_gain;
	int reg_offset;
	int reg_offset_x;
	int reg_offset_y;
	int reg_num_x;
	int reg_num_y;
};

struct edt_ft5x06_ts_data {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	u16 num_x;
	u16 num_y;
	struct regulator *vcc;
	struct regulator *iovcc;

	struct gpio_desc *reset_gpio;
	struct gpio_desc *wake_gpio;

	struct regmap *regmap;

#if defined(CONFIG_DEBUG_FS)
	u8 *raw_buffer;
	size_t raw_bufsize;
#endif

	struct mutex mutex;
	bool factory_mode;
	enum edt_pmode suspend_mode;
	int threshold;
	int gain;
	int offset;
	int offset_x;
	int offset_y;
	int report_rate;
	int max_support_points;
	int point_len;
	u8 tdata_cmd;
	int tdata_len;
	int tdata_offset;

	char name[EDT_NAME_LEN];
	char fw_version[EDT_NAME_LEN];

	struct edt_reg_addr reg_addr;
	enum edt_ver version;
	unsigned int crc_errors;
	unsigned int header_errors;
	struct work_struct resume_work;
	bool irq_disabled;
	bool pm_suspended;
	bool panel_off;
	bool aod;
	struct notifier_block ofp_nb;
	bool sleeping;

	/* FT3658U only; changed with the interrupt disabled */
	bool gesture_mode;
	bool irq_wake;
	bool fod_down;
	u16 fod_x;
	u16 fod_y;
	/* protected by mutex */
	bool fod_enabled;
	u32 double_tap;
	u32 gesture_mask;
	u32 game_mode;
	u32 direction;
	u32 edge_limit;
	u32 charging;
	u32 smooth_level;
	u32 sensitive_level;
	bool headset;
	wait_queue_head_t resume_wait;
	spinlock_t gesture_lock;	/* protects gesture */
	ktime_t gesture_time;		/* of the last report */
	struct {
		u8 type;
		u8 clockwise;
		u16 x[FT3658U_GESTURE_POINTS];
		u16 y[FT3658U_GESTURE_POINTS];
	} gesture;
};

static DEFINE_MUTEX(ft3658u_lock);
static struct edt_ft5x06_ts_data *ft3658u_tsdata;

struct edt_i2c_chip_data {
	int  max_support_points;
};

static const struct regmap_config edt_ft5x06_i2c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

static bool edt_ft5x06_ts_check_crc(struct edt_ft5x06_ts_data *tsdata,
				    u8 *buf, int buflen)
{
	int i;
	u8 crc = 0;

	for (i = 0; i < buflen - 1; i++)
		crc ^= buf[i];

	if (crc != buf[buflen - 1]) {
		tsdata->crc_errors++;
		dev_err_ratelimited(&tsdata->client->dev,
				    "crc error: 0x%02x expected, got 0x%02x\n",
				    crc, buf[buflen - 1]);
		return false;
	}

	return true;
}

static int edt_M06_i2c_read(void *context, const void *reg_buf, size_t reg_size,
			    void *val_buf, size_t val_size)
{
	struct device *dev = context;
	struct i2c_client *i2c = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(i2c);
	struct i2c_msg xfer[2];
	bool reg_read = false;
	u8 addr;
	u8 wlen;
	u8 wbuf[4], rbuf[3];
	int ret;

	addr = *((u8 *)reg_buf);
	wbuf[0] = addr;
	switch (addr) {
	case 0xf5:
		wlen = 3;
		wbuf[0] = 0xf5;
		wbuf[1] = 0xe;
		wbuf[2] = *((u8 *)val_buf);
		break;
	case 0xf9:
		wlen = 1;
		break;
	default:
		wlen = 2;
		reg_read = true;
		wbuf[0] = M06_REG_CMD(tsdata->factory_mode);
		wbuf[1] = M06_REG_ADDR(tsdata->factory_mode, addr);
		wbuf[1] |= tsdata->factory_mode ? 0x80 : 0x40;
	}

	xfer[0].addr  = i2c->addr;
	xfer[0].flags = 0;
	xfer[0].len = wlen;
	xfer[0].buf = wbuf;

	xfer[1].addr = i2c->addr;
	xfer[1].flags = I2C_M_RD;
	xfer[1].len = reg_read ? 2 : val_size;
	xfer[1].buf = reg_read ? rbuf : val_buf;

	ret = i2c_transfer(i2c->adapter, xfer, 2);
	if (ret != 2) {
		if (ret < 0)
			return ret;

		return -EIO;
	}

	if (addr == 0xf9) {
		u8 *buf = (u8 *)val_buf;

		if (buf[0] != 0xaa || buf[1] != 0xaa ||
		    buf[2] != val_size) {
			tsdata->header_errors++;
			dev_err_ratelimited(dev,
					    "Unexpected header: %02x%02x%02x\n",
					    buf[0], buf[1], buf[2]);
			return -EIO;
		}

		if (!edt_ft5x06_ts_check_crc(tsdata, val_buf, val_size))
			return -EIO;
	} else if (reg_read) {
		wbuf[2] = rbuf[0];
		wbuf[3] = rbuf[1];
		if (!edt_ft5x06_ts_check_crc(tsdata, wbuf, 4))
			return -EIO;

		*((u8 *)val_buf) = rbuf[0];
	}

	return 0;
}

static int edt_M06_i2c_write(void *context, const void *data, size_t count)
{
	struct device *dev = context;
	struct i2c_client *i2c = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(i2c);
	u8 addr, val;
	u8 wbuf[4];
	struct i2c_msg xfer;
	int ret;

	addr = *((u8 *)data);
	val = *((u8 *)data + 1);

	wbuf[0] = M06_REG_CMD(tsdata->factory_mode);
	wbuf[1] = M06_REG_ADDR(tsdata->factory_mode, addr);
	wbuf[2] = val;
	wbuf[3] = wbuf[0] ^ wbuf[1] ^ wbuf[2];

	xfer.addr  = i2c->addr;
	xfer.flags = 0;
	xfer.len = 4;
	xfer.buf = wbuf;

	ret = i2c_transfer(i2c->adapter, &xfer, 1);
	if (ret != 1) {
		if (ret < 0)
			return ret;

		return -EIO;
	}

	return 0;
}

static const struct regmap_config edt_M06_i2c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.read = edt_M06_i2c_read,
	.write = edt_M06_i2c_write,
};

/* Gesture numbers of the vendor framework in /proc/touchpanel/coordinate */
enum ft3658u_gesture {
	FT3658U_GESTURE_NONE = 0,
	FT3658U_GESTURE_DOUBLE_TAP = 1,
	FT3658U_GESTURE_UP_VEE = 2,
	FT3658U_GESTURE_DOWN_VEE = 3,
	FT3658U_GESTURE_LEFT_VEE = 4,
	FT3658U_GESTURE_RIGHT_VEE = 5,
	FT3658U_GESTURE_CIRCLE = 6,
	FT3658U_GESTURE_DOUBLE_SWIPE = 7,
	FT3658U_GESTURE_LEFT2RIGHT = 8,
	FT3658U_GESTURE_RIGHT2LEFT = 9,
	FT3658U_GESTURE_UP2DOWN = 10,
	FT3658U_GESTURE_DOWN2UP = 11,
	FT3658U_GESTURE_M = 12,
	FT3658U_GESTURE_W = 13,
	FT3658U_GESTURE_SINGLE_TAP = 16,
	FT3658U_GESTURE_HEART = 17,
};

static const struct {
	u8 id;		/* reported by the firmware */
	u8 type;
	u8 clockwise;	/* 2: has no direction */
	u8 config;	/* enable register, 0 if it cannot be switched */
	u8 bit;
} ft3658u_gestures[] = {
	{ 0x20, FT3658U_GESTURE_RIGHT2LEFT, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(0) },
	{ 0x21, FT3658U_GESTURE_LEFT2RIGHT, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(1) },
	{ 0x22, FT3658U_GESTURE_DOWN2UP, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(2) },
	{ 0x23, FT3658U_GESTURE_UP2DOWN, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(3) },
	{ 0x24, FT3658U_GESTURE_DOUBLE_TAP, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(4) },
	{ 0x25, FT3658U_GESTURE_DOUBLE_SWIPE, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(5) },
	{ 0x27, FT3658U_GESTURE_SINGLE_TAP, 2, FT3658U_REG_GESTURE_CONFIG1, BIT(7) },
	{ 0x57, FT3658U_GESTURE_CIRCLE, 1, FT3658U_REG_GESTURE_CONFIG2, BIT(0) },
	{ 0x30, FT3658U_GESTURE_CIRCLE, 0, FT3658U_REG_GESTURE_CONFIG2, BIT(0) },
	{ 0x31, FT3658U_GESTURE_W, 2, FT3658U_REG_GESTURE_CONFIG2, BIT(1) },
	{ 0x32, FT3658U_GESTURE_M, 2, FT3658U_REG_GESTURE_CONFIG2, BIT(2) },
	{ 0x51, FT3658U_GESTURE_RIGHT_VEE, 2, FT3658U_REG_GESTURE_CONFIG4, BIT(1) },
	{ 0x52, FT3658U_GESTURE_LEFT_VEE, 2, FT3658U_REG_GESTURE_CONFIG4, BIT(2) },
	{ 0x53, FT3658U_GESTURE_DOWN_VEE, 2, FT3658U_REG_GESTURE_CONFIG4, BIT(3) },
	{ 0x54, FT3658U_GESTURE_UP_VEE, 2, FT3658U_REG_GESTURE_CONFIG4, BIT(4) },
	{ 0x55, FT3658U_GESTURE_HEART, 0 },
	{ 0x59, FT3658U_GESTURE_HEART, 1 },
};

static void ft3658u_report_fod(struct edt_ft5x06_ts_data *tsdata, bool down, u8 area)
{
	struct fp_underscreen_info info = {
		.touch_state = down,
		.area_rate = area,
		.x = tsdata->fod_x,
		.y = tsdata->fod_y,
	};

	tsdata->fod_down = down;
	opticalfp_irq_handler(&info);
}

/* The firmware detects a finger on the fingerprint sensor by itself */
static void ft3658u_check_fod(struct edt_ft5x06_ts_data *tsdata, bool touched)
{
	u8 buf[9];
	bool down;

	if (regmap_bulk_read(tsdata->regmap, FT3658U_REG_FOD_INFO, buf, sizeof(buf)))
		return;

	if (buf[1] != FT3658U_EVENT_FOD || buf[8] > 1) {
		/* The controller can miss the end, the next touch would be ignored */
		if (tsdata->fod_down && !touched)
			ft3658u_report_fod(tsdata, false, 0);
		return;
	}

	down = !buf[8];
	if (down == tsdata->fod_down)
		return;

	tsdata->fod_x = get_unaligned_be16(buf + 4);
	tsdata->fod_y = get_unaligned_be16(buf + 6);
	ft3658u_report_fod(tsdata, down, buf[2]);
}

static int ft3658u_write_fod_enable(struct edt_ft5x06_ts_data *tsdata)
{
	return regmap_update_bits(tsdata->regmap, FT3658U_REG_FOD_EN, FT3658U_FOD_EN,
				  tsdata->fod_enabled ? FT3658U_FOD_EN : 0);
}

static bool ft3658u_gesture_enabled(struct edt_ft5x06_ts_data *tsdata, u8 type)
{
	/* 0: off, 1: on, 2: off while the proximity sensor is covered, 3: with single tap */
	if (!(tsdata->double_tap & 1))
		return false;
	if (type == FT3658U_GESTURE_SINGLE_TAP && tsdata->double_tap == 3)
		return true;
	if (!tsdata->gesture_mask)
		return type == FT3658U_GESTURE_DOUBLE_TAP;
	return tsdata->gesture_mask & BIT(type);
}

static int ft3658u_enable_gestures(struct edt_ft5x06_ts_data *tsdata)
{
	u8 config1 = 0, config2 = 0, config4 = 0;
	unsigned int val;
	int i, error;

	for (i = 0; i < ARRAY_SIZE(ft3658u_gestures); i++) {
		if (!ft3658u_gesture_enabled(tsdata, ft3658u_gestures[i].type))
			continue;
		if (ft3658u_gestures[i].config == FT3658U_REG_GESTURE_CONFIG1)
			config1 |= ft3658u_gestures[i].bit;
		else if (ft3658u_gestures[i].config == FT3658U_REG_GESTURE_CONFIG2)
			config2 |= ft3658u_gestures[i].bit;
		else if (ft3658u_gestures[i].config == FT3658U_REG_GESTURE_CONFIG4)
			config4 |= ft3658u_gestures[i].bit;
	}

	for (i = 0; i < 5; i++) {
		error = regmap_write(tsdata->regmap, FT3658U_REG_GESTURE_CONFIG1, config1);
		if (!error)
			error = regmap_write(tsdata->regmap, FT3658U_REG_GESTURE_CONFIG2,
					     config2);
		if (!error)
			error = regmap_write(tsdata->regmap, FT3658U_REG_GESTURE_CONFIG4,
					     config4);
		if (!error)
			error = regmap_write(tsdata->regmap, FT3658U_REG_GESTURE_EN, 1);
		usleep_range(1000, 2000);
		if (!error)
			error = regmap_read(tsdata->regmap, FT3658U_REG_GESTURE_EN, &val);
		if (!error && val == 1)
			return 0;
	}

	return error ?: -EIO;
}

static void ft3658u_handle_gesture(struct edt_ft5x06_ts_data *tsdata)
{
	u8 buf[FT3658U_GESTURE_LEN];
	unsigned int val;
	unsigned long flags;
	int i, j;

	pm_wakeup_event(&tsdata->client->dev, FT3658U_WAKE_MS);

	/* The bus works again after the resume of the controller */
	if (!wait_event_timeout(tsdata->resume_wait, !READ_ONCE(tsdata->pm_suspended),
				msecs_to_jiffies(500)))
		return;

	if (regmap_read(tsdata->regmap, FT3658U_REG_GESTURE_EN, &val))
		return;
	if (val != 1) {
		/* The firmware has restarted */
		ft3658u_write_fod_enable(tsdata);
		ft3658u_enable_gestures(tsdata);
		return;
	}

	if (regmap_bulk_read(tsdata->regmap, FT3658U_REG_GESTURE_OUTPUT, buf, sizeof(buf)))
		return;

	if (buf[0] == FT3658U_EVENT_FOD) {
		ft3658u_check_fod(tsdata, true);
		return;
	}

	for (i = 0; i < ARRAY_SIZE(ft3658u_gestures); i++)
		if (ft3658u_gestures[i].id == buf[0])
			break;
	if (i == ARRAY_SIZE(ft3658u_gestures) ||
	    !ft3658u_gesture_enabled(tsdata, ft3658u_gestures[i].type))
		return;

	/*
	 * The interrupt line stays low for a moment, so the same gesture is read
	 * several times. Android takes two single taps for a double tap.
	 */
	if (ktime_ms_delta(ktime_get(), tsdata->gesture_time) < FT3658U_GESTURE_MIN_MS)
		return;
	tsdata->gesture_time = ktime_get();

	spin_lock_irqsave(&tsdata->gesture_lock, flags);
	tsdata->gesture.type = ft3658u_gestures[i].type;
	tsdata->gesture.clockwise = ft3658u_gestures[i].clockwise;
	for (j = 0; j < FT3658U_GESTURE_POINTS; j++) {
		tsdata->gesture.x[j] = get_unaligned_be16(buf + 2 + j * 4);
		tsdata->gesture.y[j] = get_unaligned_be16(buf + 4 + j * 4);
	}
	spin_unlock_irqrestore(&tsdata->gesture_lock, flags);

	/* The framework reads the kind of gesture from procfs then */
	input_report_key(tsdata->input, KEY_F4, 1);
	input_sync(tsdata->input);
	input_report_key(tsdata->input, KEY_F4, 0);
	input_sync(tsdata->input);
}

static void ft3658u_restore_settings(struct edt_ft5x06_ts_data *tsdata);
static void edt_ft5x06_ft3658u_release_all(struct edt_ft5x06_ts_data *tsdata);

static irqreturn_t edt_ft5x06_ts_isr(int irq, void *dev_id)
{
	struct edt_ft5x06_ts_data *tsdata = dev_id;
	struct device *dev = &tsdata->client->dev;
	u8 rdbuf[63];
	int i, type, x, y, id;
	bool touched = false;
	int error;

	if (tsdata->gesture_mode) {
		ft3658u_handle_gesture(tsdata);
		return IRQ_HANDLED;
	}

	memset(rdbuf, 0xff, sizeof(rdbuf));
	if (tsdata->tdata_cmd == 0x01) {
		error = regmap_bulk_read(tsdata->regmap, 0x01, rdbuf, 21);
		if (!error && rdbuf[0] == 0xff && rdbuf[1] == 0xff &&
		    rdbuf[2] == 0xff) {
			/* The firmware has reset itself, also the fingers are gone */
			dev_warn_ratelimited(dev, "touch firmware reset\n");
			ft3658u_restore_settings(tsdata);
			edt_ft5x06_ft3658u_release_all(tsdata);
			if (tsdata->fod_down)
				ft3658u_report_fod(tsdata, false, 0);
			goto out;
		}
		if (!error && tsdata->tdata_len > 21 && rdbuf[20] != 0xff)
			regmap_bulk_read(tsdata->regmap, 22, rdbuf + 21,
					 tsdata->tdata_len - 21);
	} else {
		error = regmap_bulk_read(tsdata->regmap, tsdata->tdata_cmd, rdbuf,
					 tsdata->tdata_len);
	}
	if (error) {
		dev_err_ratelimited(dev, "Unable to fetch data, error: %d\n",
				    error);
		goto out;
	}

	if (tsdata->tdata_cmd == 0x01) {
		int npts = rdbuf[1] & 0x0f;
		u16 active_mask = 0;

		/* Ignore FT3658U power-on/reset dummy frame (00 0a ... 09 7b). */
		if (rdbuf[1] == 0x0a && rdbuf[6] == 0x09 && rdbuf[7] == 0x7b) {
			for (i = 0; i < tsdata->max_support_points; i++) {
				input_mt_slot(tsdata->input, i);
				input_mt_report_slot_state(tsdata->input,
							   MT_TOOL_FINGER, false);
			}
			input_mt_report_pointer_emulation(tsdata->input, true);
			input_sync(tsdata->input);
			goto out;
		}

		if (npts > tsdata->max_support_points)
			goto out;

		for (i = 0; i < tsdata->max_support_points; i++) {
			u8 *buf = &rdbuf[i * tsdata->point_len + tsdata->tdata_offset];

			id = (buf[2] >> 4) & 0x0f;
			if (id == 0x0f || id >= tsdata->max_support_points)
				break;

			type = buf[0] >> 6;
			if (type == TOUCH_EVENT_RESERVED)
				continue;

			/* A finger without a finger count is not a real one */
			if (type != TOUCH_EVENT_UP && !npts) {
				dev_warn_ratelimited(dev, "invalid touch data\n");
				touched = true;
				goto fod;
			}

			/* The last three bits of both are in the fifth byte */
			x = (get_unaligned_be16(buf) & 0x0fff) * FT3658U_SCALE +
			    ((buf[4] >> 5) & 0x07);
			y = (get_unaligned_be16(buf + 2) & 0x0fff) * FT3658U_SCALE +
			    ((buf[4] >> 2) & 0x07);

			if (type != TOUCH_EVENT_UP) {
				active_mask |= BIT(id);
				touched = true;
				input_mt_slot(tsdata->input, id);
				input_mt_report_slot_state(tsdata->input,
							   MT_TOOL_FINGER, true);
				touchscreen_report_pos(tsdata->input, &tsdata->prop,
						       x, y, true);
			}
		}

		for (i = 0; i < tsdata->max_support_points; i++) {
			if (!(active_mask & BIT(i))) {
				input_mt_slot(tsdata->input, i);
				input_mt_report_slot_state(tsdata->input,
							   MT_TOOL_FINGER, false);
			}
		}
	} else {
		for (i = 0; i < tsdata->max_support_points; i++) {
			u8 *buf = &rdbuf[i * tsdata->point_len + tsdata->tdata_offset];

			type = buf[0] >> 6;
			/* ignore Reserved events */
			if (type == TOUCH_EVENT_RESERVED)
				continue;

			/* M06 sometimes sends bogus coordinates in TOUCH_DOWN */
			if (tsdata->version == EDT_M06 && type == TOUCH_EVENT_DOWN)
				continue;

			x = get_unaligned_be16(buf) & 0x0fff;
			y = get_unaligned_be16(buf + 2) & 0x0fff;
			/* The FT5x26 send the y coordinate first */
			if (tsdata->version == EV_FT)
				swap(x, y);

			id = (buf[2] >> 4) & 0x0f;

			input_mt_slot(tsdata->input, id);
			if (input_mt_report_slot_state(tsdata->input, MT_TOOL_FINGER,
						       type != TOUCH_EVENT_UP))
				touchscreen_report_pos(tsdata->input, &tsdata->prop,
						       x, y, true);
		}
	}

	input_mt_report_pointer_emulation(tsdata->input, true);
	input_sync(tsdata->input);

fod:
	if (READ_ONCE(tsdata->fod_enabled) || tsdata->fod_down)
		ft3658u_check_fod(tsdata, touched);

out:
	return IRQ_HANDLED;
}

struct edt_ft5x06_attribute {
	struct device_attribute dattr;
	size_t field_offset;
	u8 limit_low;
	u8 limit_high;
	u8 addr_m06;
	u8 addr_m09;
	u8 addr_ev;
};

#define EDT_ATTR(_field, _mode, _addr_m06, _addr_m09, _addr_ev,		\
		_limit_low, _limit_high)				\
	struct edt_ft5x06_attribute edt_ft5x06_attr_##_field = {	\
		.dattr = __ATTR(_field, _mode,				\
				edt_ft5x06_setting_show,		\
				edt_ft5x06_setting_store),		\
		.field_offset = offsetof(struct edt_ft5x06_ts_data, _field), \
		.addr_m06 = _addr_m06,					\
		.addr_m09 = _addr_m09,					\
		.addr_ev  = _addr_ev,					\
		.limit_low = _limit_low,				\
		.limit_high = _limit_high,				\
	}

static ssize_t edt_ft5x06_setting_show(struct device *dev,
				       struct device_attribute *dattr,
				       char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);
	struct edt_ft5x06_attribute *attr =
			container_of(dattr, struct edt_ft5x06_attribute, dattr);
	u8 *field = (u8 *)tsdata + attr->field_offset;
	unsigned int val;
	size_t count = 0;
	int error = 0;
	u8 addr;

	mutex_lock(&tsdata->mutex);

	if (tsdata->factory_mode) {
		error = -EIO;
		goto out;
	}

	switch (tsdata->version) {
	case EDT_M06:
		addr = attr->addr_m06;
		break;

	case EDT_M09:
	case EDT_M12:
	case GENERIC_FT:
		addr = attr->addr_m09;
		break;

	case EV_FT:
		addr = attr->addr_ev;
		break;

	default:
		error = -ENODEV;
		goto out;
	}

	if (addr != NO_REGISTER) {
		error = regmap_read(tsdata->regmap, addr, &val);
		if (error) {
			dev_err(&tsdata->client->dev,
				"Failed to fetch attribute %s, error %d\n",
				dattr->attr.name, error);
			goto out;
		}
	} else {
		val = *field;
	}

	if (val != *field) {
		dev_warn(&tsdata->client->dev,
			 "%s: read (%d) and stored value (%d) differ\n",
			 dattr->attr.name, val, *field);
		*field = val;
	}

	count = sysfs_emit(buf, "%d\n", val);
out:
	mutex_unlock(&tsdata->mutex);
	return error ?: count;
}

static ssize_t edt_ft5x06_setting_store(struct device *dev,
					struct device_attribute *dattr,
					const char *buf, size_t count)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);
	struct edt_ft5x06_attribute *attr =
			container_of(dattr, struct edt_ft5x06_attribute, dattr);
	u8 *field = (u8 *)tsdata + attr->field_offset;
	unsigned int val;
	int error;
	u8 addr;

	mutex_lock(&tsdata->mutex);

	if (tsdata->factory_mode) {
		error = -EIO;
		goto out;
	}

	error = kstrtouint(buf, 0, &val);
	if (error)
		goto out;

	if (val < attr->limit_low || val > attr->limit_high) {
		error = -ERANGE;
		goto out;
	}

	switch (tsdata->version) {
	case EDT_M06:
		addr = attr->addr_m06;
		break;

	case EDT_M09:
	case EDT_M12:
	case GENERIC_FT:
		addr = attr->addr_m09;
		break;

	case EV_FT:
		addr = attr->addr_ev;
		break;

	default:
		error = -ENODEV;
		goto out;
	}

	if (addr != NO_REGISTER) {
		error = regmap_write(tsdata->regmap, addr, val);
		if (error) {
			dev_err(&tsdata->client->dev,
				"Failed to update attribute %s, error: %d\n",
				dattr->attr.name, error);
			goto out;
		}
	}
	*field = val;

out:
	mutex_unlock(&tsdata->mutex);
	return error ?: count;
}

/* m06, m09: range 0-31, m12: range 0-5 */
static EDT_ATTR(gain, S_IWUSR | S_IRUGO, WORK_REGISTER_GAIN,
		M09_REGISTER_GAIN, EV_REGISTER_GAIN, 0, 31);
/* m06, m09: range 0-31, m12: range 0-16 */
static EDT_ATTR(offset, S_IWUSR | S_IRUGO, WORK_REGISTER_OFFSET,
		M09_REGISTER_OFFSET, NO_REGISTER, 0, 31);
/* m06, m09, m12: no supported, ev_ft: range 0-80 */
static EDT_ATTR(offset_x, S_IWUSR | S_IRUGO, NO_REGISTER, NO_REGISTER,
		EV_REGISTER_OFFSET_X, 0, 80);
/* m06, m09, m12: no supported, ev_ft: range 0-80 */
static EDT_ATTR(offset_y, S_IWUSR | S_IRUGO, NO_REGISTER, NO_REGISTER,
		EV_REGISTER_OFFSET_Y, 0, 80);
/* m06: range 20 to 80, m09: range 0 to 30, m12: range 1 to 255... */
static EDT_ATTR(threshold, S_IWUSR | S_IRUGO, WORK_REGISTER_THRESHOLD,
		M09_REGISTER_THRESHOLD, EV_REGISTER_THRESHOLD, 0, 255);
/* m06: range 3 to 14, m12: range 1 to 255 */
static EDT_ATTR(report_rate, S_IWUSR | S_IRUGO, WORK_REGISTER_REPORT_RATE,
		M12_REGISTER_REPORT_RATE, NO_REGISTER, 0, 255);

static ssize_t model_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);

	return sysfs_emit(buf, "%s\n", tsdata->name);
}

static DEVICE_ATTR_RO(model);

static ssize_t fw_version_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);

	return sysfs_emit(buf, "%s\n", tsdata->fw_version);
}

static DEVICE_ATTR_RO(fw_version);

/* m06 only */
static ssize_t header_errors_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);

	return sysfs_emit(buf, "%d\n", tsdata->header_errors);
}

static DEVICE_ATTR_RO(header_errors);

/* m06 only */
static ssize_t crc_errors_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);

	return sysfs_emit(buf, "%d\n", tsdata->crc_errors);
}

static DEVICE_ATTR_RO(crc_errors);

static struct attribute *edt_ft5x06_attrs[] = {
	&edt_ft5x06_attr_gain.dattr.attr,
	&edt_ft5x06_attr_offset.dattr.attr,
	&edt_ft5x06_attr_offset_x.dattr.attr,
	&edt_ft5x06_attr_offset_y.dattr.attr,
	&edt_ft5x06_attr_threshold.dattr.attr,
	&edt_ft5x06_attr_report_rate.dattr.attr,
	&dev_attr_model.attr,
	&dev_attr_fw_version.attr,
	&dev_attr_header_errors.attr,
	&dev_attr_crc_errors.attr,
	NULL
};
ATTRIBUTE_GROUPS(edt_ft5x06);

static void edt_ft5x06_restore_reg_parameters(struct edt_ft5x06_ts_data *tsdata)
{
	struct edt_reg_addr *reg_addr = &tsdata->reg_addr;
	struct regmap *regmap = tsdata->regmap;

	regmap_write(regmap, reg_addr->reg_threshold, tsdata->threshold);
	regmap_write(regmap, reg_addr->reg_gain, tsdata->gain);
	if (reg_addr->reg_offset != NO_REGISTER)
		regmap_write(regmap, reg_addr->reg_offset, tsdata->offset);
	if (reg_addr->reg_offset_x != NO_REGISTER)
		regmap_write(regmap, reg_addr->reg_offset_x, tsdata->offset_x);
	if (reg_addr->reg_offset_y != NO_REGISTER)
		regmap_write(regmap, reg_addr->reg_offset_y, tsdata->offset_y);
	if (reg_addr->reg_report_rate != NO_REGISTER)
		regmap_write(regmap, reg_addr->reg_report_rate,
			     tsdata->report_rate);
}

#ifdef CONFIG_DEBUG_FS
static int edt_ft5x06_factory_mode(struct edt_ft5x06_ts_data *tsdata)
{
	struct i2c_client *client = tsdata->client;
	int retries = EDT_SWITCH_MODE_RETRIES;
	unsigned int val;
	int error;

	if (tsdata->version != EDT_M06) {
		dev_err(&client->dev,
			"No factory mode support for non-M06 devices\n");
		return -EINVAL;
	}

	disable_irq(client->irq);

	if (!tsdata->raw_buffer) {
		tsdata->raw_bufsize = tsdata->num_x * tsdata->num_y *
				      sizeof(u16);
		tsdata->raw_buffer = kzalloc(tsdata->raw_bufsize, GFP_KERNEL);
		if (!tsdata->raw_buffer) {
			error = -ENOMEM;
			goto err_out;
		}
	}

	/* mode register is 0x3c when in the work mode */
	error = regmap_write(tsdata->regmap, WORK_REGISTER_OPMODE, 0x03);
	if (error) {
		dev_err(&client->dev,
			"failed to switch to factory mode, error %d\n", error);
		goto err_out;
	}

	tsdata->factory_mode = true;
	do {
		mdelay(EDT_SWITCH_MODE_DELAY);
		/* mode register is 0x01 when in factory mode */
		error = regmap_read(tsdata->regmap, FACTORY_REGISTER_OPMODE,
				    &val);
		if (!error && val == 0x03)
			break;
	} while (--retries > 0);

	if (retries == 0) {
		dev_err(&client->dev, "not in factory mode after %dms.\n",
			EDT_SWITCH_MODE_RETRIES * EDT_SWITCH_MODE_DELAY);
		error = -EIO;
		goto err_out;
	}

	return 0;

err_out:
	kfree(tsdata->raw_buffer);
	tsdata->raw_buffer = NULL;
	tsdata->factory_mode = false;
	enable_irq(client->irq);

	return error;
}

static int edt_ft5x06_work_mode(struct edt_ft5x06_ts_data *tsdata)
{
	struct i2c_client *client = tsdata->client;
	int retries = EDT_SWITCH_MODE_RETRIES;
	unsigned int val;
	int error;

	/* mode register is 0x01 when in the factory mode */
	error = regmap_write(tsdata->regmap, FACTORY_REGISTER_OPMODE, 0x1);
	if (error) {
		dev_err(&client->dev,
			"failed to switch to work mode, error: %d\n", error);
		return error;
	}

	tsdata->factory_mode = false;

	do {
		mdelay(EDT_SWITCH_MODE_DELAY);
		/* mode register is 0x01 when in factory mode */
		error = regmap_read(tsdata->regmap, WORK_REGISTER_OPMODE, &val);
		if (!error && val == 0x01)
			break;
	} while (--retries > 0);

	if (retries == 0) {
		dev_err(&client->dev, "not in work mode after %dms.\n",
			EDT_SWITCH_MODE_RETRIES * EDT_SWITCH_MODE_DELAY);
		tsdata->factory_mode = true;
		return -EIO;
	}

	kfree(tsdata->raw_buffer);
	tsdata->raw_buffer = NULL;

	edt_ft5x06_restore_reg_parameters(tsdata);
	enable_irq(client->irq);

	return 0;
}

static int edt_ft5x06_debugfs_mode_get(void *data, u64 *mode)
{
	struct edt_ft5x06_ts_data *tsdata = data;

	*mode = tsdata->factory_mode;

	return 0;
};

static int edt_ft5x06_debugfs_mode_set(void *data, u64 mode)
{
	struct edt_ft5x06_ts_data *tsdata = data;
	int retval = 0;

	if (mode > 1)
		return -ERANGE;

	mutex_lock(&tsdata->mutex);

	if (mode != tsdata->factory_mode) {
		retval = mode ? edt_ft5x06_factory_mode(tsdata) :
				edt_ft5x06_work_mode(tsdata);
	}

	mutex_unlock(&tsdata->mutex);

	return retval;
};

DEFINE_SIMPLE_ATTRIBUTE(debugfs_mode_fops, edt_ft5x06_debugfs_mode_get,
			edt_ft5x06_debugfs_mode_set, "%llu\n");

static ssize_t edt_ft5x06_debugfs_raw_data_read(struct file *file,
						char __user *buf, size_t count,
						loff_t *off)
{
	struct edt_ft5x06_ts_data *tsdata = file->private_data;
	struct i2c_client *client = tsdata->client;
	int retries  = EDT_RAW_DATA_RETRIES;
	unsigned int val;
	int i, error;
	size_t read = 0;
	int colbytes;
	u8 *rdbuf;

	if (*off < 0 || *off >= tsdata->raw_bufsize)
		return 0;

	mutex_lock(&tsdata->mutex);

	if (!tsdata->factory_mode || !tsdata->raw_buffer) {
		error = -EIO;
		goto out;
	}

	error = regmap_write(tsdata->regmap, 0x08, 0x01);
	if (error) {
		dev_err(&client->dev,
			"failed to write 0x08 register, error %d\n", error);
		goto out;
	}

	do {
		usleep_range(EDT_RAW_DATA_DELAY, EDT_RAW_DATA_DELAY + 100);
		error = regmap_read(tsdata->regmap, 0x08, &val);
		if (error) {
			dev_err(&client->dev,
				"failed to read 0x08 register, error %d\n",
				error);
			goto out;
		}

		if (val == 1)
			break;
	} while (--retries > 0);

	if (retries == 0) {
		dev_err(&client->dev,
			"timed out waiting for register to settle\n");
		error = -ETIMEDOUT;
		goto out;
	}

	rdbuf = tsdata->raw_buffer;
	colbytes = tsdata->num_y * sizeof(u16);

	for (i = 0; i < tsdata->num_x; i++) {
		rdbuf[0] = i;  /* column index */
		error = regmap_bulk_read(tsdata->regmap, 0xf5, rdbuf, colbytes);
		if (error)
			goto out;

		rdbuf += colbytes;
	}

	read = min_t(size_t, count, tsdata->raw_bufsize - *off);
	if (copy_to_user(buf, tsdata->raw_buffer + *off, read)) {
		error = -EFAULT;
		goto out;
	}

	*off += read;
out:
	mutex_unlock(&tsdata->mutex);
	return error ?: read;
};

static const struct file_operations debugfs_raw_data_fops = {
	.open = simple_open,
	.read = edt_ft5x06_debugfs_raw_data_read,
};

static void edt_ft5x06_ts_prepare_debugfs(struct edt_ft5x06_ts_data *tsdata)
{
	struct dentry *debug_dir = tsdata->client->debugfs;

	debugfs_create_u16("num_x", S_IRUSR, debug_dir, &tsdata->num_x);
	debugfs_create_u16("num_y", S_IRUSR, debug_dir, &tsdata->num_y);

	debugfs_create_file("mode", S_IRUSR | S_IWUSR,
			    debug_dir, tsdata, &debugfs_mode_fops);
	debugfs_create_file("raw_data", S_IRUSR,
			    debug_dir, tsdata, &debugfs_raw_data_fops);
}

static void edt_ft5x06_ts_teardown_debugfs(struct edt_ft5x06_ts_data *tsdata)
{
	guard(mutex)(&tsdata->mutex);

	kfree(tsdata->raw_buffer);
	tsdata->raw_buffer = NULL;
}

#else

static int edt_ft5x06_factory_mode(struct edt_ft5x06_ts_data *tsdata)
{
	return -ENOSYS;
}

static void edt_ft5x06_ts_prepare_debugfs(struct edt_ft5x06_ts_data *tsdata)
{
}

static void edt_ft5x06_ts_teardown_debugfs(struct edt_ft5x06_ts_data *tsdata)
{
}

#endif /* CONFIG_DEBUGFS */

static int edt_ft5x06_ts_identify(struct i2c_client *client,
				  struct edt_ft5x06_ts_data *tsdata)
{
	u8 rdbuf[EDT_NAME_LEN];
	char *p;
	int error;
	char *model_name = tsdata->name;
	char *fw_version = tsdata->fw_version;

	/* see what we find if we assume it is a M06 *
	 * if we get less than EDT_NAME_LEN, we don't want
	 * to have garbage in there
	 */
	memset(rdbuf, 0, sizeof(rdbuf));
	{
		unsigned int chip_id = 0xff;

		/*
		 * FT3658U (chip id 0x56) enters factory mode (0x40) on 0xBB
		 * bulk reads; identify it directly from 0xA6/0xA8 instead.
		 */
		if (!regmap_read(tsdata->regmap, 0xA3, &chip_id) &&
		    chip_id == 0x56) {
			tsdata->version = GENERIC_FT;
			regmap_bulk_read(tsdata->regmap, 0xA6, rdbuf, 1);
			snprintf(fw_version, EDT_NAME_LEN, "0x%02x", rdbuf[0]);
			regmap_bulk_read(tsdata->regmap, 0xA8, rdbuf, 1);
			snprintf(model_name, EDT_NAME_LEN, "ft3658u (%02x)",
				 rdbuf[0]);
			regmap_write(tsdata->regmap, 0x00, 0x00);
			msleep(20);
			return 0;
		}
	}
	error = regmap_bulk_read(tsdata->regmap, 0xBB, rdbuf, EDT_NAME_LEN - 1);
	if (error)
		return error;

	/* Probe content for something consistent.
	 * M06 starts with a response byte, M12 gives the data directly.
	 * M09/Generic does not provide model number information.
	 */
	if (!strncasecmp(rdbuf + 1, "EP0", 3)) {
		tsdata->version = EDT_M06;

		/* remove last '$' end marker */
		rdbuf[EDT_NAME_LEN - 1] = '\0';
		if (rdbuf[EDT_NAME_LEN - 2] == '$')
			rdbuf[EDT_NAME_LEN - 2] = '\0';

		/* look for Model/Version separator */
		p = strchr(rdbuf, '*');
		if (p)
			*p++ = '\0';
		strscpy(model_name, rdbuf + 1, EDT_NAME_LEN);
		strscpy(fw_version, p ? p : "", EDT_NAME_LEN);

		regmap_exit(tsdata->regmap);
		tsdata->regmap = regmap_init_i2c(client,
						 &edt_M06_i2c_regmap_config);
		if (IS_ERR(tsdata->regmap)) {
			dev_err(&client->dev, "regmap allocation failed\n");
			return PTR_ERR(tsdata->regmap);
		}
	} else if (!strncasecmp(rdbuf, "EP0", 3)) {
		tsdata->version = EDT_M12;

		/* remove last '$' end marker */
		rdbuf[EDT_NAME_LEN - 2] = '\0';
		if (rdbuf[EDT_NAME_LEN - 3] == '$')
			rdbuf[EDT_NAME_LEN - 3] = '\0';

		/* look for Model/Version separator */
		p = strchr(rdbuf, '*');
		if (p)
			*p++ = '\0';
		strscpy(model_name, rdbuf, EDT_NAME_LEN);
		strscpy(fw_version, p ? p : "", EDT_NAME_LEN);
	} else {
		/* If it is not an EDT M06/M12 touchscreen, then the model
		 * detection is a bit hairy. The different ft5x06
		 * firmwares around don't reliably implement the
		 * identification registers. Well, we'll take a shot.
		 *
		 * The main difference between generic focaltec based
		 * touches and EDT M09 is that we know how to retrieve
		 * the max coordinates for the latter.
		 */
		tsdata->version = GENERIC_FT;

		error = regmap_bulk_read(tsdata->regmap, 0xA6, rdbuf, 2);
		if (error)
			return error;

		strscpy(fw_version, rdbuf, 2);

		error = regmap_bulk_read(tsdata->regmap, 0xA8, rdbuf, 1);
		if (error)
			return error;

		/* This "model identification" is not exact. Unfortunately
		 * not all firmwares for the ft5x06 put useful values in
		 * the identification registers.
		 */
		switch (rdbuf[0]) {
		case 0x11:   /* EDT EP0110M09 */
		case 0x35:   /* EDT EP0350M09 */
		case 0x43:   /* EDT EP0430M09 */
		case 0x50:   /* EDT EP0500M09 */
		case 0x57:   /* EDT EP0570M09 */
		case 0x70:   /* EDT EP0700M09 */
			tsdata->version = EDT_M09;
			snprintf(model_name, EDT_NAME_LEN, "EP0%i%i0M09",
				 rdbuf[0] >> 4, rdbuf[0] & 0x0F);
			break;
		case 0xa1:   /* EDT EP1010ML00 */
			tsdata->version = EDT_M09;
			snprintf(model_name, EDT_NAME_LEN, "EP%i%i0ML00",
				 rdbuf[0] >> 4, rdbuf[0] & 0x0F);
			break;
		case 0x5a:   /* Solomon Goldentek Display */
			snprintf(model_name, EDT_NAME_LEN, "GKTW50SCED1R0");
			break;
		case 0x59:  /* Evervision Display with FT5xx6 TS */
			tsdata->version = EV_FT;
			error = regmap_bulk_read(tsdata->regmap, 0x53, rdbuf, 1);
			if (error)
				return error;
			strscpy(fw_version, rdbuf, 1);
			snprintf(model_name, EDT_NAME_LEN,
				 "EVERVISION-FT5726NEi");
			break;
		default:
			snprintf(model_name, EDT_NAME_LEN,
				 "generic ft5x06 (%02x)",
				 rdbuf[0]);
			break;
		}
	}

	return 0;
}

static void edt_ft5x06_ts_get_defaults(struct device *dev,
				       struct edt_ft5x06_ts_data *tsdata)
{
	struct edt_reg_addr *reg_addr = &tsdata->reg_addr;
	struct regmap *regmap = tsdata->regmap;
	u32 val;
	int error;

	error = device_property_read_u32(dev, "threshold", &val);
	if (!error) {
		regmap_write(regmap, reg_addr->reg_threshold, val);
		tsdata->threshold = val;
	}

	error = device_property_read_u32(dev, "gain", &val);
	if (!error) {
		regmap_write(regmap, reg_addr->reg_gain, val);
		tsdata->gain = val;
	}

	error = device_property_read_u32(dev, "offset", &val);
	if (!error) {
		if (reg_addr->reg_offset != NO_REGISTER)
			regmap_write(regmap, reg_addr->reg_offset, val);
		tsdata->offset = val;
	}

	error = device_property_read_u32(dev, "offset-x", &val);
	if (!error) {
		if (reg_addr->reg_offset_x != NO_REGISTER)
			regmap_write(regmap, reg_addr->reg_offset_x, val);
		tsdata->offset_x = val;
	}

	error = device_property_read_u32(dev, "offset-y", &val);
	if (!error) {
		if (reg_addr->reg_offset_y != NO_REGISTER)
			regmap_write(regmap, reg_addr->reg_offset_y, val);
		tsdata->offset_y = val;
	}
}

static void edt_ft5x06_ts_get_parameters(struct edt_ft5x06_ts_data *tsdata)
{
	struct edt_reg_addr *reg_addr = &tsdata->reg_addr;
	struct regmap *regmap = tsdata->regmap;
	unsigned int val;

	regmap_read(regmap, reg_addr->reg_threshold, &tsdata->threshold);
	regmap_read(regmap, reg_addr->reg_gain, &tsdata->gain);
	if (reg_addr->reg_offset != NO_REGISTER)
		regmap_read(regmap, reg_addr->reg_offset, &tsdata->offset);
	if (reg_addr->reg_offset_x != NO_REGISTER)
		regmap_read(regmap, reg_addr->reg_offset_x, &tsdata->offset_x);
	if (reg_addr->reg_offset_y != NO_REGISTER)
		regmap_read(regmap, reg_addr->reg_offset_y, &tsdata->offset_y);
	if (reg_addr->reg_report_rate != NO_REGISTER)
		regmap_read(regmap, reg_addr->reg_report_rate,
			    &tsdata->report_rate);
	tsdata->num_x = EDT_DEFAULT_NUM_X;
	if (reg_addr->reg_num_x != NO_REGISTER) {
		if (!regmap_read(regmap, reg_addr->reg_num_x, &val))
			tsdata->num_x = val;
	}
	tsdata->num_y = EDT_DEFAULT_NUM_Y;
	if (reg_addr->reg_num_y != NO_REGISTER) {
		if (!regmap_read(regmap, reg_addr->reg_num_y, &val))
			tsdata->num_y = val;
	}
}

static void edt_ft5x06_ts_set_tdata_parameters(struct edt_ft5x06_ts_data *tsdata)
{
	int crclen;

	if (tsdata->version == EDT_M06) {
		tsdata->tdata_cmd = 0xf9;
		tsdata->tdata_offset = 5;
		tsdata->point_len = 4;
		crclen = 1;
	} else if (tsdata->version == GENERIC_FT &&
		   !strncmp(tsdata->name, "ft3658u", 7)) {
		tsdata->tdata_cmd = 0x01;
		tsdata->tdata_offset = 2;
		tsdata->point_len = 6;
		crclen = 0;
	} else {
		tsdata->tdata_cmd = 0x0;
		tsdata->tdata_offset = 3;
		tsdata->point_len = 6;
		crclen = 0;
	}

	tsdata->tdata_len = tsdata->point_len * tsdata->max_support_points +
		tsdata->tdata_offset + crclen;
}

static void edt_ft5x06_ts_set_regs(struct edt_ft5x06_ts_data *tsdata)
{
	struct edt_reg_addr *reg_addr = &tsdata->reg_addr;

	switch (tsdata->version) {
	case EDT_M06:
		reg_addr->reg_threshold = WORK_REGISTER_THRESHOLD;
		reg_addr->reg_report_rate = WORK_REGISTER_REPORT_RATE;
		reg_addr->reg_gain = WORK_REGISTER_GAIN;
		reg_addr->reg_offset = WORK_REGISTER_OFFSET;
		reg_addr->reg_offset_x = NO_REGISTER;
		reg_addr->reg_offset_y = NO_REGISTER;
		reg_addr->reg_num_x = WORK_REGISTER_NUM_X;
		reg_addr->reg_num_y = WORK_REGISTER_NUM_Y;
		break;

	case EDT_M09:
	case EDT_M12:
		reg_addr->reg_threshold = M09_REGISTER_THRESHOLD;
		reg_addr->reg_report_rate = tsdata->version == EDT_M12 ?
			M12_REGISTER_REPORT_RATE : NO_REGISTER;
		reg_addr->reg_gain = M09_REGISTER_GAIN;
		reg_addr->reg_offset = M09_REGISTER_OFFSET;
		reg_addr->reg_offset_x = NO_REGISTER;
		reg_addr->reg_offset_y = NO_REGISTER;
		reg_addr->reg_num_x = M09_REGISTER_NUM_X;
		reg_addr->reg_num_y = M09_REGISTER_NUM_Y;
		break;

	case EV_FT:
		reg_addr->reg_threshold = EV_REGISTER_THRESHOLD;
		reg_addr->reg_report_rate = NO_REGISTER;
		reg_addr->reg_gain = EV_REGISTER_GAIN;
		reg_addr->reg_offset = NO_REGISTER;
		reg_addr->reg_offset_x = EV_REGISTER_OFFSET_X;
		reg_addr->reg_offset_y = EV_REGISTER_OFFSET_Y;
		reg_addr->reg_num_x = NO_REGISTER;
		reg_addr->reg_num_y = NO_REGISTER;
		break;

	case GENERIC_FT:
		/* this is a guesswork */
		reg_addr->reg_threshold = M09_REGISTER_THRESHOLD;
		reg_addr->reg_report_rate = NO_REGISTER;
		reg_addr->reg_gain = M09_REGISTER_GAIN;
		reg_addr->reg_offset = M09_REGISTER_OFFSET;
		reg_addr->reg_offset_x = NO_REGISTER;
		reg_addr->reg_offset_y = NO_REGISTER;
		reg_addr->reg_num_x = NO_REGISTER;
		reg_addr->reg_num_y = NO_REGISTER;
		break;
	}
}

static void edt_ft5x06_exit_regmap(void *arg)
{
	struct edt_ft5x06_ts_data *data = arg;

	if (!IS_ERR_OR_NULL(data->regmap))
		regmap_exit(data->regmap);
}

static void edt_ft5x06_disable_regulators(void *arg)
{
	struct edt_ft5x06_ts_data *data = arg;

	regulator_disable(data->vcc);
	regulator_disable(data->iovcc);
}

static void edt_ft5x06_ft3658u_release_all(struct edt_ft5x06_ts_data *tsdata)
{
	int i;

	for (i = 0; i < tsdata->max_support_points; i++) {
		input_mt_slot(tsdata->input, i);
		input_mt_report_slot_state(tsdata->input, MT_TOOL_FINGER, false);
	}
	input_mt_report_pointer_emulation(tsdata->input, true);
	input_sync(tsdata->input);
}

static void edt_ft5x06_ft3658u_irq_set(struct edt_ft5x06_ts_data *tsdata,
				       bool enable)
{
	if (!enable && !tsdata->irq_disabled) {
		disable_irq(tsdata->client->irq);
		tsdata->irq_disabled = true;
	} else if (enable && tsdata->irq_disabled) {
		enable_irq(tsdata->client->irq);
		tsdata->irq_disabled = false;
	}
}

/* Rejection of touches at the edges, for the orientation of the display */
static int ft3658u_write_edge_mode(struct edt_ft5x06_ts_data *tsdata)
{
	unsigned int mode = 0;

	/* 0: portrait, 1 and 2: the two landscape orientations */
	if (!(tsdata->edge_limit & 1) && tsdata->direction <= 2)
		mode = tsdata->direction;

	return regmap_write(tsdata->regmap, FT3658U_REG_EDGE_MODE, mode);
}

/* The vendor framework selects the report rate with these numbers */
static int ft3658u_write_game_mode(struct edt_ft5x06_ts_data *tsdata)
{
	unsigned int rate;

	switch (tsdata->game_mode) {
	case 0:
		rate = 0;
		break;
	case 180:
		rate = FT3658U_GAME_180HZ;
		break;
	case 600:
		rate = FT3658U_GAME_720HZ;
		break;
	default:
		rate = FT3658U_GAME_240HZ;
		break;
	}

	return regmap_write(tsdata->regmap, FT3658U_REG_GAME_MODE, rate);
}

/* Filter the noise of a charger */
static int ft3658u_write_charger_mode(struct edt_ft5x06_ts_data *tsdata)
{
	return regmap_write(tsdata->regmap, FT3658U_REG_CHARGER_MODE, !!tsdata->charging);
}

/* The levels of the settings app, with the values of the vendor device tree */
static const u8 ft3658u_smooth_levels[] = { 255, 15, 40, 80, 160, 240 };
static const u8 ft3658u_sensitive_levels[] = { 255, 30, 25, 20, 15, 5 };

static int ft3658u_write_smooth_level(struct edt_ft5x06_ts_data *tsdata)
{
	return regmap_write(tsdata->regmap, FT3658U_REG_SMOOTH_LEVEL,
			    ft3658u_smooth_levels[tsdata->smooth_level]);
}

static int ft3658u_write_sensitive_level(struct edt_ft5x06_ts_data *tsdata)
{
	return regmap_write(tsdata->regmap, FT3658U_REG_SENSITIVE_LEVEL,
			    ft3658u_sensitive_levels[tsdata->sensitive_level]);
}

/* A reset clears the settings */
static void ft3658u_restore_settings(struct edt_ft5x06_ts_data *tsdata)
{
	if (tsdata->fod_enabled)
		ft3658u_write_fod_enable(tsdata);
	if (tsdata->game_mode)
		ft3658u_write_game_mode(tsdata);
	if (tsdata->direction)
		ft3658u_write_edge_mode(tsdata);
	if (tsdata->charging)
		ft3658u_write_charger_mode(tsdata);
	if (tsdata->headset)
		regmap_write(tsdata->regmap, FT3658U_REG_HEADSET_MODE, 1);
	if (tsdata->smooth_level)
		ft3658u_write_smooth_level(tsdata);
	if (tsdata->sensitive_level)
		ft3658u_write_sensitive_level(tsdata);
}

/* Leave hibernation, with the interrupt disabled */
static void ft3658u_restart(struct edt_ft5x06_ts_data *tsdata)
{
	unsigned int mode = 0;
	u8 dummy[21];
	int retry;

	if (tsdata->reset_gpio) {
		gpiod_set_value_cansleep(tsdata->reset_gpio, 1);
		msleep(5);
		gpiod_set_value_cansleep(tsdata->reset_gpio, 0);
		msleep(200);
	}

	regmap_write(tsdata->regmap, PMOD_REGISTER_OPMODE, 0x00);

	/* FT3658U FW 0x2c can reset into factory mode (0x40); kick back to 0x00. */
	for (retry = 0; retry < 10; retry++) {
		if (regmap_read(tsdata->regmap, 0x00, &mode) || mode == 0x00)
			break;
		regmap_write(tsdata->regmap, 0x00, 0x00);
		msleep(30);
	}

	/* Flush any power-on dummy frame so level-low INT releases cleanly. */
	regmap_bulk_read(tsdata->regmap, 0x01, dummy, sizeof(dummy));

	ft3658u_restore_settings(tsdata);
}

static void edt_ft5x06_ft3658u_sleep(struct edt_ft5x06_ts_data *tsdata)
{
	mutex_lock(&tsdata->mutex);
	if (tsdata->sleeping) {
		mutex_unlock(&tsdata->mutex);
		return;
	}

	edt_ft5x06_ft3658u_irq_set(tsdata, false);
	edt_ft5x06_ft3658u_release_all(tsdata);

	/* Stay awake for gestures and the fingerprint sensor if they are in use */
	if ((tsdata->double_tap || tsdata->fod_enabled) && !tsdata->pm_suspended) {
		int error = ft3658u_enable_gestures(tsdata);

		if (!error) {
			tsdata->gesture_mode = true;
			tsdata->sleeping = true;
			edt_ft5x06_ft3658u_irq_set(tsdata, true);
			mutex_unlock(&tsdata->mutex);
			return;
		}
		dev_warn(&tsdata->client->dev, "failed to enable gestures: %d\n", error);
	}

	if (tsdata->fod_down)
		ft3658u_report_fod(tsdata, false, 0);

	if (tsdata->reset_gpio)
		regmap_write(tsdata->regmap, PMOD_REGISTER_OPMODE,
			     PMOD_REGISTER_HIBERNATE);

	tsdata->sleeping = true;
	mutex_unlock(&tsdata->mutex);
}

static void edt_ft5x06_ft3658u_wake(struct edt_ft5x06_ts_data *tsdata)
{
	mutex_lock(&tsdata->mutex);
	if (!tsdata->sleeping || tsdata->pm_suspended || tsdata->panel_off || tsdata->aod) {
		mutex_unlock(&tsdata->mutex);
		return;
	}

	if (tsdata->gesture_mode) {
		unsigned int val;

		/*
		 * The reset makes the firmware calibrate again, or it may report
		 * touches that are not there. Leave it out only for a finger on
		 * the fingerprint sensor, which would be lost.
		 */
		edt_ft5x06_ft3658u_irq_set(tsdata, false);
		tsdata->gesture_mode = false;
		if (tsdata->fod_down) {
			regmap_write(tsdata->regmap, FT3658U_REG_HEADSET_MODE,
				     tsdata->headset);
			if (!regmap_write(tsdata->regmap, FT3658U_REG_GESTURE_EN, 0) &&
			    !regmap_read(tsdata->regmap, FT3658U_REG_GESTURE_EN, &val) &&
			    !val) {
				tsdata->sleeping = false;
				edt_ft5x06_ft3658u_irq_set(tsdata, true);
				mutex_unlock(&tsdata->mutex);
				return;
			}
			ft3658u_report_fod(tsdata, false, 0);
		}
	}

	ft3658u_restart(tsdata);
	edt_ft5x06_ft3658u_release_all(tsdata);

	tsdata->sleeping = false;
	edt_ft5x06_ft3658u_irq_set(tsdata, true);
	mutex_unlock(&tsdata->mutex);
}

static void ft3658u_resume_work(struct work_struct *work)
{
	struct edt_ft5x06_ts_data *tsdata =
		container_of(work, struct edt_ft5x06_ts_data, resume_work);

	if (READ_ONCE(tsdata->aod))
		edt_ft5x06_ft3658u_sleep(tsdata);
	else
		edt_ft5x06_ft3658u_wake(tsdata);
}

/* Android ignores touches in the always-on display, but wants the gestures */
static int ft3658u_ofp_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct edt_ft5x06_ts_data *tsdata =
		container_of(nb, struct edt_ft5x06_ts_data, ofp_nb);

	if (event != SM8250_OFP_AOD_ON && event != SM8250_OFP_AOD_OFF)
		return NOTIFY_OK;

	mutex_lock(&tsdata->mutex);
	WRITE_ONCE(tsdata->aod, event == SM8250_OFP_AOD_ON);
	if (!tsdata->pm_suspended && !tsdata->panel_off)
		schedule_work(&tsdata->resume_work);
	mutex_unlock(&tsdata->mutex);

	return NOTIFY_OK;
}

void ft3658u_panel_notify(bool on)
{
	struct edt_ft5x06_ts_data *tsdata;

	mutex_lock(&ft3658u_lock);
	tsdata = ft3658u_tsdata;
	if (!tsdata) {
		mutex_unlock(&ft3658u_lock);
		return;
	}

	if (!on) {
		mutex_lock(&tsdata->mutex);
		tsdata->panel_off = true;
		mutex_unlock(&tsdata->mutex);
		cancel_work_sync(&tsdata->resume_work);
		edt_ft5x06_ft3658u_sleep(tsdata);
	} else {
		mutex_lock(&tsdata->mutex);
		tsdata->panel_off = false;
		if (!tsdata->pm_suspended)
			schedule_work(&tsdata->resume_work);
		mutex_unlock(&tsdata->mutex);
	}
	mutex_unlock(&ft3658u_lock);
}
EXPORT_SYMBOL_GPL(ft3658u_panel_notify);

/* The controller can filter the noise of a wired headset */
void ft3658u_headset_notify(bool plugged)
{
	struct edt_ft5x06_ts_data *tsdata;

	mutex_lock(&ft3658u_lock);
	tsdata = ft3658u_tsdata;
	if (tsdata) {
		mutex_lock(&tsdata->mutex);
		if (tsdata->headset != plugged) {
			tsdata->headset = plugged;
			if (!tsdata->pm_suspended && !tsdata->sleeping)
				regmap_write(tsdata->regmap, FT3658U_REG_HEADSET_MODE,
					     plugged);
		}
		mutex_unlock(&tsdata->mutex);
	}
	mutex_unlock(&ft3658u_lock);
}
EXPORT_SYMBOL_GPL(ft3658u_headset_notify);

/* Apply settings that change while the screen is off */
static void ft3658u_update_gestures(struct edt_ft5x06_ts_data *tsdata)
{
	int error;

	lockdep_assert_held(&tsdata->mutex);

	if (!tsdata->sleeping || tsdata->pm_suspended)
		return;

	if (!tsdata->gesture_mode) {
		if (!tsdata->double_tap && !tsdata->fod_enabled)
			return;
		ft3658u_restart(tsdata);
	}

	edt_ft5x06_ft3658u_irq_set(tsdata, false);
	error = ft3658u_enable_gestures(tsdata);
	if (error) {
		dev_warn(&tsdata->client->dev, "failed to enable gestures: %d\n", error);
		return;
	}
	tsdata->gesture_mode = true;
	edt_ft5x06_ft3658u_irq_set(tsdata, true);
}

#define FT3658U_PROC(_name)							\
static int ft3658u_##_name##_open(struct inode *inode, struct file *file)	\
{										\
	return single_open(file, ft3658u_##_name##_show, pde_data(inode));	\
}										\
static const struct proc_ops ft3658u_##_name##_ops = {				\
	.proc_open = ft3658u_##_name##_open,					\
	.proc_read = seq_read,							\
	.proc_write = ft3658u_##_name##_write,					\
	.proc_lseek = seq_lseek,						\
	.proc_release = single_release,						\
}

static int ft3658u_double_tap_enable_show(struct seq_file *m, void *v)
{
	struct edt_ft5x06_ts_data *tsdata = m->private;

	seq_printf(m, "%u\n", tsdata->double_tap);
	return 0;
}

static ssize_t ft3658u_double_tap_enable_write(struct file *file, const char __user *ubuf,
					       size_t count, loff_t *ppos)
{
	struct edt_ft5x06_ts_data *tsdata = pde_data(file_inode(file));
	u32 val;
	int error;

	error = kstrtou32_from_user(ubuf, count, 0, &val);
	if (error)
		return error;
	/* The other values are for functions this controller does not have */
	if (val > 3)
		return count;

	mutex_lock(&tsdata->mutex);
	tsdata->double_tap = val;
	ft3658u_update_gestures(tsdata);
	mutex_unlock(&tsdata->mutex);

	return count;
}
FT3658U_PROC(double_tap_enable);

static int ft3658u_double_tap_enable_indep_show(struct seq_file *m, void *v)
{
	struct edt_ft5x06_ts_data *tsdata = m->private;

	seq_printf(m, "%x\n", tsdata->gesture_mask);
	return 0;
}

static ssize_t ft3658u_double_tap_enable_indep_write(struct file *file,
						     const char __user *ubuf,
						     size_t count, loff_t *ppos)
{
	struct edt_ft5x06_ts_data *tsdata = pde_data(file_inode(file));
	u32 val;
	int error;

	/* Written as a decimal number, but shown in hexadecimal */
	error = kstrtou32_from_user(ubuf, count, 10, &val);
	if (error)
		return error;

	mutex_lock(&tsdata->mutex);
	tsdata->gesture_mask = val;
	ft3658u_update_gestures(tsdata);
	mutex_unlock(&tsdata->mutex);

	return count;
}
FT3658U_PROC(double_tap_enable_indep);

static int ft3658u_fp_enable_show(struct seq_file *m, void *v)
{
	struct edt_ft5x06_ts_data *tsdata = m->private;

	seq_printf(m, "%u\n", tsdata->fod_enabled);
	return 0;
}

static ssize_t ft3658u_fp_enable_write(struct file *file, const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct edt_ft5x06_ts_data *tsdata = pde_data(file_inode(file));
	u32 val;
	int error;

	error = kstrtou32_from_user(ubuf, count, 0, &val);
	if (error)
		return error;

	mutex_lock(&tsdata->mutex);
	WRITE_ONCE(tsdata->fod_enabled, !!val);
	if (!tsdata->pm_suspended && (!tsdata->sleeping || tsdata->gesture_mode)) {
		error = ft3658u_write_fod_enable(tsdata);
		if (error)
			dev_warn(&tsdata->client->dev,
				 "failed to set fingerprint detection: %d\n", error);
	} else {
		ft3658u_update_gestures(tsdata);
	}
	mutex_unlock(&tsdata->mutex);

	return count;
}
FT3658U_PROC(fp_enable);

/*
 * Settings for touches, written at once or after the next reset. The framework also
 * writes commands for other controllers there, which the vendor kernel ignores.
 */
#define FT3658U_SETTING(_name, _field, _base, _max, _apply)			\
static int ft3658u_##_name##_show(struct seq_file *m, void *v)			\
{										\
	struct edt_ft5x06_ts_data *tsdata = m->private;				\
										\
	seq_printf(m, _base == 16 ? "%x\n" : "%u\n", tsdata->_field);		\
	return 0;								\
}										\
static ssize_t ft3658u_##_name##_write(struct file *file, const char __user *ubuf, \
				       size_t count, loff_t *ppos)		\
{										\
	struct edt_ft5x06_ts_data *tsdata = pde_data(file_inode(file));		\
	u32 val;								\
	int error;								\
										\
	error = kstrtou32_from_user(ubuf, count, _base, &val);			\
	if (error)								\
		return error == -EFAULT ? error : count;			\
	if (val > _max)								\
		return count;							\
										\
	mutex_lock(&tsdata->mutex);						\
	tsdata->_field = val;							\
	if (!tsdata->pm_suspended && (!tsdata->sleeping || tsdata->gesture_mode)) { \
		error = _apply(tsdata);						\
		if (error)							\
			dev_warn(&tsdata->client->dev, "failed to set " #_name ": %d\n", \
				 error);					\
	}									\
	mutex_unlock(&tsdata->mutex);						\
										\
	return count;								\
}										\
FT3658U_PROC(_name)

FT3658U_SETTING(game_switch_enable, game_mode, 16, U32_MAX - 1, ft3658u_write_game_mode);
FT3658U_SETTING(oplus_tp_direction, direction, 10, 2, ft3658u_write_edge_mode);
FT3658U_SETTING(oplus_tp_limit_enable, edge_limit, 16, 0x1f, ft3658u_write_edge_mode);
FT3658U_SETTING(charge_detect, charging, 10, U32_MAX - 1, ft3658u_write_charger_mode);
FT3658U_SETTING(smooth_level, smooth_level, 10, ARRAY_SIZE(ft3658u_smooth_levels) - 1,
		ft3658u_write_smooth_level);
FT3658U_SETTING(sensitive_level, sensitive_level, 10,
		ARRAY_SIZE(ft3658u_sensitive_levels) - 1, ft3658u_write_sensitive_level);

static int ft3658u_coordinate_show(struct seq_file *m, void *v)
{
	struct edt_ft5x06_ts_data *tsdata = m->private;
	typeof(tsdata->gesture) gesture;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&tsdata->gesture_lock, flags);
	gesture = tsdata->gesture;
	spin_unlock_irqrestore(&tsdata->gesture_lock, flags);

	seq_printf(m, "%u", gesture.type);
	for (i = 0; i < FT3658U_GESTURE_POINTS; i++)
		seq_printf(m, ",%u:%u", gesture.x[i] / FT3658U_SCALE,
			   gesture.y[i] / FT3658U_SCALE);
	seq_printf(m, ",%u", gesture.clockwise);

	return 0;
}

/* Tells the framework to use single taps in the always-on display */
static int ft3658u_gesture_support_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%lu,\n", BIT(FT3658U_GESTURE_SINGLE_TAP));
	return 0;
}

static void ft3658u_create_proc(struct edt_ft5x06_ts_data *tsdata)
{
	struct proc_dir_entry *dir = proc_mkdir("touchpanel", NULL);

	if (!dir)
		return;

	proc_create_data("double_tap_enable", 0666, dir, &ft3658u_double_tap_enable_ops,
			 tsdata);
	proc_create_data("double_tap_enable_indep", 0666, dir,
			 &ft3658u_double_tap_enable_indep_ops, tsdata);
	proc_create_data("fp_enable", 0666, dir, &ft3658u_fp_enable_ops, tsdata);
	proc_create_data("game_switch_enable", 0666, dir, &ft3658u_game_switch_enable_ops,
			 tsdata);
	proc_create_data("oplus_tp_direction", 0666, dir, &ft3658u_oplus_tp_direction_ops,
			 tsdata);
	proc_create_data("oplus_tp_limit_enable", 0664, dir,
			 &ft3658u_oplus_tp_limit_enable_ops, tsdata);
	proc_create_data("charge_detect", 0666, dir, &ft3658u_charge_detect_ops, tsdata);
	proc_create_data("smooth_level", 0666, dir, &ft3658u_smooth_level_ops, tsdata);
	proc_create_data("sensitive_level", 0666, dir, &ft3658u_sensitive_level_ops, tsdata);
	proc_create_single_data("coordinate", 0444, dir, ft3658u_coordinate_show, tsdata);
	proc_create_single("gesture_support", 0444, dir, ft3658u_gesture_support_show);
}

static int edt_ft5x06_ts_probe(struct i2c_client *client)
{
	const struct i2c_device_id *id = i2c_client_get_device_id(client);
	const struct edt_i2c_chip_data *chip_data;
	struct edt_ft5x06_ts_data *tsdata;
	unsigned int val;
	struct input_dev *input;
	unsigned long irq_flags;
	int error;
	u32 report_rate;

	dev_dbg(&client->dev, "probing for EDT FT5x06 I2C\n");

	tsdata = devm_kzalloc(&client->dev, sizeof(*tsdata), GFP_KERNEL);
	if (!tsdata) {
		dev_err(&client->dev, "failed to allocate driver data.\n");
		return -ENOMEM;
	}

	tsdata->regmap = regmap_init_i2c(client, &edt_ft5x06_i2c_regmap_config);
	if (IS_ERR(tsdata->regmap)) {
		dev_err(&client->dev, "regmap allocation failed\n");
		return PTR_ERR(tsdata->regmap);
	}

	/*
	 * We are not using devm_regmap_init_i2c() and instead install a
	 * custom action because we may replace regmap with M06-specific one
	 * and we need to make sure that it will not be released too early.
	 */
	error = devm_add_action_or_reset(&client->dev, edt_ft5x06_exit_regmap,
					 tsdata);
	if (error)
		return error;

	chip_data = device_get_match_data(&client->dev);
	if (!chip_data)
		chip_data = (const struct edt_i2c_chip_data *)id->driver_data;
	if (!chip_data || !chip_data->max_support_points) {
		dev_err(&client->dev, "invalid or missing chip data\n");
		return -EINVAL;
	}

	tsdata->max_support_points = chip_data->max_support_points;

	tsdata->vcc = devm_regulator_get(&client->dev, "vcc");
	if (IS_ERR(tsdata->vcc))
		return dev_err_probe(&client->dev, PTR_ERR(tsdata->vcc),
				     "failed to request regulator\n");

	tsdata->iovcc = devm_regulator_get(&client->dev, "iovcc");
	if (IS_ERR(tsdata->iovcc)) {
		error = PTR_ERR(tsdata->iovcc);
		if (error != -EPROBE_DEFER)
			dev_err(&client->dev,
				"failed to request iovcc regulator: %d\n", error);
		return error;
	}

	error = regulator_enable(tsdata->iovcc);
	if (error < 0) {
		dev_err(&client->dev, "failed to enable iovcc: %d\n", error);
		return error;
	}

	/* Delay enabling VCC for > 10us (T_ivd) after IOVCC */
	usleep_range(10, 100);

	error = regulator_enable(tsdata->vcc);
	if (error < 0) {
		dev_err(&client->dev, "failed to enable vcc: %d\n", error);
		regulator_disable(tsdata->iovcc);
		return error;
	}

	error = devm_add_action_or_reset(&client->dev,
					 edt_ft5x06_disable_regulators,
					 tsdata);
	if (error)
		return error;

	tsdata->reset_gpio = devm_gpiod_get_optional(&client->dev,
						     "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(tsdata->reset_gpio)) {
		error = PTR_ERR(tsdata->reset_gpio);
		dev_err(&client->dev,
			"Failed to request GPIO reset pin, error %d\n", error);
		return error;
	}

	tsdata->wake_gpio = devm_gpiod_get_optional(&client->dev,
						    "wake", GPIOD_OUT_LOW);
	if (IS_ERR(tsdata->wake_gpio)) {
		error = PTR_ERR(tsdata->wake_gpio);
		dev_err(&client->dev,
			"Failed to request GPIO wake pin, error %d\n", error);
		return error;
	}

	/*
	 * Check which sleep modes we can support. Power-off requires the
	 * reset-pin to ensure correct power-down/power-up behaviour. Start with
	 * the EDT_PMODE_POWEROFF test since this is the deepest possible sleep
	 * mode.
	 */
	if (tsdata->reset_gpio)
		tsdata->suspend_mode = EDT_PMODE_POWEROFF;
	else if (tsdata->wake_gpio)
		tsdata->suspend_mode = EDT_PMODE_HIBERNATE;
	else
		tsdata->suspend_mode = EDT_PMODE_NOT_SUPPORTED;

	if (tsdata->wake_gpio) {
		usleep_range(5000, 6000);
		gpiod_set_value_cansleep(tsdata->wake_gpio, 1);
		usleep_range(5000, 6000);
	}

	if (tsdata->reset_gpio) {
		usleep_range(5000, 6000);
		gpiod_set_value_cansleep(tsdata->reset_gpio, 0);
		msleep(300);
	}

	input = devm_input_allocate_device(&client->dev);
	if (!input) {
		dev_err(&client->dev, "failed to allocate input device.\n");
		return -ENOMEM;
	}

	mutex_init(&tsdata->mutex);
	tsdata->client = client;
	tsdata->input = input;
	tsdata->factory_mode = false;
	i2c_set_clientdata(client, tsdata);

	error = edt_ft5x06_ts_identify(client, tsdata);
	if (error) {
		dev_err(&client->dev, "touchscreen probe failed\n");
		return error;
	}

	/*
	 * Dummy read access. EP0700MLP1 returns bogus data on the first
	 * register read access and ignores writes.
	 */
	regmap_read(tsdata->regmap, 0x00, &val);

	edt_ft5x06_ts_set_tdata_parameters(tsdata);
	edt_ft5x06_ts_set_regs(tsdata);
	edt_ft5x06_ts_get_defaults(&client->dev, tsdata);
	edt_ft5x06_ts_get_parameters(tsdata);

	/* Ensure FT3658U/FocalTech exits factory mode (0x40) into work mode (0x00). */
	if (tsdata->version == GENERIC_FT) {
		unsigned int mode = 0;
		int retry;

		for (retry = 0; retry < 10; retry++) {
			if (regmap_read(tsdata->regmap, 0x00, &mode) || mode == 0x00)
				break;
			regmap_write(tsdata->regmap, 0x00, 0x00);
			msleep(30);
		}
	}

	if (tsdata->reg_addr.reg_report_rate != NO_REGISTER &&
	    !device_property_read_u32(&client->dev,
				      "report-rate-hz", &report_rate)) {
		if (tsdata->version == EDT_M06)
			tsdata->report_rate = clamp_val(report_rate, 30, 140);
		else
			tsdata->report_rate = clamp_val(report_rate, 1, 255);

		if (report_rate != tsdata->report_rate)
			dev_warn(&client->dev,
				 "report-rate %dHz is unsupported, use %dHz\n",
				 report_rate, tsdata->report_rate);

		if (tsdata->version == EDT_M06)
			tsdata->report_rate /= 10;

		regmap_write(tsdata->regmap, tsdata->reg_addr.reg_report_rate,
			     tsdata->report_rate);
	}

	dev_dbg(&client->dev,
		"Model \"%s\", Rev. \"%s\", %dx%d sensors\n",
		tsdata->name, tsdata->fw_version, tsdata->num_x, tsdata->num_y);

	input->name = tsdata->name;
	input->id.bustype = BUS_I2C;
	input->dev.parent = &client->dev;

	input_set_abs_params(input, ABS_MT_POSITION_X,
			     0, tsdata->num_x * 64 - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y,
			     0, tsdata->num_y * 64 - 1, 0, 0);

	touchscreen_parse_properties(input, true, &tsdata->prop);

	/* The size in the device tree is in pixels */
	if (tsdata->tdata_cmd == 0x01) {
		tsdata->prop.max_x = (tsdata->prop.max_x + 1) * FT3658U_SCALE - 1;
		tsdata->prop.max_y = (tsdata->prop.max_y + 1) * FT3658U_SCALE - 1;
		input_abs_set_max(input, ABS_MT_POSITION_X, tsdata->prop.max_x);
		input_abs_set_max(input, ABS_MT_POSITION_Y, tsdata->prop.max_y);
	}

	error = input_mt_init_slots(input, tsdata->max_support_points,
				    INPUT_MT_DIRECT);
	if (error) {
		dev_err(&client->dev, "Unable to init MT slots.\n");
		return error;
	}

	if (tsdata->tdata_cmd == 0x01) {
		spin_lock_init(&tsdata->gesture_lock);
		init_waitqueue_head(&tsdata->resume_wait);
		input_set_capability(input, EV_KEY, KEY_F4);
		device_init_wakeup(&client->dev, true);
	}

	error = input_register_device(input);
	if (error)
		return error;

	irq_flags = irq_get_trigger_type(client->irq);
	if (irq_flags == IRQF_TRIGGER_NONE)
		irq_flags = IRQF_TRIGGER_FALLING;
	irq_flags |= IRQF_ONESHOT;

	error = devm_request_threaded_irq(&client->dev, client->irq,
					  NULL, edt_ft5x06_ts_isr, irq_flags,
					  client->name, tsdata);
	if (error) {
		dev_err(&client->dev, "Unable to request touchscreen IRQ.\n");
		return error;
	}

	edt_ft5x06_ts_prepare_debugfs(tsdata);

	INIT_WORK(&tsdata->resume_work, ft3658u_resume_work);
	if (tsdata->tdata_cmd == 0x01) {
		mutex_lock(&ft3658u_lock);
		ft3658u_tsdata = tsdata;
		mutex_unlock(&ft3658u_lock);
		ft3658u_create_proc(tsdata);
		tsdata->ofp_nb.notifier_call = ft3658u_ofp_notify;
		sm8250_ofp_register_client(&tsdata->ofp_nb);
	}

	dev_dbg(&client->dev,
		"EDT FT5x06 initialized: IRQ %d, WAKE pin %d, Reset pin %d.\n",
		client->irq,
		tsdata->wake_gpio ? desc_to_gpio(tsdata->wake_gpio) : -1,
		tsdata->reset_gpio ? desc_to_gpio(tsdata->reset_gpio) : -1);

	return 0;
}

static void edt_ft5x06_ts_remove(struct i2c_client *client)
{
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);

	if (tsdata->tdata_cmd == 0x01) {
		sm8250_ofp_unregister_client(&tsdata->ofp_nb);
		remove_proc_subtree("touchpanel", NULL);
		mutex_lock(&ft3658u_lock);
		if (ft3658u_tsdata == tsdata)
			ft3658u_tsdata = NULL;
		cancel_work_sync(&tsdata->resume_work);
		mutex_unlock(&ft3658u_lock);
	}
	edt_ft5x06_ts_teardown_debugfs(tsdata);
}

static int edt_ft5x06_ts_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);
	struct gpio_desc *reset_gpio = tsdata->reset_gpio;
	int ret;

	if (tsdata->tdata_cmd == 0x01) {
		/* The gestures may be about to be enabled */
		flush_work(&tsdata->resume_work);
		mutex_lock(&tsdata->mutex);
		WRITE_ONCE(tsdata->pm_suspended, true);
		if (tsdata->gesture_mode)
			tsdata->irq_wake = !enable_irq_wake(client->irq);
		mutex_unlock(&tsdata->mutex);
		cancel_work_sync(&tsdata->resume_work);
		edt_ft5x06_ft3658u_sleep(tsdata);
		return 0;
	}

	if (device_may_wakeup(dev))
		return 0;

	if (tsdata->suspend_mode == EDT_PMODE_NOT_SUPPORTED)
		return 0;

	/* Enter hibernate mode. */
	ret = regmap_write(tsdata->regmap, PMOD_REGISTER_OPMODE,
			   PMOD_REGISTER_HIBERNATE);
	if (ret)
		dev_warn(dev, "Failed to set hibernate mode\n");

	if (tsdata->suspend_mode == EDT_PMODE_HIBERNATE)
		return 0;

	/*
	 * Power-off according the datasheet. Cut the power may leaf the irq
	 * line in an undefined state depending on the host pull resistor
	 * settings. Disable the irq to avoid adjusting each host till the
	 * device is back in a full functional state.
	 */
	disable_irq(tsdata->client->irq);

	gpiod_set_value_cansleep(reset_gpio, 1);
	usleep_range(1000, 2000);

	ret = regulator_disable(tsdata->vcc);
	if (ret)
		dev_warn(dev, "Failed to disable vcc\n");
	ret = regulator_disable(tsdata->iovcc);
	if (ret)
		dev_warn(dev, "Failed to disable iovcc\n");

	return 0;
}

static int edt_ft5x06_ts_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct edt_ft5x06_ts_data *tsdata = i2c_get_clientdata(client);
	int ret = 0;

	if (tsdata->tdata_cmd == 0x01) {
		mutex_lock(&tsdata->mutex);
		if (tsdata->irq_wake) {
			disable_irq_wake(client->irq);
			tsdata->irq_wake = false;
		}
		WRITE_ONCE(tsdata->pm_suspended, false);
		wake_up(&tsdata->resume_wait);
		if (!tsdata->panel_off)
			schedule_work(&tsdata->resume_work);
		mutex_unlock(&tsdata->mutex);
		return 0;
	}

	if (device_may_wakeup(dev))
		return 0;

	if (tsdata->suspend_mode == EDT_PMODE_NOT_SUPPORTED)
		return 0;

	if (tsdata->suspend_mode == EDT_PMODE_POWEROFF) {
		struct gpio_desc *reset_gpio = tsdata->reset_gpio;

		/*
		 * We can't check if the regulator is a dummy or a real
		 * regulator. So we need to specify the 5ms reset time (T_rst)
		 * here instead of the 100us T_rtp time. We also need to wait
		 * 300ms in case it was a real supply and the power was cutted
		 * of. Toggle the reset pin is also a way to exit the hibernate
		 * mode.
		 */
		gpiod_set_value_cansleep(reset_gpio, 1);
		usleep_range(5000, 6000);

		ret = regulator_enable(tsdata->iovcc);
		if (ret) {
			dev_err(dev, "Failed to enable iovcc\n");
			return ret;
		}

		/* Delay enabling VCC for > 10us (T_ivd) after IOVCC */
		usleep_range(10, 100);

		ret = regulator_enable(tsdata->vcc);
		if (ret) {
			dev_err(dev, "Failed to enable vcc\n");
			regulator_disable(tsdata->iovcc);
			return ret;
		}

		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(reset_gpio, 0);
		msleep(300);

		edt_ft5x06_restore_reg_parameters(tsdata);
		enable_irq(tsdata->client->irq);

		if (tsdata->factory_mode)
			ret = edt_ft5x06_factory_mode(tsdata);
	} else {
		struct gpio_desc *wake_gpio = tsdata->wake_gpio;

		gpiod_set_value_cansleep(wake_gpio, 0);
		usleep_range(5000, 6000);
		gpiod_set_value_cansleep(wake_gpio, 1);
	}

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(edt_ft5x06_ts_pm_ops,
				edt_ft5x06_ts_suspend, edt_ft5x06_ts_resume);

static const struct edt_i2c_chip_data edt_ft5x06_data = {
	.max_support_points = 5,
};

static const struct edt_i2c_chip_data edt_ft5452_data = {
	.max_support_points = 5,
};

static const struct edt_i2c_chip_data edt_ft5506_data = {
	.max_support_points = 10,
};

static const struct edt_i2c_chip_data edt_ft6236_data = {
	.max_support_points = 2,
};

static const struct edt_i2c_chip_data edt_ft8201_data = {
	.max_support_points = 10,
};

static const struct edt_i2c_chip_data edt_ft8716_data = {
	.max_support_points = 10,
};

static const struct edt_i2c_chip_data edt_ft8719_data = {
	.max_support_points = 10,
};

static const struct i2c_device_id edt_ft5x06_ts_id[] = {
	{ .name = "edt-ft5x06", .driver_data = (long)&edt_ft5x06_data },
	{ .name = "edt-ft5506", .driver_data = (long)&edt_ft5506_data },
	{ .name = "ev-ft5726", .driver_data = (long)&edt_ft5506_data },
	{ .name = "ft5452", .driver_data = (long)&edt_ft5452_data },
	/* Note no edt- prefix for compatibility with the ft6236.c driver */
	{ .name = "ft6236", .driver_data = (long)&edt_ft6236_data },
	{ .name = "ft8201", .driver_data = (long)&edt_ft8201_data },
	{ .name = "ft8716", .driver_data = (long)&edt_ft8716_data },
	{ .name = "ft8719", .driver_data = (long)&edt_ft8719_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, edt_ft5x06_ts_id);

static const struct of_device_id edt_ft5x06_of_match[] = {
	{ .compatible = "edt,edt-ft5206", .data = &edt_ft5x06_data },
	{ .compatible = "edt,edt-ft5306", .data = &edt_ft5x06_data },
	{ .compatible = "edt,edt-ft5406", .data = &edt_ft5x06_data },
	{ .compatible = "edt,edt-ft5506", .data = &edt_ft5506_data },
	{ .compatible = "evervision,ev-ft5726", .data = &edt_ft5506_data },
	{ .compatible = "focaltech,ft5426", .data = &edt_ft5506_data },
	{ .compatible = "focaltech,ft5452", .data = &edt_ft5452_data },
	/* Note focaltech vendor prefix for compatibility with ft6236.c */
	{ .compatible = "focaltech,ft6236", .data = &edt_ft6236_data },
	{ .compatible = "focaltech,ft8201", .data = &edt_ft8201_data },
	{ .compatible = "focaltech,ft8716", .data = &edt_ft8716_data },
	{ .compatible = "focaltech,ft8719", .data = &edt_ft8719_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, edt_ft5x06_of_match);

static struct i2c_driver edt_ft5x06_ts_driver = {
	.driver = {
		.name = "edt_ft5x06",
		.dev_groups = edt_ft5x06_groups,
		.of_match_table = edt_ft5x06_of_match,
		.pm = pm_sleep_ptr(&edt_ft5x06_ts_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = edt_ft5x06_ts_id,
	.probe    = edt_ft5x06_ts_probe,
	.remove   = edt_ft5x06_ts_remove,
};

module_i2c_driver(edt_ft5x06_ts_driver);

MODULE_AUTHOR("Simon Budig <simon.budig@kernelconcepts.de>");
MODULE_DESCRIPTION("EDT FT5x06 I2C Touchscreen Driver");
MODULE_LICENSE("GPL v2");
