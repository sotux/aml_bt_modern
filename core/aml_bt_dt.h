/*
 * Amlogic Bluetooth Device Tree Support
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 * Copyright (C) 2025 AML Bluetooth Project
 */

#ifndef __AML_BT_DT_H__
#define __AML_BT_DT_H__

#include <linux/device.h>
#include <linux/of.h>

/* Device tree property constants */
#define AML_BT_DT_PROP_PLATFORM		"aml,platform"
#define AML_BT_DT_PROP_FIRMWARE		"aml,firmware"
#define AML_BT_DT_PROP_CLK_RATE		"aml,clk-rate"
#define AML_BT_DT_PROP_POWER_DOMAIN	"aml,power-domain"

/* Legacy compatible property support for backward compatibility with CoreELEC */
#define AML_BT_DT_COMPAT_LEGACY_SPACE	"amlogic, aml-bt"
#define AML_BT_DT_COMPAT_LEGACY_NOSPACE	"amlogic,aml-bt"
/* Legacy properties default to W1 platform for backward compatibility */

/* Platform type strings */
#define AML_BT_PLATFORM_W1		"w1"
#define AML_BT_PLATFORM_W1U		"w1u"
#define AML_BT_PLATFORM_W2		"w2"
#define AML_BT_PLATFORM_W2L		"w2l"

/* Clock names */
#define AML_BT_CLK_CORE			"core"
#define AML_BT_CLK_PERI			"peripheral"

/**
 * aml_bt_parse_dt - Parse device tree properties
 * @node: Device tree node
 * @dev: AML Bluetooth device
 *
 * Parses DT properties and configures device accordingly:
 * - Platform type (W1/W2/W2L)
 * - Clock names and frequencies
 * - GPIO pins (reset, enable)
 * - Firmware filename
 * - Interrupt configuration
 * - Power domains
 *
 * Returns: 0 on success, negative on error
 */
int aml_bt_parse_dt(struct device_node *node, struct aml_bt_dev *dev);

/**
 * aml_bt_get_irq - Get interrupt number from DT
 * @node: Device tree node
 * @dev: AML Bluetooth device
 *
 * Returns: IRQ number on success, negative on error
 */
int aml_bt_get_irq(struct device_node *node, struct aml_bt_dev *dev);

/**
 * aml_bt_get_gpio - Get GPIO descriptor from DT
 * @dev: Device
 * @name: GPIO property name
 *
 * Returns: GPIO descriptor on success, error pointer on error
 */
struct gpio_desc *aml_bt_get_gpio(struct device *dev, const char *name);

/**
 * aml_bt_get_clk - Get clock handle from DT
 * @dev: Device
 * @name: Clock name
 *
 * Returns: Clock handle on success, error pointer on error
 */
struct clk *aml_bt_get_clk(struct device *dev, const char *name);

/**
 * aml_bt_get_platform_type - Get platform type from DT
 * @node: Device tree node
 *
 * Returns: Platform type (AML_BT_W1/W2/W2L), negative on error
 */
int aml_bt_get_platform_type(struct device_node *node);

/**
 * aml_bt_get_firmware_name - Get firmware filename from DT
 * @node: Device tree node
 * @name: Output buffer for firmware name
 * @size: Size of output buffer
 *
 * Returns: 0 on success, negative if not found (use default)
 */
int aml_bt_get_firmware_name(struct device_node *node, char *name,
			     size_t size);

/**
 * aml_bt_get_clk_rate - Get clock rate from DT
 * @node: Device tree node
 *
 * Returns: Clock rate in Hz, default on error
 */
unsigned long aml_bt_get_clk_rate(struct device_node *node);

/**
 * aml_bt_of_match_table - Device tree match table
 *
 * Compatible strings:
 * - "aml,w1-bt"
 * - "aml,w2-bt"
 * - "aml,w2l-bt"
 */
extern const struct of_device_id aml_bt_of_match_table[];

#endif /* __AML_BT_DT_H__ */
