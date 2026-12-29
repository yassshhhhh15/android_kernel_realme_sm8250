// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) "mm_kevent: " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include "oplus_mm_kevent.h"
#include "oplus_mm_fb_netlink.h"

static struct mm_kevent_module mm_modules[MM_KEVENT_MODULE_SIZE_MAX];
static bool mm_kevent_init_flag;
static DEFINE_SPINLOCK(mm_slock);
static mm_kevent_recv_user_func mm_fb_kevent_recv_fb;

static void mm_fb_kevent_add_module(u32 pid, const char *module)
{
	int i;
	size_t len;

	if (!module)
		return;

	len = strlen(module);
	if (len >= MM_KEVENT_MODULE_LEN_MAX) {
		pr_err("module len %zu exceeds %d\n", len, MM_KEVENT_MODULE_LEN_MAX);
		return;
	}

	spin_lock(&mm_slock);
	for (i = 0; i < MM_KEVENT_MODULE_SIZE_MAX; i++) {
		if (!mm_modules[i].pid || !strcmp(mm_modules[i].modl, module)) {
			mm_modules[i].pid = pid;
			strscpy(mm_modules[i].modl, module, sizeof(mm_modules[i].modl));
			break;
		}
	}
	spin_unlock(&mm_slock);
}

static int mm_fb_kevent_get_pid(const char *module)
{
	int i;
	int pid = MM_KEVENT_BAD_VALUE;

	if (!module)
		return MM_KEVENT_BAD_VALUE;

	spin_lock(&mm_slock);
	for (i = 0; i < MM_KEVENT_MODULE_SIZE_MAX; i++) {
		if (mm_modules[i].pid && !strcmp(mm_modules[i].modl, module)) {
			pid = mm_modules[i].pid;
			break;
		}
	}
	spin_unlock(&mm_slock);

	return pid;
}

static int mm_fb_kevent_send_module(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *na;
	char module_name[MM_KEVENT_MODULE_LEN_MAX];
	ssize_t len;
	u32 pid;

	if (!READ_ONCE(mm_kevent_init_flag)) {
		pr_err("%s: not initialized\n", __func__);
		return -ENODEV;
	}

	na = info->attrs[MM_FB_CMD_ATTR_MSG];
	if (!na)
		return -EINVAL;

	len = nla_strscpy(module_name, na, sizeof(module_name));
	if (len < 0) {
		pr_err("module name too long\n");
		return -EINVAL;
	}

	pid = nlmsg_hdr(skb)->nlmsg_pid;
	pr_info("pid %u, module: %s\n", pid, module_name);
	mm_fb_kevent_add_module(pid, module_name);

	return 0;
}

void mm_fb_kevent_set_recv_user(mm_kevent_recv_user_func recv_func)
{
	WRITE_ONCE(mm_fb_kevent_recv_fb, recv_func);
}
EXPORT_SYMBOL(mm_fb_kevent_set_recv_user);

