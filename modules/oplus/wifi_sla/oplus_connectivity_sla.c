// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS Connectivity SLA (Smart Link Aggregation) module for SM8250 Linux 6.18.
 *
 * Preserves the ColorOS generic netlink ABI (oplus_sla) and net/oplus_sla
 * sysctl interface without modifying core ath11k or rmnet drivers.
 * Both netfilter hooks are gated behind a static key that stays disabled until
 * userspace enables SLA, ensuring zero packet overhead and zero idle wakeups.
 *
 * Copyright (C) 2008-2021 OPLUS Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "oplus_connectivity_sla: " fmt

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/ip.h>
#include <linux/jump_label.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nf_conntrack_common.h>
#include <linux/netfilter/xt_state.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netlink.h>
#include <linux/random.h>
#include <linux/rwlock.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/tcp.h>
#include <linux/types.h>
#include <linux/uidgid.h>
#include <net/dst.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/netlink.h>
#include <net/sock.h>
#include <net/tcp.h>

#define sla_dbg(fmt, ...)						\
	do {								\
		if (READ_ONCE(oplus_sla_debug))				\
			pr_info(fmt, ##__VA_ARGS__);			\
	} while (0)

#define IFACE_NUM		3
#define WLAN0_INDEX		0
#define WLAN1_INDEX		1
#define CELL_INDEX		2

#define MAIN_WLAN		WLAN0_INDEX
#define SECOND_WLAN		WLAN1_INDEX

#define MAIN_WLAN_MARK		WLAN0_MARK
#define SECOND_WLAN_MARK	WLAN1_MARK

#define MARK_MASK		0x0fff
#define CT_MARK_APP_TYPE_MASK	0x00f00000
#define CT_MARK_APP_TYPE_OFFSET	20
#define PRE_BOUND_MARK_BIT	0x10000

#define TIMESTAMP_ERROR_THRESHOLD	10

#define GAME_NUM		7
#define IFACE_LEN		16
#define WHITE_APP_NUM		64
#define DUAL_STA_APP_NUM	256

#define UID_MASK		100000
#define INIT_APP_TYPE		0
#define UNKNOWN_APP_TYPE	0xf
#define SLA_APP			11
#define DUAL_STA_APP		12

#define OPLUS_SLA_FAMILY_VERSION	1
#define OPLUS_SLA_FAMILY		"oplus_sla"

enum {
	OPLUS_SLA_CMD_UNSPEC			= 1,
	OPLUS_SLA_CMD_SET_ANDROID_PID		= 2,
	OPLUS_SLA_CMD_ENABLE			= 3,
	OPLUS_SLA_CMD_DISABLE			= 4,
	OPLUS_SLA_CMD_IFACE_CHANGED		= 5,
	OPLUS_SLA_CMD_SET_WHITE_LIST_APP	= 6,
	OPLUS_SLA_CMD_SET_DUAL_STA_LIST_APP	= 7,
	OPLUS_SLA_CMD_SET_GAME_LIST_APP		= 8,
	OPLUS_SLA_CMD_SET_VIDEO_LIST_APP	= 9,
	OPLUS_SLA_CMD_CHANGE_GAME_NETWORK	= 10,
	OPLUS_SLA_CMD_CHANGE_VIDEO_APP_NETWORK	= 11,
	OPLUS_SLA_CMD_CHANGE_DNS_NETWORK	= 12,
	OPLUS_SLA_CMD_UPDATE_WEIGHT		= 13,
	OPLUS_SLA_CMD_SET_KERNEL_DEBUG		= 14,
	OPLUS_SLA_CMD_CHANGE_VPN_STATE		= 15,
	OPLUS_SLA_CMD_CHANGE_DEFAULT_NETWORK	= 16,
	OPLUS_SLA_ENABLED_EVENT			= 18,
	OPLUS_SLA_DISABLED_EVENT		= 19,
	OPLUS_SLA_GAME_NETWORK_CHANGED_EVENT	= 20,
	OPLUS_SLA_CMD_SET_DOWNLOAD_LIST_APP	= 21,
	OPLUS_SLA_CMD_SET_DOWNLOAD_WEIGHT	= 22,
	__SLA_MSG_MAX,
};
#define OPLUS_SLA_MSG_MAX	(__SLA_MSG_MAX - 1)

enum {
	OPLUS_SLA_UNSPEC,
	OPLUS_SLA_CMD_DOWNLINK,
	OPLUS_SLA_CMD_UPLINK,
	__OPLUS_SLA_CMD_MAX,
};

struct oplus_dev_info {
	int if_up;
	int weight;
	u32 mark;
	char dev_name[IFACE_LEN];
};

struct dual_sta_weight {
	int main_weight;
	int second_weight;
};

struct oplus_white_app_info {
	u32 count;
	u32 uid[WHITE_APP_NUM];
};

struct oplus_dual_sta_info {
	u32 count;
	u32 uid[DUAL_STA_APP_NUM];
};

struct oplus_sla_game_info {
	u32 game_type;
	u32 uid;
	u32 mark;
};

enum {
	SLA_SKB_ACCEPT,
	SLA_SKB_CONTINUE,
	SLA_SKB_MARKED,
	SLA_SKB_REMARK,
	SLA_SKB_DROP,
};

enum {
	GAME_UNSPEC = 0,
	GAME_WZRY = 1,
	GAME_CJZC,
	GAME_QJCJ,
	GAME_HYXD_NM,
	GAME_HYXD,
	GAME_HYXD_ALI,
};

enum {
	WLAN0_MARK_BIT = 8,
	WLAN0_MARK = (1 << WLAN0_MARK_BIT),

	WLAN1_MARK_BIT = 9,
	WLAN1_MARK = (1 << WLAN1_MARK_BIT),

	CELL_MARK_BIT = 10,
	CELL_MARK = (1 << CELL_MARK_BIT),
};

enum {
	SLA_MODE_INIT = 0,
	SLA_MODE_DUAL_WIFI = 1,
	SLA_MODE_WIFI_CELL = 2,
	SLA_MODE_DUAL_WIFI_CELL = 3,
	SLA_MODE_RESERVE = 4,
};

static DEFINE_STATIC_KEY_FALSE(oplus_sla_active);
static DEFINE_MUTEX(oplus_sla_key_lock);
static bool oplus_sla_key_enabled;

static DEFINE_RWLOCK(sla_lock);
static DEFINE_RWLOCK(sla_game_lock);

static u32 oplus_sla_netlink_pid;
static int oplus_sla_enable_status;
static int oplus_sla_debug;
static int oplus_sla_def_net;		/* WLAN0->0 WLAN1->1 CELL->2 */
static int sla_work_mode = SLA_MODE_INIT;
static int dns_network = WLAN0_INDEX;
static int video_app_network = WLAN0_INDEX;
static int game_mark;			/* for sysctl debug override */
static int oplus_sla_vpn_connected;

static struct dual_sta_weight download_weight = {
	.main_weight = 100,
	.second_weight = 0,
};

static struct oplus_dev_info oplus_sla_info[IFACE_NUM];
static struct oplus_white_app_info white_app_list;
static struct oplus_dual_sta_info dual_wifi_app_list;
static struct oplus_dual_sta_info download_app_list;
static struct oplus_dual_sta_info video_app_list;
static struct oplus_sla_game_info game_info[GAME_NUM];

static u32 main_wlan_count;
static u32 second_wlan_count;
static atomic_t ts_error_count = ATOMIC_INIT(0);

static struct ctl_table_header *oplus_sla_table_hdr;

static void oplus_sla_sync_active_key(void)
{
	bool want;

	mutex_lock(&oplus_sla_key_lock);
	want = READ_ONCE(oplus_sla_enable_status) != 0;
	if (want && !oplus_sla_key_enabled) {
		static_branch_enable(&oplus_sla_active);
		oplus_sla_key_enabled = true;
	} else if (!want && oplus_sla_key_enabled) {
		static_branch_disable(&oplus_sla_active);
		oplus_sla_key_enabled = false;
	}
	mutex_unlock(&oplus_sla_key_lock);
}

static bool is_same_app(u32 source_app_uid, u32 target_app_uid)
{
	return (source_app_uid % UID_MASK) == (target_app_uid % UID_MASK);
}

static u32 get_app_type(const struct nf_conn *ct)
{
	if (!ct)
		return 0;

	return (READ_ONCE(ct->mark) & CT_MARK_APP_TYPE_MASK) >>
		CT_MARK_APP_TYPE_OFFSET;
}

static void set_app_type(struct nf_conn *ct, u32 type)
{
	u32 mark;

	if (!ct)
		return;

	mark = READ_ONCE(ct->mark);
	mark = (mark & ~CT_MARK_APP_TYPE_MASK) |
		((type << CT_MARK_APP_TYPE_OFFSET) & CT_MARK_APP_TYPE_MASK);
	WRITE_ONCE(ct->mark, mark);
}

static u32 get_ct_mark(const struct nf_conn *ct)
{
	if (!ct)
		return 0;

	return READ_ONCE(ct->mark) & MARK_MASK;
}

static void set_ct_mark(struct nf_conn *ct, u32 new_mark)
{
	u32 mark;

	if (!ct)
		return;

	mark = READ_ONCE(ct->mark);
	mark = (mark & ~MARK_MASK) | (new_mark & MARK_MASK);
	WRITE_ONCE(ct->mark, mark);
}

static bool sla_get_l4_ports(const struct sk_buff *skb,
			     const struct iphdr *iph,
			     __be16 *sport, __be16 *dport)
{
	__be16 _ports[2];
	const __be16 *ports;

	if (!iph || iph->ihl < 5)
		return false;
	if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
		return false;

	ports = skb_header_pointer(skb, iph->ihl * 4, sizeof(_ports), _ports);
	if (!ports)
		return false;

	*sport = ports[0];
	*dport = ports[1];
	return true;
}

static void print_stream_info(const struct sk_buff *skb,
			      const struct nf_hook_state *state)
{
	const struct iphdr *iph;
	const struct nf_conn *ct;
	const struct net_device *dev;
	const struct sock *sk;
	enum ip_conntrack_info ctinfo;
	const unsigned char *dstip;
	__be16 sport = 0, dport = 0;
	u32 uid;

	if (!READ_ONCE(oplus_sla_debug) || !skb || !state)
		return;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct || ctinfo != IP_CT_NEW)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return;

	iph = ip_hdr(skb);
	if (!sla_get_l4_ports(skb, iph, &sport, &dport))
		return;

	dev = state->out ? state->out :
		(skb_dst(skb) ? skb_dst(skb)->dev : NULL);
	uid = from_kuid_munged(&init_user_ns, sk_uid(sk));
	dstip = (const unsigned char *)&iph->daddr;

	pr_info("enable[%d] vpn[%d] uid[%u] proto[%u] sport[%u] dport[%u] dst[%pI4] dev[%s] mark[%x] ct_mark[%x] app_type[%u]\n",
		READ_ONCE(oplus_sla_enable_status),
		READ_ONCE(oplus_sla_vpn_connected),
		uid, iph->protocol, ntohs(sport), ntohs(dport),
		dstip, dev ? dev->name : "null",
		skb->mark, get_ct_mark(ct), get_app_type(ct));
}

