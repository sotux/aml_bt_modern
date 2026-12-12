/*
 * Amlogic Bluetooth W1 Platform Driver
 *
 * Copyright (C) 2026 AML Bluetooth Team
 * Licensed under the GPL v2
 *
 * This driver provides W1 platform support with legacy hardware compatibility.
 * Features:
 * - Legacy hardware register mapping
 * - Backward compatibility with older firmware
 * - Degraded feature set (no HW acceleration)
 * - Extended interrupt latency handling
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
#include <linux/delay.h>
#include <linux/of.h>

#include "../core/aml_bt.h"
#include "aml_bt_platform.h"

/* W1 Platform Register Definitions (legacy) */
#define AML_W1_REG_BASE           0xc0000000  /* Different base address */
#define AML_W1_REG_SIZE           0x1000
#define AML_W1_REG_OFFSET         0x100

#define AML_W1_REG_CTRL           (0x000 + AML_W1_REG_OFFSET)
#define AML_W1_REG_STATUS         (0x004 + AML_W1_REG_OFFSET)
#define AML_W1_REG_CLK_CTRL       (0x008 + AML_W1_REG_OFFSET)
#define AML_W1_REG_POWER_CTRL     (0x00c + AML_W1_REG_OFFSET)
#define AML_W1_REG_IRQ_STATUS     (0x010 + AML_W1_REG_OFFSET)
#define AML_W1_REG_IRQ_MASK       (0x014 + AML_W1_REG_OFFSET)

/* W1 Control Register Bits (compatible but different layout) */
#define AML_W1_CTRL_RESET         (1 << 1)   /* Bit position different */
#define AML_W1_CTRL_ENABLE        (1 << 0)
#define AML_W1_CTRL_MODE          (1 << 2)

/* W1 Status Register Bits */
#define AML_W1_STATUS_READY       (1 << 0)
#define AML_W1_STATUS_IRQ         (1 << 1)
#define AML_W1_STATUS_ERROR       (1 << 3)   /* Different bit position */

/* W1 Clock Control Register Bits */
#define AML_W1_CLK_ENABLE         (1 << 0)
#define AML_W1_CLK_DIV_MASK       (0x7 << 4) /* Only 3 bits */
#define AML_W1_CLK_DIV_SHIFT      4

/* W1 Power Control Register Bits */
#define AML_W1_POWER_MODE_MASK    (0x3 << 0)
#define AML_W1_POWER_MODE_OFF     (0x0 << 0)
#define AML_W1_POWER_MODE_SLEEP   (0x1 << 0)
#define AML_W1_POWER_MODE_ACTIVE  (0x2 << 0)

/* W1 IRQ Status/Mask Bits */
#define AML_W1_IRQ_RX             (1 << 0)
#define AML_W1_IRQ_TX             (1 << 1)
#define AML_W1_IRQ_ERROR          (1 << 3)   /* Different bit position */

/* W1 specific configuration */
#define AML_W1_IRQ_LATENCY_MS     10         /* Longer IRQ latency */
#define AML_W1_RESET_DELAY_MS     50         /* Longer reset delay */
#define AML_W1_POWER_SETTLE_MS    20         /* Longer power settle */

/**
 * struct aml_bt_w1_device - W1 platform device context
 * @pdev: Platform device pointer
 * @base: Register base virtual address
 * @irq: Interrupt number
 * @clk: Clock handle
 * @lock: Spinlock for register access
 * @config: Platform configuration
 * @features: Supported platform features (degraded)
 * @irq_work: Deferred IRQ processing work
 */
struct aml_bt_w1_device {
    struct platform_device *pdev;
    void __iomem *base;
    unsigned int irq;
    struct clk *clk;
    spinlock_t lock;
    struct aml_bt_platform_config config;
    u32 features;
    struct work_struct irq_work;
};

static irqreturn_t aml_bt_w1_irq_handler(int irq, void *dev_id);

/* Global device instance for interrupt handler */
static struct aml_bt_w1_device *g_w1_dev;

/* Register access helpers with W1 compatibility */
/**
 * aml_bt_w1_read_reg - Read W1 platform register
 * @dev: W1 device context
 * @offset: Register offset
 *
 * Returns: Register value
 */
static inline u32 aml_bt_w1_read_reg(struct aml_bt_w1_device *dev, u32 offset)
{
    return readl(dev->base + offset);
}

/**
 * aml_bt_w1_write_reg - Write W1 platform register
 * @dev: W1 device context
 * @offset: Register offset
 * @value: Value to write
 */
static inline void aml_bt_w1_write_reg(struct aml_bt_w1_device *dev,
                                       u32 offset, u32 value)
{
    writel(value, dev->base + offset);
}

/**
 * aml_bt_w1_set_bits - Set specific bits in W1 register (W1 specific)
 * @dev: W1 device context
 * @offset: Register offset
 * @mask: Bit mask
 * @value: Value to set
 */
