/*
 * Amlogic Bluetooth HCI Command Processing Implementation
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_core.h>

#include "aml_bt.h"
#include "aml_bt_hci.h"

#define pr_fmt(fmt) "aml_bt_hci: " fmt

static void aml_bt_cmd_timeout_handler(struct timer_list *t);

/**
 * aml_bt_cmd_queue_init - Initialize command queue
 */
int aml_bt_cmd_queue_init(struct aml_bt_dev *dev)
{
	struct aml_bt_cmd_queue *q;

	if (!dev)
		return -EINVAL;

	q = devm_kzalloc(dev->dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;

	spin_lock_init(&q->lock);
	INIT_LIST_HEAD(&q->pending);
	INIT_LIST_HEAD(&q->active);

	timer_setup(&q->timeout_timer, aml_bt_cmd_timeout_handler, 0);

	q->max_commands = AML_BT_MAX_COMMANDS;
	q->num_pending = 0;
	q->total_sent = 0;
	q->total_completed = 0;
	q->total_errors = 0;

	dev->cmd_queue = q;

	aml_bt_dbg(dev, "Command queue initialized (max: %u)\n",
		   q->max_commands);

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_queue_init);

/**
 * aml_bt_cmd_queue_cleanup - Cleanup command queue
 */
void aml_bt_cmd_queue_cleanup(struct aml_bt_dev *dev)
{
	struct aml_bt_cmd_queue *q;
	struct aml_bt_cmd_entry *entry, *tmp;

	if (!dev || !dev->cmd_queue)
		return;

	q = dev->cmd_queue;

	del_timer_sync(&q->timeout_timer);

	spin_lock_irq(&q->lock);

	list_for_each_entry_safe(entry, tmp, &q->pending, list) {
		list_del(&entry->list);
		kfree_skb(entry->skb);
		devm_kfree(dev->dev, entry);
	}

	list_for_each_entry_safe(entry, tmp, &q->active, list) {
		list_del(&entry->list);
		if (entry->skb)
			kfree_skb(entry->skb);
		devm_kfree(dev->dev, entry);
	}

	spin_unlock_irq(&q->lock);

	aml_bt_dbg(dev, "Command queue cleaned up\n");
}
EXPORT_SYMBOL(aml_bt_cmd_queue_cleanup);

/**
 * aml_bt_cmd_send - Send HCI command
 */
int aml_bt_cmd_send(struct aml_bt_dev *dev, struct sk_buff *skb, u8 flags)
{
	struct aml_bt_cmd_queue *q;
	struct aml_bt_cmd_entry *entry;
	struct hci_command_hdr *hdr;
	u16 opcode;
	int ret;

	if (!dev || !dev->cmd_queue || !skb)
		return -EINVAL;

	if (skb->len < HCI_COMMAND_HDR_SIZE)
		return -EINVAL;

	q = dev->cmd_queue;
	hdr = (struct hci_command_hdr *)skb->data;
	opcode = __le16_to_cpu(hdr->opcode);

	/* Allocate command entry */
	entry = devm_kzalloc(dev->dev, sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		kfree_skb(skb);
		return -ENOMEM;
	}

	entry->hdr = hdr;
	entry->skb = skb;
	entry->opcode = opcode;
	entry->flags = flags;
	entry->deadline = jiffies + AML_BT_CMD_TIMEOUT_JIFFIES;
	entry->retries = 0;
	entry->max_retries = (flags & AML_BT_CMD_FLAG_NO_RETRY) ? 0 : 3;

	spin_lock_irq(&q->lock);

	/* Check if we can send immediately */
	if (q->num_pending < q->max_commands &&
	    list_empty(&q->active)) {
		/* Send immediately */
		list_add_tail(&entry->list, &q->active);
		q->num_pending++;
		q->total_sent++;

		aml_bt_dbg(dev, "Sending HCI cmd opcode=0x%04x\n", opcode);

		spin_unlock_irq(&q->lock);

		/* Call transport layer */
		if (dev->hdev->send) {
			ret = dev->hdev->send(dev->hdev, skb);
			if (ret) {
				spin_lock_irq(&q->lock);
				list_del(&entry->list);
				q->num_pending--;
				q->total_errors++;
				spin_unlock_irq(&q->lock);
				devm_kfree(dev->dev, entry);
				return ret;
			}
			entry->skb = NULL;
		} else {
			aml_bt_err(dev, "No transport layer send function\n");
			spin_lock_irq(&q->lock);
			list_del(&entry->list);
			q->num_pending--;
			q->total_errors++;
			spin_unlock_irq(&q->lock);
			kfree_skb(skb);
			devm_kfree(dev->dev, entry);
			return -ENODEV;
		}

		/* Start timeout timer if not already running */
		if (!timer_pending(&q->timeout_timer))
			mod_timer(&q->timeout_timer, jiffies +
				  AML_BT_CMD_TIMEOUT_JIFFIES);

		return 0;
	}

	/* Queue for later */
	list_add_tail(&entry->list, &q->pending);
	q->num_pending++;

	aml_bt_dbg(dev, "Queued HCI cmd opcode=0x%04x (pending: %u)\n",
		   opcode, q->num_pending);

	spin_unlock_irq(&q->lock);

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_send);

/**
 * aml_bt_cmd_send_sync - Send command synchronously
 */
int aml_bt_cmd_send_sync(struct aml_bt_dev *dev, struct sk_buff *skb,
			 unsigned int timeout_ms)
{
	int ret;
	unsigned long timeout;

	if (!dev || !skb)
		return -EINVAL;

	/* Initialize completion */
	init_completion(&dev->cmd_complete);

	/* Send command */
	ret = aml_bt_cmd_send(dev, skb, AML_BT_CMD_FLAG_SYNC);
	if (ret)
		return ret;

	/* Wait for completion */
	timeout = msecs_to_jiffies(timeout_ms);
	if (!wait_for_completion_timeout(&dev->cmd_complete, timeout)) {
		aml_bt_warn(dev, "Command timeout (timeout: %ums)\n",
			    timeout_ms);
		return -ETIMEDOUT;
	}

	return dev->cmd_result;
}
EXPORT_SYMBOL(aml_bt_cmd_send_sync);

/**
 * aml_bt_cmd_process_event - Process HCI event
 */
int aml_bt_cmd_process_event(struct aml_bt_dev *dev, u8 event_code,
			      struct sk_buff *skb)
{
	struct aml_bt_cmd_queue *q;
	struct aml_bt_cmd_entry *entry, *tmp;
	struct hci_ev_cmd_complete *cc;
	u16 opcode;
	int found = 0;

	if (!dev || !dev->cmd_queue || !skb)
		return -EINVAL;

	/* Only handle command complete events */
	if (event_code != HCI_EV_CMD_COMPLETE)
		return -ENOTSUPP;

	if (skb->len < sizeof(*cc))
		return -EINVAL;

	q = dev->cmd_queue;
	cc = (struct hci_ev_cmd_complete *)skb->data;
	opcode = __le16_to_cpu(cc->opcode);

	spin_lock_irq(&q->lock);

	/* Find matching command */
	list_for_each_entry_safe(entry, tmp, &q->active, list) {
		if (entry->opcode == opcode) {
			list_del(&entry->list);
			q->num_pending--;
			q->total_completed++;

			aml_bt_dbg(dev,
				   "Command completed opcode=0x%04x\n",
				   opcode);

			/* Complete sync command if applicable */
			if (entry->flags & AML_BT_CMD_FLAG_SYNC) {
				dev->cmd_result = 0;
				complete(&dev->cmd_complete);
			}

			kfree_skb(entry->skb);
			devm_kfree(dev->dev, entry);
			found = 1;

			break;
		}
	}

	spin_unlock_irq(&q->lock);

	if (!found) {
		aml_bt_dbg(dev,
			   "Event for unmatched command opcode=0x%04x\n",
			   opcode);
		return -ENOENT;
	}

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_process_event);

/**
 * aml_bt_cmd_get_status - Get queue status
 */
int aml_bt_cmd_get_status(struct aml_bt_dev *dev, u16 *pending,
			  u16 *active)
{
	struct aml_bt_cmd_queue *q;

	if (!dev || !dev->cmd_queue)
		return -EINVAL;

	q = dev->cmd_queue;

	spin_lock_irq(&q->lock);
	*pending = q->num_pending;
	*active = list_empty(&q->active) ? 0 : 1;
	spin_unlock_irq(&q->lock);

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_get_status);

/**
 * aml_bt_cmd_timeout_handler - Timeout handler
 */
static void aml_bt_cmd_timeout_handler(struct timer_list *t)
{
	struct aml_bt_cmd_queue *q = from_timer(q, t, timeout_timer);
	struct aml_bt_cmd_entry *entry, *tmp;
	struct aml_bt_dev *dev;

	/* Get device from queue (would need back pointer in real impl) */
	/* For now, just handle timeouts */

	spin_lock_irq(&q->lock);

	list_for_each_entry_safe(entry, tmp, &q->active, list) {
		if (time_after(jiffies, entry->deadline)) {
			q->total_errors++;

			if (entry->retries < entry->max_retries) {
				entry->retries++;
				entry->deadline = jiffies +
					AML_BT_CMD_TIMEOUT_JIFFIES;

				pr_warn("Command opcode=0x%04x timeout, retrying (attempt %u/%u)\n",
					entry->opcode, entry->retries + 1,
					entry->max_retries + 1);
			} else {
				pr_err("Command opcode=0x%04x timeout, giving up\n",
				       entry->opcode);

				list_del(&entry->list);
				q->num_pending--;

				kfree_skb(entry->skb);
				devm_kfree(NULL, entry);
			}
		}
	}

	spin_unlock_irq(&q->lock);

	/* Reschedule timer if still have active commands */
	if (!list_empty(&q->active))
		mod_timer(&q->timeout_timer,
			  jiffies + AML_BT_CMD_TIMEOUT_JIFFIES);
}

/**
 * aml_bt_cmd_timeout_check - Check for timeouts
 */
int aml_bt_cmd_timeout_check(struct aml_bt_dev *dev)
{
	if (!dev || !dev->cmd_queue)
		return -EINVAL;

	aml_bt_cmd_timeout_handler(&dev->cmd_queue->timeout_timer);

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_timeout_check);

/**
 * aml_bt_cmd_cancel - Cancel command by opcode
 */
int aml_bt_cmd_cancel(struct aml_bt_dev *dev, u16 opcode)
{
	struct aml_bt_cmd_queue *q;
	struct aml_bt_cmd_entry *entry, *tmp;

	if (!dev || !dev->cmd_queue)
		return -EINVAL;

	q = dev->cmd_queue;

	spin_lock_irq(&q->lock);

	list_for_each_entry_safe(entry, tmp, &q->pending, list) {
		if (entry->opcode == opcode) {
			list_del(&entry->list);
			q->num_pending--;
			kfree_skb(entry->skb);
			devm_kfree(dev->dev, entry);

			spin_unlock_irq(&q->lock);
			return 0;
		}
	}

	list_for_each_entry_safe(entry, tmp, &q->active, list) {
		if (entry->opcode == opcode) {
			list_del(&entry->list);
			q->num_pending--;
			kfree_skb(entry->skb);
			devm_kfree(dev->dev, entry);

			spin_unlock_irq(&q->lock);
			return 0;
		}
	}

	spin_unlock_irq(&q->lock);
	return -ENOENT;
}
EXPORT_SYMBOL(aml_bt_cmd_cancel);

/**
 * aml_bt_cmd_cancel_all - Cancel all pending commands
 */
void aml_bt_cmd_cancel_all(struct aml_bt_dev *dev)
{
	struct aml_bt_cmd_queue *q;
	struct aml_bt_cmd_entry *entry, *tmp;

	if (!dev || !dev->cmd_queue)
		return;

	q = dev->cmd_queue;

	spin_lock_irq(&q->lock);

	list_for_each_entry_safe(entry, tmp, &q->pending, list) {
		list_del(&entry->list);
		q->num_pending--;
		kfree_skb(entry->skb);
		devm_kfree(dev->dev, entry);
	}

	list_for_each_entry_safe(entry, tmp, &q->active, list) {
		list_del(&entry->list);
		q->num_pending--;
		kfree_skb(entry->skb);
		devm_kfree(dev->dev, entry);
	}

	q->num_pending = 0;

	spin_unlock_irq(&q->lock);

	aml_bt_dbg(dev, "All commands cancelled\n");
}
EXPORT_SYMBOL(aml_bt_cmd_cancel_all);

/**
 * aml_bt_cmd_get_stats - Get queue statistics
 */
int aml_bt_cmd_get_stats(struct aml_bt_dev *dev, u32 *sent,
			 u32 *completed, u32 *errors)
{
	struct aml_bt_cmd_queue *q;

	if (!dev || !dev->cmd_queue)
		return -EINVAL;

	q = dev->cmd_queue;

	spin_lock_irq(&q->lock);
	*sent = q->total_sent;
	*completed = q->total_completed;
	*errors = q->total_errors;
	spin_unlock_irq(&q->lock);

	return 0;
}
EXPORT_SYMBOL(aml_bt_cmd_get_stats);

MODULE_DESCRIPTION("Amlogic Bluetooth HCI Command Processing");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
