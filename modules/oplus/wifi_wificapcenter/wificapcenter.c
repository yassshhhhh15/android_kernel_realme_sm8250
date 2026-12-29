// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS Wi-Fi Capability Center (WCC) module for SM8250 Linux 6.18.
 *
 * Preserves the ColorOS generic netlink ABI (oplus_wcc_sync / oplus_wcc_async)
 * and provides built-in cfg80211/wiphy capability queries so upstream ath11k
 * (QCA6390) reports live DBS, PHY, and channel capabilities without modifying
 * core wireless drivers, while retaining register_oplus_wfd_wlan_ops().
 *
 * Copyright (C) 2019-2025 OPLUS Mobile Comm Corp., Ltd.
 */

#define pr_fmt(fmt) "oplus_wificapcenter: " fmt

#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <net/cfg80211.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/netlink.h>

#include "oplus_wfd_wlan.h"

#define OPLUS_WCC_FAMILY_VERSION	1
#define OPLUS_WCC_SYNC_FAMILY		"oplus_wcc_sync"
#define OPLUS_WCC_ASYNC_FAMILY		"oplus_wcc_async"
#define OPLUS_WFD_FREQS_NUM_MAX		100U

#define DBS_UNKNOWN			0
#define DBS_NULL			1
#define DBS_SISO			2
#define DBS_MIMO			3

#define BIT_SUPPORTED_PHY_NO_HT		BIT(0)
#define BIT_SUPPORTED_PHY_HT		BIT(1)
#define BIT_SUPPORTED_PHY_VHT		BIT(2)
#define BIT_SUPPORTED_PHY_HE		BIT(3)

enum oplus_wcc_msg_type {
	OPLUS_WIFI_CAP_CENTER_UNDEFINE = 0,
	OPLUS_COMMON_MSG_BASE,
	OPLUS_WIFI_CAP_CENTER_NOTIFY_PID,

	OPLUS_SYNC_MSG_BASE,
	OPLUS_SAMPLE_SYNC_GET,
	OPLUS_SAMPLE_SYNC_GET_NO_RESP,

	OPLUS_SYNC_REMOVE_HE_IE_FROM_PROBE_REQUEST,
	OPLUS_SYNC_DBS_CAPACITY_GET,
	OPLUS_SYNC_PHY_CAPACITY_GET,
	OPLUS_SYNC_SUPPORTED_CHANNELS_GET,
	OPLUS_SYNC_AVOID_CHANNELS_GET,

	OPLUS_ASYNC_MSG_BASE,
	OPLUS_SAMPLE_ASYNC_GET,

	__OPLUS_WIFI_CAP_CENTER_MSG_MAX,
};
#define OPLUS_WIFI_CAP_CENTER_MSG_MAX	(__OPLUS_WIFI_CAP_CENTER_MSG_MAX - 1)

enum oplus_wcc_cmd {
	OPLUS_WIFI_CAP_CENTER_UNSPEC = 0,
	OPLUS_WIFI_CAP_CENTER_SYNC_CMD,
	OPLUS_WIFI_CAP_CENTER_ASYNC_CMD,
	__OPLUS_WIFI_CAP_CENTER_CMD_MAX,
};

enum oplus_wfd_band {
	OPLUS_WFD_BAND_2G = 0,
	OPLUS_WFD_BAND_5G,
	OPLUS_WFD_BAND_6G,
	OPLUS_WFD_BAND_MAX,
};

static DEFINE_MUTEX(oplus_wcc_sync_nl_mutex);
static DEFINE_MUTEX(oplus_wcc_async_nl_mutex);

static bool wcc_debug;
module_param_named(debug, wcc_debug, bool, 0644);

static u32 oplus_sync_nl_pid;
static u32 oplus_async_nl_pid;
static int wcc_remove_he_ie;
static int s_oplus_wfd_freqs[OPLUS_WFD_FREQS_NUM_MAX + 1];

static struct timer_list oplus_timer;
static int async_msg_type;

static struct genl_family oplus_wcc_genl_sync_family;
static struct genl_family oplus_wcc_genl_async_family;

static struct net_device *wcc_find_wlan_dev_rtnl(void)
{
	struct net_device *dev;

	ASSERT_RTNL();

