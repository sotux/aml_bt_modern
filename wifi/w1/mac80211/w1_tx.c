// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - TX path
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/ieee80211.h>
#include <asm/unaligned.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_hif.h"
#include "wifi_hal.h"
#include "wifi_hal_txdesc.h"
#include "patch_fi_cmd.h"

static const u8 w1_tid_to_ac[8] = {
	0, 1, 1, 0, 2, 2, 3, 3,
};

struct w1_tx_frame_info {
	u8 sta_id;
	u8 tid;
	u8 qid;
	u8 hw_rate;
	u8 bw;
	u8 tid_ac;
	u8 rate_count;
	u8 band;
	u16 fc;
	u16 seq;
	u32 rate_flags;
	u16 crypto_len;
	u8 encrypt_type;
	u8 key_id;
	u16 flags;
	u16 flags2;
	bool group;
	bool ampdu;
	bool ack_expected;
	bool assign_seq;
	bool use_rts;
	bool use_cts;
	int frame_len;
	int page_num;
};

static bool w1_tx_meta_get(struct w1_dev *w1, struct sk_buff *skb,
			   struct w1_tx_meta *out)
{
	int i;

	spin_lock_bh(&w1->tx_meta_lock);
	for (i = 0; i < W1_TX_META_SLOTS; i++) {
		if (w1->tx_meta[i].used && w1->tx_meta[i].skb == skb) {
			*out = w1->tx_meta[i];
			spin_unlock_bh(&w1->tx_meta_lock);
			return true;
		}
	}
	spin_unlock_bh(&w1->tx_meta_lock);
	return false;
}

static bool w1_tx_meta_add(struct w1_dev *w1, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_key_conf *hw_key = info->control.hw_key;
	int i;

	spin_lock_bh(&w1->tx_meta_lock);
	for (i = 0; i < W1_TX_META_SLOTS; i++) {
		struct w1_tx_meta *meta = &w1->tx_meta[i];

		if (meta->used)
			continue;
		meta->used = true;
		meta->skb = skb;
		meta->hw_key = !!hw_key;
		meta->encrypt_type = WIFI_NO_WEP;
		meta->key_id = 0;
		meta->crypto_len = 0;
		if (hw_key) {
			meta->encrypt_type =
				w1_cipher_to_encrypt_type(hw_key->cipher);
			meta->key_id = hw_key->keyidx >= 0 ?
				(u8)hw_key->keyidx : 0;
			meta->crypto_len =
				w1_cipher_crypto_ext_len(hw_key->cipher);
		}
		spin_unlock_bh(&w1->tx_meta_lock);
		return true;
	}
	spin_unlock_bh(&w1->tx_meta_lock);
	return false;
}

static void w1_tx_meta_remove(struct w1_dev *w1, struct sk_buff *skb)
{
	int i;

	spin_lock_bh(&w1->tx_meta_lock);
	for (i = 0; i < W1_TX_META_SLOTS; i++) {
		if (w1->tx_meta[i].used && w1->tx_meta[i].skb == skb) {
			w1->tx_meta[i].used = false;
			w1->tx_meta[i].skb = NULL;
			break;
		}
	}
	spin_unlock_bh(&w1->tx_meta_lock);
}

static void w1_tx_meta_clear(struct w1_dev *w1)
{
	spin_lock_bh(&w1->tx_meta_lock);
	memset(w1->tx_meta, 0, sizeof(w1->tx_meta));
	spin_unlock_bh(&w1->tx_meta_lock);
}

static u8 w1_aggr_ndelim(int packetlen)
{
	if (packetlen + W1_AGGR_DELIM_SZ < W1_AMPDU_MINPLEN)
		return (W1_AMPDU_MINPLEN - packetlen - W1_AGGR_DELIM_SZ) /
		       W1_AGGR_DELIM_SZ;
	return 0;
}

static u8 w1_tx_rate_to_hw(struct w1_dev *w1, struct ieee80211_tx_info *info,
			   struct ieee80211_tx_rate *rate, u8 *bw)
{
	*bw = w1->channel_bw;

	if (rate->idx >= 0 && (rate->flags & IEEE80211_TX_RC_MCS)) {
		*bw = (rate->flags & IEEE80211_TX_RC_40_MHZ_WIDTH) ?
			CHAN_BW_40M : CHAN_BW_20M;
		return WIFI_11N_MCS0 | (rate->idx & 0x7);
	}

	if (rate->idx >= 0 && (rate->flags & IEEE80211_TX_RC_VHT_MCS)) {
		u8 mcs = ieee80211_rate_get_vht_mcs(rate);

		if (rate->flags & IEEE80211_TX_RC_80_MHZ_WIDTH)
			*bw = CHAN_BW_80M;
		else if (rate->flags & IEEE80211_TX_RC_40_MHZ_WIDTH)
			*bw = CHAN_BW_40M;
		else
			*bw = CHAN_BW_20M;
		return WIFI_11AC_MCS0 | (mcs & 0xf);
	}

	if (rate->idx < 0) {
		if (info->band == NL80211_BAND_5GHZ)
			return WIFI_11G_6M;
		return WIFI_11B_1M;
	}

	if (info->band == NL80211_BAND_5GHZ)
		return WIFI_11G_6M + min_t(int, rate->idx, 7);

	return min_t(int, rate->idx, 11);
}

/* MCS of a rate, -1 for a legacy one, which is slower than any of them */
static int w1_tx_rate_mcs(const struct ieee80211_tx_rate *rate)
{
	if (rate->flags & IEEE80211_TX_RC_VHT_MCS)
		return ieee80211_rate_get_vht_mcs(rate);
	if (rate->flags & IEEE80211_TX_RC_MCS)
		return rate->idx & 0x7;
	return -1;
}

/* Make sure that one of the rates the chip really gets to, within its
 * attempts, is two MCS below the first one: otherwise a first rate that does
 * not get through loses the frame, one MCS below being hardly safer.  The vendor
 * rate control also forces a slower last rate.
 */
