// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - HAL command helpers, RF calibration and
 * register/command mapping used by the mac80211 glue.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/firmware.h>
#include <linux/random.h>
#include <linux/etherdevice.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_hif.h"
#include "wifi_hal_cmd.h"
#include "wifi_hal.h"
#include "wifi_hal_txdesc.h"
#include "patch_fi_cmd.h"
#include "wifi_mac_main_reg.h"
#include "dpd_memory_packet.h"

/*
 * The legacy descriptor builder refers to these symbols even when only the
 * non-aggregation path is used.  Keep a private legacy HAL instance so the
 * builder can be reused without linking the legacy driver.
 */
struct hal_private g_hal_priv;
int aml_debug = AML_DEBUG_LEVEL;

struct hal_private *hal_get_priv(void)
{
	return &g_hal_priv;
}

void w1_hal_init(void)
{
	spin_lock_init(&g_hal_priv.pn_spinlock);
}

int hal_calc_mpdu_page(int mpdulen)
{
	return howmanypage(mpdulen + FW_TXDESC_DATAOFFSET, PAGE_LEN);
}

void hal_wpi_pn_self_plus(unsigned long long *WpiPN)
{
	if (WpiPN[0] == 0xffffffffffffffffULL) {
		WpiPN[0] = 0;
		WpiPN[1] += 1;
	} else {
		WpiPN[0] += 1;
	}
}

void hal_wpi_pn_self_plus_plus(unsigned long long *WpiPN)
{
	if (WpiPN[0] == 0xffffffffffffffffULL) {
		WpiPN[0] = 1;
		WpiPN[1] += 1;
	} else if (WpiPN[0] == 0xfffffffffffffffeULL) {
		WpiPN[0] = 0;
		WpiPN[1] += 1;
	} else {
		WpiPN[0] += 2;
	}
}

static unsigned int w1_read_word(struct w1_dev *w1, unsigned int addr)
{
	return w1->hif->hif_ops.hi_read_word(addr);
}

static void w1_write_word(struct w1_dev *w1, unsigned int addr,
			  unsigned int data)
{
	w1->hif->hif_ops.hi_write_word(addr, data);
}

static unsigned int w1_efuse_read(struct w1_dev *w1, unsigned int addr)
{
	unsigned int tmp, rdata = 0;
	int i;

	tmp = 0x1F1F01BE;
	w1_write_word(w1, 0x00F04010, tmp);

	tmp = 0x80000000;
	w1_write_word(w1, 0x00F04004, tmp);

	udelay(2);
	tmp = 0xE0000000;
	w1_write_word(w1, 0x00F0400C, tmp);

	udelay(1);
	tmp &= ~BIT(31);
	tmp |= BIT(30) | BIT(29);
	tmp &= ~BIT(28);
	tmp |= addr & 0x1fff;
	w1_write_word(w1, 0x00F0400C, tmp);

	tmp |= BIT(28);
	w1_write_word(w1, 0x00F0400C, tmp);
	udelay(1);
	tmp &= ~BIT(28);
	w1_write_word(w1, 0x00F0400C, tmp);

	tmp = 0;
	w1_write_word(w1, 0x00F04004, tmp);

	tmp = w1_read_word(w1, 0x00F0400C);
	for (i = 0; i < 4; i++) {
		unsigned int byte;

		tmp = (tmp & ~(0x7U << 24)) | ((unsigned int)i << 24);
		w1_write_word(w1, 0x00F0400C, tmp);
		tmp = w1_read_word(w1, 0x00F0400C);
		byte = (tmp >> 16) & 0xff;
		rdata |= byte << (8 * i);
	}

	tmp = 0xE0000000;
	w1_write_word(w1, 0x00F0400C, tmp);
	tmp = 0x88000000;
	w1_write_word(w1, 0x00F04004, tmp);

	return rdata;
}

void w1_get_mac_addr(struct w1_dev *w1, u8 *addr)
{
	unsigned int low, high;

	if (!is_zero_ether_addr(w1->mac_addr)) {
		ether_addr_copy(addr, w1->mac_addr);
		return;
	}

	low = w1_efuse_read(w1, 0x1);
	high = w1_efuse_read(w1, 0x2);
	if (low && high) {
		addr[0] = (high >> 8) & 0xff;
		addr[1] = high & 0xff;
		addr[2] = (low >> 24) & 0xff;
		addr[3] = (low >> 16) & 0xff;
		addr[4] = (low >> 8) & 0xff;
		addr[5] = low & 0xff;
	} else {
		eth_random_addr(addr);
	}

	if (addr[0] & 0x3)
		addr[0] &= ~0x3;
}

static int w1_set_param_cmd(struct w1_dev *w1, u8 cmd, u8 vid, u32 data)
{
	u8 buf[8] = { 0 };

	buf[0] = cmd;
	buf[3] = vid;
	buf[4] = data & 0xff;
	buf[5] = (data >> 8) & 0xff;
	buf[6] = (data >> 16) & 0xff;
	buf[7] = (data >> 24) & 0xff;

	if (cmd < MAX_HI_CMD)
		wifi_conf_mib.cmddata[cmd] = data;

	return w1_send_cmd(w1, buf, sizeof(buf));
}

static u8 w1_chan_width_to_hw(enum nl80211_chan_width width)
{
	switch (width) {
	case NL80211_CHAN_WIDTH_40:
		return CHAN_BW_40M;
	case NL80211_CHAN_WIDTH_80:
		return CHAN_BW_80M;
	default:
		return CHAN_BW_20M;
	}
}

static u8 w1_pri_channel_offset(u16 primary, u16 center)
{
	int diff = (int)primary - (int)center;

	switch (diff) {
	case 2:
		return SW_COFF_U10M;
	case 6:
		return SW_COFF_U30M;
	case -2:
		return SW_COFF_L10M;
	case -6:
		return SW_COFF_L30M;
	default:
		return SW_COFF_0;
	}
}

static int w1_send_channel_switch(struct w1_dev *w1, u16 channel, u8 bw,
				  u8 pri_offset, u8 flag, u8 vid)
{
	struct PHY_PRIMARY_CHANNEL_BIT primary = { 0 };
	struct Channel_Switch cs = { 0 };

	primary.ap_bw = bw;
	primary.rf_fs = RF_SMP_160;
	primary.def_pri_ch = pri_offset;

	cs.Cmd = CHANNEL_SWITCH_CMD;
	cs.vid = vid;
	cs.flag = flag;
	cs.bw = bw;
	cs.channel = channel;
	cs.res[0] = w1->ap_mode ? 1 : 0;
	cs.pri_chan = *(u32 *)&primary;

	return w1_send_cmd(w1, &cs, sizeof(cs));
}

/* Tell the receiver which signal level to expect */
int w1_set_rx_level(struct w1_dev *w1, u8 level)
{
	struct Channel_Switch cs = { 0 };

	cs.Cmd = CHANNEL_SWITCH_CMD;
	cs.rssi = level;
	cs.flag = CHANNEL_RSSI_FLAG;
	return w1_send_cmd(w1, &cs, sizeof(cs));
}

/* 2.4 GHz only: on 5 GHz it lowers the throughput and Bluetooth is far away */
static u8 w1_ap_rx_level(struct w1_dev *w1)
{
	int level = READ_ONCE(w1->bcn_level);

	if (!w1->associated || w1->ap_mode || !level ||
	    w1->band != NL80211_BAND_2GHZ)
		return W1_RX_LEVEL_DEFAULT;
	return clamp(256 + level / 8, W1_RX_LEVEL_DEFAULT, W1_RX_LEVEL_MAX);
}

