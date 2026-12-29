// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "<sensor_feedback> " fmt

#include <clocksource/arm_arch_timer.h>
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>

#include <soc/oplus/dft/kernel_fb.h>

#include "sensor_feedback.h"

struct msm_rpmh_master_stats {
	u32 version_id;
	u32 counts;
	u64 last_entered;
	u64 last_exited;
	u64 accumulated_duration;
};

enum master_smem_id {
	MPSS_ID = 605,
	ADSP_ID,
	CDSP_ID,
	SLPI_ID,
	GPU_ID,
	DISPLAY_ID,
	SLPI_ISLAND_ID = 613,
};

enum master_pid {
	PID_APSS = 0,
	PID_MPSS = 1,
	PID_ADSP = 2,
	PID_SLPI = 3,
	PID_CDSP = 5,
	PID_GPU = PID_APSS,
	PID_DISPLAY = PID_APSS,
};

struct msm_rpmh_master_data {
	const char *master_name;
	enum master_smem_id smem_id;
	enum master_pid pid;
};

#define SENSOR_DEVICE_TYPE		"10002"
#define SENSOR_POWER_TYPE		"10003"
#define SENSOR_STABILITY_TYPE		"10004"
#define SENSOR_PFMC_TYPE		"10005"
#define SENSOR_MEMORY_TYPE		"10006"

#define SENSOR_DEBUG_DEVICE_TYPE	"20002"
#define SENSOR_DEBUG_POWER_TYPE		"20003"
#define SENSOR_DEBUG_STABILITY_TYPE	"20004"
#define SENSOR_DEBUG_PFMC_TYPE		"20005"
#define SENSOR_DEBUG_MEMORY_TYPE	"20006"

#define MSM_ARCH_TIMER_FREQ		19200000ULL
#define TICKS_PER_MSEC			(MSM_ARCH_TIMER_FREQ / MSEC_PER_SEC)

static DEFINE_MUTEX(fb_cxt_lock);
static struct sensor_fb_cxt *g_sensor_fb_cxt;

static const char *const subsys_names[SUBSYS_COUNTS] = {
	"ADSP", "CDSP", "SLPI"
};

static const struct msm_rpmh_master_data rpmh_masters[] = {
	{ "MPSS", MPSS_ID, PID_MPSS },
	{ "ADSP", ADSP_ID, PID_ADSP },
	{ "ADSP_ISLAND", SLPI_ISLAND_ID, PID_ADSP },
	{ "CDSP", CDSP_ID, PID_CDSP },
	{ "SLPI", SLPI_ID, PID_SLPI },
	{ "SLPI_ISLAND", SLPI_ISLAND_ID, PID_SLPI },
	{ "GPU", GPU_ID, PID_GPU },
	{ "DISPLAY", DISPLAY_ID, PID_DISPLAY },
};

