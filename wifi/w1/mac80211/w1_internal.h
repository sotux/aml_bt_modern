/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Amlogic W1 WiFi mac80211 driver - internal definitions
 */

#ifndef __W1_MAC80211_INTERNAL_H__
#define __W1_MAC80211_INTERNAL_H__

#include <linux/types.h>
#include <linux/skbuff.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/etherdevice.h>
#include <linux/notifier.h>
#include <net/mac80211.h>

#define W1_TX_SLOTS			128
#define W1_RX_FIFO_SIZE			(4 * 224 * 512)
#define W1_RX_FIFO_EXTRA		(2 * 512)
#define W1_TX_DESC_OFFSET_ALIGN		8
#define W1_MAX_STA			32
#define W1_MAX_KEYS			48
#define W1_MAX_BA_ENTRIES		64
#define W1_MAX_AMPDU_FRAMES		8
#define W1_TX_MAX_INFLIGHT		16
#define W1_AMPDU_MINPLEN		256
#define W1_AGGR_DELIM_SZ		4
#define W1_MAX_TX_AGGS			32
#define W1_NO_TX_AGG			0xff
#define W1_TX_META_SLOTS		256
/* W1 BW80 A-MSDU limit (matches legacy AMSDU_MAX_BUFFER_SIZE_BW80).
 * mac80211 only builds A-MSDU for CCMP/GCMP; WEP/TKIP A-MSDU is dropped
 * by mac80211 RX, so W1 CAM A-MSDU uses CCMP only.
 */
#define W1_MAX_AMSDU_LEN		7935
#define W1_MAX_TX_FRAME_LEN		8192

struct hw_interface;

struct w1_tx_slot {
	struct sk_buff *skb;
	unsigned long cookie;
	u8 agg_id;
	u8 retry;
	u8 ack_rssi;
	bool used;
	bool completed;
	bool success;
	bool acked;
};

struct w1_tx_agg {
	u16 slots[W1_MAX_AMPDU_FRAMES];
	u16 total_retry;
	u8 total;
	u8 done;
	u8 acked;
	bool used;
};

struct w1_tx_meta {
	struct sk_buff *skb;
	u16 crypto_len;
	u8 encrypt_type;
	u8 key_id;
	bool hw_key;
	bool used;
};

struct w1_sta_entry {
	u8 mac[ETH_ALEN];
	u16 aid;
	bool used;
};

struct w1_ba_entry {
	u8 mac[ETH_ALEN];
	u8 tid;
	u16 ssn;
	u16 buf_size;
	bool used;
};

struct w1_key_entry {
	u8 mac[ETH_ALEN];
	u8 sta_id;
	u8 keyidx;
	u8 enc_type;
	u8 hw_idx;
	bool pairwise;
	bool used;
};

/* Expected receive level, 256 + dBm */
#define W1_RX_LEVEL_DEFAULT	174	/* -82 dBm, most sensitive */
#define W1_RX_LEVEL_MAX		212	/* -44 dBm */
#define W1_RX_LEVEL_STEP	5
#define W1_AP_NEAR_LEVEL	-65	/* dBm, less TX power on 2.4 GHz */
#define W1_AP_FAR_LEVEL		-72	/* dBm, full power again */

struct page_pool;

struct w1_dev {
	struct ieee80211_hw *hw;
	struct device *dev;
	struct hw_interface *hif;
	struct page_pool *rx_pool;
	u32 rx_pool_hits;
	u32 rx_pool_fallback;

	struct mutex io_lock;
	struct mutex chan_lock;		/* channel and its TX power */
	struct mutex tx_lock;		/* tx_work against w1_tx_drop_queue() */
	spinlock_t tx_slot_lock;
	spinlock_t tx_meta_lock;
	spinlock_t sta_lock;
	struct sk_buff_head tx_queue;
	struct delayed_work tx_work;
	u8 *tx_buf;
	size_t tx_buf_size;

	struct w1_tx_slot tx_slots[W1_TX_SLOTS];
	struct w1_tx_agg tx_aggs[W1_MAX_TX_AGGS];
	struct w1_tx_meta tx_meta[W1_TX_META_SLOTS];
	unsigned long tx_cookie;
	struct w1_sta_entry sta_table[W1_MAX_STA];
	struct w1_ba_entry ba_table[W1_MAX_BA_ENTRIES];
	struct w1_key_entry key_table[W1_MAX_KEYS];

	void *rx_buf;
	u32 rx_buf_size;
	bool rx_buf_prealloc;

