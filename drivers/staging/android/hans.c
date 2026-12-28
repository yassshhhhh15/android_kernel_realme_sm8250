/***********************************************************
** Copyright (C), 2008-2019, OPLUS Mobile Comm Corp., Ltd.
** File: hans.c
** Description: Add for hans freeze manager
**
** Version: 1.0
** Date : 2019/09/23
**
** ------------------ Revision History:------------------------
** <author>      <data>      <version >       <desc>
** Kun Zhou    2019/09/23      1.0       OPLUS_ARCH_EXTENDS
** Kun Zhou    2020/05/27      1.1       OPLUS_FEATURE_HANS_FREEZE
****************************************************************/

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <net/sock.h>
#include <linux/hans.h>
#include <net/genetlink.h>

#define NETLINK_PORT_HANS        (0x15356)

static struct sock *sock_handle = NULL;
static atomic_t hans_deamon_port;
/* The deamon uses generic netlink instead of NETLINK_OPLUS_HANS */
static bool hans_deamon_genl;

static int hans_genl_handler(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops hans_genl_ops[] = {
	{
		.cmd = HANS_CMD_GENL,
		.doit = hans_genl_handler,
	},
};

static struct genl_family hans_genl_family __ro_after_init = {
	.name = HANS_FAMILY,
	.version = HANS_FAMILY_VERSION,
	.maxattr = HANS_ATTR_MSG_MAX,
	.module = THIS_MODULE,
	.ops = hans_genl_ops,
	.n_ops = ARRAY_SIZE(hans_genl_ops),
};

/*
 *reuse LOOPBACK and FROZEN_TRANS channel to notify framework whether kernel support cgroupv2 or not
 */
static void hans_kern_support_cgrpv2(void) {
	/*notify framework that kernel support cgroupv2*/
	hans_report(PKG, -1, -1, -1, -1, "PKG", HANS_USE_CGRPV2);
	printk(KERN_ERR "%s: hans support cgroupv2\n", __func__);
}

static int hans_send_netlink(const struct hans_message *data, u32 port)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;

	if (sock_handle == NULL) {
		pr_err("%s: sock_handle invalid!\n", __func__);
		return -ENOTCONN;
	}

	skb = nlmsg_new(HANS_MESSAGE_SIZE_V1, GFP_ATOMIC);
	if (skb == NULL)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, 0, HANS_MESSAGE_SIZE_V1, 0);
	if (nlh == NULL) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}
	memcpy(nlmsg_data(nlh), data, HANS_MESSAGE_SIZE_V1);
	nlmsg_end(skb, nlh);

	return nlmsg_unicast(sock_handle, skb, port);
}

static int hans_send_genl(const struct hans_message *data, u32 port)
{
	struct sk_buff *skb;
	void *head;

	skb = genlmsg_new(nla_total_size(sizeof(*data)), GFP_ATOMIC);
	if (skb == NULL)
		return -ENOMEM;

	head = genlmsg_put(skb, port, 0, &hans_genl_family, 0, HANS_CMD_GENL);
	if (head == NULL || nla_put(skb, HANS_ATTR_MSG_GENL, sizeof(*data), data)) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);

	return genlmsg_unicast(&init_net, skb, port);
}

/*
 * netlink report function to tell HANS native deamon unfreeze process info
 * if the parameters is empty, fill it with (pid/uid with -1)
 */
int hans_report(enum message_type type, int caller_pid, int caller_uid, int target_pid, int target_uid, const char *rpc_name, int code)
{
	struct hans_message data;
	int port = atomic_read(&hans_deamon_port);
	int ret;

	if (port == -1) {
		pr_err_ratelimited("%s: hans_deamon_port invalid!\n", __func__);
		return HANS_ERROR;
	}

	if (type >= TYPE_MAX) {
		pr_err("%s: type = %d invalid!\n", __func__, type);
		return HANS_ERROR;
	}

	memset(&data, 0, sizeof(data));
	data.type = type;
	data.port = NETLINK_PORT_HANS;
	data.caller_pid = caller_pid;
	data.caller_uid = caller_uid;
	data.target_pid = target_pid;
	data.target_uid = target_uid;
	data.pkg_cmd = -1; //invalid package cmd
	data.code = code;
	strlcpy(data.rpc_name, rpc_name, INTERFACETOKEN_BUFF_SIZE);

	/* answer the way the deamon talks to us */
	if (READ_ONCE(hans_deamon_genl))
		ret = hans_send_genl(&data, port);
	else
		ret = hans_send_netlink(&data, port);
	if (ret < 0) {
		pr_err_ratelimited("%s: type = %d failed! err = %d\n", __func__, type, ret);
		return HANS_ERROR;
	}

	return HANS_NOERROR;
}

