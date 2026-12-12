/*
 * Amlogic Bluetooth Core Driver
 * Linux 5.15+ compatible implementation
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/regulator/consumer.h>
#include <linux/gpio/consumer.h>
#include <linux/firmware.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "aml_bt.h"

MODULE_DESCRIPTION("Amlogic Bluetooth Driver (Modern Implementation)");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);

/* Global device list (for sysfs enumeration) */
static DEFINE_MUTEX(aml_bt_devices_lock);
static LIST_HEAD(aml_bt_devices_list);

/**
 * aml_bt_alloc_dev - Allocate and initialize a new Bluetooth device
 * @pdev: Platform device (or NULL for USB/SDIO)
 * @platform: Platform type (W1/W2/W2L)
 * @out_dev: Output device pointer
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_alloc_dev(struct device *pdev, enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev)
{
    struct aml_bt_dev *dev;
    struct hci_dev *hdev;

    if (!out_dev)
        return -EINVAL;

    *out_dev = NULL;

    /* Allocate device structure */
    dev = devm_kzalloc(pdev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->dev = pdev;
    dev->platform = platform;

    /* Allocate HCI device */
    hdev = hci_alloc_dev();
    if (!hdev) {
        devm_kfree(pdev, dev);
        return -ENOMEM;
    }

    dev->hdev = hdev;
    hci_set_drvdata(hdev, dev);

    /* Initialize spinlock */
    spin_lock_init(&dev->lock);

    /* Initialize packet queues */
    skb_queue_head_init(&dev->rx_queue);
    skb_queue_head_init(&dev->tx_queue);

    /* Create workqueue for async operations */
    dev->workqueue = create_singlethread_workqueue("aml_bt_work");
    if (!dev->workqueue) {
        hci_free_dev(hdev);
        devm_kfree(pdev, dev);
        return -ENOMEM;
    }

    INIT_WORK(&dev->rx_work, NULL);  /* Will be set by transport layer */
    INIT_WORK(&dev->tx_work, NULL);
    INIT_DELAYED_WORK(&dev->fw_load_work, NULL);

    /* Debug level default */
    dev->debug_level = 2;  /* INFO */

    *out_dev = dev;
    return 0;
}
EXPORT_SYMBOL(aml_bt_alloc_dev);

/**
 * aml_bt_free_dev - Free and cleanup a Bluetooth device
 * @dev: Device to free
 */
void aml_bt_free_dev(struct aml_bt_dev *dev)
{
    if (!dev)
        return;

    /* Clean up workqueue */
    if (dev->workqueue) {
        flush_workqueue(dev->workqueue);
        destroy_workqueue(dev->workqueue);
    }

    /* Clean up packet queues */
    skb_queue_purge(&dev->rx_queue);
    skb_queue_purge(&dev->tx_queue);

    /* Release firmware if loaded */
    aml_bt_release_firmware(dev);

    /* Free HCI device */
    if (dev->hdev) {
        hci_free_dev(dev->hdev);
    }
}
EXPORT_SYMBOL(aml_bt_free_dev);

/**
 * aml_bt_open - HCI device open callback
 * @hdev: HCI device
 *
 * Called when userspace opens /dev/rfcomm* or similar
 */
int aml_bt_open(struct hci_dev *hdev)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);
    int ret = 0;

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Opening HCI device\n");

    spin_lock_irq(&dev->lock);

    if (test_and_set_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        spin_unlock_irq(&dev->lock);
        return -EBUSY;
    }

    spin_unlock_irq(&dev->lock);

    if (dev->open) {
        ret = dev->open(dev);
        if (ret) {
            clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);
            return ret;
        }
    }

    /* Reset device at startup */
    ret = aml_bt_dev_reset(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to reset device: %d\n", ret);
        clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);
        return ret;
    }

    return 0;
}
EXPORT_SYMBOL(aml_bt_open);

/**
 * aml_bt_close - HCI device close callback
 * @hdev: HCI device
 */
int aml_bt_close(struct hci_dev *hdev)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Closing HCI device\n");

    clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);

    if (dev->close)
        dev->close(dev);

    /* Flush any pending work */
    flush_workqueue(dev->workqueue);

    return 0;
}
EXPORT_SYMBOL(aml_bt_close);

