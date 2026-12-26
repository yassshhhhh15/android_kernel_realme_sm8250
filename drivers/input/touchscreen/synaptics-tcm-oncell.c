// SPDX-License-Identifier: GPL-2.0-only
/* Synaptics S3908 TouchComm on-cell I2C.
 * Protocol reference: Oplus synaptics_tcm_oncell, copyright 2018-2020 Oplus.
 * No flash update, Android input policy, or vendor userspace ABI is required.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "synaptics-tcm-oncell-protocol.h"

#define CREATE_TRACE_POINTS
#include <trace/events/sm8250_touch.h>

#define TCM_MARKER 0xa5
#define TCM_PADDING 0x5a
#define TCM_OK 0x01
#define TCM_CONTINUED_READ 0x03
#define TCM_IDENTIFY_REPORT 0x10
#define TCM_TOUCH_REPORT 0x11
#define TCM_IDENTIFY 0x02
#define TCM_APP_INFO 0x20
#define TCM_SET_DYNAMIC_CONFIG 0x24
#define TCM_SET_REPORT_CONFIG 0x26
#define TCM_GET_REPORT_CONFIG 0x25
#define TCM_ENABLE_REPORT 0x05
#define TCM_DISABLE_REPORT 0x06
#define TCM_RUN_APPLICATION 0x14
#define TCM_MODE_APPLICATION 0x01
#define TCM_MODE_BOOTLOADER 0x0b
#define TCM_MODE_TDDI_BOOTLOADER 0x0c
#define TCM_APP_BOOTING 0x01
#define TCM_APP_UPDATING 0x02
#define TCM_MIN_READ_SIZE 9
#define TCM_MAX_READ_SIZE 256
#define TCM_BUFFER_SIZE 4096
#define TCM_MAX_CONFIG 1024


struct s3908 {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[2];
	struct mutex lock;
	struct work_struct recovery;
	u8 *rx;
	u8 *tx;
	u8 *scratch;
	unsigned int read_size;
	u8 code;
	u8 command;
	u8 firmware_mode;
	u16 length, max_write, max_x, max_y, max_objects;
	bool identified;
	bool stopping;
	bool irq_stopped;
	u32 fod_area[4]; /* x_min, x_max, y_min, y_max in display coordinates */
	u32 display_coords[2]; /* optional [width, height] for FOD coordinate scaling */
};


/* SM8250 native 6.18 Touch-to-Render CPU boost + full ColorOS /proc/touchpanel/ ABI */
#include <linux/cpufreq.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static struct s3908 *g_s3908_ts;
static struct freq_qos_request s3908_tb_req[3];
static bool s3908_tb_ready;
static struct delayed_work s3908_tb_release_work;
static unsigned long s3908_tb_last_jiffies;

static const unsigned int s3908_tb_cpus[3] = { 0, 4, 7 };
static const s32 s3908_tb_freqs_normal[3] = { 1324800, 1555200, 1804800 };
static const s32 s3908_tb_freqs_game[3]   = { 1555200, 1996800, 2380800 };

static struct proc_dir_entry *g_tp_proc_dir;
static u32 g_tp_game_switch = 1;
static u32 g_tp_smooth_level = 3;
static u32 g_tp_sensitive_level = 3;
static u32 g_tp_limit_enable;
static u32 g_tp_direction;
static u32 g_tp_double_tap;
static u32 g_tp_fp_enable = 1;
static u16 g_tp_last_x, g_tp_last_y;
static bool g_tp_fod_down;

static int s3908_command(struct s3908 *ts, u8 cmd, const u8 *payload, size_t len);

static int s3908_set_dc(struct s3908 *ts, u8 id, u16 val)
{
	u8 payload[3] = { id, val & 0xff, (val >> 8) & 0xff };
	int ret;

	if (!ts || ts->stopping)
		return -ENODEV;
	mutex_lock(&ts->lock);
	ret = s3908_command(ts, TCM_SET_DYNAMIC_CONFIG, payload, sizeof(payload));
	mutex_unlock(&ts->lock);
	return ret;
}