/* During a scan, w1_set_channel() sets the level at each channel switch */
u8 w1_wanted_rx_level(struct w1_dev *w1)
{
	if (w1->scan_in_progress)
		return READ_ONCE(w1->rx_level);
	return w1_ap_rx_level(w1);
}

static uint tx_power_near = 50;
module_param(tx_power_near, uint, 0644);
MODULE_PARM_DESC(tx_power_near, "TX power on 2.4 GHz when the AP is near, percent (100: always full)");

/* While receiving, the chip keeps sending block acks.  At full power they
 * cover a Bluetooth device a few metres away, in its own receiver.
 */
u8 w1_wanted_tx_power(struct w1_dev *w1)
{
	int level = READ_ONCE(w1->bcn_level) / 8;

	if (w1->scan_in_progress || w1->roc_active)
		return w1->tx_power;
	if (!w1->associated || w1->ap_mode || !level ||
	    w1->band != NL80211_BAND_2GHZ)
		w1->ap_near = false;
	else if (level >= W1_AP_NEAR_LEVEL)
		w1->ap_near = true;
	else if (level <= W1_AP_FAR_LEVEL)
		w1->ap_near = false;
	return w1->ap_near ? clamp(READ_ONCE(tx_power_near), 10U, 100U) : 100;
}

/* Give the chip a new 2.4 GHz power table; it is applied at once on 2.4 GHz,
 * else by the next channel switch.
 */
int w1_set_tx_power(struct w1_dev *w1, u8 percent)
{
	struct WF2G_Txpwr_Param wf2g = { 0 };
	struct Channel_Switch cs = { 0 };
	int ret, i;

	wf2g.Cmd = WF2G_TXPWR_PARAM_CMD;
	for (i = 0; i < 16; i++) {
		wf2g.wf2g_pwr_tbl[0][i] = w1->wf2g_pwr_tbl[0][i] * percent / 100;
		wf2g.wf2g_pwr_tbl[1][i] = w1->wf2g_pwr_tbl[1][i] * percent / 100;
	}

	mutex_lock(&w1->chan_lock);
	ret = w1_send_cmd(w1, &wf2g, sizeof(wf2g));
	if (!ret && w1->band == NL80211_BAND_2GHZ && w1->center_channel) {
		cs.Cmd = CHANNEL_SWITCH_CMD;
		cs.flag = CHANNEL_RSSI_PWR_FLAG;
		cs.bw = w1->channel_bw;
		cs.channel = w1->center_channel;
		ret = w1_send_cmd(w1, &cs, sizeof(cs));
	}
	if (!ret)
		WRITE_ONCE(w1->tx_power, percent);
	mutex_unlock(&w1->chan_lock);
	return ret;
}

int w1_set_channel(struct w1_dev *w1, const struct cfg80211_chan_def *chandef,
		   u8 vid)
{
	struct ieee80211_channel *chan;
	u16 primary, center;
	u8 bw, offset, level, flag = 0;
	int ret;

	if (!chandef || !chandef->chan)
		return -EINVAL;

	chan = chandef->chan;
	bw = w1_chan_width_to_hw(chandef->width);
	primary = chan->hw_value;
	center = chandef->center_freq1 ?
		ieee80211_frequency_to_channel(chandef->center_freq1) : primary;
	offset = w1_pri_channel_offset(primary, center);

	/* Calibrate once, when connecting.  During a scan the chip only has to
	 * load that calibration again: two calibrations in a row saturate the
	 * TX correction and the chip stops sending under load.
	 */
	if (w1->associated && w1->cal_channel == primary &&
	    w1->cal_center == center && w1->cal_bw == bw) {
		flag = CHANNEL_RESTORE_FLAG;
	} else if (w1->associated && w1->channel == primary &&
		   !w1->scan_in_progress) {
		flag = CHANNEL_CONNECT_FLAG | CHANNEL_RESTORE_FLAG;
		w1_dpd_memory_download(w1);
	}

	mutex_lock(&w1->chan_lock);
	w1->channel = primary;
	w1->channel_bw = bw;
	w1->center_channel = center;
	w1->pri_offset = offset;
	w1->band = chan->band;

	ret = w1_send_channel_switch(w1, center, bw, offset, flag, vid);

	/* Scan: most sensitive on the other channels, AP level on our own */
	if (!ret && w1->scan_in_progress) {
		level = flag & CHANNEL_RESTORE_FLAG ? w1_ap_rx_level(w1) :
						      W1_RX_LEVEL_DEFAULT;
		if (level != w1->rx_level && !w1_set_rx_level(w1, level))
			WRITE_ONCE(w1->rx_level, level);
	}
	mutex_unlock(&w1->chan_lock);
	return ret;
}

void w1_dpd_memory_download(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	unsigned int addr = DPD_MEMORY_ADDR;
	const unsigned char *src = (const unsigned char *)MEMDATA;
	unsigned int reg;
	int len = sizeof(MEMDATA);
	int offset = 0;
	bool bus_claimed = false;

	if (len > DPD_MEMORY_LEN)
		len = DPD_MEMORY_LEN;

	if (hif->hif_ops.hi_bus_claim && !hif->hif_ops.hi_bus_claim())
		bus_claimed = true;

	hif->hif_ops.hi_write_word(0x00a0d0e4, 0x8000007f);

	reg = hif->hif_ops.hi_read_word(RG_SDIO_IF_MISC_CTRL);
	if (!(reg & BIT(23))) {
		reg |= BIT(23);
		hif->hif_ops.hi_write_word(RG_SDIO_IF_MISC_CTRL, reg);
	}
	hif->hif_ops.hi_write_reg32(RG_SCFG_FUNC5_BADDR_A, addr & 0xfffe0000);

	while (len > 0) {
		int databyte = min(len, SRAM_MAX_LEN);

		hif->hif_ops.bt_hi_write_sram(
			(unsigned char *)(src + offset),
			(unsigned char *)(SYS_TYPE)((addr & 0x1ffff) + offset),
			databyte);
		len -= databyte;
		offset += databyte;
	}

	if (bus_claimed)
		hif->hif_ops.hi_bus_release();
}

void w1_dpd_calibration(struct w1_dev *w1)
{
	struct DPD_Memory_Download cmd = { 0 };

	if (w1_debug)
		pr_info("aml_w1: DPD calibration event\n");
	w1_dpd_memory_download(w1);
	cmd.Cmd = DPD_MEMORY_CMD;
	w1_send_cmd(w1, &cmd, sizeof(cmd));
}

int w1_connect_channel(struct w1_dev *w1)
{
	u16 center = w1->center_channel ?: w1->channel;

	if (!w1->channel)
		return 0;

	if (w1_debug)
		pr_info("aml_w1: connect channel %u/%u bw %u\n",
			w1->channel, center, w1->channel_bw);
	w1->cal_channel = w1->channel;
	w1->cal_center = center;
	w1->cal_bw = w1->channel_bw;
	w1_dpd_memory_download(w1);

	return w1_send_channel_switch(w1, center, w1->channel_bw,
				      w1->pri_offset,
				      CHANNEL_CONNECT_FLAG | CHANNEL_RESTORE_FLAG,
				      0);
}

void w1_rf_restore_channel(struct w1_dev *w1, u16 channel, u8 bw)
{
	w1_send_channel_switch(w1, channel, bw, SW_COFF_0,
			       CHANNEL_RSSI_PWR_FLAG, 0);
}

int w1_set_mac_addr(struct w1_dev *w1, const u8 *addr)
{
	u32 low, high;

	low = addr[0] | (addr[1] << 8) | (addr[2] << 16) | (addr[3] << 24);
	high = addr[4] | (addr[5] << 8);
	w1_write_word(w1, RG_MAC_LOCAL_ADDRLN(0), low);
	w1_write_word(w1, RG_MAC_LOCAL_ADDRHN(0), high);
	ether_addr_copy(w1->mac_addr, addr);
	return 0;
}

