/*
 * Amlogic Bluetooth W2L Platform Driver
 *
 * Copyright (C) 2026 AML Bluetooth Team
 * Licensed under the GPL v2
 *
 * This driver provides W2L platform support with enhanced features:
 * - Hardware acceleration support
 * - DMA transfer capability
 * - Cache management
 * - Advanced power management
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

/* W2L Platform Register Definitions (extends W2) */
#define AML_W2L_REG_BASE          0xc1000000
#define AML_W2L_REG_SIZE          0x1000

/* W2 base registers (compatible) */
#define AML_W2L_REG_CTRL          0x000
#define AML_W2L_REG_STATUS        0x004
#define AML_W2L_REG_CLK_CTRL      0x008
#define AML_W2L_REG_POWER_CTRL    0x00c
#define AML_W2L_REG_IRQ_STATUS    0x010
#define AML_W2L_REG_IRQ_MASK      0x014

/* W2L extended registers (new features) */
#define AML_W2L_REG_HW_ACCEL      0x020
#define AML_W2L_REG_DMA_CTRL      0x024
#define AML_W2L_REG_DMA_ADDR      0x028
#define AML_W2L_REG_CACHE_CTRL    0x02c
#define AML_W2L_REG_CACHE_STAT    0x030

/* W2L Hardware Acceleration Bits */
#define AML_W2L_HW_ACCEL_ENABLE   (1 << 0)
#define AML_W2L_HW_ACCEL_MODE     (3 << 1)
#define AML_W2L_HW_ACCEL_MODE_AUTO (0 << 1)
#define AML_W2L_HW_ACCEL_MODE_MAN  (1 << 1)

/* W2L DMA Control Bits */
#define AML_W2L_DMA_ENABLE        (1 << 0)
#define AML_W2L_DMA_BURST_SIZE    (0xf << 4)
#define AML_W2L_DMA_BURST_16      (0x1 << 4)
#define AML_W2L_DMA_PRIORITY      (0x3 << 8)

/* W2L Cache Control Bits */
#define AML_W2L_CACHE_ENABLE      (1 << 0)
#define AML_W2L_CACHE_MODE        (0x3 << 1)
#define AML_W2L_CACHE_WRITEBACK   (1 << 1)
#define AML_W2L_CACHE_WRITETHROUGH (0 << 1)
#define AML_W2L_CACHE_SIZE        (0xf << 4)

/**
 * struct aml_bt_w2l_device - W2L platform device context
 * @pdev: Platform device pointer
 * @base: Register base virtual address
 * @irq: Interrupt number
 * @clk: Clock handle
 * @lock: Spinlock for register access
 * @config: Platform configuration
 * @features: Supported platform features
 * @hw_accel_enabled: Hardware acceleration status
 * @dma_enabled: DMA transfer status
 */
struct aml_bt_w2l_device {
    struct platform_device *pdev;
    void __iomem *base;
    unsigned int irq;
    struct clk *clk;
    spinlock_t lock;
    struct aml_bt_platform_config config;
    u32 features;
    bool hw_accel_enabled;
    bool dma_enabled;
};

static irqreturn_t aml_bt_w2l_irq_handler(int irq, void *dev_id);

/* Global device instance for interrupt handler */
static struct aml_bt_w2l_device *g_w2l_dev;

/* Register access helpers */
/**
 * aml_bt_w2l_read_reg - Read W2L platform register
 * @dev: W2L device context
 * @offset: Register offset
 *
 * Returns: Register value
 */
static inline u32 aml_bt_w2l_read_reg(struct aml_bt_w2l_device *dev, u32 offset)
{
    return readl(dev->base + offset);
}

/**
 * aml_bt_w2l_write_reg - Write W2L platform register
 * @dev: W2L device context
 * @offset: Register offset
 * @value: Value to write
 */
static inline void aml_bt_w2l_write_reg(struct aml_bt_w2l_device *dev,
                                        u32 offset, u32 value)
{
    writel(value, dev->base + offset);
}

/**
 * aml_bt_w2l_set_bits - Set specific bits in W2L register
 * @dev: W2L device context
 * @offset: Register offset
 * @mask: Bit mask
 * @value: Value to set
 */
