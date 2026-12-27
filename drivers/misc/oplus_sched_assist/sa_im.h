/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SA_IM_H
#define _OPLUS_SA_IM_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/types.h>

/* ColorOS defines IDs 1..19. Zero is NONE and 64 is the clear offset. */
#define SA_IM_LAST	19
#define SA_IM_CLEAR	64

/* Keep untrusted app labels separate from system labels in the high word. */
static inline int sa_im_update(u64 old, bool app, u32 flag, u64 *next)
{
	u32 index = flag >= SA_IM_CLEAR ? flag - SA_IM_CLEAR : flag;
	u64 bit;

	if (!index || index > SA_IM_LAST)
		return -EINVAL;
	bit = BIT_ULL(index + (app ? 32 : 0));
	*next = flag >= SA_IM_CLEAR ? old & ~bit : old | bit;
	return 0;
}

#endif /* _OPLUS_SA_IM_H */
