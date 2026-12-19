// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - TX path
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/ieee80211.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_hif.h"
#include "wifi_hal.h"
#include "wifi_hal_txdesc.h"
#include "patch_fi_cmd.h"

static const u8 w1_tid_to_ac[8] = {
	0, 1, 1, 0, 2, 2, 3, 3,
};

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

static void w1_tx_free_slot(struct w1_dev *w1, int slot)
{
	w1->tx_slots[slot].skb = NULL;
	w1->tx_slots[slot].used = false;
}

static int w1_tx_alloc_slot(struct w1_dev *w1, struct sk_buff *skb,
			    bool ack_expected)
{
	int i;

	for (i = 0; i < W1_TX_SLOTS; i++) {
		if (!w1->tx_slots[i].used) {
			w1->tx_slots[i].used = true;
			w1->tx_slots[i].skb = skb;
			w1->tx_slots[i].cookie = ack_expected;
			return i;
		}
	}
	return -ENOSPC;
}

static void w1_tx_failed(struct w1_dev *w1, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	ieee80211_tx_info_clear_status(info);
	info->status.rates[0].count = 1;
	info->status.rates[1].idx = -1;
	info->flags &= ~IEEE80211_TX_STAT_ACK;
	ieee80211_tx_status_irqsafe(w1->hw, skb);
}