int w1_set_bssid(struct w1_dev *w1, const u8 *bssid)
{
	u32 low, high;

	low = bssid[0] | (bssid[1] << 8) | (bssid[2] << 16) | (bssid[3] << 24);
	high = bssid[4] | (bssid[5] << 8);
	w1_write_word(w1, RG_MAC_BSSIDLO_N(0), low);
	w1_write_word(w1, RG_MAC_BSSIDHI_N(0), high);
	ether_addr_copy(w1->bssid, bssid);
	return 0;
}

int w1_register_sta(struct w1_dev *w1, u8 vid, u16 sta_id,
		    const u8 *mac, bool encrypt)
{
	struct RegStaIdParam p = { 0 };

	p.Cmd = RegStaID_CMD;
	p.vid = vid;
	p.StaId = sta_id;
	memcpy(p.StaMac, mac, ETH_ALEN);
	p.encrypt = encrypt ? 1 : 0;

	if (w1_debug)
		pr_info("aml_w1: register sta vid=%u aid=%u mac=%pM enc=%u\n",
			vid, sta_id, mac, p.encrypt);
	return w1_send_cmd(w1, &p, sizeof(p));
}

int w1_unregister_sta(struct w1_dev *w1, u8 vid, u16 sta_id)
{
	if (w1_debug)
		pr_info("aml_w1: unregister sta vid=%u aid=%u\n", vid, sta_id);
	return w1_set_param_cmd(w1, UnRegStaID_CMD, vid, sta_id);
}

static u8 w1_replay_sta_index(u16 sta_id)
{
	return sta_id % WIFI_MAX_STA;
}

static void w1_replay_init(u8 vid, u16 sta_id, bool group, u8 cipher)
{
	struct hal_private *hal_priv = hal_get_priv();
	unsigned long flags;
	u8 idx;

	if (vid >= WIFI_MAX_VID)
		return;

	spin_lock_irqsave(&hal_priv->pn_spinlock, flags);
	if (group) {
		memset(&hal_priv->mRepCnt[vid], 0,
		       sizeof(hal_priv->mRepCnt[vid]));
		hal_priv->mRepCnt[vid].txPN[0] = 1;
	} else {
		idx = w1_replay_sta_index(sta_id);
		memset(&hal_priv->uRepCnt[vid][idx], 0,
		       sizeof(hal_priv->uRepCnt[vid][idx]));
		hal_priv->uRepCnt[vid][idx].txPN[0][0] = 1;
	}
	spin_unlock_irqrestore(&hal_priv->pn_spinlock, flags);
	(void)cipher;
}

static void w1_replay_clear(u8 vid, u16 sta_id, bool group)
{
	struct hal_private *hal_priv = hal_get_priv();
	unsigned long flags;
	u8 idx;

	if (vid >= WIFI_MAX_VID)
		return;

	spin_lock_irqsave(&hal_priv->pn_spinlock, flags);
	if (group)
		memset(&hal_priv->mRepCnt[vid], 0,
		       sizeof(hal_priv->mRepCnt[vid]));
	else {
		idx = w1_replay_sta_index(sta_id);
		memset(&hal_priv->uRepCnt[vid][idx], 0,
		       sizeof(hal_priv->uRepCnt[vid][idx]));
	}
	spin_unlock_irqrestore(&hal_priv->pn_spinlock, flags);
}

int w1_set_unicast_key(struct w1_dev *w1, u8 vid, u16 sta_id, u8 cipher,
		       u8 keyidx, const u8 key[32])
{
	struct hal_private *hal_priv = hal_get_priv();
	struct UniCastKeyCmd cmd = { 0 };
	int ret;

	if (vid >= WIFI_MAX_VID)
		return -EINVAL;

	cmd.Cmd = UniCast_Key_Set_Cmd;
	cmd.vid = vid;
	cmd.StaId = sta_id & 0xff;
	cmd.KeyType = cipher;
	cmd.KeyLen = 32;
	cmd.KeyId = keyidx;
	cmd.PNStep = (cipher == WIFI_WPI) ? 2 : 1;
	memcpy(cmd.Key, key, sizeof(cmd.Key));

	ret = w1_send_cmd(w1, &cmd, sizeof(cmd));
	if (ret)
		return ret;

	memcpy(&hal_priv->sta_con_msg.unitikey, &cmd, sizeof(cmd));
	w1_replay_init(vid, sta_id, false, cipher);
	hal_priv->bhalUKeySet[vid] = 1;
	if (w1_debug)
		pr_info("aml_w1: ucast key vid=%u sta=%u type=%u idx=%u\n",
			vid, cmd.StaId, cipher, keyidx);
	return 0;
}

int w1_set_multicast_key(struct w1_dev *w1, u8 vid, u8 cipher, u8 keyidx,
			 const u8 key[32], u8 key_len)
{
	struct hal_private *hal_priv = hal_get_priv();
	struct MultiCastKeyCmd cmd = { 0 };
	int ret;

	if (vid >= WIFI_MAX_VID)
		return -EINVAL;

	cmd.Cmd = Multicast_Key_Set_Cmd;
	cmd.vid = vid;
	cmd.KeyId = keyidx;
	cmd.KeyType = cipher;
	cmd.KeyLen = key_len;
	cmd.AuthRole = 1;
	cmd.PNStep = 1;
	memcpy(cmd.Key, key, sizeof(cmd.Key));

	ret = w1_send_cmd(w1, &cmd, sizeof(cmd));
	if (ret)
		return ret;

	memcpy(&hal_priv->sta_con_msg.multikey, &cmd, sizeof(cmd));
	w1_replay_init(vid, 0, true, cipher);
	hal_priv->bhalMKeySet[vid] = 1;
	if (w1_debug)
		pr_info("aml_w1: mcast key vid=%u type=%u idx=%u len=%u\n",
			vid, cipher, keyidx, key_len);
	return 0;
}

int w1_clear_sta_key(struct w1_dev *w1, u8 vid, u16 sta_id)
{
	int ret;

	ret = w1_set_param_cmd(w1, Reset_Key_Cmd, vid, sta_id);
	if (w1_debug)
		pr_info("aml_w1: clear sta key vid=%u sta=%u ret=%d\n",
			vid, sta_id, ret);
	w1_replay_clear(vid, sta_id, false);
	return ret;
}

int w1_reset_mcast_key(struct w1_dev *w1, u8 vid)
{
	struct hal_private *hal_priv = hal_get_priv();
	int ret = 0;

	if (vid >= WIFI_MAX_VID)
		return -EINVAL;

	if (hal_priv->bhalMKeySet[vid])
		ret = w1_set_param_cmd(w1, Reset_Key_Cmd, vid, MULTI_KEY_RST);
	hal_priv->bhalMKeySet[vid] = 0;
	w1_replay_clear(vid, 0, true);
	if (w1_debug)
		pr_info("aml_w1: reset mcast key vid=%u ret=%d\n", vid, ret);
	return ret;
}

int w1_reset_all_keys(struct w1_dev *w1, u8 vid)
{
	struct hal_private *hal_priv = hal_get_priv();
	unsigned long flags;
	int ret = 0;

	if (vid >= WIFI_MAX_VID)
		return -EINVAL;

	if (hal_priv->bhalUKeySet[vid] || hal_priv->bhalMKeySet[vid])
		ret = w1_set_param_cmd(w1, Reset_Key_Cmd, vid, ALL_KEY_RST);
	hal_priv->bhalUKeySet[vid] = 0;
	hal_priv->bhalMKeySet[vid] = 0;
	spin_lock_irqsave(&hal_priv->pn_spinlock, flags);
	memset(hal_priv->uRepCnt[vid], 0, sizeof(hal_priv->uRepCnt[vid]));
	memset(&hal_priv->mRepCnt[vid], 0,
	       sizeof(hal_priv->mRepCnt[vid]));
	spin_unlock_irqrestore(&hal_priv->pn_spinlock, flags);
	if (w1_debug)
		pr_info("aml_w1: reset all keys vid=%u ret=%d\n", vid, ret);
	return ret;
}

