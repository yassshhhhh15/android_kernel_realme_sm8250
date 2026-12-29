// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * File: kernel_fb.c
 * Description: BSP kevent fb data
 * Version: 1.0
 */
#define pr_fmt(fmt) "<kernel_fb> " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/freezer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include <soc/oplus/dft/kernel_fb.h>
#include "oplus_fb_guard_netlink.h"

#define MAX_LOG                         31
#define MAX_ID                          19
#define LIST_MAX                        50
#define MAX_BUF_LEN                     2048
#define CAUSENAME_SIZE                  128
#define OPLUS_KEVENT_MAX_UP_PAYLOAD_LEN 2048

struct bsp_fb_work_struct {
	struct delayed_work dwork;
	spinlock_t lock;
	int tag_id;
	char event_id[15];
	char reason[256];
};

struct packets_pool {
	struct list_head packets;
	struct task_struct *flush_task;
	spinlock_t wlock;
	unsigned int count;
	bool wlock_init;
};

struct packet {
	struct kernel_packet_info *pkt;
	struct list_head list;
	int retry;
};

static struct bsp_fb_work_struct *bsp_fb_dwork;
static struct workqueue_struct *bsp_kevent_wq;
static struct packets_pool *g_pkts;
static struct proc_dir_entry *kern_fb_entry;
static struct proc_dir_entry *crash_cause_entry;

static DEFINE_SPINLOCK(fid_lock);
static char fid[CAUSENAME_SIZE];
static unsigned int kevent_pid;

static const char *const _tag[FB_MAX_TYPE + 1] = {
	"fb_stability",
	"fb_fs",
	"fb_storage",
	"PSW_BSP_SENSOR",
	"fb_boot",
	"PSW_BSP_CAMERA",
	"PSW_BSP_TRI_STATE_KEY",
	"PSW_BSP_KEYPAD",
};

static const struct nla_policy kernel_fb_genl_policy[FB_GUARD_CMD_ATTR_MAX + 1] = {
	[FB_GUARD_CMD_ATTR_MSG] = {
		.type = NLA_BINARY,
		.len = OPLUS_FB_GUARD_MSG_FROM_KERNEL_BUF_LEN,
	},
};

static int fb_keventupload_sendpid_cmd(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct nlattr *na;
	unsigned int pid = 0;

	if (!info->attrs[FB_GUARD_CMD_ATTR_MSG])
		return -EINVAL;

	na = info->attrs[FB_GUARD_CMD_ATTR_MSG];
	if (nla_len(na) < sizeof(unsigned int)) {
		pr_warn("invalid pid attribute length: %d\n", nla_len(na));
		return -EINVAL;
	}

	memcpy(&pid, nla_data(na), sizeof(pid));
	WRITE_ONCE(kevent_pid, pid);
	pr_info("kevent_pid is 0x%x\n", pid);

	return 0;
}

static const struct genl_ops oplus_fb_kevent_upload_ops[] = {
	{
		.cmd	= FB_GUARD_CMD_GENL_SENDPID,
		.doit	= fb_keventupload_sendpid_cmd,
		.policy	= kernel_fb_genl_policy,
	},
};

static struct genl_family oplus_fb_kevent_family __ro_after_init = {
	.hdrsize	= 0,
	.name		= OPLUS_FB_GUARD_PROTOCAL_NAME,
	.version	= OPLUS_FB_GUARD_GENL_VERSION,
	.maxattr	= FB_GUARD_CMD_ATTR_MAX,
	.resv_start_op	= FB_GUARD_CMD_GENL_UPLOAD + 1,
	.module		= THIS_MODULE,
	.policy		= kernel_fb_genl_policy,
	.ops		= oplus_fb_kevent_upload_ops,
	.n_ops		= ARRAY_SIZE(oplus_fb_kevent_upload_ops),
};

