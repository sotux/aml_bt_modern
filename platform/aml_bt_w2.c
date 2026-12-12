/*
 * Amlogic Bluetooth W2 Platform Driver
 *
 * Copyright (C) 2026 AML Bluetooth Team
 * Licensed under the GPL v2
 *
 * This driver provides W2 platform support for Amlogic Bluetooth controllers.
 * Features:
 * - Register memory mapping (0xc1000000)
 * - Interrupt handling (W2 specific topology)
 * - Clock and power management
 * - Probe and removal procedures
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/spinlock.h>
#include <linux/kernel.h>
#include <linux/workqueue.h>
#include <linux/pm.h>
#include <linux/of.h>

#include "../core/aml_bt.h"
#include "aml_bt_platform.h"

/* W2 Platform Register Definitions */
#define AML_W2_REG_BASE           0xc1000000
#define AML_W2_REG_SIZE           0x1000

#define AML_W2_REG_CTRL           0x000
#define AML_W2_REG_STATUS         0x004
#define AML_W2_REG_CLK_CTRL       0x008
#define AML_W2_REG_POWER_CTRL     0x00c
#define AML_W2_REG_IRQ_STATUS     0x010
#define AML_W2_REG_IRQ_MASK       0x014
#define AML_W2_REG_UART_CTRL      0x018
#define AML_W2_REG_VERSION        0x1fc

/* W2 Control Register Bits */
#define AML_W2_CTRL_RESET         (1 << 0)
#define AML_W2_CTRL_ENABLE        (1 << 1)
#define AML_W2_CTRL_MODE          (1 << 2)

/* W2 Status Register Bits */
#define AML_W2_STATUS_READY       (1 << 0)
#define AML_W2_STATUS_IRQ         (1 << 1)
#define AML_W2_STATUS_ERROR       (1 << 2)

/* W2 Clock Control Register Bits */
#define AML_W2_CLK_ENABLE         (1 << 0)
#define AML_W2_CLK_DIV_MASK       (0xf << 4)
#define AML_W2_CLK_DIV_SHIFT      4

/* W2 Power Control Register Bits */
#define AML_W2_POWER_MODE_MASK    (0x3 << 0)
#define AML_W2_POWER_MODE_OFF     (0x0 << 0)
#define AML_W2_POWER_MODE_SLEEP   (0x1 << 0)
#define AML_W2_POWER_MODE_ACTIVE  (0x2 << 0)

/* W2 IRQ Status/Mask Bits */
#define AML_W2_IRQ_RX             (1 << 0)
#define AML_W2_IRQ_TX             (1 << 1)
#define AML_W2_IRQ_ERROR          (1 << 2)

/**
 * struct aml_bt_w2_device - W2 platform device context
 * @pdev: Platform device pointer
 * @base: Register base virtual address
 * @irq: Interrupt number
 * @clk: Clock handle
 * @lock: Spinlock for register access
 * @config: Platform configuration
 * @features: Supported platform features
 */
struct aml_bt_w2_device {
    struct platform_device *pdev;
    void __iomem *base;
    unsigned int irq;
    struct clk *clk;
    spinlock_t lock;
    struct aml_bt_platform_config config;
    u32 features;
};

static irqreturn_t aml_bt_w2_irq_handler(int irq, void *dev_id);

/* Global device instance for interrupt handler */
static struct aml_bt_w2_device *g_w2_dev;

/* Register access helpers */
/**
 * aml_bt_w2_read_reg - Read W2 platform register
 * @dev: W2 device context
 * @offset: Register offset
 *
 * Returns: Register value
 */
static inline u32 aml_bt_w2_read_reg(struct aml_bt_w2_device *dev, u32 offset)
{
    return readl(dev->base + offset);
}

/**
 * aml_bt_w2_write_reg - Write W2 platform register
 * @dev: W2 device context
 * @offset: Register offset
 * @value: Value to write
 */
static inline void aml_bt_w2_write_reg(struct aml_bt_w2_device *dev,
                                       u32 offset, u32 value)
{
    writel(value, dev->base + offset);
}

/**
 * aml_bt_w2_set_bits - Set specific bits in W2 register
 * @dev: W2 device context
 * @offset: Register offset
 * @mask: Bit mask
 * @value: Value to set
 */
