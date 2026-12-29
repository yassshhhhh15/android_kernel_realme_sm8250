// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) "[olc] " fmt

#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <soc/oplus/dft/olc.h>

#define OLC_GENL_FAMILY_NAME            "olc"
#define OLC_GENL_FAMILY_VERSION         1
#define DEFAULT_REPORT_INTERVAL_SECONDS 60
#define MAX_EXCEPTION_NODES             256

enum olc_attr_type {
	OLC_ATTR_UNSPEC,
	OLC_ATTR_ENABLE_REPORT,
	OLC_ATTR_STATISTIC_DATA,
	OLC_ATTR_EXCEPTION_INFO,
	OLC_ATTR_NOTIFY_USER_INFO,
	__OLC_ATTR_MAX,
	OLC_ATTR_MAX = __OLC_ATTR_MAX - 1
};

enum olc_cmd_type {
	OLC_CMD_UNSPEC,
	OLC_CMD_ENABLE_REPORT,
	OLC_CMD_GET_RECORD,
	OLC_CMD_NEW_EXCEPTION,
	OLC_CMD_NOTIFY_USER_INFO,
	__OLC_CMD_MAX,
	OLC_CMD_MAX = __OLC_CMD_MAX - 1
};

struct exception_element {
	u32 exception_id;
	u32 dropped;
	u64 expire;
};

struct exception_node {
	struct list_head list;
	struct exception_element data;
};

struct flow_control_param {
	u64 last_event;
	u32 interval_second;
	u32 node_count;
	struct mutex lock;
	struct list_head exception_list;
};

struct statistic_header {
	u32 num_elements;
	u32 element_size;
};

static int enabled = 1;
static u32 olc_user_pid;
static struct flow_control_param flow_control;

static const struct nla_policy olc_genl_policy[OLC_ATTR_MAX + 1] = {
	[OLC_ATTR_ENABLE_REPORT]    = { .type = NLA_U32 },
	[OLC_ATTR_STATISTIC_DATA]   = { .type = NLA_BINARY },
	[OLC_ATTR_EXCEPTION_INFO]   = { .type = NLA_BINARY,
					.len = sizeof(struct exception_info) },
	[OLC_ATTR_NOTIFY_USER_INFO] = { .type = NLA_NUL_STRING },
};