static inline int genl_msg_prepare_usr_msg(unsigned char cmd, size_t size,
					   u32 pid, struct sk_buff **skbp)
{
	struct sk_buff *skb;
	void *head;

	skb = genlmsg_new(size, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, pid, 0, &oplus_fb_kevent_family, 0, cmd);
	if (!head) {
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

int fb_kevent_send_to_user(struct kernel_packet_info *userinfo)
{
	struct sk_buff *skbuff = NULL;
	void *head;
	u32 pid;
	size_t data_len;
	size_t attr_len;
	int ret;

	if (!userinfo)
		return -EINVAL;

	if (userinfo->payload_length >= OPLUS_KEVENT_MAX_UP_PAYLOAD_LEN) {
		pr_err("%s: payload_length out of range\n", __func__);
		return -EINVAL;
	}

	pid = READ_ONCE(kevent_pid);
	if (!pid) {
		pr_debug("%s: no listener registered\n", __func__);
		return -ENOTCONN;
	}

	data_len = userinfo->payload_length + sizeof(struct kernel_packet_info);
	attr_len = nla_total_size(data_len);

	ret = genl_msg_prepare_usr_msg(FB_GUARD_CMD_GENL_UPLOAD, attr_len, pid,
				       &skbuff);
	if (ret) {
		pr_err("genl_msg_prepare_usr_msg err, ret=%d\n", ret);
		return ret;
	}

	ret = genl_msg_mk_usr_msg(skbuff, FB_GUARD_CMD_ATTR_MSG, userinfo,
				  data_len);
	if (ret) {
		nlmsg_free(skbuff);
		return ret;
	}

	head = genlmsg_data(nlmsg_data(nlmsg_hdr(skbuff)));
	genlmsg_end(skbuff, head);

	/* genlmsg_unicast consumes skbuff on both success and failure */
	ret = genlmsg_unicast(&init_net, skbuff, pid);
	if (ret < 0)
		return ret;

	return 0;
}
EXPORT_SYMBOL(fb_kevent_send_to_user);

static const char *const fb_reasons[] = {
	"dm-verity device corrupted",
};

static int fb_reboot_check(struct notifier_block *nb,
			   unsigned long action, void *cmd)
{
	const char *reason = cmd;
	size_t i;

	if (!reason) {
		pr_info("reboot: normal/unspecified\n");
		return NOTIFY_OK;
	}

	for (i = 0; i < ARRAY_SIZE(fb_reasons); i++) {
		if (strstr(reason, fb_reasons[i])) {
			pr_warn("reboot reason matched: %s\n", reason);
			return NOTIFY_OK;
		}
	}

	pr_info("reboot: normal\n");
	return NOTIFY_OK;
}

static struct notifier_block fb_reboot_nb = {
	.notifier_call = fb_reboot_check,
	.priority = INT_MAX,
};

static struct packet *package_alloc(fb_tag tag_id, const char *event_id,
				    const unsigned char *payload)
{
	struct packet *packet;
	struct kernel_packet_info *pkt;
	size_t payload_len;
	size_t tag_len;
	size_t id_len;

	if ((int)tag_id < 0 || tag_id > FB_MAX_TYPE || !event_id || !payload ||
	    !_tag[tag_id])
		return NULL;

	/* Stop at first newline without mutating caller buffer */
	payload_len = strcspn((const char *)payload, "\n");
	if (payload_len >= OPLUS_KEVENT_MAX_UP_PAYLOAD_LEN)
		payload_len = OPLUS_KEVENT_MAX_UP_PAYLOAD_LEN - 1;

	packet = kmalloc(sizeof(*packet), GFP_ATOMIC);
	if (!packet)
		return NULL;

	pkt = kzalloc(sizeof(*pkt) + payload_len + 1, GFP_ATOMIC);
	if (!pkt) {
		kfree(packet);
		return NULL;
	}

	packet->pkt = pkt;
	packet->retry = 4;
	pkt->type = 1; /* string payload */

	tag_len = strlen(_tag[tag_id]);
	if (tag_len > MAX_LOG)
		tag_len = MAX_LOG;
	memcpy(pkt->log_tag, _tag[tag_id], tag_len);

	id_len = strlen(event_id);
	if (id_len > MAX_ID)
		id_len = MAX_ID;
	memcpy(pkt->event_id, event_id, id_len);

	pkt->payload_length = payload_len + 1;
	memcpy(pkt->payload, payload, payload_len);
	pkt->payload[payload_len] = '\0';

	return packet;
}

static void package_release(struct packet *packet)
{
	if (packet) {
		kfree(packet->pkt);
		kfree(packet);
	}
}

int oplus_kevent_fb(fb_tag tag_id, const char *event_id, unsigned char *payload)
{
	struct packet *packet;
	unsigned long flags;

	if (!g_pkts || !READ_ONCE(g_pkts->wlock_init))
		return -ENODEV;

	packet = package_alloc(tag_id, event_id, payload);
	if (!packet)
		return -ENOMEM;

	spin_lock_irqsave(&g_pkts->wlock, flags);
	if (g_pkts->count >= LIST_MAX) {
		spin_unlock_irqrestore(&g_pkts->wlock, flags);
		package_release(packet);
		return -ENOSPC;
	}
	list_add_tail(&packet->list, &g_pkts->packets);
	g_pkts->count++;
	spin_unlock_irqrestore(&g_pkts->wlock, flags);

	if (g_pkts->flush_task)
		wake_up_process(g_pkts->flush_task);

	return 0;
}
EXPORT_SYMBOL(oplus_kevent_fb);

static unsigned int bkdr_hash(const char *str, unsigned int len)
{
	unsigned int seed = 131;
	unsigned int hash = 0;
	unsigned int i;

	if (!str)
		return 0;

	for (i = 0; i < len; str++, i++)
		hash = (hash * seed) + (unsigned char)(*str);

	return hash;
}

static int oplus_subsystem_schedule_kevent_fb_work(fb_tag tag_id,
						   const char *event_id,
						   const char *str)
{
	unsigned char payload[1024];
	char str_hash_source[CAUSENAME_SIZE];
	char local_fid[CAUSENAME_SIZE];
	unsigned long rdm = 0;
	unsigned long flags;
	unsigned int hashid;
	int ret;

	if ((int)tag_id < 0 || tag_id > FB_MAX_TYPE || !_tag[tag_id])
		return -EINVAL;

	get_random_bytes(&rdm, sizeof(rdm));
	snprintf(str_hash_source, sizeof(str_hash_source), "%s %lu", str, rdm);
	hashid = bkdr_hash(str_hash_source, strlen(str_hash_source));
	snprintf(local_fid, sizeof(local_fid), "%u", hashid);

	spin_lock_irqsave(&fid_lock, flags);
	strscpy(fid, local_fid);
	spin_unlock_irqrestore(&fid_lock, flags);

	ret = snprintf(payload, sizeof(payload),
		       "NULL$$EventField@@%s$$FieldData@@%s$$detailData@@%s",
		       local_fid, str, _tag[tag_id]);
	pr_info("payload=%s, ret=%d\n", payload, ret);
	return oplus_kevent_fb(tag_id, event_id, payload);
}

static void oplus_kevent_fb_upload_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct bsp_fb_work_struct *bsp_kevent =
		container_of(dwork, struct bsp_fb_work_struct, dwork);
	char event_id[sizeof(bsp_kevent->event_id)];
	char reason[sizeof(bsp_kevent->reason)];
	unsigned long flags;
	int tag_id;

	spin_lock_irqsave(&bsp_kevent->lock, flags);
	tag_id = bsp_kevent->tag_id;
	strscpy(event_id, bsp_kevent->event_id);
	strscpy(reason, bsp_kevent->reason);
	spin_unlock_irqrestore(&bsp_kevent->lock, flags);

	oplus_subsystem_schedule_kevent_fb_work(tag_id, event_id, reason);
}

int oplus_kevent_fb_str(fb_tag tag_id, const char *event_id, unsigned char *str)
{
	unsigned long flags;

	if (!bsp_kevent_wq || !bsp_fb_dwork) {
		pr_err("%s: not initialized\n", __func__);
		return -ENODEV;
	}

	if (!event_id || !str || (int)tag_id < 0 || tag_id > FB_MAX_TYPE)
		return -EINVAL;

	spin_lock_irqsave(&bsp_fb_dwork->lock, flags);
	strscpy(bsp_fb_dwork->event_id, event_id);
	strscpy(bsp_fb_dwork->reason, (const char *)str);
	bsp_fb_dwork->tag_id = tag_id;
	spin_unlock_irqrestore(&bsp_fb_dwork->lock, flags);

	queue_delayed_work(bsp_kevent_wq, &bsp_fb_dwork->dwork, 1);

	return 0;
}
EXPORT_SYMBOL(oplus_kevent_fb_str);

static int fb_flush_thread(void *arg)
{
	struct packets_pool *pkts_pool = arg;
	struct packet *s, *tmp;
	unsigned long flags;
	LIST_HEAD(list_tmp);

	set_freezable();

	while (!kthread_should_stop()) {
		spin_lock_irqsave(&pkts_pool->wlock, flags);
		if (list_empty(&pkts_pool->packets)) {
			set_current_state(TASK_INTERRUPTIBLE);
			spin_unlock_irqrestore(&pkts_pool->wlock, flags);
			if (kthread_should_stop()) {
				__set_current_state(TASK_RUNNING);
				break;
			}
			schedule();
			try_to_freeze();
			continue;
		}
		list_splice_init(&pkts_pool->packets, &list_tmp);
		pkts_pool->count = 0;
		spin_unlock_irqrestore(&pkts_pool->wlock, flags);

		list_for_each_entry_safe(s, tmp, &list_tmp, list) {
			list_del_init(&s->list);
			if (s->pkt && fb_kevent_send_to_user(s->pkt) && s->retry > 0 &&
			    !kthread_should_stop()) {
				pr_debug("failed to send feedback %s\n", s->pkt->log_tag);
				s->retry--;
				spin_lock_irqsave(&pkts_pool->wlock, flags);
				if (pkts_pool->count < LIST_MAX) {
					list_add_tail(&s->list, &pkts_pool->packets);
					pkts_pool->count++;
					s = NULL;
				}
				spin_unlock_irqrestore(&pkts_pool->wlock, flags);
			}
			package_release(s);

			if (!kthread_should_stop())
				msleep_interruptible(20);
		}
	}

	__set_current_state(TASK_RUNNING);
	return 0;
}

/*
 * @format: tag_id:event_id:payload
 */
static ssize_t kernel_fb_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *lo)
{
	char *r_buf;
	char event_id[MAX_ID + 1];
	char *sep1, *sep2;
	size_t copy_len;
	size_t id_len;
	int tag_id;

	if (!count)
		return 0;

	r_buf = kzalloc(MAX_BUF_LEN, GFP_KERNEL);
	if (!r_buf)
		return -ENOMEM;

	copy_len = min(count, (size_t)MAX_BUF_LEN - 1);
	if (copy_from_user(r_buf, buf, copy_len)) {
		kfree(r_buf);
		return -EFAULT;
	}
	r_buf[copy_len] = '\0';

	tag_id = r_buf[0] - '0';
	if (tag_id < 0 || tag_id > FB_MAX_TYPE)
		goto exit;

	sep1 = strchr(r_buf, ':');
	if (!sep1)
		goto exit;
	sep2 = strchr(sep1 + 1, ':');
	if (!sep2)
		goto exit;

	id_len = min((size_t)(sep2 - (sep1 + 1)), (size_t)MAX_ID);
	memcpy(event_id, sep1 + 1, id_len);
	event_id[id_len] = '\0';

	oplus_kevent_fb(tag_id, event_id, (unsigned char *)(sep2 + 1));

exit:
	kfree(r_buf);
	return count;
}