static bool is_skb_pre_bound(const struct sk_buff *skb)
{
	return (skb->mark & PRE_BOUND_MARK_BIT) != 0;
}

static bool is_sla_white_or_game_app(const struct nf_conn *ct)
{
	u32 app_type = get_app_type(ct);

	return (app_type > 0 && app_type < GAME_NUM) || app_type == SLA_APP;
}

static bool is_dual_sta_white_app(struct nf_conn *ct,
				  const struct sk_buff *skb,
				  kuid_t *app_uid)
{
	const struct sock *sk;
	kuid_t uid;
	u32 uid_val;
	u32 app_type;
	u32 i;
	bool matched = false;

	sk = skb_to_full_sk(skb);
	if (sk) {
		uid = sk_uid(sk);
		*app_uid = uid;
	}

	app_type = get_app_type(ct);
	if (app_type == DUAL_STA_APP)
		return true;

	if (app_type == UNKNOWN_APP_TYPE || !sk)
		return false;

	uid_val = from_kuid_munged(&init_user_ns, *app_uid);

	read_lock_bh(&sla_lock);
	for (i = 0; i < dual_wifi_app_list.count; i++) {
		if (dual_wifi_app_list.uid[i] &&
		    is_same_app(uid_val, dual_wifi_app_list.uid[i])) {
			matched = true;
			break;
		}
	}
	read_unlock_bh(&sla_lock);

	if (matched) {
		set_app_type(ct, DUAL_STA_APP);
		return true;
	}

	return false;
}