static void w1_tx_slower_fallback(struct ieee80211_tx_rate *rates, int attempts)
{
	int first = w1_tx_rate_mcs(&rates[0]);
	int safe = max(first - 2, 0);
	int before = 0, used = 0, last = 0;
	int i, slower;

	if (rates[0].idx < 0 || first <= 0 || attempts < 2)
		return;

	for (i = 0; i < 4; i++) {
		if (i && (rates[i].idx < 0 || !rates[i].count))
			break;
		if (used >= attempts)
			break;
		if (w1_tx_rate_mcs(&rates[i]) <= safe)
			return;
		last = i;
		before = used;
		used += max_t(int, rates[i].count, 1);
	}

	/* a slower rate that the chip would never reach */
	for (slower = last + 1; slower < 4; slower++) {
		if (rates[slower].idx < 0 || !rates[slower].count) {
			slower = 4;
			break;
		}
		if (w1_tx_rate_mcs(&rates[slower]) <= safe)
			break;
	}

	if (!last) {
		before = min_t(int, max_t(int, rates[0].count, 1),
			       attempts - 1);
		rates[0].count = before;
		last = 1;
	}
	if (slower < 4) {
		rates[last] = rates[slower];
	} else {
		rates[last] = rates[0];
		rates[last].idx -= first - safe;
	}
	rates[last].count = attempts - before;
	if (last < 3)
		rates[last + 1].idx = -1;
}

/* A single A-MSDU cannot be split: when it would last more than the 4095 us
 * TX time of the chip, use the next faster MCS that fits.  The descriptor holds
 * one bandwidth, the one of the first rate, for the whole chain.
 */
static void w1_tx_raise_rates(struct w1_dev *w1, struct ieee80211_tx_info *info,
			      int len)
{
	struct ieee80211_tx_rate *rates = info->control.rates;
	u8 agg_bw, bw, hw_rate;
	int i;

	w1_tx_rate_to_hw(w1, info, &rates[0], &agg_bw);
	for (i = 0; i < 4; i++) {
		if (rates[i].idx < 0 || (i && !rates[i].count))
			break;
		while (w1_tx_rate_mcs(&rates[i]) >= 0 &&
		       w1_tx_rate_mcs(&rates[i]) < 7) {
			hw_rate = w1_tx_rate_to_hw(w1, info, &rates[i], &bw);
			if (max_send_packet_len(hw_rate, agg_bw, 0, 1) >= len)
				break;
			rates[i].idx++;
		}
	}
}

static void w1_tx_fill_rates(struct w1_dev *w1, struct ieee80211_tx_info *info,
			     struct hi_agg_tx_desc *agg, u8 hw_rate)
{
	u8 rates[4] = { hw_rate, hw_rate, hw_rate, hw_rate };
	u8 tries[4] = { max_t(u8, info->control.rates[0].count, 1) };
	int i;

	for (i = 1; i < 4; i++) {
		struct ieee80211_tx_rate *r = &info->control.rates[i];
		u8 bw;

		if (r->idx < 0 || !r->count)
			break;
		rates[i] = w1_tx_rate_to_hw(w1, info, r, &bw);
		tries[i] = r->count;
	}

	agg->CurrentRate = rates[0];
	agg->TxTryRate1 = rates[1];
	agg->TxTryRate2 = rates[2];
	agg->TxTryRate3 = rates[3];
	agg->TxTryNum0 = tries[0];
	agg->TxTryNum1 = tries[1];
	agg->TxTryNum2 = tries[2];
	agg->TxTryNum3 = tries[3];
}

static int w1_tx_parse_frame(struct w1_dev *w1, struct sk_buff *skb,
			     struct w1_tx_frame_info *fi)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_tx_rate *rate = &info->control.rates[0];
	struct ieee80211_key_conf *hw_key = info->control.hw_key;
	struct w1_tx_meta meta = { 0 };
	bool have_meta = w1_tx_meta_get(w1, skb, &meta);
	bool has_hw_key = have_meta ? meta.hw_key : !!hw_key;
	int frame_len = skb->len;
	u16 fc;
	bool is_mgmt, is_data, is_qos;

	if (frame_len < 10 || frame_len > W1_MAX_TX_FRAME_LEN)
		return -EINVAL;

	fc = get_unaligned_le16(skb->data);
	is_mgmt = ieee80211_is_mgmt(fc);
	is_data = ieee80211_is_data(fc);
	is_qos = is_data && ieee80211_is_data_qos(fc);

	if (is_data)
		w1_tx_slower_fallback(info->control.rates,
				      w1->hw->conf.long_frame_max_tx_count + 1);

	memset(fi, 0, sizeof(*fi));
	fi->frame_len = frame_len;
	fi->page_num = hal_calc_mpdu_page(frame_len);
	fi->fc = fc;
	fi->group = is_multicast_ether_addr(skb->data + 4);
	fi->use_rts = info->control.use_rts;
	fi->use_cts = info->control.use_cts_prot;
	fi->band = info->band;
	fi->rate_count = max_t(u8, rate->count, 1);
	fi->encrypt_type = WIFI_NO_WEP;
	fi->key_id = 0;
	fi->crypto_len = 0;
	if (have_meta) {
		if (meta.hw_key) {
			fi->encrypt_type = meta.encrypt_type;
			if (fi->encrypt_type == WIFI_NO_WEP)
				return -EOPNOTSUPP;
			fi->key_id = meta.key_id;
			fi->crypto_len = meta.crypto_len;
		}
	} else if (hw_key) {
		fi->encrypt_type = w1_cipher_to_encrypt_type(hw_key->cipher);
		if (fi->encrypt_type == WIFI_NO_WEP)
			return -EOPNOTSUPP;
		fi->key_id = hw_key->keyidx >= 0 ? (u8)hw_key->keyidx : 0;
		fi->crypto_len = w1_cipher_crypto_ext_len(hw_key->cipher);
	}

	if (is_data)
		w1_tx_raise_rates(w1, info, W1_AGGR_DELIM_SZ + frame_len +
				  fi->crypto_len + FCS_LEN);

	if (!w1->ap_mode)
		fi->sta_id = 1;
	else if (fi->group)
		fi->sta_id = 0;
	else
		fi->sta_id = w1_lookup_sta_id(w1, skb->data + 4);

	if (is_mgmt || !is_data) {
		fi->tid = QUEUE_MANAGE;
		fi->qid = HAL_WME_MGT;
	} else if (is_qos && (skb->priority < 8)) {
		fi->tid = skb->priority & 0x7;
		fi->qid = w1_tid_to_ac[fi->tid];
	} else {
		fi->tid = QUEUE_NO_QOS;
		fi->qid = HAL_WME_NOQOS;
	}
	fi->tid_ac = is_qos && (fi->tid < 8) ? w1_tid_to_ac[fi->tid] : 0;

	fi->hw_rate = w1_tx_rate_to_hw(w1, info, rate, &fi->bw);
	fi->rate_flags = rate->flags;

	fi->flags |= (fi->bw & 0x3) << WIFI_CHANNEL_BW_OFFSET;
	if (rate->flags & IEEE80211_TX_RC_SHORT_GI)
		fi->flags |= WIFI_IS_SHORTGI;
	if (info->flags & IEEE80211_TX_CTL_NO_ACK)
		fi->flags |= WIFI_IS_NOACK;
	if (fi->group)
		fi->flags |= WIFI_IS_Group;
	if (info->control.use_rts)
		fi->flags |= WIFI_IS_RTSEN;
	if (info->control.use_cts_prot)
		fi->flags |= WIFI_IS_CTSEN;
	if (info->flags & IEEE80211_TX_CTL_LDPC)
		fi->flags2 |= TX_DESCRIPTER_ENABLE_TX_LDPC;
	if (ieee80211_has_protected(fc) && !has_hw_key)
		fi->flags |= WIFI_IS_PMF;

	fi->seq = frame_len >= 24 ? get_unaligned_le16(skb->data + 22) : 0;
	fi->assign_seq = !!(info->flags & IEEE80211_TX_CTL_ASSIGN_SEQ);
	fi->ack_expected = !(info->flags & IEEE80211_TX_CTL_NO_ACK) &&
		!fi->group;

	fi->ampdu = !!(info->flags & IEEE80211_TX_CTL_AMPDU) &&
		is_qos && !fi->group &&
		!(fi->flags & WIFI_IS_NOACK) &&
		w1_ba_is_tx_active(w1, skb->data + 4, fi->tid);

	return 0;
}

