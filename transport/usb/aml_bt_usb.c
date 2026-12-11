/*
 * Amlogic Bluetooth USB Transport Driver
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
#include <linux/usb.h>
#include <linux/spinlock.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../core/aml_bt.h"

#define USB_VENDOR_ID_AML       0x18d1
#define USB_PRODUCT_ID_W2       0x1001
#define USB_PRODUCT_ID_W2L      0x1002

/* USB endpoint configuration */
#define AML_BT_USB_CMD_EP       0x00
#define AML_BT_USB_RX_EP        0x81
#define AML_BT_USB_TX_EP        0x02
#define AML_BT_USB_SCO_RX_EP    0x83
#define AML_BT_USB_SCO_TX_EP    0x04

/* USB packet payload sizes */
#define AML_BT_USB_MAX_CMD      64
#define AML_BT_USB_MAX_ACL      1024
#define AML_BT_USB_MAX_SCO      64

/* Device private data for USB */
struct aml_bt_usb_data {
    struct usb_device *udev;
    struct usb_interface *intf;
    
    /* URB pools */
    struct urb *rx_urb;
    struct urb *tx_urb;
    struct urb *cmd_urb;
    
    /* RX buffer */
    u8 *rx_buffer;
    int rx_size;
    
    /* RX state machine */
    u16 rx_expected_len;
    u8 rx_pkt_type;
};

static const struct usb_device_id aml_bt_usb_table[] = {
    { USB_DEVICE(USB_VENDOR_ID_AML, USB_PRODUCT_ID_W2) },
    { USB_DEVICE(USB_VENDOR_ID_AML, USB_PRODUCT_ID_W2L) },
    { }  /* Terminating entry */
};

MODULE_DEVICE_TABLE(usb, aml_bt_usb_table);

/**
 * aml_bt_usb_rx_complete - USB RX URB completion callback
 * @urb: Completed URB
 */
static void aml_bt_usb_rx_complete(struct urb *urb)
{
    struct aml_bt_dev *dev = urb->context;
    struct aml_bt_usb_data *usb_data = dev->priv;
    int ret;

    if (urb->status) {
        if (urb->status != -ENOENT && urb->status != -ESHUTDOWN)
            aml_bt_err(dev, "RX URB failed: %d\n", urb->status);
        return;
    }

    aml_bt_dbg(dev, "RX URB complete: %d bytes\n", urb->actual_length);

    /* Process received data */
    if (urb->actual_length > 0) {
        struct sk_buff *skb;

        skb = bt_skb_alloc(urb->actual_length, GFP_ATOMIC);
        if (!skb) {
            dev->stats.rx_errors++;
            goto resubmit;
        }

        skb_put_data(skb, usb_data->rx_buffer, urb->actual_length);
        skb->dev = (void *)dev->hdev;

        hci_recv_frame(dev->hdev, skb);
        dev->stats.rx_pkts++;
    }

resubmit:
    /* Resubmit URB for continuous operation */
    ret = usb_submit_urb(urb, GFP_ATOMIC);
    if (ret && ret != -EPERM)
        aml_bt_warn(dev, "Failed to resubmit RX URB: %d\n", ret);
}

/**
 * aml_bt_usb_tx_complete - USB TX URB completion callback
 * @urb: Completed URB
 */
static void aml_bt_usb_tx_complete(struct urb *urb)
{
    struct aml_bt_dev *dev = urb->context;

    if (urb->status) {
        if (urb->status != -ENOENT && urb->status != -ESHUTDOWN)
            aml_bt_err(dev, "TX URB failed: %d\n", urb->status);
        dev->stats.tx_errors++;
        return;
    }

    aml_bt_dbg(dev, "TX URB complete: %d bytes sent\n", urb->actual_length);
    dev->stats.tx_pkts++;

    /* Clear TX busy flag */
    clear_bit(AML_BT_FLAG_TX_FLOW, &dev->flags);

    /* Process queued packets */
    queue_work(dev->workqueue, &dev->tx_work);
}

/**
 * aml_bt_usb_send - Send HCI packet via USB
 * @dev: AML BT device
 * @skb: Socket buffer with HCI packet
 */
static int aml_bt_usb_send(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    struct urb *urb;
    int pipe;
    int ret;

    if (!usb_data || !usb_data->udev)
        return -ENODEV;

    /* Allocate URB */
    urb = usb_alloc_urb(0, GFP_ATOMIC);
    if (!urb)
        return -ENOMEM;

    /* Determine endpoint based on packet type */
    switch (bt_cb(skb)->pkt_type) {
    case HCI_COMMAND_PKT:
        pipe = usb_sndctrlpipe(usb_data->udev, AML_BT_USB_CMD_EP);
        break;
    case HCI_ACLDATA_PKT:
        pipe = usb_sndbulkpipe(usb_data->udev, AML_BT_USB_TX_EP);
        break;
    case HCI_SCODATA_PKT:
        pipe = usb_sndbulkpipe(usb_data->udev, AML_BT_USB_SCO_TX_EP);
        break;
    default:
        aml_bt_warn(dev, "Unknown packet type: %d\n", bt_cb(skb)->pkt_type);
        usb_free_urb(urb);
        return -EINVAL;
    }

    /* Fill URB */
    usb_fill_bulk_urb(urb, usb_data->udev, pipe,
                      skb->data, skb->len,
                      aml_bt_usb_tx_complete, dev);

    /* Submit URB */
    ret = usb_submit_urb(urb, GFP_ATOMIC);
    if (ret) {
        aml_bt_err(dev, "Failed to submit TX URB: %d\n", ret);
        usb_free_urb(urb);
        return ret;
    }

    kfree_skb(skb);
    return 0;
}

