// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - mac80211 glue
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/etherdevice.h>
#include <net/mac80211.h>
#include <asm/unaligned.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"

static char *mac_addr;
module_param(mac_addr, charp, 0444);
MODULE_PARM_DESC(mac_addr, "Override W1 WiFi MAC address (xx:xx:xx:xx:xx:xx)");

unsigned int w1_debug;
module_param(w1_debug, uint, 0644);
MODULE_PARM_DESC(w1_debug, "Enable verbose TX/RX debug logging");

static struct ieee80211_channel w1_2ghz_channels[] = {
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2412, .hw_value = 1, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2417, .hw_value = 2, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2422, .hw_value = 3, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2427, .hw_value = 4, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2432, .hw_value = 5, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2437, .hw_value = 6, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2442, .hw_value = 7, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2447, .hw_value = 8, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2452, .hw_value = 9, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2457, .hw_value = 10, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2462, .hw_value = 11, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2467, .hw_value = 12, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2472, .hw_value = 13, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2484, .hw_value = 14, .max_power = 20 },
};

static struct ieee80211_channel w1_5ghz_channels[] = {
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5180, .hw_value = 36, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5200, .hw_value = 40, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5220, .hw_value = 44, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5240, .hw_value = 48, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5260, .hw_value = 52, .max_power = 20,
	  .flags = IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5280, .hw_value = 56, .max_power = 20,
	  .flags = IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5300, .hw_value = 60, .max_power = 20,
	  .flags = IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5320, .hw_value = 64, .max_power = 20,
	  .flags = IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5745, .hw_value = 149, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5765, .hw_value = 153, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5785, .hw_value = 157, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5805, .hw_value = 161, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5825, .hw_value = 165, .max_power = 20 },
};

static struct ieee80211_rate w1_2ghz_rates[] = {
	{ .bitrate = 10, .hw_value = 0, .hw_value_short = 0, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 20, .hw_value = 1, .hw_value_short = 1, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55, .hw_value = 2, .hw_value_short = 2, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 3, .hw_value_short = 3, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60, .hw_value = 4, .hw_value_short = 4, .flags = 0 },
	{ .bitrate = 90, .hw_value = 5, .hw_value_short = 5, .flags = 0 },
	{ .bitrate = 120, .hw_value = 6, .hw_value_short = 6, .flags = 0 },
	{ .bitrate = 180, .hw_value = 7, .hw_value_short = 7, .flags = 0 },
	{ .bitrate = 240, .hw_value = 8, .hw_value_short = 8, .flags = 0 },
	{ .bitrate = 360, .hw_value = 9, .hw_value_short = 9, .flags = 0 },
	{ .bitrate = 480, .hw_value = 10, .hw_value_short = 10, .flags = 0 },
	{ .bitrate = 540, .hw_value = 11, .hw_value_short = 11, .flags = 0 },
};

static struct ieee80211_rate w1_5ghz_rates[] = {
	{ .bitrate = 60, .hw_value = 4, .hw_value_short = 4, .flags = 0 },
	{ .bitrate = 90, .hw_value = 5, .hw_value_short = 5, .flags = 0 },
	{ .bitrate = 120, .hw_value = 6, .hw_value_short = 6, .flags = 0 },
	{ .bitrate = 180, .hw_value = 7, .hw_value_short = 7, .flags = 0 },
	{ .bitrate = 240, .hw_value = 8, .hw_value_short = 8, .flags = 0 },
	{ .bitrate = 360, .hw_value = 9, .hw_value_short = 9, .flags = 0 },
	{ .bitrate = 480, .hw_value = 10, .hw_value_short = 10, .flags = 0 },
	{ .bitrate = 540, .hw_value = 11, .hw_value_short = 11, .flags = 0 },
};

