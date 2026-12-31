// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - mac80211 glue
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
#include <linux/ipv6.h>
#include <linux/pm_wakeup.h>
#include <net/addrconf.h>
#include <net/mac80211.h>
#include <asm/unaligned.h>
#include <linux/reboot.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"

static char *mac_addr;
module_param(mac_addr, charp, 0444);
MODULE_PARM_DESC(mac_addr, "Override W1 WiFi MAC address (xx:xx:xx:xx:xx:xx)");

unsigned int w1_debug;
module_param(w1_debug, uint, 0644);
MODULE_PARM_DESC(w1_debug, "Enable verbose TX/RX debug logging");

unsigned int w1_health;
module_param(w1_health, uint, 0644);
MODULE_PARM_DESC(w1_health, "Periodic W1 IRQ/TX/RX health logging");

/*
 * The W1 RX ring is 224 * 512 = 112 KiB. Advertise 64 KiB A-MPDU
 * (HT factor 3 / VHT exponent 3) so AP downlink is not capped at 8 KiB;
 * 128 KiB was tested and regressed due to RX ring pressure.
 */
#define W1_VHT_MAX_AMPDU_EXP	3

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
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_LDPC_CODING |
		       IEEE80211_HT_CAP_MAX_AMSDU |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_NONE,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(72),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
	.vht_cap = {
		.vht_supported = true,
		.cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_7991 |
		       (W1_VHT_MAX_AMPDU_EXP <<
			IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_SHIFT) |
		       IEEE80211_VHT_CAP_RXLDPC |
		       IEEE80211_VHT_CAP_SHORT_GI_80 |
		       IEEE80211_VHT_CAP_RXSTBC_1,
		.vht_mcs = {
			.rx_mcs_map = cpu_to_le16(0xfffe),
			.rx_highest = cpu_to_le16(390),
			.tx_mcs_map = cpu_to_le16(0xfffe),
			.tx_highest = cpu_to_le16(390),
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
		       IEEE80211_HT_CAP_SGI_40 |
		       IEEE80211_HT_CAP_LDPC_CODING |
		       IEEE80211_HT_CAP_MAX_AMSDU |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_NONE,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(150),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
	.vht_cap = {
		.vht_supported = true,
		.cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_7991 |
		       (W1_VHT_MAX_AMPDU_EXP <<
			IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_SHIFT) |
		       IEEE80211_VHT_CAP_RXLDPC |
		       IEEE80211_VHT_CAP_SHORT_GI_80 |
		       IEEE80211_VHT_CAP_RXSTBC_1,
		.vht_mcs = {
			.rx_mcs_map = cpu_to_le16(0xfffe),
			.rx_highest = cpu_to_le16(390),
			.tx_mcs_map = cpu_to_le16(0xfffe),
			.tx_highest = cpu_to_le16(390),
		},
	},
};

static const struct ieee80211_iface_limit w1_iface_limits[] = {
	{
		.max = 1,
		.types = BIT(NL80211_IFTYPE_STATION) |
			 BIT(NL80211_IFTYPE_AP) |
			 BIT(NL80211_IFTYPE_P2P_CLIENT) |
			 BIT(NL80211_IFTYPE_P2P_GO),
	},
	{
		.max = 1,
		.types = BIT(NL80211_IFTYPE_P2P_DEVICE),
	},
};

static const struct ieee80211_iface_combination w1_iface_combinations[] = {
	{
		.num_different_channels = 1,
		.max_interfaces = 2,
		.limits = w1_iface_limits,
		.n_limits = ARRAY_SIZE(w1_iface_limits),
	},
};

static const struct wiphy_wowlan_support w1_wowlan_support = {
	.flags = WIPHY_WOWLAN_ANY |
		 WIPHY_WOWLAN_MAGIC_PKT |
		 WIPHY_WOWLAN_DISCONNECT |
		 WIPHY_WOWLAN_EAP_IDENTITY_REQ |
		 WIPHY_WOWLAN_4WAY_HANDSHAKE,
	.n_patterns = WOW_MAX_PATTERNS,
	.pattern_max_len = WOW_PATTERN_SIZE,
	.pattern_min_len = 1,
	.max_pkt_offset = 0,
};

static bool w1_is_ap_vif(struct ieee80211_vif *vif)
{
	return vif->type == NL80211_IFTYPE_AP ||
	       vif->type == NL80211_IFTYPE_P2P_GO;
}

static const u32 w1_cipher_suites[] = {
	WLAN_CIPHER_SUITE_WEP40,
	WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	/* MFP/BIP management cipher suites are handled by mac80211 software
	 * crypto; w1_install_key() returns -EOPNOTSUPP for them.
	 */
	WLAN_CIPHER_SUITE_AES_CMAC,
	WLAN_CIPHER_SUITE_BIP_CMAC_256,
	WLAN_CIPHER_SUITE_BIP_GMAC_128,
	WLAN_CIPHER_SUITE_BIP_GMAC_256,
};

#define W1_BEACON_MISS_MS	2500	/* as the vendor driver */
#define W1_REOPEN_IRQ_MS	3000
#define W1_CHIP_MUTE_MS		6000
#define W1_RESTART_GAP_MS	15000
#define W1_TX_FAIL_FRAMES	200	/* as the vendor driver */
#define W1_TX_FAIL_MS		4000
#define W1_TX_FAIL_CONNECT	9	/* same, while connecting */
#define W1_TX_FAIL_HEARD_MS	3000
#define W1_TX_FAIL_LEVEL	-75	/* dBm */

static bool restart_now;
module_param(restart_now, bool, 0644);
MODULE_PARM_DESC(restart_now, "Test: restart the chip now");
static unsigned int restarts;
module_param(restarts, uint, 0444);
MODULE_PARM_DESC(restarts, "Chip restarts since the driver was loaded");

/* The chip gives the frames back, but none of them gets through.  An AP that is
 * off or too far away looks the same, so also require that it is still heard, at
 * a good level.  When the connection drops for that reason, the few frames of the
 * next attempts are enough.  Try once, until a frame is acked again.
 */
static bool w1_tx_all_fail(struct w1_dev *w1)
{
	unsigned long since = READ_ONCE(w1->tx_fail_since);
	unsigned long heard = READ_ONCE(w1->ap_heard);
	unsigned int frames = w1->associated ? W1_TX_FAIL_FRAMES :
					       W1_TX_FAIL_CONNECT;

	return since && READ_ONCE(w1->tx_fail_run) >= frames &&
	       time_after(jiffies, since + msecs_to_jiffies(W1_TX_FAIL_MS)) &&
	       !READ_ONCE(w1->tx_fail_restarted) && !w1->ap_mode &&
	       !w1->scan_in_progress && !w1->roc_active &&
	       heard && READ_ONCE(w1->ap_heard_level) >= W1_TX_FAIL_LEVEL &&
	       time_before(jiffies, heard + msecs_to_jiffies(W1_TX_FAIL_HEARD_MS));
}

static void w1_watchdog_work(struct work_struct *work)
{
	struct w1_dev *w1 = container_of(to_delayed_work(work),
					 struct w1_dev, watchdog);
	unsigned long since;
	const char *reason = NULL;

	if (!READ_ONCE(w1->device_started) || READ_ONCE(w1->powering_off))
		return;
	if (w1->suspended)
		goto out;

	spin_lock_bh(&w1->tx_slot_lock);
	/* nothing can be sent any more: count that as waiting too */
	if (!w1->tx_pending_since && w1->tx_inflight &&
	    !skb_queue_empty_lockless(&w1->tx_queue))
		w1->tx_pending_since = jiffies | 1;
	since = w1->tx_pending_since;
	spin_unlock_bh(&w1->tx_slot_lock);

	if (!since)
		w1->irq_reopened = false;
	if (restart_now) {
		reason = "test";
	} else if (READ_ONCE(w1->cmd_timeout)) {
		reason = "command timeout";
	} else if (since && time_after(jiffies, since +
				       msecs_to_jiffies(W1_CHIP_MUTE_MS))) {
		reason = "no TX completion";
	} else if (w1_tx_all_fail(w1)) {
		reason = "no frame acked";
	} else if (since && !w1->irq_reopened &&
		   time_after(jiffies, since +
			      msecs_to_jiffies(W1_REOPEN_IRQ_MS))) {
		w1->irq_reopened = true;
		w1_reopen_irq(w1);
	}

	if (!reason ||
	    (w1->last_restart &&
	     time_before(jiffies, w1->last_restart +
			 msecs_to_jiffies(W1_RESTART_GAP_MS))))
		goto out;

	pr_warn("aml_w1: chip restart needed (%s), inflight %u, queue %u\n",
		reason, w1->tx_inflight, skb_queue_len(&w1->tx_queue));
	restarts++;
	restart_now = false;
	if (w1_tx_all_fail(w1))
		WRITE_ONCE(w1->tx_fail_restarted, true);
	w1->restart_pending = true;
	w1_hw_stop(w1);
	cancel_delayed_work_sync(&w1->tx_work);
	cancel_delayed_work_sync(&w1->roc_work);
	w1->roc_active = false;
	w1->roc_saved_valid = false;
	w1->beacon_enabled = false;
	w1_tx_return_all(w1);
	/* op_start() then runs with the chip stopped */
	ieee80211_restart_hw(w1->hw);
	return;
out:
	queue_delayed_work(system_wq, &w1->watchdog, HZ);
}

static int w1_reboot_notify(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	struct w1_dev *w1 = container_of(nb, struct w1_dev, reboot_nb);

	WRITE_ONCE(w1->powering_off, true);
	cancel_delayed_work_sync(&w1->watchdog);
	w1_hw_stop(w1);
	cancel_delayed_work_sync(&w1->tx_work);
	cancel_delayed_work_sync(&w1->roc_work);
	return NOTIFY_DONE;
}

static int w1_op_start(struct ieee80211_hw *hw)
{
	struct w1_dev *w1 = hw->priv;
	bool restarted = w1->restart_pending;
	int ret;

	if (READ_ONCE(w1->powering_off))
		return -ENODEV;

	if (restarted) {
		ret = w1_restart_chip(w1);
		w1->last_restart = jiffies | 1;
		if (ret)
			return ret;
		w1->restart_pending = false;
	}
	w1->irq_reopened = false;
	w1->cal_channel = 0;
	WRITE_ONCE(w1->cmd_timeout, false);
	WRITE_ONCE(w1->tx_pending_since, 0);
	WRITE_ONCE(w1->tx_fail_run, 0);
	WRITE_ONCE(w1->tx_fail_since, 0);
	/* the interrupt is requested in w1_hw_start() */
	w1_tx_resume_sync(w1);

	ret = w1_hw_start(w1);
	if (ret)
		return ret;
	if (restarted) {
		w1_clear_sta_table(w1);
		w1_ba_clear_all(w1);
		/* TX packet numbers restart at 1 with the keys: a new
		 * connection is needed, the AP would drop our frames.
		 */
		if (w1->vif && w1->associated &&
		    w1->vif->type == NL80211_IFTYPE_STATION)
			ieee80211_hw_restart_disconnect(w1->vif);
	}
	queue_delayed_work(system_wq, &w1->watchdog, HZ);

	w1_remove_all_keys(w1);
	if (!w1->ap_mode)
		w1_set_cam_mode(w1, 0, MODE_STA);
	return 0;
}

static void w1_rx_level_work(struct work_struct *work)
{
	struct w1_dev *w1 = container_of(work, struct w1_dev, rx_level_work);
	u8 level = w1_wanted_rx_level(w1);
	u8 power = w1_wanted_tx_power(w1);

	if (!READ_ONCE(w1->device_started) || w1->suspended)
		return;
	if (!w1_set_rx_level(w1, level))
		WRITE_ONCE(w1->rx_level, level);
	if (power != w1->tx_power)
		w1_set_tx_power(w1, power);
}

static void w1_op_stop(struct ieee80211_hw *hw)
{
	struct w1_dev *w1 = hw->priv;

	cancel_delayed_work_sync(&w1->watchdog);
	w1_set_power_save(w1, false);
	cancel_work_sync(&w1->rx_level_work);
	cancel_delayed_work_sync(&w1->roc_work);
	w1->roc_active = false;
	w1->roc_saved_valid = false;
	if (w1->beacon_enabled) {
		w1_enable_beacon(w1, 0, false);
		w1->beacon_enabled = false;
	}
	w1_clear_sta_table(w1);
	w1_ba_clear_all(w1);
	w1_remove_all_keys(w1);
	w1_hw_stop(w1);
}

static void w1_setup_interface(struct w1_dev *w1, struct ieee80211_vif *vif,
			       bool ap)
{
	w1->vif = vif;
	w1_remove_all_keys(w1);
	w1_set_mac_addr(w1, vif->addr);
	w1->ap_mode = ap;
	if (ap) {
		w1_clear_sta_table(w1);
		w1_set_bssid(w1, vif->addr);
		w1_set_cam_mode(w1, 0, MODE_AP);
	} else {
		w1_set_cam_mode(w1, 0, MODE_STA);
	}
	w1_interface_enable(w1, 0, true);
}

static int w1_op_add_interface(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	if (vif->type == NL80211_IFTYPE_P2P_DEVICE)
		return 0;

	if (vif->type != NL80211_IFTYPE_STATION &&
	    vif->type != NL80211_IFTYPE_MONITOR &&
	    vif->type != NL80211_IFTYPE_AP &&
	    vif->type != NL80211_IFTYPE_P2P_CLIENT &&
	    vif->type != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;

	w1_setup_interface(w1, vif, w1_is_ap_vif(vif));
	return 0;
}

static void w1_op_remove_interface(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	if (vif->type == NL80211_IFTYPE_P2P_DEVICE)
		return;

	w1_set_power_save(w1, false);
	if (w1->beacon_enabled) {
		w1_enable_beacon(w1, 0, false);
		w1->beacon_enabled = false;
	}
	w1_clear_sta_table(w1);
	w1_ba_clear_all(w1);
	w1_remove_all_keys(w1);
	w1_interface_enable(w1, 0, false);
	if (w1->vif == vif)
		w1->vif = NULL;
	w1->associated = false;
	w1->sta_id = 0;
	w1->ap_mode = false;
	w1->beacon_enabled = false;
}

static int w1_op_change_interface(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif,
				  enum nl80211_iftype new_type, bool p2p)
{
	if (new_type != NL80211_IFTYPE_STATION &&
	    new_type != NL80211_IFTYPE_MONITOR &&
	    new_type != NL80211_IFTYPE_AP &&
	    new_type != NL80211_IFTYPE_P2P_CLIENT &&
	    new_type != NL80211_IFTYPE_P2P_GO)
		return -EOPNOTSUPP;

	/* The interface stays up: mac80211 does not remove it and add it again */
	w1_op_remove_interface(hw, vif);
	w1_setup_interface(hw->priv, vif, new_type == NL80211_IFTYPE_AP ||
					  new_type == NL80211_IFTYPE_P2P_GO);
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

	if (changed & IEEE80211_CONF_CHANGE_PS) {
		bool enable = (conf->flags & IEEE80211_CONF_PS) &&
			      !w1->ap_mode && w1->associated;
		int ret;

		if (w1_debug)
			pr_info("aml_w1: mac80211 PS %s (apply=%s)\n",
				(conf->flags & IEEE80211_CONF_PS) ? "on" : "off",
				enable ? "on" : "off");
		ret = w1_set_power_save(w1, enable);
		if (ret)
			pr_warn("aml_w1: set power save failed: %d\n", ret);
	}

	return 0;
}

static void w1_ap_update_beacon(struct w1_dev *w1,
				struct ieee80211_vif *vif)
{
	struct sk_buff *skb;

	if (!w1_is_ap_vif(vif))
		return;

	skb = ieee80211_beacon_get(w1->hw, vif);
	if (!skb) {
		if (w1_debug)
			pr_info("aml_w1: no AP beacon template available\n");
		return;
	}

	if (w1_debug)
		pr_info("aml_w1: AP beacon template len=%u\n", skb->len);
	if (w1_set_beacon_buf(w1, 0, skb->data, skb->len))
		pr_warn_ratelimited("aml_w1: failed to update beacon buffer\n");
	dev_kfree_skb_any(skb);
}

static void w1_roc_restore_channel(struct w1_dev *w1)
{
	if (!w1->roc_saved_valid || !w1->roc_saved_chandef.chan)
		return;

	w1_set_channel(w1, &w1->roc_saved_chandef, 0);
	if (w1->associated)
		w1_connect_channel(w1);
	w1->roc_saved_valid = false;
}

static void w1_roc_work(struct work_struct *work)
{
	struct w1_dev *w1 = container_of(to_delayed_work(work),
					 struct w1_dev, roc_work);

	if (!w1->roc_active)
		return;
	w1->roc_active = false;
	if (w1_debug)
		pr_info("aml_w1: ROC expired\n");
	w1_roc_restore_channel(w1);
	ieee80211_remain_on_channel_expired(w1->hw);
}

static int w1_op_remain_on_channel(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif,
				   struct ieee80211_channel *chan,
				   int duration,
				   enum ieee80211_roc_type type)
{
	struct w1_dev *w1 = hw->priv;
	struct cfg80211_chan_def chandef;
	int ret;

	if (!READ_ONCE(w1->device_started))
		return -ENODEV;
	if (w1->roc_active)
		return -EBUSY;

	cfg80211_chandef_create(&chandef, chan, NL80211_CHAN_NO_HT);

	if ((w1->associated || w1->ap_mode) && hw->conf.chandef.chan) {
		w1->roc_saved_chandef = hw->conf.chandef;
		w1->roc_saved_valid = true;
	} else {
		w1->roc_saved_valid = false;
	}

	ret = w1_set_channel(w1, &chandef, 0);
	if (ret) {
		w1->roc_saved_valid = false;
		return ret;
	}

	if (w1_debug)
		pr_info("aml_w1: ROC chan=%u freq=%u duration=%d\n",
			chan->hw_value, chan->center_freq, duration);
	w1->roc_active = true;
	ieee80211_ready_on_channel(hw);
	ieee80211_queue_delayed_work(hw, &w1->roc_work,
				     msecs_to_jiffies(duration));
	return 0;
}

static int w1_op_cancel_remain_on_channel(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	cancel_delayed_work_sync(&w1->roc_work);
	if (w1->roc_active) {
		w1->roc_active = false;
		w1_roc_restore_channel(w1);
	}
	if (w1_debug)
		pr_info("aml_w1: ROC cancelled\n");
	return 0;
}

static int w1_op_start_ap(struct ieee80211_hw *hw,
			  struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;
	const struct cfg80211_chan_def *chandef = &vif->bss_conf.chandef;

	if (!chandef->chan)
		chandef = &hw->conf.chandef;

	if (w1_debug)
		pr_info("aml_w1: start AP %pM\n", vif->addr);

	w1_set_power_save(w1, false);
	w1->ap_mode = true;
	w1->associated = false;
	w1->sta_id = 0;
	w1->beacon_enabled = false;
	w1->beacon_interval = vif->bss_conf.beacon_int ?: 100;
	w1_clear_sta_table(w1);
	w1_ba_clear_all(w1);
	/* Do not clear keys here: mac80211 may install the group key before
	 * start_ap() (notably for WEP open-mode APs).
	 */

	w1_set_mac_addr(w1, vif->addr);
	w1_set_bssid(w1, vif->addr);
	w1_set_cam_mode(w1, 0, MODE_AP);
	w1_interface_enable(w1, 0, true);

	if (chandef->chan) {
		w1_set_channel(w1, chandef, 0);
		w1_connect_channel(w1);
	} else {
		w1_dpd_memory_download(w1);
	}

	w1_set_preamble(w1, vif->bss_conf.use_short_preamble);
	w1_set_slot_time(w1,
		(vif->bss_conf.chandef.chan &&
		 vif->bss_conf.chandef.chan->band == NL80211_BAND_5GHZ) ||
		vif->bss_conf.use_short_slot ? 9 : 20);
	return 0;
}

static void w1_op_stop_ap(struct ieee80211_hw *hw,
			  struct ieee80211_vif *vif)
{
	struct w1_dev *w1 = hw->priv;

	if (w1_debug)
		pr_info("aml_w1: stop AP %pM\n", vif->addr);
	w1_set_power_save(w1, false);
	if (w1->beacon_enabled) {
		w1_enable_beacon(w1, 0, false);
		w1->beacon_enabled = false;
	}
	w1_clear_sta_table(w1);
	w1_ba_clear_all(w1);
	w1_remove_all_keys(w1);
}

static void w1_op_bss_info_changed(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif,
				   struct ieee80211_bss_conf *info,
				   u32 changed)
{
	struct w1_dev *w1 = hw->priv;
	bool ap = w1_is_ap_vif(vif);

	if (changed & BSS_CHANGED_BSSID) {
		if (!is_zero_ether_addr(info->bssid))
			w1_set_bssid(w1, info->bssid);
	}

	if (ap) {
		if (changed & BSS_CHANGED_BEACON)
			w1_ap_update_beacon(w1, vif);
		if (changed & BSS_CHANGED_BEACON_INT) {
			w1->beacon_interval = info->beacon_int ?: 100;
			if (w1->beacon_enabled)
				w1_set_beacon_interval(w1, 0,
						       w1->beacon_interval);
		}
		if (changed & BSS_CHANGED_BEACON_ENABLED) {
			if (info->enable_beacon) {
				if (info->beacon_int)
					w1->beacon_interval = info->beacon_int;
				w1_set_beacon_interval(w1, 0,
						       w1->beacon_interval ?: 100);
				w1_enable_beacon(w1, 0, true);
				w1->beacon_enabled = true;
			} else if (w1->beacon_enabled) {
				w1_enable_beacon(w1, 0, false);
				w1->beacon_enabled = false;
			}
		}
		if (changed & BSS_CHANGED_P2P_PS) {
			u8 ctw = info->p2p_noa_attr.oppps_ctwindow;
			u8 ctwin = ctw & IEEE80211_P2P_OPPPS_CTWINDOW_MASK;
			bool enable = (ctw & IEEE80211_P2P_OPPPS_ENABLE_BIT) &&
				ctwin;

			w1_set_p2p_oppps(w1, 0, enable ? ctwin : 0);
		}
	} else if (changed & BSS_CHANGED_ASSOC) {
		bool was_associated = w1->associated;

		w1->associated = info->assoc;
		if (info->assoc) {
			w1->sta_id = 1;
			if (!was_associated) {
				w1_connect_channel(w1);
				w1_set_tx_lifetime(w1, 999);
				w1_set_beacon_miss(w1, 0, W1_BEACON_MISS_MS);
				w1_set_sta_beacon(w1, 0, info->beacon_int ?: 100,
						  false);
				w1_set_keep_alive(w1, 0, info->bssid, true);
			}
		} else {
			if (was_associated) {
				w1_set_beacon_miss(w1, 0, 0);
				w1_set_keep_alive(w1, 0, NULL, false);
			}
			w1_set_power_save(w1, false);
			w1->sta_id = 0;
		}
		if (w1->associated != was_associated) {
			WRITE_ONCE(w1->bcn_level, 0);
			schedule_work(&w1->rx_level_work);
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
	struct w1_dev *w1 = hw->priv;

	/* W1 firmware uploads all received frames; there is no host-visible
	 * RX filter command/register in the W1 command set.  Accept the
	 * software-filterable flags so monitor/promiscuous mode works and
	 * reject FCS/PLCP reporting that the RX descriptor cannot provide.
	 */
	if (w1_debug > 1)
		pr_info("aml_w1: configure_filter changed=0x%x total=0x%x\n",
			changed_flags, *total_flags);
	*total_flags &= FIF_ALLMULTI | FIF_CONTROL | FIF_OTHER_BSS |
		FIF_BCN_PRBRESP_PROMISC | FIF_PROBE_REQ;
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
	struct w1_dev *w1 = hw->priv;

	if (cmd == SET_KEY)
		return w1_install_key(w1, sta, key);

	if (cmd == DISABLE_KEY)
		w1_remove_key(w1, key);
	return 0;
}

static int w1_op_sta_state(struct ieee80211_hw *hw,
			   struct ieee80211_vif *vif,
			   struct ieee80211_sta *sta,
			   enum ieee80211_sta_state old_state,
			   enum ieee80211_sta_state new_state)
{
	struct w1_dev *w1 = hw->priv;
	bool ap = w1_is_ap_vif(vif);

	if (sta->max_amsdu_len &&
	    sta->max_amsdu_len > W1_MAX_AMSDU_LEN)
		sta->max_amsdu_len = W1_MAX_AMSDU_LEN;

	if (old_state < IEEE80211_STA_ASSOC &&
	    new_state >= IEEE80211_STA_ASSOC) {
		u16 aid = ap ? sta->aid : 1;

		w1_remove_sta_keys(w1, sta->addr, 0);
		if (ap) {
			if (!aid)
				aid = 1;
			w1_add_sta_entry(w1, sta->addr, aid);
		} else {
			w1->sta_id = 1;
			/* The firmware keeps a client in slot 1 but looks for
			 * its AID in the TIM of the beacons.
			 */
			if (vif->bss_conf.aid)
				aid = vif->bss_conf.aid;
		}
		w1_register_sta(w1, 0, aid, sta->addr, false);
	} else if (old_state >= IEEE80211_STA_ASSOC &&
		   new_state < IEEE80211_STA_ASSOC) {
		u16 aid = ap ? (u16)(sta->aid & 0xff) : w1->sta_id;

		w1_remove_sta_keys(w1, sta->addr, aid);
		if (aid)
			w1_unregister_sta(w1, 0, aid);
		if (ap)
			w1_del_sta_entry(w1, sta->addr);
		else
			w1->sta_id = 0;
		w1_ba_del_sta(w1, sta->addr);
	}
	return 0;
}

static u8 w1_sta_id_for_mac(struct w1_dev *w1, const u8 *mac)
{
	if (!w1->ap_mode)
		return 1;
	return w1_lookup_sta_id(w1, mac);
}

static int w1_op_ampdu_action(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif,
			      struct ieee80211_ampdu_params *params)
{
	struct w1_dev *w1 = hw->priv;
	struct ieee80211_sta *sta = params->sta;
	u8 sta_id;
	u8 tid = params->tid;
	u16 ssn = params->ssn;
	u16 buf_size = params->buf_size;
	int ret = 0;

	if (!sta || tid >= 8)
		return -EINVAL;
	sta_id = w1_sta_id_for_mac(w1, sta->addr);
	if (!READ_ONCE(w1->device_started) || !sta_id) {
		switch (params->action) {
		case IEEE80211_AMPDU_TX_STOP_CONT:
			ieee80211_stop_tx_ba_cb_irqsafe(vif, sta->addr, tid);
			fallthrough;
		case IEEE80211_AMPDU_TX_STOP_FLUSH:
		case IEEE80211_AMPDU_TX_STOP_FLUSH_CONT:
			w1_ba_clear(w1, sta->addr, tid);
			return 0;
		case IEEE80211_AMPDU_RX_STOP:
			return 0;
		default:
			return sta_id ? -ENODEV : -ENOENT;
		}
	}

	switch (params->action) {
	case IEEE80211_AMPDU_TX_START:
		ret = w1_ba_set_tx(w1, sta->addr, tid, params->ssn, 0);
		if (ret)
			return ret;
		if (w1_debug)
			pr_info("aml_w1: ampdu tx start sta=%pM tid=%u ssn=%u\n",
				sta->addr, tid, params->ssn);
		/* W1 BA setup is issued in TX_OPERATIONAL once the peer
		 * accepted the ADDBA handshake. */
		return IEEE80211_AMPDU_TX_START_IMMEDIATE;

	case IEEE80211_AMPDU_TX_OPERATIONAL:
		if (!w1_ba_get_tx(w1, sta->addr, tid, &ssn, &buf_size))
			ssn = 0;
		if (!buf_size)
			buf_size = params->buf_size;
		ret = w1_add_ba(w1, 0, sta_id, tid, ssn, buf_size,
				BA_INITIATOR);
		if (w1_debug)
			pr_info("aml_w1: addba tx operational sta=%pM tid=%u ssn=%u size=%u ret=%d\n",
				sta->addr, tid, ssn, buf_size, ret);
		if (!ret) {
			w1_ba_set_tx(w1, sta->addr, tid, ssn, buf_size);
			msleep(5);
		}
		return ret;

	case IEEE80211_AMPDU_TX_STOP_CONT:
		w1_del_ba(w1, 0, sta_id, tid, BA_INITIATOR);
		w1_ba_clear(w1, sta->addr, tid);
		ieee80211_stop_tx_ba_cb_irqsafe(vif, sta->addr, tid);
		return 0;

	case IEEE80211_AMPDU_TX_STOP_FLUSH:
	case IEEE80211_AMPDU_TX_STOP_FLUSH_CONT:
		w1_del_ba(w1, 0, sta_id, tid, BA_INITIATOR);
		w1_ba_clear(w1, sta->addr, tid);
		return 0;

	case IEEE80211_AMPDU_RX_START:
		ret = w1_add_ba(w1, 0, sta_id, tid, params->ssn,
				params->buf_size, BA_RESPONDER);
		if (w1_debug)
			pr_info("aml_w1: ampdu rx start sta=%pM tid=%u ssn=%u size=%u ret=%d\n",
				sta->addr, tid, params->ssn,
				params->buf_size, ret);
		return ret;

	case IEEE80211_AMPDU_RX_STOP:
		w1_del_ba(w1, 0, sta_id, tid, BA_RESPONDER);
		return 0;

	default:
		return -EOPNOTSUPP;
	}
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
	schedule_work(&w1->rx_level_work);
}

#define W1_FLUSH_TIMEOUT_MS	200

static bool w1_tx_idle(struct w1_dev *w1)
{
	bool idle;

	/* tx_work counts a frame in flight before it leaves tx_queue */
	if (!skb_queue_empty_lockless(&w1->tx_queue))
		return false;
	spin_lock_bh(&w1->tx_slot_lock);
	idle = !w1->tx_inflight;
	spin_unlock_bh(&w1->tx_slot_lock);
	return idle;
}

static void w1_op_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			u32 queues, bool drop)
{
	struct w1_dev *w1 = hw->priv;
	ktime_t end;

	if (drop) {
		w1_tx_drop_queue(w1);
		return;
	}

	end = ktime_add_ms(ktime_get(), W1_FLUSH_TIMEOUT_MS);
	while (!w1_tx_idle(w1) && READ_ONCE(w1->device_started) &&
	       ktime_before(ktime_get(), end))
		usleep_range(500, 1000);
}

static void w1_update_arp_agent(struct w1_dev *w1,
				struct ieee80211_vif *vif, bool enable)
{
	struct wireless_dev *wdev;
	struct net_device *ndev;
	struct in_device *in_dev;
#if IS_ENABLED(CONFIG_IPV6)
	struct inet6_dev *idev;
	struct inet6_ifaddr *ifa6;
#endif
	u32 ipv4 = 0;
	u8 ipv6[IPV6_ADDR_BUF_LEN] = { 0 };

	if (w1->ap_mode || !vif)
		return;
	wdev = ieee80211_vif_to_wdev(vif);
	if (!wdev || !wdev->netdev)
		return;
	ndev = wdev->netdev;

	if (!enable) {
		w1_set_arp_agent(w1, 0, false, 0, NULL);
		return;
	}

	in_dev = __in_dev_get_rtnl(ndev);
	if (in_dev && in_dev->ifa_list)
		ipv4 = (__force u32)in_dev->ifa_list->ifa_local;

#if IS_ENABLED(CONFIG_IPV6)
	idev = __in6_dev_get(ndev);
	if (idev) {
		int n = 0;

		read_lock_bh(&idev->lock);
		list_for_each_entry(ifa6, &idev->addr_list, if_list) {
			unsigned int type = __ipv6_addr_type(&ifa6->addr);

			if ((ifa6->flags & IFA_F_TENTATIVE) &&
			    !(ifa6->flags & IFA_F_OPTIMISTIC))
				continue;
			if (type == IPV6_ADDR_ANY ||
			    (type & IPV6_ADDR_MULTICAST))
				continue;
			if (n >= IPV6_ADDR_BUF_LEN / sizeof(struct in6_addr))
				break;
			memcpy(ipv6 + n * sizeof(struct in6_addr),
			       &ifa6->addr, sizeof(struct in6_addr));
			n++;
		}
		read_unlock_bh(&idev->lock);
	}
#endif

	w1_set_arp_agent(w1, 0, true, ipv4, ipv6);
}

static int w1_suspend_refused(struct w1_dev *w1, int ret)
{
	queue_delayed_work(system_wq, &w1->watchdog, HZ);
	return ret;
}

static int w1_op_suspend(struct ieee80211_hw *hw,
			 struct cfg80211_wowlan *wow)
{
	struct w1_dev *w1 = hw->priv;
	u32 filters = 0;
	int i, ret;

	if (w1_debug)
		pr_info("aml_w1: suspend wow=%s assoc=%d ap=%d\n",
			wow ? "on" : "off", w1->associated, w1->ap_mode);

	cancel_delayed_work_sync(&w1->watchdog);
	if (w1->restart_pending || READ_ONCE(w1->cmd_timeout))
		return w1_suspend_refused(w1, -EBUSY);

	w1_set_power_save(w1, false);
	if (!wow || !w1->associated || w1->ap_mode)
		return w1_suspend_refused(w1, 1);

	cancel_delayed_work_sync(&w1->tx_work);
	w1_tx_drop_queue(w1);

	if (wow->any)
		filters |= WOW_FILTER_OPTION_ANY;
	if (wow->magic_pkt)
		filters |= WOW_FILTER_OPTION_MAGIC_PACKET;
	if (wow->disconnect)
		filters |= WOW_FILTER_OPTION_DISCONNECT;
	if (wow->gtk_rekey_failure)
		filters |= WOW_FILTER_OPTION_GTK_ERROR;
	if (wow->eap_identity_req)
		filters |= WOW_FILTER_OPTION_EAP_REQ;
	if (wow->four_way_handshake)
		filters |= WOW_FILTER_OPTION_4WAYHS;

	for (i = 0; i < wow->n_patterns && i < WOW_MAX_PATTERNS; i++) {
		int len = min_t(int, wow->patterns[i].pattern_len,
				WOW_PATTERN_SIZE);

		ret = w1_add_wow_pattern(w1, 0, i,
					 wow->patterns[i].pkt_offset,
					 wow->patterns[i].pattern,
					 wow->patterns[i].mask, len);
		if (ret) {
			pr_warn("aml_w1: wow pattern %d failed: %d\n", i, ret);
			return w1_suspend_refused(w1, ret);
		}
	}

	w1_update_arp_agent(w1, w1->vif, true);
	w1_set_sta_beacon(w1, 0, (w1->vif->bss_conf.beacon_int ?: 100) *
			  (w1->vif->bss_conf.dtim_period ?: 1), true);
	/* a few missed beacons must not wake the host */
	w1_set_beacon_miss(w1, 0, 0);
	/* The IRQ thread reads the chip: silent until resume. It also queues
	 * rx_level_work, so stop it first.
	 */
	disable_irq(w1->irq);
	cancel_work_sync(&w1->rx_level_work);
	ret = w1_set_suspend(w1, true, 1, filters);
	if (ret) {
		enable_irq(w1->irq);
		w1_update_arp_agent(w1, w1->vif, false);
		w1_set_sta_beacon(w1, 0, w1->vif->bss_conf.beacon_int ?: 100,
				  false);
		w1_set_beacon_miss(w1, 0, W1_BEACON_MISS_MS);
		pr_warn("aml_w1: wow suspend failed: %d\n", ret);
		return w1_suspend_refused(w1, ret);
	}
	WRITE_ONCE(w1->suspended, true);
	return 0;
}

static int w1_op_resume(struct ieee80211_hw *hw)
{
	struct w1_dev *w1 = hw->priv;
	int ret;

	if (w1_debug)
		pr_info("aml_w1: resume suspended=%d\n", w1->suspended);
	if (!w1->suspended)
		return 0;

	WRITE_ONCE(w1->suspended, false);
	if (!w1_wake_fw_req())
		ret = -ETIMEDOUT;
	else
		ret = w1_set_suspend(w1, false, 0, 0);
	if (ret) {
		pr_warn("aml_w1: wow resume failed: %d, chip restart\n", ret);
		WRITE_ONCE(w1->cmd_timeout, true);
	} else {
		w1_update_arp_agent(w1, w1->vif, false);
		w1_set_sta_beacon(w1, 0, w1->vif->bss_conf.beacon_int ?: 100,
				  false);
		w1_set_beacon_miss(w1, 0, 2 * W1_BEACON_MISS_MS);
		w1_tx_resume_sync(w1);
	}
	enable_irq(w1->irq);
	queue_delayed_work(system_wq, &w1->watchdog, HZ);
	return 0;
}

static void w1_op_set_wakeup(struct ieee80211_hw *hw, bool enabled)
{
	struct w1_dev *w1 = hw->priv;

	if (w1_debug)
		pr_info("aml_w1: set_wakeup %d\n", enabled);
	if (w1->dev)
		device_set_wakeup_enable(w1->dev, enabled);
}

static const struct ieee80211_ops w1_ops = {
	.tx = w1_tx,
	.wake_tx_queue = w1_wake_tx_queue,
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
	.start_ap = w1_op_start_ap,
	.stop_ap = w1_op_stop_ap,
	.remain_on_channel = w1_op_remain_on_channel,
	.cancel_remain_on_channel = w1_op_cancel_remain_on_channel,
	.sw_scan_start = w1_op_sw_scan_start,
	.sw_scan_complete = w1_op_sw_scan_complete,
	.flush = w1_op_flush,
	.ampdu_action = w1_op_ampdu_action,
	.suspend = w1_op_suspend,
	.resume = w1_op_resume,
	.set_wakeup = w1_op_set_wakeup,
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
	spin_lock_init(&w1->sta_lock);
	INIT_DELAYED_WORK(&w1->roc_work, w1_roc_work);
	INIT_DELAYED_WORK(&w1->watchdog, w1_watchdog_work);
	INIT_WORK(&w1->rx_level_work, w1_rx_level_work);
	w1->rx_level = W1_RX_LEVEL_DEFAULT;
	hw->queues = 4;
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
		BIT(NL80211_IFTYPE_MONITOR) |
		BIT(NL80211_IFTYPE_AP) |
		BIT(NL80211_IFTYPE_P2P_CLIENT) |
		BIT(NL80211_IFTYPE_P2P_GO) |
		BIT(NL80211_IFTYPE_P2P_DEVICE);
	hw->wiphy->iface_combinations = w1_iface_combinations;
	hw->wiphy->n_iface_combinations = ARRAY_SIZE(w1_iface_combinations);
	hw->wiphy->max_remain_on_channel_duration = 5000;
	hw->wiphy->wowlan = &w1_wowlan_support;
	hw->wiphy->flags |= WIPHY_FLAG_NETNS_OK;
	hw->wiphy->features |= NL80211_FEATURE_P2P_GO_CTWIN |
		NL80211_FEATURE_P2P_GO_OPPPS;
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &w1_band_2ghz;
	hw->wiphy->bands[NL80211_BAND_5GHZ] = &w1_band_5ghz;
	hw->wiphy->cipher_suites = w1_cipher_suites;
	hw->wiphy->n_cipher_suites = ARRAY_SIZE(w1_cipher_suites);
	hw->wiphy->max_scan_ssids = 2;
	hw->wiphy->max_scan_ie_len = 512;
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, REPORTS_TX_ACK_STATUS);
	ieee80211_hw_set(hw, AMPDU_AGGREGATION);
	ieee80211_hw_set(hw, SUPPORTS_PS);
	ieee80211_hw_set(hw, PS_NULLFUNC_STACK);
	/* W1 firmware handles PS; dynamic PS is required for STA fast-xmit. */
	ieee80211_hw_set(hw, SUPPORTS_DYNAMIC_PS);
	ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
	ieee80211_hw_set(hw, TX_AMSDU);
	ieee80211_hw_set(hw, SUPPORTS_AMSDU_IN_AMPDU);
	ieee80211_hw_set(hw, MFP_CAPABLE);
	/* the chip makes 5 attempts: a longer chain would never be used */
	hw->max_rates = 3;
	hw->max_rate_tries = 2;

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

	w1->reboot_nb.notifier_call = w1_reboot_notify;
	register_reboot_notifier(&w1->reboot_nb);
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
	unregister_reboot_notifier(&w1->reboot_nb);
	cancel_delayed_work_sync(&w1->roc_work);
	ieee80211_unregister_hw(hw);
	w1_hw_remove(w1);
	ieee80211_free_hw(hw);
}

module_init(w1_init);
module_exit(w1_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Amlogic W1 WiFi mac80211 driver");
MODULE_AUTHOR("aml_bt_modern");