static int olc_netlink_enable(struct sk_buff *skb, struct genl_info *info);
static int olc_netlink_notify_user_info(struct sk_buff *skb, struct genl_info *info);
static int olc_netlink_get_record(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops olc_genl_ops[] = {
	{
		.cmd	= OLC_CMD_ENABLE_REPORT,
		.flags	= 0,
		.doit	= olc_netlink_enable,
	},
	{
		.cmd	= OLC_CMD_GET_RECORD,
		.flags	= 0,
		.doit	= olc_netlink_get_record,
	},
	{
		.cmd	= OLC_CMD_NOTIFY_USER_INFO,
		.flags	= 0,
		.doit	= olc_netlink_notify_user_info,
	},
};

struct genl_family olc_genl_family = {
	.hdrsize	= 0,
	.name		= OLC_GENL_FAMILY_NAME,
	.version	= OLC_GENL_FAMILY_VERSION,
	.maxattr	= OLC_ATTR_MAX,
	/* Keep legacy command header semantics for existing userspace */
	.resv_start_op	= OLC_CMD_MAX + 1,
	.module		= THIS_MODULE,
	.policy		= olc_genl_policy,
	.ops		= olc_genl_ops,
	.n_ops		= ARRAY_SIZE(olc_genl_ops),
};
EXPORT_SYMBOL(olc_genl_family);

static int olc_netlink_enable(struct sk_buff *skb, struct genl_info *info)
{
	if (!info->attrs[OLC_ATTR_ENABLE_REPORT])
		return -EINVAL;

	if (READ_ONCE(olc_user_pid) == 0)
		WRITE_ONCE(olc_user_pid, nlmsg_hdr(skb)->nlmsg_pid);

	WRITE_ONCE(enabled, nla_get_u32(info->attrs[OLC_ATTR_ENABLE_REPORT]));
	return 0;
}

static int olc_netlink_notify_user_info(struct sk_buff *skb, struct genl_info *info)
{
	if (!info->attrs[OLC_ATTR_NOTIFY_USER_INFO])
		return -EINVAL;

	WRITE_ONCE(olc_user_pid, nlmsg_hdr(skb)->nlmsg_pid);
	return 0;
}

static int olc_netlink_get_record(struct sk_buff *skb, struct genl_info *info)
{
	struct sk_buff *msg;
	void *msg_head;
	struct exception_node *node;
	struct statistic_header payload_head;
	u32 pid = READ_ONCE(olc_user_pid);

	msg = nlmsg_new(4096, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	msg_head = genlmsg_put(msg, pid, 0, &olc_genl_family, 0, OLC_CMD_GET_RECORD);
	if (!msg_head) {
		pr_err("genlmsg_put failed\n");
		nlmsg_free(msg);
		return -ENOMEM;
	}

	payload_head.num_elements = 0;
	payload_head.element_size = sizeof(struct exception_element);

	mutex_lock(&flow_control.lock);
	list_for_each_entry(node, &flow_control.exception_list, list)
		payload_head.num_elements++;

	if (nla_put(msg, OLC_ATTR_STATISTIC_DATA,
		    sizeof(struct statistic_header), &payload_head) != 0) {
		pr_err("nla_put payload_head failed\n");
		genlmsg_cancel(msg, msg_head);
		nlmsg_free(msg);
		mutex_unlock(&flow_control.lock);
		return -EMSGSIZE;
	}

	list_for_each_entry(node, &flow_control.exception_list, list) {
		if (nla_put(msg, OLC_ATTR_STATISTIC_DATA,
			    sizeof(struct exception_element), &node->data) != 0) {
			pr_err("nla_put exception_element failed\n");
			genlmsg_cancel(msg, msg_head);
			nlmsg_free(msg);
			mutex_unlock(&flow_control.lock);
			return -EMSGSIZE;
		}
		node->data.dropped = 0;
	}
	mutex_unlock(&flow_control.lock);

	genlmsg_end(msg, msg_head);
	return genlmsg_reply(msg, info);
}

static int olc_genl_init(void)
{
	int ret;

	ret = genl_register_family(&olc_genl_family);
	if (ret) {
		pr_err("genl_register_family:%s failed, ret=%d\n",
		       olc_genl_family.name, ret);
		return ret;
	}

	pr_info("genl_register_family complete, id=%d\n", olc_genl_family.id);
	return 0;
}

static int olc_genl_exit(void)
{
	return genl_unregister_family(&olc_genl_family);
}

static void flow_control_init(void)
{
	memset(&flow_control, 0, sizeof(flow_control));
	flow_control.interval_second = DEFAULT_REPORT_INTERVAL_SECONDS;
	mutex_init(&flow_control.lock);
	INIT_LIST_HEAD(&flow_control.exception_list);
}

static int flow_control_check(u32 exp_id)
{
	int ret = -1;
	int is_enabled = READ_ONCE(enabled);
	u64 now = get_jiffies_64();
	struct exception_node *node;
	bool found = false;

	mutex_lock(&flow_control.lock);
	flow_control.last_event = now;

	list_for_each_entry(node, &flow_control.exception_list, list) {
		if (node->data.exception_id == exp_id) {
			found = true;
			if (!is_enabled || time_before64(now, node->data.expire)) {
				node->data.dropped++;
				ret = -1;
			} else {
				node->data.expire = now + (u64)flow_control.interval_second * HZ;
				ret = 0;
			}
			break;
		}
	}

	if (!found) {
		ret = is_enabled ? 0 : -1;
		if (flow_control.node_count < MAX_EXCEPTION_NODES) {
			node = kmalloc(sizeof(*node), GFP_KERNEL);
			if (!node) {
				mutex_unlock(&flow_control.lock);
				return ret;
			}
			node->data.exception_id = exp_id;
			node->data.dropped = is_enabled ? 0 : 1;
			node->data.expire = now + (u64)flow_control.interval_second * HZ;
			list_add(&node->list, &flow_control.exception_list);
			flow_control.node_count++;
		}
	}
	mutex_unlock(&flow_control.lock);

	return ret;
}

static void flow_control_exit(void)
{
	struct exception_node *node;
	struct exception_node *next;

	mutex_lock(&flow_control.lock);
	list_for_each_entry_safe(node, next, &flow_control.exception_list, list) {
		list_del(&node->list);
		kfree(node);
	}
	flow_control.node_count = 0;
	mutex_unlock(&flow_control.lock);
	mutex_destroy(&flow_control.lock);
}

static int olc_netlink_send_msg(u8 cmd, int attr_type, const void *data, size_t len)
{
	struct sk_buff *msg;
	void *msg_head;
	u32 pid = READ_ONCE(olc_user_pid);
	size_t size;
	int ret;

	if (!pid) {
		pr_debug("no userspace listener registered\n");
		return -ENOTCONN;
	}

	size = nla_total_size(len);
	msg = genlmsg_new(size, GFP_KERNEL);
	if (!msg) {
		pr_err("genlmsg_new failed\n");
		return -ENOMEM;
	}

	msg_head = genlmsg_put(msg, pid, 0, &olc_genl_family, 0, cmd);
	if (!msg_head) {
		pr_err("genlmsg_put failed\n");
		nlmsg_free(msg);
		return -ENOMEM;
	}

	ret = nla_put(msg, attr_type, len, data);
	if (ret < 0) {
		pr_err("nla_put failed, ret=%d\n", ret);
		nlmsg_free(msg);
		return ret;
	}

	genlmsg_end(msg, msg_head);
	/* genlmsg_unicast consumes msg on both success and failure */
	ret = genlmsg_unicast(&init_net, msg, pid);
	if (ret < 0)
		pr_err("genlmsg_unicast failed, ret=%d\n", ret);

	return ret;
}

int olc_raise_exception(struct exception_info *exp)
{
	if (!exp) {
		pr_err("%s: invalid param, null pointer\n", __func__);
		return -EINVAL;
	}

	if (exp->time == 0)
		exp->time = ktime_get_real_seconds();

	if (flow_control_check(exp->exceptionId) != 0) {
		pr_notice("drop exception 0x%x\n", exp->exceptionId);
		return -1;
	}

	pr_notice("exception:id=0x%x,time=%llu,level=%u,atomicLogs=0x%llx,logParams=%.*s\n",
		  exp->exceptionId, exp->time, exp->level, exp->atomicLogs,
		  (int)sizeof(exp->logParams), exp->logParams);
	return olc_netlink_send_msg(OLC_CMD_NEW_EXCEPTION,
				    OLC_ATTR_EXCEPTION_INFO,
				    exp, sizeof(*exp));
}
EXPORT_SYMBOL(olc_raise_exception);

static int __init olc_init(void)
{
	int ret;

	flow_control_init();
	ret = olc_genl_init();
	if (ret) {
		flow_control_exit();
		return ret;
	}

	return 0;
}

static void __exit olc_exit(void)
{
	olc_genl_exit();
	flow_control_exit();
}

module_init(olc_init);
module_exit(olc_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS Log Core (OLC) Driver");
