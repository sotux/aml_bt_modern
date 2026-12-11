/*
 * Amlogic Bluetooth HCI Command Processing
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 * Copyright (C) 2025 AML Bluetooth Project
 */

#ifndef __AML_BT_HCI_H__
#define __AML_BT_HCI_H__

#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <net/bluetooth/hci.h>

/* Forward declarations */
struct aml_bt_dev;

/* Command queue structure */
struct aml_bt_cmd_queue {
	spinlock_t lock;
	struct list_head pending;	/* Pending command entries */
	struct list_head active;	/* Active awaiting response */
	struct timer_list timeout_timer;
	u16 max_commands;		/* Max concurrent commands */
	u16 num_pending;		/* Current pending count */
	u32 total_sent;			/* Statistics: total sent */
	u32 total_completed;		/* Statistics: total completed */
	u32 total_errors;		/* Statistics: total errors */
};

/* Command entry in queue */
struct aml_bt_cmd_entry {
	struct list_head list;
	struct hci_command_hdr *hdr;
	struct sk_buff *skb;
	u16 opcode;
	u8 flags;			/* Priority, etc */
	unsigned long deadline;		/* Timeout deadline */
	u8 retries;			/* Retry count */
	u8 max_retries;			/* Max retries allowed */
};

/* Command flags */
#define AML_BT_CMD_FLAG_URGENT		BIT(0)
#define AML_BT_CMD_FLAG_NO_RETRY	BIT(1)
#define AML_BT_CMD_FLAG_SYNC		BIT(2)

/* Timeout constants */
#define AML_BT_CMD_TIMEOUT_MS		3000	/* 3 seconds */
#define AML_BT_CMD_TIMEOUT_JIFFIES	msecs_to_jiffies(AML_BT_CMD_TIMEOUT_MS)

/* Maximum concurrent commands */
#define AML_BT_MAX_COMMANDS		10

/**
 * aml_bt_cmd_queue_init - Initialize HCI command queue
 * @dev: AML Bluetooth device
 *
 * Returns: 0 on success, negative on error
 */
int aml_bt_cmd_queue_init(struct aml_bt_dev *dev);

/**
 * aml_bt_cmd_queue_cleanup - Cleanup HCI command queue
 * @dev: AML Bluetooth device
 */
void aml_bt_cmd_queue_cleanup(struct aml_bt_dev *dev);

/**
 * aml_bt_cmd_send - Send HCI command
 * @dev: AML Bluetooth device
 * @skb: Command packet
 * @flags: Command flags (AML_BT_CMD_FLAG_*)
 *
 * Queues HCI command for transmission. Returns immediately,
 * command is sent asynchronously.
 *
 * Returns: 0 on success, negative on error
 */
int aml_bt_cmd_send(struct aml_bt_dev *dev, struct sk_buff *skb,
		    u8 flags);

/**
 * aml_bt_cmd_send_sync - Send HCI command synchronously
 * @dev: AML Bluetooth device
 * @skb: Command packet
 * @timeout_ms: Timeout in milliseconds
 *
 * Sends command and waits for completion/timeout.
 *
 * Returns: 0 on success, negative on error/timeout
 */
int aml_bt_cmd_send_sync(struct aml_bt_dev *dev, struct sk_buff *skb,
			 unsigned int timeout_ms);

/**
 * aml_bt_cmd_process_event - Process HCI event completing a command
 * @dev: AML Bluetooth device
 * @event_code: HCI event code
 * @skb: Event packet
 *
 * Matches event to pending command and handles completion.
 *
 * Returns: 0 if event matched command, negative if not matched
 */
int aml_bt_cmd_process_event(struct aml_bt_dev *dev, u8 event_code,
			      struct sk_buff *skb);

/**
 * aml_bt_cmd_get_status - Get command queue status
 * @dev: AML Bluetooth device
 * @pending: Output pending count
 * @active: Output active count
 *
 * Returns: 0 on success
 */
int aml_bt_cmd_get_status(struct aml_bt_dev *dev, u16 *pending,
			  u16 *active);

/**
 * aml_bt_cmd_timeout_check - Check for command timeouts
 * @dev: AML Bluetooth device
 *
 * Called periodically to detect and handle command timeouts.
 * Returns 0 on success.
 */
int aml_bt_cmd_timeout_check(struct aml_bt_dev *dev);

/**
 * aml_bt_cmd_cancel - Cancel pending command
 * @dev: AML Bluetooth device
 * @opcode: Command opcode to cancel
 *
 * Returns: 0 if found and cancelled, negative if not found
 */
int aml_bt_cmd_cancel(struct aml_bt_dev *dev, u16 opcode);

/**
 * aml_bt_cmd_cancel_all - Cancel all pending commands
 * @dev: AML Bluetooth device
 *
 * Cancels all queued commands and clears queues.
 */
void aml_bt_cmd_cancel_all(struct aml_bt_dev *dev);

/**
 * aml_bt_cmd_get_stats - Get command queue statistics
 * @dev: AML Bluetooth device
 * @sent: Output total sent
 * @completed: Output total completed
 * @errors: Output total errors
 *
 * Returns: 0 on success
 */
int aml_bt_cmd_get_stats(struct aml_bt_dev *dev, u32 *sent,
			 u32 *completed, u32 *errors);

#endif /* __AML_BT_HCI_H__ */
