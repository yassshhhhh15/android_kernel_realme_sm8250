// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS RouterBoost generic netlink control plane for SM8250 Linux 6.18.
 *
 * Copyright (C) 2008-2021 OPLUS Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "oplus_routerboost: " fmt

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/types.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/netlink.h>

#include "oplus_routerboost.h"

int routerboost_debug;
static u32 routerboost_netlink_pid;
static struct ctl_table_header *routerboost_sysctl_table_header;

static struct ctl_table routerboost_sysctl_table[] = {
	{
		.procname	= "routerboost_debug",
		.data		= &routerboost_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	}
};

static int routerboost_sysctl_register(void)
{
	routerboost_sysctl_table_header = register_net_sysctl_sz(
		&init_net, "net/oplus_routerboost",
		routerboost_sysctl_table,
		ARRAY_SIZE(routerboost_sysctl_table));
	return routerboost_sysctl_table_header ? 0 : -ENOMEM;
}

static void routerboost_sysctl_unregister(void)
{
	if (routerboost_sysctl_table_header) {
		unregister_net_sysctl_table(routerboost_sysctl_table_header);
		routerboost_sysctl_table_header = NULL;
	}
}

static int read_u32_attr(const struct nlattr *nla, u32 *val)
{
	if (!nla || nla_len(nla) < sizeof(*val))
		return -EINVAL;
	memcpy(val, nla_data(nla), sizeof(*val));
	return 0;
}

static int routerboost_genl_nlmsg_handle(struct sk_buff *skb,
					 struct genl_info *info)
{
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct genlmsghdr *genlhdr = nlmsg_data(nlhdr);
	int rem = genlmsg_len(genlhdr);
	const struct nlattr *nla = genlmsg_data(genlhdr);
	u32 val = 0;
	int ret = 0;

	if (rem < (int)sizeof(*nla) || !nla_ok(nla, rem))
		return -EINVAL;

	if (READ_ONCE(routerboost_debug))
		pr_info("rx attr=%u len=%u portid=%u\n",
			nla_type(nla), nla_len(nla), info->snd_portid);

	switch (nla_type(nla)) {
	case ROUTERBOOST_MSG_SET_ANDROID_PID:
		WRITE_ONCE(routerboost_netlink_pid, info->snd_portid);
		break;
	case ROUTERBOOST_MSG_SET_KERNEL_DEBUG:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(routerboost_debug, (int)val);
		break;
	case ROUTERBOOST_MSG_SET_GAME_UID:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			set_game_monitor_uid(val);
		break;
	case ROUTERBOOST_MSG_SET_WLAN_INDEX:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			set_game_monitor_wlan_index(val);
		break;
	case ROUTERBOOST_MSG_SET_GAME_PLAYING_STATE:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			set_game_playing_state(val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static const struct genl_ops routerboost_genl_ops[] = {
	{
		.cmd = ROUTERBOOST_CMD_DOWNLINK,
		.flags = GENL_ADMIN_PERM,
		.doit = routerboost_genl_nlmsg_handle,
	},
};

static struct genl_family routerboost_genl_family = {
	.name = ROUTERBOOST_FAMILY,
	.version = ROUTERBOOST_FAMILY_VERSION,
	.maxattr = ROUTERBOOST_MSG_MAX,
	.module = THIS_MODULE,
	.ops = routerboost_genl_ops,
	.n_ops = ARRAY_SIZE(routerboost_genl_ops),
	.resv_start_op = __ROUTERBOOST_CMD_MAX,
};

int routerboost_genl_msg_send_to_user(int msg_type, const void *payload,
				      int payload_len)
{
	u32 pid = READ_ONCE(routerboost_netlink_pid);
	struct sk_buff *skb;
	void *head;
	int ret;

	if (!pid || payload_len < 0)
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, pid, 0, &routerboost_genl_family, 0,
			   ROUTERBOOST_CMD_UPLINK);
	if (!head) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	ret = nla_put(skb, msg_type, payload_len, payload);
	if (ret) {
		kfree_skb(skb);
		return ret;
	}

	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	if (ret < 0 && READ_ONCE(routerboost_debug))
		pr_warn("unicast failed for msg %d (pid=%u): %d\n",
			msg_type, pid, ret);
	return ret;
}

static int __init routerboost_module_init(void)
{
	int ret;

	ret = genl_register_family(&routerboost_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       ROUTERBOOST_FAMILY, ret);
		return ret;
	}

	ret = routerboost_sysctl_register();
	if (ret) {
		pr_err("sysctl register failed: %d\n", ret);
		goto err_unreg_genl;
	}

	ret = routerboost_game_monitor_init();
	if (ret) {
		pr_err("game monitor init failed: %d\n", ret);
		goto err_unreg_sysctl;
	}

	pr_info("init ok\n");
	return 0;

err_unreg_sysctl:
	routerboost_sysctl_unregister();
err_unreg_genl:
	genl_unregister_family(&routerboost_genl_family);
	return ret;
}

static void __exit routerboost_module_exit(void)
{
	/* Unhook netfilter before tearing down netlink so softirqs cannot tx. */
	routerboost_game_monitor_exit();
	routerboost_sysctl_unregister();
	genl_unregister_family(&routerboost_genl_family);
	WRITE_ONCE(routerboost_netlink_pid, 0);
	pr_info("exit\n");
}

module_init(routerboost_module_init);
module_exit(routerboost_module_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS RouterBoost read-only game stream observability");
