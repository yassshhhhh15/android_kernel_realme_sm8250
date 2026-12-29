// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS network link scoring module for SM8250 Linux 6.18.
 *
 * Copyright (C) 2008-2026 Oplus Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "oplus_score: " fmt

#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/uidgid.h>
#include <net/dst.h>
#include <net/genetlink.h>
#include <net/inet_connection_sock.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <net/tcp.h>
#include <net/tcp_states.h>

#define IFNAME_LEN		IFNAMSIZ
#define OPLUS_TRUE		1
#define OPLUS_FALSE		0
#define REPORT_PERIOD		1
#define SCORE_WINDOW		3
#define OPLUS_UPLINK		1
#define OPLUS_DOWNLINK		0

#define MAX_LINK_NUM		4
#define FOREGROUND_UID_MAX_NUM	10

#define WORST_VIDEO_RTT_THRESH	1000
#define WORST_RTT_THRESH	400
#define WORSE_RTT_THRESH	300
#define NORMAL_RTT_THRESH	200
#define WORST_BASE_SCORE	59
#define WORSE_BASE_SCORE	70
#define NORMAL_BASE_SCORE	80
#define GOOD_BASE_SCORE		100

#define PACKET_PER_SEC		240
#define VIDEO_GOOD_RATE		400
#define SCORE_KEEP		3
#define VALID_RTT_THRESH	10

struct link_score_msg_st {
	u32 link_index;
	s32 uplink_score;
	s32 downlink_score;
	u32 uplink_srtt;
	u32 uplink_packets;
	u32 uplink_retrans_packets;
	u32 uplink_retrans_rate;
	u32 downlink_srtt;
	u32 downlink_packets;
	u32 downlink_retrans_packets;
	u32 downlink_retrans_rate;
	u32 downlink_rate;
};

struct score_param_st {
	u32 score_debug;
	u32 threshold_retansmit;
	u32 threshold_normal;
	u32 smooth_factor;
	u32 protect_score;
	u32 threshold_gap;
};

struct uplink_score_info_st {
	u32 link_index;
	u32 uplink_rtt_stamp;
	u32 uplink_retrans_packets;
	u32 uplink_packets;
	s32 uplink_score_save[SCORE_WINDOW];
	u32 uplink_score_index;
	u32 uplink_srtt;
	u32 uplink_rtt_num;
	u32 seq;
	s32 uplink_score_count;
	u32 uplink_nodata_count;
	char ifname[IFNAME_LEN];
};

struct downlink_score_info_st {
	u32 link_index;
	u32 downlink_update_stamp;
	u32 downlink_retrans_packets;
	u32 downlink_packets;
	s32 downlink_score_save[SCORE_WINDOW];
	u32 downlink_score_index;
	u32 downlink_srtt;
	u32 downlink_rtt_num;
	u32 seq;
	s32 downlink_score_count;
	u32 downlink_nodata_count;
	char ifname[IFNAME_LEN];
};

enum score_msg_type_et {
	OPLUS_SCORE_MSG_UNSPEC,
	OPLUS_SCORE_MSG_ENABLE,
	OPLUS_SCORE_MSG_FOREGROUND_ANDROID_UID,
	OPLUS_SCORE_MSG_REQUEST_SCORE,
	OPLUS_SCORE_MSG_ADD_LINK,
	OPLUS_SCORE_MSG_DEL_LINK,
	OPLUS_SCORE_MSG_CLEAR_LINK,
	OPLUS_SCORE_MSG_CONFIG,
	OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
	__OPLUS_SCORE_MSG_MAX,
};
#define OPLUS_SCORE_MSG_MAX (__OPLUS_SCORE_MSG_MAX - 1)

enum score_cmd_type_et {
	OPLUS_SCORE_CMD_UNSPEC,
	OPLUS_SCORE_CMD_DOWNLINK,
	__OPLUS_SCORE_CMD_MAX,
};

#define OPLUS_SCORE_FAMILY_VERSION	1
#define OPLUS_SCORE_FAMILY_NAME		"net_score"

static int oplus_score_uplink_num;
static int oplus_score_downlink_num;
static int oplus_score_enable_flag = 1;
static u32 oplus_score_foreground_uid[FOREGROUND_UID_MAX_NUM];
static u32 oplus_score_user_pid;

static DEFINE_SPINLOCK(foreground_uid_lock);
static DEFINE_SPINLOCK(uplink_score_lock);
static struct uplink_score_info_st uplink_score_info[MAX_LINK_NUM];
static DEFINE_SPINLOCK(downlink_score_lock);
static struct downlink_score_info_st downlink_score_info[MAX_LINK_NUM];
static DEFINE_MUTEX(oplus_score_ctrl_lock);
static DEFINE_SPINLOCK(score_timer_lock);
static DEFINE_STATIC_KEY_FALSE(oplus_score_active);
static bool score_timer_enabled;

static struct score_param_st oplus_score_param_info;
static struct ctl_table_header *oplus_score_table_hdr;
static struct timer_list oplus_score_report_timer;
static int oplus_score_debug;
static u32 para_rtt = 8;
static u32 para_rate = 8;
static u32 para_loss = 16;

/* For sysctl test interface */
static u32 test_foreground_uid;
static u32 test_link_index;

static int oplus_score_netlink_rcv_msg(struct sk_buff *skb,
				       struct genl_info *info);
static int oplus_score_send_netlink_msg(int msg_type, const void *payload,
					int payload_len);

static const struct genl_ops oplus_score_genl_ops[] = {
	{
		.cmd = OPLUS_SCORE_CMD_DOWNLINK,
		.flags = GENL_ADMIN_PERM,
		.doit = oplus_score_netlink_rcv_msg,
	},
};

static struct genl_family oplus_score_genl_family = {
	.name = OPLUS_SCORE_FAMILY_NAME,
	.version = OPLUS_SCORE_FAMILY_VERSION,
	.maxattr = OPLUS_SCORE_MSG_MAX,
	.module = THIS_MODULE,
	.ops = oplus_score_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_score_genl_ops),
	.resv_start_op = __OPLUS_SCORE_CMD_MAX,
};

