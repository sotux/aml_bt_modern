/*
 * Amlogic Bluetooth Data Packet Processing
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 * Copyright (C) 2025 AML Bluetooth Project
 */

#ifndef __AML_BT_DATA_H__
#define __AML_BT_DATA_H__

#include <linux/list.h>
#include <linux/spinlock.h>
#include <net/bluetooth/hci.h>

/* Forward declarations */
struct aml_bt_dev;

/* ACL Channel Information */
struct aml_bt_acl_chan {
	struct list_head list;		/* List node */
	u16 handle;
	u16 tx_mtu;
	u16 rx_mtu;
	spinlock_t lock;

	struct {
		u32 tx_pkts;
		u32 rx_pkts;
		u32 tx_bytes;
		u32 rx_bytes;
		u32 tx_errors;
		u32 rx_errors;
	} stats;
};

/* SCO Channel Information */
struct aml_bt_sco_chan {
	u16 handle;
	u8 air_coding;			/* u-law, a-law, linear */
	u16 frame_size;
	spinlock_t lock;

	struct {
		u32 rx_frames;
		u32 tx_frames;
		u32 rx_errors;
		u32 rx_bad_frames;
	} stats;
};

/* Data packet types */
enum aml_bt_data_type {
	AML_BT_DATA_ACL = HCI_ACLDATA_PKT,
	AML_BT_DATA_SCO = HCI_SCODATA_PKT,
	AML_BT_DATA_LE = 0x03,  /* LE Data */
};

/* Audio coding formats */
#define AML_BT_AUDIO_ULAW		0x00
#define AML_BT_AUDIO_ALAW		0x01
#define AML_BT_AUDIO_LINEAR		0x02

/**
 * aml_bt_data_chan_add - Add ACL channel
 * @dev: AML Bluetooth device
 * @handle: Connection handle
 * @tx_mtu: TX MTU
 * @rx_mtu: RX MTU
 *
 * Returns: 0 on success, negative on error
 */
int aml_bt_data_chan_add(struct aml_bt_dev *dev, u16 handle,
			 u16 tx_mtu, u16 rx_mtu);

/**
 * aml_bt_data_chan_remove - Remove ACL channel
 * @dev: AML Bluetooth device
 * @handle: Connection handle
 *
 * Returns: 0 on success, negative if not found
 */
int aml_bt_data_chan_remove(struct aml_bt_dev *dev, u16 handle);

/**
 * aml_bt_data_send_acl - Send ACL data
 * @dev: AML Bluetooth device
 * @skb: ACL data packet
 *
 * Handles fragmentation and transmission of ACL data.
 * Returns: 0 on success, negative on error
 */
int aml_bt_data_send_acl(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_data_recv_acl - Receive ACL data
 * @dev: AML Bluetooth device
 * @skb: Received ACL packet
 *
 * Handles reassembly and processing of received ACL data.
 * Returns: 0 on success, negative on error
 */
int aml_bt_data_recv_acl(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_data_send_sco - Send SCO audio frame
 * @dev: AML Bluetooth device
 * @skb: SCO data packet
 *
 * Real-time audio frame transmission.
 * Returns: 0 on success, negative on error
 */
int aml_bt_data_send_sco(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_data_recv_sco - Receive SCO audio frame
 * @dev: AML Bluetooth device
 * @skb: Received SCO packet
 *
 * Real-time audio frame reception with bad frame handling.
 * Returns: 0 on success, negative on error
 */
int aml_bt_data_recv_sco(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_data_get_chan_stats - Get channel statistics
 * @dev: AML Bluetooth device
 * @handle: Connection handle
 * @tx_pkts: Output TX packets
 * @rx_pkts: Output RX packets
 * @tx_bytes: Output TX bytes
 * @rx_bytes: Output RX bytes
 *
 * Returns: 0 on success, negative if channel not found
 */
int aml_bt_data_get_chan_stats(struct aml_bt_dev *dev, u16 handle,
			       u32 *tx_pkts, u32 *rx_pkts,
			       u32 *tx_bytes, u32 *rx_bytes);

/**
 * aml_bt_data_clear_stats - Clear channel statistics
 * @dev: AML Bluetooth device
 * @handle: Connection handle (0 for all)
 *
 * Returns: 0 on success
 */
int aml_bt_data_clear_stats(struct aml_bt_dev *dev, u16 handle);

/**
 * aml_bt_data_cleanup - Cleanup all data channels
 * @dev: AML Bluetooth device
 */
void aml_bt_data_cleanup(struct aml_bt_dev *dev);

#endif /* __AML_BT_DATA_H__ */