static bool is_download_app(kuid_t app_uid)
{
	bool matched = false;
	u32 i;

	if (!uid_valid(app_uid))
		return false;

	read_lock_bh(&sla_lock);
	for (i = 0; i < download_app_list.count; i++) {
		kuid_t uid;

		if (!download_app_list.uid[i])
			continue;

		uid = make_kuid(&init_user_ns, download_app_list.uid[i]);
		if (uid_eq(app_uid, uid)) {
			matched = true;
			break;
		}
	}
	read_unlock_bh(&sla_lock);

	return matched;
}

static bool is_video_app(kuid_t app_uid)
{
	u32 app_uid_val;
	bool matched = false;
	u32 i;

	if (!uid_valid(app_uid))
		return false;

	app_uid_val = from_kuid_munged(&init_user_ns, app_uid);

	read_lock_bh(&sla_lock);
	for (i = 0; i < video_app_list.count; i++) {
		if (video_app_list.uid[i] &&
		    is_same_app(video_app_list.uid[i], app_uid_val)) {
			matched = true;
			break;
		}
	}
	read_unlock_bh(&sla_lock);

	if (matched)
		sla_dbg("video app uid=%u\n", app_uid_val);

	return matched;
}

static int mark_video_app(kuid_t app_uid, struct nf_conn *ct,
			  struct sk_buff *skb)
{
	int work_mode = READ_ONCE(sla_work_mode);
	int video_net = READ_ONCE(video_app_network);
	u32 choose_mark = 0;

	if (work_mode == SLA_MODE_DUAL_WIFI && is_video_app(app_uid)) {
		if (video_net == MAIN_WLAN)
			choose_mark = MAIN_WLAN_MARK;
		else if (video_net == SECOND_WLAN)
			choose_mark = SECOND_WLAN_MARK;
	}

	if (choose_mark) {
		skb->mark = choose_mark;
		set_ct_mark(ct, skb->mark);
		return SLA_SKB_MARKED;
	}

	return SLA_SKB_CONTINUE;
}

static int mark_download_app(struct sock *sk, kuid_t app_uid,
			     struct nf_conn *ct, struct sk_buff *skb)
{
	int work_mode = READ_ONCE(sla_work_mode);
	u32 choose_mark = 0;

	if (work_mode == SLA_MODE_DUAL_WIFI && is_download_app(app_uid)) {
		u32 total;
		u32 main_w;
		u32 second_w;

		write_lock_bh(&sla_lock);
		total = main_wlan_count + second_wlan_count;
		main_w = (u32)download_weight.main_weight;
		second_w = (u32)download_weight.second_weight;

		if (total == 0 ||
		    (u64)main_wlan_count * second_w <
		    (u64)second_wlan_count * main_w) {
			choose_mark = MAIN_WLAN_MARK;
			main_wlan_count++;
		} else {
			choose_mark = SECOND_WLAN_MARK;
			second_wlan_count++;
		}
		write_unlock_bh(&sla_lock);
	}

	if (choose_mark) {
		skb->mark = choose_mark;
		set_ct_mark(ct, skb->mark);
		if (sk)
			WRITE_ONCE(sk->sk_mark, skb->mark);
		return SLA_SKB_MARKED;
	}

	return SLA_SKB_CONTINUE;
}

static bool dst_is_lan_ip(const struct sk_buff *skb)
{
	const struct iphdr *iph = ip_hdr(skb);
	const unsigned char *dstip;

	if (!iph)
		return false;

	dstip = (const unsigned char *)&iph->daddr;
	return dstip[0] == 10 ||
		(dstip[0] == 192 && dstip[1] == 168) ||
		(dstip[0] == 172 && dstip[1] >= 16 && dstip[1] <= 31);
}

static int sla_skb_reroute(struct sk_buff *skb,
			   const struct nf_hook_state *state)
{
	int err = ip_route_me_harder(state->net, state->sk, skb, RTN_UNSPEC);

	if (err < 0)
		return NF_DROP_ERR(err);

	return NF_ACCEPT;
}

static u32 get_skb_mark_by_weight_locked(void)
{
	u32 sla_random = get_random_u32() & 0x7FFFFFFF;
	int i;

	/*
	 * 0x147AE15 = 0x7FFFFFFF / 100 + 1; weights are integer percentages
	 * in [0, 100] to avoid floating point in kernel space.
	 */
	for (i = 0; i < IFACE_NUM; i++) {
		if (oplus_sla_info[i].if_up && oplus_sla_info[i].weight > 0) {
			u32 threshold = 0x147AE15U *
					(u32)oplus_sla_info[i].weight;

			if (sla_random < threshold)
				return oplus_sla_info[i].mark;
		}
	}

	return oplus_sla_info[MAIN_WLAN].mark;
}

static int dns_skb_need_sla(struct nf_conn *ct, struct sk_buff *skb)
{
	const struct iphdr *iph = ip_hdr(skb);
	int work_mode = READ_ONCE(sla_work_mode);
	int dns_net = READ_ONCE(dns_network);
	u32 dns_ct_mark = MAIN_WLAN_MARK;
	__be16 sport = 0, dport = 0;
	int ret = SLA_SKB_ACCEPT;

	if (!sla_get_l4_ports(skb, iph, &sport, &dport))
		return SLA_SKB_CONTINUE;
	if (ntohs(dport) != 53)
		return SLA_SKB_CONTINUE;

	if (work_mode == SLA_MODE_DUAL_WIFI) {
		if (dns_net != 0) {
			dns_ct_mark = SECOND_WLAN_MARK;
			skb->mark = SECOND_WLAN_MARK;
			ret = SLA_SKB_MARKED;
		}
	} else if (work_mode == SLA_MODE_WIFI_CELL) {
		if (dns_net != 0) {
			dns_ct_mark = CELL_MARK;
			skb->mark = CELL_MARK;
		}
	}

	set_ct_mark(ct, dns_ct_mark);
	return ret;
}

static bool is_game_app_skb(struct nf_conn *ct, const struct sk_buff *skb)
{
	u32 app_type = get_app_type(ct);
	const struct sock *sk;
	u32 uid_val;
	u32 matched_mark = 0;
	u32 matched_idx = 0;
	int override_mark;
	int i;

	if (app_type > 0 && app_type < GAME_NUM)
		return true;

	if (app_type != INIT_APP_TYPE)
		return false;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return false;

	uid_val = from_kuid_munged(&init_user_ns, sk_uid(sk));

	read_lock_bh(&sla_game_lock);
	for (i = 1; i < GAME_NUM; i++) {
		if (game_info[i].uid &&
		    is_same_app(uid_val, game_info[i].uid)) {
			matched_idx = (u32)i;
			matched_mark = game_info[i].mark;
			break;
		}
	}
	read_unlock_bh(&sla_game_lock);

	if (!matched_idx)
		return false;

	override_mark = READ_ONCE(game_mark);
	set_app_type(ct, matched_idx);
	set_ct_mark(ct, override_mark ? (u32)override_mark : matched_mark);
	return true;
}