static ssize_t kernel_fb_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	return 0;
}

static const struct proc_ops kern_fb_fops = {
	.proc_write	= kernel_fb_write,
	.proc_read	= kernel_fb_read,
	.proc_open	= simple_open,
	.proc_lseek	= noop_llseek,
};

static ssize_t crash_cause_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	char page[CAUSENAME_SIZE];
	unsigned long flags;
	ssize_t len;

	spin_lock_irqsave(&fid_lock, flags);
	len = strscpy(page, fid);
	spin_unlock_irqrestore(&fid_lock, flags);
	if (len < 0)
		len = sizeof(page) - 1;

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops crash_cause_fops = {
	.proc_read	= crash_cause_read,
	.proc_open	= simple_open,
	.proc_lseek	= default_llseek,
};

static int __init kernel_fb_init(void)
{
	struct task_struct *task;
	int ret;

	bsp_kevent_wq = alloc_workqueue("bsp_kevent_wq",
					WQ_FREEZABLE | WQ_UNBOUND, 1);
	if (!bsp_kevent_wq) {
		pr_err("bsp_kevent_wq alloc fail\n");
		return -ENOMEM;
	}

	bsp_fb_dwork = kzalloc(sizeof(*bsp_fb_dwork), GFP_KERNEL);
	if (!bsp_fb_dwork) {
		ret = -ENOMEM;
		goto err_destroy_wq;
	}

	spin_lock_init(&bsp_fb_dwork->lock);
	INIT_DELAYED_WORK(&bsp_fb_dwork->dwork, oplus_kevent_fb_upload_work);

	g_pkts = kzalloc(sizeof(*g_pkts), GFP_KERNEL);
	if (!g_pkts) {
		ret = -ENOMEM;
		goto err_free_dwork;
	}

	INIT_LIST_HEAD(&g_pkts->packets);
	spin_lock_init(&g_pkts->wlock);

	ret = genl_register_family(&oplus_fb_kevent_family);
	if (ret) {
		pr_err("genl_register_family failed, ret=%d\n", ret);
		goto err_free_pkts;
	}

	task = kthread_create(fb_flush_thread, g_pkts, "fb_flush");
	if (IS_ERR(task)) {
		ret = PTR_ERR(task);
		pr_err("kthread_create fb_flush failed, ret=%d\n", ret);
		goto err_unreg_genl;
	}
	g_pkts->flush_task = task;
	WRITE_ONCE(g_pkts->wlock_init, true);
	/*
	 * Start immediately so fb_flush enters TASK_INTERRUPTIBLE instead of
	 * remaining parked in kthread() TASK_UNINTERRUPTIBLE (hung_task risk).
	 */
	wake_up_process(task);

	kern_fb_entry = proc_create_data("kern_fb", 0664, NULL, &kern_fb_fops, NULL);
	if (!kern_fb_entry) {
		pr_err("failed to create kern_fb node\n");
		ret = -ENOMEM;
		goto err_stop_thread;
	}

	crash_cause_entry = proc_create_data("crash_cause", 0664, NULL,
					     &crash_cause_fops, NULL);
	if (!crash_cause_entry) {
		pr_err("failed to create crash_cause node\n");
		ret = -ENOMEM;
		goto err_remove_kern_fb;
	}

	register_reboot_notifier(&fb_reboot_nb);
	pr_info("%s ok\n", __func__);
	return 0;

err_remove_kern_fb:
	proc_remove(kern_fb_entry);
	kern_fb_entry = NULL;
err_stop_thread:
	WRITE_ONCE(g_pkts->wlock_init, false);
	kthread_stop(g_pkts->flush_task);
	g_pkts->flush_task = NULL;
err_unreg_genl:
	genl_unregister_family(&oplus_fb_kevent_family);
err_free_pkts:
	kfree(g_pkts);
	g_pkts = NULL;
err_free_dwork:
	kfree(bsp_fb_dwork);
	bsp_fb_dwork = NULL;
err_destroy_wq:
	destroy_workqueue(bsp_kevent_wq);
	bsp_kevent_wq = NULL;
	return ret;
}

