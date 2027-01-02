// SPDX-License-Identifier: GPL-2.0-only
/*
 * BQ28Z610/BQ27541/ZY0603 external gauge bridge for SM8250 5.15
 * SMB5 consumer and SuperVOOC/VOOC fast-charge coordination.
 *
 * Implements zero-blocking allow_reading cache gating (matching stock OPLUS
 * oplus_bq27541 behavior), serialized pack + 2S per-cell DAStatus1 refresh,
 * and IIO + minimal "bms" power_supply publication.
 */
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "oplus_bms_api.h"

#define BQ_REG_CNTL			0x00
#define BQ_REG_TEMP			0x06
#define BQ_REG_VOLT			0x08
#define BQ_REG_FLAGS			0x0a
#define BQ_REG_RM			0x10
#define BQ_REG_FCC			0x12
#define BQ_REG_AI			0x14
#define BQ_REG_TTE			0x16
#define BQ_REG_TTF			0x18
#define BQ_REG_CC			0x2a
#define BQ_REG_SOH			0x2e
#define BQ_REG_SOC			0x2c

#define BQ28Z610_MAC_CELL_EN_ADDR	0x3e
#define BQ28Z610_MAC_CELL_CMD_DA1	0x0071
#define BQ28Z610_MAC_CELL_DATA_ADDR	0x40

/* BQ28Z610 alternate-manufacturer data (read-only Phase 1). */
#define BQ28Z610_BATTINFO_CMD		0x0070
#define BQ28Z610_BATTINFO_LEN		34
#define BQ28Z610_BATTINFO_CHK_NONE	0x00
#define BQ28Z610_BATTINFO_CHK_BASE	0xff
#define BQ28Z610_BATTINFO_FUD_L		15
#define BQ28Z610_BATTINFO_FUD_H		16
#define BQ28Z610_BATTINFO_FUD_CHK	17
#define BQ28Z610_BATTINFO_UI_SOH	18
#define BQ28Z610_BATTINFO_UI_SOH_CHK	19
#define BQ28Z610_BATTINFO_UI_CC_L	20
#define BQ28Z610_BATTINFO_UI_CC_H	21
#define BQ28Z610_BATTINFO_UI_CC_CHK	22
#define BQ28Z610_BATTINFO_USED_FLAG	23
#define BQ28Z610_BATTINFO_USED_FLAG_CHK	24
#define BQ28Z610_BATTINFO_MANU_CMD	0x004d
#define BQ28Z610_BATTINFO_MANU_LEN	4
#define BQ28Z610_MAC_QMAX_CMD		0x0075
#define BQ28Z610_MAC_QMAX_ADDR_A	0x40
#define BQ28Z610_MAC_QMAX_ADDR_B	0x48
#define BQ28Z610_MAC_QMAX_SIZE_A	4
#define BQ28Z610_MAC_QMAX_SIZE_B	2
#define BQ28Z610_QMAX_MIN		10
#define BQ28Z610_QMAX_MAX		12000

#define BQ_CTRL_DEVICE_TYPE		0x0001
#define BQ_DEVICE_TYPE_BQ28Z610		0xffa5
#define BQ_DEVICE_TYPE_BQ27541		0x0541
#define BQ_DEVICE_TYPE_ZY0603		0xa5ff
#define TENTH_K_TO_TENTH_C		(-2731)

#define OPLUS_BMS_CACHE_TTL_MS		500

enum oplus_bms_channel {
	OPLUS_BMS_DEBUG_BATTERY,
	OPLUS_BMS_CAPACITY,
	OPLUS_BMS_REAL_CAPACITY,
	OPLUS_BMS_CC_SOC,
	OPLUS_BMS_CURRENT_NOW,
	OPLUS_BMS_VOLTAGE_NOW,
	OPLUS_BMS_VOLTAGE_MAX,
	OPLUS_BMS_CHARGE_FULL,
	OPLUS_BMS_RESISTANCE_ID,
	OPLUS_BMS_TEMP,
	OPLUS_BMS_CHARGE_COUNTER,
	OPLUS_BMS_CYCLE_COUNT,
	OPLUS_BMS_CHARGE_FULL_DESIGN,
	OPLUS_BMS_TIME_TO_FULL_NOW,
	OPLUS_BMS_MAX_CHANNELS,
};

struct oplus_bms_dev {
	struct i2c_client *client;
	struct device *dev;
	struct mutex lock;
	struct iio_dev *indio;
	struct power_supply *bms_psy;
	bool identity_valid;
	bool has_cache;
	unsigned long last_refresh_jiffies;
	u16 device_type;
	int soc;
	int real_soc;
	int current_ua;
	int voltage_uv;
	int temp_decic;
	int rm_uah;
	unsigned long next_soh;
	int cells;
	int fcc_uah;
	int cycles;
	int ttf_s;
	int tte_s;
	u16 flags;
	struct oplus_bms_snapshot snap;
};

static struct oplus_bms_dev *g_oplus_bms;
static atomic_t g_bms_sv_active = ATOMIC_INIT(0);
static atomic_t g_bms_allow_reading = ATOMIC_INIT(1);

