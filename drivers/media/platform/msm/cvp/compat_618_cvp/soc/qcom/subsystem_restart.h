#ifndef _CVP_COMPAT_618_SSR_H_
#define _CVP_COMPAT_618_SSR_H_

#include <linux/notifier.h>

static inline void *subsystem_get_with_fwname(const char *name, const char *fw_name)
{
	return NULL;
}

static inline void subsystem_put(void *subsystem)
{
}

#endif
