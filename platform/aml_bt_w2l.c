/*
 * Amlogic Bluetooth W2L Platform Driver
 *
 * Copyright (C) 2026 AML Bluetooth Team
 * Licensed under the GPL v2
 *
 * This driver owns only the optional "bififo" clock and logs the platform
 * transport mode.  Combo-chip W2L PMU/AON registers are transport-owned
 * (USB/SDIO/PCIe) and must not be mapped as SoC MMIO here.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/slab.h>

struct aml_bt_w2l_device {
    struct platform_device *pdev;
    struct clk *clk;
};

static int aml_bt_w2l_init_clock(struct aml_bt_w2l_device *dev)
{
    int ret;

    dev->clk = clk_get(&dev->pdev->dev, "bififo");
    if (IS_ERR(dev->clk)) {
        ret = PTR_ERR(dev->clk);
        dev->clk = NULL;
        dev_err(&dev->pdev->dev, "Failed to get bluetooth clock\n");
        return ret;
    }

    ret = clk_prepare_enable(dev->clk);
    if (ret) {
        dev_err(&dev->pdev->dev, "Failed to enable clock: %d\n", ret);
        clk_put(dev->clk);
        dev->clk = NULL;
        return ret;
    }

    dev_dbg(&dev->pdev->dev, "Clock initialized: %lu Hz\n",
            clk_get_rate(dev->clk));
    return 0;
}

static int aml_bt_w2l_probe(struct platform_device *pdev)
{
    struct aml_bt_w2l_device *dev;
    int ret;

    dev_info(&pdev->dev, "Probing Amlogic Bluetooth W2L platform\n");

    dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->pdev = pdev;
    platform_set_drvdata(pdev, dev);

    /*
     * Register access is transport-owned (USB/SDIO/PCIe).  Mapping a
     * platform MMIO resource here would touch unrelated SoC registers.
     */
    if (platform_get_resource(pdev, IORESOURCE_MEM, 0))
        dev_warn(&pdev->dev,
                 "Ignoring platform MMIO resource; use transport register access\n");
    else
        dev_info(&pdev->dev, "SDIO/USB/PCIe transport mode\n");

    ret = aml_bt_w2l_init_clock(dev);
    if (ret)
        return ret;

    dev_info(&pdev->dev, "W2L platform probe successful\n");
    return 0;
}

static int aml_bt_w2l_remove(struct platform_device *pdev)
{
    struct aml_bt_w2l_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_info(&pdev->dev, "Removing Amlogic Bluetooth W2L platform\n");

    if (dev->clk) {
        clk_disable_unprepare(dev->clk);
        clk_put(dev->clk);
    }

    platform_set_drvdata(pdev, NULL);
    dev_info(&pdev->dev, "W2L platform removed\n");
    return 0;
}

static const struct of_device_id aml_bt_w2l_match[] = {
    { .compatible = "amlogic,meson-bt-w2l", },
    { .compatible = "amlogic,aml-t962-enhanced", },
    {},
};
MODULE_DEVICE_TABLE(of, aml_bt_w2l_match);

static struct platform_driver aml_bt_w2l_driver = {
    .probe = aml_bt_w2l_probe,
    .remove = aml_bt_w2l_remove,
    .driver = {
        .name = "aml_bt_w2l",
        .of_match_table = aml_bt_w2l_match,
    },
};

module_platform_driver(aml_bt_w2l_driver);

MODULE_AUTHOR("AML Bluetooth Team");
MODULE_DESCRIPTION("Amlogic Bluetooth W2L Platform Driver");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0.0");
