/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * oplus_mm_kevent.h - for kevent action upload to user layer
 */
#ifndef _OPLUS_MM_KEVENT_
#define _OPLUS_MM_KEVENT_

#include <linux/types.h>

#define MAX_PAYLOAD_TAG			128
#define MAX_PAYLOAD_EVENTID		128
#define MAX_PAYLOAD_DATASIZE		512

#define MM_KEVENT_MODULE_SIZE_MAX	16
#define MM_KEVENT_MODULE_LEN_MAX	64

#define MM_KEVENT_BAD_VALUE		(-1)
#define MM_KEVENT_NO_ERROR		0

#define OPLUS_NETLINK_MM_DBG_LV1	0x1
#define OPLUS_NETLINK_MM_DBG_LV2	0x2

#define DP_FB_EVENT			"mm_kevent_dp"
#define ATLAS_FB_EVENT			"mm_kevent_atlas"

enum mm_kevent_type {
	MM_KEVENT_NOME = 0x0,
	MM_KEVENT_CONNECT,
};

struct mm_kevent_module {
	u32 pid;
	char modl[MM_KEVENT_MODULE_LEN_MAX];
};

typedef void (*mm_kevent_recv_user_func)(int type, int flags, char *data);

struct mm_kevent_packet {
	int type;				/* 0:warning, 1:error, 2:hw error */
	char tag[MAX_PAYLOAD_TAG];		/* logTag */
	char event_id[MAX_PAYLOAD_EVENTID];	/* eventID */
	size_t len;				/* Length of packet data */
	unsigned char data[];			/* Optional packet data */
} __packed;

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_MM_FEEDBACK)
int mm_fb_kevent_send_to_user(struct mm_kevent_packet *userinfo);
void mm_fb_kevent_set_recv_user(mm_kevent_recv_user_func recv_func);
#else
static inline int mm_fb_kevent_send_to_user(struct mm_kevent_packet *userinfo)
{
	return 0;
}

static inline void mm_fb_kevent_set_recv_user(mm_kevent_recv_user_func recv_func)
{
}
#endif

#endif /* _OPLUS_MM_KEVENT_ */
