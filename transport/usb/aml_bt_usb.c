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

#define USB_VENDOR_ID_AML       0x414D
#define USB_PRODUCT_ID_W2       0x4C55
#define USB_VENDOR_ID_AML_EFUSE 0x1B8E
#define USB_PRODUCT_ID_W2U_A    0x0601
#define USB_PRODUCT_ID_W2U_B    0x0641
#define USB_PRODUCT_ID_W2U_C    0x0681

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

/* URB pool management */
#define AML_BT_USB_RX_URB_CNT   4
#define AML_BT_USB_TX_URB_CNT   4

struct urb_pool {
    struct urb *urbs[AML_BT_USB_RX_URB_CNT];
    int count;
    spinlock_t lock;
};

/* Device private data for USB */
struct aml_bt_usb_data {
    struct usb_device *udev;
    struct usb_interface *intf;
    
    /* URB pools for RX and TX */
    struct urb_pool rx_pool;
    struct urb_pool tx_pool;
    
    /* RX buffer and state */
    u8 *rx_buffer;
    int rx_size;
    u16 rx_expected_len;
    u8 rx_pkt_type;
    
    /* Flow control */
    atomic_t rx_active_urbs;
    atomic_t tx_active_urbs;
    
    /* TX queue for flow control */
    struct sk_buff_head tx_queue;
    struct work_struct tx_work;
    
    /* Statistics */
    u32 rx_errors;
    u32 tx_errors;
    u32 urb_reuse_count;
    u32 flow_control_events;
};

static const struct usb_device_id aml_bt_usb_table[] = {
    { USB_DEVICE(USB_VENDOR_ID_AML, USB_PRODUCT_ID_W2) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2U_A) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2U_B) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2U_C) },
    { }  /* Terminating entry */
};

MODULE_DEVICE_TABLE(usb, aml_bt_usb_table);

/* Forward declarations */
static void aml_bt_usb_tx_work(struct work_struct *work);
static struct urb *urb_pool_get(struct urb_pool *pool);
static void urb_pool_put(struct urb_pool *pool, struct urb *urb);

/**
 * urb_pool_init - Initialize URB pool
 * @pool: URB pool to initialize
 * @count: Number of URBs to pre-allocate
 */
static int urb_pool_init(struct urb_pool *pool, int count)
{
    int i;
    
    pool->count = count;
    spin_lock_init(&pool->lock);
    
    for (i = 0; i < count; i++) {
        pool->urbs[i] = usb_alloc_urb(0, GFP_KERNEL);
        if (!pool->urbs[i]) {
            pr_err("Failed to allocate URB %d\n", i);
            goto err_alloc;
        }
    }
    
    return 0;

err_alloc:
    for (--i; i >= 0; i--) {
        usb_free_urb(pool->urbs[i]);
        pool->urbs[i] = NULL;
    }
    return -ENOMEM;
}

/**
 * urb_pool_free - Free URB pool
 * @pool: URB pool to free
 */
static void urb_pool_free(struct urb_pool *pool)
{
    int i;
    
    for (i = 0; i < pool->count; i++) {
        if (pool->urbs[i]) {
            usb_kill_urb(pool->urbs[i]);
            usb_free_urb(pool->urbs[i]);
            pool->urbs[i] = NULL;
        }
    }
    pool->count = 0;
}

/**
 * urb_pool_get - Get a URB from pool
 * @pool: URB pool
 *
 * Returns available URB from pool, allocates new one if pool exhausted.
 * This reduces allocation overhead in hot path.
 */
static struct urb *urb_pool_get(struct urb_pool *pool)
{
    struct urb *urb;
    unsigned long flags;
    int i;
    
    spin_lock_irqsave(&pool->lock, flags);
    
    for (i = 0; i < pool->count; i++) {
        if (pool->urbs[i] && atomic_read(&pool->urbs[i]->use_count) == 0) {
            urb = pool->urbs[i];
            spin_unlock_irqrestore(&pool->lock, flags);
            return urb;
        }
    }
    
    spin_unlock_irqrestore(&pool->lock, flags);
    
    /* Allocate new URB if pool exhausted (fallback) */
    urb = usb_alloc_urb(0, GFP_ATOMIC);
    return urb;
}

/**
 * urb_pool_put - Return URB to pool
 * @pool: URB pool
 * @urb: URB to return
 */
static void urb_pool_put(struct urb_pool *pool, struct urb *urb)
{
    unsigned long flags;
    int i;
    
    if (!urb)
        return;
    
    spin_lock_irqsave(&pool->lock, flags);
    
    /* Try to return to pool */
    for (i = 0; i < pool->count; i++) {
        if (!pool->urbs[i]) {
            pool->urbs[i] = urb;
            spin_unlock_irqrestore(&pool->lock, flags);
            return;
        }
    }
    
    spin_unlock_irqrestore(&pool->lock, flags);
    
    /* Pool full, free the URB */
    usb_free_urb(urb);
}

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
        usb_data->rx_errors++;
        goto resubmit;
    }

    aml_bt_dbg(dev, "RX URB complete: %d bytes\n", urb->actual_length);

    /* Process received data */
    if (urb->actual_length > 0) {
        struct sk_buff *skb;

        skb = bt_skb_alloc(urb->actual_length, GFP_ATOMIC);
        if (!skb) {
            usb_data->rx_errors++;
            goto resubmit;
        }

        skb_put_data(skb, usb_data->rx_buffer, urb->actual_length);
        skb->dev = (void *)dev->hdev;

        hci_recv_frame(dev->hdev, skb);
    }