static void s3908_tb_init_once(void)
{
	int i;

	if (s3908_tb_ready)
		return;
	for (i = 0; i < 3; i++) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(s3908_tb_cpus[i]);
		if (pol) {
			freq_qos_add_request(&pol->constraints, &s3908_tb_req[i],
					     FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
			cpufreq_cpu_put(pol);
		}
	}
	s3908_tb_ready = true;
}

static void s3908_tb_release_fn(struct work_struct *work)
{
	int i;

	if (!s3908_tb_ready)
		return;
	for (i = 0; i < 3; i++)
		if (s3908_tb_req[i].qos)
			freq_qos_update_request(&s3908_tb_req[i], FREQ_QOS_MIN_DEFAULT_VALUE);
}

static void s3908_tb_kick(void)
{
	unsigned long now = jiffies;
	const s32 *freqs = g_tp_game_switch ? s3908_tb_freqs_game : s3908_tb_freqs_normal;
	unsigned int hold_ms = g_tp_game_switch ? 180 : (80 + g_tp_smooth_level * 20);
	int i;

	if (!s3908_tb_ready) {
		INIT_DELAYED_WORK(&s3908_tb_release_work, s3908_tb_release_fn);
		s3908_tb_init_once();
	}
	if (time_after(now, s3908_tb_last_jiffies + msecs_to_jiffies(40))) {
		s3908_tb_last_jiffies = now;
		for (i = 0; i < 3; i++)
			if (s3908_tb_req[i].qos)
				freq_qos_update_request(&s3908_tb_req[i], freqs[i]);
	}
	mod_delayed_work(system_highpri_wq, &s3908_tb_release_work, msecs_to_jiffies(hold_ms));
}

#define DEFINE_TP_PROC_U32(fname, var, dc_id_expr, dc_val_expr) \
static int tp_##fname##_show(struct seq_file *m, void *v) \
{ \
	seq_printf(m, "%u\n", var); \
	return 0; \
} \
static int tp_##fname##_open(struct inode *inode, struct file *file) \
{ \
	return single_open(file, tp_##fname##_show, NULL); \
} \
static ssize_t tp_##fname##_write(struct file *file, const char __user *buf, \
				  size_t count, loff_t *ppos) \
{ \
	char kbuf[32]; \
	u32 val = 0; \
	u8 dc_id = (dc_id_expr); \
	if (count >= sizeof(kbuf)) \
		return -EINVAL; \
	if (copy_from_user(kbuf, buf, count)) \
		return -EFAULT; \
	kbuf[count] = '\0'; \
	if (kstrtou32(strim(kbuf), 0, &val)) \
		return -EINVAL; \
	var = val; \
	if (dc_id && g_s3908_ts) \
		s3908_set_dc(g_s3908_ts, dc_id, (dc_val_expr)); \
	return count; \
} \
static const struct proc_ops tp_##fname##_fops = { \
	.proc_open = tp_##fname##_open, \
	.proc_read = seq_read, \
	.proc_write = tp_##fname##_write, \
	.proc_lseek = seq_lseek, \
	.proc_release = single_release, \
}

DEFINE_TP_PROC_U32(game_switch_enable, g_tp_game_switch, 0xc6, val ? 2 : 1);
DEFINE_TP_PROC_U32(smooth_level, g_tp_smooth_level, 0xc9, (u16)val);
DEFINE_TP_PROC_U32(sensitive_level, g_tp_sensitive_level, 0xca, (u16)val);
DEFINE_TP_PROC_U32(oplus_tp_limit_enable, g_tp_limit_enable, 0x0b, (u16)val);
DEFINE_TP_PROC_U32(oplus_tp_direction, g_tp_direction, 0, 0);
DEFINE_TP_PROC_U32(double_tap_enable, g_tp_double_tap, 0, 0);
DEFINE_TP_PROC_U32(fp_enable, g_tp_fp_enable, 0, 0);