	dev = __dev_get_by_name(&init_net, "wlan0");
	if (dev && dev->ieee80211_ptr && dev->ieee80211_ptr->wiphy)
		return dev;

	for_each_netdev(&init_net, dev) {
		if (dev->ieee80211_ptr && dev->ieee80211_ptr->wiphy &&
		    dev->ieee80211_ptr->iftype == NL80211_IFTYPE_STATION)
			return dev;
	}

	for_each_netdev(&init_net, dev) {
		if (dev->ieee80211_ptr && dev->ieee80211_ptr->wiphy)
			return dev;
	}

	return NULL;
}

static bool wcc_band_to_nl80211(int band, enum nl80211_band *nl_band)
{
	switch (band) {
	case OPLUS_WFD_BAND_2G:
		*nl_band = NL80211_BAND_2GHZ;
		return true;
	case OPLUS_WFD_BAND_5G:
		*nl_band = NL80211_BAND_5GHZ;
		return true;
	case OPLUS_WFD_BAND_6G:
		*nl_band = NL80211_BAND_6GHZ;
		return true;
	default:
		return false;
	}
}

static void wcc_cfg80211_remove_he_ie(int remove)
{
	WRITE_ONCE(wcc_remove_he_ie, !!remove);
	if (wcc_debug)
		pr_info("remove_he_ie_from_probe_request=%d\n", !!remove);
}

static int wcc_cfg80211_get_dbs_capacity(void)
{
	struct net_device *dev;
	struct wiphy *wiphy;
	bool dbs_supported = false;
	int cap = DBS_UNKNOWN;
	int i;

	rtnl_lock();
	dev = wcc_find_wlan_dev_rtnl();
	if (!dev)
		goto out_rtnl;

	wiphy = dev->ieee80211_ptr->wiphy;
	wiphy_lock(wiphy);

	for (i = 0; i < wiphy->n_iface_combinations; i++) {
		if (wiphy->iface_combinations[i].num_different_channels >= 2) {
			dbs_supported = true;
			break;
		}
	}

	if (!dbs_supported) {
		cap = DBS_NULL;
	} else if (hweight32(wiphy->available_antennas_tx) >= 2 &&
		   hweight32(wiphy->available_antennas_rx) >= 2) {
		cap = DBS_MIMO;
	} else {
		cap = DBS_SISO;
	}

	wiphy_unlock(wiphy);
out_rtnl:
	rtnl_unlock();
	return cap;
}

static int wcc_cfg80211_get_phy_capacity(int band)
{
	const struct ieee80211_sband_iftype_data *iftd;
	struct ieee80211_supported_band *sband;
	enum nl80211_band nl_band;
	struct net_device *dev;
	struct wiphy *wiphy;
	bool has_he = false;
	int phy_bit = 0;
	u16 i;

	if (!wcc_band_to_nl80211(band, &nl_band))
		return 0;

	rtnl_lock();
	dev = wcc_find_wlan_dev_rtnl();
	if (!dev)
		goto out_rtnl;

	wiphy = dev->ieee80211_ptr->wiphy;
	wiphy_lock(wiphy);

	sband = wiphy->bands[nl_band];
	if (!sband)
		goto out_wiphy;

	for_each_sband_iftype_data(sband, i, iftd) {
		if (iftd->he_cap.has_he) {
			has_he = true;
			break;
		}
	}

	if (has_he)
		phy_bit = BIT_SUPPORTED_PHY_HE | BIT_SUPPORTED_PHY_VHT |
			  BIT_SUPPORTED_PHY_HT;
	else if (sband->vht_cap.vht_supported)
		phy_bit = BIT_SUPPORTED_PHY_VHT | BIT_SUPPORTED_PHY_HT;
	else if (sband->ht_cap.ht_supported)
		phy_bit = BIT_SUPPORTED_PHY_HT;
	else
		phy_bit = BIT_SUPPORTED_PHY_NO_HT;

out_wiphy:
	wiphy_unlock(wiphy);
out_rtnl:
	rtnl_unlock();
	return phy_bit;
}