static bool w1_tx_ampdu_compatible(const struct w1_tx_frame_info *a,
				   const struct w1_tx_frame_info *b)
{
	return a->sta_id == b->sta_id &&
	       a->tid == b->tid &&
	       a->qid == b->qid &&
	       a->hw_rate == b->hw_rate &&
	       a->bw == b->bw &&
	       a->flags == b->flags &&
	       a->flags2 == b->flags2 &&
	       a->rate_flags == b->rate_flags &&
	       a->rate_count == b->rate_count &&
	       a->band == b->band &&
	       a->use_rts == b->use_rts &&
	       a->use_cts == b->use_cts &&
	       a->encrypt_type == b->encrypt_type &&
	       a->key_id == b->key_id &&
	       a->crypto_len == b->crypto_len;
}

static void w1_tx_assign_seq(struct w1_dev *w1, struct sk_buff *skb,
			     struct w1_tx_frame_info *fi)
{
	u16 sn;

	if (!fi->assign_seq || fi->frame_len < 24)
		return;

	sn = w1->tx_seq[fi->tid & 0x7]++;
	fi->seq = (sn & 0xfff) << 4;
	put_unaligned_le16(fi->seq, skb->data + 22);
}

static void w1_tx_free_slot(struct w1_dev *w1, int slot)
{
	struct w1_tx_slot *s = &w1->tx_slots[slot];

	s->skb = NULL;
	s->cookie = 0;
	s->agg_id = W1_NO_TX_AGG;
	s->retry = 0;
	s->ack_rssi = 0;
	s->used = false;
	s->completed = false;
	s->success = false;
	s->acked = false;
}

static int w1_tx_alloc_slot(struct w1_dev *w1, struct sk_buff *skb,
			    bool ack_expected)
{
	int i;

	for (i = 0; i < W1_TX_SLOTS; i++) {
		if (!w1->tx_slots[i].used) {
			struct w1_tx_slot *s = &w1->tx_slots[i];

			s->used = true;
			s->skb = skb;
			s->cookie = ack_expected;
			s->agg_id = W1_NO_TX_AGG;
			s->completed = false;
			return i;
		}
	}
	return -ENOSPC;
}

static void w1_tx_alloc_agg(struct w1_dev *w1, int *slots, int n)
{
	struct w1_tx_agg *agg;
	int gid, i;

	if (n < 2)
		return;

	for (gid = 0; gid < W1_MAX_TX_AGGS; gid++) {
		if (!w1->tx_aggs[gid].used)
			break;
	}
	if (gid == W1_MAX_TX_AGGS)
		return;

	agg = &w1->tx_aggs[gid];
	agg->used = true;
	agg->total = n;
	agg->done = 0;
	agg->acked = 0;
	agg->total_retry = 0;
	for (i = 0; i < n; i++) {
		agg->slots[i] = slots[i];
		w1->tx_slots[slots[i]].agg_id = gid;
	}
}

static void w1_tx_abort_slots(struct w1_dev *w1, int *slots, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		u8 gid = w1->tx_slots[slots[i]].agg_id;

		if (gid < W1_MAX_TX_AGGS)
			w1->tx_aggs[gid].used = false;
	}
	for (i = 0; i < n; i++)
		w1_tx_free_slot(w1, slots[i]);
}

static void w1_tx_failed(struct w1_dev *w1, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	w1_tx_meta_remove(w1, skb);
	ieee80211_tx_info_clear_status(info);
	info->status.rates[0].count = 1;
	info->status.rates[1].idx = -1;
	info->flags &= ~IEEE80211_TX_STAT_ACK;
	ieee80211_tx_status_irqsafe(w1->hw, skb);
}

