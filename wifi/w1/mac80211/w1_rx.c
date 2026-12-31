// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - RX path
 *
 * The W1 firmware writes 802.11 frames into a shared SRAM ring.  The SDIO
 * func6 read copies that ring into a host FIFO; this file converts each
 * W1 RX descriptor into ieee80211_rx_status and injects the frame into
 * mac80211.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/ieee80211.h>
#include <linux/netdevice.h>
#include <linux/numa.h>
#include <net/page_pool.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_hif.h"

#define W1_RX_TMP_LEN	(RX_PRIV_HDR_LEN + 8)
/* 7935-byte A-MSDU + headroom + skb_shared_info exceeds an 8 KiB page. */
#define W1_RX_POOL_ORDER	2
#define W1_RX_POOL_SIZE	256

/* Put back the CCMP header the chip has removed, for the replay check */
static bool w1_rx_restore_iv(struct sk_buff *skb, const HW_RxDescripter_bit *rxd)
{
	unsigned int hdrlen;
	u8 *iv;

	if (rxd->RxDecryptType != RX_PHY_CCMP || rxd->keymiss_err)
		return false;
	hdrlen = ieee80211_hdrlen(((struct ieee80211_hdr *)skb->data)->frame_control);
	if (skb->len < hdrlen || skb_headroom(skb) < IEEE80211_CCMP_HDR_LEN)
		return false;
	skb_push(skb, IEEE80211_CCMP_HDR_LEN);
	memmove(skb->data, skb->data + IEEE80211_CCMP_HDR_LEN, hdrlen);
	iv = skb->data + hdrlen;
	iv[0] = rxd->PN[0];
	iv[1] = rxd->PN[1];
	iv[2] = 0;
	iv[3] = BIT(5) | (rxd->key_id << 6);
	memcpy(iv + 4, &rxd->PN[2], 4);
	return true;
}

static void w1_rx_fill_status(struct w1_dev *w1, struct sk_buff *skb,
			      const HW_RxDescripter_bit *rxd)
{
	struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
	u8 channel = rxd->RxChannel ? rxd->RxChannel : w1->channel;
	u8 band;
	u8 rate = rxd->RxRate;

	memset(status, 0, sizeof(*status));

	/* W1 hardware CAM decrypts and strips IV/MIC/ICV for frames matching an
	 * installed key.  Frames reported with keymiss_err are still raw and
	 * are handed to mac80211 for software crypto fallback.
	 */
	if (rxd->RxDecryptType != RX_PHY_NOWEP && !rxd->keymiss_err)
		status->flag |= RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
				RX_FLAG_MIC_STRIPPED;

	/* W1 reports the center channel for 40 MHz frames; mac80211 expects
	 * the primary (control) channel in status->freq.
	 */
	if (w1->center_channel && w1->channel_bw >= CHAN_BW_40M &&
	    channel == w1->center_channel)
		channel = w1->channel;

	if (channel > 14)
		band = NL80211_BAND_5GHZ;
	else if (channel)
		band = NL80211_BAND_2GHZ;
	else
		band = w1->band ? w1->band : NL80211_BAND_2GHZ;

	status->band = band;
	status->freq = ieee80211_channel_to_frequency(channel, band);
	if (rxd->RxRSSI_ant0) {
		status->signal = (s8)rxd->RxRSSI_ant0;
	} else {
		status->signal = -95;
		status->flag |= RX_FLAG_NO_SIGNAL_VAL;
	}
	status->mactime = rxd->RxTime;
	status->flag |= RX_FLAG_MACTIME_START;

	if (IS_HT_RATE(rate)) {
		status->encoding = RX_ENC_HT;
		status->nss = 1;
		status->rate_idx = GET_HT_MCS(rate);
		status->bw = rxd->Channel_BW == CHAN_BW_40M ?
			RATE_INFO_BW_40 : RATE_INFO_BW_20;
		if (rxd->RxShortGI)
			status->enc_flags |= RX_ENC_FLAG_SHORT_GI;
	} else if (IS_VHT_RATE(rate)) {
		status->encoding = RX_ENC_VHT;
		status->rate_idx = GET_VHT_MCS(rate);
		status->nss = 1;
		if (rxd->Channel_BW == CHAN_BW_80M)
			status->bw = RATE_INFO_BW_80;
		else if (rxd->Channel_BW == CHAN_BW_40M)
			status->bw = RATE_INFO_BW_40;
		else
			status->bw = RATE_INFO_BW_20;
		if (rxd->RxShortGI)
			status->enc_flags |= RX_ENC_FLAG_SHORT_GI;
	} else {
		status->encoding = RX_ENC_LEGACY;
		if (band == NL80211_BAND_5GHZ)
			status->rate_idx = rate >= WIFI_11G_6M ?
				min_t(u8, rate - WIFI_11G_6M, 7) : 0;
		else
			status->rate_idx = min_t(u8, rate, 11);
		if (rxd->RxPreambleType == PREAMBLE_SHORT)
			status->enc_flags |= RX_ENC_FLAG_SHORTPRE;
	}
}

