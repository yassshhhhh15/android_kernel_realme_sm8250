// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#include "internal.h"
#include <linux/notifier.h>
#include <linux/sched.h>
#if IS_ENABLED(CONFIG_DRM_OPLUS_DISPLAY_OFP)
#include <linux/sm8250_oplus_ofp.h>
#endif

atomic_t display_off = ATOMIC_LONG_INIT(0);

static void set_display_off(bool set)
{
	atomic_set(&display_off, set ? 1 : 0);
}

#if IS_ENABLED(CONFIG_DRM_OPLUS_DISPLAY_OFP)
static struct notifier_block ofp_notif;
static bool ofp_notif_registered;

static int hybridswap_ofp_notifier_cb(struct notifier_block *nb,
				      unsigned long event, void *data)
{
	switch (event) {
	case SM8250_OFP_SCR_OFF:
		set_display_off(true);
		break;
	case SM8250_OFP_SCR_ON:
		set_display_off(false);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}
#endif

void register_panel_event_notifier(void)
{
#if IS_ENABLED(CONFIG_DRM_OPLUS_DISPLAY_OFP)
	if (ofp_notif_registered)
		return;
	ofp_notif.notifier_call = hybridswap_ofp_notifier_cb;
	if (sm8250_ofp_register_client(&ofp_notif))
		log_err("sm8250_ofp_register_client failed\n");
	else
		ofp_notif_registered = true;
#endif
}

void unregister_panel_event_notifier(void)
{
#if IS_ENABLED(CONFIG_DRM_OPLUS_DISPLAY_OFP)
	if (ofp_notif_registered) {
		sm8250_ofp_unregister_client(&ofp_notif);
		ofp_notif_registered = false;
	}
#endif
}