static int detect_game_skb(const struct sk_buff *skb)
{
	enum ip_conntrack_info ctinfo;
	struct nf_conn *ct;

	if (READ_ONCE(oplus_sla_vpn_connected))
		return SLA_SKB_CONTINUE;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return SLA_SKB_ACCEPT;

	is_game_app_skb(ct, skb);
	return SLA_SKB_CONTINUE;
}

static void detect_white_list_app_skb(const struct sk_buff *skb)
{
	enum ip_conntrack_info ctinfo;
	struct nf_conn *ct;
	const struct sock *sk;
	u32 app_type;
	u32 uid_val;
	u32 i;
	bool matched = false;
	int work_mode = READ_ONCE(sla_work_mode);

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return;

	app_type = get_app_type(ct);
	if (work_mode != SLA_MODE_DUAL_WIFI && app_type == DUAL_STA_APP) {
		set_app_type(ct, INIT_APP_TYPE);
		app_type = INIT_APP_TYPE;
	}

	if (app_type != INIT_APP_TYPE)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return;

	uid_val = from_kuid_munged(&init_user_ns, sk_uid(sk));

	read_lock_bh(&sla_lock);
	for (i = 0; i < white_app_list.count; i++) {
		if (white_app_list.uid[i] &&
		    is_same_app(uid_val, white_app_list.uid[i])) {
			matched = true;
			break;
		}
	}
	read_unlock_bh(&sla_lock);

	if (matched) {
		set_app_type(ct, SLA_APP);
		return;
	}

	if (work_mode != SLA_MODE_DUAL_WIFI)
		set_app_type(ct, UNKNOWN_APP_TYPE);
}

static int mark_game_app_skb(struct nf_conn *ct, struct sk_buff *skb,
			     enum ip_conntrack_info ctinfo)
{
	u32 app_type = get_app_type(ct);
	const struct iphdr *iph;
	__be16 sport = 0, dport = 0;
	u32 ct_mark;
	u32 target_mark;
	int override_mark;

	if (app_type == 0 || app_type >= GAME_NUM)
		return SLA_SKB_CONTINUE;

	if (app_type != GAME_WZRY && app_type != GAME_CJZC)
		return SLA_SKB_ACCEPT;

	iph = ip_hdr(skb);
	if (!sla_get_l4_ports(skb, iph, &sport, &dport))
		return SLA_SKB_ACCEPT;

	ct_mark = get_ct_mark(ct) & MARK_MASK;

	if (app_type == GAME_CJZC && iph->protocol == IPPROTO_TCP &&
	    ((XT_STATE_BIT(ctinfo) & XT_STATE_BIT(IP_CT_ESTABLISHED)) ||
	     (XT_STATE_BIT(ctinfo) & XT_STATE_BIT(IP_CT_RELATED)))) {
		if (ct_mark == MAIN_WLAN_MARK)
			return SLA_SKB_ACCEPT;
		if (ct_mark == CELL_MARK) {
			skb->mark = CELL_MARK;
			return SLA_SKB_MARKED;
		}
	}

	override_mark = READ_ONCE(game_mark);
	if (override_mark) {
		target_mark = (u32)override_mark;
	} else {
		read_lock_bh(&sla_game_lock);
		target_mark = game_info[app_type].mark;
		read_unlock_bh(&sla_game_lock);
	}

	skb->mark = target_mark;
	if (ct_mark && skb->mark && ct_mark != skb->mark) {
		sla_dbg("reset game ct proto=%u sport=%u dying=%d confirmed=%d type=%u ct_mark=%x skb_mark=%x\n",
			iph->protocol, ntohs(sport),
			nf_ct_is_dying(ct), nf_ct_is_confirmed(ct),
			app_type, ct_mark, skb->mark);

		if (!nf_ct_is_dying(ct) && nf_ct_is_confirmed(ct)) {
			nf_ct_kill(ct);
			return SLA_SKB_DROP;
		}

		skb->mark = ct_mark;
		return SLA_SKB_MARKED;
	}

	if (!ct_mark)
		set_ct_mark(ct, skb->mark);

	return SLA_SKB_MARKED;
}

static int sla_mark_skb(struct sk_buff *skb, const struct nf_hook_state *state)
{
	int work_mode = READ_ONCE(sla_work_mode);
	enum ip_conntrack_info ctinfo;
	kuid_t app_uid = INVALID_UID;
	struct nf_conn *ct;
	struct sock *sk;
	int ret;

	if (READ_ONCE(oplus_sla_def_net) == CELL_INDEX)
		return NF_ACCEPT;

	if (work_mode == SLA_MODE_INIT)
		return NF_ACCEPT;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return NF_ACCEPT;

	ret = dns_skb_need_sla(ct, skb);
	if (ret == SLA_SKB_ACCEPT)
		return NF_ACCEPT;
	if (ret == SLA_SKB_MARKED)
		goto sla_reroute;

	if (is_skb_pre_bound(skb) || dst_is_lan_ip(skb))
		return NF_ACCEPT;

	if (work_mode == SLA_MODE_WIFI_CELL && !is_sla_white_or_game_app(ct))
		return NF_ACCEPT;

	if (work_mode == SLA_MODE_DUAL_WIFI &&
	    !is_dual_sta_white_app(ct, skb, &app_uid) &&
	    !is_download_app(app_uid))
		return NF_ACCEPT;

	if (work_mode == SLA_MODE_WIFI_CELL) {
		ret = mark_game_app_skb(ct, skb, ctinfo);
		if (ret == SLA_SKB_MARKED)
			goto sla_reroute;
		if (ret == SLA_SKB_ACCEPT)
			return NF_ACCEPT;
		if (ret == SLA_SKB_DROP)
			return NF_DROP;
	}

	if (ctinfo == IP_CT_NEW) {
		sk = skb_to_full_sk(skb);
		if (sk) {
			if (!uid_valid(app_uid))
				app_uid = sk_uid(sk);

			ret = mark_download_app(sk, app_uid, ct, skb);
			if (ret == SLA_SKB_MARKED)
				goto sla_reroute;

			ret = mark_video_app(app_uid, ct, skb);
			if (ret == SLA_SKB_MARKED)
				goto sla_reroute;

			read_lock_bh(&sla_lock);
			skb->mark = get_skb_mark_by_weight_locked();
			read_unlock_bh(&sla_lock);
			set_ct_mark(ct, skb->mark);
			sla_dbg("new flow skb->mark=%x ct_mark=%x\n",
				skb->mark, get_ct_mark(ct));
		}
	} else if ((XT_STATE_BIT(ctinfo) & XT_STATE_BIT(IP_CT_ESTABLISHED)) ||
		   (XT_STATE_BIT(ctinfo) & XT_STATE_BIT(IP_CT_RELATED))) {
		skb->mark = get_ct_mark(ct) & MARK_MASK;
	}

	if (!skb->mark || skb->mark == MAIN_WLAN_MARK)
		return NF_ACCEPT;

sla_reroute:
	return sla_skb_reroute(skb, state);
}