static struct ieee80211_supported_band w1_band_2ghz = {
	.channels = w1_2ghz_channels,
	.n_channels = ARRAY_SIZE(w1_2ghz_channels),
	.bitrates = w1_2ghz_rates,
	.n_bitrates = ARRAY_SIZE(w1_2ghz_rates),
	.band = NL80211_BAND_2GHZ,
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40,
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_8K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_NONE,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(72),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static struct ieee80211_supported_band w1_band_5ghz = {
	.channels = w1_5ghz_channels,
	.n_channels = ARRAY_SIZE(w1_5ghz_channels),
	.bitrates = w1_5ghz_rates,
	.n_bitrates = ARRAY_SIZE(w1_5ghz_rates),
	.band = NL80211_BAND_5GHZ,
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		       IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40,
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_8K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_NONE,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(150),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static const u32 w1_cipher_suites[] = {
	WLAN_CIPHER_SUITE_WEP40,
	WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
};

static int w1_op_start(struct ieee80211_hw *hw)
{
	struct w1_dev *w1 = hw->priv;
	int ret;

	ret = w1_hw_start(w1);
	if (ret)
		return ret;

	w1_set_cam_mode(w1, 0, MODE_STA);
	return 0;
}

static void w1_op_stop(struct ieee80211_hw *hw)
{
	struct w1_dev *w1 = hw->priv;

	w1_hw_stop(w1);
}

static int w1_op_add_interface(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	if (vif->type != NL80211_IFTYPE_STATION &&
	    vif->type != NL80211_IFTYPE_MONITOR)
		return -EOPNOTSUPP;

	w1->vif = vif;
	w1_set_mac_addr(w1, vif->addr);
	w1_set_cam_mode(w1, 0, MODE_STA);
	w1_interface_enable(w1, 0, true);
	return 0;
}

static void w1_op_remove_interface(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	w1_interface_enable(w1, 0, false);
	if (w1->vif == vif)
		w1->vif = NULL;
	w1->associated = false;
	w1->sta_id = 0;
}

static int w1_op_change_interface(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif,
				  enum nl80211_iftype new_type, bool p2p)
{
	if (new_type != NL80211_IFTYPE_STATION &&
	    new_type != NL80211_IFTYPE_MONITOR)
		return -EOPNOTSUPP;
	return 0;
}

static int w1_op_config(struct ieee80211_hw *hw, u32 changed)
{
	struct w1_dev *w1 = hw->priv;
	struct ieee80211_conf *conf = &hw->conf;

	if (changed & IEEE80211_CONF_CHANGE_CHANNEL)
		w1_set_channel(w1, &conf->chandef, 0);

	if (changed & IEEE80211_CONF_CHANGE_RETRY_LIMITS)
		w1_set_retry_limits(w1, conf->long_frame_max_tx_count,
				    conf->short_frame_max_tx_count);

	return 0;
}

static void w1_op_bss_info_changed(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif,
				   struct ieee80211_bss_conf *info,
				   u32 changed)
{
	struct w1_dev *w1 = hw->priv;

	if (changed & BSS_CHANGED_BSSID) {
		if (!is_zero_ether_addr(info->bssid))
			w1_set_bssid(w1, info->bssid);
	}

	if (changed & BSS_CHANGED_ASSOC) {
		bool was_associated = w1->associated;

		w1->associated = info->assoc;
		if (info->assoc) {
			w1->sta_id = 1;
			if (!was_associated)
				w1_connect_channel(w1);
		} else {
			w1->sta_id = 0;
		}
	}

	if (changed & BSS_CHANGED_ERP_PREAMBLE)
		w1_set_preamble(w1, info->use_short_preamble);

	if (changed & BSS_CHANGED_ERP_SLOT)
		w1_set_slot_time(w1, info->use_short_slot ? 9 : 20);
}

static void w1_op_configure_filter(struct ieee80211_hw *hw,
				   unsigned int changed_flags,
				   unsigned int *total_flags,
				   u64 multicast)
{
	*total_flags &= FIF_ALLMULTI | FIF_FCSFAIL | FIF_PLCPFAIL |
		FIF_CONTROL | FIF_OTHER_BSS | FIF_BCN_PRBRESP_PROMISC |
		FIF_PROBE_REQ;
}

static int w1_op_set_rts_threshold(struct ieee80211_hw *hw, u32 value)
{
	struct w1_dev *w1 = hw->priv;

	if (w1_debug)
		pr_info("aml_w1: rts threshold %u\n", value);
	return 0;
}

static int w1_op_set_frag_threshold(struct ieee80211_hw *hw, u32 value)
{
	return 0;
}

static int w1_op_conf_tx(struct ieee80211_hw *hw,
			 struct ieee80211_vif *vif, u16 ac,
			 const struct ieee80211_tx_queue_params *params)
{
	static const u8 w1_ac_map[4] = { 3, 2, 0, 1 };
	struct w1_dev *w1 = hw->priv;
	u8 cwmin, cwmax;

	if (ac > 3)
		return -EINVAL;

	cwmin = params->cw_min ? __ilog2_u32(params->cw_min + 1) : 0;
	cwmax = params->cw_max ? __ilog2_u32(params->cw_max + 1) : 0;

	if (w1_debug > 1)
		pr_info("aml_w1: conf_tx ac=%u->%u aifs=%u cw=%u/%u txop=%u\n",
			ac, w1_ac_map[ac], params->aifs, cwmin, cwmax,
			params->txop);
	w1_set_ac_param(w1, 0, w1_ac_map[ac], params->aifs, cwmin, cwmax,
			params->txop);
	return 0;
}

static int w1_op_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
			 struct ieee80211_vif *vif, struct ieee80211_sta *sta,
			 struct ieee80211_key_conf *key)
{
	/*
	 * Stage-B keeps encryption in mac80211 software crypto.  Returning
	 * -EOPNOTSUPP makes mac80211 keep the key in software and hand us
	 * already protected frames; W1 hardware CAM offload remains future work.
	 */
	return -EOPNOTSUPP;
}

static int w1_op_sta_state(struct ieee80211_hw *hw,
			   struct ieee80211_vif *vif,
			   struct ieee80211_sta *sta,
			   enum ieee80211_sta_state old_state,
			   enum ieee80211_sta_state new_state)
{
	struct w1_dev *w1 = hw->priv;

