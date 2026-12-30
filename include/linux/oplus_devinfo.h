/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OPLUS_DEVINFO_H
#define _LINUX_OPLUS_DEVINFO_H

#include <linux/stddef.h>

struct proc_dir_entry;

#if IS_ENABLED(CONFIG_OPLUS_MANIFEST)
struct proc_dir_entry *oplus_devinfo_get_dir(void);
#else
static inline struct proc_dir_entry *oplus_devinfo_get_dir(void)
{
	return NULL;
}
#endif

#endif /* _LINUX_OPLUS_DEVINFO_H */