static const struct sensor_fb_conf g_fb_conf[] = {
	{ PS_INIT_FAIL_ID, "device_ps_init_fail", SENSOR_DEVICE_TYPE },
	{ PS_I2C_ERR_ID, "device_ps_i2c_err", SENSOR_DEVICE_TYPE },
	{ PS_ALLOC_FAIL_ID, "device_ps_alloc_fail", SENSOR_DEVICE_TYPE },
	{ PS_ESD_REST_ID, "device_ps_esd_reset", SENSOR_DEVICE_TYPE },
	{ PS_NO_INTERRUPT_ID, "device_ps_no_irq", SENSOR_DEVICE_TYPE },
	{ PS_FIRST_REPORT_DELAY_COUNT_ID, "device_ps_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ PS_ORIGIN_DATA_TO_ZERO_ID, "device_ps_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ PS_CALI_DATA_ID, "device_ps_cali_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ PS_OFFSET_DATA_ID, "device_ps_offset_data", SENSOR_DEVICE_TYPE },
	{ PS_PD_DATA_ID, "device_ps_pd_data", SENSOR_DEVICE_TYPE },
	{ PS_BOOT_PD_DATA_ID, "device_ps_boot_pd_data", SENSOR_DEVICE_TYPE },
	{ PS_DYNAMIC_CALI_ID, "device_ps_dynamic_cali", SENSOR_DEBUG_DEVICE_TYPE },
	{ PS_ZERO_CALI_ID, "device_ps_zero_cali", SENSOR_DEBUG_DEVICE_TYPE },

	{ ALS_INIT_FAIL_ID, "device_als_init_fail", SENSOR_DEVICE_TYPE },
	{ ALS_I2C_ERR_ID, "device_als_i2c_err", SENSOR_DEVICE_TYPE },
	{ ALS_ALLOC_FAIL_ID, "device_als_alloc_fail", SENSOR_DEVICE_TYPE },
	{ ALS_ESD_REST_ID, "device_als_esd_reset", SENSOR_DEVICE_TYPE },
	{ ALS_NO_INTERRUPT_ID, "device_als_no_irq", SENSOR_DEVICE_TYPE },
	{ ALS_FIRST_REPORT_DELAY_COUNT_ID, "device_als_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ ALS_ORIGIN_DATA_TO_ZERO_ID, "device_als_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ ALS_CALI_DATA_ID, "device_als_cali_data", SENSOR_DEBUG_DEVICE_TYPE },

	{ ACCEL_INIT_FAIL_ID, "device_acc_init_fail", SENSOR_DEVICE_TYPE },
	{ ACCEL_I2C_ERR_ID, "device_acc_i2c_err", SENSOR_DEVICE_TYPE },
	{ ACCEL_ALLOC_FAIL_ID, "device_acc_alloc_fail", SENSOR_DEVICE_TYPE },
	{ ACCEL_ESD_REST_ID, "device_acc_esd_reset", SENSOR_DEVICE_TYPE },
	{ ACCEL_NO_INTERRUPT_ID, "device_acc_no_irq", SENSOR_DEVICE_TYPE },
	{ ACCEL_FIRST_REPORT_DELAY_COUNT_ID, "device_acc_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ ACCEL_ORIGIN_DATA_TO_ZERO_ID, "device_acc_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ ACCEL_CALI_DATA_ID, "device_acc_cali_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ ACCEL_DATA_BLOCK_ID, "device_acc_data_block", SENSOR_DEVICE_TYPE },
	{ ACCEL_SUB_DATA_BLOCK_ID, "device_sub_acc_data_block", SENSOR_DEVICE_TYPE },
	{ ACCEL_DATA_FULL_RANGE_ID, "device_acc_data_full_range", SENSOR_DEVICE_TYPE },

	{ GYRO_INIT_FAIL_ID, "device_gyro_init_fail", SENSOR_DEVICE_TYPE },
	{ GYRO_I2C_ERR_ID, "device_gyro_i2c_err", SENSOR_DEVICE_TYPE },
	{ GYRO_ALLOC_FAIL_ID, "device_gyro_alloc_fail", SENSOR_DEVICE_TYPE },
	{ GYRO_ESD_REST_ID, "device_gyro_esd_reset", SENSOR_DEVICE_TYPE },
	{ GYRO_NO_INTERRUPT_ID, "device_gyro_no_irq", SENSOR_DEVICE_TYPE },
	{ GYRO_FIRST_REPORT_DELAY_COUNT_ID, "device_gyro_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ GYRO_ORIGIN_DATA_TO_ZERO_ID, "device_gyro_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ GYRO_CALI_DATA_ID, "device_gyro_cali_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ GYRO_DATA_BLOCK_ID, "device_gyro_data_block", SENSOR_DEVICE_TYPE },
	{ GYRO_SUB_DATA_BLOCK_ID, "device_gyro_sub_data_block", SENSOR_DEVICE_TYPE },

	{ MAG_INIT_FAIL_ID, "device_mag_init_fail", SENSOR_DEVICE_TYPE },
	{ MAG_I2C_ERR_ID, "device_mag_i2c_err", SENSOR_DEVICE_TYPE },
	{ MAG_ALLOC_FAIL_ID, "device_mag_alloc_fail", SENSOR_DEVICE_TYPE },
	{ MAG_ESD_REST_ID, "device_mag_esd_reset", SENSOR_DEVICE_TYPE },
	{ MAG_NO_INTERRUPT_ID, "device_mag_no_irq", SENSOR_DEVICE_TYPE },
	{ MAG_FIRST_REPORT_DELAY_COUNT_ID, "device_mag_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ MAG_ORIGIN_DATA_TO_ZERO_ID, "device_mag_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ MAG_CALI_DATA_ID, "device_mag_cali_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ MAG_DATA_BLOCK_ID, "device_mag_data_block_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ MAG_DATA_FULL_RANGE_ID, "device_mag_data_full_range", SENSOR_DEBUG_DEVICE_TYPE },

	{ SAR_INIT_FAIL_ID, "device_sar_init_fail", SENSOR_DEVICE_TYPE },
	{ SAR_I2C_ERR_ID, "device_sar_i2c_err", SENSOR_DEVICE_TYPE },
	{ SAR_ALLOC_FAIL_ID, "device_sar_alloc_fail", SENSOR_DEVICE_TYPE },
	{ SAR_ESD_REST_ID, "device_sar_esd_reset", SENSOR_DEVICE_TYPE },
	{ SAR_NO_INTERRUPT_ID, "device_sar_no_irq", SENSOR_DEVICE_TYPE },
	{ SAR_FIRST_REPORT_DELAY_COUNT_ID, "device_sar_rpt_delay", SENSOR_DEBUG_DEVICE_TYPE },
	{ SAR_ORIGIN_DATA_TO_ZERO_ID, "device_sar_to_zero", SENSOR_DEBUG_DEVICE_TYPE },
	{ SAR_CALI_DATA_ID, "device_sar_cali_data", SENSOR_DEBUG_DEVICE_TYPE },
	{ HALL_STATUS_ID, "device_hall_status", SENSOR_DEVICE_TYPE },
	{ HALL_TRIGGER_COUNT, "hall_trigger_count", SENSOR_DEVICE_TYPE },

	{ POWER_SENSOR_INFO_ID, "debug_power_sns_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_ACCEL_INFO_ID, "debug_power_acc_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_GYRO_INFO_ID, "debug_power_gyro_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_MAG_INFO_ID, "debug_power_mag_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_PROXIMITY_INFO_ID, "debug_power_prox_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_LIGHT_INFO_ID, "debug_power_light_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_WISE_LIGHT_INFO_ID, "debug_power_wiseligt_info", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_WAKE_UP_RATE_ID, "debug_power_wakeup_rate", SENSOR_DEBUG_POWER_TYPE },
	{ POWER_ADSP_SLEEP_RATIO_ID, "power_adsp_sleep_ratio", SENSOR_POWER_TYPE },

	{ DOUBLE_TAP_REPORTED_ID, "device_double_tap_reported", SENSOR_DEBUG_DEVICE_TYPE },
	{ DOUBLE_TAP_PREVENTED_BY_NEAR_ID, "device_double_tap_prevented_by_near", SENSOR_DEBUG_DEVICE_TYPE },
	{ DOUBLE_TAP_PREVENTED_BY_ATTITUDE_ID, "device_double_prevented_by_attitude", SENSOR_DEBUG_DEVICE_TYPE },
	{ DOUBLE_TAP_PREVENTED_BY_FREEFALL_Z_ID, "device_double_prevented_by_freefall_z", SENSOR_DEBUG_DEVICE_TYPE },
	{ DOUBLE_TAP_PREVENTED_BY_FREEFALL_SLOPE_ID, "device_double_prevented_by_freefall_slope", SENSOR_DEBUG_DEVICE_TYPE },

	{ BAROMETER_I2C_ERR_ID, "device_bar_i2c_err", SENSOR_DEVICE_TYPE },

	{ ALAILABLE_SENSOR_LIST_ID, "available_sensor_list", SENSOR_DEBUG_DEVICE_TYPE },

	{ HAL_SENSOR_NOT_FOUND, "device_hal_not_found", SENSOR_DEVICE_TYPE },
	{ HAL_QMI_ERROR, "device_hal_qmi_error", SENSOR_DEVICE_TYPE },
	{ HAL_SENSOR_TIMESTAMP_ERROR, "device_hal_ts_error", SENSOR_DEBUG_DEVICE_TYPE },
};

static const struct delivery_type delivery_t[] = {
	{ .name = "wakeup", .type = WAKE_UP },
	{ .name = "no_wakeup", .type = NO_WAKEUP },
};

static const struct proc_type proc_t[] = {
	{ .name = "ssc", .type = SSC },
	{ .name = "apss", .type = APSS },
	{ .name = "adsp", .type = ADSP },
	{ .name = "mdsp", .type = MDSP },
	{ .name = "cdsp", .type = CDSP },
};

static const char *get_proc_name(u32 val)
{
	return val < ARRAY_SIZE(proc_t) ? proc_t[val].name : "unknown";
}

static const char *get_delivery_name(u32 val)
{
	return val < ARRAY_SIZE(delivery_t) ? delivery_t[val].name : "unknown";
}

void send_uevent_to_fb(int monitor_info)
{
	char *env[2] = { NULL, NULL };
	struct device *dev;

	pr_info("monitor_info=%d\n", monitor_info);

	mutex_lock(&fb_cxt_lock);
	if (!g_sensor_fb_cxt || !g_sensor_fb_cxt->sensor_fb_dev) {
		mutex_unlock(&fb_cxt_lock);
		return;
	}

	env[0] = kasprintf(GFP_KERNEL, "monitor_info=%d", monitor_info);
	if (!env[0]) {
		mutex_unlock(&fb_cxt_lock);
		return;
	}

	dev = &g_sensor_fb_cxt->sensor_fb_dev->dev;
	kobject_uevent_env(&dev->kobj, KOBJ_CHANGE, env);
	mutex_unlock(&fb_cxt_lock);

	kfree(env[0]);
}
EXPORT_SYMBOL_GPL(send_uevent_to_fb);

static int find_event_id(u16 event_id)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(g_fb_conf); i++) {
		if (g_fb_conf[i].event_id == event_id)
			return (int)i;
	}

	return -1;
}

static u64 get_time_in_msec(u64 counter)
{
	return div64_u64(counter, TICKS_PER_MSEC);
}

static u64 oplus_rpmh_master_get_sleeptime(const struct msm_rpmh_master_stats *record)
{
	u64 accumulated_duration = record->accumulated_duration;

	if (record->last_entered > record->last_exited)
		accumulated_duration += arch_timer_read_counter() - record->last_entered;

	return get_time_in_msec(accumulated_duration);
}

static int oplus_subsystem_sleeptime(const char *name, u64 *sleeptime)
{
	const struct msm_rpmh_master_stats *record;
	size_t size = 0;
	size_t i;

	if (!name || !sleeptime || !qcom_smem_is_available())
		return 0;

	for (i = 0; i < ARRAY_SIZE(rpmh_masters); i++) {
		if (strcmp(rpmh_masters[i].master_name, name) != 0)
			continue;
		if (!qcom_smem_item_is_valid(rpmh_masters[i].smem_id))
			continue;

		record = qcom_smem_get(rpmh_masters[i].pid,
				       rpmh_masters[i].smem_id, &size);
		if (IS_ERR_OR_NULL(record) || size < sizeof(*record))
			continue;

		pr_debug("%s: %s:0x%x\n", __func__,
			 rpmh_masters[i].master_name, record->counts);
		*sleeptime = oplus_rpmh_master_get_sleeptime(record);
		return 1;
	}

	return 0;
}

static void subsystem_desc_init(struct subsystem_desc *desc)
{
	int i;

	for (i = 0; i < SUBSYS_COUNTS; i++) {
		desc[i].subsys_sleep_time_s = 0;
		desc[i].ap_sleep_time_s = 0;
		desc[i].subsys_sleep_time_p = 0;
		desc[i].ap_sleep_time_p = 0;
		desc[i].subsys_sleep_ratio = 0;
		desc[i].is_err = 0;
		desc[i].subsys_name = subsys_names[i];
	}
}

static void read_subsystem_sleep_time(struct subsystem_desc *desc, int status)
{
	int i;

	for (i = 0; i < SUBSYS_COUNTS; i++) {
		u64 now_ms = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
		u64 *target = status ? &desc[i].subsys_sleep_time_p :
				       &desc[i].subsys_sleep_time_s;
		u64 *ap_target = status ? &desc[i].ap_sleep_time_p :
					  &desc[i].ap_sleep_time_s;

		desc[i].is_err = oplus_subsystem_sleeptime(desc[i].subsys_name,
							   target);
		*ap_target = now_ms;
	}
}

static void cal_subsystem_sleep_ratio(struct subsystem_desc *desc)
{
	const char *adsp_sleep_ratio_field = "power_adsp_sleep_ratio";
	unsigned char payload[1024];
	int flag = 0;
	int i;

	for (i = 0; i < SUBSYS_COUNTS; i++) {
		u64 subsys_sleep;
		u64 ap_sleep;
		u64 ratio;

		if (!desc[i].is_err)
			continue;
		if (desc[i].ap_sleep_time_p <= desc[i].ap_sleep_time_s)
			continue;
		if (desc[i].subsys_sleep_time_p < desc[i].subsys_sleep_time_s)
			continue;

		subsys_sleep = desc[i].subsys_sleep_time_p -
			       desc[i].subsys_sleep_time_s;
		ap_sleep = desc[i].ap_sleep_time_p - desc[i].ap_sleep_time_s;
		ratio = div64_u64(subsys_sleep * 100ULL, ap_sleep);
		desc[i].subsys_sleep_ratio = ratio;

		pr_debug("subsys=%s sleep=%llu ap_sleep=%llu ratio=%llu\n",
			 desc[i].subsys_name, subsys_sleep, ap_sleep, ratio);

		if (ap_sleep > (2ULL * 3600ULL * 1000ULL) && ratio < 10ULL) {
			flag = 1;
			memset(payload, 0, sizeof(payload));
			scnprintf(payload, sizeof(payload),
				  "NULL$$EventField@@%s$$FieldData@@%s$$detailData@@%llu",
				  adsp_sleep_ratio_field, desc[i].subsys_name,
				  ratio);
			oplus_kevent_fb(FB_SENSOR, SENSOR_POWER_TYPE, payload);
		}
	}

	if (flag)
		send_uevent_to_fb(REQ_DEBUG_SLEEP_RATIO);
}

static void sensor_fb_queue_req(struct sensor_fb_cxt *cxt,
				enum sensor_fb_req_bit req_bit)
{
	set_bit(req_bit, &cxt->pending_reqs);
	set_bit(THREAD_WAKEUP, &cxt->wakeup_flag);
	wake_up(&cxt->wq);
}

static ssize_t adsp_notify_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct sensor_fb_cxt *cxt = dev_get_drvdata(dev);
	unsigned long flags;
	u16 adsp_event_counts;

	spin_lock_irqsave(&cxt->rw_lock, flags);
	adsp_event_counts = cxt->adsp_event_counts;
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	return sysfs_emit(buf, "%u\n", adsp_event_counts);
}

