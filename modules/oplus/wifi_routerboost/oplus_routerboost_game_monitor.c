// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS RouterBoost IPv4 LOCAL_OUT read-only game stream observer for 6.18.
 *
 * Always returns NF_ACCEPT and never mutates skb headers, marks, or routing.
 *
 * Copyright (C) 2008-2021 OPLUS Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "oplus_routerboost: " fmt

#include <linux/ip.h>
#include <linux/jump_label.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uidgid.h>
#include <net/dst.h>
#include <net/net_namespace.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/sock.h>

#include "oplus_routerboost.h"

#define DETECT_PKT_THRED	32

static DEFINE_STATIC_KEY_FALSE(routerboost_monitor_active);
static DEFINE_MUTEX(routerboost_key_lock);
static DEFINE_SPINLOCK(routerboost_state_lock);

static u32 detect_game_uid;
static char detect_ifname[IFNAMSIZ];
static int detect_playing_pkt_cnt;
static bool is_game_playing;

void set_game_monitor_uid(u32 uid)
{
	bool was_enabled, now_enabled;

	mutex_lock(&routerboost_key_lock);
	spin_lock_bh(&routerboost_state_lock);
	was_enabled = detect_game_uid != 0;
	detect_game_uid = uid;
	now_enabled = detect_game_uid != 0;
	if (!now_enabled)
		detect_playing_pkt_cnt = 0;
	spin_unlock_bh(&routerboost_state_lock);

	if (now_enabled != was_enabled) {
		if (now_enabled)
			static_branch_enable(&routerboost_monitor_active);
		else
			static_branch_disable(&routerboost_monitor_active);
	}
	mutex_unlock(&routerboost_key_lock);

	if (READ_ONCE(routerboost_debug))
		pr_info("detect_game_uid=%u\n", uid);
}

void set_game_monitor_wlan_index(u32 monitor_wlan_index)
{
	spin_lock_bh(&routerboost_state_lock);
	if (monitor_wlan_index == 0)
		strscpy(detect_ifname, WLAN0, sizeof(detect_ifname));
	else if (monitor_wlan_index == 1)
		strscpy(detect_ifname, WLAN1, sizeof(detect_ifname));
	else
		detect_ifname[0] = '\0';
	spin_unlock_bh(&routerboost_state_lock);

	if (READ_ONCE(routerboost_debug))
		pr_info("detect_wlan_index=%u\n", monitor_wlan_index);
}

void set_game_playing_state(u32 playing)
{
	spin_lock_bh(&routerboost_state_lock);
	is_game_playing = (playing == 1);
	if (is_game_playing)
		detect_playing_pkt_cnt = 0;
	spin_unlock_bh(&routerboost_state_lock);

	if (READ_ONCE(routerboost_debug))
		pr_info("is_game_playing=%u\n", playing == 1);
}

static bool is_game_monitor_interface_locked(const char *dev_name)
{
	if (!dev_name)
		return false;
	if (!detect_ifname[0])
		return true;
	return !strcmp(dev_name, detect_ifname);
}

static void detect_game_stream_info(struct sk_buff *skb,
				    const struct nf_hook_state *state)
{
	int send_msg[10] = { 0 };
	const struct net_device *dev;
	const struct iphdr *iph;
	const struct sock *sk;
	struct nf_conn *ct;
	enum ip_conntrack_info ctinfo;
	const unsigned char *dstip, *srcip;
	bool send_new = false, send_pkt = false, send_fin = false;
	u32 uid;

	if (!static_branch_unlikely(&routerboost_monitor_active))
		return;
	if (!skb || !state)
		return;

	dev = state->out ? state->out :
			   (skb_dst(skb) ? skb_dst(skb)->dev : NULL);
	if (!dev)
		return;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk)
		return;
	uid = from_kuid_munged(&init_user_ns, sk_uid(sk));

	iph = ip_hdr(skb);
	if (!iph || iph->protocol != IPPROTO_UDP)
		return;

	spin_lock(&routerboost_state_lock);
	if (!detect_game_uid || uid != detect_game_uid ||
	    !is_game_monitor_interface_locked(dev->name)) {
		spin_unlock(&routerboost_state_lock);
		return;
	}

	if (ctinfo == IP_CT_NEW) {
		send_new = true;
	} else if (is_game_playing &&
		   detect_playing_pkt_cnt <= DETECT_PKT_THRED) {
		send_pkt = true;
		detect_playing_pkt_cnt++;
		if (detect_playing_pkt_cnt == DETECT_PKT_THRED)
			send_fin = true;
	}
	spin_unlock(&routerboost_state_lock);

	if (!send_new && !send_pkt)
		return;

	dstip = (const unsigned char *)&iph->daddr;
	srcip = (const unsigned char *)&iph->saddr;

	send_msg[0] = (int)uid;
	send_msg[1] = iph->protocol;
	send_msg[2] = dstip[0];
	send_msg[3] = dstip[1];
	send_msg[4] = dstip[2];
	send_msg[5] = dstip[3];
	send_msg[6] = srcip[0];
	send_msg[7] = srcip[1];
	send_msg[8] = srcip[2];
	send_msg[9] = srcip[3];

	if (send_new) {
		routerboost_genl_msg_send_to_user(
			ROUTERBOOST_MSG_REPOET_GAME_STREEM_INFO,
			send_msg, sizeof(send_msg));
	} else {
		routerboost_genl_msg_send_to_user(
			ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO,
			send_msg, sizeof(send_msg));
		if (send_fin)
			routerboost_genl_msg_send_to_user(
				ROUTERBOOST_MSG_REPOET_GAME_PKT_INFO_FIN,
				send_msg, sizeof(send_msg));
	}
}

static unsigned int routerboost_nf_output_hook_func(
	void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	detect_game_stream_info(skb, state);
	return NF_ACCEPT;
}

static struct nf_hook_ops routerboost_nf_hook_ops[] __read_mostly = {
	{
		.hook		= routerboost_nf_output_hook_func,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_OUT,
		.priority	= NF_IP_PRI_CONNTRACK + 2,
	},
};

int routerboost_game_monitor_init(void)
{
	return nf_register_net_hooks(&init_net, routerboost_nf_hook_ops,
				     ARRAY_SIZE(routerboost_nf_hook_ops));
}

void routerboost_game_monitor_exit(void)
{
	nf_unregister_net_hooks(&init_net, routerboost_nf_hook_ops,
				ARRAY_SIZE(routerboost_nf_hook_ops));
	set_game_monitor_uid(0);
}