/* Must be called with oplus_score_ctrl_lock held. */
static void oplus_score_update_active_state_locked(void)
{
	bool active = READ_ONCE(oplus_score_enable_flag) &&
		      (READ_ONCE(oplus_score_uplink_num) > 0 ||
		       READ_ONCE(oplus_score_downlink_num) > 0);

	if (active) {
		if (!static_key_enabled(&oplus_score_active))
			static_branch_enable(&oplus_score_active);
		spin_lock_bh(&score_timer_lock);
		if (!score_timer_enabled) {
			score_timer_enabled = true;
			mod_timer(&oplus_score_report_timer,
				  jiffies + REPORT_PERIOD * HZ);
		}
		spin_unlock_bh(&score_timer_lock);
	} else {
		if (static_key_enabled(&oplus_score_active))
			static_branch_disable(&oplus_score_active);
		spin_lock_bh(&score_timer_lock);
		score_timer_enabled = false;
		spin_unlock_bh(&score_timer_lock);
		timer_delete_sync(&oplus_score_report_timer);
	}
}

static s32 oplus_get_smooth_score(int slot, int flag)
{
	u32 score_sum = 0;
	int i, j = 0;

	if (slot < 0 || slot >= MAX_LINK_NUM)
		return -1;

	if (flag) {
		for (i = 0; i < SCORE_WINDOW; i++) {
			if (uplink_score_info[slot].uplink_score_save[i] > 0) {
				score_sum +=
					uplink_score_info[slot].uplink_score_save[i];
				j++;
			}
		}
	} else {
		for (i = 0; i < SCORE_WINDOW; i++) {
			if (downlink_score_info[slot].downlink_score_save[i] > 0) {
				score_sum +=
					downlink_score_info[slot].downlink_score_save[i];
				j++;
			}
		}
	}

	return j == 0 ? -1 : (s32)(score_sum / j);
}

static int oplus_update_score_count(int link, int score, int flag)
{
	int ret = OPLUS_FALSE;

	if (score == -1)
		return OPLUS_TRUE;

	if (flag) {
		if (score > WORSE_BASE_SCORE) {
			uplink_score_info[link].uplink_score_count++;
			if (uplink_score_info[link].uplink_score_count > SCORE_KEEP)
				uplink_score_info[link].uplink_score_count = SCORE_KEEP;
		} else if (score <= WORST_BASE_SCORE && score >= 0) {
			uplink_score_info[link].uplink_score_count--;
			if (uplink_score_info[link].uplink_score_count < -SCORE_KEEP)
				uplink_score_info[link].uplink_score_count = -SCORE_KEEP;
		}

		if ((score > WORST_BASE_SCORE &&
		     uplink_score_info[link].uplink_score_count >= 0) ||
		    (score <= WORST_BASE_SCORE &&
		     uplink_score_info[link].uplink_score_count <= 0))
			ret = OPLUS_TRUE;

		if (READ_ONCE(oplus_score_debug))
			pr_info("uplink_report=%d score=%d score_count=%d\n",
				ret, score,
				uplink_score_info[link].uplink_score_count);
	} else {
		if (score > WORSE_BASE_SCORE) {
			downlink_score_info[link].downlink_score_count++;
			if (downlink_score_info[link].downlink_score_count > SCORE_KEEP)
				downlink_score_info[link].downlink_score_count = SCORE_KEEP;
		} else if (score <= WORST_BASE_SCORE && score >= 0) {
			downlink_score_info[link].downlink_score_count--;
			if (downlink_score_info[link].downlink_score_count < -SCORE_KEEP)
				downlink_score_info[link].downlink_score_count = -SCORE_KEEP;
		}

		if ((score <= WORST_BASE_SCORE &&
		     downlink_score_info[link].downlink_score_count <= 0) ||
		    (score > WORST_BASE_SCORE &&
		     downlink_score_info[link].downlink_score_count >= 0))
			ret = OPLUS_TRUE;

		if (READ_ONCE(oplus_score_debug))
			pr_info("downlink_report=%d score=%d score_count=%d\n",
				ret, score,
				downlink_score_info[link].downlink_score_count);
	}

	return ret;
}

