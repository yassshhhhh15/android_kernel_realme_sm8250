/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SM8250_BTPOWER_H
#define _LINUX_SM8250_BTPOWER_H

struct device;

#if IS_ENABLED(CONFIG_SM8250_BTPOWER)
int btpower_register_slimdev(struct device *dev);
int btpower_get_chipset_version(void);
#else
static inline int btpower_register_slimdev(struct device *dev)
{
	return -ENODEV;
}

static inline int btpower_get_chipset_version(void)
{
	return 0;
}
#endif

#endif /* _LINUX_SM8250_BTPOWER_H */
