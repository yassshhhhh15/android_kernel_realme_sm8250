// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal stub hooks for Oplus TFA98xx-v6 SmartPA feedback/info callbacks
 * when CONFIG_OPLUS_FEATURE_MM_FEEDBACK / OPLUS_FEATURE_TFA98XX_VI_FEEDBACK
 * vendor modules are absent on SM8250 Linux 6.18.
 */

#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/of.h>

struct tfa98xx;

void oplus_tfa98xx_feedback_init(struct tfa98xx *tfa98xx,
				 struct mutex *lock, int count)
{
}

void oplus_tfa98xx_check_reg(struct tfa98xx *tfa98xx)
{
}

void oplus_tfa98xx_queue_check_work(struct tfa98xx *tfa98xx)
{
}

void oplus_tfa98xx_exit_check_work(struct tfa98xx *tfa98xx)
{
}

void oplus_tfa98xx_get_dt(struct tfa98xx *tfa98xx, struct device_node *np)
{
}

void oplus_tfa98xx_record_r0_cal(int r0_cal, int dev_idx)
{
}

void set_smartpa_info(int pa_id, int mi2s_id)
{
}