static void oplus_score_calc_and_report(void)
{
	u32 rate_param = READ_ONCE(para_rate);
	u32 loss_param = READ_ONCE(para_loss);
	u32 fg_uid0 = READ_ONCE(oplus_score_foreground_uid[0]);
	int debug = READ_ONCE(oplus_score_debug);
	struct link_score_msg_st link_score_msg;
	char ifname[IFNAME_LEN];
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++) {
		u32 uplink_index, downlink_index;
		u32 uplink_packets, uplink_retrans_packets, uplink_srtt;
		u32 downlink_packets, downlink_retrans_packets, downlink_srtt;
		s32 uplink_score, downlink_score;
		s32 uplink_smooth_score = -1;
		s32 downlink_smooth_score = -1;
		u32 uplink_seq, downlink_seq;
		u32 uplink_nodata_count, downlink_nodata_count;
		u32 uplink_total_packets, downlink_total_packets;
		u32 retrans_rate = 0;
		u32 index = 0;
		int uplink_report = 0, downlink_report = 0;
		int downlink_rate = 0;

		memset(&link_score_msg, 0, sizeof(link_score_msg));

		spin_lock_bh(&downlink_score_lock);
		if (downlink_score_info[i].link_index == 0) {
			spin_unlock_bh(&downlink_score_lock);
			continue;
		}
		downlink_index = downlink_score_info[i].link_index;
		downlink_packets = downlink_score_info[i].downlink_packets;
		downlink_retrans_packets =
			downlink_score_info[i].downlink_retrans_packets;
		downlink_total_packets =
			downlink_packets + downlink_retrans_packets;
		downlink_srtt = downlink_score_info[i].downlink_srtt;
		downlink_seq = downlink_score_info[i].seq;
		downlink_score_info[i].downlink_packets = 0;
		downlink_score_info[i].downlink_retrans_packets = 0;
		if (downlink_score_info[i].downlink_rtt_num)
			downlink_score_info[i].downlink_rtt_num = 1;
		downlink_nodata_count =
			downlink_score_info[i].downlink_nodata_count;
		spin_unlock_bh(&downlink_score_lock);

		spin_lock_bh(&uplink_score_lock);
		if (uplink_score_info[i].link_index == 0) {
			spin_unlock_bh(&uplink_score_lock);
			continue;
		}
		uplink_index = uplink_score_info[i].link_index;
		if (uplink_index != downlink_index) {
			pr_warn_ratelimited("link mismatch: up=%u down=%u\n",
					    uplink_index, downlink_index);
			spin_unlock_bh(&uplink_score_lock);
			continue;
		}
		strscpy(ifname, uplink_score_info[i].ifname, sizeof(ifname));
		uplink_packets = uplink_score_info[i].uplink_packets;
		uplink_retrans_packets =
			uplink_score_info[i].uplink_retrans_packets;
		uplink_total_packets = uplink_packets + uplink_retrans_packets;
		uplink_srtt = uplink_score_info[i].uplink_srtt;
		uplink_seq = uplink_score_info[i].seq;
		uplink_nodata_count = uplink_score_info[i].uplink_nodata_count;
		uplink_score_info[i].uplink_packets = 0;
		uplink_score_info[i].uplink_retrans_packets = 0;
		if (uplink_score_info[i].uplink_rtt_num)
			uplink_score_info[i].uplink_rtt_num = 1;

		if (uplink_total_packets == 0) {
			if (debug)
				pr_info("uplink no_data\n");
			uplink_score = -1;
			uplink_score_info[i].uplink_nodata_count++;
		} else {
			uplink_score_info[i].uplink_nodata_count = 0;
			retrans_rate = 100 * uplink_retrans_packets /
				       uplink_total_packets;
			if (uplink_packets > ((rate_param * PACKET_PER_SEC) >> 3)) {
				uplink_score = (s32)(GOOD_BASE_SCORE -
						     (retrans_rate * loss_param) / 8);
			} else if (uplink_srtt > WORST_VIDEO_RTT_THRESH) {
				uplink_score = (s32)(WORST_BASE_SCORE -
						     (WORST_BASE_SCORE * retrans_rate * loss_param) / 800);
			} else if (uplink_srtt > WORST_RTT_THRESH) {
				downlink_rate = downlink_packets * 1000 / uplink_srtt;
				if (downlink_rate == 0)
					uplink_score = -1;
				else if (downlink_rate > VIDEO_GOOD_RATE)
					uplink_score = (s32)(GOOD_BASE_SCORE -
							     (GOOD_BASE_SCORE * retrans_rate * loss_param) / 800);
				else if (downlink_rate > PACKET_PER_SEC)
					uplink_score = (s32)(NORMAL_BASE_SCORE -
							     (NORMAL_BASE_SCORE * retrans_rate * loss_param) / 800);
				else
					uplink_score = (s32)(WORST_BASE_SCORE -
							     (WORST_BASE_SCORE * retrans_rate * loss_param) / 800);
			} else if (uplink_srtt > WORSE_RTT_THRESH) {
				uplink_score = (s32)(WORSE_BASE_SCORE -
						     (WORSE_BASE_SCORE * retrans_rate * loss_param) / 800);
			} else if (uplink_srtt > NORMAL_RTT_THRESH) {
				uplink_score = (s32)(NORMAL_BASE_SCORE -
						     (NORMAL_BASE_SCORE * retrans_rate * loss_param) / 800);
			} else {
				uplink_score = (s32)(GOOD_BASE_SCORE -
						     (retrans_rate * loss_param) / 8);
			}
			if (uplink_score <= 0)
				uplink_score = 1;
		}

		uplink_report = oplus_update_score_count(i, uplink_score,
							 OPLUS_UPLINK);
		if (uplink_report) {
			index = uplink_score_info[i].uplink_score_index++ %
				SCORE_WINDOW;
			uplink_score_info[i].uplink_score_save[index] =
				uplink_score;
		}
		uplink_smooth_score = oplus_get_smooth_score(i, OPLUS_UPLINK);
		if (uplink_smooth_score == -1)
			uplink_report = 0;
		spin_unlock_bh(&uplink_score_lock);

		if ((debug || (uplink_smooth_score > 0 &&
			       uplink_smooth_score <= WORST_BASE_SCORE)) &&
		    net_ratelimit())
			pr_info("up_score: link=%u if=%s up_pack=%u up_retran=%u up_rtt=%u score=%d s_score=%d seq=%u uid=%u retrans_rate=%u index=%u nodata=%u\n",
				uplink_index, ifname, uplink_packets,
				uplink_retrans_packets, uplink_srtt,
				uplink_score, uplink_smooth_score, uplink_seq,
				fg_uid0, retrans_rate, index,
				uplink_nodata_count);

		link_score_msg.uplink_srtt = uplink_srtt;
		link_score_msg.uplink_packets = uplink_packets;
		link_score_msg.uplink_retrans_packets = uplink_retrans_packets;
		link_score_msg.uplink_retrans_rate = retrans_rate;

		retrans_rate = 0;
		if (downlink_total_packets == 0) {
			if (debug)
				pr_info("downlink no_data, if=%s\n", ifname);
			downlink_score = -1;
			spin_lock_bh(&downlink_score_lock);
			downlink_score_info[i].downlink_nodata_count++;
			spin_unlock_bh(&downlink_score_lock);
		} else {
			spin_lock_bh(&downlink_score_lock);
			downlink_score_info[i].downlink_nodata_count = 0;
			spin_unlock_bh(&downlink_score_lock);
			retrans_rate = 100 * downlink_retrans_packets /
				       downlink_total_packets;
			if (downlink_packets > ((rate_param * PACKET_PER_SEC) >> 3)) {
				downlink_score = (s32)(GOOD_BASE_SCORE -
						       (retrans_rate * loss_param) / 4);
			} else if (uplink_srtt > WORST_RTT_THRESH) {
				downlink_score = (s32)(WORST_BASE_SCORE -
						       (WORST_BASE_SCORE * retrans_rate * loss_param) / 800);
			} else {
				downlink_score = (s32)(100 -
						       (2 * downlink_retrans_packets * uplink_srtt) / 10);
			}

			if (downlink_score < 0)
				downlink_score = 1;
		}

		if (downlink_total_packets < 15 &&
		    downlink_score > WORST_BASE_SCORE)
			downlink_score = -1;

		spin_lock_bh(&downlink_score_lock);
		downlink_report = oplus_update_score_count(i, downlink_score,
							   OPLUS_DOWNLINK);
		if (downlink_report) {
			index = downlink_score_info[i].downlink_score_index++ %
				SCORE_WINDOW;
			downlink_score_info[i].downlink_score_save[index] =
				downlink_score;
		}
		downlink_smooth_score = oplus_get_smooth_score(i, OPLUS_DOWNLINK);
		if (downlink_smooth_score == -1)
			downlink_report = 0;
		spin_unlock_bh(&downlink_score_lock);

		if ((debug || (downlink_smooth_score > 0 &&
			       downlink_smooth_score <= WORST_BASE_SCORE)) &&
		    net_ratelimit())
			pr_info("down_score: link=%u if=%s down_pack=%u down_retran=%u rtt=%u score=%d s_score=%d seq=%u uid=%u retrans_rate=%u index=%u nodata=%u\n",
				downlink_index, ifname, downlink_packets,
				downlink_retrans_packets, uplink_srtt,
				downlink_score, downlink_smooth_score,
				downlink_seq, fg_uid0, retrans_rate, index,
				downlink_nodata_count);

		link_score_msg.downlink_srtt = downlink_srtt;
		link_score_msg.downlink_packets = downlink_packets;
		link_score_msg.downlink_retrans_packets =
			downlink_retrans_packets;
		link_score_msg.downlink_retrans_rate = retrans_rate;
		link_score_msg.downlink_rate = (u32)downlink_rate;

		if (uplink_report || downlink_report) {
			link_score_msg.link_index = uplink_index;
			link_score_msg.uplink_score =
				uplink_smooth_score == -1 ?
				downlink_smooth_score : uplink_smooth_score;
			link_score_msg.downlink_score =
				downlink_smooth_score == -1 ?
				uplink_smooth_score : downlink_smooth_score;

			oplus_score_send_netlink_msg(
				OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
				&link_score_msg, sizeof(link_score_msg));
			if ((debug ||
			     downlink_smooth_score <= WORST_BASE_SCORE ||
			     uplink_smooth_score <= WORST_BASE_SCORE) &&
			    net_ratelimit())
				pr_info("report_score: link=%u if=%s up_score=%d down_score=%d uid=%u ul_p=%d dl_p=%d\n",
					uplink_index, ifname,
					link_score_msg.uplink_score,
					link_score_msg.downlink_score,
					fg_uid0, uplink_report,
					downlink_report);
		}
	}
}

