// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS game first packet prioritization module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2022-2026 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "oplus_game_first: " fmt

#include <linux/err.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/types.h>
#include <linux/uidgid.h>
#include <net/genetlink.h>
#include <net/inet_sock.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <net/sock.h>

#define OPLUS_TRUE	1
#define OPLUS_FALSE	0

#define GAME_SKB_PRIORITY	6

#define LOGK(fmt, args...)						\
	do {								\
		if (READ_ONCE(s_debug))					\
			pr_info(fmt "\n", ##args);			\
	} while (0)

static int s_debug;
static int s_game_uid;
static int s_battle_flag = OPLUS_FALSE;
static int s_game_alive = OPLUS_FALSE;
static struct ctl_table_header *oplus_game_first_ctl_header;
static u32 oplus_game_first_user_pid;
static int s_last_tgid;
static int s_last_pid;
static int s_tx_first = OPLUS_FALSE;
static int s_rx_first = OPLUS_FALSE;
static int s_test_tgid;
static int s_test_pid;
static int s_test_mode;

static DEFINE_STATIC_KEY_FALSE(game_first_active);
static DEFINE_MUTEX(game_first_key_lock);

enum oplus_game_first_msg_type_et {
	OPLUS_GAME_FIRST_MSG_UNSPEC,
	OPLUS_GAME_FIRST_MSG_SET_GAME_UID,
	OPLUS_GAME_FIRST_MSG_BATTLE_STATE,
	OPLUS_GAME_FIRST_MSG_GAME_EXIT,
	OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
	__OPLUS_GAME_FIRST_MSG_MAX,
};
#define OPLUS_GAME_FIRST_MSG_MAX (__OPLUS_GAME_FIRST_MSG_MAX - 1)

enum oplus_game_first_cmd_type_et {
	OPLUS_GAME_FIRST_CMD_UNSPEC,
	OPLUS_GAME_FIRST_CMD_DOWNLINK,
	__OPLUS_GAME_FIRST_CMD_MAX,
};

#define OPLUS_GAME_FIRST_FAMILY_VERSION	1
#define OPLUS_GAME_FIRST_FAMILY_NAME	"game_first"

struct game_thread_info_st {
	u32 uid;
	u32 tgid;
	u32 pid;
};

static int oplus_game_first_netlink_rcv_msg(struct sk_buff *skb,
					    struct genl_info *info);

static const struct genl_ops oplus_game_first_genl_ops[] = {
	{
		.cmd = OPLUS_GAME_FIRST_CMD_DOWNLINK,
		.flags = GENL_ADMIN_PERM,
		.doit = oplus_game_first_netlink_rcv_msg,
	},
};

static struct genl_family oplus_game_first_genl_family = {
	.name = OPLUS_GAME_FIRST_FAMILY_NAME,
	.version = OPLUS_GAME_FIRST_FAMILY_VERSION,
	.maxattr = OPLUS_GAME_FIRST_MSG_MAX,
	.module = THIS_MODULE,
	.ops = oplus_game_first_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_game_first_genl_ops),
	.resv_start_op = __OPLUS_GAME_FIRST_CMD_MAX,
};

static void oplus_game_first_update_active_state(void)
{
	bool should_enable;

	mutex_lock(&game_first_key_lock);
	should_enable = (READ_ONCE(s_tx_first) && READ_ONCE(s_game_uid) > 0) ||
			(READ_ONCE(s_test_mode) && READ_ONCE(s_game_uid) > 0 &&
			 READ_ONCE(s_test_tgid) > 0 &&
			 READ_ONCE(s_test_pid) > 0);

	if (should_enable && !static_key_enabled(&game_first_active))
		static_branch_enable(&game_first_active);
	else if (!should_enable && static_key_enabled(&game_first_active))
		static_branch_disable(&game_first_active);
	mutex_unlock(&game_first_key_lock);
}

static int oplus_game_first_sysctl_int(const struct ctl_table *ctl, int write,
				       void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;

	ret = proc_dointvec(ctl, write, buffer, lenp, ppos);
	if (ret == 0 && write)
		oplus_game_first_update_active_state();

	return ret;
}