#define OPLUS_BMS_CHAN(_idx, _name, _type) \
	[OPLUS_BMS_##_idx] = { \
		.type = (_type), \
		.channel = OPLUS_BMS_##_idx, \
		.indexed = 1, \
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED), \
		.datasheet_name = (_name), \
	}

static const struct iio_chan_spec oplus_bms_channels[] = {
	OPLUS_BMS_CHAN(DEBUG_BATTERY, "debug_battery", IIO_INDEX),
	OPLUS_BMS_CHAN(CAPACITY, "capacity", IIO_ENERGY),
	OPLUS_BMS_CHAN(REAL_CAPACITY, "real_capacity", IIO_ENERGY),
	OPLUS_BMS_CHAN(CC_SOC, "cc_soc", IIO_ENERGY),
	OPLUS_BMS_CHAN(CURRENT_NOW, "current_now", IIO_CURRENT),
	OPLUS_BMS_CHAN(VOLTAGE_NOW, "voltage_now", IIO_VOLTAGE),
	OPLUS_BMS_CHAN(VOLTAGE_MAX, "voltage_max", IIO_VOLTAGE),
	OPLUS_BMS_CHAN(CHARGE_FULL, "charge_full", IIO_ENERGY),
	OPLUS_BMS_CHAN(RESISTANCE_ID, "resistance_id", IIO_RESISTANCE),
	OPLUS_BMS_CHAN(TEMP, "temp", IIO_TEMP),
	OPLUS_BMS_CHAN(CHARGE_COUNTER, "charge_counter", IIO_ENERGY),
	OPLUS_BMS_CHAN(CYCLE_COUNT, "cycle_count", IIO_COUNT),
	OPLUS_BMS_CHAN(CHARGE_FULL_DESIGN, "charge_full_design", IIO_ENERGY),
	OPLUS_BMS_CHAN(TIME_TO_FULL_NOW, "time_to_full_now", IIO_TIMESTAMP),
};

static int bq_read_word(struct oplus_bms_dev *chip, u8 reg, int *val)
{
	struct i2c_client *client = chip->client;
	u8 tx[1] = { reg };
	u8 rx[2];
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = tx },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 2, .buf = rx },
	};
	int rc;

	rc = i2c_transfer(client->adapter, msgs, 2);
	if (rc == 2) {
		*val = rx[0] | (rx[1] << 8);
		return 0;
	}
	return rc < 0 ? rc : -EIO;
}

static int bq_read_block(struct oplus_bms_dev *chip, u8 reg, u8 *buf, size_t len)
{
	struct i2c_client *client = chip->client;
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int rc;

	rc = i2c_transfer(client->adapter, msgs, 2);
	return (rc == 2) ? 0 : (rc < 0 ? rc : -EIO);
}

/* XBL SMEM item 418 starts with key 0 and key 1 records. */
struct bq_auth_record {
	__le32 result;
	u8 challenge[20];
	u8 expected[20];
};

static int bq_check_response(struct oplus_bms_dev *chip, const struct bq_auth_record *rec)
{
	u8 reply[sizeof(rec->expected)];
	u8 checksum = 0xff;
	int i, rc;

	if (!memchr_inv(rec->challenge, 0, sizeof(rec->challenge)) ||
	    !memchr_inv(rec->expected, 0, sizeof(rec->expected)) ||
	    !memchr_inv(rec->expected, 0xff, sizeof(rec->expected)))
		return -ENODATA;

	for (i = 0; i < sizeof(rec->challenge); i++)
		checksum -= rec->challenge[i];

	rc = i2c_smbus_write_byte_data(chip->client, 0x3f, 0);
	if (rc)
		return rc;
	rc = i2c_smbus_write_i2c_block_data(chip->client, 0x40,
					   sizeof(rec->challenge), rec->challenge);
	if (rc)
		return rc;
	msleep(5);
	rc = i2c_smbus_write_byte_data(chip->client, 0x54, checksum);
	if (rc)
		return rc;
	msleep(10);
	rc = bq_read_block(chip, 0x40, reply, sizeof(reply));
	if (rc)
		return rc;
	if (!memcmp(reply, rec->challenge, sizeof(reply)) ||
	    !memchr_inv(reply, 0, sizeof(reply)) || !memchr_inv(reply, 0xff, sizeof(reply)))
		return -EIO;

	/* The gauge returns the digest in reverse byte order. */
	for (i = 0; i < sizeof(reply); i++)
		if (reply[i] != rec->expected[sizeof(reply) - 1 - i])
			return 0;
	return 1;
}

/* Run before publishing the gauge, while the RK826 cannot own its bus. */
static int bq_authenticate(struct oplus_bms_dev *chip)
{
	const struct bq_auth_record *records;
	size_t size;
	int i, rc, result = -ENODATA;

	if (!IS_REACHABLE(CONFIG_QCOM_SMEM) || chip->cells != 2 ||
	    chip->device_type == BQ_DEVICE_TYPE_BQ27541)
		return -EOPNOTSUPP;

	records = qcom_smem_get(QCOM_SMEM_HOST_ANY, 418, &size);
	if (IS_ERR(records))
		return PTR_ERR(records);

	for (i = 1; i >= 0; i--) {
		if (size < (i + 1) * sizeof(*records))
			continue;
		rc = bq_check_response(chip, &records[i]);
		if (rc == 1)
			return 1;
		if (rc != -ENODATA)
			result = rc;
	}
	return result;
}

