/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SA_UX_H
#define _OPLUS_SA_UX_H

#include <linux/errno.h>
#include <linux/types.h>

#define SA_UX_LIGHT			(1U << 0)
#define SA_UX_HEAVY			(1U << 1)
#define SA_UX_ANIMATOR			(1U << 2)
#define SA_UX_LISTPICK			(1U << 3)
#define SA_UX_TYPE_MASK			(SA_UX_LIGHT | SA_UX_HEAVY | \
					 SA_UX_ANIMATOR | SA_UX_LISTPICK)
#define SA_UX_APP_SHIFT			10
#define SA_UX_APP_MASK			(SA_UX_TYPE_MASK << SA_UX_APP_SHIFT)
#define SA_UX_SET			(1U << 7)
#define SA_UX_RESET			(1U << 8)
#define SA_UX_SET_PRIORITY		(1U << 9)
#define SA_UX_OPERATION_MASK		(SA_UX_SET | SA_UX_RESET | \
					 SA_UX_SET_PRIORITY)
#define SA_UX_PRIORITY_MASK		(0x7fU << 24)
#define SA_UX_USER_MASK			(SA_UX_TYPE_MASK | \
					 SA_UX_OPERATION_MASK | \
					 SA_UX_PRIORITY_MASK)

/*
 * Store app hints separately even when a legacy caller supplies low bits.
 * Priority belongs to the system lane. Keep the sign bit clear because
 * ioctl returns the combined state directly.
 */
static inline int sa_ux_update(u32 old, u32 value, bool app, u32 *next)
{
	u32 mask = app ? SA_UX_APP_MASK : SA_UX_TYPE_MASK;
	u32 types = value & SA_UX_TYPE_MASK;
	u32 updated = old;

	if ((value & SA_UX_SET) && (value & SA_UX_RESET))
		return -EINVAL;

	if (app) {
		if (value & ~(SA_UX_TYPE_MASK | SA_UX_APP_MASK |
			      SA_UX_SET | SA_UX_RESET))
			return -EPERM;
		if (types && (value & SA_UX_APP_MASK))
			return -EINVAL;
		types = types ? types << SA_UX_APP_SHIFT : value & SA_UX_APP_MASK;
	} else if (value & ~SA_UX_USER_MASK) {
		return -EINVAL;
	}

	if (value & SA_UX_SET_PRIORITY) {
		updated &= ~SA_UX_PRIORITY_MASK;
		updated |= value & SA_UX_PRIORITY_MASK;
	} else if (value & SA_UX_PRIORITY_MASK) {
		return -EINVAL;
	}

	if (value & SA_UX_RESET) {
		updated = (updated & ~mask) | types;
	} else if (value & SA_UX_SET) {
		updated = types ? updated | types : updated & ~mask;
	} else if (value & SA_UX_SET_PRIORITY) {
		if (!(old & SA_UX_TYPE_MASK))
			return -EINVAL;
	} else {
		updated &= ~(types ? types : mask);
	}

	*next = updated;
	return 0;
}

#endif /* _OPLUS_SA_UX_H */