static int w1_tx_calc_aggr_len(struct w1_tx_frame_info *infos, int n)
{
	int al = 0;
	int bpad = 0;
	int i;

	for (i = 0; i < n; i++) {
		int packetlen = infos[i].frame_len + infos[i].crypto_len +
				FCS_LEN;
		int al_delta = W1_AGGR_DELIM_SZ + packetlen;
		int ndelim = w1_aggr_ndelim(packetlen);

		al += bpad + al_delta;
		bpad = ((4 - (al_delta % 4)) % 4) + ndelim * W1_AGGR_DELIM_SZ;
	}
	return al;
}

/* Longest aggregate, in bytes, that stays within the 4095 us TX time of the
 * chip at the slowest rate of the retry chain, as the vendor driver does.
 * The descriptor holds one bandwidth, used for the whole chain.
 */
static int w1_tx_max_aggr_len(struct w1_dev *w1, struct sk_buff *skb,
			      u8 agg_bw)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	int limit = U16_MAX;
	int i;

	for (i = 0; i < 4; i++) {
		struct ieee80211_tx_rate *rate = &info->control.rates[i];
		u8 hw_rate, bw;

		if (rate->idx < 0 || (i && !rate->count))
			break;
		if (!(rate->flags & (IEEE80211_TX_RC_MCS |
				     IEEE80211_TX_RC_VHT_MCS)))
			continue;
		hw_rate = w1_tx_rate_to_hw(w1, info, rate, &bw);
		limit = min_t(int, limit,
			      max_send_packet_len(hw_rate, agg_bw, 0, 1));
	}
	return limit;
}

static u8 *w1_tx_get_buf(struct w1_dev *w1, size_t size)
{
	u8 *buf;

	if (w1->tx_buf_size < size) {
		buf = kzalloc(size, GFP_KERNEL);
		if (!buf)
			return NULL;
		kfree(w1->tx_buf);
		w1->tx_buf = buf;
		w1->tx_buf_size = size;
	}

	memset(w1->tx_buf, 0, size);
	return w1->tx_buf;
}

static int w1_tx_send_frames(struct w1_dev *w1, struct sk_buff **frames,
			     struct w1_tx_frame_info *infos, int *slots,
			     int n, bool ampdu)
{
	struct hw_interface *hif = w1->hif;
	int total_pages = 0;
	int total_aggr_len = 0;
	int total_bytes = 0;
	int offset = 0;
	u8 *buf;
	struct hi_tx_desc *first_desc = NULL;
	int i;
	int ret;

	/* Match legacy hi_sdio_setup_scat_data(): each MPDU occupies
	 * ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN) bytes in the
	 * SDIO FUNC4 stream.  page_num accounts for W1 per-page headers and
	 * can be one page larger for some lengths (e.g. 401-408 bytes), so
	 * using page_num * PAGE_LEN as the sub-descriptor stride corrupts
	 * following A-MPDU descriptors and wedges the firmware TX path.
	 */
	for (i = 0; i < n; i++) {
		total_pages += infos[i].page_num;
		total_bytes += ALIGN(infos[i].frame_len + HI_TXDESC_DATAOFFSET,
				     PAGE_LEN);
	}
	if (total_pages > U8_MAX) {
		pr_warn_ratelimited("aml_w1: aggregate uses %d TX pages\n",
				    total_pages);
		return -EINVAL;
	}
	if (ampdu)
		total_aggr_len = w1_tx_calc_aggr_len(infos, n);
	else
		total_aggr_len = infos[0].frame_len + infos[0].crypto_len +
				FCS_LEN;
	if (total_aggr_len > U16_MAX) {
		pr_warn_ratelimited("aml_w1: aggregate length %d overflows u16\n",
				    total_aggr_len);
		return -EINVAL;
	}

	buf = w1_tx_get_buf(w1, total_bytes);
	if (!buf)
		return -ENOMEM;

	for (i = 0; i < n; i++) {
		struct sk_buff *skb = frames[i];
		struct w1_tx_frame_info *fi = &infos[i];
		struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
		struct hi_agg_tx_desc agg = { 0 };
		struct hi_tx_priv_hdr priv = { 0 };
		struct hi_tx_desc *desc = (struct hi_tx_desc *)(buf + offset);
		u8 ndelim = ampdu ?
			w1_aggr_ndelim(fi->frame_len + fi->crypto_len +
				       FCS_LEN) : 0;

		w1_tx_assign_seq(w1, skb, fi);

		agg.StaId = fi->sta_id;
		w1_tx_fill_rates(w1, info, &agg, fi->hw_rate);
		agg.EncryptType = fi->encrypt_type;
		agg.KeyId = fi->key_id;
		agg.TID = fi->tid;
		agg.queue_id = fi->qid;
		agg.vid = 0;
		agg.MpduNum = ampdu ? n : 1;
		agg.AGGR_len = ampdu ? total_aggr_len :
			fi->frame_len + fi->crypto_len + FCS_LEN;
		agg.aggr_page_num = ampdu ? total_pages : fi->page_num;
		agg.FLAG = fi->flags;
		if (ampdu)
			agg.FLAG |= WIFI_IS_BLOCKACK | WIFI_IS_AGGR |
				WIFI_IS_BURST;
		agg.FLAG2 = fi->flags2;

		priv.TX_STATUS = TX_DESCRIPTOR_STATUS_NEW;
		priv.MPDULEN = fi->frame_len;
		priv.Delimiter = ndelim;
		priv.Flag = WIFI_FIRST_BUFFER;
		if (ampdu && i < n - 1)
			priv.Flag |= WIFI_MORE_AGG;
		priv.Seqnum = (fi->seq >> 4) & 0xfff;
		priv.FrameControl = fi->fc;
		priv.EncryptType = fi->encrypt_type;

		memcpy(desc->txdata, skb->data, fi->frame_len);
		desc->TxPriv.PageNum = fi->page_num;
		desc->MPDUBufFlag = HW_FIRST_MPDUBUF_FLAG |
			HW_LAST_MPDUBUF_FLAG |
			HW_MPDU_LEN_SET(fi->frame_len) |
			HW_BUFFER_LEN_SET(ndelim);
		if (ampdu && i == 0) {
			desc->MPDUBufFlag |= HW_FIRST_AGG_FLAG;
			if (i == n - 1)
				desc->MPDUBufFlag |= HW_LAST_AGG_FLAG;
		} else if (ampdu) {
			if (i == n - 1)
				desc->MPDUBufFlag |= HW_LAST_AGG_FLAG;
		} else {
			desc->MPDUBufFlag |= HW_FIRST_AGG_FLAG |
				HW_LAST_AGG_FLAG;
		}

		if (ampdu && i > 0) {
			hal_tx_desc_build_sub(&priv, desc, first_desc);
			desc->MPDUBufFlag = HW_FIRST_MPDUBUF_FLAG |
				HW_LAST_MPDUBUF_FLAG |
				HW_MPDU_LEN_SET(fi->frame_len) |
				HW_BUFFER_LEN_SET(ndelim);
			if (i == n - 1)
				desc->MPDUBufFlag |= HW_LAST_AGG_FLAG;
			desc->TxPriv.SN = priv.Seqnum;
		} else {
			hal_tx_desc_build(&agg, &priv, desc);
			if (i == 0)
				first_desc = desc;
		}
		if (fi->encrypt_type != WIFI_NO_WEP) {
			u8 pn_sta = desc->TxPriv.StaId;

			if (!desc->TxOption.is_bc && pn_sta >= WIFI_MAX_STA)
				pn_sta %= WIFI_MAX_STA;
			ret = assign_tx_desc_pn(desc->TxOption.is_bc,
						desc->TxPriv.vid, pn_sta, desc,
						desc->TxOption.key_type);
			if (ret) {
				pr_warn_ratelimited("aml_w1: CAM TX PN exhausted, rekey required\n");
				return ret;
			}
		}
		desc->TxOption.pkt_position = AML_PKT_IN_HAL;
		desc->TxPriv.hostcallbackid = slots[i];

		if (w1_debug)
			pr_info("w1_tx: %s n=%d idx=%d len=%d seq=%u fc=0x%04x a1=%pM sta=%u tid=%u qid=%u rate=0x%02x bw=%u enc=%u kid=%u pages=%d total_pages=%d\n",
				ampdu ? "ampdu" : "single", n, i,
				fi->frame_len, (fi->seq >> 4) & 0xfff, fi->fc,
				skb->data + 4, fi->sta_id, fi->tid, fi->qid,
				fi->hw_rate, fi->bw, fi->encrypt_type, fi->key_id,
				fi->page_num, total_pages);

		offset += ALIGN(fi->frame_len + HI_TXDESC_DATAOFFSET,
				PAGE_LEN);
	}

	mutex_lock(&w1->io_lock);
	ret = hif->hif_ops.hi_bottom_write(SDIO_FUNC4, 0, buf, total_bytes,
					   SDIO_OPMODE_FIXED);
	if (!ret) {
		w1->tx_page_offset = CIRCLE_Addition2(total_pages,
						      w1->tx_page_offset,
						      TX_ADDRESSTABLE_NUM);
		hif->hif_ops.hi_write_word(RG_WIFI_IF_MAC_TXTABLE_RD_ID,
					   w1->tx_page_offset);
	}
	mutex_unlock(&w1->io_lock);

	if (ret)
		pr_err_ratelimited("aml_w1: SDIO tx failed: %d\n", ret);
	return ret;
}