static int bq_read_device_type(struct oplus_bms_dev *chip, int *val)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ_REG_CNTL,
		BQ_CTRL_DEVICE_TYPE & 0xff,
		BQ_CTRL_DEVICE_TYPE >> 8,
	};
	struct i2c_msg msg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	int rc;

	rc = i2c_transfer(client->adapter, &msg, 1);
	if (rc != 1)
		return rc < 0 ? rc : -EIO;
	usleep_range(1000, 2000);
	return bq_read_word(chip, BQ_REG_CNTL, val);
}

static bool bq_read_2cell_mv_locked(struct oplus_bms_dev *chip, int vpack_mv,
				    int *c1_out, int *c2_out)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ28Z610_MAC_CELL_EN_ADDR,
		BQ28Z610_MAC_CELL_CMD_DA1 & 0xff,
		BQ28Z610_MAC_CELL_CMD_DA1 >> 8,
	};
	struct i2c_msg wmsg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	u8 rx6[6] = { 0 };
	u8 rx4[4] = { 0 };
	int c1 = 0, c2 = 0, rc;

	if (chip->device_type != BQ_DEVICE_TYPE_BQ28Z610 &&
	    chip->device_type != BQ_DEVICE_TYPE_ZY0603)
		return false;

	rc = i2c_transfer(client->adapter, &wmsg, 1);
	if (rc != 1)
		return false;

	usleep_range(1000, 1500);

	if (chip->device_type == BQ_DEVICE_TYPE_ZY0603) {
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, rx6, sizeof(rx6));
		if (rc || rx6[0] != 0x71 || rx6[1] != 0x00)
			return false;
		c1 = rx6[2] | (rx6[3] << 8);
		c2 = rx6[4] | (rx6[5] << 8);
	} else {
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, rx6, sizeof(rx6));
		if (!rc && rx6[0] == 0x71 && rx6[1] == 0x00) {
			c1 = rx6[2] | (rx6[3] << 8);
			c2 = rx6[4] | (rx6[5] << 8);
		} else {
			rc = bq_read_block(chip, BQ28Z610_MAC_CELL_DATA_ADDR, rx4, sizeof(rx4));
			if (rc)
				return false;
			c1 = rx4[0] | (rx4[1] << 8);
			c2 = rx4[2] | (rx4[3] << 8);
		}
	}

	if (c1 < 2500 || c1 > 4750 || c2 < 2500 || c2 > 4750)
		return false;
	if (vpack_mv > 0 && abs((c1 + c2) - vpack_mv) > 300)
		return false;

	*c1_out = c1;
	*c2_out = c2;
	return true;
}

static int bq_tx_subcmd_locked(struct oplus_bms_dev *chip, u16 subcmd)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ28Z610_MAC_CELL_EN_ADDR,
		subcmd & 0xff,
		subcmd >> 8,
	};
	struct i2c_msg msg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	int rc;

	rc = i2c_transfer(client->adapter, &msg, 1);
	return rc == 1 ? 0 : (rc < 0 ? rc : -EIO);
}

/*
 * Block reads longer than I2C_SMBUS_BLOCK_MAX (32) use separate write/read
 * transfers, matching the stock OPLUS gauge access path.
 */
static int bq_read_block_long(struct oplus_bms_dev *chip, u8 reg, u8 *buf, size_t len)
{
	int rc;

	if (len <= 32)
		return bq_read_block(chip, reg, buf, len);
	rc = i2c_master_send(chip->client, &reg, 1);
	if (rc != 1)
		return rc < 0 ? rc : -EIO;
	rc = i2c_master_recv(chip->client, buf, len);
	return rc == (int)len ? 0 : (rc < 0 ? rc : -EIO);
}

static bool bq_battinfo_field_ok(const u8 *buf, int start, int len, int chk_idx)
{
	int i, sum = 0;

	if (buf[chk_idx] == BQ28Z610_BATTINFO_CHK_NONE)
		return true;
	for (i = 0; i < len; i++)
		sum += buf[start + i];
	return ((BQ28Z610_BATTINFO_CHK_BASE - sum) & 0xff) == buf[chk_idx];
}

/*
 * Read BQ28Z610 VDM battinfo (UI SOH/CC, used flag, first usage date) and
 * manufacture date.  Read-only; mirrors the stock OPLUS gauge layout.
 */