static ssize_t adsp_notify_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct sensor_fb_cxt *cxt = dev_get_drvdata(dev);
	u16 adsp_event_counts = 0;
	u16 node_type = 0;
	unsigned long flags;
	int err;

	err = sscanf(buf, "%hu %hu", &node_type, &adsp_event_counts);
	if (err != 2) {
		pr_err("%s error: err = %d\n", __func__, err);
		return -EINVAL;
	}

	spin_lock_irqsave(&cxt->rw_lock, flags);
	cxt->node_type = node_type;
	if (node_type == 0) {
		cxt->adsp_event_counts = min_t(u16, adsp_event_counts,
					       EVNET_NUM_MAX);
		set_bit(FB_REQ_SMEM_READ, &cxt->pending_reqs);
	} else if (node_type == 2) {
		set_bit(FB_REQ_SLEEP_RESUME, &cxt->pending_reqs);
	} else if (node_type == 3) {
		set_bit(FB_REQ_SLEEP_SUSPEND, &cxt->pending_reqs);
	} else {
		cxt->test_event_counts = min_t(u16, adsp_event_counts,
					       EVNET_NUM_MAX);
		set_bit(FB_REQ_TEST_NODE, &cxt->pending_reqs);
	}
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	pr_info("adsp_value=%u, node_type=%u\n", adsp_event_counts, node_type);
	set_bit(THREAD_WAKEUP, &cxt->wakeup_flag);
	wake_up(&cxt->wq);

	return count;
}