static int tp_coordinate_show(struct seq_file *m, void *v)
{
	seq_printf(m, "0,%u:%u,0:0,0:0,0:0,0:0,0:0\n", g_tp_last_x, g_tp_last_y);
	return 0;
}
static int tp_coordinate_open(struct inode *inode, struct file *file)
{
	return single_open(file, tp_coordinate_show, NULL);
}
static const struct proc_ops tp_coordinate_fops = {
	.proc_open = tp_coordinate_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void s3908_tp_proc_init(struct s3908 *ts)
{
	g_s3908_ts = ts;
	if (g_tp_proc_dir)
		return;
	g_tp_proc_dir = proc_mkdir("touchpanel", NULL);
	if (!g_tp_proc_dir)
		return;
	proc_create("game_switch_enable", 0666, g_tp_proc_dir, &tp_game_switch_enable_fops);
	proc_create("smooth_level", 0666, g_tp_proc_dir, &tp_smooth_level_fops);
	proc_create("sensitive_level", 0666, g_tp_proc_dir, &tp_sensitive_level_fops);
	proc_create("oplus_tp_limit_enable", 0666, g_tp_proc_dir, &tp_oplus_tp_limit_enable_fops);
	proc_create("oplus_tp_direction", 0666, g_tp_proc_dir, &tp_oplus_tp_direction_fops);
	proc_create("double_tap_enable", 0666, g_tp_proc_dir, &tp_double_tap_enable_fops);
	proc_create("fp_enable", 0666, g_tp_proc_dir, &tp_fp_enable_fops);
	proc_create("coordinate", 0444, g_tp_proc_dir, &tp_coordinate_fops);
}

static int s3908_recv(struct s3908 *ts)
{
	unsigned int total, offset, chunk;
	int ret;

	ts->code = 0xff;
	ts->length = 0;
	/* Match the stock 5.4 predictive read after the first header. */
	offset = ts->read_size;
	ret = i2c_master_recv(ts->client, ts->rx, offset);
	if (ret != offset)
		return ret < 0 ? ret : -EIO;
	if (ts->rx[0] != TCM_MARKER) {
		trace_s3908_probe_stage("bad-header", -ENOMSG, ts->client->irq,
					ts->command, ts->rx[0], 0, offset);
		return -ENOMSG;
	}
	ts->code = ts->rx[1];
	ts->length = get_unaligned_le16(ts->rx + 2);
	if (ts->code == 0 || ts->code == 2 || ts->code == TCM_CONTINUED_READ) {
		ts->length = 0;
		return -EAGAIN;
	}
	total = ts->length + 5;
	if (total > TCM_BUFFER_SIZE)
		return -EMSGSIZE;
	for (; offset < total; offset += chunk) {
		chunk = min(total - offset, TCM_MAX_READ_SIZE - 2U);
		/* A final padding-only byte does not need a continued transaction. */
		if (chunk == 1) {
			ts->rx[offset] = TCM_PADDING;
			continue;
		}
		ret = i2c_master_recv(ts->client, ts->scratch, chunk + 2);
		if (ret != chunk + 2)
			return ret < 0 ? ret : -EIO;
		if (ts->scratch[0] != TCM_MARKER || ts->scratch[1] != TCM_CONTINUED_READ)
			return -EPROTO;
		memcpy(ts->rx + offset, ts->scratch + 2, chunk);
	}
	if (ts->rx[total - 1] != TCM_PADDING)
		return -EPROTO;
	ts->read_size = clamp(total, (unsigned int)TCM_MIN_READ_SIZE,
			      (unsigned int)TCM_MAX_READ_SIZE);
	return 0;
}

static int s3908_cache_identify(struct s3908 *ts)
{
	u16 max_write;

	if (ts->length < 24)
		return -EPROTO;
	max_write = get_unaligned_le16(ts->rx + 4 + 22);
	if (max_write && max_write < 3)
		return -EPROTO;
	ts->firmware_mode = ts->rx[5];
	ts->max_write = max_write;
	ts->identified = true;
	return 0;
}

/* Stock S3908 reset consumes the unsolicited identification before get-info.
 * Our IRQ is disabled during setup, so receive that report synchronously.
 */
static int s3908_wait_identify_report(struct s3908 *ts)
{
	unsigned long end = jiffies + msecs_to_jiffies(1000);
	int ret;

	ts->command = 0;
	do {
		ret = s3908_recv(ts);
		/* The I2C target can answer before it queues its reset report. */
		if (ret && ret != -EAGAIN && ret != -ENOMSG)
			return ret;
		if (!ret && ts->code == TCM_IDENTIFY_REPORT)
			return s3908_cache_identify(ts);
		usleep_range(1000, 2000);
	} while (time_before(jiffies, end));
	return -ETIMEDOUT;
}

/* Commands run only while the threaded IRQ is disabled (probe, recovery,
 * resume). Polling here avoids waiting for an IRQ we have just disabled.
 */
static int s3908_command(struct s3908 *ts, u8 cmd, const u8 *payload, size_t len)
{
	unsigned long end = jiffies + msecs_to_jiffies(1000);
	unsigned int off, size, chunk, limit;
	int ret;

	ts->command = cmd;
	if (len > TCM_MAX_CONFIG)
		return -EMSGSIZE;
	put_unaligned_le16(len, ts->tx);
	if (len)
		memcpy(ts->tx + 2, payload, len);
	size = len + 2;
	limit = ts->max_write ? min_t(unsigned int, ts->max_write, 256) : 256;
	if (limit < 3)
		return -EPROTO;
	for (off = 0; off < size; off += chunk) {
		chunk = min(size - off, limit - 1);
		ts->scratch[0] = off ? 0x01 : cmd;
		memcpy(ts->scratch + 1, ts->tx + off, chunk);
		ret = i2c_master_send(ts->client, ts->scratch, chunk + 1);
		if (ret != chunk + 1)
			return ret < 0 ? ret : -EIO;
	}
	do {
		usleep_range(1000, 2000);
		ret = s3908_recv(ts);
		if (ret == -EAGAIN || ret == -ENOMSG)
			continue;
		if (ret)
			return ret;
		if (ts->code == TCM_OK)
			return 0;
		/* Identify reports update the cached mode even during a transition.
		 * They are not an ordinary CMD_IDENTIFY response: stock treats a
		 * reset during other commands as a failed command.
		 */
		if (ts->code == TCM_IDENTIFY_REPORT) {
			ret = s3908_cache_identify(ts);
			if (ret)
				return ret;
			if (cmd != TCM_RUN_APPLICATION)
				return -ECONNRESET;
			if (ts->firmware_mode == TCM_MODE_APPLICATION)
				return 0;
			continue;
		}
		if (ts->code < TCM_IDENTIFY_REPORT || ts->code == 0xff)
			return -EREMOTEIO;
		/* Reset-identification and touch reports may precede the response. */
	} while (time_before(jiffies, end));
	return -ETIMEDOUT;
}

static int s3908_identify(struct s3908 *ts)
{
	int ret;

	ret = s3908_command(ts, TCM_IDENTIFY, NULL, 0);
	if (ret)
		return ret;
	return s3908_cache_identify(ts);
}

static int s3908_start_application(struct s3908 *ts)
{
	int ret, i;

	ret = s3908_wait_identify_report(ts);
	/* Match the stock I2C retry delay after a transient read failure. */
	if (ret == -EIO || ret == -ENXIO || ret == -EREMOTEIO) {
		msleep(20);
		ret = s3908_wait_identify_report(ts);
	}
	/* A controller without an unsolicited reset report can still answer the
	 * explicit query after the reset report times out.
	 */
	if (ret == -ETIMEDOUT)
		ret = s3908_identify(ts);
	trace_s3908_probe_stage("identify", ret, ts->client->irq, ts->command, ts->code,
				ts->firmware_mode, ts->length);
	if (ret)
		return ret;
	dev_info(&ts->client->dev, "TCM identified: mode %#x, max write %u\n",
		 ts->firmware_mode, ts->max_write);
	if (ts->firmware_mode == TCM_MODE_APPLICATION)
		return 0;
	if (ts->firmware_mode != TCM_MODE_BOOTLOADER &&
	    ts->firmware_mode != TCM_MODE_TDDI_BOOTLOADER)
		return -ENODEV;

	/* The on-cell controller stores its application in flash. Start that
	 * existing application as the stock reset path does; this command does
	 * not erase or program firmware.
	 */
	ret = s3908_command(ts, TCM_RUN_APPLICATION, NULL, 0);
	if (ret)
		return ret;
	if (ts->firmware_mode == TCM_MODE_APPLICATION)
		return 0;
	/* Some firmware acknowledges the command before the transition. */
	ret = s3908_wait_identify_report(ts);
	if (!ret && ts->firmware_mode == TCM_MODE_APPLICATION)
		return 0;
	if (ret && ret != -ETIMEDOUT)
		return ret;
	for (i = 0; i < 10; i++) {
		ret = s3908_identify(ts);
		if (ret)
			return ret;
		if (ts->firmware_mode == TCM_MODE_APPLICATION)
			return 0;
		if (ts->firmware_mode != TCM_MODE_BOOTLOADER &&
		    ts->firmware_mode != TCM_MODE_TDDI_BOOTLOADER)
			return -ENODEV;
		msleep(100);
	}
	return -ETIMEDOUT;
}

static void s3908_release_contacts(struct s3908 *ts)
{
	if (g_tp_fod_down) {
		struct fp_underscreen_info fp_info = {
			.touch_state = 0,
			.area_rate = 0,
			.x = g_tp_last_x,
			.y = g_tp_last_y,
		};

		g_tp_fod_down = false;
		opticalfp_irq_handler(&fp_info);
	}
	if (!ts->input)
		return;
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	s3908_tb_kick();
}

static int s3908_configure(struct s3908 *ts)
{
	/* Firmware report interpreter opcodes from the vendor TCM protocol. */
	static const u8 config[] = {
		24, 8, /* active object count */
		1,     /* foreach active object */
		6, 4, 7, 4, 8, 16, 9, 16, /* slot, classification, x, y */
		3, 0,  /* foreach end, report end */
	};
	u8 *report_config;
	u8 report = TCM_TOUCH_REPORT;
	u16 cfg_size, x, y, objects, status;
	int ret, i;

	ret = s3908_start_application(ts);
	if (ret) {
		dev_err(&ts->client->dev,
			"TCM application start failed: %d, identified %u, mode %#x, command %#x, status %#x, payload %u\n",
			ret, ts->identified, ts->firmware_mode, ts->command,
			ts->code, ts->length);
		return ret;
	}
	for (i = 0; i < 10; i++) {
		ret = s3908_command(ts, TCM_APP_INFO, NULL, 0);
		if (ret)
			return ret;
		if (ts->length < 38)
			return -EPROTO;
		status = get_unaligned_le16(ts->rx + 4 + 2);
		if (!status)
			break;
		if (status != TCM_APP_BOOTING && status != TCM_APP_UPDATING) {
			dev_err(&ts->client->dev, "TCM application status %#x\n", status);
			return -ENODEV;
		}
		msleep(100);
	}
	if (i == 10)
		return -ETIMEDOUT;
	cfg_size = get_unaligned_le16(ts->rx + 4 + 12);
	x = get_unaligned_le16(ts->rx + 4 + 32);
	y = get_unaligned_le16(ts->rx + 4 + 34);
	objects = get_unaligned_le16(ts->rx + 4 + 36);
	if (!x || !y || !objects || objects > S3908_MAX_CONTACTS ||
	    cfg_size < sizeof(config) || cfg_size > TCM_MAX_CONFIG ||
	    get_unaligned_le16(ts->rx + 4 + 14) < 1 + objects * 5)
		return -EPROTO;
	if (ts->input && (x != ts->max_x || y != ts->max_y || objects != ts->max_objects))
		return -EINVAL;
	ts->max_x = x;
	ts->max_y = y;
	ts->max_objects = objects;
	report_config = kzalloc(cfg_size, GFP_KERNEL);
	if (!report_config)
		return -ENOMEM;
	memcpy(report_config, config, sizeof(config));
	ret = s3908_command(ts, TCM_DISABLE_REPORT, &report, 1);
	if (ret) {
		kfree(report_config);
		return ret;
	}
	ret = s3908_command(ts, TCM_SET_REPORT_CONFIG, report_config, cfg_size);
	kfree(report_config);
	if (ret)
		return ret;
	ret = s3908_command(ts, TCM_GET_REPORT_CONFIG, NULL, 0);
	if (ret)
		return ret;
	if (ts->length < sizeof(config) ||
	    memcmp(ts->rx + 4, config, sizeof(config))) {
		dev_err(&ts->client->dev, "TCM report configuration readback mismatch\n");
		return -EPROTO;
	}
	ret = s3908_command(ts, TCM_ENABLE_REPORT, &report, 1);
	if (ret)
		return ret;

	/* SM8250 S3908: disable doze sleep & enable high report rate (600 Hz) */
	{
		static const struct { u8 id; u16 val; const char *name; } dc_cfg[] = {
			{ 0x01, 1, "no_doze" },
			{ 0xc6, 2, "report_rate_600hz" },
			{ 0xcb, 1, "game_mode" },
		};
		int d;

		for (d = 0; d < ARRAY_SIZE(dc_cfg); d++) {
			u8 payload[3] = {
				dc_cfg[d].id,
				dc_cfg[d].val & 0xff,
				(dc_cfg[d].val >> 8) & 0xff,
			};
			int dret = s3908_command(ts, TCM_SET_DYNAMIC_CONFIG,
						 payload, sizeof(payload));
			dev_info(&ts->client->dev, "S3908 DC %s (0x%02x=%u): ret=%d\n",
				 dc_cfg[d].name, dc_cfg[d].id, dc_cfg[d].val, dret);
		}
	}
	s3908_tp_proc_init(ts);
	return 0;
}

static void s3908_reset(struct s3908 *ts)
{
	ts->read_size = TCM_MIN_READ_SIZE;
	ts->max_write = 0;
	ts->firmware_mode = 0;
	ts->identified = false;
	gpiod_set_value_cansleep(ts->reset, 1); /* logical assert, physical low */
	msleep(10);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(80);
}

static void s3908_recover(struct work_struct *work)
{
	struct s3908 *ts = container_of(work, struct s3908, recovery);
	int ret;

	mutex_lock(&ts->lock);
	if (ts->stopping)
		goto out;
	s3908_release_contacts(ts);
	s3908_reset(ts);
	ret = s3908_configure(ts);
	if (ret) {
		dev_err(&ts->client->dev, "TCM recovery failed: %d\n", ret);
		goto out;
	}
	ts->irq_stopped = false;
	enable_irq(ts->client->irq);
out:
	mutex_unlock(&ts->lock);
}

static irqreturn_t s3908_irq(int irq, void *data)
{
	struct s3908 *ts = data;
	struct s3908_contact contacts[S3908_MAX_CONTACTS];
	int ret, i;

	mutex_lock(&ts->lock);
	ret = s3908_recv(ts);
	if (ret == -EAGAIN)
		goto out;
	if (ret || ts->code == TCM_IDENTIFY_REPORT)
		goto recover;
	if (ts->code != TCM_TOUCH_REPORT)
		goto out;
	ret = s3908_decode_contacts(ts->rx + 4, ts->length, ts->max_objects,
				     ts->max_x, ts->max_y, contacts);
	if (ret < 0)
		goto recover;
	{
		bool fod_now = false;
		u16 fod_x = 0, fod_y = 0;

		for (i = 0; i < ret; i++) {
			struct s3908_contact *c = &contacts[i];
			bool active = c->classification == 1 || c->classification == 2;

			input_mt_slot(ts->input, c->slot);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, active);
			if (active) {
				u16 fx = c->x;
				u16 fy = c->y;

				touchscreen_report_pos(ts->input, &ts->prop, c->x, c->y, true);
				if (ts->display_coords[0] && ts->max_x)
					fx = ((u32)c->x * ts->display_coords[0]) /
					     ((u32)ts->max_x + 1);
				if (ts->display_coords[1] && ts->max_y)
					fy = ((u32)c->y * ts->display_coords[1]) /
					     ((u32)ts->max_y + 1);
				g_tp_last_x = fx;
				g_tp_last_y = fy;
				if (READ_ONCE(g_tp_fp_enable) &&
				    fx >= ts->fod_area[0] && fx <= ts->fod_area[1] &&
				    fy >= ts->fod_area[2] && fy <= ts->fod_area[3]) {
					fod_now = true;
					fod_x = fx;
					fod_y = fy;
				}
			}
		}
		input_mt_sync_frame(ts->input);
		input_sync(ts->input);

		if (fod_now != g_tp_fod_down) {
			struct fp_underscreen_info fp_info = {
				.touch_state = fod_now ? 1 : 0,
				.area_rate = fod_now ? 50 : 0,
				.x = fod_now ? fod_x : g_tp_last_x,
				.y = fod_now ? fod_y : g_tp_last_y,
			};

			g_tp_fod_down = fod_now;
			opticalfp_irq_handler(&fp_info);
		}
	}
	goto out;
recover:
	dev_warn_ratelimited(&ts->client->dev, "TCM reset/report error: %d, code %#x\n",
			     ret, ts->code);
	disable_irq_nosync(irq);
	ts->irq_stopped = true;
	if (!ts->stopping)
		schedule_work(&ts->recovery);
out:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static void s3908_power_off(void *data)
{
	struct s3908 *ts = data;

	gpiod_set_value_cansleep(ts->reset, 1);
	regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
}

static int s3908_enable_child_async(struct device *dev, void *data)
{
	device_enable_async_suspend(dev);
	return 0;
}

static int s3908_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s3908 *ts;
	struct input_dev *input;
	int ret;

	trace_s3908_probe_stage("enter", 0, client->irq, 0, 0, 0, 0);
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -EOPNOTSUPP, "I2C transfers unavailable\n");
	if (client->irq <= 0)
		return dev_err_probe(dev, -ENODEV, "touch IRQ is missing\n");
	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->rx = devm_kmalloc(dev, TCM_BUFFER_SIZE, GFP_KERNEL);
	ts->tx = devm_kmalloc(dev, TCM_MAX_CONFIG + 2, GFP_KERNEL);
	ts->scratch = devm_kmalloc(dev, 256, GFP_KERNEL);
	if (!ts->rx || !ts->tx || !ts->scratch)
		return -ENOMEM;
	ts->client = client;
	ts->fod_area[0] = 380;
	ts->fod_area[1] = 700;
	ts->fod_area[2] = 1740;
	ts->fod_area[3] = 2060;
	of_property_read_u32_array(dev->of_node, "oplus,fod-area", ts->fod_area, 4);
	of_property_read_u32_array(dev->of_node, "oplus,display-coords",
				   ts->display_coords, 2);
	mutex_init(&ts->lock);
	INIT_WORK(&ts->recovery, s3908_recover);
	i2c_set_clientdata(client, ts);
	ts->supplies[0].supply = "vdd";
	ts->supplies[1].supply = "vio";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies), ts->supplies);
	trace_s3908_probe_stage("get-supplies", ret, client->irq, 0, 0, 0, 0);
	if (ret)
		return dev_err_probe(dev, ret, "touch supplies\n");
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	trace_s3908_probe_stage("get-reset", PTR_ERR_OR_ZERO(ts->reset),
				client->irq, 0, 0, 0, 0);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");
	/* Stock powers the analogue rail before the I/O rail. Bulk enable may
	 * run independent regulators concurrently, which loses that ordering.
	 */
	ret = regulator_enable(ts->supplies[0].consumer);
	trace_s3908_probe_stage("enable-vdd", ret, client->irq, 0, 0, 0, 0);
	if (ret)
		return dev_err_probe(dev, ret, "enable touch vdd\n");
	ret = regulator_enable(ts->supplies[1].consumer);
	trace_s3908_probe_stage("enable-vio", ret, client->irq, 0, 0, 0, 0);
	if (ret) {
		regulator_disable(ts->supplies[0].consumer);
		return dev_err_probe(dev, ret, "enable touch vio\n");
	}
	ret = devm_add_action_or_reset(dev, s3908_power_off, ts);
	if (ret)
		return ret;
	dev_info(dev, "TCM supplies enabled: vdd %d uV, vio %d uV; reset low 10 ms, high 80 ms\n",
		 regulator_get_voltage(ts->supplies[0].consumer),
		 regulator_get_voltage(ts->supplies[1].consumer));
	s3908_reset(ts);
	ret = s3908_configure(ts);
	trace_s3908_probe_stage("configure", ret, client->irq, ts->command, ts->code,
				ts->firmware_mode, ts->length);
	if (ret)
		return dev_err_probe(dev, ret,
				     "S3908 initialization: command %#x, status %#x, payload %u\n",
				     ts->command, ts->code, ts->length);
	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "Synaptics S3908";
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, ts->max_x, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, ts->max_y, 0, 0);
	touchscreen_parse_properties(input, true, &ts->prop);
	ret = input_mt_init_slots(input, ts->max_objects, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	trace_s3908_probe_stage("init-slots", ret, client->irq, 0, 0, 0, 0);
	if (ret)
		return ret;
	ret = input_register_device(input);
	trace_s3908_probe_stage("register-input", ret, client->irq, 0, 0, 0, 0);
	if (ret)
		return ret;
	ts->input = input;
	device_enable_async_suspend(dev);
	device_enable_async_suspend(&input->dev);
	device_for_each_child(&input->dev, NULL, s3908_enable_child_async);
	ret = devm_request_threaded_irq(dev, client->irq, NULL, s3908_irq,
					IRQF_ONESHOT, dev_name(dev), ts);
	trace_s3908_probe_stage("request-irq", ret, client->irq, 0, 0, 0, 0);
	if (ret)
		return dev_err_probe(dev, ret, "touch IRQ\n");
	dev_info(dev, "TCM application ready: %ux%u, %u contacts\n",
		 ts->max_x, ts->max_y, ts->max_objects);
	return 0;
}