	u32 rx_host_offset;
	u32 tx_page_offset;
	u16 tx_page_free;
	u16 tx_inflight;
	unsigned long tx_wait_since;
	unsigned long tx_pending_since;	/* first frame sent since the last completion, 0 = none */
	unsigned long last_restart;
	unsigned int tx_fail_run;	/* unicast frames failed since the last acked one */
	unsigned long tx_fail_since;	/* first of them, 0 = none */
	unsigned long ap_heard;		/* last frame received from the AP, 0 = none */
	int ap_heard_level;		/* its level, dBm */
	bool tx_fail_restarted;		/* already tried since the last acked frame */
	bool irq_reopened;
	bool cmd_timeout;
	bool restart_pending;
	bool powering_off;
	struct notifier_block reboot_nb;
	struct delayed_work watchdog;
	u8 tx_done_counter;
	u16 tx_page_done_counter;
	u8 fw_event_counter;
	u8 fw_ps_status;
	bool ps_enabled;
	bool suspended;

	unsigned int irq;
	bool irq_registered;
	bool hw_ready;
	bool device_started;
	bool scan_in_progress;
	bool ap_mode;
	bool beacon_enabled;
	u16 beacon_interval;
	u32 beacon_addr;

	bool roc_active;
	bool roc_saved_valid;
	struct cfg80211_chan_def roc_saved_chandef;
	struct delayed_work roc_work;

	struct ieee80211_vif *vif;
	u8 channel;
	u8 channel_bw;
	u8 center_channel;
	u8 pri_offset;
	u8 band;
	u8 bssid[ETH_ALEN];
	bool associated;
	int bcn_level;		/* AP beacon level, 1/8 dBm, 0 = unknown */
	u8 rx_level;		/* level the receiver is set for, 256 + dBm */
	struct work_struct rx_level_work;	/* also tx_power */
	u8 wf2g_pwr_tbl[2][16];	/* 2.4 GHz TX power at 100 % */
	u8 tx_power;		/* power in use on 2.4 GHz, percent */
	bool ap_near;
	u8 sta_id;
	u8 mac_addr[ETH_ALEN];
	u8 tx_seq[8];
	void *tx_status_buf;
	/* channel of the last radio calibration, cal_channel 0 = none */
	u8 cal_channel;
	u8 cal_center;
	u8 cal_bw;
};

extern struct w1_dev *w1_global;
extern unsigned int w1_debug;
extern unsigned int w1_health;

int w1_hw_probe(struct w1_dev *w1, struct device *dev);
void w1_hw_remove(struct w1_dev *w1);
int w1_hw_start(struct w1_dev *w1);
void w1_hw_stop(struct w1_dev *w1);
int w1_restart_chip(struct w1_dev *w1);
void w1_reopen_irq(struct w1_dev *w1);
void w1_tx_return_all(struct w1_dev *w1);

int w1_send_cmd(struct w1_dev *w1, void *cmd, size_t len);
int w1_send_cmd_sync(struct w1_dev *w1, void *cmd, size_t len);

void w1_get_mac_addr(struct w1_dev *w1, u8 *addr);

int w1_set_channel(struct w1_dev *w1, const struct cfg80211_chan_def *chandef,
		   u8 vid);
int w1_set_rx_level(struct w1_dev *w1, u8 level);
u8 w1_wanted_rx_level(struct w1_dev *w1);
int w1_set_tx_power(struct w1_dev *w1, u8 percent);
u8 w1_wanted_tx_power(struct w1_dev *w1);
int w1_set_mac_addr(struct w1_dev *w1, const u8 *addr);
int w1_set_bssid(struct w1_dev *w1, const u8 *bssid);
int w1_register_sta(struct w1_dev *w1, u8 vid, u16 sta_id,
		    const u8 *mac, bool encrypt);
int w1_unregister_sta(struct w1_dev *w1, u8 vid, u16 sta_id);
int w1_add_ba(struct w1_dev *w1, u8 vid, u16 sta_id, u8 tid, u16 ssn,
	      u8 buf_size, u8 role);
int w1_del_ba(struct w1_dev *w1, u8 vid, u16 sta_id, u8 tid, u8 role);
u8 w1_lookup_sta_id(struct w1_dev *w1, const u8 *mac);
int w1_ba_set_tx(struct w1_dev *w1, const u8 *mac, u8 tid, u16 ssn,
		 u16 buf_size);
bool w1_ba_get_tx(struct w1_dev *w1, const u8 *mac, u8 tid, u16 *ssn,
		  u16 *buf_size);
