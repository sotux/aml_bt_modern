// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - W1 hardware CAM key management
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/etherdevice.h>
#include <linux/spinlock.h>
#include <net/mac80211.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_mac_tx_reg.h"

u8 w1_cipher_to_encrypt_type(u32 cipher)
{
	switch (cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		return WIFI_WEP64;
	case WLAN_CIPHER_SUITE_WEP104:
		return WIFI_WEP128;
	case WLAN_CIPHER_SUITE_TKIP:
		return WIFI_TKIP;
	case WLAN_CIPHER_SUITE_CCMP:
		return WIFI_AES;
	default:
		return WIFI_NO_WEP;
	}
}

u16 w1_cipher_crypto_ext_len(u32 cipher)
{
	switch (cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:
		return DP_SEC_WEP_EXP_LEN;
	case WLAN_CIPHER_SUITE_TKIP:
		return DP_SEC_TKIP_IV_LEN + DP_SEC_TKIP_MIC_LEN +
		       DP_SEC_TKIP_ICV_LEN;
	case WLAN_CIPHER_SUITE_CCMP:
		return DP_SEC_CCMP_EXP_LEN;
	default:
		return 0;
	}
}

static struct w1_key_entry *w1_key_find_by_hw_idx(struct w1_dev *w1, u8 hw_idx)
{
	struct w1_key_entry *entry;
	unsigned long flags;

	if (hw_idx >= W1_MAX_KEYS)
		return NULL;

	spin_lock_irqsave(&w1->sta_lock, flags);
	entry = &w1->key_table[hw_idx];
	if (!entry->used)
		entry = NULL;
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return entry;
}

