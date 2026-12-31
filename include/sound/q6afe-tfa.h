/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOUND_Q6AFE_TFA_H__
#define __SOUND_Q6AFE_TFA_H__

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_REACHABLE(CONFIG_SND_SOC_QDSP6_AFE)
int q6afe_tfa_send_config(const void *data, size_t size);
#else
static inline int q6afe_tfa_send_config(const void *data, size_t size)
{
	return -ENODEV;
}
#endif

#endif