static inline void aml_bt_w2l_set_bits(struct aml_bt_w2l_device *dev, u32 offset,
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
 * aml_bt_w2l_enable_hw_accel - Enable W2L hardware acceleration
 * @dev: W2L device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_enable_hw_accel(struct aml_bt_w2l_device *dev)
{
    u32 reg;

    if (dev->hw_accel_enabled)
        return 0;

    aml_bt_w2l_set_bits(dev, AML_W2L_REG_HW_ACCEL,
                        AML_W2L_HW_ACCEL_ENABLE | AML_W2L_HW_ACCEL_MODE,
                        AML_W2L_HW_ACCEL_ENABLE | AML_W2L_HW_ACCEL_MODE_AUTO);

    reg = aml_bt_w2l_read_reg(dev, AML_W2L_REG_HW_ACCEL);
    dev_info(&dev->pdev->dev, "Hardware acceleration enabled: 0x%08x\n", reg);
    dev->hw_accel_enabled = true;
    dev->features |= AML_BT_FEAT_HW_ACCEL;

    return 0;
}

/**
 * aml_bt_w2l_enable_dma - Enable W2L DMA transfer
 * @dev: W2L device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_enable_dma(struct aml_bt_w2l_device *dev)
{
    u32 reg;

    if (dev->dma_enabled)
        return 0;

    aml_bt_w2l_set_bits(dev, AML_W2L_REG_DMA_CTRL,
                        AML_W2L_DMA_ENABLE | AML_W2L_DMA_BURST_SIZE | AML_W2L_DMA_PRIORITY,
                        AML_W2L_DMA_ENABLE | AML_W2L_DMA_BURST_16);

    reg = aml_bt_w2l_read_reg(dev, AML_W2L_REG_DMA_CTRL);
    dev_info(&dev->pdev->dev, "DMA transfer enabled: 0x%08x\n", reg);
    dev->dma_enabled = true;
    dev->features |= AML_BT_FEAT_DMA;

    return 0;
}

/**
 * aml_bt_w2l_enable_cache - Enable W2L cache support
 * @dev: W2L device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_enable_cache(struct aml_bt_w2l_device *dev)
{
    u32 reg;

    aml_bt_w2l_set_bits(dev, AML_W2L_REG_CACHE_CTRL,
                        AML_W2L_CACHE_ENABLE | AML_W2L_CACHE_MODE,
                        AML_W2L_CACHE_ENABLE | AML_W2L_CACHE_WRITEBACK);

    reg = aml_bt_w2l_read_reg(dev, AML_W2L_REG_CACHE_CTRL);
    dev_info(&dev->pdev->dev, "Cache support enabled: 0x%08x\n", reg);
    dev->features |= AML_BT_FEAT_CACHE;

    return 0;
}

/**
 * aml_bt_w2l_init_clock - Initialize W2L clock
 * @dev: W2L device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2l_init_clock(struct aml_bt_w2l_device *dev)
{
    int ret;

    dev->clk = clk_get(&dev->pdev->dev, "bififo");
    if (IS_ERR(dev->clk)) {
        dev_err(&dev->pdev->dev, "Failed to get bluetooth clock\n");
        return PTR_ERR(dev->clk);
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
 * aml_bt_w2l_init_power - Initialize W2L power management with optimization
 * @dev: W2L device context
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_init_power(struct aml_bt_w2l_device *dev)
{
    u32 reg;

    /* Set to active power mode with optimizations */
    aml_bt_w2l_set_bits(dev, AML_W2L_REG_POWER_CTRL,
                        0x3,  /* Power mode mask */
                        0x2); /* Active mode with optimizations */

    reg = aml_bt_w2l_read_reg(dev, AML_W2L_REG_POWER_CTRL);
    dev_dbg(&dev->pdev->dev, "Power control register: 0x%08x\n", reg);

    return 0;
}

/**
 * aml_bt_w2l_init_interrupt - Initialize W2L interrupt handling
 * @dev: W2L device context
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2l_init_interrupt(struct aml_bt_w2l_device *dev)
{
    int ret;
    unsigned long flags = IRQF_SHARED | IRQF_TRIGGER_HIGH;

    ret = request_irq(dev->irq, aml_bt_w2l_irq_handler, flags,
                      "aml_bt_w2l", (void *)dev);
    if (ret) {
        dev_err(&dev->pdev->dev, "Failed to request IRQ %d: %d\n", dev->irq, ret);
        return ret;
    }

    /* Unmask W2L interrupts */
    aml_bt_w2l_write_reg(dev, AML_W2L_REG_IRQ_MASK, 0x7); /* All IRQs */

    dev_dbg(&dev->pdev->dev, "Interrupt %d initialized\n", dev->irq);
    return 0;
}

/**
 * aml_bt_w2l_irq_handler - W2L interrupt handler
 * @irq: Interrupt number
 * @dev_id: Device context
 *
 * Returns: IRQ_HANDLED or IRQ_NONE
 */