static unsigned int oplus_sla_output_hook(void *priv, struct sk_buff *skb,
					  const struct nf_hook_state *state)
{
	int ret = NF_ACCEPT;

	if (!static_branch_unlikely(&oplus_sla_active))
		return NF_ACCEPT;

	if (READ_ONCE(oplus_sla_vpn_connected) ||
	    !READ_ONCE(oplus_sla_enable_status))
		goto out;

	if (detect_game_skb(skb) == SLA_SKB_ACCEPT)
		goto out;

	detect_white_list_app_skb(skb);
	ret = sla_mark_skb(skb, state);

out:
	print_stream_info(skb, state);
	return ret;
}

static void handle_timestamp_error_case(const struct sk_buff *skb,
					const struct nf_hook_state *state)
{
	const struct iphdr *iph;
	const struct tcphdr *th;
	struct tcphdr _th;
	const __be32 *ptr;
	__be32 _opt[3];
	const struct sock *sk;
	const struct tcp_sock *tp;
	unsigned int thoff;
	u32 rcv_tsecr;

	if (!skb || !state || !state->net)
		return;

	iph = ip_hdr(skb);
	if (!iph || iph->protocol != IPPROTO_TCP || iph->ihl < 5)
		return;

	thoff = iph->ihl * 4;
	th = skb_header_pointer(skb, thoff, sizeof(_th), &_th);
	if (!th || !th->ack || !th->syn)
		return;

	if (th->doff * 4 < sizeof(struct tcphdr) + TCPOLEN_TSTAMP_ALIGNED)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) ||
	    sk->sk_state == TCP_TIME_WAIT ||
	    sk->sk_state == TCP_NEW_SYN_RECV)
		return;

	tp = tcp_sk(sk);
	ptr = skb_header_pointer(skb, thoff + sizeof(struct tcphdr),
				 sizeof(_opt), _opt);
	if (!ptr)
		return;

	if (ptr[0] != htonl((TCPOPT_NOP << 24) | (TCPOPT_NOP << 16) |
			    (TCPOPT_TIMESTAMP << 8) | TCPOLEN_TIMESTAMP))
		return;

	if (!ptr[2])
		return;

	rcv_tsecr = ntohl(ptr[2]) - tp->tsoffset;
	if (!rcv_tsecr)
		return;

	if (!between(rcv_tsecr, tp->retrans_stamp, tcp_time_stamp_ts(tp))) {
		int cnt = atomic_inc_return(&ts_error_count);

		sla_dbg("timestamp error count=%d\n", cnt);
		if (cnt >= TIMESTAMP_ERROR_THRESHOLD) {
			sla_dbg("timestamp error: disable tcp timestamps\n");
			WRITE_ONCE(state->net->ipv4.sysctl_tcp_timestamps, 0);
			atomic_set(&ts_error_count, 0);
		}
	} else {
		atomic_dec_if_positive(&ts_error_count);
	}
}

static unsigned int oplus_sla_input_hook(void *priv, struct sk_buff *skb,
					 const struct nf_hook_state *state)
{
	if (!static_branch_unlikely(&oplus_sla_active))
		return NF_ACCEPT;

	if (!READ_ONCE(oplus_sla_enable_status) ||
	    READ_ONCE(oplus_sla_vpn_connected))
		return NF_ACCEPT;

	handle_timestamp_error_case(skb, state);
	return NF_ACCEPT;
}

static struct nf_hook_ops oplus_sla_ops[] __read_mostly = {
	{
		.hook		= oplus_sla_output_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_OUT,
		/* Must run before mangle DNAT reroutes DNS packets. */
		.priority	= NF_IP_PRI_CONNTRACK + 1,
	},
	{
		.hook		= oplus_sla_input_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= NF_IP_PRI_FILTER + 1,
	},
};

static int oplus_sla_genl_nlmsg_handle(struct sk_buff *skb,
				       struct genl_info *info);

#define OPLUS_SLA_POLICY_BIN_RANGE(_min, _max) \
	NLA_POLICY_RANGE(NLA_BINARY, (_min), (_max))
#define OPLUS_SLA_POLICY_BIN_EXACT(_len) \
	NLA_POLICY_EXACT_LEN(_len)
#define OPLUS_SLA_POLICY_UPLINK_ONLY \
	{ .type = NLA_REJECT }