static inline void aml_bt_w1_set_bits(struct aml_bt_w1_device *dev, u32 offset,
                                      u32 mask, u32 value)
{
    unsigned long flags;
    u32 reg;

    spin_lock_irqsave(&dev->lock, flags);
    reg = readl(dev->base + offset);
    reg = (reg & ~mask) | (value & mask);
    writel(reg, dev->base + offset);
    /* W1 requires extra read-back for stability */
    readl(dev->base + offset);
    spin_unlock_irqrestore(&dev->lock, flags);
}

/**
 * aml_bt_w1_init_clock - Initialize W1 clock (with legacy support)
 * @dev: W1 device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w1_init_clock(struct aml_bt_w1_device *dev)
{
    int ret;

    dev->clk = clk_get(&dev->pdev->dev, "bififo");
    if (IS_ERR(dev->clk)) {
        dev_warn(&dev->pdev->dev, "Failed to get bluetooth clock, proceeding without\n");
        dev->clk = NULL;
        return 0;
    }

    ret = clk_prepare_enable(dev->clk);
    if (ret) {
        dev_warn(&dev->pdev->dev, "Failed to enable clock: %d, proceeding\n", ret);
        clk_put(dev->clk);
        dev->clk = NULL;
        return 0;
    }

    dev_dbg(&dev->pdev->dev, "Clock initialized: %lu Hz\n", clk_get_rate(dev->clk));
    return 0;
}

/**
 * aml_bt_w1_init_power - Initialize W1 power management (with legacy support)
 * @dev: W1 device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w1_init_power(struct aml_bt_w1_device *dev)
{
    u32 reg;

    /* Set to active power mode */
    aml_bt_w1_set_bits(dev, AML_W1_REG_POWER_CTRL,
                       AML_W1_POWER_MODE_MASK,
                       AML_W1_POWER_MODE_ACTIVE);

    /* W1 requires longer settle time */
    msleep(AML_W1_POWER_SETTLE_MS);

    reg = aml_bt_w1_read_reg(dev, AML_W1_REG_POWER_CTRL);
    dev_dbg(&dev->pdev->dev, "Power control register: 0x%08x\n", reg);

    return 0;
}

/**
 * aml_bt_w1_irq_work - Deferred IRQ processing for W1
 * @work: Work struct pointer
 */
static void aml_bt_w1_irq_work(struct work_struct *work)
{
    struct aml_bt_w1_device *dev = container_of(work, struct aml_bt_w1_device, irq_work);
    u32 status;

    status = aml_bt_w1_read_reg(dev, AML_W1_REG_IRQ_STATUS);

    if (status & AML_W1_IRQ_RX)
        dev_dbg(&dev->pdev->dev, "RX interrupt processed\n");

    if (status & AML_W1_IRQ_TX)
        dev_dbg(&dev->pdev->dev, "TX interrupt processed\n");

    if (status & AML_W1_IRQ_ERROR)
        dev_warn(&dev->pdev->dev, "W1 error interrupt processed\n");
}

/**
 * aml_bt_w1_init_interrupt - Initialize W1 interrupt handling (deferred)
 * @dev: W1 device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w1_init_interrupt(struct aml_bt_w1_device *dev)
{
    int ret;
    unsigned long flags = IRQF_SHARED | IRQF_TRIGGER_RISING; /* W1 uses different trigger */

    INIT_WORK(&dev->irq_work, aml_bt_w1_irq_work);

    ret = request_irq(dev->irq, aml_bt_w1_irq_handler, flags,
                      "aml_bt_w1", (void *)dev);
    if (ret) {
        dev_err(&dev->pdev->dev, "Failed to request IRQ %d: %d\n", dev->irq, ret);
        return ret;
    }

    /* Unmask W1 interrupts (note: different bit positions) */
    aml_bt_w1_write_reg(dev, AML_W1_REG_IRQ_MASK,
                        AML_W1_IRQ_RX | AML_W1_IRQ_TX);

    dev_dbg(&dev->pdev->dev, "Interrupt %d initialized (deferred mode)\n", dev->irq);
    return 0;
}

/**
 * aml_bt_w1_irq_handler - W1 interrupt handler (with deferred processing)
 * @irq: Interrupt number
 * @dev_id: Device context
 *
 * Returns: IRQ_HANDLED or IRQ_NONE
 */
static irqreturn_t aml_bt_w1_irq_handler(int irq, void *dev_id)
{
    struct aml_bt_w1_device *w1_dev = (struct aml_bt_w1_device *)dev_id;
    u32 status;

    if (!w1_dev || !w1_dev->base)
        return IRQ_NONE;

    status = aml_bt_w1_read_reg(w1_dev, AML_W1_REG_IRQ_STATUS);

    if (!(status & (AML_W1_IRQ_RX | AML_W1_IRQ_TX | AML_W1_IRQ_ERROR)))
        return IRQ_NONE;

    /* Acknowledge interrupt */
    aml_bt_w1_write_reg(w1_dev, AML_W1_REG_IRQ_STATUS, status);

    /* Defer processing for W1 (longer latency tolerance) */
    schedule_work(&w1_dev->irq_work);

    return IRQ_HANDLED;
}