static void oplus_score_report_timer_function(struct timer_list *t)
{
	oplus_score_calc_and_report();

	spin_lock(&score_timer_lock);
	if (score_timer_enabled)
		mod_timer(&oplus_score_report_timer,
			  jiffies + REPORT_PERIOD * HZ);
	spin_unlock(&score_timer_lock);
}

static void oplus_score_report_timer_init(void)
{
	timer_setup(&oplus_score_report_timer,
		    oplus_score_report_timer_function, 0);
}

static void oplus_score_report_timer_del(void)
{
	spin_lock_bh(&score_timer_lock);
	score_timer_enabled = false;
	spin_unlock_bh(&score_timer_lock);
	timer_delete_sync(&oplus_score_report_timer);
}

static int genl_msg_prepare_usr_msg(u8 cmd, size_t size, u32 pid,
				    struct sk_buff **skbp)
{
	struct sk_buff *skb;
	void *hdr;

	skb = genlmsg_new(size, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	hdr = genlmsg_put(skb, pid, 0, &oplus_score_genl_family, 0, cmd);
	if (!hdr) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	*skbp = skb;
	return 0;
}

static int uplink_get_array_index_by_link_index(u32 link_index)
{
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (uplink_score_info[i].link_index == link_index)
			return i;
	}

	return -1;
}

static int downlink_get_array_index_by_link_index(u32 link_index)
{
	int i;

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (downlink_score_info[i].link_index == link_index)
			return i;
	}

	return -1;
}

static bool is_foreground_uid(u32 uid)
{
	bool match = false;
	int i;

	spin_lock(&foreground_uid_lock);
	for (i = 0; i < FOREGROUND_UID_MAX_NUM; i++) {
		if (uid == oplus_score_foreground_uid[i]) {
			match = true;
			break;
		}
	}
	spin_unlock(&foreground_uid_lock);

	return match;
}

static int oplus_score_send_netlink_msg(int msg_type, const void *payload,
					int payload_len)
{
	u32 pid = READ_ONCE(oplus_score_user_pid);
	struct sk_buff *skbuff;
	void *head;
	size_t size;
	int ret;

	if (!pid || payload_len < 0)
		return -ENOTCONN;

	size = nla_total_size(payload_len);
	ret = genl_msg_prepare_usr_msg(OPLUS_SCORE_CMD_DOWNLINK, size,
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
	if (ret < 0 && READ_ONCE(oplus_score_debug) && net_ratelimit())
		pr_warn("unicast failed for msg %d (pid=%u): %d\n",
			msg_type, pid, ret);

	return ret;
}

static u32 get_uid_from_sock(const struct sock *sk)
{
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return 0;

	return from_kuid_munged(&init_user_ns, sk_uid(sk));
}

static void oplus_score_uplink_stat(const struct sk_buff *skb,
				    const struct tcphdr *tcph,
				    const struct net_device *dev,
				    const struct sock *sk)
{
	const struct inet_connection_sock *icsk = inet_csk(sk);
	const struct tcp_sock *tp = tcp_sk(sk);
	u32 link_index = (u32)dev->ifindex;
	u32 srtt;
	int i;

	spin_lock_bh(&uplink_score_lock);
	i = uplink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		if (READ_ONCE(oplus_score_debug) && net_ratelimit())
			pr_info("upskb_linkerr: link=%u if=%s seq=%u ack=%u sport=%u dport=%u uid=%u\n",
				link_index, dev->name, ntohl(tcph->seq),
				ntohl(tcph->ack_seq), ntohs(tcph->source),
				ntohs(tcph->dest), get_uid_from_sock(sk));
		spin_unlock_bh(&uplink_score_lock);
		return;
	}

	if (icsk->icsk_ca_state >= TCP_CA_Recovery && tp->high_seq != 0 &&
	    before(ntohl(tcph->seq), tp->high_seq))
		uplink_score_info[i].uplink_retrans_packets++;
	else
		uplink_score_info[i].uplink_packets++;

	uplink_score_info[i].seq = ntohl(tcph->seq);
	srtt = (tp->srtt_us >> 3) / 1000;

	if (srtt > VALID_RTT_THRESH) {
		uplink_score_info[i].uplink_rtt_num++;
		uplink_score_info[i].uplink_srtt =
			(uplink_score_info[i].uplink_srtt *
			 (uplink_score_info[i].uplink_rtt_num - 1) + srtt) /
			uplink_score_info[i].uplink_rtt_num;
		uplink_score_info[i].uplink_rtt_stamp = (u32)jiffies;
	}
	spin_unlock_bh(&uplink_score_lock);
}

