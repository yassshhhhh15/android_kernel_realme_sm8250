/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2025-2026 Oplus. All rights reserved.
 */

#ifndef _OPLUS_LOCK_BOOST_H_
#define _OPLUS_LOCK_BOOST_H_

int register_lock_boost_vendor_hooks(void);
void unregister_lock_boost_vendor_hooks(void);
void lock_boost_cancel_all_timers(void);

#endif /* _OPLUS_LOCK_BOOST_H_ */