static void bq_read_battinfo_locked(struct oplus_bms_dev *chip)
{
	u8 buf[BQ28Z610_BATTINFO_LEN];
	u8 manu[BQ28Z610_BATTINFO_MANU_LEN];
	int retry, rc, last_rc = 0;

	if (chip->device_type != BQ_DEVICE_TYPE_BQ28Z610)
		return;

	memset(buf, 0, sizeof(buf));
	for (retry = 0; retry < 3; retry++) {
		memset(buf, 0, sizeof(buf));
		rc = bq_tx_subcmd_locked(chip, BQ28Z610_BATTINFO_CMD);
		if (rc) {
			last_rc = rc;
			continue;
		}
		usleep_range(1000, 1500);
		rc = bq_read_block_long(chip, BQ28Z610_MAC_CELL_EN_ADDR, buf, sizeof(buf));
		if (rc) {
			last_rc = rc;
			continue;
		}
		if (buf[0] != (BQ28Z610_BATTINFO_CMD & 0xff) ||
		    buf[1] != (BQ28Z610_BATTINFO_CMD >> 8)) {
			last_rc = -EPROTO;
			continue;
		}
		if (!bq_battinfo_field_ok(buf, BQ28Z610_BATTINFO_FUD_L, 2,
					  BQ28Z610_BATTINFO_FUD_CHK) ||
		    !bq_battinfo_field_ok(buf, BQ28Z610_BATTINFO_UI_SOH, 1,
					  BQ28Z610_BATTINFO_UI_SOH_CHK) ||
		    !bq_battinfo_field_ok(buf, BQ28Z610_BATTINFO_UI_CC_L, 2,
					  BQ28Z610_BATTINFO_UI_CC_CHK) ||
		    !bq_battinfo_field_ok(buf, BQ28Z610_BATTINFO_USED_FLAG, 1,
					  BQ28Z610_BATTINFO_USED_FLAG_CHK)) {
			last_rc = -EBADMSG;
			continue;
		}

		chip->snap.first_usage_date = buf[BQ28Z610_BATTINFO_FUD_L] |
					      (buf[BQ28Z610_BATTINFO_FUD_H] << 8);
		chip->snap.ui_soh = buf[BQ28Z610_BATTINFO_UI_SOH];
		chip->snap.ui_cc = buf[BQ28Z610_BATTINFO_UI_CC_L] |
				   (buf[BQ28Z610_BATTINFO_UI_CC_H] << 8);
		chip->snap.used_flag = buf[BQ28Z610_BATTINFO_USED_FLAG];
		chip->snap.battinfo_valid = 1;
		break;
	}

	chip->snap.battinfo_err = chip->snap.battinfo_valid ? 0 : last_rc;
	chip->snap.battinfo_hdr[0] = buf[0];
	chip->snap.battinfo_hdr[1] = buf[1];
	chip->snap.battinfo_chk[0] = buf[BQ28Z610_BATTINFO_FUD_CHK];
	chip->snap.battinfo_chk[1] = buf[BQ28Z610_BATTINFO_UI_SOH_CHK];
	chip->snap.battinfo_chk[2] = buf[BQ28Z610_BATTINFO_UI_CC_CHK];
	chip->snap.battinfo_chk[3] = buf[BQ28Z610_BATTINFO_USED_FLAG_CHK];
	memcpy(chip->snap.battinfo_raw, buf, sizeof(chip->snap.battinfo_raw));
	if (!chip->snap.battinfo_valid)
		dev_info_once(chip->dev,
			      "battinfo read failed rc=%d hdr=%02x,%02x chk=%02x,%02x,%02x,%02x\n",
			      last_rc, buf[0], buf[1], buf[BQ28Z610_BATTINFO_FUD_CHK],
			      buf[BQ28Z610_BATTINFO_UI_SOH_CHK],
			      buf[BQ28Z610_BATTINFO_UI_CC_CHK],
			      buf[BQ28Z610_BATTINFO_USED_FLAG_CHK]);

	for (retry = 0; retry < 3; retry++) {
		memset(manu, 0, sizeof(manu));
		rc = bq_tx_subcmd_locked(chip, BQ28Z610_BATTINFO_MANU_CMD);
		if (rc)
			continue;
		usleep_range(1000, 1500);
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, manu, sizeof(manu));
		if (rc || manu[0] != (BQ28Z610_BATTINFO_MANU_CMD & 0xff) ||
		    manu[1] != (BQ28Z610_BATTINFO_MANU_CMD >> 8))
			continue;

		chip->snap.manu_date = manu[2] | (manu[3] << 8);
		break;
	}
}

static void bq_read_qmax_locked(struct oplus_bms_dev *chip)
{
	u8 a[BQ28Z610_MAC_QMAX_SIZE_A];
	u8 b[BQ28Z610_MAC_QMAX_SIZE_B];
	int retry, rc, q1, q2;

	if (chip->device_type != BQ_DEVICE_TYPE_BQ28Z610)
		return;

	for (retry = 0; retry < 3; retry++) {
		memset(a, 0, sizeof(a));
		memset(b, 0, sizeof(b));
		rc = bq_tx_subcmd_locked(chip, BQ28Z610_MAC_QMAX_CMD);
		if (rc)
			continue;
		usleep_range(1000, 1500);
		rc = bq_read_block(chip, BQ28Z610_MAC_QMAX_ADDR_A, a, sizeof(a));
		if (rc)
			continue;
		rc = bq_tx_subcmd_locked(chip, BQ28Z610_MAC_QMAX_CMD);
		if (rc)
			continue;
		usleep_range(1000, 1500);
		rc = bq_read_block(chip, BQ28Z610_MAC_QMAX_ADDR_B, b, sizeof(b));
		if (rc)
			continue;

		q1 = a[0] | (a[1] << 8);
		q2 = a[2] | (a[3] << 8);
		if (q1 < BQ28Z610_QMAX_MIN || q1 > BQ28Z610_QMAX_MAX ||
		    q2 < BQ28Z610_QMAX_MIN || q2 > BQ28Z610_QMAX_MAX)
			continue;

		chip->snap.qmax1 = q1;
		chip->snap.qmax2 = q2;
		break;
	}
}