static const struct nla_policy oplus_sla_genl_policy[OPLUS_SLA_MSG_MAX + 1] = {
	[OPLUS_SLA_CMD_UNSPEC]                   = OPLUS_SLA_POLICY_UPLINK_ONLY,
	[OPLUS_SLA_CMD_SET_ANDROID_PID]          = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_ENABLE]                   = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_DISABLE]                  = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_IFACE_CHANGED]            = OPLUS_SLA_POLICY_BIN_RANGE(
							2 * sizeof(int) + 1,
							2 * sizeof(int) + IFACE_LEN),
	[OPLUS_SLA_CMD_SET_WHITE_LIST_APP]       = OPLUS_SLA_POLICY_BIN_RANGE(
							sizeof(u32),
							sizeof(u32) * (WHITE_APP_NUM + 1)),
	[OPLUS_SLA_CMD_SET_DUAL_STA_LIST_APP]    = OPLUS_SLA_POLICY_BIN_RANGE(
							sizeof(u32),
							sizeof(u32) * (DUAL_STA_APP_NUM + 1)),
	[OPLUS_SLA_CMD_SET_GAME_LIST_APP]        = OPLUS_SLA_POLICY_BIN_EXACT(2 * sizeof(u32)),
	[OPLUS_SLA_CMD_SET_VIDEO_LIST_APP]       = OPLUS_SLA_POLICY_BIN_RANGE(
							sizeof(u32),
							sizeof(u32) * (DUAL_STA_APP_NUM + 1)),
	[OPLUS_SLA_CMD_CHANGE_GAME_NETWORK]      = OPLUS_SLA_POLICY_BIN_EXACT(2 * sizeof(u32)),
	[OPLUS_SLA_CMD_CHANGE_VIDEO_APP_NETWORK] = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_CHANGE_DNS_NETWORK]       = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_UPDATE_WEIGHT]            = OPLUS_SLA_POLICY_BIN_EXACT(3 * sizeof(int)),
	[OPLUS_SLA_CMD_SET_KERNEL_DEBUG]         = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_CHANGE_VPN_STATE]         = { .type = NLA_U32 },
	[OPLUS_SLA_CMD_CHANGE_DEFAULT_NETWORK]   = { .type = NLA_U32 },
	[17]                                     = OPLUS_SLA_POLICY_UPLINK_ONLY,
	[OPLUS_SLA_ENABLED_EVENT]                = OPLUS_SLA_POLICY_UPLINK_ONLY,
	[OPLUS_SLA_DISABLED_EVENT]               = OPLUS_SLA_POLICY_UPLINK_ONLY,
	[OPLUS_SLA_GAME_NETWORK_CHANGED_EVENT]   = OPLUS_SLA_POLICY_UPLINK_ONLY,
	[OPLUS_SLA_CMD_SET_DOWNLOAD_LIST_APP]    = OPLUS_SLA_POLICY_BIN_RANGE(
							sizeof(u32),
							sizeof(u32) * (DUAL_STA_APP_NUM + 1)),
	[OPLUS_SLA_CMD_SET_DOWNLOAD_WEIGHT]      = OPLUS_SLA_POLICY_BIN_EXACT(2 * sizeof(int)),
};

static const struct genl_ops oplus_sla_genl_ops[] = {
	{
		.cmd = OPLUS_SLA_CMD_DOWNLINK,
		.flags = GENL_ADMIN_PERM,
		.doit = oplus_sla_genl_nlmsg_handle,
	},
};

static struct genl_family oplus_sla_genl_family = {
	.name = OPLUS_SLA_FAMILY,
	.version = OPLUS_SLA_FAMILY_VERSION,
	.maxattr = OPLUS_SLA_MSG_MAX,
	.module = THIS_MODULE,
	.policy = oplus_sla_genl_policy,
	.ops = oplus_sla_genl_ops,
	.n_ops = ARRAY_SIZE(oplus_sla_genl_ops),
	.resv_start_op = __OPLUS_SLA_CMD_MAX,
};

static int oplus_sla_send_to_user(int msg_type, const void *payload,
				  int payload_len)
{
	u32 pid = READ_ONCE(oplus_sla_netlink_pid);
	struct sk_buff *skb;
	void *head;
	int ret;

	if (!pid || payload_len < 0)
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, pid, 0, &oplus_sla_genl_family, 0,
			   OPLUS_SLA_CMD_UPLINK);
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
	if (ret < 0)
		sla_dbg("unicast msg %d failed (pid=%u): %d\n",
			msg_type, pid, ret);

	return ret;
}

static int read_u32_attr(const struct nlattr *nla, u32 *val)
{
	if (!nla || nla_len(nla) < sizeof(*val))
		return -EINVAL;

	memcpy(val, nla_data(nla), sizeof(*val));
	return 0;
}

static int oplus_sla_copy_uid_list(const struct nlattr *nla, u32 *out_count,
				   u32 *out_uids, u32 max_count,
				   const char *label)
{
	u32 count;
	size_t required;

	if (!nla || nla_len(nla) < sizeof(u32))
		return -EINVAL;

	memcpy(&count, nla_data(nla), sizeof(u32));
	if (count > max_count)
		return -EINVAL;

	required = sizeof(u32) * (size_t)(count + 1);
	if ((size_t)nla_len(nla) < required)
		return -EINVAL;

	write_lock_bh(&sla_lock);
	memset(out_uids, 0, sizeof(u32) * max_count);
	*out_count = count;
	if (count > 0)
		memcpy(out_uids, (const u8 *)nla_data(nla) + sizeof(u32),
		       sizeof(u32) * count);
	write_unlock_bh(&sla_lock);

	sla_dbg("updated %s list: count=%u\n", label, count);
	return 0;
}

static int oplus_sla_set_android_pid(const struct genl_info *info)
{
	if (!info || !info->snd_portid)
		return -EINVAL;

	WRITE_ONCE(oplus_sla_netlink_pid, info->snd_portid);
	sla_dbg("set android pid=%u\n", info->snd_portid);
	return 0;
}

static int oplus_sla_iface_changed(const struct nlattr *nla)
{
	const u8 *raw;
	int header[2];
	int index;
	int up;
	size_t name_avail;
	size_t name_len;
	const char *name;
	char tmp_name[IFACE_LEN];
	u32 mark = 0;

	if (!nla || nla_len(nla) < 2 * sizeof(int) + 1)
		return -EINVAL;

	raw = nla_data(nla);
	memcpy(header, raw, sizeof(header));
	index = header[0];
	up = header[1];

	if (index < 0 || index >= IFACE_NUM) {
		pr_err("invalid interface index %d\n", index);
		return -EINVAL;
	}

	name = (const char *)(raw + sizeof(header));
	name_avail = (size_t)nla_len(nla) - sizeof(header);
	name_len = strnlen(name, min_t(size_t, name_avail, IFACE_LEN - 1));
	memcpy(tmp_name, name, name_len);
	tmp_name[name_len] = '\0';

	sla_dbg("iface_changed index=%d up=%d ifname=%s\n",
		index, up, tmp_name);

	write_lock_bh(&sla_lock);
	if (up) {
		if (index == MAIN_WLAN)
			mark = MAIN_WLAN_MARK;
		else if (index == SECOND_WLAN)
			mark = SECOND_WLAN_MARK;
		else if (index == CELL_INDEX)
			mark = CELL_MARK;

		oplus_sla_info[index].if_up = 1;
		oplus_sla_info[index].mark = mark;
		memcpy(oplus_sla_info[index].dev_name, tmp_name, IFACE_LEN);
	} else {
		memset(&oplus_sla_info[index], 0,
		       sizeof(oplus_sla_info[index]));
	}
	write_unlock_bh(&sla_lock);

	return 0;
}

