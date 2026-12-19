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
	cs.pri_chan = *(u32 *)&primary;

	return w1_send_cmd(w1, &cs, sizeof(cs));
}

int w1_set_channel(struct w1_dev *w1, const struct cfg80211_chan_def *chandef,
		   u8 vid)
{
	struct ieee80211_channel *chan;
	u16 primary, center;
	u8 bw, offset, flag = 0;

	if (!chandef || !chandef->chan)
		return -EINVAL;

	chan = chandef->chan;
	bw = w1_chan_width_to_hw(chandef->width);
	primary = chan->hw_value;
	center = chandef->center_freq1 ?
		ieee80211_frequency_to_channel(chandef->center_freq1) : primary;
	offset = w1_pri_channel_offset(primary, center);

	if (w1->associated && w1->channel == primary) {
		flag = CHANNEL_CONNECT_FLAG | CHANNEL_RESTORE_FLAG;
		w1_dpd_memory_download(w1);
	}

	w1->channel = primary;
	w1->channel_bw = bw;
	w1->center_channel = center;
	w1->pri_offset = offset;
	w1->band = chan->band;

	return w1_send_channel_switch(w1, center, bw, offset, flag, vid);
}

void w1_dpd_memory_download(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	unsigned int addr = DPD_MEMORY_ADDR;
	const unsigned char *src = (const unsigned char *)MEMDATA;
	unsigned int reg;
	int len = sizeof(MEMDATA);
	int offset = 0;

	if (len > DPD_MEMORY_LEN)
		len = DPD_MEMORY_LEN;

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

int w1_register_sta(struct w1_dev *w1, u8 vid, u8 sta_id,
		    const u8 *mac, bool encrypt)
{
	struct RegStaIdParam p = { 0 };

	p.Cmd = RegStaID_CMD;
	p.vid = vid;
	p.StaId = sta_id;
	memcpy(p.StaMac, mac, ETH_ALEN);
	p.encrypt = encrypt ? 1 : 0;

	return w1_send_cmd(w1, &p, sizeof(p));
}

int w1_unregister_sta(struct w1_dev *w1, u8 vid, u8 sta_id)
{
	return w1_set_param_cmd(w1, UnRegStaID_CMD, vid, sta_id);
}

int w1_set_cam_mode(struct w1_dev *w1, u8 vid, u8 mode)
{
	wifi_conf_mib.dot11CamMode = mode;
	return w1_set_param_cmd(w1, CAM_Mode_Cmd, vid, mode);
}

int w1_interface_enable(struct w1_dev *w1, u8 vid, bool enable)
{
	struct Phy_Interface_Param p = { 0 };

	p.Cmd = PHY_INTERFACE_CMD;
	p.vid = vid;
	p.interface_enable = enable ? 1 : 0;
	return w1_send_cmd(w1, &p, sizeof(p));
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

int w1_set_coexist_en(struct w1_dev *w1, u8 enable)
{
	struct Coexist_Cmd cmd = { 0 };

	cmd.Cmd = COEXIST_CMD;
	cmd.coexist_id_bitmap = COEXIST_EN_CMD;
	cmd.coexist_enable = enable;
	return w1_send_cmd(w1, &cmd, sizeof(cmd));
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