static struct ctl_table oplus_game_first_sysctl_table[] = {
	{
		.procname	= "s_debug",
		.data		= &s_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "s_game_uid",
		.data		= &s_game_uid,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_game_first_sysctl_int,
	},
	{
		.procname	= "s_test_tgid",
		.data		= &s_test_tgid,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_game_first_sysctl_int,
	},
	{
		.procname	= "s_test_pid",
		.data		= &s_test_pid,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_game_first_sysctl_int,
	},
	{
		.procname	= "s_test_mode",
		.data		= &s_test_mode,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_game_first_sysctl_int,
	},
	{
		.procname	= "tx_first",
		.data		= &s_tx_first,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_game_first_sysctl_int,
	},
	{
		.procname	= "rx_first",
		.data		= &s_rx_first,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

static int genl_msg_prepare_usr_msg(u8 cmd, size_t size, u32 pid,
				    struct sk_buff **skbp)
{
	struct sk_buff *skb;
	void *hdr;

	skb = genlmsg_new(size, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	hdr = genlmsg_put(skb, pid, 0, &oplus_game_first_genl_family, 0, cmd);
	if (!hdr) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	*skbp = skb;
	return 0;
}

static int oplus_game_first_send_netlink_msg(int msg_type, const void *payload,
					     int payload_len)
{
	u32 pid = READ_ONCE(oplus_game_first_user_pid);
	struct sk_buff *skbuff;
	void *head;
	size_t size;
	int ret;

	if (!pid || payload_len < 0)
		return -EINVAL;

	size = nla_total_size(payload_len);
	ret = genl_msg_prepare_usr_msg(OPLUS_GAME_FIRST_CMD_DOWNLINK, size,
				       pid, &skbuff);
	if (ret)
		return ret;

	ret = nla_put(skbuff, msg_type, payload_len, payload);
	if (ret) {
		kfree_skb(skbuff);
		return ret;
	}

	head = genlmsg_data(nlmsg_data(nlmsg_hdr(skbuff)));
	genlmsg_end(skbuff, head);

	ret = genlmsg_unicast(&init_net, skbuff, pid);
	if (ret < 0) {
		if (net_ratelimit())
			LOGK("send netlink msg failed, ret=%d", ret);
		return ret;
	}

	return 0;
}

static int oplus_game_first_handle_set_game_uid(const struct nlattr *nla)
{
	u32 uid;

	if (nla_len(nla) < sizeof(uid))
		return -EINVAL;

	memcpy(&uid, nla_data(nla), sizeof(uid));
	WRITE_ONCE(s_game_uid, (int)uid);
	oplus_game_first_update_active_state();
	LOGK("set s_game_uid=%u", uid);
	return 0;
}

static int oplus_game_first_handle_battle_state(const struct nlattr *nla)
{
	u32 data[3];

	if (nla_len(nla) < sizeof(data))
		return -EINVAL;

	memcpy(data, nla_data(nla), sizeof(data));
	WRITE_ONCE(s_battle_flag, data[0] ? OPLUS_TRUE : OPLUS_FALSE);
	WRITE_ONCE(s_tx_first, data[1] ? OPLUS_TRUE : OPLUS_FALSE);
	WRITE_ONCE(s_rx_first, data[2] ? OPLUS_TRUE : OPLUS_FALSE);

	pr_info("battle_flag=%u tx_first=%d rx_first=%d\n",
		data[0], READ_ONCE(s_tx_first), READ_ONCE(s_rx_first));

	if (data[0]) {
		WRITE_ONCE(s_game_alive, OPLUS_TRUE);
		WRITE_ONCE(s_last_tgid, 0);
		WRITE_ONCE(s_last_pid, 0);
	}

	oplus_game_first_update_active_state();
	return 0;
}

static void oplus_game_first_handle_game_exit(void)
{
	WRITE_ONCE(s_battle_flag, OPLUS_FALSE);
	WRITE_ONCE(s_game_alive, OPLUS_FALSE);
	WRITE_ONCE(s_last_tgid, 0);
	WRITE_ONCE(s_last_pid, 0);
	oplus_game_first_update_active_state();
}

static int oplus_game_first_netlink_rcv_msg(struct sk_buff *skb,
					    struct genl_info *info)
{
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct genlmsghdr *genlhdr = nlmsg_data(nlhdr);
	int rem = genlmsg_len(genlhdr);
	const struct nlattr *nla = genlmsg_data(genlhdr);
	int ret = 0;

	if (rem < (int)sizeof(*nla) || !nla_ok(nla, rem))
		return -EINVAL;

	if (info->snd_portid)
		WRITE_ONCE(oplus_game_first_user_pid, info->snd_portid);

	LOGK("rx type=%u len=%u portid=%u",
	     nla_type(nla), nla_len(nla), info->snd_portid);

	switch (nla_type(nla)) {
	case OPLUS_GAME_FIRST_MSG_SET_GAME_UID:
		ret = oplus_game_first_handle_set_game_uid(nla);
		break;
	case OPLUS_GAME_FIRST_MSG_BATTLE_STATE:
		ret = oplus_game_first_handle_battle_state(nla);
		break;
	case OPLUS_GAME_FIRST_MSG_GAME_EXIT:
		oplus_game_first_handle_game_exit();
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int init_oplus_game_first_ctl(void)
{
	oplus_game_first_ctl_header = register_net_sysctl_sz(
		&init_net, "net/oplus_game_first",
		oplus_game_first_sysctl_table,
		ARRAY_SIZE(oplus_game_first_sysctl_table));
	return oplus_game_first_ctl_header ? 0 : -ENOMEM;
}

static void deinit_oplus_game_first_ctl(void)
{
	if (oplus_game_first_ctl_header) {
		unregister_net_sysctl_table(oplus_game_first_ctl_header);
		oplus_game_first_ctl_header = NULL;
	}
}

static int oplus_game_first_netlink_init(void)
{
	int ret;

	ret = genl_register_family(&oplus_game_first_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       OPLUS_GAME_FIRST_FAMILY_NAME, ret);
		return ret;
	}

	pr_info("genl_register_family complete, id=%d\n",
		oplus_game_first_genl_family.id);
	return 0;
}

static void oplus_game_first_netlink_exit(void)
{
	genl_unregister_family(&oplus_game_first_genl_family);
}

static unsigned int oplus_tx_class_postrouting_hook(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	const struct sock *sk;
	int game_uid;

	if (!static_branch_unlikely(&game_first_active))
		return NF_ACCEPT;

	if (!READ_ONCE(s_tx_first))
		return NF_ACCEPT;

	game_uid = READ_ONCE(s_game_uid);
	if (game_uid <= 0)
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return NF_ACCEPT;

	if (from_kuid_munged(&init_user_ns, sk_uid(sk)) == (uid_t)game_uid)
		skb->priority = GAME_SKB_PRIORITY;

	return NF_ACCEPT;
}

/*
 * Note: Per-stream DPI tagging via sk->android_oem_data1 (CONFIG_ANDROID_VENDOR_OEM_DATA)
 * is not enabled in the SM8250 6.18 core kernel, so only explicit test-mode thread
 * reporting is active here while preserving the full genl/sysctl ABI.
 */
static unsigned int oplus_rx_thread_info_output_hook(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct game_thread_info_st game_thread_info;
	const struct sock *sk;
	int game_uid, test_tgid, test_pid;

	if (!static_branch_unlikely(&game_first_active))
		return NF_ACCEPT;

	if (!READ_ONCE(s_test_mode))
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return NF_ACCEPT;

	game_uid = READ_ONCE(s_game_uid);
	test_tgid = READ_ONCE(s_test_tgid);
	test_pid = READ_ONCE(s_test_pid);

	if (game_uid > 0 && test_tgid > 0 && test_pid > 0 && net_ratelimit()) {
		game_thread_info.uid = (u32)game_uid;
		game_thread_info.tgid = (u32)test_tgid;
		game_thread_info.pid = (u32)test_pid;
		LOGK("s_test_mode uid=%u tgid=%u pid=%u last_tgid=%d last_pid=%d",
		     game_thread_info.uid, game_thread_info.tgid,
		     game_thread_info.pid, READ_ONCE(s_last_tgid),
		     READ_ONCE(s_last_pid));
		oplus_game_first_send_netlink_msg(
			OPLUS_GAME_FIRST_MSG_REPORT_THREAD_INFO,
			&game_thread_info, sizeof(game_thread_info));
	}

	return NF_ACCEPT;
}

static struct nf_hook_ops oplus_tx_class_netfilter_ops[] __read_mostly = {
	{
		.hook		= oplus_rx_thread_info_output_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FIRST,
	},
	{
		.hook		= oplus_rx_thread_info_output_hook,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FIRST,
	},
	{
		.hook		= oplus_tx_class_postrouting_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
	{
		.hook		= oplus_tx_class_postrouting_hook,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
};

static int __init oplus_game_first_init(void)
{
	int ret;

	ret = oplus_game_first_netlink_init();
	if (ret)
		return ret;

	ret = init_oplus_game_first_ctl();
	if (ret) {
		pr_err("sysctl init failed: %d\n", ret);
		goto err_unreg_genl;
	}

	ret = nf_register_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				    ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	if (ret) {
		pr_err("nf_register_net_hooks failed: %d\n", ret);
		goto err_unreg_ctl;
	}

	pr_info("init success\n");
	return 0;

err_unreg_ctl:
	deinit_oplus_game_first_ctl();
err_unreg_genl:
	oplus_game_first_netlink_exit();
	return ret;
}

static void __exit oplus_game_first_exit(void)
{
	/* Unhook netfilter before tearing down sysctl and netlink. */
	nf_unregister_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	deinit_oplus_game_first_ctl();
	oplus_game_first_netlink_exit();
	WRITE_ONCE(oplus_game_first_user_pid, 0);
	pr_info("exit\n");
}

module_init(oplus_game_first_init);
module_exit(oplus_game_first_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS game first packet prioritization module");