static ssize_t hal_info_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	unsigned char payload[1024];
	char strbuf[32] = { 0 };
	u16 event_id = 0;
	u16 event_ct = 0;
	int index;
	int err;

	err = sscanf(buf, "%hu %hu %31s", &event_id, &event_ct, strbuf);
	if (err < 2) {
		pr_err("%s error: err = %d\n", __func__, err);
		return -EINVAL;
	}
	strbuf[sizeof(strbuf) - 1] = '\0';

	index = find_event_id(event_id);
	if (index < 0) {
		pr_info("not find event_id=%u\n", event_id);
		return count;
	}

	scnprintf(payload, sizeof(payload),
		  "NULL$$EventField@@%s$$FieldData@@%u$$detailData@@%s",
		  g_fb_conf[index].fb_field, event_ct, strbuf);
	pr_debug("payload=%s\n", payload);
	oplus_kevent_fb(FB_SENSOR, g_fb_conf[index].fb_event_id, payload);

	return count;
}

static ssize_t test_id_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct sensor_fb_cxt *cxt = dev_get_drvdata(dev);
	u16 adsp_event_counts = 0;
	u16 node_type = 0;
	u16 event_id = 0;
	u16 event_data = 0;
	unsigned long flags;
	int err;

	err = sscanf(buf, "%hu %hu %hu %hu", &node_type, &adsp_event_counts,
		     &event_id, &event_data);
	if (err != 4) {
		pr_err("%s error: err = %d\n", __func__, err);
		return -EINVAL;
	}

	spin_lock_irqsave(&cxt->rw_lock, flags);
	cxt->node_type = node_type;
	cxt->test_event_counts = min_t(u16, adsp_event_counts, EVNET_NUM_MAX);
	memset(&cxt->fb_smem, 0, sizeof(cxt->fb_smem));
	cxt->fb_smem.event[0].event_id = event_id;
	cxt->fb_smem.event[0].count = event_data;
	set_bit(FB_REQ_TEST_NODE, &cxt->pending_reqs);
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	pr_info("%s adsp_value=%u node_type=%u event_id=%u event_data=%u\n",
		__func__, adsp_event_counts, node_type, event_id, event_data);
	set_bit(THREAD_WAKEUP, &cxt->wakeup_flag);
	wake_up(&cxt->wq);

	return count;
}