static bool is_downlink_retrans_pack(u32 skb_seq, const struct sock *sk)
{
	const struct inet_connection_sock *icsk = inet_csk(sk);
	const struct tcp_sock *tp = tcp_sk(sk);
	u32 now = (u32)jiffies;

	if (skb_seq == tp->rcv_nxt && !RB_EMPTY_ROOT(&tp->out_of_order_queue)) {
		unsigned int m = jiffies_to_msecs(now - icsk->icsk_ack.lrcvtime);

		if (tp->srtt_us != 0 && m > 50)
			return true;
	}

	return false;
}

static void oplus_score_downlink_stat(const struct sk_buff *skb,
				      const struct tcphdr *tcph,
				      const struct net_device *dev,
				      const struct sock *sk)
{
	const struct tcp_sock *tp = tcp_sk(sk);
	u32 link_index = (u32)dev->ifindex;
	u32 srtt;
	int i;

	spin_lock_bh(&downlink_score_lock);
	i = downlink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		if (READ_ONCE(oplus_score_debug) && net_ratelimit())
			pr_info("downskb_linkerr: link=%u if=%s seq=%u ack=%u sport=%u dport=%u uid=%u\n",
				link_index, dev->name, ntohl(tcph->seq),
				ntohl(tcph->ack_seq), ntohs(tcph->source),
				ntohs(tcph->dest), get_uid_from_sock(sk));
		spin_unlock_bh(&downlink_score_lock);
		return;
	}

	if (sk->sk_state != TCP_SYN_SENT &&
	    is_downlink_retrans_pack(ntohl(tcph->seq), sk))
		downlink_score_info[i].downlink_retrans_packets++;
	else
		downlink_score_info[i].downlink_packets++;

	downlink_score_info[i].seq = ntohl(tcph->seq);
	srtt = (tp->rcv_rtt_est.rtt_us >> 3) / 1000;

	if (srtt) {
		downlink_score_info[i].downlink_rtt_num++;
		downlink_score_info[i].downlink_srtt =
			(downlink_score_info[i].downlink_srtt *
			 (downlink_score_info[i].downlink_rtt_num - 1) + srtt) /
			downlink_score_info[i].downlink_rtt_num;
		downlink_score_info[i].downlink_update_stamp = (u32)jiffies;
	}
	spin_unlock_bh(&downlink_score_lock);
}

static bool skb_v4_check(const struct sk_buff *skb,
			 const struct nf_hook_state *state,
			 struct tcphdr *tcph_buf,
			 const struct tcphdr **tcph_out,
			 const struct net_device **dev_out,
			 const struct sock **sk_out)
{
	struct iphdr iph_buf;
	const struct iphdr *iph;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;
	u32 uid;

	if (!skb || skb->protocol != htons(ETH_P_IP))
		return false;

	if (!skb_transport_header_was_set(skb))
		return false;

	iph = skb_header_pointer(skb, skb_network_offset(skb),
				 sizeof(*iph), &iph_buf);
	if (!iph || iph->ihl < 5 || iph->protocol != IPPROTO_TCP)
		return false;

	tcph = skb_header_pointer(skb, skb_transport_offset(skb),
				  sizeof(*tcph), tcph_buf);
	if (!tcph || tcph->doff < 5)
		return false;

	sk = skb_to_full_sk(skb);
	if (!sk || sk->sk_state > TCP_SYN_SENT)
		return false;

	/* Skip pure ACKs */
	if (ntohs(iph->tot_len) == (iph->ihl + tcph->doff) * 4 &&
	    !tcph->syn && !tcph->fin)
		return false;

	uid = get_uid_from_sock(sk);
	if (uid == 0 || !is_foreground_uid(uid))
		return false;

	dev = skb->dev ? skb->dev :
		(state ? (state->out ? state->out : state->in) : NULL);
	if (!dev)
		return false;

	*tcph_out = tcph;
	*dev_out = dev;
	*sk_out = sk;
	return true;
}

static bool skb_v6_check(const struct sk_buff *skb,
			 const struct nf_hook_state *state,
			 struct tcphdr *tcph_buf,
			 const struct tcphdr **tcph_out,
			 const struct net_device **dev_out,
			 const struct sock **sk_out)
{
	struct ipv6hdr ip6h_buf;
	const struct ipv6hdr *ip6h;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;
	u32 uid;

	if (!skb || skb->protocol != htons(ETH_P_IPV6))
		return false;

	if (!skb_transport_header_was_set(skb))
		return false;

	ip6h = skb_header_pointer(skb, skb_network_offset(skb),
				  sizeof(*ip6h), &ip6h_buf);
	if (!ip6h || ip6h->nexthdr != NEXTHDR_TCP)
		return false;

	tcph = skb_header_pointer(skb, skb_transport_offset(skb),
				  sizeof(*tcph), tcph_buf);
	if (!tcph || tcph->doff < 5)
		return false;

	sk = skb_to_full_sk(skb);
	if (!sk || sk->sk_state > TCP_SYN_SENT)
		return false;

	/* Skip pure ACKs */
	if (ntohs(ip6h->payload_len) == tcph->doff * 4 &&
	    !tcph->syn && !tcph->fin)
		return false;

	uid = get_uid_from_sock(sk);
	if (uid == 0 || !is_foreground_uid(uid))
		return false;

	dev = skb->dev ? skb->dev :
		(state ? (state->out ? state->out : state->in) : NULL);
	if (!dev)
		return false;

	*tcph_out = tcph;
	*dev_out = dev;
	*sk_out = sk;
	return true;
}