/* Share the attempts between the rates of the retry chain, in the order the
 * chip used them, so that rate control credits the rate that got through.
 */
static void w1_tx_report_rates(struct ieee80211_tx_info *info,
			       const u8 *tries, int attempts)
{
	struct ieee80211_tx_rate *rates = info->status.rates;
	int i;

	for (i = 0; i < 4; i++) {
		bool last = i == 3 || rates[i + 1].idx < 0 || !tries[i + 1];
		int n = last ? attempts : min_t(int, attempts, tries[i]);

		rates[i].count = n;
		attempts -= n;
		if (!attempts) {
			if (i < 3)
				rates[i + 1].idx = -1;
			break;
		}
	}
}

static void w1_tx_report_skb(struct w1_dev *w1, struct sk_buff *skb,
			     bool success, bool acked, u8 retry, s8 ack_rssi,
			     bool set_ampdu_status, u8 ampdu_len,
			     u8 ampdu_ack_len)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	u8 tries[4];
	int i;

	for (i = 0; i < 4; i++)
		tries[i] = info->control.rates[i].count;
	tries[0] = max_t(u8, tries[0], 1);
	ieee80211_tx_info_clear_status(info);
	w1_tx_report_rates(info, tries, max_t(u8, retry, 1));
	info->flags &= ~(IEEE80211_TX_STAT_ACK |
			 IEEE80211_TX_STAT_AMPDU |
			 IEEE80211_TX_STAT_NOACK_TRANSMITTED);
	if (success) {
		if (acked) {
			info->flags |= IEEE80211_TX_STAT_ACK;
			if (ack_rssi) {
				info->status.ack_signal = ack_rssi;
				info->status.is_valid_ack_signal = true;
			}
		} else if (info->flags & IEEE80211_TX_CTL_NO_ACK) {
			info->flags |= IEEE80211_TX_STAT_NOACK_TRANSMITTED;
		}
	}
	if (set_ampdu_status) {
		info->flags |= IEEE80211_TX_STAT_AMPDU;
		info->status.ampdu_len = ampdu_len;
		info->status.ampdu_ack_len = ampdu_ack_len;
	}
	ieee80211_tx_status_irqsafe(w1->hw, skb);
}