static ssize_t sensor_list_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct sensor_fb_cxt *cxt = dev_get_drvdata(dev);
	unsigned long flags;
	u32 sensor_list[2];

	spin_lock_irqsave(&cxt->rw_lock, flags);
	sensor_list[0] = cxt->sensor_list[0];
	sensor_list[1] = cxt->sensor_list[1];
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	return sysfs_emit(buf, "phy = 0x%x, virt = 0x%x\n",
			  sensor_list[0], sensor_list[1]);
}

static ssize_t adsp_recv_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	int value = 0;
	int err;

	err = kstrtoint(buf, 0, &value);
	if (err) {
		pr_err("%s error: err = %d\n", __func__, err);
		return err;
	}

	send_uevent_to_fb(value);
	return count;
}

static DEVICE_ATTR_RW(adsp_notify);
static DEVICE_ATTR_WO(adsp_recv);
static DEVICE_ATTR_WO(hal_info);
static DEVICE_ATTR_WO(test_id);
static DEVICE_ATTR_RO(sensor_list);

static struct attribute *sensor_feedback_attributes[] = {
	&dev_attr_adsp_notify.attr,
	&dev_attr_adsp_recv.attr,
	&dev_attr_hal_info.attr,
	&dev_attr_test_id.attr,
	&dev_attr_sensor_list.attr,
	NULL,
};

static const struct attribute_group sensor_feedback_attribute_group = {
	.attrs = sensor_feedback_attributes,
};

/*
 * SM8250 SLPI owns and allocates SMEM_SENSOR_FEEDBACK (128) with
 * EVNET_DATA_LEN=3 (24 B * 109 = 2616 B). Never call qcom_smem_alloc()
 * from HLOS and always bounds-check the returned size.
 */