int w1_add_ba(struct w1_dev *w1, u8 vid, u16 sta_id, u8 tid, u16 ssn,
	      u8 buf_size, u8 role)
{
	Add_BA_Struct ba = { 0 };

	ba.Cmd = ADDBA_OK_CMD;
	ba.vid = vid;
	ba.TID = tid;
	ba.BA_TYPE = BA_IMMIDIATE;
	ba.AuthRole = role;
	ba.BA_Size = buf_size;
	ba.STA_ID = sta_id & 0xff;
	ba.SeqNumStart = ssn;

	if (w1_debug)
		pr_info("aml_w1: addba vid=%u sta=%u tid=%u ssn=%u size=%u role=%u\n",
			vid, sta_id & 0xff, tid, ssn, buf_size, role);
	return w1_send_cmd(w1, &ba, sizeof(ba));
}

int w1_del_ba(struct w1_dev *w1, u8 vid, u16 sta_id, u8 tid, u8 role)
{
	Delete_TxBA_Struct ba = { 0 };

	ba.Cmd = Del_BA_CMD;
	ba.vid = vid;
	ba.STA_ID = sta_id & 0xff;
	ba.TID = tid;
	ba.AuthRole = role;

	if (w1_debug)
		pr_info("aml_w1: delba vid=%u sta=%u tid=%u role=%u\n",
			vid, sta_id & 0xff, tid, role);
	return w1_send_cmd(w1, &ba, sizeof(ba));
}

int w1_ba_set_tx(struct w1_dev *w1, const u8 *mac, u8 tid, u16 ssn,
		 u16 buf_size)
{
	unsigned long flags;
	struct w1_ba_entry *free_entry = NULL;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_BA_ENTRIES; i++) {
		struct w1_ba_entry *e = &w1->ba_table[i];

		if (!e->used) {
			if (!free_entry)
				free_entry = e;
			continue;
		}
		if (e->tid == tid && ether_addr_equal(e->mac, mac)) {
			e->ssn = ssn;
			if (buf_size)
				e->buf_size = buf_size;
			spin_unlock_irqrestore(&w1->sta_lock, flags);
			return 0;
		}
	}
	if (!free_entry) {
		spin_unlock_irqrestore(&w1->sta_lock, flags);
		return -ENOSPC;
	}
	ether_addr_copy(free_entry->mac, mac);
	free_entry->tid = tid;
	free_entry->ssn = ssn;
	free_entry->buf_size = buf_size;
	free_entry->used = true;
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return 0;
}

