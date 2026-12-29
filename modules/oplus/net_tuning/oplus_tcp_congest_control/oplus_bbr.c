// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>

#include "oplus_win_minmax.h"
#include "oplus_bbr.h"

int oplus_bbr_register(void)
{
	return 0;
}
EXPORT_SYMBOL(oplus_bbr_register);

void oplus_bbr_unregister(void)
{
}
EXPORT_SYMBOL(oplus_bbr_unregister);
