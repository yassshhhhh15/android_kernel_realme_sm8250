// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "theia_kevent: " fmt

#include <linux/genetlink.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>

#include "theia_kevent_kernel.h"

static u32 theia_kevent_pid;
static DEFINE_MUTEX(theia_kevent_mutex);

static const struct nla_policy theia_genl_policy[THEIA_ATTR_TYPE_MAX + 1] = {
	[THEIA_ATTR_TYPE_COMMON_STRING] = {
		.type = NLA_BINARY,
		.len = MAX_PAYLOAD_DATASIZE,
	},
	[THEIA_ATTR_TYPE_DCS_MSG] = {
		.type = NLA_BINARY,
		.len = MAX_PAYLOAD_DATASIZE,
	},
	[THEIA_ATTR_TYPE_SEND_EVENT] = {
		.type = NLA_BINARY,
		.len = MAX_PAYLOAD_DATASIZE,
	},
};

static int theia_kevent_receive_from_user(struct sk_buff *skb,
					  struct genl_info *info)
{
	struct nlattr *nla = NULL;
	char buf[sizeof(THEIA_KEVENT_MODULE) + 1];
	int len;
	int attr;

	if (!info || !info->attrs)
		return -EINVAL;

	for (attr = THEIA_ATTR_TYPE_COMMON_STRING;
	     attr <= THEIA_ATTR_TYPE_MAX; attr++) {
		if (info->attrs[attr]) {
			nla = info->attrs[attr];
			break;
		}
	}

	if (!nla)
		return -EINVAL;

	len = nla_len(nla);
	if (len <= 0 || len >= sizeof(buf))
		return -EINVAL;

	memcpy(buf, nla_data(nla), len);
	buf[len] = '\0';

	if (!strcmp(buf, THEIA_KEVENT_MODULE)) {
		mutex_lock(&theia_kevent_mutex);
		theia_kevent_pid = info->snd_portid;
		mutex_unlock(&theia_kevent_mutex);
		pr_info("registered daemon portid=%u\n", info->snd_portid);
	}

	return THEIA_OK;
}

static const struct genl_ops theia_genl_ops[] = {
	{
		.cmd = THEIA_CMD_DOWNLINK,
		.flags = GENL_ADMIN_PERM,
		.doit = theia_kevent_receive_from_user,
	},
};

static struct genl_family theia_genl_family = {
	.hdrsize = 0,
	.name = THEIA_FAMILY_NAME,
	.version = THEIA_FAMILY_VERSION,
	.maxattr = THEIA_ATTR_TYPE_MAX,
	.policy = theia_genl_policy,
	.module = THIS_MODULE,
	.ops = theia_genl_ops,
	.n_ops = ARRAY_SIZE(theia_genl_ops),
	.resv_start_op = __THEIA_CMD_MAX,
};

static int theia_kevent_send_to_user_locked(
	const struct theia_kevent_packet *userinfo,
	enum theia_attr_type type)
{
	struct sk_buff *skb;
	size_t payload_size;
	size_t size;
	void *head;
	int ret;

	if (!theia_kevent_pid)
		return -ENOTCONN;

	if (userinfo->len >= MAX_PAYLOAD_DATASIZE)
		return -EMSGSIZE;

	payload_size = sizeof(*userinfo) + userinfo->len;
	size = nla_total_size(payload_size);
	skb = genlmsg_new(size, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, theia_kevent_pid, 0, &theia_genl_family, 0,
			   THEIA_CMD_UPLINK);
	if (!head) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	ret = nla_put(skb, type, payload_size, userinfo);
	if (ret) {
		kfree_skb(skb);
		return ret;
	}

	genlmsg_end(skb, head);

	ret = genlmsg_unicast(&init_net, skb, theia_kevent_pid);
	if (ret < 0)
		pr_debug("genlmsg_unicast failed: %d (pid=%u)\n",
			 ret, theia_kevent_pid);

	return ret;
}

void SendTheiaKevent(int type, const char *log_tag, const char *event_id,
		     const char *payload)
{
	struct theia_kevent_packet *pkt;
	size_t len, size;
	int ret;

	if (!log_tag || !event_id || !payload)
		return;

	if (type <= THEIA_ATTR_TYPE_UNDEFINED || type > THEIA_ATTR_TYPE_MAX)
		return;

	len = strnlen(payload, MAX_PAYLOAD_DATASIZE);
	if (len >= MAX_PAYLOAD_DATASIZE)
		len = MAX_PAYLOAD_DATASIZE - 1;

	size = sizeof(*pkt) + len + 1;
	pkt = kzalloc(size, GFP_KERNEL);
	if (!pkt)
		return;

	pkt->type = type;
	strscpy(pkt->tag, log_tag, sizeof(pkt->tag));
	strscpy(pkt->event_id, event_id, sizeof(pkt->event_id));
	pkt->len = len + 1;
	memcpy(pkt->data, payload, len);
	pkt->data[len] = '\0';

	mutex_lock(&theia_kevent_mutex);
	ret = theia_kevent_send_to_user_locked(pkt, type);
	mutex_unlock(&theia_kevent_mutex);

	if (ret && ret != -ENOTCONN)
		pr_debug("%s failed: %d\n", __func__, ret);

	kfree(pkt);
}

void SendDcsTheiaKevent(const char *log_tag, const char *event_id,
			const char *logmap)
{
	SendTheiaKevent(THEIA_ATTR_TYPE_DCS_MSG, log_tag, event_id, logmap);
}

int theia_kevent_module_init(void)
{
	int ret;

	ret = genl_register_family(&theia_genl_family);
	if (ret) {
		pr_err("genl_register_family failed: %d\n", ret);
		return ret;
	}

	pr_info("genl family '%s' registered\n", THEIA_FAMILY_NAME);
	return 0;
}

void theia_kevent_module_exit(void)
{
	genl_unregister_family(&theia_genl_family);
	mutex_lock(&theia_kevent_mutex);
	theia_kevent_pid = 0;
	mutex_unlock(&theia_kevent_mutex);
}