/* Note that the AP is heard, and follow the level of its beacons */
static void w1_rx_track_beacon(struct w1_dev *w1, struct sk_buff *skb,
			       const HW_RxDescripter_bit *rxd)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	int rssi = (s8)rxd->RxRSSI_ant0;
	int level;

	if (skb->len < sizeof(struct ieee80211_hdr_3addr) || !rssi || w1->ap_mode)
		return;

	/* also while connecting: tells a mute transmitter from an absent AP */
	if (!is_zero_ether_addr(w1->bssid) &&
	    ether_addr_equal(hdr->addr2, w1->bssid)) {
		WRITE_ONCE(w1->ap_heard_level, rssi);
		WRITE_ONCE(w1->ap_heard, jiffies | 1);
	}

	if (!w1->associated ||
	    !ieee80211_is_beacon(hdr->frame_control) ||
	    !ether_addr_equal(hdr->addr3, w1->bssid))
		return;

	level = READ_ONCE(w1->bcn_level);
	WRITE_ONCE(w1->bcn_level, level ? level + rssi - level / 8 : rssi * 8);
	if (abs(w1_wanted_rx_level(w1) - READ_ONCE(w1->rx_level)) >=
	    W1_RX_LEVEL_STEP ||
	    w1_wanted_tx_power(w1) != READ_ONCE(w1->tx_power))
		schedule_work(&w1->rx_level_work);
}

static void w1_rx_deliver(struct w1_dev *w1, struct sk_buff *skb,
			  const HW_RxDescripter_bit *rxd,
			  struct list_head *rx_list)
{
	bool iv;

	if (w1_debug && skb->len >= 10) {
		u16 fc = get_unaligned_le16(skb->data);
		bool is_mgmt = ieee80211_is_mgmt(fc);

		if (!is_mgmt || w1_debug > 1 ||
		    rxd->mic_err || rxd->keymiss_err || rxd->icv_err)
			pr_info("w1_rx: len=%u fc=0x%04x a1=%pM decrypt=%u mic=%u keymiss=%u icv=%u upload=%u ch=%u rate=0x%02x rssi=%d bw=%u agg=%u\n",
				skb->len, fc, skb->data + 4,
				rxd->RxDecryptType, rxd->mic_err,
				rxd->keymiss_err, rxd->icv_err,
				rxd->upload2host_flag, rxd->RxChannel,
				rxd->RxRate, (s8)rxd->RxRSSI_ant0,
				rxd->Channel_BW, rxd->aggregation);
	}
	/*
	 * If the W1 CAM has no matching key, hardware sets keymiss_err=1 and
	 * uploads the raw encrypted frame; pass that to mac80211 for software
	 * decryption fallback.  MIC/ICV errors reported by hardware are dropped.
	 */
	if (rxd->mic_err || rxd->icv_err) {
		dev_kfree_skb_any(skb);
		return;
	}

