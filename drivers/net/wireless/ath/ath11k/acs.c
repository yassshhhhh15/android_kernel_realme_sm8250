// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Automatic channel selection for hostapd
 *
 * The hostapd of Android devices with Qualcomm Wi-Fi leaves the choice of the
 * channel to the driver, with a vendor command. Its own selection does not work
 * with the configuration that it gets there: that has a width of 80 MHz also for
 * 2.4 GHz, so that no channel is suitable.
 */

#include <linux/math64.h>
#include <linux/netdevice.h>
#include <net/cfg80211.h>
#include <net/netlink.h>

#include "acs.h"
#include "core.h"
#include "debug.h"

#define QCA_NL80211_VENDOR_ID			0x001374
#define QCA_NL80211_VENDOR_SUBCMD_DO_ACS	54

/* hostapd has to process the reply to the command before the event */
#define ATH11K_ACS_DELAY_MS			100

/* Part of enum qca_wlan_vendor_attr_acs_offload */
enum ath11k_acs_attr {
	ACS_ATTR_PRIMARY_CHANNEL = 1,
	ACS_ATTR_SECONDARY_CHANNEL = 2,
	ACS_ATTR_HW_MODE = 3,
	ACS_ATTR_HT_ENABLED = 4,
	ACS_ATTR_HT40_ENABLED = 5,
	ACS_ATTR_VHT_ENABLED = 6,
	ACS_ATTR_CHWIDTH = 7,
	ACS_ATTR_CH_LIST = 8,
	ACS_ATTR_VHT_SEG0_CENTER_CHANNEL = 9,
	ACS_ATTR_VHT_SEG1_CENTER_CHANNEL = 10,
	ACS_ATTR_FREQ_LIST = 11,
	ACS_ATTR_PRIMARY_FREQUENCY = 12,
	ACS_ATTR_SECONDARY_FREQUENCY = 13,
	ACS_ATTR_VHT_SEG0_CENTER_FREQUENCY = 14,
	ACS_ATTR_VHT_SEG1_CENTER_FREQUENCY = 15,
	/* hostapd may send attributes that are newer than this list */
	ACS_ATTR_UNUSED_FIRST = 16,
	ACS_ATTR_MAX = 31,
};

enum ath11k_acs_hw_mode {
	ACS_MODE_11B,
	ACS_MODE_11G,
	ACS_MODE_11A,
	ACS_MODE_11AD,
	ACS_MODE_ANY,
};

static const struct nla_policy ath11k_acs_policy[ACS_ATTR_MAX + 1] = {
	[ACS_ATTR_HW_MODE] = { .type = NLA_U8 },
	[ACS_ATTR_HT_ENABLED] = { .type = NLA_FLAG },
	[ACS_ATTR_HT40_ENABLED] = { .type = NLA_FLAG },
	[ACS_ATTR_VHT_ENABLED] = { .type = NLA_FLAG },
	[ACS_ATTR_CHWIDTH] = { .type = NLA_U16 },
	[ACS_ATTR_CH_LIST] = { .type = NLA_BINARY },
	[ACS_ATTR_FREQ_LIST] = { .type = NLA_BINARY },
	/* cfg80211 refuses attributes without a policy, so accept any content */
	[ACS_ATTR_UNUSED_FIRST ... ACS_ATTR_MAX] = { .type = NLA_BINARY },
};

static bool ath11k_acs_listed(struct nlattr **tb, const struct ieee80211_channel *chan)
{
	int i;

	if (tb[ACS_ATTR_FREQ_LIST]) {
		u32 freq;

		for (i = 0; i + sizeof(freq) <= nla_len(tb[ACS_ATTR_FREQ_LIST]);
		     i += sizeof(freq)) {
			memcpy(&freq, nla_data(tb[ACS_ATTR_FREQ_LIST]) + i, sizeof(freq));
			if (freq == chan->center_freq)
				return true;
		}
		return false;
	}

	if (tb[ACS_ATTR_CH_LIST]) {
		const u8 *list = nla_data(tb[ACS_ATTR_CH_LIST]);

		for (i = 0; i < nla_len(tb[ACS_ATTR_CH_LIST]); i++)
			if (list[i] == chan->hw_value)
				return true;
		return false;
	}

	return true;
}