static int read_data_from_share_mem(struct sensor_fb_cxt *cxt,
				    size_t *out_events)
{
	size_t smem_size = 0;
	size_t copy_size;
	unsigned long flags;
	void *smem_addr;

	*out_events = 0;

	if (!qcom_smem_is_available() ||
	    !qcom_smem_item_is_valid(SMEM_SENSOR_FEEDBACK)) {
		pr_err_ratelimited("SMEM %u unavailable\n",
				   SMEM_SENSOR_FEEDBACK);
		return -ENODEV;
	}

	smem_addr = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_SENSOR_FEEDBACK,
				  &smem_size);
	if (IS_ERR_OR_NULL(smem_addr)) {
		pr_err_ratelimited("unable to acquire SMEM %u entry\n",
				   SMEM_SENSOR_FEEDBACK);
		return IS_ERR(smem_addr) ? PTR_ERR(smem_addr) : -ENOENT;
	}

	if (smem_size < sizeof(struct sns_fb_event)) {
		pr_warn_once("SMEM %u size %zu too small (min %zu)\n",
			     SMEM_SENSOR_FEEDBACK, smem_size,
			     sizeof(struct sns_fb_event));
		return -EINVAL;
	}

	if (smem_size != sizeof(cxt->fb_smem))
		pr_warn_once("SMEM %u size %zu differs from expected %zu\n",
			     SMEM_SENSOR_FEEDBACK, smem_size,
			     sizeof(cxt->fb_smem));

	copy_size = min(smem_size, sizeof(cxt->fb_smem));

	spin_lock_irqsave(&cxt->rw_lock, flags);
	memset(&cxt->fb_smem, 0, sizeof(cxt->fb_smem));
	memcpy(&cxt->fb_smem, smem_addr, copy_size);
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	*out_events = copy_size / sizeof(struct sns_fb_event);
	return 0;
}

static int process_special_event_id(const struct sns_fb_event *ev,
				    struct sensor_fb_cxt *cxt)
{
	unsigned long flags;
	int index;

	if (ev->event_id == ALAILABLE_SENSOR_LIST_ID) {
		spin_lock_irqsave(&cxt->rw_lock, flags);
		cxt->sensor_list[0] = (u32)ev->buff[0];
		cxt->sensor_list[1] = (u32)ev->buff[1];
		spin_unlock_irqrestore(&cxt->rw_lock, flags);
		pr_info("sensor_list virt_sns=0x%x, phy_sns=0x%x\n",
			(u32)ev->buff[0], (u32)ev->buff[1]);
		return 1;
	}

	if (ev->event_id >= POWER_ACCEL_INFO_ID &&
	    ev->event_id <= POWER_WISE_LIGHT_INFO_ID) {
		index = find_event_id(ev->event_id);
		if (index >= 0) {
			pr_info("sensor_power_monitor %s: wakeup_rate:%d\n",
				g_fb_conf[index].fb_field, ev->buff[2]);
			pr_info("sensor_power_monitor %s: proc_type: %s, %s, %s, %s, %s, %s, %s, %s\n",
				g_fb_conf[index].fb_field,
				get_proc_name((ev->buff[0] >> 0) & 0x07),
				get_proc_name((ev->buff[0] >> 3) & 0x07),
				get_proc_name((ev->buff[0] >> 6) & 0x07),
				get_proc_name((ev->buff[0] >> 9) & 0x07),
				get_proc_name((ev->buff[0] >> 12) & 0x07),
				get_proc_name((ev->buff[0] >> 15) & 0x07),
				get_proc_name((ev->buff[0] >> 18) & 0x07),
				get_proc_name((ev->buff[0] >> 21) & 0x07));
			pr_info("sensor_power_monitor %s: delivery_type: %s, %s, %s, %s, %s, %s, %s, %s\n",
				g_fb_conf[index].fb_field,
				get_delivery_name((ev->buff[1] >> 0) & 0x07),
				get_delivery_name((ev->buff[1] >> 3) & 0x07),
				get_delivery_name((ev->buff[1] >> 6) & 0x07),
				get_delivery_name((ev->buff[1] >> 9) & 0x07),
				get_delivery_name((ev->buff[1] >> 12) & 0x07),
				get_delivery_name((ev->buff[1] >> 15) & 0x07),
				get_delivery_name((ev->buff[1] >> 18) & 0x07),
				get_delivery_name((ev->buff[1] >> 21) & 0x07));
			return 1;
		}
	} else if (ev->event_id == POWER_SENSOR_INFO_ID) {
		pr_info("sensor_power_monitor: prox:%d wise:%d als:%d acc:%d gyro:%d mag:%d\n",
			(ev->buff[1] >> 0) & 0x1,
			(ev->buff[1] >> 1) & 0x1,
			(ev->buff[1] >> 2) & 0x1,
			(ev->buff[1] >> 3) & 0x1,
			(ev->buff[1] >> 4) & 0x1,
			(ev->buff[1] >> 5) & 0x1);
		return 1;
	} else if (ev->event_id == POWER_WAKE_UP_RATE_ID) {
		pr_info("sensor_power_monitor: normal_wakeup_rate:%d island_wakeup_rate:%d\n",
			ev->buff[0], ev->buff[1]);
		return 1;
	}

	return 0;
}