/* handle a message of at least HANS_MESSAGE_SIZE_V1 bytes from the HANS native deamon */
static void hans_handle_message(const struct hans_message *data, unsigned int len, bool genl)
{
	/* old deamons do not send persistent */
	int persistent = len >= sizeof(*data) ? data->persistent : HANS_UID_ONCE;

	if (data->port < 0) {
		pr_err("%s: portid = %d invalid!\n", __func__, data->port);
		return;
	}
	if (data->type < 0 || data->type >= TYPE_MAX) {
		pr_err("%s: type = %d invalid!\n", __func__, data->type);
		return;
	}
	if (atomic_read(&hans_deamon_port) == -1 && data->type != LOOP_BACK) {
		pr_err("%s: handshake not setup, type = %d!\n", __func__, data->type);
		return;
	}

	switch (data->type) {
	case LOOP_BACK:  /*Loop back message, only for native deamon and kernel handshake*/
		WRITE_ONCE(hans_deamon_genl, genl);
		atomic_set(&hans_deamon_port, data->port);
		hans_report(LOOP_BACK, -1, -1, -1, -1, "loop back", CPUCTL_VERSION);
		printk(KERN_ERR "%s: --> LOOP_BACK, port = %d, genl = %d\n", __func__, data->port, genl);
		hans_kern_support_cgrpv2();
		break;
	case PKG:
		pr_info_ratelimited("%s: --> PKG, uid = %d, persistent = %d, pkg_cmd = %d\n",
				    __func__, data->target_uid, persistent, data->pkg_cmd);
		hans_network_cmd_parse(data->target_uid, persistent, data->pkg_cmd);
		break;
	case FROZEN_TRANS:
	case CPUCTL_TRANS:
		if (CHECK_KERN_SUPPORT_CGRPV2 == data->target_uid) {
			hans_kern_support_cgrpv2();
		} else {
			pr_info_ratelimited("%s: --> FROZEN_TRANS, uid = %d\n", __func__, data->target_uid);
			hans_check_frozen_transcation(data->target_uid, data->type);
		}
		break;
	default:
		pr_err("%s: hans_messag type invalid %d\n", __func__, data->type);
		break;
	}
}

// HANS kernel module handle the message from HANS native deamon
static void hans_handler(struct sk_buff *skb)
{
	struct nlmsghdr *nlh = NULL;
	unsigned int len  = 0;
	int uid = -1;

	if (!skb) {
		pr_err("%s: recv skb NULL!\n", __func__);
		return;
	}

	uid = (*NETLINK_CREDS(skb)).uid.val;
	//only allow native deamon talk with HANS kernel.
	if (uid != 1000) {
		pr_err("%s: uid: %d, permission denied\n", __func__, uid);
		return;
	}

	if (skb->len < NLMSG_SPACE(0))
		return;

	nlh = nlmsg_hdr(skb);
	if (!NLMSG_OK(nlh, skb->len))
		return;
	len = NLMSG_PAYLOAD(nlh, 0);
	if (len < HANS_MESSAGE_SIZE_V1) {
		pr_err("%s: hans_message len check faied! len = %d  min_expected_len = %zu!\n",
		       __func__, len, HANS_MESSAGE_SIZE_V1);
		return;
	}

	hans_handle_message(NLMSG_DATA(nlh), len, false);
}

static int hans_genl_handler(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla = info->attrs[HANS_ATTR_MSG_GENL];
	uid_t uid = NETLINK_CREDS(skb)->uid.val;

	/* Generic netlink is open to everybody, but only the system may control this */
	if (uid >= MIN_USERAPP_UID) {
		pr_err_ratelimited("%s: uid: %d, permission denied\n", __func__, uid);
		return -EPERM;
	}

	if (!nla || nla_len(nla) < HANS_MESSAGE_SIZE_V1) {
		pr_err("%s: hans_message len check failed!\n", __func__);
		return -EINVAL;
	}

	hans_handle_message(nla_data(nla), nla_len(nla), true);
	return 0;
}

static int __init hans_core_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = hans_handler,
	};

	atomic_set(&hans_deamon_port, -1);

        sock_handle = netlink_kernel_create(&init_net, NETLINK_OPLUS_HANS, &cfg);
	if (sock_handle == NULL) {
		pr_err("%s: create netlink socket failed!\n", __func__);
		return HANS_ERROR;
	}

	if (hans_netfilter_init() == HANS_ERROR) {
		pr_err("%s: netfilter init failed!\n", __func__);
		netlink_kernel_release(sock_handle);  //release socket
                return HANS_ERROR;
	}

	/* not fatal, older deamons do not need it */
	if (genl_register_family(&hans_genl_family))
		pr_err("%s: genl_register_family failed!\n", __func__);

	printk(KERN_INFO "%s: -\n", __func__);
	return HANS_NOERROR;
}

static void __exit hans_core_exit(void)
{
	genl_unregister_family(&hans_genl_family);
	if (sock_handle)
		netlink_kernel_release(sock_handle);

	hans_netfilter_deinit();
	printk(KERN_INFO "%s: -\n", __func__);

}

module_init(hans_core_init);
module_exit(hans_core_exit);

MODULE_LICENSE("GPL");