static void wcc_cfg80211_get_supported_channels(int band, int *len,
						int *freqs, int max_num)
{
	struct ieee80211_supported_band *sband;
	enum nl80211_band nl_band;
	struct net_device *dev;
	struct wiphy *wiphy;
	int count = 0;
	int i;

	if (!len || !freqs || max_num <= 0)
		return;

	*len = 0;
	if (!wcc_band_to_nl80211(band, &nl_band))
		return;

	rtnl_lock();
	dev = wcc_find_wlan_dev_rtnl();
	if (!dev)
		goto out_rtnl;

	wiphy = dev->ieee80211_ptr->wiphy;
	wiphy_lock(wiphy);

	sband = wiphy->bands[nl_band];
	if (!sband)
		goto out_wiphy;

	for (i = 0; i < sband->n_channels && count < max_num; i++) {
		const struct ieee80211_channel *chan = &sband->channels[i];

		if (chan->flags & (IEEE80211_CHAN_DISABLED |
				   IEEE80211_CHAN_NO_IR |
				   IEEE80211_CHAN_RADAR))
			continue;
		freqs[count++] = chan->center_freq;
	}
	*len = count;

out_wiphy:
	wiphy_unlock(wiphy);
out_rtnl:
	rtnl_unlock();
}

static void wcc_cfg80211_get_avoid_channels(int *len, int *freqs, int max_num)
{
	if (len)
		*len = 0;
}

static struct oplus_wfd_wlan_ops_t oplus_wfd_wlan_ops = {
	.remove_he_ie_from_probe_request = wcc_cfg80211_remove_he_ie,
	.get_dbs_capacity = wcc_cfg80211_get_dbs_capacity,
	.get_phy_capacity = wcc_cfg80211_get_phy_capacity,
	.get_supported_channels = wcc_cfg80211_get_supported_channels,
	.get_avoid_channels = wcc_cfg80211_get_avoid_channels,
};

void register_oplus_wfd_wlan_ops(struct oplus_wfd_wlan_ops_t *ops)
{
	if (!ops)
		return;

	mutex_lock(&oplus_wcc_sync_nl_mutex);
	if (ops->remove_he_ie_from_probe_request)
		oplus_wfd_wlan_ops.remove_he_ie_from_probe_request =
			ops->remove_he_ie_from_probe_request;
	if (ops->get_dbs_capacity)
		oplus_wfd_wlan_ops.get_dbs_capacity = ops->get_dbs_capacity;
	if (ops->get_phy_capacity)
		oplus_wfd_wlan_ops.get_phy_capacity = ops->get_phy_capacity;
	if (ops->get_supported_channels)
		oplus_wfd_wlan_ops.get_supported_channels =
			ops->get_supported_channels;
	if (ops->get_avoid_channels)
		oplus_wfd_wlan_ops.get_avoid_channels = ops->get_avoid_channels;
	mutex_unlock(&oplus_wcc_sync_nl_mutex);
}
EXPORT_SYMBOL_GPL(register_oplus_wfd_wlan_ops);

static bool check_msg_in_range(bool is_sync, int msg_type)
{
	if (msg_type >= OPLUS_COMMON_MSG_BASE &&
	    msg_type < OPLUS_SYNC_MSG_BASE)
		return true;

	if (is_sync)
		return msg_type >= OPLUS_SYNC_MSG_BASE &&
		       msg_type < OPLUS_ASYNC_MSG_BASE;

	return msg_type >= OPLUS_ASYNC_MSG_BASE &&
	       msg_type < __OPLUS_WIFI_CAP_CENTER_MSG_MAX;
}

static int oplus_wcc_send_to_user(bool is_sync, u32 pid, int msg_type,
				  const void *payload, int payload_len)
{
	struct genl_family *family = is_sync ? &oplus_wcc_genl_sync_family :
					       &oplus_wcc_genl_async_family;
	u8 cmd = is_sync ? OPLUS_WIFI_CAP_CENTER_SYNC_CMD :
			   OPLUS_WIFI_CAP_CENTER_ASYNC_CMD;
	struct sk_buff *skb;
	unsigned int skb_len;
	void *head;
	int ret;

	if (!pid || payload_len < 0)
		return -EINVAL;
	if (!check_msg_in_range(is_sync, msg_type))
		return -EINVAL;

	skb = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	head = genlmsg_put(skb, pid, 0, family, 0, cmd);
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
	skb_len = skb->len;

	ret = genlmsg_unicast(&init_net, skb, pid);
	if (ret < 0) {
		pr_err("unicast failed for msg %d (pid=%u): %d\n",
		       msg_type, pid, ret);
		return ret;
	}

	if (wcc_debug)
		pr_info("sent msg=%d len=%u pid=%u\n", msg_type, skb_len, pid);
	return 0;
}

