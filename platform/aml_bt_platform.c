// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic Bluetooth Modern Driver - Platform Abstraction Layer
 * 
 * This module provides platform-independent abstraction for Bluetooth
 * device initialization, configuration, and power management across
 * different Amlogic SoC platforms (W1, W2, W2L).
 *
 * Copyright (C) 2024 Amlogic, Inc.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/interrupt.h>
#include <linux/spinlock.h>
#include <linux/pm.h>

#include "aml_bt_platform.h"

MODULE_AUTHOR("Copilot SDK");
MODULE_DESCRIPTION("Amlogic Bluetooth Platform Abstraction Layer");
MODULE_LICENSE("GPL v2");

/**
 * Platform name mapping
 */
static const char *platform_names[] = {
    "unknown",
    "W1",
    "W2",
    "W2L",
    "W1U"
};

/**
 * aml_bt_platform_name - Get platform type name
 * @type: Platform type enum
 *
 * Returns: Pointer to platform name string
 */
const char *aml_bt_platform_name(enum aml_bt_platform_type type)
{
    if (type >= ARRAY_SIZE(platform_names))
        return "unknown";
    return platform_names[type];
}
EXPORT_SYMBOL_GPL(aml_bt_platform_name);

/**
 * aml_bt_platform_detect_type - Detect platform type from device tree
 * @pdev: Platform device
 *
 * Analyzes device-tree properties to determine which Amlogic platform
 * (W1/W1U/W2/W2L) this device is running on.
 *
 * Returns: Platform type enum value, or error code
 */
int aml_bt_platform_detect_type(struct platform_device *pdev)
{
    struct device_node *np = pdev->dev.of_node;
    const char *platform_str = NULL;
    u32 hw_rev = 0;

    if (!np) {
        dev_warn(&pdev->dev, "No device tree node found\n");
        return -ENODEV;
    }

    /* First, check for explicit platform designation in device tree */
    if (of_property_read_string(np, "aml,platform", &platform_str) == 0) {
        if (strcmp(platform_str, "w1") == 0)
            return AML_BT_PLATFORM_W1;
        if (strcmp(platform_str, "w1u") == 0)
            return AML_BT_PLATFORM_W1U;
        if (strcmp(platform_str, "w2") == 0)
            return AML_BT_PLATFORM_W2;
        if (strcmp(platform_str, "w2l") == 0)
            return AML_BT_PLATFORM_W2L;
    }

    /* Fall back to hardware revision detection */
    if (of_property_read_u32(np, "aml,hw-rev", &hw_rev) == 0) {
        if (hw_rev >= 0x30)
            return AML_BT_PLATFORM_W2L;
        if (hw_rev >= 0x20)
            return AML_BT_PLATFORM_W2;
        if (hw_rev >= 0x10)
            return AML_BT_PLATFORM_W1;
    }

    /* Default to W2 as most common platform */
    dev_info(&pdev->dev, "Defaulting to W2 platform\n");
    return AML_BT_PLATFORM_W2;
}
EXPORT_SYMBOL_GPL(aml_bt_platform_detect_type);

/**
 * aml_bt_platform_get_config - Get platform-specific configuration
 * @pdev: Platform device
 * @cfg: Configuration structure to fill
 *
 * Reads platform configuration from device tree.  This function maps
 * device-tree properties to the platform configuration structure for use
 * by the core driver; MMIO resources are recorded for diagnostics only.
 *
 * Returns: 0 on success, negative error code on failure
 */
int aml_bt_platform_get_config(struct platform_device *pdev,
                               struct aml_bt_platform_config *cfg)
{
    struct device_node *np = pdev->dev.of_node;
    struct resource *res = NULL;
    int ret = 0;

    if (!cfg) {
        dev_err(&pdev->dev, "Invalid configuration pointer\n");
        return -EINVAL;
    }

    /* Initialize config structure */
    memset(cfg, 0, sizeof(*cfg));

    /* Detect platform type */
    ret = aml_bt_platform_detect_type(pdev);
    if (ret < 0) {
        dev_err(&pdev->dev, "Failed to detect platform type: %d\n", ret);
        return ret;
    }
    cfg->type = (enum aml_bt_platform_type)ret;

    /*
     * BT PMU/AON registers live in the transport address space (SDIO/USB/
     * PCIe); do not ioremap platform resources here.  Keep only the
     * physical address for diagnostics.
     */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (res) {
        cfg->reg_phys = res->start;
        cfg->reg_base = NULL;
        dev_warn(&pdev->dev,
                 "Ignoring platform MMIO resource; use transport register access\n");
    }

    /* Get interrupt number */
    cfg->irq = platform_get_irq(pdev, 0);
    if (cfg->irq < 0) {
        dev_warn(&pdev->dev, "No interrupt configured\n");
        cfg->irq = 0;
    }

    /* Get platform features from device tree */
    of_property_read_u32(np, "aml,features", &cfg->features);

    /* Get expected firmware version */
    of_property_read_u32(np, "aml,fw-version", &cfg->fw_version);

    dev_info(&pdev->dev, "Platform config: type=%s, irq=%d, features=0x%x\n",
             aml_bt_platform_name(cfg->type), cfg->irq, cfg->features);

    return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_platform_get_config);

/**
 * aml_bt_platform_init - Initialize platform abstraction layer
 *
 * This function is called when the module is loaded. It performs
 * platform-specific initialization if needed.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int __init aml_bt_platform_init(void)
{
    pr_info("Amlogic Bluetooth Platform Layer v1.0 loaded\n");
    return 0;
}

/**
 * aml_bt_platform_exit - Clean up platform abstraction layer
 *
 * This function is called when the module is unloaded. It performs
 * cleanup and resource release.
 */
static void __exit aml_bt_platform_exit(void)
{
    pr_info("Amlogic Bluetooth Platform Layer unloaded\n");
}

module_init(aml_bt_platform_init);
module_exit(aml_bt_platform_exit);