	if (rxd->RxLength < 10) {
		dev_kfree_skb_any(skb);
		return;
	}

	iv = w1_rx_restore_iv(skb, rxd);
	w1_rx_fill_status(w1, skb, rxd);
	if (iv)
		IEEE80211_SKB_RXCB(skb)->flag &= ~RX_FLAG_IV_STRIPPED;
	w1_rx_track_beacon(w1, skb, rxd);
	ieee80211_rx_list(w1->hw, NULL, skb, rx_list);
}

static struct sk_buff *w1_rx_alloc_skb(struct w1_dev *w1, u32 len)
{
	unsigned int size = SKB_DATA_ALIGN(len + NET_SKB_PAD) +
			    SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	unsigned int max_frag = PAGE_SIZE << W1_RX_POOL_ORDER;
	unsigned int offset = 0;
	struct sk_buff *skb;
	struct page *page;

	if (w1->rx_pool && size <= max_frag) {
		page = page_pool_alloc_frag(w1->rx_pool, &offset, size,
					    GFP_ATOMIC);
		if (page) {
			skb = build_skb(page_address(page) + offset, size);
			if (skb) {
				skb_mark_for_recycle(skb);
				skb_reserve(skb, NET_SKB_PAD);
				w1->rx_pool_hits++;
				return skb;
			}
			page_pool_put_full_page(w1->rx_pool, page, false);
		}
	}

	w1->rx_pool_fallback++;
	return dev_alloc_skb(len);
}

void w1_rx_init(struct w1_dev *w1)
{
	struct page_pool_params params = {
		.flags = PP_FLAG_PAGE_FRAG,
		.order = W1_RX_POOL_ORDER,
		.pool_size = W1_RX_POOL_SIZE,
		.nid = NUMA_NO_NODE,
		.dma_dir = DMA_FROM_DEVICE,
	};

	w1->rx_pool = page_pool_create(&params);
	if (IS_ERR(w1->rx_pool)) {
		pr_warn("aml_w1: RX page pool unavailable: %ld\n",
			PTR_ERR(w1->rx_pool));
		w1->rx_pool = NULL;
	}
}

void w1_rx_deinit(struct w1_dev *w1)
{
	if (w1->rx_pool) {
		page_pool_destroy(w1->rx_pool);
		w1->rx_pool = NULL;
	}
}

static void w1_rx_copy_frame(struct sk_buff *skb, const u8 *ring,
			     u32 fdh, u32 data_offset, u32 len, u32 ring_size)
{
	u32 pos = fdh + data_offset;
	u32 first;

	if (pos >= ring_size)
		pos -= ring_size;
	first = min_t(u32, len, ring_size - pos);
	skb_put_data(skb, ring + pos, first);
	if (first < len)
		skb_put_data(skb, ring, len - first);
}

void w1_rx_copy_irq(struct w1_dev *w1, unsigned int fw_ptr)
{
	struct hw_interface *hif = w1->hif;
	struct rx_share_fifo_ctrl *fifo = &hif->rx_fifo;
	u32 rxmax = hif->hw_config.rxpagenum * PAGE_LEN;
	u32 rx_fw_bytes = fw_ptr * 4;
	u32 rx_total_len;
	u32 remain;
	u32 fdt;

	if (!w1->rx_buf || !rxmax)
		return;

	if (w1->rx_host_offset == rx_fw_bytes)
		return;

	rx_total_len = CIRCLE_Subtract2(rx_fw_bytes, w1->rx_host_offset,
					rxmax);
	if (!rx_total_len)
		return;

	remain = rx_total_len;
	fdt = fifo->FDT;
	while (remain) {
		u32 host_remain = fifo->FDN - fdt;
		u32 read_len;
		u32 wrapper = 0;

		read_len = (remain > READ_LEN_PER_ONCE) ?
			   READ_LEN_PER_ONCE : remain;
		if (read_len >= host_remain) {
			read_len = host_remain;
			wrapper = w1_sdio_rx_align(read_len) - read_len;
		}

		hif->hif_ops.hi_rcv_frame((unsigned char *)fifo->FDB + fdt,
					  (unsigned char *)(SYS_TYPE)w1->rx_host_offset,
					  read_len);

		if (wrapper > 0) {
			if (wrapper > remain - read_len)
				wrapper = remain - read_len;
			memcpy(fifo->FDB,
			       (unsigned char *)fifo->FDB + fifo->FDN,
			       wrapper);
			read_len += wrapper;
		}

		fdt = CIRCLE_Addition2(fdt, read_len, fifo->FDN);
		w1->rx_host_offset = CIRCLE_Addition2(w1->rx_host_offset,
						      read_len, rxmax);
		remain -= read_len;
	}
	fifo->FDT = fdt;
}