static bool validate_nla_payload(const struct nlattr *nla, size_t required_size)
{
	if (!nla || nla_len(nla) < required_size)
		return false;
	return true;
}

static void oplus_wcc_sample_resp(bool is_sync, u32 pid, int msg_type)
{
	static const int payload[4] = { 5, 6, 7, 8 };

	oplus_wcc_send_to_user(is_sync, pid, msg_type,
			       payload, sizeof(payload));
}

static int oplus_wcc_sample_sync_get(const struct nlattr *nla)
{
	u32 data[4];

	if (!validate_nla_payload(nla, sizeof(data)))
		return -EINVAL;

	memcpy(data, nla_data(nla), sizeof(data));
	if (wcc_debug)
		pr_info("sample_sync_get: %u %u %u %u\n",
			data[0], data[1], data[2], data[3]);
	oplus_wcc_sample_resp(true, READ_ONCE(oplus_sync_nl_pid),
			      OPLUS_SAMPLE_SYNC_GET);
	return 0;
}

static int oplus_wcc_sample_sync_get_no_resp(const struct nlattr *nla)
{
	u32 data[4];

	if (!validate_nla_payload(nla, sizeof(data)))
		return -EINVAL;

	memcpy(data, nla_data(nla), sizeof(data));
	if (wcc_debug)
		pr_info("sample_sync_get_no_resp: %u %u %u %u\n",
			data[0], data[1], data[2], data[3]);
	return 0;
}

static int oplus_wcc_remove_he_ie(const struct nlattr *nla)
{
	u32 remove = 0;

	if (!validate_nla_payload(nla, sizeof(remove)))
		return -EINVAL;

	memcpy(&remove, nla_data(nla), sizeof(remove));
	oplus_wfd_wlan_ops.remove_he_ie_from_probe_request((int)remove);
	return 0;
}

static void oplus_wcc_get_dbs_capacity(void)
{
	s32 cap = oplus_wfd_wlan_ops.get_dbs_capacity();

	oplus_wcc_send_to_user(true, READ_ONCE(oplus_sync_nl_pid),
			       OPLUS_SYNC_DBS_CAPACITY_GET, &cap, sizeof(cap));
}

static void oplus_wcc_get_phy_capacity(const struct nlattr *nla)
{
	u32 band = 0;
	u32 cap = 0;

	if (validate_nla_payload(nla, sizeof(band))) {
		memcpy(&band, nla_data(nla), sizeof(band));
		if (band < OPLUS_WFD_BAND_MAX)
			cap = (u32)oplus_wfd_wlan_ops.get_phy_capacity((int)band);
	}
	oplus_wcc_send_to_user(true, READ_ONCE(oplus_sync_nl_pid),
			       OPLUS_SYNC_PHY_CAPACITY_GET, &cap, sizeof(cap));
}

static void oplus_wcc_get_supported_channels(const struct nlattr *nla)
{
	u32 band = 0;
	int len = 0;

	memset(s_oplus_wfd_freqs, 0, sizeof(s_oplus_wfd_freqs));
	if (validate_nla_payload(nla, sizeof(band))) {
		memcpy(&band, nla_data(nla), sizeof(band));
		if (band < OPLUS_WFD_BAND_MAX) {
			oplus_wfd_wlan_ops.get_supported_channels(
				(int)band, &len, s_oplus_wfd_freqs + 1,
				OPLUS_WFD_FREQS_NUM_MAX);
			len = clamp_t(int, len, 0, OPLUS_WFD_FREQS_NUM_MAX);
			s_oplus_wfd_freqs[0] = len;
		}
	}
	oplus_wcc_send_to_user(true, READ_ONCE(oplus_sync_nl_pid),
			       OPLUS_SYNC_SUPPORTED_CHANNELS_GET,
			       s_oplus_wfd_freqs, (len + 1) * sizeof(u32));
}

