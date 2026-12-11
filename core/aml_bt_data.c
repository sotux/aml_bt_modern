/*
 * Amlogic Bluetooth Data Packet Processing Implementation
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_core.h>

#include "aml_bt.h"
#include "aml_bt_data.h"

#define pr_fmt(fmt) "aml_bt_data: " fmt

/* Data channel management */
static DEFINE_SPINLOCK(acl_channels_lock);
static LIST_HEAD(acl_channels_list);

/**
 * aml_bt_data_chan_add - Add ACL channel
 */
int aml_bt_data_chan_add(struct aml_bt_dev *dev, u16 handle,
			 u16 tx_mtu, u16 rx_mtu)
{
	struct aml_bt_acl_chan *chan;

	if (!dev)
		return -EINVAL;

	chan = devm_kzalloc(dev->dev, sizeof(*chan), GFP_KERNEL);
	if (!chan)
		return -ENOMEM;

	chan->handle = handle;
	chan->tx_mtu = tx_mtu ? tx_mtu : AML_BT_MAX_ACL_TX;
	chan->rx_mtu = rx_mtu ? rx_mtu : AML_BT_MAX_ACL_RX;
	spin_lock_init(&chan->lock);

	memset(&chan->stats, 0, sizeof(chan->stats));

	/* Store in device */
	spin_lock_irq(&acl_channels_lock);
	list_add(&chan->list, &acl_channels_list);
	spin_unlock_irq(&acl_channels_lock);

	aml_bt_dbg(dev,
		   "Added ACL channel handle=0x%04x tx_mtu=%u rx_mtu=%u\n",
		   handle, chan->tx_mtu, chan->rx_mtu);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_chan_add);

/**
 * aml_bt_data_chan_remove - Remove ACL channel
 */
int aml_bt_data_chan_remove(struct aml_bt_dev *dev, u16 handle)
{
	struct aml_bt_acl_chan *chan, *tmp;

	if (!dev)
		return -EINVAL;

	spin_lock_irq(&acl_channels_lock);

	list_for_each_entry_safe(chan, tmp, &acl_channels_list, list) {
		if (chan->handle == handle) {
			list_del(&chan->list);
			spin_unlock_irq(&acl_channels_lock);

			aml_bt_dbg(dev, "Removed ACL channel handle=0x%04x\n",
				   handle);

			return 0;
		}
	}

	spin_unlock_irq(&acl_channels_lock);
	return -ENOENT;
}
EXPORT_SYMBOL(aml_bt_data_chan_remove);

/**
 * aml_bt_data_send_acl - Send ACL data
 */
int aml_bt_data_send_acl(struct aml_bt_dev *dev, struct sk_buff *skb)
{
	struct hci_acl_hdr *hdr;
	u16 handle;

	if (!dev || !skb)
		return -EINVAL;

	if (skb->len < HCI_ACL_HDR_SIZE)
		return -EINVAL;

	hdr = (struct hci_acl_hdr *)skb->data;
	handle = __le16_to_cpu(hdr->handle);

	aml_bt_dbg(dev,
		   "Sending ACL data handle=0x%04x len=%u\n",
		   handle, skb->len);

	/* Queue for transmission */
	skb_queue_tail(&dev->tx_queue, skb);

	/* Trigger TX worker */
	if (dev->workqueue)
		queue_work(dev->workqueue, &dev->tx_work);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_send_acl);

/**
 * aml_bt_data_recv_acl - Receive ACL data
 */
int aml_bt_data_recv_acl(struct aml_bt_dev *dev, struct sk_buff *skb)
{
	struct hci_acl_hdr *hdr;
	u16 handle;
	struct aml_bt_acl_chan *chan;

	if (!dev || !skb)
		return -EINVAL;

	if (skb->len < HCI_ACL_HDR_SIZE)
		return -EINVAL;

	hdr = (struct hci_acl_hdr *)skb->data;
	handle = __le16_to_cpu(hdr->handle) & 0x0FFF;

	aml_bt_dbg(dev, "Received ACL data handle=0x%04x len=%u\n",
		   handle, skb->len);

	/* Update channel statistics */
	spin_lock_irq(&acl_channels_lock);
	list_for_each_entry(chan, &acl_channels_list, list) {
		if (chan->handle == handle) {
			spin_lock(&chan->lock);
			chan->stats.rx_pkts++;
			chan->stats.rx_bytes += skb->len;
			spin_unlock(&chan->lock);
			break;
		}
	}
	spin_unlock_irq(&acl_channels_lock);

	/* Send to HCI layer */
	hci_recv_frame(dev->hdev, skb);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_recv_acl);