/* ZY0603 has an unreliable SOH register. Read both Qmax values
 * only in a normal gauge window, never extend a VOOC reply transaction.
 */
static int bq_read_soh_locked(struct oplus_bms_dev *chip)
{
	u8 cmd[] = { BQ28Z610_MAC_CELL_EN_ADDR, 0x75, 0x00 };
	u8 data[6];
	int q1, q2, val;

	if (chip->device_type != BQ_DEVICE_TYPE_ZY0603) {
		if (bq_read_word(chip, BQ_REG_SOH, &val) || !val || val > 120)
			return -ENODATA;
		return min(val, 100);
	}

	if (i2c_master_send(chip->client, cmd, sizeof(cmd)) != sizeof(cmd))
		return -EIO;
	usleep_range(1000, 1500);
	if (bq_read_block(chip, cmd[0], data, sizeof(data)) ||
	    data[0] != cmd[1] || data[1] != cmd[2])
		return -EIO;
	q1 = data[2] | data[3] << 8;
	q2 = data[4] | data[5] << 8;
	if (q1 < 500 || q1 > 8000 || q2 < 500 || q2 > 8000)
		return -ENODATA;

	return min((q1 + q2) * 100 / chip->snap.design_mah, 100);
}

static bool bq_valid_soc(int soc)
{
	return soc >= 0 && soc <= 100;
}

static bool bq_valid_temp(int temp)
{
	return temp > -500 && temp < 1000;
}

static bool bq_valid_voltage(int uv)
{
	return uv >= 2500000 && uv <= 9500000;
}

static int oplus_bms_refresh_locked(struct oplus_bms_dev *chip, bool sample_soh)
{
	int val, rc, errors = 0;
	int vpack_mv = 0, c1 = 0, c2 = 0;
	bool cells_ok;

	rc = bq_read_word(chip, BQ_REG_SOC, &val);
	if (!rc && bq_valid_soc(val)) {
		chip->soc = val;
		chip->real_soc = val;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_VOLT, &val);
	if (!rc && bq_valid_voltage(val * 1000)) {
		chip->voltage_uv = val * 1000;
		vpack_mv = val;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_AI, &val);
	if (!rc) {
		s16 ma = (s16)val;
		/* Donor OPLUS convention: expose discharge-positive microamps. */
		chip->current_ua = -(int)ma * 1000;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_TEMP, &val);
	if (!rc && bq_valid_temp(val + TENTH_K_TO_TENTH_C))
		chip->temp_decic = val + TENTH_K_TO_TENTH_C;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_RM, &val);
	if (!rc)
		chip->rm_uah = val * chip->cells * 1000;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_FCC, &val);
	if (!rc)
		chip->fcc_uah = val * chip->cells * 1000;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_CC, &val);
	if (!rc)
		chip->cycles = val;

	rc = bq_read_word(chip, BQ_REG_TTF, &val);
	if (!rc)
		chip->ttf_s = val * 60;

	rc = bq_read_word(chip, BQ_REG_TTE, &val);
	if (!rc)
		chip->tte_s = val * 60;

	rc = bq_read_word(chip, BQ_REG_FLAGS, &val);
	if (!rc)
		chip->flags = val;

	if (vpack_mv <= 0 && bq_valid_voltage(chip->voltage_uv))
		vpack_mv = chip->voltage_uv / 1000;

	cells_ok = bq_read_2cell_mv_locked(chip, vpack_mv, &c1, &c2);

	if (!errors) {
		if (sample_soh && !atomic_read(&g_bms_sv_active) &&
		    (!chip->next_soh || time_after_eq(jiffies, chip->next_soh))) {
			val = bq_read_soh_locked(chip);
			if (val >= 0)
				chip->snap.soh = val;
			chip->next_soh = jiffies + (val < 0 ? 10 : 600) * HZ;
			bq_read_battinfo_locked(chip);
			bq_read_qmax_locked(chip);
		}
		chip->snap.valid = true;
		chip->snap.cells_valid = cells_ok;
		chip->snap.timestamp_ns = ktime_get_boottime_ns();
		chip->snap.soc = chip->soc;
		chip->snap.vpack_mv = chip->voltage_uv / 1000;
		if (cells_ok) {
			chip->snap.cell1_mv = c1;
			chip->snap.cell2_mv = c2;
			chip->snap.vcell_max_mv = max(c1, c2);
			chip->snap.vcell_min_mv = min(c1, c2);
			chip->snap.cell_diff_mv = abs(c1 - c2);
		} else {
			int half = chip->snap.vpack_mv / 2;

			chip->snap.cell1_mv = half;
			chip->snap.cell2_mv = half;
			chip->snap.vcell_max_mv = half;
			chip->snap.vcell_min_mv = half;
			chip->snap.cell_diff_mv = 0;
		}
		chip->snap.ibatt_ma = -(chip->current_ua / 1000);
		chip->snap.temp_deci = chip->temp_decic;
		chip->snap.fcc_uah = chip->fcc_uah;
		chip->snap.rm_uah = chip->rm_uah;
		chip->snap.cycle_count = chip->cycles;
		chip->snap.flags = chip->flags;
		chip->snap.device_type = chip->device_type;

		chip->has_cache = true;
		chip->last_refresh_jiffies = jiffies;
	}

	return errors ? -EIO : 0;
}