static int w1_tx_send_one(struct w1_dev *w1, struct sk_buff *skb,
			  int slot_id)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_tx_rate *rate = &info->control.rates[0];
	struct hw_interface *hif = w1->hif;
	struct hi_agg_tx_desc agg = { 0 };
	struct hi_tx_priv_hdr priv = { 0 };
	struct hi_tx_desc *desc;
	u8 *buf;
	size_t head, total;
	int frame_len = skb->len;
	int page_num;
	u16 fc, seq;
	u8 hw_rate, bw, flags = 0, flags2 = 0;
	u8 tid, qid, sta_id;
	bool is_mgmt, is_data, is_qos;
	bool group;
	int ret;

	if (frame_len < 10 || frame_len > 2304 + 64) {
		pr_warn_ratelimited("aml_w1: invalid tx len %d\n", frame_len);
		return -EINVAL;
	}

	fc = get_unaligned_le16(skb->data);
	is_mgmt = ieee80211_is_mgmt(fc);
	is_data = ieee80211_is_data(fc);
	is_qos = is_data && ieee80211_is_data_qos(fc);
	group = is_multicast_ether_addr(skb->data + 4);
	if (!w1->ap_mode)
		sta_id = 1;
	else if (group)
		sta_id = 0;
	else
		sta_id = w1_lookup_sta_id(w1, skb->data + 4);

	if (is_mgmt || !is_data) {
		tid = QUEUE_MANAGE;
		qid = HAL_WME_MGT;
	} else if (is_qos && (skb->priority < 8)) {
		tid = skb->priority & 0x7;
		qid = w1_tid_to_ac[tid];
	} else {
		tid = QUEUE_NO_QOS;
		qid = HAL_WME_NOQOS;
	}

	hw_rate = w1_tx_rate_to_hw(w1, info, rate, &bw);

	if (w1_debug && (!is_mgmt || w1_debug > 1))
		pr_info("w1_tx: len=%d fc=0x%04x a1=%pM a2=%pM sta=%u hw_rate=0x%02x bw=%u tries=%u flags=0x%x rate_flags=0x%x rts=%u cts=%u tid=%u qid=%u\n",
			frame_len, fc, skb->data + 4,
			frame_len >= 16 ? skb->data + 10 : NULL,
			sta_id, hw_rate, bw, rate->count, info->flags, rate->flags,
			info->control.use_rts, info->control.use_cts_prot,
			tid, qid);

	flags |= (bw & 0x3) << WIFI_CHANNEL_BW_OFFSET;
	if (rate->flags & IEEE80211_TX_RC_SHORT_GI)
		flags |= WIFI_IS_SHORTGI;
	if (info->flags & IEEE80211_TX_CTL_NO_ACK)
		flags |= WIFI_IS_NOACK;
	if (group)
		flags |= WIFI_IS_Group;
	if (info->control.use_rts)
		flags |= WIFI_IS_RTSEN;
	if (info->control.use_cts_prot)
		flags |= WIFI_IS_CTSEN;
	if (info->flags & IEEE80211_TX_CTL_LDPC)
		flags2 |= TX_DESCRIPTER_ENABLE_TX_LDPC;
	/* mac80211 software-encrypts when it owns the key. */
	if (ieee80211_has_protected(fc))
		flags |= WIFI_IS_PMF;

	seq = frame_len >= 24 ? get_unaligned_le16(skb->data + 22) : 0;
	if ((info->flags & IEEE80211_TX_CTL_ASSIGN_SEQ) && frame_len >= 24) {
		u16 sn = w1->tx_seq[tid & 0x7]++;

		seq = (sn & 0xfff) << 4;
		put_unaligned_le16(seq, skb->data + 22);
	}

	page_num = hal_calc_mpdu_page(frame_len);

	agg.StaId = sta_id;
	w1_tx_fill_rates(w1, info, &agg, hw_rate);
	agg.EncryptType = WIFI_NO_WEP;
	agg.KeyId = 0;
	agg.TID = tid;
	agg.queue_id = qid;
	agg.vid = 0;
	agg.MpduNum = 1;
	agg.AGGR_len = frame_len + FCS_LEN;
	agg.aggr_page_num = page_num;
	agg.FLAG = flags;
	agg.FLAG2 = flags2;

	priv.TX_STATUS = TX_DESCRIPTOR_STATUS_NEW;
	priv.MPDULEN = frame_len;
	priv.Delimiter = 0;
	priv.Flag = WIFI_FIRST_BUFFER;
	priv.Seqnum = (seq >> 4) & 0xfff;
	priv.FrameControl = fc;
	priv.EncryptType = WIFI_NO_WEP;

	head = ALIGN(HI_TXDESC_DATAOFFSET, W1_TX_DESC_OFFSET_ALIGN);
	total = ALIGN(head + frame_len, FUNC4_BLKSIZE);
	buf = kzalloc(total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	desc = (struct hi_tx_desc *)buf;
	memcpy(desc->txdata, skb->data, frame_len);
	desc->TxPriv.PageNum = page_num;
	desc->MPDUBufFlag = HW_FIRST_MPDUBUF_FLAG | HW_FIRST_AGG_FLAG |
		HW_LAST_MPDUBUF_FLAG | HW_LAST_AGG_FLAG |
		HW_MPDU_LEN_SET(frame_len) | HW_BUFFER_LEN_SET(0);

	hal_tx_desc_build(&agg, &priv, desc);
	desc->TxOption.pkt_position = AML_PKT_IN_HAL;
	desc->TxPriv.hostcallbackid = slot_id;

	mutex_lock(&w1->io_lock);
	ret = hif->hif_ops.hi_bottom_write(SDIO_FUNC4, 0, buf, total,
					   SDIO_OPMODE_FIXED);
	if (!ret) {
		w1->tx_page_offset = CIRCLE_Addition2(page_num,
						      w1->tx_page_offset,
						      TX_ADDRESSTABLE_NUM);
		hif->hif_ops.hi_write_word(RG_WIFI_IF_MAC_TXTABLE_RD_ID,
					   w1->tx_page_offset);
	}
	mutex_unlock(&w1->io_lock);
	kfree(buf);

	if (ret)
		pr_err_ratelimited("aml_w1: SDIO tx failed: %d\n", ret);
	return ret;
}

static void w1_tx_work(struct work_struct *work)
{
	struct w1_dev *w1 = container_of(to_delayed_work(work),
					 struct w1_dev, tx_work);

	if (!READ_ONCE(w1->device_started))
		return;

	while (!skb_queue_empty(&w1->tx_queue)) {
		struct sk_buff *skb = skb_peek(&w1->tx_queue);
		struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
		int page_num = hal_calc_mpdu_page(skb->len);
		bool ack_expected = !(info->flags & IEEE80211_TX_CTL_NO_ACK) &&
			!is_multicast_ether_addr(skb->data + 4);
		int slot_id;
		int ret;

		spin_lock_bh(&w1->tx_slot_lock);
		if (w1->tx_page_free < page_num ||
		    !w1->tx_page_free) {
			spin_unlock_bh(&w1->tx_slot_lock);
			ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
						     msecs_to_jiffies(2));
			return;
		}
		slot_id = w1_tx_alloc_slot(w1, skb, ack_expected);
		if (slot_id < 0) {
			spin_unlock_bh(&w1->tx_slot_lock);
			ieee80211_queue_delayed_work(w1->hw, &w1->tx_work,
						     msecs_to_jiffies(2));
			return;
		}
		w1->tx_page_free -= page_num;
		spin_unlock_bh(&w1->tx_slot_lock);

		skb_dequeue(&w1->tx_queue);
		ret = w1_tx_send_one(w1, skb, slot_id);
		if (ret) {
			spin_lock_bh(&w1->tx_slot_lock);
			w1_tx_free_slot(w1, slot_id);
			w1->tx_page_free += page_num;
			spin_unlock_bh(&w1->tx_slot_lock);
			w1_tx_failed(w1, skb);
		}
	}
}