static void parse_shr_info(struct sensor_fb_cxt *cxt, size_t max_events)
{
	unsigned char payload[1024];
	unsigned char detail_buff[128];
	size_t limit = min_t(size_t, max_events, EVNET_NUM_MAX);
	size_t i;

	for (i = 0; i < limit; i++) {
		struct sns_fb_event ev;
		unsigned long flags;
		int index;

		spin_lock_irqsave(&cxt->rw_lock, flags);
		ev = cxt->fb_smem.event[i];
		spin_unlock_irqrestore(&cxt->rw_lock, flags);

		index = find_event_id(ev.event_id);
		if (index < 0) {
			pr_debug("not find event_id=%u idx=%zu\n",
				 ev.event_id, i);
			continue;
		}

		if (process_special_event_id(&ev, cxt))
			continue;

		scnprintf(detail_buff, sizeof(detail_buff), "%d %d %d",
			  ev.buff[0], ev.buff[1], ev.buff[2]);
		scnprintf(payload, sizeof(payload),
			  "NULL$$EventField@@%s$$FieldData@@%u$$detailData@@%s$$SensorName@@0x%x",
			  g_fb_conf[index].fb_field, ev.count,
			  detail_buff, ev.name);
		pr_debug("payload=%s\n", payload);
		oplus_kevent_fb(FB_SENSOR, g_fb_conf[index].fb_event_id,
				payload);
	}
}

static int sensor_report_thread(void *arg)
{
	struct sensor_fb_cxt *cxt = arg;

	while (!kthread_should_stop()) {
		unsigned long flags;
		unsigned long reqs;
		u16 adsp_counts;
		u16 test_counts;

		wait_event_interruptible(cxt->wq,
					 test_bit(THREAD_WAKEUP, &cxt->wakeup_flag) ||
					 kthread_should_stop());
		if (kthread_should_stop())
			break;

		clear_bit(THREAD_WAKEUP, &cxt->wakeup_flag);
		set_bit(THREAD_SLEEP, &cxt->wakeup_flag);

		spin_lock_irqsave(&cxt->rw_lock, flags);
		reqs = xchg(&cxt->pending_reqs, 0);
		adsp_counts = cxt->adsp_event_counts;
		test_counts = cxt->test_event_counts;
		spin_unlock_irqrestore(&cxt->rw_lock, flags);

		if (test_bit(FB_REQ_SLEEP_SUSPEND, &reqs))
			read_subsystem_sleep_time(cxt->subsystem_desc, 0);

		if (test_bit(FB_REQ_SLEEP_RESUME, &reqs)) {
			read_subsystem_sleep_time(cxt->subsystem_desc, 1);
			cal_subsystem_sleep_ratio(cxt->subsystem_desc);
		}

		if (test_bit(FB_REQ_SMEM_READ, &reqs)) {
			size_t avail = 0;

			if (read_data_from_share_mem(cxt, &avail) == 0) {
				size_t n = min_t(size_t, adsp_counts, avail);

				parse_shr_info(cxt, n);
			}
			spin_lock_irqsave(&cxt->rw_lock, flags);
			memset(&cxt->fb_smem, 0, sizeof(cxt->fb_smem));
			cxt->adsp_event_counts = 0;
			spin_unlock_irqrestore(&cxt->rw_lock, flags);
		}

		if (test_bit(FB_REQ_TEST_NODE, &reqs)) {
			parse_shr_info(cxt, test_counts);
			spin_lock_irqsave(&cxt->rw_lock, flags);
			memset(&cxt->fb_smem, 0, sizeof(cxt->fb_smem));
			cxt->test_event_counts = 0;
			spin_unlock_irqrestore(&cxt->rw_lock, flags);
		}
	}

	return 0;
}