static int oplus_sla_set_game_app_uid(const struct nlattr *nla)
{
	u32 pair[2];

	if (!nla || nla_len(nla) < sizeof(pair))
		return -EINVAL;

	memcpy(pair, nla_data(nla), sizeof(pair));
	if (pair[0] >= GAME_NUM)
		return -EINVAL;

	write_lock_bh(&sla_game_lock);
	game_info[pair[0]].uid = pair[1];
	game_info[pair[0]].game_type = pair[0];
	game_info[pair[0]].mark = MAIN_WLAN_MARK;
	write_unlock_bh(&sla_game_lock);

	sla_dbg("set game app index=%u uid=%u\n", pair[0], pair[1]);
	return 0;
}

static void init_game_info(void)
{
	int i;

	write_lock_bh(&sla_game_lock);
	for (i = 1; i < GAME_NUM; i++)
		game_info[i].mark = MAIN_WLAN_MARK;
	write_unlock_bh(&sla_game_lock);

	sla_dbg("reset game info marks\n");
}

static int oplus_sla_change_game_network(const struct nlattr *nla)
{
	u32 data[2];
	u32 game_index;
	u32 network_index;
	int feedback[2];

	if (!nla || nla_len(nla) < sizeof(data))
		return -EINVAL;

	memcpy(data, nla_data(nla), sizeof(data));
	game_index = data[0];
	network_index = data[1];

	if (game_index >= GAME_NUM) {
		sla_dbg("game_index %u out of bounds\n", game_index);
		return -EINVAL;
	}

	write_lock_bh(&sla_game_lock);
	if (network_index == CELL_INDEX)
		game_info[game_index].mark = CELL_MARK;
	else if (network_index == WLAN0_INDEX)
		game_info[game_index].mark = MAIN_WLAN_MARK;
	write_unlock_bh(&sla_game_lock);

	feedback[0] = (int)game_index;
	feedback[1] = (int)network_index;
	oplus_sla_send_to_user(OPLUS_SLA_GAME_NETWORK_CHANGED_EVENT,
			       feedback, sizeof(feedback));
	sla_dbg("game_index=%u network_index=%u\n", game_index, network_index);
	return 0;
}

static int oplus_sla_enable(const struct nlattr *nla)
{
	int enable_type;

	if (!nla || nla_len(nla) < sizeof(enable_type))
		return -EINVAL;

	memcpy(&enable_type, nla_data(nla), sizeof(enable_type));

	write_lock_bh(&sla_lock);
	WRITE_ONCE(oplus_sla_enable_status, 1);
	WRITE_ONCE(sla_work_mode, enable_type);
	write_unlock_bh(&sla_lock);

	oplus_sla_sync_active_key();
	sla_dbg("enable type=%d\n", enable_type);
	oplus_sla_send_to_user(OPLUS_SLA_ENABLED_EVENT,
			       &enable_type, sizeof(enable_type));
	return 0;
}

static int oplus_sla_disable(const struct nlattr *nla)
{
	int disable_type;
	bool send_event = false;
	bool turned_off = false;

	if (!nla || nla_len(nla) < sizeof(disable_type))
		return -EINVAL;

	memcpy(&disable_type, nla_data(nla), sizeof(disable_type));

	sla_dbg("disable type=%d enable=%d mode=%d\n",
		disable_type, READ_ONCE(oplus_sla_enable_status),
		READ_ONCE(sla_work_mode));

	init_game_info();

	write_lock_bh(&sla_lock);
	if (READ_ONCE(oplus_sla_enable_status) && disable_type) {
		if (disable_type == READ_ONCE(sla_work_mode)) {
			WRITE_ONCE(oplus_sla_enable_status, 0);
			WRITE_ONCE(sla_work_mode, SLA_MODE_INIT);
			turned_off = true;
		}
		WRITE_ONCE(dns_network, 0);
		WRITE_ONCE(video_app_network, 0);
		send_event = true;
	}
	write_unlock_bh(&sla_lock);

	oplus_sla_sync_active_key();
	if (turned_off)
		sla_dbg("disabled type=%d\n", disable_type);
	if (send_event)
		oplus_sla_send_to_user(OPLUS_SLA_DISABLED_EVENT,
				       &disable_type, sizeof(disable_type));
	return 0;
}

static int oplus_sla_update_weight(const struct nlattr *nla)
{
	int weight[IFACE_NUM];
	int i;

	if (!nla || nla_len(nla) < sizeof(weight))
		return -EINVAL;

	memcpy(weight, nla_data(nla), sizeof(weight));
	for (i = 0; i < IFACE_NUM; i++) {
		if (weight[i] < 0 || weight[i] > 100)
			return -EINVAL;
	}

	write_lock_bh(&sla_lock);
	for (i = 0; i < IFACE_NUM; i++)
		oplus_sla_info[i].weight = weight[i];
	write_unlock_bh(&sla_lock);

	sla_dbg("weight: %d:%d:%d\n", weight[0], weight[1], weight[2]);
	return 0;
}

static int oplus_dualsta_update_download_weight(const struct nlattr *nla)
{
	int weight[2];

	if (!nla || nla_len(nla) < sizeof(weight))
		return -EINVAL;

	memcpy(weight, nla_data(nla), sizeof(weight));
	if (weight[0] < 0 || weight[1] < 0)
		return -EINVAL;

	write_lock_bh(&sla_lock);
	download_weight.main_weight = weight[0];
	download_weight.second_weight = weight[1];
	main_wlan_count = 0;
	second_wlan_count = 0;
	write_unlock_bh(&sla_lock);

	sla_dbg("download weight: main=%d second=%d\n", weight[0], weight[1]);
	return 0;
}

static int oplus_sla_genl_nlmsg_handle(struct sk_buff *skb,
				       struct genl_info *info)
{
	const struct nlattr *nla;
	u32 val = 0;
	int rem;
	u16 type;
	int ret;

	if (!info || !info->genlhdr)
		return -EINVAL;

	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (rem < (int)sizeof(*nla) || !nla_ok(nla, rem))
		return -EINVAL;

	type = nla_type(nla);
	sla_dbg("rx attr=%u len=%u portid=%u\n",
		type, nla_len(nla), info->snd_portid);

