/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_INPUT_FT3658U_H
#define _LINUX_INPUT_FT3658U_H

#if IS_REACHABLE(CONFIG_TOUCHSCREEN_EDT_FT5X06)
/* Called by the panel driver after power on and before power off */
void ft3658u_panel_notify(bool on);
/* Called by the audio codec if a wired headset is plugged or removed */
void ft3658u_headset_notify(bool plugged);
#else
static inline void ft3658u_panel_notify(bool on)
{
}

static inline void ft3658u_headset_notify(bool plugged)
{
}
#endif

#endif