/**
 * aml_bt_w1_probe - W1 platform probe function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w1_probe(struct platform_device *pdev)
{
    struct aml_bt_w1_device *dev;
    struct resource *res;
    int ret = 0;

    dev_info(&pdev->dev, "Probing Amlogic Bluetooth W1 platform\n");

    dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->pdev = pdev;
    spin_lock_init(&dev->lock);
    platform_set_drvdata(pdev, dev);
    g_w1_dev = dev;

    /* Get register resources */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (res) {
        dev->base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
        if (!dev->base)
            dev_warn(&pdev->dev, "Failed to map register memory; continuing\n");
    } else {
        dev_warn(&pdev->dev, "No memory resource found; SDIO/USB transport mode\n");
        dev->base = NULL;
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
    dev->config.type = AML_BT_PLATFORM_W1;

    /* Initialize clock (with graceful fallback) */
    aml_bt_w1_init_clock(dev);

    if (dev->base) {
        ret = aml_bt_w1_init_power(dev);
        if (ret)
            goto err_cleanup;
    }

    if (dev->base && dev->irq) {
        ret = aml_bt_w1_init_interrupt(dev);
        if (ret)
            goto err_cleanup;
    }

    /* W1 has degraded feature set */
    dev->features = 0; /* No HW acceleration, no DMA, no cache */
    dev->config.features = dev->features;

    dev_info(&pdev->dev, "W1 platform probe successful (legacy mode)\n");
    return 0;

err_cleanup:
    if (dev->clk) {
        clk_disable_unprepare(dev->clk);
        clk_put(dev->clk);
    }
    return ret;
}

/**
 * aml_bt_w1_remove - W1 platform remove function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w1_remove(struct platform_device *pdev)
{
    struct aml_bt_w1_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_info(&pdev->dev, "Removing Amlogic Bluetooth W1 platform\n");

    /* Cancel any pending work */
    cancel_work_sync(&dev->irq_work);

    /* Disable interrupt */
    if (dev->irq)
        free_irq(dev->irq, dev);

    /* Disable clock */
    if (dev->clk) {
        clk_disable_unprepare(dev->clk);
        clk_put(dev->clk);
    }

    g_w1_dev = NULL;
    platform_set_drvdata(pdev, NULL);

    dev_info(&pdev->dev, "W1 platform removed\n");
    return 0;
}

/**
 * aml_bt_w1_suspend - W1 platform suspend function
 * @pdev: Platform device pointer
 * @state: Power state
 *
 * Returns: 0 on success
 */
static int aml_bt_w1_suspend(struct platform_device *pdev, pm_message_t state)
{
    struct aml_bt_w1_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Suspending W1 platform\n");

    /* Cancel pending work */
    cancel_work_sync(&dev->irq_work);

    /* Set to sleep power mode */
    if (dev->base) {
        aml_bt_w1_set_bits(dev, AML_W1_REG_POWER_CTRL,
                           AML_W1_POWER_MODE_MASK,
                           AML_W1_POWER_MODE_SLEEP);
        msleep(AML_W1_POWER_SETTLE_MS);
    }

    return 0;
}

/**
 * aml_bt_w1_resume - W1 platform resume function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w1_resume(struct platform_device *pdev)
{
    struct aml_bt_w1_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Resuming W1 platform\n");

    /* Set back to active power mode */
    if (dev->base) {
        aml_bt_w1_set_bits(dev, AML_W1_REG_POWER_CTRL,
                           AML_W1_POWER_MODE_MASK,
                           AML_W1_POWER_MODE_ACTIVE);
        msleep(AML_W1_POWER_SETTLE_MS);
    }

    return 0;
}

static const struct of_device_id aml_bt_w1_match[] = {
    { .compatible = "amlogic,meson-bt-w1", },
    { .compatible = "amlogic,aml-s905", },
    { .compatible = "amlogic, aml-bt", },
    {},
};
MODULE_DEVICE_TABLE(of, aml_bt_w1_match);

static struct platform_driver aml_bt_w1_driver = {
    .probe = aml_bt_w1_probe,
    .remove = aml_bt_w1_remove,
    .suspend = aml_bt_w1_suspend,
    .resume = aml_bt_w1_resume,
    .driver = {
        .name = "aml_bt_w1",
        .of_match_table = aml_bt_w1_match,
    },
};

module_platform_driver(aml_bt_w1_driver);

MODULE_AUTHOR("AML Bluetooth Team");
MODULE_DESCRIPTION("Amlogic Bluetooth W1 Platform Driver (Legacy Support)");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0.0");