static int oplus_bms_maybe_refresh_locked(struct oplus_bms_dev *chip)
{
	bool allow = atomic_read(&g_bms_allow_reading) != 0;
	bool stale = !chip->has_cache ||
		     time_after(jiffies, chip->last_refresh_jiffies +
				msecs_to_jiffies(OPLUS_BMS_CACHE_TTL_MS));
	int rc;

	if (allow && stale) {
		rc = oplus_bms_refresh_locked(chip, true);
		if (rc && !chip->has_cache)
			return rc;
		return 0;
	}

	return chip->has_cache ? 0 : -EAGAIN;
}

static int oplus_bms_read_channel(struct oplus_bms_dev *chip, int chan, int *val)
{
	int rc = 0;

	mutex_lock(&chip->lock);
	if (chan != OPLUS_BMS_DEBUG_BATTERY) {
		rc = oplus_bms_maybe_refresh_locked(chip);
		if (rc) {
			mutex_unlock(&chip->lock);
			return rc;
		}
	}

	switch (chan) {
	case OPLUS_BMS_DEBUG_BATTERY:
		*val = 0;
		break;
	case OPLUS_BMS_CAPACITY:
		if (!bq_valid_soc(chip->soc)) { rc = -ENODATA; break; }
		*val = chip->soc;
		break;
	case OPLUS_BMS_REAL_CAPACITY:
		if (!bq_valid_soc(chip->real_soc)) { rc = -ENODATA; break; }
		*val = chip->real_soc;
		break;
	case OPLUS_BMS_CC_SOC:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_CURRENT_NOW:
		*val = chip->current_ua;
		break;
	case OPLUS_BMS_VOLTAGE_NOW:
		if (!bq_valid_voltage(chip->voltage_uv)) { rc = -ENODATA; break; }
		/* Stock 4.19 bq27541_get_battery_mvolts() exposes single-cell max voltage */
		*val = chip->snap.vcell_max_mv > 0 ?
		       chip->snap.vcell_max_mv * 1000 :
		       (chip->voltage_uv / 2);
		break;
	case OPLUS_BMS_VOLTAGE_MAX:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_CHARGE_FULL:
		if (chip->fcc_uah <= 0) { rc = -ENODATA; break; }
		*val = chip->fcc_uah;
		break;
	case OPLUS_BMS_RESISTANCE_ID:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_TEMP:
		if (!bq_valid_temp(chip->temp_decic)) { rc = -ENODATA; break; }
		*val = chip->temp_decic;
		break;
	case OPLUS_BMS_CHARGE_COUNTER:
		if (chip->rm_uah < 0) { rc = -ENODATA; break; }
		*val = chip->rm_uah;
		break;
	case OPLUS_BMS_CYCLE_COUNT:
		if (chip->cycles < 0) { rc = -ENODATA; break; }
		*val = chip->cycles;
		break;
	case OPLUS_BMS_CHARGE_FULL_DESIGN:
		*val = chip->snap.design_mah * 1000;
		break;
	case OPLUS_BMS_TIME_TO_FULL_NOW:
		if (chip->ttf_s < 0) { rc = -ENODATA; break; }
		*val = chip->ttf_s;
		break;
	default:
		rc = -EINVAL;
		break;
	}
	mutex_unlock(&chip->lock);
	return rc;
}

static int oplus_bms_iio_read_raw(struct iio_dev *indio_dev,
				  struct iio_chan_spec const *chan,
				  int *val1, int *val2, long mask)
{
	struct oplus_bms_dev *chip = iio_device_get_drvdata(indio_dev);
	int rc;

	if (!chip || mask != IIO_CHAN_INFO_PROCESSED)
		return -EINVAL;
	rc = oplus_bms_read_channel(chip, chan->channel, val1);
	return rc < 0 ? rc : IIO_VAL_INT;
}

static const struct iio_info oplus_bms_iio_info = {
	.read_raw = oplus_bms_iio_read_raw,
};

static int oplus_bms_psy_get_property(struct power_supply *psy,
				      enum power_supply_property psp,
				      union power_supply_propval *pval)
{
	struct oplus_bms_dev *chip = power_supply_get_drvdata(psy);
	int chan, rc;