static void w1_tx_report_agg(struct w1_dev *w1, int gid)
{
	struct sk_buff *skbs[W1_MAX_AMPDU_FRAMES] = { NULL };
	u8 retry[W1_MAX_AMPDU_FRAMES] = { 0 };
	u8 ack_rssi[W1_MAX_AMPDU_FRAMES] = { 0 };
	bool success[W1_MAX_AMPDU_FRAMES] = { false };
	bool acked[W1_MAX_AMPDU_FRAMES] = { false };
	struct w1_tx_agg *agg;
	u16 total_retry;
	u8 total, acked_count, avg_retry;
	int i;

	spin_lock_bh(&w1->tx_slot_lock);
	agg = &w1->tx_aggs[gid];
	if (!agg->used) {
		spin_unlock_bh(&w1->tx_slot_lock);
		return;
	}
	total = agg->total;
	acked_count = agg->acked;
	total_retry = agg->total_retry;
	for (i = 0; i < total; i++) {
		int sid = agg->slots[i];

		if (sid >= W1_TX_SLOTS || !w1->tx_slots[sid].used ||
		    !w1->tx_slots[sid].completed)
			continue;
		skbs[i] = w1->tx_slots[sid].skb;
		success[i] = w1->tx_slots[sid].success;
		acked[i] = w1->tx_slots[sid].acked;
		retry[i] = w1->tx_slots[sid].retry;
		ack_rssi[i] = w1->tx_slots[sid].ack_rssi;
		w1_tx_free_slot(w1, sid);
	}
	agg->used = false;
	spin_unlock_bh(&w1->tx_slot_lock);

	/* mac80211/minstrel multiplies rates[0].count by ampdu_len for the
	 * rate-control attempt count.  W1 reports the retry count per MPDU,
	 * so report the mean per-MPDU attempts on the leader rather than the
	 * single worst MPDU, which would overstate attempts for the whole
	 * aggregate and skew minstrel's rate statistics.
	 */
	avg_retry = DIV_ROUND_UP(total_retry, total);
	if (!avg_retry)
		avg_retry = 1;

	for (i = 0; i < total; i++) {
		struct sk_buff *skb = skbs[i];
		bool leader = i == 0;

		if (!skb) {
			pr_warn_ratelimited("aml_w1: incomplete TX aggregate %d/%d\n",
					    i, total);
			continue;
		}
		w1_tx_report_skb(w1, skb, success[i],
				 leader ? acked_count == total : acked[i],
				 leader ? avg_retry : retry[i],
				 leader || !acked[i] ? ack_rssi[i] : 0,
				 leader, total, acked_count);
	}
}

#define W1_TXQ_QUEUE_LIMIT	192

static void w1_txq_fill(struct w1_dev *w1)
{
	struct ieee80211_hw *hw = w1->hw;
	int ac;

	if (!hw)
		return;

	local_bh_disable();
	rcu_read_lock();
	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		struct ieee80211_txq *txq;

		if (skb_queue_len(&w1->tx_queue) >= W1_TXQ_QUEUE_LIMIT)
			break;

		ieee80211_txq_schedule_start(hw, ac);
		while ((txq = ieee80211_next_txq(hw, ac))) {
			int burst = 0;

			while (burst < 16 &&
			       skb_queue_len(&w1->tx_queue) < W1_TXQ_QUEUE_LIMIT) {
				struct sk_buff *skb;

				skb = ieee80211_tx_dequeue(hw, txq);
				if (!skb)
					break;
				if (!w1_tx_meta_add(w1, skb)) {
					w1_tx_failed(w1, skb);
					break;
				}
				skb_queue_tail(&w1->tx_queue, skb);
				burst++;
			}
			ieee80211_return_txq(hw, txq, false);
			if (!burst)
				break;
		}
		ieee80211_txq_schedule_end(hw, ac);
	}
	rcu_read_unlock();
	local_bh_enable();
}

void w1_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq)
{
	struct w1_dev *w1 = hw->priv;

	if (!READ_ONCE(w1->device_started))
		return;
	ieee80211_queue_delayed_work(hw, &w1->tx_work, 0);
}

static void w1_tx_send_queue(struct w1_dev *w1)
{
	if (!READ_ONCE(w1->device_started))
		return;

	for (;;) {
		struct sk_buff *frames[W1_MAX_AMPDU_FRAMES];
		struct w1_tx_frame_info infos[W1_MAX_AMPDU_FRAMES];
		int slots[W1_MAX_AMPDU_FRAMES];
		struct sk_buff *first;
		int n = 1, total_pages;
		int avail_pages, avail_inflight;
		bool ampdu;
		int i;
		int ret;

		w1_txq_fill(w1);
		first = skb_peek(&w1->tx_queue);
		if (!first)
			return;
		if (w1_tx_parse_frame(w1, first, &infos[0])) {
			skb_dequeue(&w1->tx_queue);
			w1_tx_failed(w1, first);
			continue;
		}

		frames[0] = first;
		ampdu = infos[0].ampdu;

		spin_lock_bh(&w1->tx_slot_lock);
		avail_pages = w1->tx_page_free;
		avail_inflight = W1_TX_MAX_INFLIGHT - w1->tx_inflight;
		spin_unlock_bh(&w1->tx_slot_lock);
		if (avail_inflight <= 0) {
			ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
						     msecs_to_jiffies(4));
			return;
		}
		total_pages = infos[0].page_num;

		if (ampdu) {
			struct sk_buff *it;
			int idx = 0;
			/* Keep two aggregates in flight within the 224-page TX
			 * pool.  A 7935-byte A-MSDU uses up to 17 pages, so an
			 * 8-MPDU aggregate would otherwise serialize TX.
			 */
			int agg_page_limit = max_t(int, 1,
				w1->hif->hw_config.txpagenum / 2);
			int aggr_len_limit = w1_tx_max_aggr_len(w1, first,
								infos[0].bw);

			skb_queue_walk(&w1->tx_queue, it) {
				struct w1_tx_frame_info tmp;

				if (idx++ == 0)
					continue;
				if (n >= W1_MAX_AMPDU_FRAMES ||
				    total_pages >= agg_page_limit)
					break;
				if (w1_tx_parse_frame(w1, it, &tmp))
					break;
				if (!tmp.ampdu ||
				    !w1_tx_ampdu_compatible(&infos[0], &tmp))
					break;
				if (total_pages + tmp.page_num > agg_page_limit)
					break;
				infos[n] = tmp;
				if (w1_tx_calc_aggr_len(infos, n + 1) >
				    aggr_len_limit)
					break;
				frames[n] = it;
				total_pages += tmp.page_num;
				n++;
			}
		}

		/* Keep aggregates full while the queue has backlog: wait for
		 * completions to free enough inflight slots instead of sending
		 * a partial aggregate and thinning the aggregation.  The timer
		 * is only a fallback for a stalled completion and is cancelled
		 * as soon as a TX completion IRQ wakes the work.
		 */
		if (n > avail_inflight || total_pages > avail_pages) {
			unsigned long wait = msecs_to_jiffies(4);

			if (!w1->tx_wait_since) {
				w1->tx_wait_since = jiffies;
				ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
							     wait);
				return;
			}
			if (time_before(jiffies, w1->tx_wait_since + wait)) {
				ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
							     wait);
				return;
			}
			w1->tx_wait_since = 0;
			if (n > avail_inflight)
				n = avail_inflight;
			total_pages = 0;
			for (i = 0; i < n; i++)
				total_pages += infos[i].page_num;
			if (total_pages > avail_pages) {
				ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
							     wait);
				return;
			}
		}

		spin_lock_bh(&w1->tx_slot_lock);
		if (w1->tx_page_free < total_pages || !w1->tx_page_free ||
		    w1->tx_inflight + n > W1_TX_MAX_INFLIGHT) {
			spin_unlock_bh(&w1->tx_slot_lock);
			ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
						     msecs_to_jiffies(4));
			return;
		}
		for (i = 0; i < n; i++) {
			int slot_id = w1_tx_alloc_slot(w1, frames[i],
						      infos[i].ack_expected);

			if (slot_id < 0) {
				w1_tx_abort_slots(w1, slots, i);
				spin_unlock_bh(&w1->tx_slot_lock);
				ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
							     msecs_to_jiffies(4));
				return;
			}
			slots[i] = slot_id;
		}
		if (ampdu)
			w1_tx_alloc_agg(w1, slots, n);
		w1->tx_page_free -= total_pages;
		w1->tx_inflight += n;
		if (!w1->tx_pending_since)
			w1->tx_pending_since = jiffies | 1;
		w1->tx_wait_since = 0;
		spin_unlock_bh(&w1->tx_slot_lock);

		for (i = 0; i < n; i++) {
			struct sk_buff *skb = skb_dequeue(&w1->tx_queue);

			if (skb != frames[i])
				pr_warn_ratelimited("aml_w1: tx queue order changed\n");
			w1_tx_meta_remove(w1, skb);
			frames[i] = skb;
		}

		ret = w1_tx_send_frames(w1, frames, infos, slots, n, ampdu);
		if (ret) {
			spin_lock_bh(&w1->tx_slot_lock);
			w1_tx_abort_slots(w1, slots, n);
			w1->tx_page_free += total_pages;
			w1->tx_inflight -= n;
			spin_unlock_bh(&w1->tx_slot_lock);
			for (i = 0; i < n; i++)
				w1_tx_failed(w1, frames[i]);
		}
	}
}