	if (old_state < IEEE80211_STA_ASSOC &&
	    new_state >= IEEE80211_STA_ASSOC) {
		w1->sta_id = 1;
		w1_register_sta(w1, 0, w1->sta_id, sta->addr, false);
	} else if (old_state >= IEEE80211_STA_ASSOC &&
		   new_state < IEEE80211_STA_ASSOC) {
		if (w1->sta_id)
			w1_unregister_sta(w1, 0, w1->sta_id);
		w1->sta_id = 0;
	}
	return 0;
}

static void w1_op_sw_scan_start(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif,
				const u8 *mac_addr)
{
	struct w1_dev *w1 = hw->priv;

	w1->scan_in_progress = true;
}

static void w1_op_sw_scan_complete(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	w1->scan_in_progress = false;
	if (hw->conf.chandef.chan)
		w1_set_channel(w1, &hw->conf.chandef, 0);
}

static void w1_op_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			u32 queues, bool drop)
{
	struct w1_dev *w1 = hw->priv;

	if (drop) {
		struct sk_buff *skb;

		while ((skb = skb_dequeue(&w1->tx_queue)) != NULL)
			dev_kfree_skb_any(skb);
	}
}

static const struct ieee80211_ops w1_ops = {
	.tx = w1_tx,
	.start = w1_op_start,
	.stop = w1_op_stop,
	.add_interface = w1_op_add_interface,
	.remove_interface = w1_op_remove_interface,
	.change_interface = w1_op_change_interface,
	.config = w1_op_config,
	.bss_info_changed = w1_op_bss_info_changed,
	.configure_filter = w1_op_configure_filter,
	.set_rts_threshold = w1_op_set_rts_threshold,
	.set_frag_threshold = w1_op_set_frag_threshold,
	.conf_tx = w1_op_conf_tx,
	.set_key = w1_op_set_key,
	.sta_state = w1_op_sta_state,
	.sw_scan_start = w1_op_sw_scan_start,
	.sw_scan_complete = w1_op_sw_scan_complete,
	.flush = w1_op_flush,
};

static int __init w1_init(void)
{
	struct ieee80211_hw *hw;
	struct w1_dev *w1;
	int ret;

	hw = ieee80211_alloc_hw(sizeof(*w1), &w1_ops);
	if (!hw)
		return -ENOMEM;

	w1 = hw->priv;
	memset(w1, 0, sizeof(*w1));
	w1->hw = hw;
	hw->queues = 4;
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
		BIT(NL80211_IFTYPE_MONITOR);
	hw->wiphy->flags |= WIPHY_FLAG_NETNS_OK;
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &w1_band_2ghz;
	hw->wiphy->bands[NL80211_BAND_5GHZ] = &w1_band_5ghz;
	hw->wiphy->cipher_suites = w1_cipher_suites;
	hw->wiphy->n_cipher_suites = ARRAY_SIZE(w1_cipher_suites);
	hw->wiphy->max_scan_ssids = 2;
	hw->wiphy->max_scan_ie_len = 512;
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, REPORTS_TX_ACK_STATUS);
	hw->max_rates = 4;
	hw->max_rate_tries = 7;

	if (mac_addr) {
		u8 addr[ETH_ALEN];

		if (!mac_pton(mac_addr, addr)) {
			pr_err("aml_w1: invalid mac_addr parameter\n");
			ret = -EINVAL;
			goto err_free;
		}
		ether_addr_copy(w1->mac_addr, addr);
	}

	ret = w1_hw_probe(w1, NULL);
	if (ret)
		goto err_free;

	SET_IEEE80211_DEV(hw, w1->dev);

	if (is_zero_ether_addr(w1->mac_addr))
		w1_get_mac_addr(w1, w1->mac_addr);
	SET_IEEE80211_PERM_ADDR(hw, w1->mac_addr);

	ret = ieee80211_register_hw(hw);
	if (ret) {
		pr_err("aml_w1: ieee80211_register_hw failed: %d\n", ret);
		w1_hw_remove(w1);
		goto err_free;
	}

	pr_info("aml_w1: registered mac80211 device %s\n",
		wiphy_name(hw->wiphy));
	return 0;

err_free:
	ieee80211_free_hw(hw);
	return ret;
}

static void __exit w1_exit(void)
{
	struct w1_dev *w1 = w1_global;
	struct ieee80211_hw *hw;

	if (!w1)
		return;
	hw = w1->hw;
	ieee80211_unregister_hw(hw);
	w1_hw_remove(w1);
	ieee80211_free_hw(hw);
}

module_init(w1_init);
module_exit(w1_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Amlogic W1 WiFi mac80211 driver");
MODULE_AUTHOR("aml_bt_modern");