/**
 * aml_bt_send - HCI packet send callback
 * @hdev: HCI device
 * @skb: Socket buffer containing HCI packet
 *
 * This callback is invoked by the Bluetooth core when it needs to
 * send a packet to the controller.
 */
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);

    if (!dev || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        return -ENODEV;
    }

    /* Classify packet type */
    switch (bt_cb(skb)->pkt_type) {
    case HCI_COMMAND_PKT:
        hdev->stat.cmd_tx++;
        break;
    case HCI_ACLDATA_PKT:
        hdev->stat.acl_tx++;
        break;
    case HCI_SCODATA_PKT:
        hdev->stat.sco_tx++;
        break;
    default:
        aml_bt_warn(dev, "Unknown packet type: %d\n", bt_cb(skb)->pkt_type);
        return -EINVAL;
    }

    /* Queue packet for transport layer to send */
    if (dev->send)
        return dev->send(dev, skb);

    kfree_skb(skb);
    return -ENODEV;
}
EXPORT_SYMBOL(aml_bt_send);

/**
 * aml_bt_recv_frame - Process received HCI packet
 * @dev: AML BT device
 * @skb: Socket buffer with received data
 *
 * Called by transport layer when data arrives from device
 */
static int aml_bt_recv_frame(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct hci_dev *hdev = dev->hdev;

    if (!hdev || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        kfree_skb(skb);
        return -ENODEV;
    }

    /* Pass to HCI core for further processing */
    return hci_recv_frame(hdev, skb);
}

/**
 * aml_bt_register_device - Register device with HCI core
 * @dev: AML BT device to register
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_register_device(struct aml_bt_dev *dev)
{
    struct hci_dev *hdev = dev->hdev;
    int ret;

    if (!hdev)
        return -EINVAL;

    /* Set HCI device type based on transport */
    switch (dev->transport) {
    case AML_BT_USB:
        hdev->bus = HCI_USB;
        break;
    case AML_BT_SDIO:
        hdev->bus = HCI_SDIO;
        break;
    case AML_BT_UART:
        hdev->bus = HCI_UART;
        break;
    default:
        aml_bt_err(dev, "Unknown transport type: %d\n", dev->transport);
        return -EINVAL;
    }

    /* Set HCI device callbacks */
    hdev->open = aml_bt_open;
    hdev->close = aml_bt_close;
    hdev->send = aml_bt_send;
    SET_HCIDEV_DEV(hdev, dev->dev);
    hdev->set_diag = NULL;      /* No diagnostic support yet */
    hdev->set_bdaddr = NULL;    /* No custom BD address yet */

    /* Register with HCI core */
    ret = hci_register_dev(hdev);
    if (ret) {
        aml_bt_err(dev, "Failed to register HCI device: %d\n", ret);
        return ret;
    }

    aml_bt_info(dev, "Registered HCI device: %s\n", hdev->name);

    /* Add to device list */
    mutex_lock(&aml_bt_devices_lock);
    list_add(&dev->list, &aml_bt_devices_list);
    mutex_unlock(&aml_bt_devices_lock);

    return 0;
}
EXPORT_SYMBOL(aml_bt_register_device);

/**
 * aml_bt_unregister_device - Unregister device from HCI core
 * @dev: AML BT device to unregister
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_unregister_device(struct aml_bt_dev *dev)
{
    struct hci_dev *hdev = dev->hdev;

    if (!hdev)
        return -EINVAL;

    /* Remove from device list */
    mutex_lock(&aml_bt_devices_lock);
    list_del(&dev->list);
    mutex_unlock(&aml_bt_devices_lock);

    /* Unregister from HCI core */
    hci_unregister_dev(hdev);

    aml_bt_info(dev, "Unregistered HCI device: %s\n", hdev->name);

    return 0;
}
EXPORT_SYMBOL(aml_bt_unregister_device);

/**
 * aml_bt_dev_reset - Reset the Bluetooth device
 * @dev: Device to reset
 *
 * Performs a device reset including:
 * - Toggle reset GPIO if available
 * - Re-load firmware
 * - Reinitialize device state
 */