bool w1_ba_is_tx_active(struct w1_dev *w1, const u8 *mac, u8 tid);
void w1_ba_clear(struct w1_dev *w1, const u8 *mac, u8 tid);
void w1_ba_del_sta(struct w1_dev *w1, const u8 *mac);
void w1_ba_clear_all(struct w1_dev *w1);
void w1_add_sta_entry(struct w1_dev *w1, const u8 *mac, u16 aid);
void w1_del_sta_entry(struct w1_dev *w1, const u8 *mac);
void w1_clear_sta_table(struct w1_dev *w1);
int w1_set_beacon_buf(struct w1_dev *w1, u8 vid, const u8 *beacon, size_t len);
int w1_set_beacon_interval(struct w1_dev *w1, u8 vid, u16 interval);
int w1_set_sta_beacon(struct w1_dev *w1, u8 vid, u32 interval, bool wow);
int w1_set_beacon_miss(struct w1_dev *w1, u8 vid, u32 period_ms);
int w1_set_keep_alive(struct w1_dev *w1, u8 vid, const u8 *bssid, bool enable);
int w1_enable_beacon(struct w1_dev *w1, u8 vid, bool enable);
int w1_set_cam_mode(struct w1_dev *w1, u8 vid, u8 mode);
int w1_set_arp_agent(struct w1_dev *w1, u8 vid, bool enable, u32 ipv4,
		     const u8 *ipv6);
int w1_set_p2p_oppps(struct w1_dev *w1, u8 vid, u8 ctwin);
void w1_hal_init(void);
int w1_set_unicast_key(struct w1_dev *w1, u8 vid, u16 sta_id, u8 cipher,
		       u8 keyidx, const u8 key[32]);
int w1_set_multicast_key(struct w1_dev *w1, u8 vid, u8 cipher, u8 keyidx,
			 const u8 key[32], u8 key_len);
int w1_clear_sta_key(struct w1_dev *w1, u8 vid, u16 sta_id);
int w1_reset_mcast_key(struct w1_dev *w1, u8 vid);
int w1_reset_all_keys(struct w1_dev *w1, u8 vid);
u8 w1_cipher_to_encrypt_type(u32 cipher);
u16 w1_cipher_crypto_ext_len(u32 cipher);
int w1_install_key(struct w1_dev *w1, struct ieee80211_sta *sta,
		   struct ieee80211_key_conf *key);
void w1_remove_key(struct w1_dev *w1, struct ieee80211_key_conf *key);
void w1_remove_sta_keys(struct w1_dev *w1, const u8 *mac, u16 sta_id);
void w1_remove_all_keys(struct w1_dev *w1);
int w1_interface_enable(struct w1_dev *w1, u8 vid, bool enable);
int w1_set_power_save(struct w1_dev *w1, bool enable);
int w1_set_suspend(struct w1_dev *w1, bool enable, u8 mode, u32 filters);
int w1_add_wow_pattern(struct w1_dev *w1, u8 vid, u8 id, u8 offset,
		       const u8 *pattern, const u8 *mask, u8 len);
u32 w1_get_rw_ptr(struct w1_dev *w1, u8 vid);
void w1_set_preamble(struct w1_dev *w1, bool short_preamble);
void w1_set_slot_time(struct w1_dev *w1, u32 slot_us);
void w1_set_retry_limits(struct w1_dev *w1, u32 lretry, u32 sretry);
void w1_set_ac_param(struct w1_dev *w1, u8 vid, u8 ac, u8 aifsn,
		     u8 cwmin, u8 cwmax, u16 txop);
void w1_rf_restore_channel(struct w1_dev *w1, u16 channel, u8 bw);
void w1_dpd_memory_download(struct w1_dev *w1);
void w1_dpd_calibration(struct w1_dev *w1);
void w1_tx_error_recover(struct w1_dev *w1);
void w1_set_tx_lifetime(struct w1_dev *w1, u32 tu);
int w1_connect_channel(struct w1_dev *w1);
void w1_rf_init(struct w1_dev *w1);
int w1_set_coexist_en(struct w1_dev *w1, u8 enable);
void w1_set_mac_control_default(struct w1_dev *w1);

int w1_tx_init(struct w1_dev *w1);
void w1_tx_deinit(struct w1_dev *w1);
void w1_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *control,
	   struct sk_buff *skb);
void w1_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq);
void w1_tx_complete_irq(struct w1_dev *w1);
void w1_tx_complete_fetch(struct w1_dev *w1);
void w1_tx_complete_process(struct w1_dev *w1);
void w1_tx_drop_queue(struct w1_dev *w1);
void w1_tx_resume_sync(struct w1_dev *w1);

void w1_rx_init(struct w1_dev *w1);
void w1_rx_deinit(struct w1_dev *w1);
void w1_rx_irq(struct w1_dev *w1, unsigned int fw_ptr);
void w1_rx_copy_irq(struct w1_dev *w1, unsigned int fw_ptr);
void w1_rx_process(struct w1_dev *w1);
void w1_rx_flush(struct w1_dev *w1);

unsigned int w1_sdio_rx_align(unsigned int len);
int w1_irq_setup(struct w1_dev *w1);
void w1_irq_teardown(struct w1_dev *w1);

unsigned char w1_wake_fw_req(void);

#endif /* __W1_MAC80211_INTERNAL_H__ */