static int mm_fb_kevent_test_upload(struct sk_buff *skb, struct genl_info *info)
{
	mm_kevent_recv_user_func recv_func;
	struct nlattr *na;
	char *msg;
	ssize_t len;

	if (!READ_ONCE(mm_kevent_init_flag)) {
		pr_err("%s: not initialized\n", __func__);
		return -ENODEV;
	}

	na = info->attrs[MM_FB_CMD_ATTR_MSG];
	if (!na)
		return -EINVAL;

	if (nla_len(na) <= 0 || nla_len(na) > OPLUS_MM_MSG_TO_KERNEL_BUF_LEN) {
		pr_err("message len %d out of range\n", nla_len(na));
		return -EINVAL;
	}

	msg = kmalloc(OPLUS_MM_MSG_TO_KERNEL_BUF_LEN + 1, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	len = nla_strscpy(msg, na, OPLUS_MM_MSG_TO_KERNEL_BUF_LEN + 1);
	if (len < 0) {
		kfree(msg);
		return -EINVAL;
	}

	pr_info("test upload len=%zd, data=%s\n", len, msg);

	recv_func = READ_ONCE(mm_fb_kevent_recv_fb);
	if (recv_func)
		recv_func(0, OPLUS_NETLINK_MM_DBG_LV2, msg);

	kfree(msg);
	return 0;
}

#define MM_FB_FAMILY_VERSION	1
#define MM_FB_FAMILY		"mm_fb"

static const struct nla_policy mm_fb_genl_policy[MM_FB_CMD_ATTR_MAX + 1] = {
	[MM_FB_CMD_ATTR_MSG] = { .type = NLA_NUL_STRING },
	[MM_FB_CMD_ATTR_OPT] = { .type = NLA_U32 },
};

static const struct genl_ops mm_fb_genl_ops[] = {
	{
		.cmd	= MM_FB_CMD_GENL_SEND_MODULE,
		.doit	= mm_fb_kevent_send_module,
		.policy	= mm_fb_genl_policy,
	},
	{
		.cmd	= MM_FB_CMD_GENL_TEST_UPLOAD,
		.doit	= mm_fb_kevent_test_upload,
		.policy	= mm_fb_genl_policy,
	},
};

static struct genl_family mm_fb_genl_family __ro_after_init = {
	.hdrsize	= 0,
	.name		= MM_FB_FAMILY,
	.version	= MM_FB_FAMILY_VERSION,
	.maxattr	= MM_FB_CMD_ATTR_MAX,
	.resv_start_op	= MM_FB_CMD_GENL_TEST_UPLOAD + 1,
	.module		= THIS_MODULE,
	.policy		= mm_fb_genl_policy,
	.ops		= mm_fb_genl_ops,
	.n_ops		= ARRAY_SIZE(mm_fb_genl_ops),
};

static inline int genl_msg_prepare_usr_msg(unsigned char cmd, size_t size,
					   u32 pid, struct sk_buff **skbp)
{
	struct sk_buff *skb;
	void *head;

	skb = genlmsg_new(size, GFP_KERNEL);
	if (!skb) {
		pr_err("genlmsg_new failed\n");
		return -ENOMEM;
	}

	head = genlmsg_put(skb, pid, 0, &mm_fb_genl_family, 0, cmd);
	if (!head) {
		pr_err("genlmsg_put failed\n");
		nlmsg_free(skb);
		return -ENOMEM;
	}

	*skbp = skb;
	return 0;
}

static inline int genl_msg_mk_usr_msg(struct sk_buff *skb, int type,
				      const void *data, int len)
{
	return nla_put(skb, type, len, data);
}

int mm_fb_kevent_send_to_user(struct mm_kevent_packet *userinfo)
{
	struct sk_buff *skbuff = NULL;
	void *head;
	size_t payload_size;
	size_t size_use;
	int pid;
	int ret;

	if (!READ_ONCE(mm_kevent_init_flag)) {
		pr_err("%s: not initialized\n", __func__);
		return MM_KEVENT_BAD_VALUE;
	}

	if (!userinfo)
		return MM_KEVENT_BAD_VALUE;

	if (userinfo->len >= MAX_PAYLOAD_DATASIZE) {
		pr_err("payload_length out of range\n");
		return MM_KEVENT_BAD_VALUE;
	}

	pid = mm_fb_kevent_get_pid(userinfo->tag);
	if (pid == MM_KEVENT_BAD_VALUE) {
		pr_debug("tag=%s has no registered pid\n", userinfo->tag);
		return MM_KEVENT_BAD_VALUE;
	}

	payload_size = sizeof(struct mm_kevent_packet) + userinfo->len;
	size_use = nla_total_size(payload_size);
	ret = genl_msg_prepare_usr_msg(MM_FB_CMD_GENL_UPLOAD, size_use, pid,
				       &skbuff);
	if (ret) {
		pr_err("genl_msg_prepare_usr_msg error, ret=%d\n", ret);
		return ret;
	}

	ret = genl_msg_mk_usr_msg(skbuff, MM_FB_CMD_ATTR_MSG, userinfo,
				  payload_size);
	if (ret) {
		pr_err("genl_msg_mk_usr_msg error, ret=%d\n", ret);
		nlmsg_free(skbuff);
		return ret;
	}

	head = genlmsg_data(nlmsg_data(nlmsg_hdr(skbuff)));
	genlmsg_end(skbuff, head);

	/* genlmsg_unicast consumes skbuff on both success and failure */
	ret = genlmsg_unicast(&init_net, skbuff, pid);
	if (ret < 0) {
		pr_err("genlmsg_unicast fail=%d\n", ret);
		return MM_KEVENT_BAD_VALUE;
	}

	return MM_KEVENT_NO_ERROR;
}
EXPORT_SYMBOL(mm_fb_kevent_send_to_user);

static int __init mm_fb_kevent_module_init(void)
{
	int ret;

	memset(mm_modules, 0, sizeof(mm_modules));
	WRITE_ONCE(mm_kevent_init_flag, true);

	ret = genl_register_family(&mm_fb_genl_family);
	if (ret) {
		WRITE_ONCE(mm_kevent_init_flag, false);
		pr_err("genl_register_family:%s error, ret=%d\n",
		       MM_FB_FAMILY, ret);
		return ret;
	}

	pr_info("genl_register_family complete, id=%d\n", mm_fb_genl_family.id);
	return MM_KEVENT_NO_ERROR;
}

static void __exit mm_fb_kevent_module_exit(void)
{
	WRITE_ONCE(mm_kevent_init_flag, false);
	genl_unregister_family(&mm_fb_genl_family);
	pr_info("exit\n");
}

module_init(mm_fb_kevent_module_init);
module_exit(mm_fb_kevent_module_exit);

MODULE_DESCRIPTION("OPLUS multimedia kevent netlink driver");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
