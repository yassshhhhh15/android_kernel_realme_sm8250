// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2030 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "theia_send_event: " fmt

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <soc/oplus/dfr/theia_send_event.h>
#include "powerkey_monitor.h"
#include "theia_kevent_kernel.h"

struct theia_send_kevent {
	struct work_struct work;
	THEIA_EVENT_ID id;
	unsigned int log_info;
	char *extra_info;
};

#define EVENT_BUF_LEN		256
#define THEIA_SEND_EVENT_TAG	"CriticalLog"
#define THEIA_SEND_EVENT_ID	"Theia"

static struct workqueue_struct *theia_send_wq;

void theia_send_event(THEIA_EVENT_ID id, unsigned int log_info,
		      pid_t pid, const char *extra_info)
{
	char event_buf[EVENT_BUF_LEN];

	pr_debug("event=0x%x loginfo=0x%x pid=%d\n", id, log_info, pid);
	scnprintf(event_buf, sizeof(event_buf),
		  "event_id: %d. loginfo: %u. pid: %d. extrainfo: %s",
		  id, log_info, pid, extra_info ? extra_info : "null");

	SendTheiaKevent(THEIA_ATTR_TYPE_SEND_EVENT, THEIA_SEND_EVENT_TAG,
			THEIA_SEND_EVENT_ID, event_buf);
}
EXPORT_SYMBOL_GPL(theia_send_event);

static void theia_kevent_callback(struct work_struct *work)
{
	struct theia_send_kevent *kevent =
		container_of(work, struct theia_send_kevent, work);

	theia_send_event(kevent->id, kevent->log_info, 0, kevent->extra_info);
	kfree(kevent->extra_info);
	kfree(kevent);
}

int theia_send_event_atomic(THEIA_EVENT_ID id, unsigned int log_info,
			    const char *extra_info)
{
	struct theia_send_kevent *kevent;
	const char *msg = extra_info ? extra_info : "null";

	if (!theia_send_wq)
		return -ENODEV;

	kevent = kzalloc(sizeof(*kevent), GFP_ATOMIC);
	if (!kevent)
		return -ENOMEM;

	kevent->extra_info = kstrdup(msg, GFP_ATOMIC);
	if (!kevent->extra_info) {
		kfree(kevent);
		return -ENOMEM;
	}

	kevent->id = id;
	kevent->log_info = log_info;
	INIT_WORK(&kevent->work, theia_kevent_callback);
	if (!queue_work(theia_send_wq, &kevent->work)) {
		kfree(kevent->extra_info);
		kfree(kevent);
		return -EBUSY;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(theia_send_event_atomic);

int theia_send_event_init(void)
{
	theia_send_wq = alloc_ordered_workqueue("theia_send_wq", 0);
	if (!theia_send_wq) {
		pr_err("failed to allocate theia_send_wq\n");
		return -ENOMEM;
	}
	return 0;
}

void theia_send_event_exit(void)
{
	if (theia_send_wq) {
		flush_workqueue(theia_send_wq);
		destroy_workqueue(theia_send_wq);
		theia_send_wq = NULL;
	}
}