static void s3908_remove(struct i2c_client *client)
{
	struct s3908 *ts = i2c_get_clientdata(client);

	mutex_lock(&ts->lock);
	ts->stopping = true;
	mutex_unlock(&ts->lock);
	disable_irq(client->irq);
	cancel_work_sync(&ts->recovery);
}

static int s3908_suspend(struct device *dev)
{
	struct s3908 *ts = dev_get_drvdata(dev);

	mutex_lock(&ts->lock);
	ts->stopping = true;
	mutex_unlock(&ts->lock);
	disable_irq(ts->client->irq);
	cancel_work_sync(&ts->recovery);
	mutex_lock(&ts->lock);
	s3908_release_contacts(ts);
	gpiod_set_value_cansleep(ts->reset, 1);
	mutex_unlock(&ts->lock);
	return 0;
}

static int s3908_resume(struct device *dev)
{
	struct s3908 *ts = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&ts->lock);
	s3908_reset(ts);
	ret = s3908_configure(ts);
	if (!ret) {
		if (ts->irq_stopped) {
			ts->irq_stopped = false;
			enable_irq(ts->client->irq);
		}
		ts->stopping = false;
	}
	mutex_unlock(&ts->lock);
	/* Balance the suspend reference even on error; retain the fault reference. */
	if (ret) {
		mutex_lock(&ts->lock);
		if (!ts->irq_stopped) {
			disable_irq_nosync(ts->client->irq);
			ts->irq_stopped = true;
		}
		mutex_unlock(&ts->lock);
	}
	enable_irq(ts->client->irq);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(s3908_pm_ops, s3908_suspend, s3908_resume);
static const struct of_device_id s3908_of_match[] = {
	{ .compatible = "synaptics,s3908" }, { }
};
MODULE_DEVICE_TABLE(of, s3908_of_match);

static struct i2c_driver s3908_driver = {
	.driver = {
		.name = "synaptics-tcm-oncell",
		.of_match_table = s3908_of_match,
		.pm = pm_sleep_ptr(&s3908_pm_ops),
	},
	.probe = s3908_probe,
	.remove = s3908_remove,
};
module_i2c_driver(s3908_driver);
MODULE_DESCRIPTION("Synaptics S3908 TouchComm on-cell I2C touchscreen");
MODULE_LICENSE("GPL");