void w1_rx_process(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct rx_share_fifo_ctrl *fifo = &hif->rx_fifo;
	LIST_HEAD(rx_list);
	u32 fdh, fdt;

	if (!w1->rx_buf || fifo->FDH == fifo->FDT)
		return;

	fdh = fifo->FDH;
	fdt = fifo->FDT;

	local_bh_disable();
	rcu_read_lock();
	while (fdh != fdt) {
		HW_RxDescripter_bit rxd;
		u8 tmp[W1_RX_TMP_LEN];
		const u8 *hdr_ptr;
		u32 host_remain = fifo->FDN - fdh;
		u32 total_len = CIRCLE_Subtract2(fdt, fdh, fifo->FDN);
		u32 frame_len, aligned_len;
		struct sk_buff *skb;

		if (RX_PRIV_HDR_LEN > total_len)
			break;

		if (host_remain >= RX_PRIV_HDR_LEN) {
			hdr_ptr = (const u8 *)fifo->FDB + fdh;
		} else {
			memcpy(tmp, (u8 *)fifo->FDB + fdh, host_remain);
			memcpy(tmp + host_remain, fifo->FDB,
			       RX_PRIV_HDR_LEN - host_remain);
			hdr_ptr = tmp;
		}
		memcpy(&rxd, hdr_ptr, sizeof(rxd));

		frame_len = RX_PRIV_HDR_LEN + rxd.RxLength;
		aligned_len = ALIGN(frame_len, 4);

		if (rxd.RxLength == 0 || aligned_len > total_len) {
			if (w1_health)
				pr_warn("aml_w1: rx parse reset fdh=%u fdt=%u total=%u rxlen=%u upload=%u\n",
					fdh, fdt, total_len, rxd.RxLength,
					rxd.upload2host_flag);
			fdh = fdt;
			break;
		}

		if (!rxd.upload2host_flag) {
			fdh = CIRCLE_Addition2(fdh, aligned_len, fifo->FDN);
			continue;
		}

		skb = w1_rx_alloc_skb(w1, rxd.RxLength);
		if (!skb) {
			fdh = CIRCLE_Addition2(fdh, aligned_len, fifo->FDN);
			continue;
		}
		w1_rx_copy_frame(skb, fifo->FDB, fdh, RX_PRIV_HDR_LEN,
				 rxd.RxLength, fifo->FDN);

		fdh = CIRCLE_Addition2(fdh, aligned_len, fifo->FDN);
		w1_rx_deliver(w1, skb, &rxd, &rx_list);
	}
	fifo->FDH = fdh;
	if (!list_empty(&rx_list))
		netif_receive_skb_list(&rx_list);
	rcu_read_unlock();
	local_bh_enable();
}

void w1_rx_irq(struct w1_dev *w1, unsigned int fw_ptr)
{
	w1_rx_copy_irq(w1, fw_ptr);
	w1_rx_process(w1);
}
void w1_rx_flush(struct w1_dev *w1)
{
	if (w1->hif)
		w1->hif->rx_fifo.FDH = w1->hif->rx_fifo.FDT;
	w1->rx_host_offset = 0;
}