static unsigned int oplus_score_postrouting_hook4(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct tcphdr tcph_buf;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;

	if (!static_branch_unlikely(&oplus_score_active))
		return NF_ACCEPT;

	if (!skb_v4_check(skb, state, &tcph_buf, &tcph, &dev, &sk))
		return NF_ACCEPT;

	oplus_score_uplink_stat(skb, tcph, dev, sk);
	return NF_ACCEPT;
}

static unsigned int oplus_score_postrouting_hook6(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct tcphdr tcph_buf;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;

	if (!static_branch_unlikely(&oplus_score_active))
		return NF_ACCEPT;

	if (!skb_v6_check(skb, state, &tcph_buf, &tcph, &dev, &sk))
		return NF_ACCEPT;

	oplus_score_uplink_stat(skb, tcph, dev, sk);
	return NF_ACCEPT;
}

static unsigned int oplus_score_input_hook4(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct tcphdr tcph_buf;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;

	if (!static_branch_unlikely(&oplus_score_active))
		return NF_ACCEPT;

	if (!skb_v4_check(skb, state, &tcph_buf, &tcph, &dev, &sk))
		return NF_ACCEPT;

	oplus_score_downlink_stat(skb, tcph, dev, sk);
	return NF_ACCEPT;
}

static unsigned int oplus_score_input_hook6(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct tcphdr tcph_buf;
	const struct tcphdr *tcph;
	const struct net_device *dev;
	const struct sock *sk;

	if (!static_branch_unlikely(&oplus_score_active))
		return NF_ACCEPT;

	if (!skb_v6_check(skb, state, &tcph_buf, &tcph, &dev, &sk))
		return NF_ACCEPT;

	oplus_score_downlink_stat(skb, tcph, dev, sk);
	return NF_ACCEPT;
}

static struct nf_hook_ops oplus_score_netfilter_ops[] __read_mostly = {
	{
		.hook		= oplus_score_postrouting_hook4,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
	{
		.hook		= oplus_score_input_hook4,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
	{
		.hook		= oplus_score_postrouting_hook6,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
	{
		.hook		= oplus_score_input_hook6,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
};

static int oplus_score_enable(const struct nlattr *nla)
{
	u32 val;

	if (nla_len(nla) < sizeof(val))
		return -EINVAL;

	memcpy(&val, nla_data(nla), sizeof(val));
	mutex_lock(&oplus_score_ctrl_lock);
	WRITE_ONCE(oplus_score_enable_flag, val ? 1 : 0);
	oplus_score_update_active_state_locked();
	mutex_unlock(&oplus_score_ctrl_lock);

	pr_info("enable_flag=%u\n", val ? 1 : 0);
	return 0;
}

static void oplus_score_set_foreground_uid_vals(const u32 *uids, int num)
{
	int i;

	if (num <= 0 || num > FOREGROUND_UID_MAX_NUM)
		return;

	spin_lock_bh(&foreground_uid_lock);
	memset(oplus_score_foreground_uid, 0,
	       sizeof(oplus_score_foreground_uid));
	for (i = 0; i < num; i++)
		oplus_score_foreground_uid[i] = uids[i];
	spin_unlock_bh(&foreground_uid_lock);

	if (READ_ONCE(oplus_score_debug)) {
		for (i = 0; i < num; i++)
			pr_info("add uid num=%d index=%d uid=%u\n",
				num, i, uids[i]);
	}

	spin_lock_bh(&uplink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		uplink_score_info[i].uplink_retrans_packets = 0;
		uplink_score_info[i].uplink_packets = 0;
		uplink_score_info[i].uplink_nodata_count = 0;
		if (uplink_score_info[i].uplink_rtt_num)
			uplink_score_info[i].uplink_rtt_num = 1;
	}
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		downlink_score_info[i].downlink_retrans_packets = 0;
		downlink_score_info[i].downlink_packets = 0;
		downlink_score_info[i].downlink_nodata_count = 0;
	}
	spin_unlock_bh(&downlink_score_lock);
}

static int oplus_score_set_foreground_uid(const struct nlattr *nla)
{
	u32 uids[FOREGROUND_UID_MAX_NUM];
	u32 num;

	if (nla_len(nla) < sizeof(num))
		return -EINVAL;

	memcpy(&num, nla_data(nla), sizeof(num));
	if (num == 0 || num > FOREGROUND_UID_MAX_NUM) {
		pr_warn("foreground uid num out of range: %u\n", num);
		return -EINVAL;
	}

	if (nla_len(nla) < (1 + num) * sizeof(u32))
		return -EINVAL;

	memcpy(uids, (const u8 *)nla_data(nla) + sizeof(u32),
	       num * sizeof(u32));
	oplus_score_set_foreground_uid_vals(uids, (int)num);
	return 0;
}

static int oplus_score_request_score(const struct nlattr *nla)
{
	struct link_score_msg_st link_score_msg;
	u32 link_index;
	int i;

	if (nla_len(nla) < sizeof(link_index))
		return -EINVAL;

	memcpy(&link_index, nla_data(nla), sizeof(link_index));
	memset(&link_score_msg, 0, sizeof(link_score_msg));

	spin_lock_bh(&uplink_score_lock);
	i = uplink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&uplink_score_lock);
		return -ENOENT;
	}
	link_score_msg.uplink_score = oplus_get_smooth_score(i, OPLUS_UPLINK);
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	i = downlink_get_array_index_by_link_index(link_index);
	if (i < 0) {
		spin_unlock_bh(&downlink_score_lock);
		return -ENOENT;
	}
	link_score_msg.downlink_score =
		oplus_get_smooth_score(i, OPLUS_DOWNLINK);
	spin_unlock_bh(&downlink_score_lock);

	link_score_msg.link_index = link_index;
	pr_info("request_report: link=%u uscore=%d dscore=%d\n",
		link_index, link_score_msg.uplink_score,
		link_score_msg.downlink_score);
	oplus_score_send_netlink_msg(OPLUS_SCORE_MSG_REPORT_NETWORK_SCORE,
				     &link_score_msg, sizeof(link_score_msg));
	return 0;
}

static void oplus_score_add_uplink(u32 link_index, const struct net_device *dev)
{
	int i, j;

	if (oplus_score_uplink_num >= MAX_LINK_NUM) {
		pr_warn("uplink num reached max\n");
		return;
	}

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (uplink_score_info[i].link_index == link_index) {
			pr_warn("uplink already exists, index=%u\n",
				link_index);
			return;
		}
	}

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (uplink_score_info[i].link_index != 0)
			continue;