static inline void aml_bt_w2_set_bits(struct aml_bt_w2_device *dev, u32 offset,
                                      u32 mask, u32 value)
{
    unsigned long flags;
    u32 reg;

    spin_lock_irqsave(&dev->lock, flags);
    reg = readl(dev->base + offset);
    reg = (reg & ~mask) | (value & mask);
    writel(reg, dev->base + offset);
    spin_unlock_irqrestore(&dev->lock, flags);
}

/**
 * aml_bt_w2_init_clock - Initialize W2 clock
 * @dev: W2 device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2_init_clock(struct aml_bt_w2_device *dev)
{
    int ret;

    dev->clk = clk_get(&dev->pdev->dev, "bififo");
    if (IS_ERR(dev->clk)) {
        dev_warn(&dev->pdev->dev, "Bluetooth clock not configured; continuing\n");
        dev->clk = NULL;
        return 0;
    }

    ret = clk_prepare_enable(dev->clk);
    if (ret) {
        dev_err(&dev->pdev->dev, "Failed to enable clock: %d\n", ret);
        clk_put(dev->clk);
        return ret;
    }

    dev_dbg(&dev->pdev->dev, "Clock initialized: %lu Hz\n", clk_get_rate(dev->clk));
    return 0;
}

/**
 * aml_bt_w2_init_power - Initialize W2 power management
 * @dev: W2 device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w2_init_power(struct aml_bt_w2_device *dev)
{
    u32 reg;

    /* Set to active power mode */
    aml_bt_w2_set_bits(dev, AML_W2_REG_POWER_CTRL,
                       AML_W2_POWER_MODE_MASK,
                       AML_W2_POWER_MODE_ACTIVE);

    reg = aml_bt_w2_read_reg(dev, AML_W2_REG_POWER_CTRL);
    dev_dbg(&dev->pdev->dev, "Power control register: 0x%08x\n", reg);

    return 0;
}

/**
 * aml_bt_w2_init_interrupt - Initialize W2 interrupt handling
 * @dev: W2 device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2_init_interrupt(struct aml_bt_w2_device *dev)
{
    int ret;
    unsigned long flags = IRQF_SHARED | IRQF_TRIGGER_HIGH;

    ret = request_irq(dev->irq, aml_bt_w2_irq_handler, flags,
                      "aml_bt_w2", (void *)dev);
    if (ret) {
        dev_err(&dev->pdev->dev, "Failed to request IRQ %d: %d\n", dev->irq, ret);
        return ret;
    }

    /* Unmask W2 interrupts */
    aml_bt_w2_write_reg(dev, AML_W2_REG_IRQ_MASK,
                        AML_W2_IRQ_RX | AML_W2_IRQ_TX);

    dev_dbg(&dev->pdev->dev, "Interrupt %d initialized\n", dev->irq);
    return 0;
}

/**
 * aml_bt_w2_irq_handler - W2 interrupt handler
 * @irq: Interrupt number
 * @dev_id: Device context
 *
 * Returns: IRQ_HANDLED or IRQ_NONE
 */
static irqreturn_t aml_bt_w2_irq_handler(int irq, void *dev_id)
{
    struct aml_bt_w2_device *w2_dev = (struct aml_bt_w2_device *)dev_id;
    u32 status;
    irqreturn_t ret = IRQ_NONE;

    if (!w2_dev || !w2_dev->base)
        return IRQ_NONE;

    status = aml_bt_w2_read_reg(w2_dev, AML_W2_REG_IRQ_STATUS);

    if (!(status & (AML_W2_IRQ_RX | AML_W2_IRQ_TX | AML_W2_IRQ_ERROR)))
        return IRQ_NONE;

    /* Clear IRQ status */
    aml_bt_w2_write_reg(w2_dev, AML_W2_REG_IRQ_STATUS, status);

    if (status & AML_W2_IRQ_RX)
        ret = IRQ_HANDLED;

    if (status & AML_W2_IRQ_TX)
        ret = IRQ_HANDLED;

    if (status & AML_W2_IRQ_ERROR) {
        dev_warn(&w2_dev->pdev->dev, "W2 error interrupt: 0x%08x\n", status);
        ret = IRQ_HANDLED;
    }

    return ret;
}