static void w1_tx_work(struct work_struct *work)
{
	struct w1_dev *w1 = container_of(to_delayed_work(work),
					 struct w1_dev, tx_work);

	mutex_lock(&w1->tx_lock);
	w1_tx_send_queue(w1);
	mutex_unlock(&w1->tx_lock);
}

/* Drop the frames not sent yet.  The chip still owns the others: their slots
 * stay in use until it reports them.
 */
void w1_tx_drop_queue(struct w1_dev *w1)
{
	struct sk_buff *skb;

	mutex_lock(&w1->tx_lock);
	while ((skb = skb_dequeue(&w1->tx_queue)) != NULL)
		ieee80211_free_txskb(w1->hw, skb);
	w1_tx_meta_clear(w1);
	mutex_unlock(&w1->tx_lock);
}

/* Give every pending frame back to mac80211 (IRQ and tx_work stopped) */
void w1_tx_return_all(struct w1_dev *w1)
{
	struct sk_buff_head frames;
	struct sk_buff *skb;
	int i;

	__skb_queue_head_init(&frames);
	while ((skb = skb_dequeue(&w1->tx_queue)) != NULL)
		__skb_queue_tail(&frames, skb);
	w1_tx_meta_clear(w1);

	spin_lock_bh(&w1->tx_slot_lock);
	memset(w1->tx_aggs, 0, sizeof(w1->tx_aggs));
	for (i = 0; i < W1_TX_SLOTS; i++) {
		if (!w1->tx_slots[i].used)
			continue;
		skb = w1->tx_slots[i].skb;
		w1_tx_free_slot(w1, i);
		if (skb)
			__skb_queue_tail(&frames, skb);
	}
	w1->tx_inflight = 0;
	w1->tx_wait_since = 0;
	w1->tx_pending_since = 0;
	spin_unlock_bh(&w1->tx_slot_lock);

	while ((skb = __skb_dequeue(&frames)) != NULL)
		ieee80211_free_txskb(w1->hw, skb);
}

/* Collect what the chip finished while its interrupt was off.  Call it with
 * the interrupt off: the handler uses the same buffer and counters.
 */
void w1_tx_resume_sync(struct w1_dev *w1)
{
	if (!w1->tx_status_buf || !w1->hif->hw_config.txcompleteaddress)
		return;
	w1_tx_complete_irq(w1);
	spin_lock_bh(&w1->tx_slot_lock);
	w1->tx_wait_since = 0;
	w1->tx_pending_since = w1->tx_inflight ? jiffies | 1 : 0;
	spin_unlock_bh(&w1->tx_slot_lock);
}

int w1_tx_init(struct w1_dev *w1)
{
	skb_queue_head_init(&w1->tx_queue);
	INIT_DELAYED_WORK(&w1->tx_work, w1_tx_work);
	mutex_init(&w1->tx_lock);
	spin_lock_init(&w1->tx_meta_lock);
	memset(w1->tx_slots, 0, sizeof(w1->tx_slots));
	memset(w1->tx_aggs, 0, sizeof(w1->tx_aggs));
	memset(w1->tx_meta, 0, sizeof(w1->tx_meta));
	w1->tx_cookie = 0;
	w1->tx_status_buf = kzalloc(1024, GFP_KERNEL);
	if (!w1->tx_status_buf)
		return -ENOMEM;
	return 0;
}