		memset(&uplink_score_info[i], 0,
		       sizeof(struct uplink_score_info_st));
		uplink_score_info[i].link_index = link_index;
		strscpy(uplink_score_info[i].ifname, dev->name, IFNAME_LEN);
		for (j = 0; j < SCORE_WINDOW; j++)
			uplink_score_info[i].uplink_score_save[j] = -1;
		WRITE_ONCE(oplus_score_uplink_num, oplus_score_uplink_num + 1);
		pr_info("up add_link finish: link_index=%u slot=%d count=%d\n",
			link_index, i, oplus_score_uplink_num);
		break;
	}
}

static void oplus_score_add_downlink(u32 link_index,
				     const struct net_device *dev)
{
	int i, j;

	if (oplus_score_downlink_num >= MAX_LINK_NUM) {
		pr_warn("downlink num reached max\n");
		return;
	}

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (downlink_score_info[i].link_index == link_index) {
			pr_warn("downlink already exists, index=%u\n",
				link_index);
			return;
		}
	}

	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (downlink_score_info[i].link_index != 0)
			continue;

		memset(&downlink_score_info[i], 0,
		       sizeof(struct downlink_score_info_st));
		downlink_score_info[i].link_index = link_index;
		strscpy(downlink_score_info[i].ifname, dev->name, IFNAME_LEN);
		for (j = 0; j < SCORE_WINDOW; j++)
			downlink_score_info[i].downlink_score_save[j] = -1;
		WRITE_ONCE(oplus_score_downlink_num,
			   oplus_score_downlink_num + 1);
		pr_info("down add_link finish: link_index=%u slot=%d count=%d\n",
			link_index, i, oplus_score_downlink_num);
		break;
	}
}

static int oplus_score_add_link_id(u32 link_index)
{
	struct net_device *dev;

	if (link_index == 0) {
		pr_warn("add_link: link index is 0\n");
		return -EINVAL;
	}

	dev = dev_get_by_index(&init_net, (int)link_index);
	if (!dev) {
		pr_warn("add_link: dev not found, index=%u\n", link_index);
		return -ENODEV;
	}

	mutex_lock(&oplus_score_ctrl_lock);
	spin_lock_bh(&uplink_score_lock);
	oplus_score_add_uplink(link_index, dev);
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	oplus_score_add_downlink(link_index, dev);
	spin_unlock_bh(&downlink_score_lock);

	oplus_score_update_active_state_locked();
	mutex_unlock(&oplus_score_ctrl_lock);

	dev_put(dev);
	return 0;
}

static int oplus_score_add_link(const struct nlattr *nla)
{
	u32 link_index;

	if (nla_len(nla) < sizeof(link_index))
		return -EINVAL;

	memcpy(&link_index, nla_data(nla), sizeof(link_index));
	return oplus_score_add_link_id(link_index);
}

static int oplus_score_del_link_id(u32 link_index)
{
	int i;

	if (link_index == 0) {
		pr_warn("del_link: link index is 0\n");
		return -EINVAL;
	}

	mutex_lock(&oplus_score_ctrl_lock);
	spin_lock_bh(&uplink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (uplink_score_info[i].link_index == link_index) {
			memset(&uplink_score_info[i], 0,
			       sizeof(struct uplink_score_info_st));
			if (oplus_score_uplink_num > 0)
				WRITE_ONCE(oplus_score_uplink_num,
					   oplus_score_uplink_num - 1);
		}
	}
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	for (i = 0; i < MAX_LINK_NUM; i++) {
		if (downlink_score_info[i].link_index == link_index) {
			memset(&downlink_score_info[i], 0,
			       sizeof(struct downlink_score_info_st));
			if (oplus_score_downlink_num > 0)
				WRITE_ONCE(oplus_score_downlink_num,
					   oplus_score_downlink_num - 1);
		}
	}
	spin_unlock_bh(&downlink_score_lock);

	oplus_score_update_active_state_locked();
	mutex_unlock(&oplus_score_ctrl_lock);
	return 0;
}

static int oplus_score_del_link(const struct nlattr *nla)
{
	u32 link_index;

	if (nla_len(nla) < sizeof(link_index))
		return -EINVAL;

	memcpy(&link_index, nla_data(nla), sizeof(link_index));
	return oplus_score_del_link_id(link_index);
}

static void oplus_score_clear_link(void)
{
	mutex_lock(&oplus_score_ctrl_lock);
	spin_lock_bh(&uplink_score_lock);
	memset(uplink_score_info, 0, sizeof(uplink_score_info));
	WRITE_ONCE(oplus_score_uplink_num, 0);
	spin_unlock_bh(&uplink_score_lock);

	spin_lock_bh(&downlink_score_lock);
	memset(downlink_score_info, 0, sizeof(downlink_score_info));
	WRITE_ONCE(oplus_score_downlink_num, 0);
	spin_unlock_bh(&downlink_score_lock);

	oplus_score_update_active_state_locked();
	mutex_unlock(&oplus_score_ctrl_lock);
}

static int oplus_score_config(const struct nlattr *nla)
{
	struct score_param_st config;

	if (nla_len(nla) < sizeof(config))
		return -EINVAL;

	memcpy(&config, nla_data(nla), sizeof(config));
	spin_lock_bh(&uplink_score_lock);
	oplus_score_param_info = config;
	spin_unlock_bh(&uplink_score_lock);
	WRITE_ONCE(oplus_score_debug, (int)config.score_debug);
	return 0;
}

