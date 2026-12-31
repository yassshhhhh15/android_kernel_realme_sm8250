/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_USB_FSA4480_H
#define __LINUX_USB_FSA4480_H

#include <linux/notifier.h>

/* The event is 1 if an analog audio adapter is plugged in and 0 if it is removed */
#if IS_REACHABLE(CONFIG_TYPEC_MUX_FSA4480)
int fsa4480_register_audio_notifier(struct notifier_block *nb);
void fsa4480_unregister_audio_notifier(struct notifier_block *nb);
#else
static inline int fsa4480_register_audio_notifier(struct notifier_block *nb)
{
	return 0;
}

static inline void fsa4480_unregister_audio_notifier(struct notifier_block *nb)
{
}
#endif

#endif /* __LINUX_USB_FSA4480_H */