	switch (psp) {
	case POWER_SUPPLY_PROP_TYPE:
		pval->intval = POWER_SUPPLY_TYPE_MAINS;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		chan = OPLUS_BMS_CAPACITY;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		chan = OPLUS_BMS_VOLTAGE_NOW;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		chan = OPLUS_BMS_CURRENT_NOW;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		chan = OPLUS_BMS_TEMP;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		chan = OPLUS_BMS_CHARGE_COUNTER;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		chan = OPLUS_BMS_CHARGE_FULL;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		chan = OPLUS_BMS_CYCLE_COUNT;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		chan = OPLUS_BMS_TIME_TO_FULL_NOW;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		mutex_lock(&chip->lock);
		rc = oplus_bms_maybe_refresh_locked(chip);
		pval->intval = chip->has_cache ? 1 : 0;
		mutex_unlock(&chip->lock);
		return rc ? rc : 0;
	default:
		return -EINVAL;
	}

	rc = oplus_bms_read_channel(chip, chan, &pval->intval);
	return rc < 0 ? -ENODATA : 0;
}

static enum power_supply_property oplus_bms_psy_props[] = {
	POWER_SUPPLY_PROP_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_PRESENT,
};

static const struct power_supply_desc oplus_bms_psy_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = oplus_bms_psy_props,
	.num_properties = ARRAY_SIZE(oplus_bms_psy_props),
	.get_property = oplus_bms_psy_get_property,
};

void oplus_bms_set_allow_reading(bool allow)
{
	struct oplus_bms_dev *chip;

	atomic_set(&g_bms_allow_reading, allow ? 1 : 0);
	smp_mb();

	if (!allow) {
		chip = READ_ONCE(g_oplus_bms);
		if (chip) {
			/* Wait for any in-flight gauge I2C transaction to finish */
			mutex_lock(&chip->lock);
			mutex_unlock(&chip->lock);
		}
	}
}
EXPORT_SYMBOL_GPL(oplus_bms_set_allow_reading);

bool oplus_bms_get_allow_reading(void)
{
	return atomic_read(&g_bms_allow_reading) != 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_allow_reading);

int oplus_bms_sync_refresh(struct oplus_bms_snapshot *out)
{
	struct oplus_bms_dev *chip = READ_ONCE(g_oplus_bms);
	int rc;

	if (!chip)
		return -ENODEV;

	mutex_lock(&chip->lock);
	rc = oplus_bms_refresh_locked(chip, false);
	if (!rc && out)
		*out = chip->snap;
	mutex_unlock(&chip->lock);
	return rc;
}
EXPORT_SYMBOL_GPL(oplus_bms_sync_refresh);

int oplus_bms_poll_snapshot(struct oplus_bms_snapshot *out)
{
	struct oplus_bms_dev *chip = READ_ONCE(g_oplus_bms);
	int rc;

	if (!chip)
		return -ENODEV;
	mutex_lock(&chip->lock);
	rc = oplus_bms_maybe_refresh_locked(chip);
	if (!rc)
		*out = chip->snap;
	mutex_unlock(&chip->lock);
	return rc;
}