static irqreturn_t aml_bt_w2l_irq_handler(int irq, void *dev_id)
{
    struct aml_bt_w2l_device *w2l_dev = (struct aml_bt_w2l_device *)dev_id;
    u32 status;
    irqreturn_t ret = IRQ_NONE;

    if (!w2l_dev || !w2l_dev->base)
        return IRQ_NONE;

    status = aml_bt_w2l_read_reg(w2l_dev, AML_W2L_REG_IRQ_STATUS);

    if (!(status & 0x7)) /* Check if any IRQ bit set */
        return IRQ_NONE;

    /* Clear IRQ status */
    aml_bt_w2l_write_reg(w2l_dev, AML_W2L_REG_IRQ_STATUS, status);

    /* Process different IRQ types */
    if (status & (1 << 0)) /* RX IRQ */
        ret = IRQ_HANDLED;

    if (status & (1 << 1)) /* TX IRQ */
        ret = IRQ_HANDLED;

    if (status & (1 << 2)) /* Error IRQ */
        dev_warn(&w2l_dev->pdev->dev, "W2L error interrupt\n");

    return ret;
}

/**
 * aml_bt_w2l_probe - W2L platform probe function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success, negative error code on failure
 */
static int aml_bt_w2l_probe(struct platform_device *pdev)
{
    struct aml_bt_w2l_device *dev;
    struct resource *res;
    int ret = 0;

    dev_info(&pdev->dev, "Probing Amlogic Bluetooth W2L platform\n");

    dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->pdev = pdev;
    spin_lock_init(&dev->lock);
    platform_set_drvdata(pdev, dev);
    g_w2l_dev = dev;

    /* Get register resources */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res) {
        dev_err(&pdev->dev, "No memory resource found\n");
        return -ENODEV;
    }

    dev->base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
    if (!dev->base) {
        dev_err(&pdev->dev, "Failed to map register memory\n");
        return -ENOMEM;
    }

    dev->config.reg_base = dev->base;
    dev->config.reg_phys = res->start;

    /* Get interrupt resource */
    res = platform_get_resource(pdev, IORESOURCE_IRQ, 0);
    if (!res) {
        dev_err(&pdev->dev, "No interrupt resource found\n");
        return -ENODEV;
    }

    dev->irq = res->start;
    dev->config.irq = dev->irq;
    dev->config.type = AML_BT_PLATFORM_W2L;

    /* Initialize clock */
    ret = aml_bt_w2l_init_clock(dev);
    if (ret)
        return ret;

    /* Initialize power management */
    ret = aml_bt_w2l_init_power(dev);
    if (ret)
        goto err_clock;

    /* Initialize interrupt handling */
    ret = aml_bt_w2l_init_interrupt(dev);
    if (ret)
        goto err_clock;

    /* Enable W2L-specific features */
    aml_bt_w2l_enable_hw_accel(dev);
    aml_bt_w2l_enable_dma(dev);
    aml_bt_w2l_enable_cache(dev);

    dev_info(&pdev->dev, "W2L platform probe successful (features: 0x%08x)\n",
             dev->features);
    return 0;

err_clock:
    clk_disable_unprepare(dev->clk);
    clk_put(dev->clk);
    return ret;
}

/**
 * aml_bt_w2l_remove - W2L platform remove function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_remove(struct platform_device *pdev)
{
    struct aml_bt_w2l_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_info(&pdev->dev, "Removing Amlogic Bluetooth W2L platform\n");

    /* Disable interrupt */
    free_irq(dev->irq, dev);

    /* Disable clock */
    if (dev->clk) {
        clk_disable_unprepare(dev->clk);
        clk_put(dev->clk);
    }

    g_w2l_dev = NULL;
    platform_set_drvdata(pdev, NULL);

    dev_info(&pdev->dev, "W2L platform removed\n");
    return 0;
}

/**
 * aml_bt_w2l_suspend - W2L platform suspend function
 * @pdev: Platform device pointer
 * @state: Power state
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_suspend(struct platform_device *pdev, pm_message_t state)
{
    struct aml_bt_w2l_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Suspending W2L platform\n");

    /* Set to sleep power mode */
    aml_bt_w2l_set_bits(dev, AML_W2L_REG_POWER_CTRL, 0x3, 0x1);

    return 0;
}

/**
 * aml_bt_w2l_resume - W2L platform resume function
 * @pdev: Platform device pointer
 *
 * Returns: 0 on success
 */
static int aml_bt_w2l_resume(struct platform_device *pdev)
{
    struct aml_bt_w2l_device *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    dev_dbg(&pdev->dev, "Resuming W2L platform\n");

    /* Set back to active power mode */
    aml_bt_w2l_set_bits(dev, AML_W2L_REG_POWER_CTRL, 0x3, 0x2);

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
    .suspend = aml_bt_w2l_suspend,
    .resume = aml_bt_w2l_resume,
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