static void w1_tx_drop_queue(struct w1_dev *w1)
{
	struct sk_buff *skb;
	int i;

	while ((skb = skb_dequeue(&w1->tx_queue)) != NULL)
		dev_kfree_skb_any(skb);

	spin_lock_bh(&w1->tx_slot_lock);
	for (i = 0; i < W1_TX_SLOTS; i++) {
		if (w1->tx_slots[i].used) {
			skb = w1->tx_slots[i].skb;
			w1->tx_slots[i].used = false;
			w1->tx_slots[i].skb = NULL;
			if (skb)
				dev_kfree_skb_any(skb);
		}
	}
	spin_unlock_bh(&w1->tx_slot_lock);
}

int w1_tx_init(struct w1_dev *w1)
{
	skb_queue_head_init(&w1->tx_queue);
	INIT_DELAYED_WORK(&w1->tx_work, w1_tx_work);
	memset(w1->tx_slots, 0, sizeof(w1->tx_slots));
	w1->tx_cookie = 0;
	w1->tx_status_buf = kzalloc(1024, GFP_KERNEL);
	if (!w1->tx_status_buf)
		return -ENOMEM;
	return 0;
}

void w1_tx_deinit(struct w1_dev *w1)
{
	cancel_delayed_work_sync(&w1->tx_work);
	w1_tx_drop_queue(w1);
	kfree(w1->tx_status_buf);
	w1->tx_status_buf = NULL;
}

void w1_tx_complete_irq(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct tx_complete_status *txc = w1->tx_status_buf;
	unsigned int txc_addr = hif->hw_config.txcompleteaddress;
	bool wake = false;

	if (!txc || !txc_addr)
		return;

	hif->hif_ops.hi_read_sram((unsigned char *)txc,
				  (unsigned char *)(SYS_TYPE)txc_addr,
				  sizeof(*txc));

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
		unsigned long ack_expected = 0;
		u8 id;
		int i;

		i = w1->tx_done_counter % WIFI_MAX_TXFRAME;
		w1->tx_done_counter++;
		status = &txc->tx_status[i].txstatus;

		spin_lock_bh(&w1->tx_slot_lock);
		id = status->callbackid;
		if (id < W1_TX_SLOTS && w1->tx_slots[id].used) {
			slot = &w1->tx_slots[id];
			skb = slot->skb;
			ack_expected = slot->cookie;
			w1_tx_free_slot(w1, id);
		}
		spin_unlock_bh(&w1->tx_slot_lock);

		if (!skb)
			continue;

		if (skb) {
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

			if (w1_debug)
				pr_info("w1_tx: done id=%u status=%u retry=%u\n",
					id, status->txstatus,
					status->txretrynum);
			ieee80211_tx_info_clear_status(info);
			info->status.rates[0].count =
				((status->txretrynum & 0xf) +
				 (status->txsretrynum & 0xf)) + 1;
			info->status.rates[1].idx = -1;
			info->flags &= ~(IEEE80211_TX_STAT_ACK |
					 IEEE80211_TX_STAT_NOACK_TRANSMITTED);
			if (status->txstatus == TX_DESCRIPTOR_STATUS_SUCCESS) {
				if (ack_expected) {
					info->flags |= IEEE80211_TX_STAT_ACK;
					if (status->ack_rssi) {
						info->status.ack_signal =
							(s8)status->ack_rssi;
						info->status.is_valid_ack_signal =
							true;
					}
				} else if (info->flags & IEEE80211_TX_CTL_NO_ACK) {
					info->flags |=
						IEEE80211_TX_STAT_NOACK_TRANSMITTED;
				}
			}

			ieee80211_tx_status_irqsafe(w1->hw, skb);
		}
		wake = true;
	}
	}

	if (wake && !skb_queue_empty(&w1->tx_queue))
		ieee80211_queue_delayed_work(w1->hw, &w1->tx_work, 0);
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