static void oplus_wcc_get_avoid_channels(void)
{
	int len = 0;

	memset(s_oplus_wfd_freqs, 0, sizeof(s_oplus_wfd_freqs));
	oplus_wfd_wlan_ops.get_avoid_channels(&len, s_oplus_wfd_freqs + 1,
					      OPLUS_WFD_FREQS_NUM_MAX);
	len = clamp_t(int, len, 0, OPLUS_WFD_FREQS_NUM_MAX);
	s_oplus_wfd_freqs[0] = len;

	oplus_wcc_send_to_user(true, READ_ONCE(oplus_sync_nl_pid),
			       OPLUS_SYNC_AVOID_CHANNELS_GET,
			       s_oplus_wfd_freqs, (len + 1) * sizeof(u32));
}

static int oplus_wcc_sample_async_get(const struct nlattr *nla)
{
	u32 data[4];

	if (!validate_nla_payload(nla, sizeof(data)))
		return -EINVAL;

	memcpy(data, nla_data(nla), sizeof(data));
	WRITE_ONCE(async_msg_type, OPLUS_SAMPLE_ASYNC_GET);
	mod_timer(&oplus_timer, jiffies + HZ);
	if (wcc_debug)
		pr_info("sample_async_get: %u %u %u %u\n",
			data[0], data[1], data[2], data[3]);
	return 0;
}

static void oplus_wcc_timer_function(struct timer_list *t)
{
	if (READ_ONCE(async_msg_type) == OPLUS_SAMPLE_ASYNC_GET) {
		WRITE_ONCE(async_msg_type, 0);
		oplus_wcc_sample_resp(false, READ_ONCE(oplus_async_nl_pid),
				      OPLUS_SAMPLE_ASYNC_GET);
	}
}

static const struct nlattr *wcc_first_attr(struct sk_buff *skb)
{
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct genlmsghdr *genlhdr = nlmsg_data(nlhdr);
	int rem = genlmsg_len(genlhdr);
	const struct nlattr *nla = genlmsg_data(genlhdr);

	if (rem < (int)sizeof(*nla) || !nla_ok(nla, rem))
		return NULL;
	return nla;
}

static int oplus_wcc_sync_genl_rcv_msg(struct sk_buff *skb,
				       struct genl_info *info)
{
	const struct nlattr *nla = wcc_first_attr(skb);
	u32 portid = info->snd_portid;
	int msg_type;

	if (!nla)
		return -EINVAL;

	msg_type = nla_type(nla);
	if (msg_type == OPLUS_WIFI_CAP_CENTER_NOTIFY_PID) {
		WRITE_ONCE(oplus_sync_nl_pid, portid);
		if (wcc_debug)
			pr_info("sync pid registered: %u\n", portid);
		return 0;
	}

	if (portid != READ_ONCE(oplus_sync_nl_pid))
		return -EPERM;
	if (!check_msg_in_range(true, msg_type))
		return -EINVAL;

	switch (msg_type) {
	case OPLUS_SAMPLE_SYNC_GET:
		return oplus_wcc_sample_sync_get(nla);
	case OPLUS_SAMPLE_SYNC_GET_NO_RESP:
		return oplus_wcc_sample_sync_get_no_resp(nla);
	case OPLUS_SYNC_REMOVE_HE_IE_FROM_PROBE_REQUEST:
		return oplus_wcc_remove_he_ie(nla);
	case OPLUS_SYNC_DBS_CAPACITY_GET:
		oplus_wcc_get_dbs_capacity();
		return 0;
	case OPLUS_SYNC_PHY_CAPACITY_GET:
		oplus_wcc_get_phy_capacity(nla);
		return 0;
	case OPLUS_SYNC_SUPPORTED_CHANNELS_GET:
		oplus_wcc_get_supported_channels(nla);
		return 0;
	case OPLUS_SYNC_AVOID_CHANNELS_GET:
		oplus_wcc_get_avoid_channels();
		return 0;
	default:
		return -EINVAL;
	}
}

static int oplus_wcc_async_genl_rcv_msg(struct sk_buff *skb,
					struct genl_info *info)
{
	const struct nlattr *nla = wcc_first_attr(skb);
	u32 portid = info->snd_portid;
	int msg_type;

	if (!nla)
		return -EINVAL;

	msg_type = nla_type(nla);
	if (msg_type == OPLUS_WIFI_CAP_CENTER_NOTIFY_PID) {
		WRITE_ONCE(oplus_async_nl_pid, portid);
		if (wcc_debug)
			pr_info("async pid registered: %u\n", portid);
		return 0;
	}