	if (type == OPLUS_SLA_CMD_SET_ANDROID_PID)
		return oplus_sla_set_android_pid(info);

	/*
	 * Fallback: if userspace sent SET_ANDROID_PID before this module
	 * loaded, learn snd_portid once from ENABLE (guarded by
	 * GENL_ADMIN_PERM on OPLUS_SLA_CMD_DOWNLINK).
	 */
	if (!READ_ONCE(oplus_sla_netlink_pid) && info->snd_portid &&
	    type == OPLUS_SLA_CMD_ENABLE) {
		WRITE_ONCE(oplus_sla_netlink_pid, info->snd_portid);
		sla_dbg("netlink pid fallback=%u\n", info->snd_portid);
	}

	switch (type) {
	case OPLUS_SLA_CMD_IFACE_CHANGED:
		ret = oplus_sla_iface_changed(nla);
		break;
	case OPLUS_SLA_CMD_ENABLE:
		ret = oplus_sla_enable(nla);
		break;
	case OPLUS_SLA_CMD_DISABLE:
		ret = oplus_sla_disable(nla);
		break;
	case OPLUS_SLA_CMD_SET_WHITE_LIST_APP:
		ret = oplus_sla_copy_uid_list(nla, &white_app_list.count,
					      white_app_list.uid,
					      WHITE_APP_NUM, "white");
		break;
	case OPLUS_SLA_CMD_SET_DUAL_STA_LIST_APP:
		ret = oplus_sla_copy_uid_list(nla, &dual_wifi_app_list.count,
					      dual_wifi_app_list.uid,
					      DUAL_STA_APP_NUM, "dual_sta");
		break;
	case OPLUS_SLA_CMD_SET_VIDEO_LIST_APP:
		ret = oplus_sla_copy_uid_list(nla, &video_app_list.count,
					      video_app_list.uid,
					      DUAL_STA_APP_NUM, "video");
		break;
	case OPLUS_SLA_CMD_SET_DOWNLOAD_LIST_APP:
		ret = oplus_sla_copy_uid_list(nla, &download_app_list.count,
					      download_app_list.uid,
					      DUAL_STA_APP_NUM, "download");
		break;
	case OPLUS_SLA_CMD_SET_GAME_LIST_APP:
		ret = oplus_sla_set_game_app_uid(nla);
		break;
	case OPLUS_SLA_CMD_CHANGE_GAME_NETWORK:
		ret = oplus_sla_change_game_network(nla);
		break;
	case OPLUS_SLA_CMD_UPDATE_WEIGHT:
		ret = oplus_sla_update_weight(nla);
		break;
	case OPLUS_SLA_CMD_SET_DOWNLOAD_WEIGHT:
		ret = oplus_dualsta_update_download_weight(nla);
		break;
	case OPLUS_SLA_CMD_CHANGE_DEFAULT_NETWORK:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(oplus_sla_def_net, (int)val);
		break;
	case OPLUS_SLA_CMD_SET_KERNEL_DEBUG:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(oplus_sla_debug, (int)val);
		break;
	case OPLUS_SLA_CMD_CHANGE_VPN_STATE:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(oplus_sla_vpn_connected, (int)val);
		break;
	case OPLUS_SLA_CMD_CHANGE_VIDEO_APP_NETWORK:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(video_app_network, (int)val);
		break;
	case OPLUS_SLA_CMD_CHANGE_DNS_NETWORK:
		ret = read_u32_attr(nla, &val);
		if (!ret)
			WRITE_ONCE(dns_network, (int)val);
		break;
	default:
		ret = 0;
		break;
	}

	return ret;
}

static int oplus_sla_enable_proc_handler(const struct ctl_table *table,
					 int write, void *buffer,
					 size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec(table, write, buffer, lenp, ppos);

	if (write && !ret)
		oplus_sla_sync_active_key();

	return ret;
}

static struct ctl_table oplus_sla_sysctl_table[] = {
	{
		.procname	= "oplus_sla_enable",
		.data		= &oplus_sla_enable_status,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= oplus_sla_enable_proc_handler,
	},
	{
		.procname	= "oplus_sla_debug",
		.data		= &oplus_sla_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "oplus_sla_vpn_connected",
		.data		= &oplus_sla_vpn_connected,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "game_mark",
		.data		= &game_mark,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

static int oplus_sla_sysctl_init(void)
{
	oplus_sla_table_hdr = register_net_sysctl_sz(
		&init_net, "net/oplus_sla",
		oplus_sla_sysctl_table,
		ARRAY_SIZE(oplus_sla_sysctl_table));
	return oplus_sla_table_hdr ? 0 : -ENOMEM;
}

static void oplus_sla_sysctl_fini(void)
{
	if (oplus_sla_table_hdr) {
		unregister_net_sysctl_table(oplus_sla_table_hdr);
		oplus_sla_table_hdr = NULL;
	}
}

static int __init oplus_sla_init(void)
{
	int ret;

	ret = genl_register_family(&oplus_sla_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       OPLUS_SLA_FAMILY, ret);
		return ret;
	}

	ret = oplus_sla_sysctl_init();
	if (ret) {
		pr_err("sysctl register failed: %d\n", ret);
		goto err_unreg_genl;
	}

	ret = nf_register_net_hooks(&init_net, oplus_sla_ops,
				    ARRAY_SIZE(oplus_sla_ops));
	if (ret) {
		pr_err("nf_register_net_hooks failed: %d\n", ret);
		goto err_unreg_sysctl;
	}

	pr_info("init ok\n");
	return 0;

err_unreg_sysctl:
	oplus_sla_sysctl_fini();
err_unreg_genl:
	genl_unregister_family(&oplus_sla_genl_family);
	return ret;
}

static void __exit oplus_sla_exit(void)
{
	/* Unhook netfilter before tearing down sysctl and genl. */
	nf_unregister_net_hooks(&init_net, oplus_sla_ops,
				ARRAY_SIZE(oplus_sla_ops));
	WRITE_ONCE(oplus_sla_enable_status, 0);
	oplus_sla_sync_active_key();
	oplus_sla_sysctl_fini();
	genl_unregister_family(&oplus_sla_genl_family);
	WRITE_ONCE(oplus_sla_netlink_pid, 0);
	pr_info("exit\n");
}

module_init(oplus_sla_init);
module_exit(oplus_sla_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS Connectivity SLA module for SM8250 Linux 6.18");