resubmit:
    /* Resubmit URB for continuous operation */
    ret = usb_submit_urb(urb, GFP_ATOMIC);
    if (ret && ret != -EPERM) {
        aml_bt_warn(dev, "Failed to resubmit RX URB: %d\n", ret);
        usb_data->rx_errors++;
    }
}

/**
 * aml_bt_usb_tx_complete - USB TX URB completion callback
 * @urb: Completed URB
 */
static void aml_bt_usb_tx_complete(struct urb *urb)
{
    struct aml_bt_dev *dev = urb->context;
    struct aml_bt_usb_data *usb_data = dev->priv;

    if (urb->status) {
        if (urb->status != -ENOENT && urb->status != -ESHUTDOWN)
            aml_bt_err(dev, "TX URB failed: %d\n", urb->status);
        usb_data->tx_errors++;
    } else {
        aml_bt_dbg(dev, "TX URB complete: %d bytes sent\n", urb->actual_length);
    }

    /* Decrement active TX URB counter for flow control */
    atomic_dec(&usb_data->tx_active_urbs);

    /* Return URB to pool */
    urb_pool_put(&usb_data->tx_pool, urb);

    /* Process queued packets if available */
    if (!skb_queue_empty(&usb_data->tx_queue))
        queue_work(system_wq, &usb_data->tx_work);
}

/**
 * aml_bt_usb_tx_work - TX work queue handler with flow control
 * @work: Work queue item
 */
static void aml_bt_usb_tx_work(struct work_struct *work)
{
    struct aml_bt_usb_data *usb_data = container_of(work, 
                                                     struct aml_bt_usb_data, 
                                                     tx_work);
    struct sk_buff *skb;
    struct urb *urb;
    int pipe;
    int ret;
    struct aml_bt_dev *dev;

    /* Get device pointer from usb interface */
    if (!usb_data || !usb_data->intf)
        return;
    
    dev = usb_get_intfdata(usb_data->intf);
    if (!dev)
        return;

    while (atomic_read(&usb_data->tx_active_urbs) < AML_BT_USB_TX_URB_CNT) {
        skb = skb_dequeue(&usb_data->tx_queue);
        if (!skb)
            break;

        /* Get URB from pool */
        urb = urb_pool_get(&usb_data->tx_pool);
        if (!urb) {
            /* Put SKB back and wait for URB to be available */
            skb_queue_head(&usb_data->tx_queue, skb);
            usb_data->flow_control_events++;
            break;
        }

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
            kfree_skb(skb);
            usb_free_urb(urb);
            continue;
        }

        /* Fill URB with device as context */
        usb_fill_bulk_urb(urb, usb_data->udev, pipe,
                          skb->data, skb->len,
                          aml_bt_usb_tx_complete, dev);

        /* Increment active URB counter */
        atomic_inc(&usb_data->tx_active_urbs);

        /* Submit URB */
        ret = usb_submit_urb(urb, GFP_ATOMIC);
        if (ret) {
            aml_bt_err(dev, "Failed to submit TX URB: %d\n", ret);
            atomic_dec(&usb_data->tx_active_urbs);
            urb_pool_put(&usb_data->tx_pool, urb);
            kfree_skb(skb);
            break;
        }

        kfree_skb(skb);
    }
}

/**
 * aml_bt_usb_send - Send HCI packet via USB with flow control
 * @dev: AML BT device
 * @skb: Socket buffer with HCI packet
 */
static int aml_bt_usb_send(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct aml_bt_usb_data *usb_data = dev->priv;

    if (!usb_data || !usb_data->udev) {
        kfree_skb(skb);
        return -ENODEV;
    }

    /* Queue packet for TX work handler (flow control) */
    skb_queue_tail(&usb_data->tx_queue, skb);
    queue_work(system_wq, &usb_data->tx_work);

    return 0;
}

/**
 * aml_bt_usb_open - Open USB transport
 * @dev: AML BT device
 */
