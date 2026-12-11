/*
 * Amlogic Bluetooth Power Management
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 * Copyright (C) 2025 AML Bluetooth Project
 */

#ifndef __AML_BT_PM_H__
#define __AML_BT_PM_H__

#include <linux/device.h>

/* Power states */
enum aml_bt_power_state {
	AML_BT_POWER_OFF = 0,		/* Device powered off */
	AML_BT_POWER_SLEEP = 1,	/* Low power sleep mode */
	AML_BT_POWER_ACTIVE = 2,	/* Full operation */
};

/* Power state transitions */
#define AML_BT_PM_SLEEP_TIMEOUT		180000	/* 3 minutes */
#define AML_BT_PM_WAKEUP_TIME		50	    /* 50ms */

/**
 * aml_bt_pm_init - Initialize power management
 * @dev: AML Bluetooth device
 *
 * Sets up power management subsystem.
 * Returns: 0 on success, negative on error
 */
int aml_bt_pm_init(struct aml_bt_dev *dev);

/**
 * aml_bt_pm_cleanup - Cleanup power management
 * @dev: AML Bluetooth device
 */
void aml_bt_pm_cleanup(struct aml_bt_dev *dev);

/**
 * aml_bt_enter_sleep - Transition to sleep mode
 * @dev: AML Bluetooth device
 *
 * Saves state and enters low power mode.
 * Returns: 0 on success, negative on error
 */
int aml_bt_enter_sleep(struct aml_bt_dev *dev);

/**
 * aml_bt_exit_sleep - Transition from sleep mode
 * @dev: AML Bluetooth device
 *
 * Restores state from sleep mode.
 * Returns: 0 on success, negative on error
 */
int aml_bt_exit_sleep(struct aml_bt_dev *dev);

/**
 * aml_bt_set_power_state - Set device power state
 * @dev: AML Bluetooth device
 * @state: Target power state
 *
 * Transitions device to requested power state.
 * Returns: 0 on success, negative on error
 */
int aml_bt_set_power_state(struct aml_bt_dev *dev,
			   enum aml_bt_power_state state);

/**
 * aml_bt_get_power_state - Get current power state
 * @dev: AML Bluetooth device
 *
 * Returns: Current power state
 */
enum aml_bt_power_state aml_bt_get_power_state(struct aml_bt_dev *dev);

/**
 * aml_bt_wakeup_irq - Handle wakeup interrupt
 * @dev: AML Bluetooth device
 *
 * Called when device needs to wake up from sleep.
 * Returns: 0 on success, negative on error
 */
int aml_bt_wakeup_irq(struct aml_bt_dev *dev);

/**
 * aml_bt_suspend - System suspend callback
 * @dev: Device
 *
 * Linux PM framework suspend callback.
 * Returns: 0 on success, negative on error
 */
int aml_bt_suspend(struct device *dev);

/**
 * aml_bt_resume - System resume callback
 * @dev: Device
 *
 * Linux PM framework resume callback.
 * Returns: 0 on success, negative on error
 */
int aml_bt_resume(struct device *dev);

/**
 * aml_bt_runtime_suspend - Runtime PM suspend callback
 * @dev: Device
 *
 * Linux runtime PM suspend callback.
 * Returns: 0 on success, negative on error
 */
int aml_bt_runtime_suspend(struct device *dev);

/**
 * aml_bt_runtime_resume - Runtime PM resume callback
 * @dev: Device
 *
 * Linux runtime PM resume callback.
 * Returns: 0 on success, negative on error
 */
int aml_bt_runtime_resume(struct device *dev);

/**
 * aml_bt_pm_get_stats - Get power management statistics
 * @dev: AML Bluetooth device
 * @sleep_ms: Output time in sleep mode (ms)
 * @active_ms: Output time in active mode (ms)
 * @sleep_count: Output number of sleep transitions
 *
 * Returns: 0 on success
 */
int aml_bt_pm_get_stats(struct aml_bt_dev *dev, u64 *sleep_ms,
		        u64 *active_ms, u32 *sleep_count);

/**
 * aml_bt_pm_operations - Power management operations structure
 *
 * Used by PM subsystem to manage device power states.
 */
extern const struct dev_pm_ops aml_bt_pm_ops;

#endif /* __AML_BT_PM_H__ */
