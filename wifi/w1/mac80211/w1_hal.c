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

int w1_set_channel(struct w1_dev *w1, struct ieee80211_channel *chan,
		   enum nl80211_chan_width width, u8 vid)
{
	struct PHY_PRIMARY_CHANNEL_BIT primary = { 0 };
	struct Channel_Switch cs = { 0 };
	u8 bw = w1_chan_width_to_hw(width);
	u8 flag = 0;

	if (!chan)
		return -EINVAL;

	if (w1->associated && w1->channel == chan->hw_value)
		flag = CHANNEL_CONNECT_FLAG | CHANNEL_RESTORE_FLAG;

	primary.ap_bw = bw;
	primary.rf_fs = RF_SMP_160;
	primary.def_pri_ch = SW_COFF_0;

	cs.Cmd = CHANNEL_SWITCH_CMD;
	cs.vid = vid;
	cs.flag = flag;
	cs.bw = bw;
	cs.channel = chan->hw_value;
	cs.pri_chan = *(u32 *)&primary;

	w1->channel = chan->hw_value;
	w1->channel_bw = bw;
	w1->band = chan->band;

	return w1_send_cmd(w1, &cs, sizeof(cs));
}

void w1_rf_restore_channel(struct w1_dev *w1, u16 channel, u8 bw)
{
	struct PHY_PRIMARY_CHANNEL_BIT primary = { 0 };
	struct Channel_Switch cs = { 0 };

	primary.ap_bw = bw;
	primary.rf_fs = RF_SMP_160;
	primary.def_pri_ch = SW_COFF_0;

	cs.Cmd = CHANNEL_SWITCH_CMD;
	cs.flag = CHANNEL_RSSI_PWR_FLAG;
	cs.bw = bw;
	cs.channel = channel;
	cs.pri_chan = *(u32 *)&primary;

	w1_send_cmd(w1, &cs, sizeof(cs));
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
	wifi_conf_mib.dot11PreambleType = short_preamble ?
		PREAMBLE_SHORT : PREAMBLE_LONG;
}

void w1_set_slot_time(struct w1_dev *w1, u32 slot_us)
{
	u32 val = w1_read_word(w1, RG_MAC_COUNT2);

	val = (val & ~SLOT_MASK) | (slot_us << 16);
	w1_write_word(w1, RG_MAC_COUNT2, val);
}

void w1_set_retry_limits(struct w1_dev *w1, u32 lretry, u32 sretry)
{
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