int aml_bt_dev_reset(struct aml_bt_dev *dev)
{
    int ret = 0;

    aml_bt_info(dev, "Resetting device\n");

    set_bit(AML_BT_FLAG_RESET, &dev->flags);

    /* Flush queues */
    skb_queue_purge(&dev->rx_queue);
    skb_queue_purge(&dev->tx_queue);

    /* Reset statistics */
    memset(&dev->stats, 0, sizeof(dev->stats));

    /* Toggle reset GPIO if available */
    if (dev->reset_gpio) {
        gpiod_set_value_cansleep(dev->reset_gpio, 1);
        msleep(10);
        gpiod_set_value_cansleep(dev->reset_gpio, 0);
        msleep(50);
    }

    /* Reload firmware */
    if (dev->fw_name[0]) {
        ret = aml_bt_load_firmware(dev);
        if (ret)
            aml_bt_warn(dev, "Failed to reload firmware: %d\n", ret);
    }

    clear_bit(AML_BT_FLAG_RESET, &dev->flags);

    return ret;
}
EXPORT_SYMBOL(aml_bt_dev_reset);

/**
 * aml_bt_load_firmware - Load firmware from filesystem
 * @dev: Device to load firmware for
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_load_firmware(struct aml_bt_dev *dev)
{
    int ret;

    if (!dev->fw_name[0]) {
        aml_bt_dbg(dev, "No firmware configured\n");
        return 0;
    }

    aml_bt_info(dev, "Loading firmware: %s\n", dev->fw_name);

    /* Release any previously loaded firmware */
    aml_bt_release_firmware(dev);

    /* Request firmware from kernel firmware loader */
    ret = request_firmware(&dev->fw, dev->fw_name, dev->dev);
    if (ret) {
        aml_bt_err(dev, "Failed to load firmware '%s': %d\n",
                   dev->fw_name, ret);
        return ret;
    }

    aml_bt_info(dev, "Firmware loaded: %zu bytes\n", dev->fw->size);

    return 0;
}
EXPORT_SYMBOL(aml_bt_load_firmware);

/**
 * aml_bt_release_firmware - Release loaded firmware
 * @dev: Device
 */
void aml_bt_release_firmware(struct aml_bt_dev *dev)
{
    if (dev->fw) {
        release_firmware(dev->fw);
        dev->fw = NULL;
        aml_bt_dbg(dev, "Firmware released\n");
    }
}
EXPORT_SYMBOL(aml_bt_release_firmware);

/**
 * aml_bt_irq_handler - Interrupt handler
 * @irq: Interrupt number
 * @data: Device pointer
 *
 * This is the top-half interrupt handler. It runs in hard IRQ context
 * and should be as fast as possible.
 */
irqreturn_t aml_bt_irq_handler(int irq, void *data)
{
    struct aml_bt_dev *dev = (struct aml_bt_dev *)data;
    u32 status;

    if (!dev || !dev->base)
        return IRQ_NONE;

    /* Read interrupt status */
    status = readl(dev->base + AML_BT_REG_INT_STATUS);

    if (!status)
        return IRQ_NONE;

    dev->stats.interrupts++;

    /* Clear interrupts */
    writel(status, dev->base + AML_BT_REG_INT_STATUS);

    /* Schedule work for actual processing */
    if (status & AML_BT_INT_RX_READY) {
        queue_work(dev->workqueue, &dev->rx_work);
    }

    if (status & AML_BT_INT_TX_DONE) {
        queue_work(dev->workqueue, &dev->tx_work);
    }

    if (status & AML_BT_INT_ERROR) {
        aml_bt_warn(dev, "Device error interrupt\n");
        dev->stats.rx_errors++;
    }

    return IRQ_HANDLED;
}
EXPORT_SYMBOL(aml_bt_irq_handler);

/* Power management operations */
int aml_bt_suspend(struct device *dev_)
{
    struct aml_bt_dev *dev = dev_get_drvdata(dev_);

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Suspending\n");

    if (test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        hci_suspend_dev(dev->hdev);
    }

    return 0;
}
EXPORT_SYMBOL(aml_bt_suspend);

int aml_bt_resume(struct device *dev_)
{
    struct aml_bt_dev *dev = dev_get_drvdata(dev_);

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Resuming\n");

    if (test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        hci_resume_dev(dev->hdev);
    }

    return 0;
}
EXPORT_SYMBOL(aml_bt_resume);

static int __init aml_bt_core_init(void)
{
    pr_info("AML Bluetooth Core Driver v%s loaded\n", AML_BT_VERSION);
    return 0;
}

static void __exit aml_bt_core_exit(void)
{
    pr_info("AML Bluetooth Core Driver unloaded\n");
}

module_init(aml_bt_core_init);
module_exit(aml_bt_core_exit);