/**
 * aml_bt_usb_open - Open USB transport
 * @dev: AML BT device
 */
static int aml_bt_usb_open(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    int ret;

    if (!usb_data || !usb_data->udev)
        return -ENODEV;

    aml_bt_info(dev, "Opening USB transport\n");

    /* Allocate RX buffer */
    usb_data->rx_buffer = devm_kmalloc(&usb_data->udev->dev,
                                        AML_BT_USB_MAX_ACL, GFP_KERNEL);
    if (!usb_data->rx_buffer)
        return -ENOMEM;

    /* Allocate RX URB */
    usb_data->rx_urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!usb_data->rx_urb)
        return -ENOMEM;

    /* Initialize and submit RX URB */
    usb_fill_bulk_urb(usb_data->rx_urb, usb_data->udev,
                      usb_rcvbulkpipe(usb_data->udev, AML_BT_USB_RX_EP),
                      usb_data->rx_buffer, AML_BT_USB_MAX_ACL,
                      aml_bt_usb_rx_complete, dev);

    ret = usb_submit_urb(usb_data->rx_urb, GFP_KERNEL);
    if (ret) {
        aml_bt_err(dev, "Failed to submit RX URB: %d\n", ret);
        return ret;
    }

    return 0;
}

/**
 * aml_bt_usb_close - Close USB transport
 * @dev: AML BT device
 */
static int aml_bt_usb_close(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;

    if (!usb_data)
        return -ENODEV;

    aml_bt_info(dev, "Closing USB transport\n");

    /* Kill all URBs */
    if (usb_data->rx_urb)
        usb_kill_urb(usb_data->rx_urb);
    if (usb_data->tx_urb)
        usb_kill_urb(usb_data->tx_urb);
    if (usb_data->cmd_urb)
        usb_kill_urb(usb_data->cmd_urb);

    return 0;
}

/**
 * aml_bt_usb_probe - USB device probe callback
 * @intf: USB interface
 * @id: USB device ID
 */
static int aml_bt_usb_probe(struct usb_interface *intf,
                             const struct usb_device_id *id)
{
    struct usb_device *udev = interface_to_usbdev(intf);
    struct aml_bt_usb_data *usb_data;
    struct aml_bt_dev *dev;
    int ret;

    aml_bt_dbg(NULL, "Probing USB device: %04x:%04x\n",
               le16_to_cpu(udev->descriptor.idVendor),
               le16_to_cpu(udev->descriptor.idProduct));

    /* Allocate device structure */
    ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W2, &dev);
    if (ret)
        return ret;

    /* Allocate USB-specific data */
    usb_data = devm_kzalloc(&intf->dev, sizeof(*usb_data), GFP_KERNEL);
    if (!usb_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    usb_data->udev = usb_get_dev(udev);
    usb_data->intf = intf;
    dev->priv = usb_data;
    dev->transport = AML_BT_USB;

    /* Set up USB driver callbacks */
    dev_set_drvdata(&intf->dev, dev);
    usb_set_intfdata(intf, dev);

    /* Register with HCI core */
    ret = aml_bt_register_device(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to register device: %d\n", ret);
        usb_put_dev(udev);
        aml_bt_free_dev(dev);
        return ret;
    }

    return 0;
}

/**
 * aml_bt_usb_disconnect - USB device disconnect callback
 * @intf: USB interface
 */
static void aml_bt_usb_disconnect(struct usb_interface *intf)
{
    struct aml_bt_dev *dev = usb_get_intfdata(intf);
    struct aml_bt_usb_data *usb_data;

    if (!dev)
        return;

    usb_data = dev->priv;

    aml_bt_info(dev, "USB device disconnected\n");

    /* Unregister from HCI core */
    aml_bt_unregister_device(dev);

    /* Cleanup USB resources */
    if (usb_data) {
        if (usb_data->rx_urb)
            usb_free_urb(usb_data->rx_urb);
        if (usb_data->tx_urb)
            usb_free_urb(usb_data->tx_urb);
        if (usb_data->cmd_urb)
            usb_free_urb(usb_data->cmd_urb);

        if (usb_data->udev)
            usb_put_dev(usb_data->udev);
    }

    aml_bt_free_dev(dev);
}

static struct usb_driver aml_bt_usb_driver = {
    .name = "aml_bt_usb",
    .probe = aml_bt_usb_probe,
    .disconnect = aml_bt_usb_disconnect,
    .id_table = aml_bt_usb_table,
};

module_usb_driver(aml_bt_usb_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth USB Transport Driver");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);