static int aml_bt_usb_open(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    struct urb *urb;
    int ret, i;

    if (!usb_data || !usb_data->udev)
        return -ENODEV;

    aml_bt_info(dev, "Opening USB transport\n");

    /* Allocate RX buffer */
    usb_data->rx_buffer = devm_kmalloc(&usb_data->udev->dev,
                                        AML_BT_USB_MAX_ACL, GFP_KERNEL);
    if (!usb_data->rx_buffer)
        return -ENOMEM;

    usb_data->rx_size = AML_BT_USB_MAX_ACL;

    /* Initialize TX queue and work */
    skb_queue_head_init(&usb_data->tx_queue);
    INIT_WORK(&usb_data->tx_work, aml_bt_usb_tx_work);

    /* Initialize flow control counters */
    atomic_set(&usb_data->rx_active_urbs, 0);
    atomic_set(&usb_data->tx_active_urbs, 0);

    /* Initialize and submit RX URBs from pool */
    for (i = 0; i < AML_BT_USB_RX_URB_CNT; i++) {
        urb = usb_alloc_urb(0, GFP_KERNEL);
        if (!urb) {
            ret = -ENOMEM;
            goto err_rx_urb;
        }

        usb_fill_bulk_urb(urb, usb_data->udev,
                          usb_rcvbulkpipe(usb_data->udev, AML_BT_USB_RX_EP),
                          usb_data->rx_buffer, AML_BT_USB_MAX_ACL,
                          aml_bt_usb_rx_complete, dev);

        ret = usb_submit_urb(urb, GFP_KERNEL);
        if (ret) {
            aml_bt_err(dev, "Failed to submit RX URB: %d\n", ret);
            usb_free_urb(urb);
            goto err_rx_urb;
        }

        atomic_inc(&usb_data->rx_active_urbs);
    }

    aml_bt_info(dev, "USB transport opened: %d RX URBs active\n", 
                atomic_read(&usb_data->rx_active_urbs));

    return 0;

err_rx_urb:
    /* Kill submitted URBs on error */
    for (i = 0; i < AML_BT_USB_RX_URB_CNT; i++) {
        if (usb_data->rx_pool.urbs[i])
            usb_kill_urb(usb_data->rx_pool.urbs[i]);
    }
    return ret;
}

/**
 * aml_bt_usb_close - Close USB transport
 * @dev: AML BT device
 */
static int aml_bt_usb_close(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    struct sk_buff *skb;

    if (!usb_data)
        return -ENODEV;

    aml_bt_info(dev, "Closing USB transport\n");

    /* Cancel pending work */
    cancel_work_sync(&usb_data->tx_work);

    /* Flush TX queue */
    while ((skb = skb_dequeue(&usb_data->tx_queue)) != NULL)
        kfree_skb(skb);

    /* Kill all RX URBs */
    urb_pool_free(&usb_data->rx_pool);

    /* Wait for active TX URBs to complete */
    while (atomic_read(&usb_data->tx_active_urbs) > 0)
        msleep(10);

    /* Free TX URB pool */
    urb_pool_free(&usb_data->tx_pool);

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

    dev_info(&intf->dev, "Probing USB device: %04x:%04x\n",
             le16_to_cpu(udev->descriptor.idVendor),
             le16_to_cpu(udev->descriptor.idProduct));

    /* Allocate device structure */
    if (id && id->idProduct == USB_PRODUCT_ID_W2U_C)
        ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W2L, &dev);
    else
        ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W2, &dev);
    if (ret)
        return ret;

    strlcpy(dev->fw_name,
            dev->platform == AML_BT_W2L ?
            "aml/w2l_bt_15p4_fw_usb.bin" : "aml/w2_bt_fw_usb.bin",
            sizeof(dev->fw_name));

    /* Allocate USB-specific data */
    usb_data = devm_kzalloc(&intf->dev, sizeof(*usb_data), GFP_KERNEL);
    if (!usb_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    usb_data->udev = usb_get_dev(udev);
    usb_data->intf = intf;

    /* Initialize URB pools */
    ret = urb_pool_init(&usb_data->rx_pool, AML_BT_USB_RX_URB_CNT);
    if (ret) {
        aml_bt_err(dev, "Failed to initialize RX URB pool: %d\n", ret);
        usb_put_dev(udev);
        aml_bt_free_dev(dev);
        return ret;
    }

    ret = urb_pool_init(&usb_data->tx_pool, AML_BT_USB_TX_URB_CNT);
    if (ret) {
        aml_bt_err(dev, "Failed to initialize TX URB pool: %d\n", ret);
        urb_pool_free(&usb_data->rx_pool);
        usb_put_dev(udev);
        aml_bt_free_dev(dev);
        return ret;
    }

    /* Initialize flow control */
    atomic_set(&usb_data->rx_active_urbs, 0);
    atomic_set(&usb_data->tx_active_urbs, 0);

    dev->priv = usb_data;
    dev->transport = AML_BT_USB;
    dev->open = aml_bt_usb_open;
    dev->close = aml_bt_usb_close;
    dev->send = aml_bt_usb_send;

    /* Set up USB driver callbacks */
    dev_set_drvdata(&intf->dev, dev);
    usb_set_intfdata(intf, dev);

    /* Register with HCI core */
    ret = aml_bt_register_device(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to register device: %d\n", ret);
        urb_pool_free(&usb_data->tx_pool);
        urb_pool_free(&usb_data->rx_pool);
        usb_put_dev(udev);
        aml_bt_free_dev(dev);
        return ret;
    }

    aml_bt_info(dev, "USB device registered with URB pool support\n");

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
        /* URB pools are freed in aml_bt_usb_close */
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