	if (portid != READ_ONCE(oplus_async_nl_pid))
		return -EPERM;
	if (!check_msg_in_range(false, msg_type))
		return -EINVAL;

	switch (msg_type) {
	case OPLUS_SAMPLE_ASYNC_GET:
		return oplus_wcc_sample_async_get(nla);
	default:
		return -EINVAL;
	}
}

static int oplus_wcc_sync_genl_rcv(struct sk_buff *skb, struct genl_info *info)
{
	int ret;

	mutex_lock(&oplus_wcc_sync_nl_mutex);
	ret = oplus_wcc_sync_genl_rcv_msg(skb, info);
	mutex_unlock(&oplus_wcc_sync_nl_mutex);
	return ret;
}

static int oplus_wcc_async_genl_rcv(struct sk_buff *skb, struct genl_info *info)
{
	int ret;

	mutex_lock(&oplus_wcc_async_nl_mutex);
	ret = oplus_wcc_async_genl_rcv_msg(skb, info);
	mutex_unlock(&oplus_wcc_async_nl_mutex);
	return ret;
}

static const struct genl_ops oplus_wcc_genl_sync_ops[] = {
	{
		.cmd = OPLUS_WIFI_CAP_CENTER_SYNC_CMD,
		.flags = GENL_ADMIN_PERM,
		.doit = oplus_wcc_sync_genl_rcv,
	},
};

static const struct genl_ops oplus_wcc_genl_async_ops[] = {
	{
		.cmd = OPLUS_WIFI_CAP_CENTER_ASYNC_CMD,
		.flags = GENL_ADMIN_PERM,
		.doit = oplus_wcc_async_genl_rcv,
	},
};

static struct genl_family oplus_wcc_genl_sync_family = {
	.name = OPLUS_WCC_SYNC_FAMILY,
	.version = OPLUS_WCC_FAMILY_VERSION,
	.maxattr = OPLUS_WIFI_CAP_CENTER_MSG_MAX,
	.module = THIS_MODULE,
	.parallel_ops = 1,
	.ops = oplus_wcc_genl_sync_ops,
	.n_ops = ARRAY_SIZE(oplus_wcc_genl_sync_ops),
	.resv_start_op = __OPLUS_WIFI_CAP_CENTER_CMD_MAX,
};

static struct genl_family oplus_wcc_genl_async_family = {
	.name = OPLUS_WCC_ASYNC_FAMILY,
	.version = OPLUS_WCC_FAMILY_VERSION,
	.maxattr = OPLUS_WIFI_CAP_CENTER_MSG_MAX,
	.module = THIS_MODULE,
	.parallel_ops = 1,
	.ops = oplus_wcc_genl_async_ops,
	.n_ops = ARRAY_SIZE(oplus_wcc_genl_async_ops),
	.resv_start_op = __OPLUS_WIFI_CAP_CENTER_CMD_MAX,
};

static int __init oplus_wcc_init(void)
{
	int ret;

	timer_setup(&oplus_timer, oplus_wcc_timer_function, 0);

	ret = genl_register_family(&oplus_wcc_genl_sync_family);
	if (ret) {
		pr_err("failed to register %s: %d\n",
		       OPLUS_WCC_SYNC_FAMILY, ret);
		return ret;
	}

	ret = genl_register_family(&oplus_wcc_genl_async_family);
	if (ret) {
		pr_err("failed to register %s: %d\n",
		       OPLUS_WCC_ASYNC_FAMILY, ret);
		genl_unregister_family(&oplus_wcc_genl_sync_family);
		return ret;
	}

	pr_info("init ok (cfg80211 default provider active)\n");
	return 0;
}

static void __exit oplus_wcc_fini(void)
{
	genl_unregister_family(&oplus_wcc_genl_async_family);
	genl_unregister_family(&oplus_wcc_genl_sync_family);
	timer_delete_sync(&oplus_timer);
	WRITE_ONCE(oplus_sync_nl_pid, 0);
	WRITE_ONCE(oplus_async_nl_pid, 0);
	pr_info("exit\n");
}

module_init(oplus_wcc_init);
module_exit(oplus_wcc_fini);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS Wi-Fi Capability Center with cfg80211 adapter");
