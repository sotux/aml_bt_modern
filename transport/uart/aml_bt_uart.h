/*
 * Amlogic Bluetooth UART HCI transport
 *
 * On Amlogic combo modules attached through SDIO, the Bluetooth HCI is
 * carried over the host UART (H4).  The SDIO interface is only used for
 * power sequencing, firmware selection and coexistence.
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#ifndef __AML_BT_UART_H__
#define __AML_BT_UART_H__

#include "../core/aml_bt.h"

/**
 * aml_bt_uart_start - Start the UART HCI transport
 * @dev: AML Bluetooth device (used as parent and for configuration)
 *
 * Opens the BT UART, runs the vendor TCI firmware download sequence and
 * registers a H4 HCI device.
 *
 * Returns: 0 on success, negative error code on failure
 */
int aml_bt_uart_start(struct aml_bt_dev *dev);

/**
 * aml_bt_uart_stop - Stop the UART HCI transport
 *
 * Unregisters the HCI device, releases the tty line discipline and
 * frees the transport state.  Safe to call when not started.
 */
void aml_bt_uart_stop(void);

/**
 * aml_bt_uart_ready - Query transport state
 *
 * Returns: true when the UART HCI transport is initialized
 */
bool aml_bt_uart_ready(void);

#endif /* __AML_BT_UART_H__ */