/**
 * aml_bt_data_send_sco - Send SCO audio frame
 */
int aml_bt_data_send_sco(struct aml_bt_dev *dev, struct sk_buff *skb)
{
	struct hci_sco_hdr *hdr;
	u16 handle;

	if (!dev || !skb)
		return -EINVAL;

	if (skb->len < HCI_SCO_HDR_SIZE)
		return -EINVAL;

	hdr = (struct hci_sco_hdr *)skb->data;
	handle = __le16_to_cpu(hdr->handle);

	aml_bt_dbg(dev,
		   "Sending SCO data handle=0x%04x len=%u\n",
		   handle, skb->len);

	/* Real-time transmission - queue with high priority */
	skb_queue_head(&dev->tx_queue, skb);

	/* Trigger TX worker */
	if (dev->workqueue)
		queue_work(dev->workqueue, &dev->tx_work);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_send_sco);

/**
 * aml_bt_data_recv_sco - Receive SCO audio frame
 */
int aml_bt_data_recv_sco(struct aml_bt_dev *dev, struct sk_buff *skb)
{
	struct hci_sco_hdr *hdr;
	u16 handle;
	u8 status;

	if (!dev || !skb)
		return -EINVAL;

	if (skb->len < HCI_SCO_HDR_SIZE)
		return -EINVAL;

	hdr = (struct hci_sco_hdr *)skb->data;
	handle = __le16_to_cpu(hdr->handle) & 0x0FFF;
	status = hdr->status;

	if (status) {
		aml_bt_warn(dev,
			    "SCO frame error handle=0x%04x status=0x%02x\n",
			    handle, status);
	}

	aml_bt_dbg(dev, "Received SCO data handle=0x%04x len=%u\n",
		   handle, skb->len);

	/* Send to HCI layer */
	hci_recv_frame(dev->hdev, skb);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_recv_sco);

/**
 * aml_bt_data_get_chan_stats - Get channel statistics
 */
int aml_bt_data_get_chan_stats(struct aml_bt_dev *dev, u16 handle,
			       u32 *tx_pkts, u32 *rx_pkts,
			       u32 *tx_bytes, u32 *rx_bytes)
{
	struct aml_bt_acl_chan *chan;

	if (!dev || !tx_pkts || !rx_pkts || !tx_bytes || !rx_bytes)
		return -EINVAL;

	spin_lock_irq(&acl_channels_lock);

	list_for_each_entry(chan, &acl_channels_list, list) {
		if (chan->handle == handle) {
			spin_lock(&chan->lock);
			*tx_pkts = chan->stats.tx_pkts;
			*rx_pkts = chan->stats.rx_pkts;
			*tx_bytes = chan->stats.tx_bytes;
			*rx_bytes = chan->stats.rx_bytes;
			spin_unlock(&chan->lock);

			spin_unlock_irq(&acl_channels_lock);
			return 0;
		}
	}

	spin_unlock_irq(&acl_channels_lock);
	return -ENOENT;
}
EXPORT_SYMBOL(aml_bt_data_get_chan_stats);

/**
 * aml_bt_data_clear_stats - Clear channel statistics
 */
int aml_bt_data_clear_stats(struct aml_bt_dev *dev, u16 handle)
{
	struct aml_bt_acl_chan *chan;

	if (!dev)
		return -EINVAL;

	spin_lock_irq(&acl_channels_lock);

	list_for_each_entry(chan, &acl_channels_list, list) {
		if (handle == 0 || chan->handle == handle) {
			spin_lock(&chan->lock);
			memset(&chan->stats, 0, sizeof(chan->stats));
			spin_unlock(&chan->lock);

			if (handle != 0)
				break;
		}
	}

	spin_unlock_irq(&acl_channels_lock);

	aml_bt_dbg(dev, "Statistics cleared handle=0x%04x\n", handle);

	return 0;
}
EXPORT_SYMBOL(aml_bt_data_clear_stats);

/**
 * aml_bt_data_cleanup - Cleanup all data channels
 */
void aml_bt_data_cleanup(struct aml_bt_dev *dev)
{
	struct aml_bt_acl_chan *chan, *tmp;

	if (!dev)
		return;

	spin_lock_irq(&acl_channels_lock);

	list_for_each_entry_safe(chan, tmp, &acl_channels_list, list) {
		list_del(&chan->list);
	}

	spin_unlock_irq(&acl_channels_lock);

	aml_bt_dbg(dev, "Data channels cleaned up\n");
}
EXPORT_SYMBOL(aml_bt_data_cleanup);

MODULE_DESCRIPTION("Amlogic Bluetooth Data Packet Processing");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