/**
 * aml_bt_w2_probe - W2 platform probe function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2_probe(struct platform_device *pdev)
{
    struct aml_bt_w2_device *dev;
    struct resource *res;
    int ret = 0;

    dev_info(&pdev->dev, "Probing Amlogic Bluetooth W2 platform\n");

    dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->pdev = pdev;
    spin_lock_init(&dev->lock);
    platform_set_drvdata(pdev, dev);
    g_w2_dev = dev;

    /* Get register resources */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (res) {
        dev->base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
        if (!dev->base)
            dev_warn(&pdev->dev, "Failed to map register memory; continuing\n");
    } else {
        dev_warn(&pdev->dev, "No memory resource found; SDIO/USB transport mode\n");
    }

    if (res) {
        dev->config.reg_base = dev->base;
        dev->config.reg_phys = res->start;
    }

    /* Get interrupt resource */
    res = platform_get_resource(pdev, IORESOURCE_IRQ, 0);
    if (res) {
        dev->irq = res->start;
        dev->config.irq = dev->irq;
    } else {
        dev->irq = 0;
        dev->config.irq = 0;
        dev_warn(&pdev->dev, "No interrupt resource found; transport IRQ will be used\n");
    }
    dev->config.type = AML_BT_PLATFORM_W2;

    /* Initialize clock */
    ret = aml_bt_w2_init_clock(dev);
    if (ret)
        return ret;

    if (dev->base) {
        ret = aml_bt_w2_init_power(dev);
        if (ret)
            goto err_clock;
    }

    if (dev->base && dev->irq) {
        ret = aml_bt_w2_init_interrupt(dev);
        if (ret)
            goto err_clock;
    }

    dev_info(&pdev->dev, "W2 platform probe successful\n");
    return 0;

err_clock:
    clk_disable_unprepare(dev->clk);
    clk_put(dev->clk);
    return ret;
}

/**
 * aml_bt_w2_remove - W2 platform remove function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w2_remove(struct platform_device *pdev)
{
    struct aml_bt_w2_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_info(&pdev->dev, "Removing Amlogic Bluetooth W2 platform\n");

    /* Disable interrupt */
    free_irq(dev->irq, dev);

    /* Disable clock */
    if (dev->clk) {
        clk_disable_unprepare(dev->clk);
        clk_put(dev->clk);
    }

    g_w2_dev = NULL;
    platform_set_drvdata(pdev, NULL);

    dev_info(&pdev->dev, "W2 platform removed\n");
    return 0;
}

/**
 * aml_bt_w2_suspend - W2 platform suspend function
 * @pdev: Platform device pointer
 * @state: Power state
 *
 * Returns: 0 on success
 */
static int aml_bt_w2_suspend(struct platform_device *pdev, pm_message_t state)
{
    struct aml_bt_w2_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Suspending W2 platform\n");

    /* Set to sleep power mode */
    aml_bt_w2_set_bits(dev, AML_W2_REG_POWER_CTRL,
                       AML_W2_POWER_MODE_MASK,
                       AML_W2_POWER_MODE_SLEEP);

    return 0;
}

/**
 * aml_bt_w2_resume - W2 platform resume function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w2_resume(struct platform_device *pdev)
{
    struct aml_bt_w2_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Resuming W2 platform\n");

    /* Set back to active power mode */
    aml_bt_w2_set_bits(dev, AML_W2_REG_POWER_CTRL,
                       AML_W2_POWER_MODE_MASK,
                       AML_W2_POWER_MODE_ACTIVE);

    return 0;
}

static const struct of_device_id aml_bt_w2_match[] = {
    { .compatible = "amlogic,meson-bt-w2", },
    { .compatible = "amlogic,aml-t962", },
    { .compatible = "amlogic, aml-bt", },
    {},
};
MODULE_DEVICE_TABLE(of, aml_bt_w2_match);

static struct platform_driver aml_bt_w2_driver = {
    .probe = aml_bt_w2_probe,
    .remove = aml_bt_w2_remove,
    .suspend = aml_bt_w2_suspend,
    .resume = aml_bt_w2_resume,
    .driver = {
        .name = "aml_bt_w2",
        .of_match_table = aml_bt_w2_match,
    },
};

module_platform_driver(aml_bt_w2_driver);

MODULE_AUTHOR("AML Bluetooth Team");
MODULE_DESCRIPTION("Amlogic Bluetooth W2 Platform Driver");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0.0");