int oplus_bms_get_cached_snapshot(struct oplus_bms_snapshot *out)
{
	struct oplus_bms_dev *chip = READ_ONCE(g_oplus_bms);

	if (!chip || !out)
		return -ENODEV;

	mutex_lock(&chip->lock);
	if (!chip->has_cache) {
		mutex_unlock(&chip->lock);
		return -ENODATA;
	}
	*out = chip->snap;
	mutex_unlock(&chip->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_cached_snapshot);

static atomic_t g_bms_chg_vbus_mv = ATOMIC_INIT(0);

void oplus_bms_set_fastchg_state(bool sv_active, int chg_vbus_mv)
{
	atomic_set(&g_bms_sv_active, sv_active ? 1 : 0);
	atomic_set(&g_bms_chg_vbus_mv, chg_vbus_mv);
}
EXPORT_SYMBOL_GPL(oplus_bms_set_fastchg_state);

void oplus_bms_get_fastchg_state(bool *sv_active, int *chg_vbus_mv)
{
	if (sv_active)
		*sv_active = atomic_read(&g_bms_sv_active) != 0;
	if (chg_vbus_mv)
		*chg_vbus_mv = atomic_read(&g_bms_chg_vbus_mv);
}
EXPORT_SYMBOL_GPL(oplus_bms_get_fastchg_state);

static int oplus_bms_probe(struct i2c_client *client)
{
	struct oplus_bms_dev *chip;
	struct power_supply_config cfg = {};
	u32 design_uah;
	int rc, val;

	dev_info(&client->dev, "oplus_bq28z610_bms probe start\n");

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev, "adapter lacks I2C functionality\n");
		return -EOPNOTSUPP;
	}

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->dev = &client->dev;
	chip->soc = chip->real_soc = chip->cycles = -1;
	chip->ttf_s = chip->tte_s = -1;
	mutex_init(&chip->lock);
	i2c_set_clientdata(client, chip);

	rc = bq_read_device_type(chip, &val);
	if (rc) {
		dev_err(&client->dev, "gauge identity read failed rc=%d\n", rc);
		return rc;
	}
	chip->device_type = val;
	if (val != BQ_DEVICE_TYPE_BQ28Z610 && val != BQ_DEVICE_TYPE_BQ27541 &&
	    val != BQ_DEVICE_TYPE_ZY0603) {
		dev_err(&client->dev, "unsupported gauge device type 0x%04x\n", val);
		return -ENODEV;
	}
	chip->identity_valid = true;
	chip->cells = of_property_read_bool(client->dev.of_node, "qcom,batt_bq28z610") ? 2 : 1;
	chip->snap.soh = -1;
	chip->snap.qmax1 = -1;
	chip->snap.qmax2 = -1;
	chip->snap.ui_soh = -1;
	chip->snap.ui_cc = -1;
	chip->snap.used_flag = -1;
	chip->snap.first_usage_date = -1;
	chip->snap.manu_date = -1;
	if (of_property_read_u32(client->dev.of_node, "charge-full-design-microamp-hours",
				 &design_uah) || design_uah < 500000 || design_uah > 20000000)
		design_uah = 2250000 * chip->cells;
	chip->snap.design_mah = design_uah / 1000;
	chip->snap.hmac = bq_authenticate(chip);
	if (chip->snap.hmac == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (chip->snap.hmac < 0)
		dev_warn(&client->dev, "gauge authentication unavailable: %d\n",
			 chip->snap.hmac);
	dev_info(&client->dev, "external gauge online, device_type=0x%04x\n", val);

	chip->indio = devm_iio_device_alloc(&client->dev, 0);
	if (!chip->indio)
		return -ENOMEM;
	chip->indio->name = "oplus-bq28z610-bms";
	chip->indio->channels = oplus_bms_channels;
	chip->indio->num_channels = ARRAY_SIZE(oplus_bms_channels);
	chip->indio->info = &oplus_bms_iio_info;
	chip->indio->dev.parent = &client->dev;
	chip->indio->dev.of_node = client->dev.of_node;
	iio_device_set_drvdata(chip->indio, chip);

	rc = devm_iio_device_register(&client->dev, chip->indio);
	if (rc) {
		dev_err(&client->dev, "IIO registration failed rc=%d\n", rc);
		return rc;
	}

	cfg.drv_data = chip;
	cfg.fwnode = dev_fwnode(&client->dev);
	chip->bms_psy = devm_power_supply_register(&client->dev, &oplus_bms_psy_desc, &cfg);
	if (IS_ERR(chip->bms_psy)) {
		rc = PTR_ERR(chip->bms_psy);
		dev_err(&client->dev, "bms power_supply registration failed rc=%d\n", rc);
		return rc;
	}

	mutex_lock(&chip->lock);
	rc = oplus_bms_refresh_locked(chip, true);
	mutex_unlock(&chip->lock);
	if (rc)
		dev_warn(&client->dev, "initial snapshot warm-up failed rc=%d\n", rc);
	else
		dev_info(&client->dev,
			 "initial snapshot soc=%d%% vpack=%dmV cells_valid=%d c1=%dmV c2=%dmV\n",
			 chip->snap.soc, chip->snap.vpack_mv,
			 chip->snap.cells_valid ? 1 : 0,
			 chip->snap.cell1_mv, chip->snap.cell2_mv);
	dev_info(&client->dev,
		 "gauge battinfo valid=%d ui_soh=%d ui_cc=%d used_flag=%d fud=0x%04x manu=0x%04x qmax=%d/%d\n",
		 chip->snap.battinfo_valid, chip->snap.ui_soh,
		 chip->snap.ui_cc, chip->snap.used_flag,
		 chip->snap.first_usage_date, chip->snap.manu_date,
		 chip->snap.qmax1, chip->snap.qmax2);

	WRITE_ONCE(g_oplus_bms, chip);

	power_supply_changed(chip->bms_psy);
	dev_info(&client->dev, "bms bridge registered (allow_reading cache + 2S cell telemetry)\n");
	return 0;
}

static void oplus_bms_remove(struct i2c_client *client)
{
	struct oplus_bms_dev *chip = i2c_get_clientdata(client);

	if (READ_ONCE(g_oplus_bms) == chip)
		WRITE_ONCE(g_oplus_bms, NULL);
}

static const struct of_device_id oplus_bms_of_match[] = {
	{ .compatible = "oplus,bq27541-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_bms_of_match);

static const struct i2c_device_id oplus_bms_id[] = {
	{ "bq27541-battery", 0 },
	{ "oplus-bq28z610-bms", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, oplus_bms_id);

static struct i2c_driver oplus_bms_driver = {
	.driver = {
		.name = "oplus-bq28z610-bms",
		.of_match_table = oplus_bms_of_match,
	},
	.probe = oplus_bms_probe,
	.remove = oplus_bms_remove,
	.id_table = oplus_bms_id,
};
module_i2c_driver(oplus_bms_driver);

MODULE_DESCRIPTION("BQ28Z610 telemetry bridge for SM8250 SMB5/VOOC");
MODULE_AUTHOR("OPPO SM8250 5.15 Bring-up");
MODULE_LICENSE("GPL v2");