static void __exit kernel_fb_exit(void)
{
	struct packet *s, *tmp;
	unsigned long flags;

	unregister_reboot_notifier(&fb_reboot_nb);

	proc_remove(crash_cause_entry);
	crash_cause_entry = NULL;
	proc_remove(kern_fb_entry);
	kern_fb_entry = NULL;

	if (bsp_fb_dwork)
		cancel_delayed_work_sync(&bsp_fb_dwork->dwork);

	if (bsp_kevent_wq) {
		destroy_workqueue(bsp_kevent_wq);
		bsp_kevent_wq = NULL;
	}

	kfree(bsp_fb_dwork);
	bsp_fb_dwork = NULL;

	if (g_pkts) {
		WRITE_ONCE(g_pkts->wlock_init, false);
		if (g_pkts->flush_task) {
			kthread_stop(g_pkts->flush_task);
			g_pkts->flush_task = NULL;
		}
		spin_lock_irqsave(&g_pkts->wlock, flags);
		list_for_each_entry_safe(s, tmp, &g_pkts->packets, list) {
			list_del(&s->list);
			package_release(s);
		}
		g_pkts->count = 0;
		spin_unlock_irqrestore(&g_pkts->wlock, flags);
	}

	genl_unregister_family(&oplus_fb_kevent_family);
	kfree(g_pkts);
	g_pkts = NULL;
}

module_init(kernel_fb_init);
module_exit(kernel_fb_exit);

MODULE_DESCRIPTION("OPLUS kernel feedback driver");
MODULE_LICENSE("GPL");