/* Lower is better */
static unsigned int ath11k_acs_cost(struct ath11k *ar, int survey_idx,
				    const struct ieee80211_channel *chan)
{
	const u32 filled = SURVEY_INFO_TIME | SURVEY_INFO_TIME_BUSY;
	const struct survey_info *survey;
	unsigned int cost = 50;

	lockdep_assert_held(&ar->data_lock);

	/* The radio would have to switch between two channels */
	if (chan == ar->rx_channel)
		return 0;

	if (survey_idx < ARRAY_SIZE(ar->survey)) {
		survey = &ar->survey[survey_idx];
		if ((survey->filled & filled) == filled && survey->time)
			cost = min_t(u64, div64_u64(survey->time_busy * 100, survey->time),
				     100);
	}

	/* The others overlap with two of these */
	if (chan->band == NL80211_BAND_2GHZ && chan->hw_value != 1 &&
	    chan->hw_value != 6 && chan->hw_value != 11)
		cost += 100;

	return cost + 1;
}

static struct ieee80211_channel *ath11k_acs_select(struct ath11k *ar, struct nlattr **tb)
{
	static const enum nl80211_band bands[] = { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ };
	const u32 prohibited = IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR |
			       IEEE80211_CHAN_RADAR;
	struct ieee80211_channel *best = NULL;
	unsigned int cost, best_cost = UINT_MAX;
	u8 mode = nla_get_u8(tb[ACS_ATTR_HW_MODE]);
	int i, j, survey_idx = 0;

	spin_lock_bh(&ar->data_lock);
	for (i = 0; i < ARRAY_SIZE(bands); i++) {
		struct ieee80211_supported_band *sband = ar->hw->wiphy->bands[bands[i]];

		if (!sband)
			continue;

		for (j = 0; j < sband->n_channels; j++, survey_idx++) {
			struct ieee80211_channel *chan = &sband->channels[j];

			if (chan->flags & prohibited)
				continue;
			if (mode == ACS_MODE_11A && chan->band != NL80211_BAND_5GHZ)
				continue;
			if ((mode == ACS_MODE_11B || mode == ACS_MODE_11G) &&
			    chan->band != NL80211_BAND_2GHZ)
				continue;
			if (!ath11k_acs_listed(tb, chan))
				continue;

			cost = ath11k_acs_cost(ar, survey_idx, chan);
			if (cost < best_cost) {
				best_cost = cost;
				best = chan;
			}
		}
	}
	spin_unlock_bh(&ar->data_lock);

	return best;
}

static void ath11k_acs_set_width(struct ath11k *ar, struct ieee80211_channel *chan,
				 unsigned int width, struct cfg80211_chan_def *chandef)
{
	const u32 prohibited = IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR |
			       IEEE80211_CHAN_RADAR;
	int first, offset;

	cfg80211_chandef_create(chandef, chan, NL80211_CHAN_HT20);
	if (chan->band != NL80211_BAND_5GHZ)
		return;

	first = chan->hw_value >= 149 ? 149 : 36;
	offset = (chan->hw_value - first) % 16 * 5;

	if (width >= 80) {
		chandef->width = NL80211_CHAN_WIDTH_80;
		chandef->center_freq1 = chan->center_freq - offset + 30;
		if (cfg80211_chandef_usable(ar->hw->wiphy, chandef, prohibited))
			return;
	}
	if (width >= 40) {
		chandef->width = NL80211_CHAN_WIDTH_40;
		chandef->center_freq1 = chan->center_freq - offset % 40 + 10;
		if (cfg80211_chandef_usable(ar->hw->wiphy, chandef, prohibited))
			return;
	}

	cfg80211_chandef_create(chandef, chan, NL80211_CHAN_HT20);
}