bool w1_ba_get_tx(struct w1_dev *w1, const u8 *mac, u8 tid, u16 *ssn,
		  u16 *buf_size)
{
	unsigned long flags;
	bool found = false;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_BA_ENTRIES; i++) {
		struct w1_ba_entry *e = &w1->ba_table[i];

		if (e->used && e->tid == tid &&
		    ether_addr_equal(e->mac, mac)) {
			if (ssn)
				*ssn = e->ssn;
			if (buf_size)
				*buf_size = e->buf_size;
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return found;
}

bool w1_ba_is_tx_active(struct w1_dev *w1, const u8 *mac, u8 tid)
{
	return w1_ba_get_tx(w1, mac, tid, NULL, NULL);
}

void w1_ba_clear(struct w1_dev *w1, const u8 *mac, u8 tid)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_BA_ENTRIES; i++) {
		struct w1_ba_entry *e = &w1->ba_table[i];

		if (e->used && e->tid == tid &&
		    ether_addr_equal(e->mac, mac)) {
			e->used = false;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

void w1_ba_del_sta(struct w1_dev *w1, const u8 *mac)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_BA_ENTRIES; i++) {
		struct w1_ba_entry *e = &w1->ba_table[i];

		if (e->used && ether_addr_equal(e->mac, mac))
			e->used = false;
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

void w1_ba_clear_all(struct w1_dev *w1)
{
	unsigned long flags;

	spin_lock_irqsave(&w1->sta_lock, flags);
	memset(w1->ba_table, 0, sizeof(w1->ba_table));
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

void w1_add_sta_entry(struct w1_dev *w1, const u8 *mac, u16 aid)
{
	struct w1_sta_entry *free_entry = NULL;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_STA; i++) {
		struct w1_sta_entry *e = &w1->sta_table[i];

		if (!e->used) {
			if (!free_entry)
				free_entry = e;
			continue;
		}
		if (ether_addr_equal(e->mac, mac)) {
			e->aid = aid;
			spin_unlock_irqrestore(&w1->sta_lock, flags);
			return;
		}
	}
	if (free_entry) {
		ether_addr_copy(free_entry->mac, mac);
		free_entry->aid = aid;
		free_entry->used = true;
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

void w1_del_sta_entry(struct w1_dev *w1, const u8 *mac)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_STA; i++) {
		struct w1_sta_entry *e = &w1->sta_table[i];

		if (e->used && ether_addr_equal(e->mac, mac)) {
			e->used = false;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

u8 w1_lookup_sta_id(struct w1_dev *w1, const u8 *mac)
{
	unsigned long flags;
	u8 id = 0;
	int i;

	spin_lock_irqsave(&w1->sta_lock, flags);
	for (i = 0; i < W1_MAX_STA; i++) {
		struct w1_sta_entry *e = &w1->sta_table[i];

		if (e->used && ether_addr_equal(e->mac, mac)) {
			id = e->aid & 0xff;
			break;
		}
	}
	spin_unlock_irqrestore(&w1->sta_lock, flags);
	return id;
}

void w1_clear_sta_table(struct w1_dev *w1)
{
	unsigned long flags;

	spin_lock_irqsave(&w1->sta_lock, flags);
	memset(w1->sta_table, 0, sizeof(w1->sta_table));
	spin_unlock_irqrestore(&w1->sta_lock, flags);
}

static u32 w1_get_beacon_addr(struct w1_dev *w1, u8 vid)
{
	struct hw_interface *hif = w1->hif;
	struct BcnFrmAddrCmd cmd = { 0 };

	if (w1->beacon_addr)
		return w1->beacon_addr;

	cmd.Cmd = Bcn_Frm_Addr_Cmd;
	cmd.vid = vid;
	if (!w1_send_cmd_sync(w1, &cmd, sizeof(cmd)) && cmd.address)
		w1->beacon_addr = cmd.address;

	if (!w1->beacon_addr) {
		u32 pages = hif->hw_config.bcn_page_num / WIFI_MAX_VID;

		w1->beacon_addr = hif->hw_config.beaconframeaddress +
			vid * pages * PAGE_LEN;
	}

	if (w1_debug)
		pr_info("aml_w1: beacon addr vid=%u = 0x%x\n", vid,
			w1->beacon_addr);
	return w1->beacon_addr;
}

int w1_set_beacon_buf(struct w1_dev *w1, u8 vid, const u8 *pBeacon, size_t len)
{
	unsigned char buffer[1024] = { 0 };
	struct hw_interface *hif = w1->hif;
	struct TxDescPage *pbeacon_s = (struct TxDescPage *)buffer;
	struct hw_tx_vector_bits *TxVector_Bit;
	struct OtherTxPage *other_page;
	u32 BcnAddr;
	u16 Rate = WIFI_11N_MCS0;
	u16 Flag = w1->channel_bw;
	int total_valid_len = len + sizeof(struct TxDescPage) - 1;
	int firstpagelen = 0, otherpagelen = 0;

	if (!len || len > sizeof(buffer) - sizeof(struct TxDescPage) -
	    sizeof(struct HW_TxBufferInfo))
		return -EINVAL;

	BcnAddr = w1_get_beacon_addr(w1, vid);
	if (!BcnAddr)
		return -EIO;

	memcpy(pbeacon_s->txdata, pBeacon, len);

	if (total_valid_len <= PAGE_LEN) {
		pbeacon_s->BufferInfo.MPDUBufFlag = 0;
		pbeacon_s->BufferInfo.MPDUBufFlag = HW_FIRST_MPDUBUF_FLAG |
			HW_FIRST_AGG_FLAG | HW_LAST_MPDUBUF_FLAG |
			HW_LAST_AGG_FLAG;
		pbeacon_s->BufferInfo.MPDUBufFlag |= HW_MPDU_LEN_SET(len);
		pbeacon_s->BufferInfo.MPDUBufFlag |= HW_BUFFER_LEN_SET(0);
		pbeacon_s->BufferInfo.MPDUBufNext = 0;
		pbeacon_s->BufferInfo.MPDUBufAddr = (unsigned int)(SYS_TYPE)
			((struct TxDescPage *)(SYS_TYPE)BcnAddr)->txdata;
		pbeacon_s->TxPriv.PageNum = 1;
	} else {
		firstpagelen = PAGE_LEN - (sizeof(struct TxDescPage) - 1);
		otherpagelen = len - firstpagelen;
		other_page = (struct OtherTxPage *)(buffer + PAGE_LEN);

		if (otherpagelen > 0) {
			memmove((void *)(other_page->txdata), (void *)other_page,
				otherpagelen);
			memset((void *)other_page, 0,
			       sizeof(struct HW_TxBufferInfo));
		}
		pbeacon_s->BufferInfo.MPDUBufFlag = HW_FIRST_MPDUBUF_FLAG |
			HW_FIRST_AGG_FLAG | HW_LAST_AGG_FLAG |
			HW_MPDU_LEN_SET(len) | HW_BUFFER_LEN_SET(firstpagelen);
		pbeacon_s->BufferInfo.MPDUBufAddr = (unsigned int)(SYS_TYPE)
			((struct TxDescPage *)(SYS_TYPE)BcnAddr)->txdata;
		pbeacon_s->BufferInfo.MPDUBufNext = (unsigned int)(SYS_TYPE)
			(BcnAddr + PAGE_LEN);

		other_page->BufferInfo.MPDUBufFlag = HW_LAST_MPDUBUF_FLAG |
			HW_FIRST_AGG_FLAG | HW_LAST_AGG_FLAG |
			HW_MPDU_LEN_SET(len) | HW_BUFFER_LEN_SET(0);
		other_page->BufferInfo.MPDUBufNext = 0;
		other_page->BufferInfo.MPDUBufAddr = (unsigned int)(SYS_TYPE)
			((struct OtherTxPage *)(SYS_TYPE)(BcnAddr + PAGE_LEN))->txdata;
		otherpagelen += sizeof(struct HW_TxBufferInfo) + FCS_LEN;
		pbeacon_s->TxPriv.PageNum = 2;
	}

	TxVector_Bit = &pbeacon_s->TxVector;
	TxVector_Bit->tv_reserved0 = 0;
	TxVector_Bit->tv_fw_duration_valid = 0;
	TxVector_Bit->tv_rty_flag = 0;
	TxVector_Bit->tv_ack_policy = NOACK;
	TxVector_Bit->tv_single_ampdu = 0;
	TxVector_Bit->tv_wnet_vif_id = vid;
	TxVector_Bit->tv_ack_to_en = 0;
	TxVector_Bit->tv_ack_timeout = 0;
	TxVector_Bit->tv_ht.htbit.tv_format = hw_rate2tv_format(Rate);
	TxVector_Bit->tv_ht.htbit.tv_nonht_mod =
		hal_tx_desc_nonht_mode(Rate, Flag);
	TxVector_Bit->tv_ht.htbit.tv_tx_pwr = hal_tx_desc_get_power(Rate);
	TxVector_Bit->tv_ht.htbit.tv_tx_rate = Rate;
	TxVector_Bit->tv_ht.htbit.tv_Channel_BW = Flag;
	TxVector_Bit->tv_ht.htbit.tv_preamble_type =
		wifi_conf_mib.dot11PreambleType;
	TxVector_Bit->tv_ht.htbit.tv_GI_type = 0;
	TxVector_Bit->tv_ht.htbit.tv_antenna_set = 0;
	TxVector_Bit->tv_ht.htbit.tv_cfend_flag = 0;
	TxVector_Bit->tv_ht.htbit.tv_bar_flag = 0;
	TxVector_Bit->tv_ht.htbit.tv_beamformed = 0;
	TxVector_Bit->tv_ht.htbit.tv_rts_flag = 0;
	TxVector_Bit->tv_ht.htbit.tv_cts_flag = 0;
	TxVector_Bit->tv_L_length =
		hal_tx_desc_get_len(Rate, len + FCS_LEN, 0, Flag, 0);
	TxVector_Bit->tv_sounding = 0;
	TxVector_Bit->tv_ampdu_flag = 0;
	TxVector_Bit->tv_length = len + FCS_LEN;
	TxVector_Bit->tv_STBC = 0;
	TxVector_Bit->tv_FEC_coding = 0;
	TxVector_Bit->tv_num_exten_ss = 0;
	TxVector_Bit->tv_num_tx = 1;
	TxVector_Bit->tv_expansion_mat_type = 1;
	TxVector_Bit->tv_no_sig_extn = (Rate > WIFI_11B_11M) ? 0 : 1;
	TxVector_Bit->tv_SequenceNum = 0;
	TxVector_Bit->tv_FrameControl = get_unaligned_le16(pBeacon);
	TxVector_Bit->tv_sq_valid = 0;
	TxVector_Bit->tv_fc_valid = 1;
	TxVector_Bit->tv_du_valid = 0;
	TxVector_Bit->tv_beacon_flag = 1;
	TxVector_Bit->tv_htc_modify = 0;
	TxVector_Bit->tv_txcsum_enbale = 1;
	TxVector_Bit->tv_encrypted_disable = 0;
	TxVector_Bit->tv_tkip_mic_enable = 1;
	TxVector_Bit->tv_dyn_bw_nonht = 0;
	TxVector_Bit->tv_txop_ps_not = 0;
	TxVector_Bit->tv_usr_postion = 0;
	TxVector_Bit->tv_group_id = 0;
	TxVector_Bit->tv_partial_id = 0;
	TxVector_Bit->tv_num_users = 0;
	TxVector_Bit->tv_num_sts = 0;
	TxVector_Bit->tv_ch_bw_nonht = Flag;
	TxVector_Bit->tv_MPDUInfoAddr = BcnAddr;
	TxVector_Bit->tv_tid_num = 0;
	TxVector_Bit->tv_control_wrapper = 0;
	TxVector_Bit->tv_llength_hw_calc = 0;

	pbeacon_s->TxPriv.TID = QUEUE_BEACON;
	pbeacon_s->TxPriv.StaId = 1;
	pbeacon_s->TxPriv.Flag = WIFI_IS_Group | WIFI_IS_NOACK | (Flag << 8);
	pbeacon_s->TxPriv.vid = vid;
	pbeacon_s->TxPriv.TxCurrentRate = Rate;
	pbeacon_s->TxPriv.AggrNum = 1;
	pbeacon_s->TxPriv.AggrLen = len + FCS_LEN;
	pbeacon_s->TxPriv.txretrynum = 0;
	pbeacon_s->TxPriv.txsretrynum = 0;
	pbeacon_s->TxPriv.pTxInfo = 0;
	pbeacon_s->TxPriv.Flag2 = TX_DESCRIPTER_NOT_FREE |
		TX_DESCRIPTER_BEACON;
	pbeacon_s->TxPriv.FrameExchDur = 30;

	if (w1_debug)
		pr_info("aml_w1: beacon buf len=%zu page=%u bw=%u\n",
			len, pbeacon_s->TxPriv.PageNum, Flag);

	if (otherpagelen == 0) {
		hif->hif_ops.hi_write_sram((unsigned char *)(SYS_TYPE)buffer,
					   (unsigned char *)(SYS_TYPE)BcnAddr,
					   total_valid_len);
	} else {
		hif->hif_ops.hi_write_sram((unsigned char *)(SYS_TYPE)buffer,
					   (unsigned char *)(SYS_TYPE)BcnAddr,
					   PAGE_LEN);
		hif->hif_ops.hi_write_sram(
			(unsigned char *)(SYS_TYPE)(buffer + PAGE_LEN),
			(unsigned char *)(SYS_TYPE)(BcnAddr + PAGE_LEN),
			otherpagelen);
	}
	return 0;
}

int w1_set_beacon_interval(struct w1_dev *w1, u8 vid, u16 interval)
{
	if (interval < 10)
		interval = 10;
	if (w1_debug)
		pr_info("aml_w1: beacon interval %u\n", interval);
	return w1_set_param_cmd(w1, BCNInterval_Cmd, vid, interval);
}

/* Station: beacon interval of the AP. The firmware times its radio wake-ups
 * with it. BIT(16): interval to listen to while in WoW.
 */
int w1_set_sta_beacon(struct w1_dev *w1, u8 vid, u32 interval, bool wow)
{
	interval = clamp_t(u32, interval, 10, 999);
	return w1_set_param_cmd(w1, BCNInterval_Cmd, vid,
				interval | (wow ? BIT(16) : 0));
}

/* Without a beacon for period_ms the firmware reports it, or wakes the host
 * in WoW. 0 stops the watch.
 */
int w1_set_beacon_miss(struct w1_dev *w1, u8 vid, u32 period_ms)
{
	struct BeaconMissCmd cmd = { 0 };

	cmd.Cmd = Beacon_Miss_Cmd;
	cmd.vid = vid;
	cmd.enable = period_ms ? 1 : 0;
	cmd.period = period_ms;
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
}

/* Station: the chip sends a null frame to the AP at this period, as the
 * vendor driver asks for at association. 20 MHz, 6 Mb/s: any AP hears it.
 */
#define W1_KEEP_ALIVE_MS 28000
int w1_set_keep_alive(struct w1_dev *w1, u8 vid, const u8 *bssid, bool enable)
{
	struct KeepAliveCmd cmd = { 0 };

	cmd.Cmd = Keep_Alive_Cmd;
	cmd.enable = enable;
	cmd.period = W1_KEEP_ALIVE_MS;
	if (enable) {
		cmd.null_data_param.vid = vid;
		cmd.null_data_param.staid = 1;
		cmd.null_data_param.bw = CHAN_BW_20M;
		cmd.null_data_param.rate = WIFI_11G_6M;
		cmd.null_data_param.tv_l_length =
			sizeof(struct ieee80211_hdr_3addr) + FCS_LEN;
		memcpy(cmd.null_data_param.dest_addr, bssid, ETH_ALEN);
	}
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
}

int w1_enable_beacon(struct w1_dev *w1, u8 vid, bool enable)
{
	if (w1_debug)
		pr_info("aml_w1: beacon %s\n", enable ? "enable" : "disable");
	return w1_set_param_cmd(w1, Beacon_Enable_Cmd, vid,
				enable ? ENABLE_BEACON : DISABLE_BEACON);
}

int w1_set_cam_mode(struct w1_dev *w1, u8 vid, u8 mode)
{
	wifi_conf_mib.dot11CamMode = mode;
	return w1_set_param_cmd(w1, CAM_Mode_Cmd, vid, mode);
}

int w1_set_arp_agent(struct w1_dev *w1, u8 vid, bool enable, u32 ipv4,
		     const u8 *ipv6)
{
	struct ArpAgentCmd cmd = { 0 };

	if (vid >= WIFI_MAX_VID)
		return -EINVAL;
	cmd.Cmd = ARP_Agent_Cmd;
	cmd.enable = enable ? 1 : 0;
	cmd.vid = vid;
	cmd.ip_addr = ipv4;
	if (enable && ipv6)
		memcpy(cmd.ip6_addr, ipv6, IPV6_ADDR_BUF_LEN);
	if (w1_debug)
		pr_info("aml_w1: arp agent %s ipv4=%pI4\n",
			enable ? "enable" : "disable", &cmd.ip_addr);
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
}

int w1_set_p2p_oppps(struct w1_dev *w1, u8 vid, u8 ctwin)
{
	if (vid >= WIFI_MAX_VID)
		return -EINVAL;
	if (w1_debug)
		pr_info("aml_w1: p2p oppps ctwin=%u\n", ctwin);
	return w1_set_param_cmd(w1, P2P_OPPPS_CWEND_IRQ_ENABLE_CMD, vid, ctwin);
}

int w1_interface_enable(struct w1_dev *w1, u8 vid, bool enable)
{
	struct Phy_Interface_Param p = { 0 };

	p.Cmd = PHY_INTERFACE_CMD;
	p.vid = vid;
	p.interface_enable = enable ? 1 : 0;
	return w1_send_cmd(w1, &p, sizeof(p));
}

static void w1_set_host_sleep_req(struct w1_dev *w1, bool enable)
{
	struct hw_interface *hif = w1->hif;
	u8 req;

	req = hif->hif_ops.hi_bottom_read8(SDIO_FUNC1,
					   RG_SDIO_PMU_HOST_REQ);
	if (enable)
		req |= HOST_SLEEP_REQ;
	else
		req &= ~HOST_SLEEP_REQ;
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ, req);
}

u32 w1_get_rw_ptr(struct w1_dev *w1, u8 vid)
{
	u8 buf[8] = { 0 };

	buf[0] = GET_SDIO_PTR_CMD;
	buf[3] = vid;
	if (w1_send_cmd_sync(w1, buf, sizeof(buf)))
		return 0;
	/* word 0 echoes the command, word 1 holds the pointers */
	return buf[4] | ((u32)buf[5] << 8) | ((u32)buf[6] << 16) |
	       ((u32)buf[7] << 24);
}

int w1_set_power_save(struct w1_dev *w1, bool enable)
{
	u8 cmd[8] = { 0 };
	int ret;

	if (w1->ps_enabled == enable)
		return 0;
	if (w1_debug)
		pr_info("aml_w1: power save %s\n", enable ? "on" : "off");

	cmd[0] = Power_Save_Cmd;
	cmd[3] = 0;
	cmd[4] = enable ? PS_DOZE : PS_ACTIVE;
	ret = w1_send_cmd(w1, cmd, sizeof(cmd));
	if (ret)
		return ret;

	if (enable) {
		w1_set_host_sleep_req(w1, true);
		w1->fw_ps_status = HAL_FW_IN_SLEEP;
	} else {
		w1_set_host_sleep_req(w1, false);
		w1->fw_ps_status = HAL_FW_IN_ACTIVE;
	}
	w1->ps_enabled = enable;
	return 0;
}

int w1_add_wow_pattern(struct w1_dev *w1, u8 vid, u8 id, u8 offset,
		       const u8 *pattern, const u8 *mask, u8 len)
{
	struct AddPatternCmd cmd = { 0 };
	int mask_len;

	if (!len || len > WOW_PATTERN_SIZE || id >= WOW_MAX_PATTERNS)
		return -EINVAL;
	mask_len = ALIGN(len, WOW_PATTERN_MASK_SIZE) / WOW_PATTERN_MASK_SIZE;
	cmd.Cmd = Add_Pattern_Cmd;
	cmd.vid = vid;
	cmd.pattern_offset = offset;
	cmd.pattern_len = len;
	cmd.pattern_id = id;
	memcpy(cmd.mask, mask, min_t(int, mask_len, WOW_PATTERN_MASK_SIZE));
	memcpy(cmd.pattern, pattern, len);
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
}

int w1_set_suspend(struct w1_dev *w1, bool enable, u8 mode, u32 filters)
{
	struct SuspendCmd cmd = { 0 };
	u32 ptr, rx_ptr = 0;
	int ret;

	cmd.Cmd = WoW_Enable_Cmd;
	cmd.vid = 0;
	cmd.enable = enable ? 1 : 0;
	if (enable) {
		cmd.wow = (mode == 1);
		cmd.deepsleep = (mode == 2);
	}
	cmd.filters = filters;
	if (enable && !w1->ap_mode) {
		struct hal_private *hal_priv = hal_get_priv();
		u64 *pn = (u64 *)&hal_priv->uRepCnt[0][1].txPN[TX_UNICAST_REPCNT_ID];
		unsigned long flags;

		/* The chip answers ARP on its own: it goes on from our packet
		 * number, and we skip ahead of whatever it may use.
		 */
		spin_lock_irqsave(&hal_priv->pn_spinlock, flags);
		memcpy(cmd.PN, pn, sizeof(*pn));
		*pn += BIT(24);
		spin_unlock_irqrestore(&hal_priv->pn_spinlock, flags);
	}
	if (w1_debug)
		pr_info("aml_w1: %s mode=%u filters=0x%x\n",
			enable ? "suspend" : "resume", mode, filters);
	/* before leaving WoW, as the vendor driver */
	if (!enable)
		rx_ptr = w1_get_rw_ptr(w1, 0);
	ret = w1_send_cmd(w1, &cmd, sizeof(cmd));
	if (ret)
		return ret;

	if (enable) {
		w1_set_host_sleep_req(w1, true);
		w1->fw_ps_status = HAL_FW_IN_SLEEP;
	} else {
		w1_set_host_sleep_req(w1, false);
		w1->fw_ps_status = HAL_FW_IN_ACTIVE;
		ptr = w1_get_rw_ptr(w1, 0);
		w1->rx_host_offset = ((rx_ptr >> 16) & 0xffff) * 4;
		w1->tx_page_offset = ptr & 0xffff;
	}
	return 0;
}

void w1_set_preamble(struct w1_dev *w1, bool short_preamble)
{
	if (w1_debug)
		pr_info("aml_w1: short preamble %u\n", short_preamble);
	wifi_conf_mib.dot11PreambleType = short_preamble ?
		PREAMBLE_SHORT : PREAMBLE_LONG;
}

void w1_set_slot_time(struct w1_dev *w1, u32 slot_us)
{
	u32 val = w1_read_word(w1, RG_MAC_COUNT2);

	if (w1_debug)
		pr_info("aml_w1: slot time %u us\n", slot_us);
	val = (val & ~SLOT_MASK) | (slot_us << 16);
	w1_write_word(w1, RG_MAC_COUNT2, val);
}

/* After a TX error the firmware holds the transmitter until the host starts and
 * ends a scan: that resets the MAC and PHY. The vendor driver does the same.
 */
void w1_tx_error_recover(struct w1_dev *w1)
{
	w1_set_param_cmd(w1, MAC_SCAN_CMD, 0, 1);
	msleep(5);
	w1_set_param_cmd(w1, MAC_SCAN_CMD, 0, 0);
}

/* Time after which the chip drops a frame that it could not send, in TU */
void w1_set_tx_lifetime(struct w1_dev *w1, u32 tu)
{
	w1_set_param_cmd(w1, MaxTxLifetime_Cmd, 0, tu);
}

void w1_set_retry_limits(struct w1_dev *w1, u32 lretry, u32 sretry)
{
	if (w1_debug)
		pr_info("aml_w1: retry limits long=%u short=%u\n",
			lretry, sretry);
	w1_set_param_cmd(w1, LongRetryLimit_Cmd, 0, lretry);
	w1_set_param_cmd(w1, ShortRetryLimit_Cmd, 0, sretry);
}

void w1_set_ac_param(struct w1_dev *w1, u8 vid, u8 ac, u8 aifsn,
		     u8 cwmin, u8 cwmax, u16 txop)
{
	u32 data = aifsn | ((cwmin | (cwmax << 4)) << 8) | ((u32)txop << 16);
	u8 cmd;

	switch (ac) {
	case 0:
		cmd = AC_BE_Param_Cmd;
		break;
	case 1:
		cmd = AC_BK_Param_Cmd;
		break;
	case 2:
		cmd = AC_VI_Param_Cmd;
		break;
	case 3:
		cmd = AC_VO_Param_Cmd;
		break;
	default:
		return;
	}
	w1_set_param_cmd(w1, cmd, vid, data);
}

static int w1_parse_vals(const char *buf, size_t len, const char *key,
			 unsigned int *vals, int max)
{
	const char *p = buf;
	const char *end = buf + len;
	size_t klen = strlen(key);

	while (p < end) {
		const char *line_end = memchr(p, '\n', end - p);
		const char *q = p;
		int n = 0;

		if (!line_end)
			line_end = end;
		while (q < line_end && (*q == ' ' || *q == '\t'))
			q++;
		if ((size_t)(line_end - q) > klen &&
		    !strncmp(q, key, klen) && q[klen] == '=') {
			q += klen + 1;
			while (q < line_end && n < max) {
				char token[24];
				int ti = 0;

				while (q < line_end && *q != ',' &&
				       ti < (int)sizeof(token) - 1)
					token[ti++] = *q++;
				token[ti] = 0;
				vals[n++] = simple_strtol(token, NULL, 0);
				if (q < line_end && *q == ',')
					q++;
			}
			return n;
		}
		p = line_end + 1;
	}
	return -ENOENT;
}

static void w1_set_default_power_tables(struct WF2G_Txpwr_Param *wf2g,
					struct WF5G_Txpwr_Param *wf5g)
{
	static const u8 pwr2g[2][16] = {
		{ 0xBA, 0xBA, 0xCB, 0xCB, 0xB5, 0xB5, 0xA6, 0xA1,
		  0x94, 0x94, 0x7C, 0x75, 0x6C, 0x66, 0x5D, 0x58 },
		{ 0xBA, 0xBA, 0xCB, 0xCB, 0xB5, 0xB5, 0xA6, 0xA1,
		  0x94, 0x94, 0x7C, 0x75, 0x6C, 0x66, 0x5D, 0x58 },
	};
	static const u8 pwr5g[3][16] = {
		{ 0xBA, 0xBA, 0x84, 0x84, 0x75, 0x75, 0x84, 0x7C,
		  0x6C, 0x6C, 0x84, 0x7C, 0x6C, 0x6C, 0x63, 0x58 },
		{ 0xBA, 0xBA, 0x84, 0x84, 0x75, 0x75, 0x7C, 0x75,
		  0x6C, 0x6C, 0x7C, 0x75, 0x6C, 0x66, 0x5D, 0x58 },
		{ 0xBA, 0xBA, 0x84, 0x84, 0x75, 0x75, 0x7C, 0x75,
		  0x6C, 0x6C, 0x6F, 0x6F, 0x60, 0x60, 0x60, 0x58 },
	};

	memcpy(wf2g->wf2g_pwr_tbl, pwr2g, sizeof(wf2g->wf2g_pwr_tbl));
	memcpy(wf5g->wf5g_pwr_tbl, pwr5g, sizeof(wf5g->wf5g_pwr_tbl));
}

void w1_set_mac_control_default(struct w1_dev *w1)
{
	u32 v = w1->hif->hif_ops.hi_read_word(MAC_CONTROL);

	w1->hif->hif_ops.hi_write_word(MAC_CONTROL, v | BIT(20));
}

/* Fix the choice of the Wi-Fi / Bluetooth arbiter to 0 instead of letting the
 * firmware change it (sub-command 1).
 */
static int w1_set_coexist_arbiter(struct w1_dev *w1)
{
	struct Coexist_Cmd cmd = { 0 };

	cmd.Cmd = COEXIST_CMD;
	cmd.coexist_id_bitmap = COEXIST_PARAM_CMD_CONFIG;
	cmd.reserve1[0] = 1;
	cmd.reserve1[1] = 1;
	cmd.reserve1[2] = 0;
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
}

int w1_set_coexist_en(struct w1_dev *w1, u8 enable)
{
	struct Coexist_Cmd cmd = { 0 };
	int ret;

	cmd.Cmd = COEXIST_CMD;
	cmd.coexist_id_bitmap = COEXIST_EN_CMD;
	cmd.coexist_enable = enable;
	ret = w1_send_cmd(w1, &cmd, sizeof(cmd));
	if (!ret)
		ret = w1_set_coexist_arbiter(w1);
	return ret;
}

void w1_rf_init(struct w1_dev *w1)
{
	char file_name[64];
	const struct firmware *fw = NULL;
	struct Cali_Param cali = { 0 };
	struct WF2G_Txpwr_Param wf2g = { 0 };
	struct WF5G_Txpwr_Param wf5g = { 0 };
	struct Txpwr_Cffc_Cfg_Param cffc = { 0 };
	unsigned int vals[57];
	unsigned int chip_id;
	int n, i;
	bool have_fw = false;

	chip_id = w1_efuse_read(w1, 0xf) & 0xffff;
	pr_info("aml_w1: WiFi module id 0x%04x\n", chip_id);

	snprintf(file_name, sizeof(file_name), "aml/aml_wifi_rf_%04x.txt",
		 chip_id);
	if (request_firmware(&fw, file_name, w1->dev)) {
		snprintf(file_name, sizeof(file_name), "aml/aml_wifi_rf.txt");
		if (request_firmware(&fw, file_name, w1->dev)) {
			pr_warn("aml_w1: RF config %s not found, using defaults\n",
				file_name);
			fw = NULL;
		}
	}

	cali.Cmd = CALI_PARAM_CMD;
	cali.version = 1;
	cali.rf_num = 2;

	if (fw) {
		const char *data = (const char *)fw->data;
		size_t len = fw->size;

		have_fw = true;
		n = w1_parse_vals(data, len, "version", vals, 1);
		if (n > 0)
			cali.version = vals[0];
		n = w1_parse_vals(data, len, "cali_config", vals, 1);
		if (n > 0)
			cali.cali_config = vals[0];
		n = w1_parse_vals(data, len, "freq_offset", vals, 1);
		if (n > 0)
			cali.freq_offset = (u8)vals[0];
		n = w1_parse_vals(data, len, "htemp_freq_offset", vals, 1);
		if (n > 0)
			cali.htemp_freq_offset = (u8)vals[0];
		n = w1_parse_vals(data, len, "cca_ed_det", vals, 1);
		if (n > 0)
			cali.cca_ed_det = (u8)vals[0];
		n = w1_parse_vals(data, len, "tssi_2g_offset", vals, 1);
		if (n > 0)
			cali.tssi_2g_offset = (u8)vals[0];
		n = w1_parse_vals(data, len, "tssi_5g_offset_5200", vals, 1);
		if (n > 0)
			cali.tssi_5g_offset[0] = (u8)vals[0];
		n = w1_parse_vals(data, len, "tssi_5g_offset_5400", vals, 1);
		if (n > 0)
			cali.tssi_5g_offset[1] = (u8)vals[0];
		n = w1_parse_vals(data, len, "tssi_5g_offset_5600", vals, 1);
		if (n > 0)
			cali.tssi_5g_offset[2] = (u8)vals[0];
		n = w1_parse_vals(data, len, "tssi_5g_offset_5800", vals, 1);
		if (n > 0)
			cali.tssi_5g_offset[3] = (u8)vals[0];
		n = w1_parse_vals(data, len, "wf2g_spur_rmen", vals, 1);
		if (n > 0)
			cali.wf2g_spur_rmen = (u8)vals[0];
		n = w1_parse_vals(data, len, "spur_freq", vals, 1);
		if (n > 0)
			cali.spur_freq = (u16)vals[0];
		n = w1_parse_vals(data, len, "rf_count", vals, 1);
		if (n > 0)
			cali.rf_num = (u8)vals[0];
		n = w1_parse_vals(data, len, "wftx_pwrtbl_en", vals, 1);
		if (n > 0)
			cali.wftx_pwrtbl_en = (u8)vals[0];

		if (cali.wftx_pwrtbl_en == 1) {
			n = w1_parse_vals(data, len, "wf2g_20M_pwr_tbl", vals, 16);
			for (i = 0; i < n && i < 16; i++)
				wf2g.wf2g_pwr_tbl[0][i] = (u8)vals[i];
			n = w1_parse_vals(data, len, "wf2g_40M_pwr_tbl", vals, 16);
			for (i = 0; i < n && i < 16; i++)
				wf2g.wf2g_pwr_tbl[1][i] = (u8)vals[i];
			n = w1_parse_vals(data, len, "wf5g_20M_pwr_tbl", vals, 16);
			for (i = 0; i < n && i < 16; i++)
				wf5g.wf5g_pwr_tbl[0][i] = (u8)vals[i];
			n = w1_parse_vals(data, len, "wf5g_40M_pwr_tbl", vals, 16);
			for (i = 0; i < n && i < 16; i++)
				wf5g.wf5g_pwr_tbl[1][i] = (u8)vals[i];
			n = w1_parse_vals(data, len, "wf5g_80M_pwr_tbl", vals, 16);
			for (i = 0; i < n && i < 16; i++)
				wf5g.wf5g_pwr_tbl[2][i] = (u8)vals[i];
		} else {
			w1_set_default_power_tables(&wf2g, &wf5g);
		}
		release_firmware(fw);
	} else {
		cali.wftx_pwrtbl_en = 0;
		w1_set_default_power_tables(&wf2g, &wf5g);
	}

	if (chip_id & 0xf0) {
		if (chip_id & BIT(5))
			cali.rf_num = 2;
		else
			cali.rf_num = 1;
	}

	wf2g.Cmd = WF2G_TXPWR_PARAM_CMD;
	wf5g.Cmd = WF5G_TXPWR_PARAM_CMD;

	w1_send_cmd(w1, &cali, sizeof(cali));
	memcpy(w1->wf2g_pwr_tbl, wf2g.wf2g_pwr_tbl, sizeof(w1->wf2g_pwr_tbl));
	WRITE_ONCE(w1->tx_power, 100);
	w1_send_cmd(w1, &wf2g, sizeof(wf2g));
	w1_send_cmd(w1, &wf5g, sizeof(wf5g));

	cffc.Cmd = TXPWR_CFFC_CFG_CMD;
	for (i = 0; i < 57; i++)
		cffc.coefficient[i] = 100;
	w1_send_cmd(w1, &cffc, sizeof(cffc));

	pr_info("aml_w1: RF config %s (pwrtbl=%u rf_num=%u)\n",
		have_fw ? file_name : "defaults", cali.wftx_pwrtbl_en,
		cali.rf_num);
}