void w1_tx_deinit(struct w1_dev *w1)
{
	cancel_delayed_work_sync(&w1->tx_work);
	w1_tx_return_all(w1);
	kfree(w1->tx_status_buf);
	w1->tx_status_buf = NULL;
	kfree(w1->tx_buf);
	w1->tx_buf = NULL;
	w1->tx_buf_size = 0;
}

void w1_tx_complete_fetch(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct tx_complete_status *txc = w1->tx_status_buf;
	unsigned int txc_addr = hif->hw_config.txcompleteaddress;
	unsigned int entry_len = sizeof(txc->tx_status[0]);
	unsigned int start, first, pending;

	if (!txc || !txc_addr)
		return;

	hif->hif_ops.hi_read_sram((unsigned char *)txc,
				  (unsigned char *)(SYS_TYPE)txc_addr,
				  offsetof(struct tx_complete_status, tx_status));

	pending = (u8)(txc->txdoneframecounter - w1->tx_done_counter);
	if (!pending)
		return;
	if (pending > WIFI_MAX_TXFRAME)
		pending = WIFI_MAX_TXFRAME;

	start = w1->tx_done_counter % WIFI_MAX_TXFRAME;
	first = min_t(unsigned int, pending, WIFI_MAX_TXFRAME - start);
	hif->hif_ops.hi_read_sram((unsigned char *)&txc->tx_status[start],
				  (unsigned char *)(SYS_TYPE)(txc_addr +
					offsetof(struct tx_complete_status, tx_status) +
					start * entry_len),
				  first * entry_len);
	if (pending > first)
		hif->hif_ops.hi_read_sram((unsigned char *)&txc->tx_status[0],
					  (unsigned char *)(SYS_TYPE)(txc_addr +
						offsetof(struct tx_complete_status, tx_status)),
					  (pending - first) * entry_len);
}

void w1_tx_complete_process(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct tx_complete_status *txc = w1->tx_status_buf;
	unsigned int txc_addr = hif->hw_config.txcompleteaddress;

	if (!txc || !txc_addr)
		return;

	spin_lock_bh(&w1->tx_slot_lock);
	w1->tx_page_free += (txc->txpagecounter -
			     w1->tx_page_done_counter) & 0xff;
	w1->tx_page_done_counter = txc->txpagecounter;
	spin_unlock_bh(&w1->tx_slot_lock);

	{
		int guard = 0;

	while (txc->txdoneframecounter != w1->tx_done_counter &&
	       guard++ < WIFI_MAX_TXFRAME) {
		struct txdonestatus *status;
		struct w1_tx_slot *slot = NULL;
		struct sk_buff *skb = NULL;
		bool success = false, acked = false;
		u8 retry = 1, ack_rssi = 0;
		u8 id;
		int gid = -1;
		int i;

		i = w1->tx_done_counter % WIFI_MAX_TXFRAME;
		w1->tx_done_counter++;
		WRITE_ONCE(w1->tx_pending_since, 0);
		status = &txc->tx_status[i].txstatus;
		id = status->callbackid;

		spin_lock_bh(&w1->tx_slot_lock);
		if (id < W1_TX_SLOTS && w1->tx_slots[id].used &&
		    !w1->tx_slots[id].completed) {
			slot = &w1->tx_slots[id];
			slot->completed = true;
			slot->success =
				status->txstatus == TX_DESCRIPTOR_STATUS_SUCCESS;
			slot->acked = slot->success && slot->cookie;
			/* the chip counts the failed attempts */
			slot->retry = (status->txretrynum & 0xf) +
				      (status->txsretrynum & 0xf);
			if (slot->success)
				slot->retry++;
			slot->ack_rssi = status->ack_rssi;
			if (slot->acked) {
				w1->tx_fail_run = 0;
				w1->tx_fail_since = 0;
				w1->tx_fail_restarted = false;
			} else if (slot->cookie) {
				w1->tx_fail_run++;
				if (!w1->tx_fail_since)
					w1->tx_fail_since = jiffies | 1;
			}
			if (w1->tx_inflight)
				w1->tx_inflight--;

			if (slot->agg_id < W1_MAX_TX_AGGS &&
			    w1->tx_aggs[slot->agg_id].used) {
				struct w1_tx_agg *agg =
					&w1->tx_aggs[slot->agg_id];

				agg->done++;
				agg->total_retry += slot->retry;
				if (slot->acked)
					agg->acked++;
				if (agg->done >= agg->total)
					gid = slot->agg_id;
			} else {
				skb = slot->skb;
				success = slot->success;
				acked = slot->acked;
				retry = slot->retry;
				ack_rssi = slot->ack_rssi;
				w1_tx_free_slot(w1, id);
			}
		}
		spin_unlock_bh(&w1->tx_slot_lock);

		if (skb) {
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
			bool is_ampdu =
				!!(info->flags & IEEE80211_TX_CTL_AMPDU);

			if (w1_debug)
				pr_info("w1_tx: done id=%u status=%u retry=%u\n",
					id, status->txstatus, retry);
			w1_tx_report_skb(w1, skb, success, acked, retry,
					 ack_rssi, is_ampdu, 1,
					 acked ? 1 : 0);
		}
		if (gid >= 0)
			w1_tx_report_agg(w1, gid);
	}
	}

	if (!skb_queue_empty(&w1->tx_queue)) {
		/* New slots/pages are available now; allow the TX work to
		 * re-evaluate immediately instead of waiting for the 4 ms
		 * fallback timeout.
		 */
		WRITE_ONCE(w1->tx_wait_since, 0);
		cancel_delayed_work(&w1->tx_work);
		ieee80211_queue_delayed_work(w1->hw, &w1->tx_work, 0);
	}
}

void w1_tx_complete_irq(struct w1_dev *w1)
{
	w1_tx_complete_fetch(w1);
	w1_tx_complete_process(w1);
}

void w1_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *control,
	   struct sk_buff *skb)
{
	struct w1_dev *w1 = hw->priv;

	if (!READ_ONCE(w1->device_started) ||
	    skb_queue_len(&w1->tx_queue) > 256) {
		w1_tx_failed(w1, skb);
		return;
	}

	skb_queue_tail(&w1->tx_queue, skb);
	ieee80211_queue_delayed_work(hw, &w1->tx_work, 0);
}