static int oplus_score_netlink_rcv_msg(struct sk_buff *skb,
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
		WRITE_ONCE(oplus_score_user_pid, info->snd_portid);

	if (READ_ONCE(oplus_score_debug))
		pr_info("rx attr=%u len=%u portid=%u\n",
			nla_type(nla), nla_len(nla), info->snd_portid);

	switch (nla_type(nla)) {
	case OPLUS_SCORE_MSG_ENABLE:
		ret = oplus_score_enable(nla);
		break;
	case OPLUS_SCORE_MSG_FOREGROUND_ANDROID_UID:
		ret = oplus_score_set_foreground_uid(nla);
		break;
	case OPLUS_SCORE_MSG_REQUEST_SCORE:
		ret = oplus_score_request_score(nla);
		break;
	case OPLUS_SCORE_MSG_ADD_LINK:
		ret = oplus_score_add_link(nla);
		break;
	case OPLUS_SCORE_MSG_DEL_LINK:
		ret = oplus_score_del_link(nla);
		break;
	case OPLUS_SCORE_MSG_CLEAR_LINK:
		oplus_score_clear_link();
		break;
	case OPLUS_SCORE_MSG_CONFIG:
		ret = oplus_score_config(nla);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int oplus_score_netlink_init(void)
{
	int ret;

	ret = genl_register_family(&oplus_score_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       OPLUS_SCORE_FAMILY_NAME, ret);
		return ret;
	}

	pr_info("genl_register_family complete, id=%d\n",
		oplus_score_genl_family.id);
	return 0;
}

static void oplus_score_netlink_exit(void)
{
	genl_unregister_family(&oplus_score_genl_family);
}

static int proc_set_test_foreground_uid(const struct ctl_table *ctl, int write,
					void *buffer, size_t *lenp,
					loff_t *ppos)
{
	u32 uid;
	int ret;

	ret = proc_douintvec(ctl, write, buffer, lenp, ppos);
	if (ret == 0 && write) {
		uid = READ_ONCE(test_foreground_uid);
		if (uid)
			oplus_score_set_foreground_uid_vals(&uid, 1);
	}

	return ret;
}

static int proc_set_test_link_index(const struct ctl_table *ctl, int write,
				    void *buffer, size_t *lenp, loff_t *ppos)
{
	u32 old_link_index = READ_ONCE(test_link_index);
	u32 new_link_index;
	int ret;

	ret = proc_douintvec(ctl, write, buffer, lenp, ppos);
	if (ret == 0 && write) {
		new_link_index = READ_ONCE(test_link_index);
		if (new_link_index)
			oplus_score_add_link_id(new_link_index);
		else if (old_link_index)
			oplus_score_del_link_id(old_link_index);
	}

	return ret;
}

static struct ctl_table oplus_score_sysctl_table[] = {
	{
		.procname	= "oplus_score_debug",
		.data		= &oplus_score_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "oplus_para_rtt",
		.data		= &para_rtt,
		.maxlen		= sizeof(u32),
		.mode		= 0644,
		.proc_handler	= proc_douintvec,
	},
	{
		.procname	= "oplus_score_para_rate",
		.data		= &para_rate,
		.maxlen		= sizeof(u32),
		.mode		= 0644,
		.proc_handler	= proc_douintvec,
	},
	{
		.procname	= "oplus_score_para_loss",
		.data		= &para_loss,
		.maxlen		= sizeof(u32),
		.mode		= 0644,
		.proc_handler	= proc_douintvec,
	},
	{
		.procname	= "test_foreground_uid",
		.data		= &test_foreground_uid,
		.maxlen		= sizeof(u32),
		.mode		= 0644,
		.proc_handler	= proc_set_test_foreground_uid,
	},
	{
		.procname	= "test_link_index",
		.data		= &test_link_index,
		.maxlen		= sizeof(u32),
		.mode		= 0644,
		.proc_handler	= proc_set_test_link_index,
	},
};

static int oplus_score_sysctl_init(void)
{
	oplus_score_table_hdr = register_net_sysctl_sz(
		&init_net, "net/oplus_score",
		oplus_score_sysctl_table,
		ARRAY_SIZE(oplus_score_sysctl_table));
	return oplus_score_table_hdr ? 0 : -ENOMEM;
}

static void oplus_score_sysctl_exit(void)
{
	if (oplus_score_table_hdr) {
		unregister_net_sysctl_table(oplus_score_table_hdr);
		oplus_score_table_hdr = NULL;
	}
}

static void oplus_score_param_init(void)
{
	oplus_score_uplink_num = 0;
	oplus_score_downlink_num = 0;
	oplus_score_enable_flag = 1;
	oplus_score_user_pid = 0;
	memset(oplus_score_foreground_uid, 0,
	       sizeof(oplus_score_foreground_uid));
	memset(uplink_score_info, 0, sizeof(uplink_score_info));
	memset(downlink_score_info, 0, sizeof(downlink_score_info));
	oplus_score_param_info.score_debug = 0;
	oplus_score_param_info.threshold_retansmit = 10;
	oplus_score_param_info.threshold_normal = 100;
	oplus_score_param_info.smooth_factor = 20;
	oplus_score_param_info.protect_score = 60;
	oplus_score_param_info.threshold_gap = 5;
}

static int __init oplus_score_init(void)
{
	int ret;

	oplus_score_param_init();
	oplus_score_report_timer_init();

	ret = oplus_score_netlink_init();
	if (ret)
		return ret;

	ret = oplus_score_sysctl_init();
	if (ret) {
		pr_err("sysctl init failed: %d\n", ret);
		goto err_unreg_genl;
	}

	ret = nf_register_net_hooks(&init_net, oplus_score_netfilter_ops,
				    ARRAY_SIZE(oplus_score_netfilter_ops));
	if (ret) {
		pr_err("nf_register_net_hooks failed: %d\n", ret);
		goto err_unreg_sysctl;
	}

	/* Timer remains disarmed until a link is registered and enabled. */
	pr_info("init success\n");
	return 0;

err_unreg_sysctl:
	oplus_score_sysctl_exit();
err_unreg_genl:
	oplus_score_netlink_exit();
	return ret;
}

static void __exit oplus_score_fini(void)
{
	/* Unhook netfilter and stop timer before tearing down sysctl/genl. */
	nf_unregister_net_hooks(&init_net, oplus_score_netfilter_ops,
				ARRAY_SIZE(oplus_score_netfilter_ops));
	oplus_score_report_timer_del();
	oplus_score_sysctl_exit();
	oplus_score_netlink_exit();
	WRITE_ONCE(oplus_score_user_pid, 0);
	pr_info("exit\n");
}

module_init(oplus_score_init);
module_exit(oplus_score_fini);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS network link score module");