static ssize_t sensor_list_read_proc(struct file *file, char __user *buf,
				     size_t count, loff_t *off)
{
	struct sensor_fb_cxt *cxt = pde_data(file_inode(file));
	unsigned long flags;
	u32 sensor_list[2];
	char page[128];
	int len;

	if (!cxt)
		return -ENODEV;

	spin_lock_irqsave(&cxt->rw_lock, flags);
	sensor_list[0] = cxt->sensor_list[0];
	sensor_list[1] = cxt->sensor_list[1];
	spin_unlock_irqrestore(&cxt->rw_lock, flags);

	len = scnprintf(page, sizeof(page), "phy = 0x%x, virt = 0x%x\n",
			sensor_list[0], sensor_list[1]);
	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops sensor_list_fops = {
	.proc_read = sensor_list_read_proc,
	.proc_lseek = default_llseek,
};

static int sensor_fb_ofp_notifier(struct notifier_block *nb,
				  unsigned long event, void *data)
{
	struct sensor_fb_cxt *cxt = container_of(nb, struct sensor_fb_cxt,
						 fb_notif);
	unsigned long flags;

	switch (event) {
	case SM8250_OFP_SCR_ON:
		spin_lock_irqsave(&cxt->rw_lock, flags);
		cxt->node_type = 2;
		sensor_fb_queue_req(cxt, FB_REQ_SLEEP_RESUME);
		spin_unlock_irqrestore(&cxt->rw_lock, flags);
		break;
	case SM8250_OFP_SCR_OFF:
		spin_lock_irqsave(&cxt->rw_lock, flags);
		cxt->node_type = 3;
		sensor_fb_queue_req(cxt, FB_REQ_SLEEP_SUSPEND);
		spin_unlock_irqrestore(&cxt->rw_lock, flags);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static int create_sensor_node(struct sensor_fb_cxt *cxt)
{
	struct proc_dir_entry *pentry;
	int err;

	err = sysfs_create_group(&cxt->sensor_fb_dev->dev.kobj,
				 &sensor_feedback_attribute_group);
	if (err) {
		pr_err("unable to create sysfs group: %d\n", err);
		return err;
	}
	kobject_uevent(&cxt->sensor_fb_dev->dev.kobj, KOBJ_ADD);

	cxt->proc_sns = proc_mkdir("sns_debug", NULL);
	if (!cxt->proc_sns) {
		pr_err("can't create sns_debug proc\n");
		err = -ENOMEM;
		goto err_sysfs;
	}

	pentry = proc_create_data("sensor_list", 0444, cxt->proc_sns,
				  &sensor_list_fops, cxt);
	if (!pentry) {
		pr_err("create sensor_list proc failed\n");
		err = -ENOMEM;
		goto err_proc;
	}

	return 0;

err_proc:
	proc_remove(cxt->proc_sns);
	cxt->proc_sns = NULL;
err_sysfs:
	sysfs_remove_group(&cxt->sensor_fb_dev->dev.kobj,
			   &sensor_feedback_attribute_group);
	return err;
}

static void destroy_sensor_node(struct sensor_fb_cxt *cxt)
{
	proc_remove(cxt->proc_sns);
	cxt->proc_sns = NULL;
	sysfs_remove_group(&cxt->sensor_fb_dev->dev.kobj,
			   &sensor_feedback_attribute_group);
}

static int sensor_feedback_probe(struct platform_device *pdev)
{
	struct sensor_fb_cxt *cxt;
	int err;

	cxt = kzalloc(sizeof(*cxt), GFP_KERNEL);
	if (!cxt)
		return -ENOMEM;

	cxt->sensor_fb_dev = pdev;
	spin_lock_init(&cxt->rw_lock);
	init_waitqueue_head(&cxt->wq);
	set_bit(THREAD_SLEEP, &cxt->wakeup_flag);
	subsystem_desc_init(cxt->subsystem_desc);
	platform_set_drvdata(pdev, cxt);

	err = create_sensor_node(cxt);
	if (err)
		goto err_free;

	cxt->report_task = kthread_create(sensor_report_thread, cxt,
					  "sensor_feedback_task");
	if (IS_ERR(cxt->report_task)) {
		err = PTR_ERR(cxt->report_task);
		cxt->report_task = NULL;
		pr_err("kthread_create failed: %d\n", err);
		goto err_node;
	}
	wake_up_process(cxt->report_task);

	cxt->fb_notif.notifier_call = sensor_fb_ofp_notifier;
	err = sm8250_ofp_register_client(&cxt->fb_notif);
	if (err)
		pr_warn("sm8250_ofp_register_client failed: %d\n", err);
	else
		cxt->ofp_registered = true;

	mutex_lock(&fb_cxt_lock);
	g_sensor_fb_cxt = cxt;
	mutex_unlock(&fb_cxt_lock);

	pr_info("sensor_feedback probe success\n");
	return 0;

err_node:
	destroy_sensor_node(cxt);
err_free:
	kfree(cxt);
	return err;
}

static void sensor_feedback_remove(struct platform_device *pdev)
{
	struct sensor_fb_cxt *cxt = platform_get_drvdata(pdev);

	if (!cxt)
		return;

	mutex_lock(&fb_cxt_lock);
	if (g_sensor_fb_cxt == cxt)
		g_sensor_fb_cxt = NULL;
	mutex_unlock(&fb_cxt_lock);

	if (cxt->ofp_registered) {
		sm8250_ofp_unregister_client(&cxt->fb_notif);
		cxt->ofp_registered = false;
	}

	if (cxt->report_task) {
		kthread_stop(cxt->report_task);
		cxt->report_task = NULL;
	}

	destroy_sensor_node(cxt);
	kfree(cxt);
}

static const struct of_device_id sensor_feedback_of_match[] = {
	{ .compatible = "oplus,sensor-feedback" },
	{ }
};
MODULE_DEVICE_TABLE(of, sensor_feedback_of_match);

static struct platform_driver sensor_feedback_driver = {
	.probe = sensor_feedback_probe,
	.remove = sensor_feedback_remove,
	.driver = {
		.name = "sensor_feedback",
		.of_match_table = sensor_feedback_of_match,
	},
};

module_platform_driver(sensor_feedback_driver);

MODULE_AUTHOR("JangHua.Tang");
MODULE_DESCRIPTION("OPLUS SM8250 sensor feedback driver");
MODULE_LICENSE("GPL");