static struct w1_key_entry *w1_key_alloc(struct w1_dev *w1, u8 *hw_idx)
{
	struct w1_key_entry *entry = NULL;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_KEYS; i++) {
		if (!w1->key_table[i].used) {
			entry = &w1->key_table[i];
			memset(entry, 0, sizeof(*entry));
			entry->used = true;
			entry->hw_idx = i;
			*hw_idx = i;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return entry;
}

static void w1_key_free(struct w1_dev *w1, struct w1_key_entry *entry)
{
	unsigned long flags;

	spin_lock_irqsave(&w1->sta_lock, flags);
	memset(entry, 0, sizeof(*entry));
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

static void w1_prepare_cam_key(u8 out[32], const u8 *key, u8 keylen, u32 cipher)
{
	memset(out, 0, 32);

	if (cipher == WLAN_CIPHER_SUITE_TKIP && keylen >= 32) {
		/* W1 expects temporal key, RX MIC key, TX MIC key; mac80211
		 * stores temporal key, TX MIC key, RX MIC key.
		 */
		memcpy(out, key, 16);
		memcpy(out + 16, key + 24, 8);
		memcpy(out + 24, key + 16, 8);
	} else {
		memcpy(out, key, min_t(u8, keylen, 32));
	}
}

static int w1_key_sta_id(struct w1_dev *w1, struct ieee80211_sta *sta)
{
	u8 sta_id;

	if (!w1->ap_mode)
		return 1;
	if (!sta)
		return 0;

	sta_id = w1_lookup_sta_id(w1, sta->addr);
	if (!sta_id)
		sta_id = sta->aid & 0xff;
	return sta_id;
}

/* Pass protected management frames up as received: the chip would decrypt them
 * wrongly. One register per frame type, same list as the vendor driver.
 */
static void w1_disable_mgmt_decrypt(struct w1_dev *w1)
{
	static const u32 regs[] = {
		MAC_RXPKT_CONTROL36, MAC_RXPKT_CONTROL40, MAC_RXPKT_CONTROL44,
		MAC_RXPKT_CONTROL48, MAC_RXPKT_CONTROL52, MAC_RXPKT_CONTROL56,
		MAC_RXPKT_CONTROL24,
	};
	struct hw_interface *hif = w1->hif;
	int i;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		u32 v = hif->hif_ops.hi_read_word(regs[i]);

		if (!(v & BIT(28)))
			hif->hif_ops.hi_write_word(regs[i], v | BIT(28));
	}
}

int w1_install_key(struct w1_dev *w1, struct ieee80211_sta *sta,
		   struct ieee80211_key_conf *key)
{
	struct w1_key_entry *entry;
	u8 enc_type, hw_idx, key_len, key32[32];
	bool pairwise;
	int sta_id = 0;
	int ret;

	enc_type = w1_cipher_to_encrypt_type(key->cipher);
	if (enc_type == WIFI_NO_WEP)
		return -EOPNOTSUPP;


	switch (key->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		if (key->keylen != 5)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		if (key->keylen != 13)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		if (key->keylen != 16 && key->keylen != 32)
			return -EINVAL;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		if (key->keylen != 16)
			return -EINVAL;
		break;
	default:
		return -EOPNOTSUPP;
	}

	/* WEP keys live in the W1 multicast key table indexed by key ID, even
	 * when they protect unicast traffic.
	 */
	if (key->cipher == WLAN_CIPHER_SUITE_WEP40 ||
	    key->cipher == WLAN_CIPHER_SUITE_WEP104)
		pairwise = false;
	else
		pairwise = !!(key->flags & IEEE80211_KEY_FLAG_PAIRWISE);

	if (pairwise) {
		sta_id = w1_key_sta_id(w1, sta);
		if (!sta_id)
			return -ENOENT;
	}

	if (key->flags & IEEE80211_KEY_FLAG_RX_MGMT)
		w1_disable_mgmt_decrypt(w1);

	w1_prepare_cam_key(key32, key->key, key->keylen, key->cipher);
	if (pairwise) {
		ret = w1_set_unicast_key(w1, 0, sta_id, enc_type,
					 key->keyidx, key32);
	} else {
		key_len = (enc_type == WIFI_WEP64 ||
			   enc_type == WIFI_WEP128) ? key->keylen : 32;
		ret = w1_set_multicast_key(w1, 0, enc_type, key->keyidx,
					   key32, key_len);
	}
	if (ret)
		return ret;

	entry = w1_key_alloc(w1, &hw_idx);
	if (!entry) {
		if (pairwise)
			w1_clear_sta_key(w1, 0, sta_id);
		else
			w1_reset_mcast_key(w1, 0);
		return -ENOSPC;
	}

	entry->pairwise = pairwise;
	entry->sta_id = sta_id;
	entry->keyidx = key->keyidx;
	entry->enc_type = enc_type;
	if (sta)
		ether_addr_copy(entry->mac, sta->addr);

	key->hw_key_idx = hw_idx;
	/* mac80211 encrypts the protected management frames itself */
	if (pairwise && key->cipher == WLAN_CIPHER_SUITE_CCMP)
		key->flags |= IEEE80211_KEY_FLAG_SW_MGMT_TX;

	if (w1_debug)
		pr_info("aml_w1: key set slot=%u cipher=0x%x enc=%u keyidx=%u pairwise=%u sta=%u keylen=%u\n",
			hw_idx, key->cipher, enc_type, key->keyidx, pairwise,
			sta_id, key->keylen);
	return 0;
}

static bool w1_has_group_key(struct w1_dev *w1)
{
	unsigned long flags;
	bool found = false;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_KEYS; i++) {
		if (w1->key_table[i].used && !w1->key_table[i].pairwise) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return found;
}

void w1_remove_key(struct w1_dev *w1, struct ieee80211_key_conf *key)
{
	struct w1_key_entry *entry;

	entry = w1_key_find_by_hw_idx(w1, key->hw_key_idx);
	if (!entry)
		return;

	if (w1_debug)
		pr_info("aml_w1: key remove slot=%u cipher=0x%x keyidx=%u pairwise=%u sta=%u\n",
			key->hw_key_idx, key->cipher, entry->keyidx,
			entry->pairwise, entry->sta_id);

	if (entry->pairwise) {
		u16 sta_id = entry->sta_id;

		w1_key_free(w1, entry);
		w1_clear_sta_key(w1, 0, sta_id);
	} else {
		w1_key_free(w1, entry);
		/* The firmware command clears every group key, not just this
		 * one: skip it while another group key is still in use.
		 */
		if (!w1_has_group_key(w1))
			w1_reset_mcast_key(w1, 0);
	}
}

void w1_remove_sta_keys(struct w1_dev *w1, const u8 *mac, u16 sta_id)
{
	unsigned long flags;
	u16 clear_id = 0;
	bool found = false;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_KEYS; i++) {
		struct w1_key_entry *entry = &w1->key_table[i];

		if (!entry->used || !entry->pairwise)
			continue;
		if (ether_addr_equal(entry->mac, mac)) {
			if (entry->sta_id)
				clear_id = entry->sta_id;
			memset(entry, 0, sizeof(*entry));
			found = true;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);

	if (!found)
		return;
	if (!clear_id)
		clear_id = sta_id;
	if (clear_id)
		w1_clear_sta_key(w1, 0, clear_id);
}

void w1_remove_all_keys(struct w1_dev *w1)
{
	unsigned long flags;

	spin_lock_irqsave(&w1->sta_lock, flags);
	memset(w1->key_table, 0, sizeof(w1->key_table));
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	w1_reset_all_keys(w1, 0);
}