static void ath11k_acs_work(struct work_struct *work)
{
	struct ath11k *ar = container_of(work, struct ath11k, acs.work.work);
	const struct cfg80211_chan_def *chandef = &ar->acs.chandef;
	u32 freq = chandef->chan->center_freq, sec = 0, seg0 = 0;
	struct wireless_dev *wdev = ar->acs.wdev;
	struct sk_buff *skb;
	u16 width = 20;

	if (chandef->width == NL80211_CHAN_WIDTH_80)
		width = 80;
	else if (chandef->width == NL80211_CHAN_WIDTH_40)
		width = 40;

	if (width > 20) {
		/* The 40 MHz channels start at 36, 44... and 149, 157 */
		int first = chandef->chan->hw_value >= 149 ? 149 : 36;

		sec = (chandef->chan->hw_value - first) % 8 ? freq - 20 : freq + 20;
		seg0 = chandef->center_freq1;
	}

	skb = cfg80211_vendor_event_alloc(ar->hw->wiphy, wdev, 128, 0, GFP_KERNEL);
	if (!skb)
		goto out;

	if (nla_put_u8(skb, ACS_ATTR_PRIMARY_CHANNEL,
		       ieee80211_frequency_to_channel(freq)) ||
	    nla_put_u8(skb, ACS_ATTR_SECONDARY_CHANNEL,
		       sec ? ieee80211_frequency_to_channel(sec) : 0) ||
	    nla_put_u8(skb, ACS_ATTR_VHT_SEG0_CENTER_CHANNEL,
		       seg0 ? ieee80211_frequency_to_channel(seg0) : 0) ||
	    nla_put_u8(skb, ACS_ATTR_VHT_SEG1_CENTER_CHANNEL, 0) ||
	    nla_put_u32(skb, ACS_ATTR_PRIMARY_FREQUENCY, freq) ||
	    nla_put_u32(skb, ACS_ATTR_SECONDARY_FREQUENCY, sec) ||
	    nla_put_u32(skb, ACS_ATTR_VHT_SEG0_CENTER_FREQUENCY, seg0) ||
	    nla_put_u32(skb, ACS_ATTR_VHT_SEG1_CENTER_FREQUENCY, 0) ||
	    nla_put_u16(skb, ACS_ATTR_CHWIDTH, width) ||
	    nla_put_u8(skb, ACS_ATTR_HW_MODE,
		       chandef->chan->band == NL80211_BAND_2GHZ ? ACS_MODE_11G :
								  ACS_MODE_11A)) {
		kfree_skb(skb);
		goto out;
	}

	ath11k_dbg(ar->ab, ATH11K_DBG_MAC, "acs selected %u MHz, width %u MHz\n",
		   freq, width);
	cfg80211_vendor_event(skb, GFP_KERNEL);
out:
	dev_put(wdev->netdev);
}

static int ath11k_acs_do(struct wiphy *wiphy, struct wireless_dev *wdev,
			 const void *data, int data_len)
{
	struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(wiphy);
	struct ath11k *ar = hw->priv;
	struct nlattr *tb[ACS_ATTR_MAX + 1];
	struct ieee80211_channel *chan;
	unsigned int width = 20;
	int ret;

	ret = nla_parse_deprecated(tb, ACS_ATTR_MAX, data, data_len, ath11k_acs_policy,
				   NULL);
	if (ret)
		return ret;
	if (!tb[ACS_ATTR_HW_MODE])
		return -EINVAL;

	/* A request replaces the one before, whose event nobody waits for */
	if (cancel_delayed_work_sync(&ar->acs.work))
		dev_put(ar->acs.wdev->netdev);

	chan = ath11k_acs_select(ar, tb);
	if (!chan)
		return -ENOENT;

	if (tb[ACS_ATTR_CHWIDTH])
		width = nla_get_u16(tb[ACS_ATTR_CHWIDTH]);
	else if (nla_get_flag(tb[ACS_ATTR_VHT_ENABLED]))
		width = 80;
	else if (nla_get_flag(tb[ACS_ATTR_HT40_ENABLED]))
		width = 40;

	ath11k_acs_set_width(ar, chan, width, &ar->acs.chandef);
	ar->acs.wdev = wdev;
	dev_hold(wdev->netdev);
	schedule_delayed_work(&ar->acs.work, msecs_to_jiffies(ATH11K_ACS_DELAY_MS));

	return 0;
}

static const struct wiphy_vendor_command ath11k_vendor_commands[] = {
	{
		.info = {
			.vendor_id = QCA_NL80211_VENDOR_ID,
			.subcmd = QCA_NL80211_VENDOR_SUBCMD_DO_ACS,
		},
		.flags = WIPHY_VENDOR_CMD_NEED_WDEV | WIPHY_VENDOR_CMD_NEED_NETDEV,
		.doit = ath11k_acs_do,
		.policy = ath11k_acs_policy,
		.maxattr = ACS_ATTR_MAX,
	},
};

static const struct nl80211_vendor_cmd_info ath11k_vendor_events[] = {
	{
		.vendor_id = QCA_NL80211_VENDOR_ID,
		.subcmd = QCA_NL80211_VENDOR_SUBCMD_DO_ACS,
	},
};

void ath11k_acs_init(struct ath11k *ar)
{
	struct wiphy *wiphy = ar->hw->wiphy;

	INIT_DELAYED_WORK(&ar->acs.work, ath11k_acs_work);

	wiphy->vendor_commands = ath11k_vendor_commands;
	wiphy->n_vendor_commands = ARRAY_SIZE(ath11k_vendor_commands);
	wiphy->vendor_events = ath11k_vendor_events;
	wiphy->n_vendor_events = ARRAY_SIZE(ath11k_vendor_events);
}

void ath11k_acs_deinit(struct ath11k *ar)
{
	if (cancel_delayed_work_sync(&ar->acs.work))
		dev_put(ar->acs.wdev->netdev);
}
