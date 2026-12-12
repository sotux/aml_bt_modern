/*
 * Amlogic Bluetooth SDIO Transport Driver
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
#include <linux/mmc/sdio.h>
#include <linux/mmc/sdio_func.h>
#include <linux/spinlock.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../core/aml_bt.h"

/* SDIO device IDs */
#define SDIO_VENDOR_ID_AML      0x8888
#define SDIO_PRODUCT_ID_AML     0x8888
#define SDIO_VENDOR_ID_AML_EFUSE ('a' | ('m' << 8))
#define SDIO_PRODUCT_ID_AML_EFUSE 0x9007
#define SDIO_VENDOR_ID_AML_W1U 0x1B8E
#define SDIO_PRODUCT_ID_W1U_A 0x0500
#define SDIO_PRODUCT_ID_W1U_B 0x0540
#define SDIO_VENDOR_ID_AML_W2 0x1B8E
#define SDIO_PRODUCT_ID_W2_A 0x0600
#define SDIO_PRODUCT_ID_W2_B 0x0640
#define SDIO_VENDOR_ID_AML_W2L 0x1B8E
#define SDIO_PRODUCT_ID_W2L_A 0x0800
#define SDIO_PRODUCT_ID_W2L_B 0x0810
#define SDIO_PRODUCT_ID_W2L_C 0x0808
#define SDIO_PRODUCT_ID_W2L_D 0x0840
#define SDIO_PRODUCT_ID_W2L_E 0x0848
#define SDIO_PRODUCT_ID_W2L_F 0x0850

/* SDIO function number */
#define AML_BT_SDIO_FUNC        0

/* SDIO register offsets */
#define SDIO_RX_FIFO_REG        0x00
#define SDIO_TX_FIFO_REG        0x04
#define SDIO_STATUS_REG         0x08
#define SDIO_CTRL_REG           0x0c
#define SDIO_INT_STATUS_REG     0x10
#define SDIO_INT_ENABLE_REG     0x14

/* Status bits */
#define SDIO_STATUS_RX_READY    BIT(0)
#define SDIO_STATUS_TX_READY    BIT(1)
#define SDIO_STATUS_RX_FIFO_RDY BIT(2)

/* Control bits */
#define SDIO_CTRL_RX_EN         BIT(0)
#define SDIO_CTRL_TX_EN         BIT(1)
#define SDIO_CTRL_INT_EN        BIT(2)

/* Packet header format */
#define SDIO_PKT_TYPE_CMD       0x01
#define SDIO_PKT_TYPE_ACL       0x02
#define SDIO_PKT_TYPE_SCO       0x03
#define SDIO_PKT_TYPE_EVT       0x04

/* Device private data for SDIO */
struct aml_bt_sdio_data {
    struct sdio_func *func;
    
    /* RX buffer and state */
    u8 *rx_buffer;
    u16 rx_expected_len;
    u8 rx_pkt_type;
    int rx_state;
    
    /* TX buffer and queue */
    u8 *tx_buffer;
    struct sk_buff_head tx_queue;
    
    /* Packet reassembly */
    struct sk_buff *rx_skb;
    
    /* Flow control */
    atomic_t active_rx_urbs;
    atomic_t active_tx_urbs;
    
    /* Statistics */
    u32 rx_errors;
    u32 tx_errors;
    u32 flow_control_events;
    u32 irq_count;
    
    /* Error recovery */
    struct delayed_work recovery_work;
    int error_count;
};

/* RX state machine states */
enum {
    SDIO_RX_IDLE = 0,
    SDIO_RX_PKT_TYPE,
    SDIO_RX_HEADER,
    SDIO_RX_DATA,
    SDIO_RX_COMPLETE,
};

static const struct sdio_device_id aml_bt_sdio_table[] = {
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML, SDIO_PRODUCT_ID_AML) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_EFUSE, SDIO_PRODUCT_ID_AML_EFUSE) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W1U, SDIO_PRODUCT_ID_W1U_A) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W1U, SDIO_PRODUCT_ID_W1U_B) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2, SDIO_PRODUCT_ID_W2_A) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2, SDIO_PRODUCT_ID_W2_B) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_A) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_B) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_C) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_D) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_E) },
    { SDIO_DEVICE(SDIO_VENDOR_ID_AML_W2L, SDIO_PRODUCT_ID_W2L_F) },
    { }  /* Terminating entry */
};

MODULE_DEVICE_TABLE(sdio, aml_bt_sdio_table);

/**
 * aml_bt_sdio_read_reg - Read SDIO register
 * @dev: AML BT device
 * @reg: Register offset
 * @val: Pointer to store read value
 *
 * Returns 0 on success, negative error code on failure
 */
static int aml_bt_sdio_read_reg(struct aml_bt_dev *dev, u32 reg, u32 *val)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    sdio_claim_host(sdio_data->func);
    *val = sdio_readl(sdio_data->func, reg, &ret);
    sdio_release_host(sdio_data->func);

    if (ret)
        aml_bt_err(dev, "Failed to read register 0x%x: %d\n", reg, ret);

    return ret;
}

/**
 * aml_bt_sdio_write_reg - Write SDIO register
 * @dev: AML BT device
 * @reg: Register offset
 * @val: Value to write
 *
 * Returns 0 on success, negative error code on failure
 */
static int aml_bt_sdio_write_reg(struct aml_bt_dev *dev, u32 reg, u32 val)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    sdio_claim_host(sdio_data->func);
    sdio_writel(sdio_data->func, val, reg, &ret);
    sdio_release_host(sdio_data->func);

    if (ret)
        aml_bt_err(dev, "Failed to write register 0x%x: %d\n", reg, ret);

    return ret;
}

/**
 * aml_bt_sdio_read_fifo - Read data from RX FIFO
 * @dev: AML BT device
 * @buf: Buffer to read into
 * @len: Number of bytes to read
 *
 * Returns number of bytes read on success, negative error code on failure
 */
static int aml_bt_sdio_read_fifo(struct aml_bt_dev *dev, u8 *buf, int len)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    if (len > 2048)  /* Max SDIO block size */
        len = 2048;

    sdio_claim_host(sdio_data->func);
    ret = sdio_memcpy_fromio(sdio_data->func, buf, SDIO_RX_FIFO_REG, len);
    sdio_release_host(sdio_data->func);

    if (ret) {
        aml_bt_err(dev, "Failed to read from RX FIFO: %d\n", ret);
        return ret;
    }

    return len;
}

/**
 * aml_bt_sdio_write_fifo - Write data to TX FIFO
 * @dev: AML BT device
 * @buf: Buffer containing data
 * @len: Number of bytes to write
 *
 * Returns number of bytes written on success, negative error code on failure
 */
static int aml_bt_sdio_write_fifo(struct aml_bt_dev *dev, u8 *buf, int len)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    if (len > 2048)  /* Max SDIO block size */
        return -EINVAL;

    sdio_claim_host(sdio_data->func);
    ret = sdio_memcpy_toio(sdio_data->func, SDIO_TX_FIFO_REG, buf, len);
    sdio_release_host(sdio_data->func);

    if (ret) {
        aml_bt_err(dev, "Failed to write to TX FIFO: %d\n", ret);
        return ret;
    }

    return len;
}

/**
 * aml_bt_sdio_irq_handler - Interrupt handler for SDIO device
 * @func: SDIO function
 */
static void aml_bt_sdio_irq_handler(struct sdio_func *func)
{
    struct aml_bt_dev *dev = sdio_get_drvdata(func);
    struct aml_bt_sdio_data *sdio_data;

    if (!dev)
        return;

    sdio_data = dev->priv;
    sdio_data->irq_count++;

    aml_bt_dbg(dev, "SDIO interrupt #%u\n", sdio_data->irq_count);

    /* Schedule RX work */
    queue_work(system_wq, &dev->rx_work);
}

/**
 * aml_bt_sdio_recovery_work - Error recovery work handler
 * @work: Delayed work structure
 */
static void aml_bt_sdio_recovery_work(struct work_struct *work)
{
    struct aml_bt_sdio_data *sdio_data = container_of(work,
                                                       struct aml_bt_sdio_data,
                                                       recovery_work.work);
    struct aml_bt_dev *dev = NULL;
    
    if (!sdio_data || !sdio_data->func)
        return;

    dev = sdio_get_drvdata(sdio_data->func);
    if (!dev)
        return;

    aml_bt_info(dev, "Starting error recovery (error_count=%d)\n", 
                sdio_data->error_count);

    /* Reset error counter on successful recovery */
    if (sdio_data->error_count > 0)
        sdio_data->error_count--;

    /* Reschedule if more errors pending */
    if (sdio_data->error_count > 0)
        queue_delayed_work(system_wq, &sdio_data->recovery_work, 
                          msecs_to_jiffies(100));
}

/**
 * aml_bt_sdio_rx_work - RX work handler with flow control
 * @work: Work structure
 */
static void aml_bt_sdio_rx_work(struct work_struct *work)
{
    struct aml_bt_dev *dev = container_of(work, struct aml_bt_dev, rx_work);
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    struct sk_buff *skb;
    u32 status;
    int len, ret;
    u8 pkt_type;

    if (!sdio_data || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags))
        return;

    /* Throttle if too many active RX operations */
    if (atomic_read(&sdio_data->active_rx_urbs) >= 4) {
        sdio_data->flow_control_events++;
        queue_work(system_wq, &dev->rx_work);
        return;
    }

    atomic_inc(&sdio_data->active_rx_urbs);

    /* Read status register */
    ret = aml_bt_sdio_read_reg(dev, SDIO_STATUS_REG, &status);
    if (ret) {
        aml_bt_err(dev, "Failed to read status register\n");
        sdio_data->rx_errors++;
        sdio_data->error_count++;
        goto out;
    }

    /* Check if data available */
    if (!(status & SDIO_STATUS_RX_FIFO_RDY)) {
        aml_bt_dbg(dev, "No RX data available\n");
        goto out;
    }

    /* Read packet header (type + length) */
    ret = aml_bt_sdio_read_fifo(dev, sdio_data->rx_buffer, 3);
    if (ret != 3) {
        aml_bt_err(dev, "Failed to read packet header: got %d bytes\n", ret);
        sdio_data->rx_errors++;
        sdio_data->error_count++;
        goto out;
    }

    pkt_type = sdio_data->rx_buffer[0];
    len = (sdio_data->rx_buffer[1] | (sdio_data->rx_buffer[2] << 8));

    aml_bt_dbg(dev, "RX: type=%d, len=%d\n", pkt_type, len);

    /* Validate packet length */
    if (len > 2048) {
        aml_bt_err(dev, "Invalid packet length: %d\n", len);
        sdio_data->rx_errors++;
        sdio_data->error_count++;
        goto out;
    }

    /* Read packet data */
    if (len > 0) {
        ret = aml_bt_sdio_read_fifo(dev, sdio_data->rx_buffer + 3, len);
        if (ret != len) {
            aml_bt_err(dev, "Failed to read packet data: expected %d, got %d\n", 
                      len, ret);
            sdio_data->rx_errors++;
            sdio_data->error_count++;
            goto out;
        }
    }

    /* Create SKB and pass to HCI core */
    skb = bt_skb_alloc(len + 3, GFP_ATOMIC);
    if (!skb) {
        aml_bt_err(dev, "Failed to allocate SKB\n");
        sdio_data->rx_errors++;
        goto out;
    }

    skb_put_data(skb, sdio_data->rx_buffer, len + 3);
    bt_cb(skb)->pkt_type = pkt_type;
    skb->dev = (void *)dev->hdev;

    ret = hci_recv_frame(dev->hdev, skb);
    if (ret) {
        aml_bt_err(dev, "Failed to pass packet to HCI core: %d\n", ret);
        sdio_data->rx_errors++;
        goto out;
    }

    /* Reset error counter on successful RX */
    if (sdio_data->error_count > 0)
        sdio_data->error_count--;

out:
    atomic_dec(&sdio_data->active_rx_urbs);

    /* Schedule error recovery if needed */
    if (sdio_data->error_count > 3)
        queue_delayed_work(system_wq, &sdio_data->recovery_work,
                          msecs_to_jiffies(100));
}

/**
 * aml_bt_sdio_tx_work - TX work handler with flow control
 * @work: Work structure
 */
static void aml_bt_sdio_tx_work(struct work_struct *work)
{
    struct aml_bt_dev *dev = container_of(work, struct aml_bt_dev, tx_work);
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    struct sk_buff *skb;
    int ret;
    int tx_count = 0;

    if (!sdio_data || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags))
        return;

    /* Process queued packets with flow control */
    while (atomic_read(&sdio_data->active_tx_urbs) < 4 && tx_count < 10) {
        skb = skb_dequeue(&sdio_data->tx_queue);
        if (!skb)
            break;

        aml_bt_dbg(dev, "TX: len=%d (active_tx=%d)\n", skb->len,
                  atomic_read(&sdio_data->active_tx_urbs));

        /* Validate packet length */
        if (skb->len > 2048) {
            aml_bt_err(dev, "Packet too large: %d\n", skb->len);
            kfree_skb(skb);
            sdio_data->tx_errors++;
            continue;
        }

        atomic_inc(&sdio_data->active_tx_urbs);

        /* Copy packet to TX buffer */
        memcpy(sdio_data->tx_buffer, skb->data, skb->len);

        /* Write to TX FIFO */
        ret = aml_bt_sdio_write_fifo(dev, sdio_data->tx_buffer, skb->len);
        if (ret != skb->len) {
            aml_bt_err(dev, "Failed to write to TX FIFO: got %d bytes\n", ret);
            sdio_data->tx_errors++;
            sdio_data->error_count++;
        } else {
            tx_count++;
        }

        atomic_dec(&sdio_data->active_tx_urbs);
        kfree_skb(skb);
    }

    /* Reschedule if more packets pending */
    if (!skb_queue_empty(&sdio_data->tx_queue))
        queue_work(system_wq, &dev->tx_work);

    clear_bit(AML_BT_FLAG_TX_FLOW, &dev->flags);
}

/**
 * aml_bt_sdio_send - Send HCI packet via SDIO with flow control
 * @dev: AML BT device
 * @skb: Socket buffer with HCI packet
 */
static int aml_bt_sdio_send(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;

    if (!dev || !sdio_data || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        kfree_skb(skb);
        return -ENODEV;
    }

    /* Apply basic flow control - limit queue depth */
    if (skb_queue_len(&sdio_data->tx_queue) > 32) {
        aml_bt_warn(dev, "TX queue full, dropping packet\n");
        sdio_data->flow_control_events++;
        kfree_skb(skb);
        return -EBUSY;
    }

    /* Queue packet for TX work */
    skb_queue_tail(&sdio_data->tx_queue, skb);
    set_bit(AML_BT_FLAG_TX_FLOW, &dev->flags);
    queue_work(system_wq, &dev->tx_work);

    return 0;
}

/**
 * aml_bt_sdio_open - Open SDIO transport
 * @dev: AML BT device
 */
static int aml_bt_sdio_open(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    aml_bt_info(dev, "Opening SDIO transport\n");

    /* Allocate RX/TX buffers */
    sdio_data->rx_buffer = devm_kmalloc(&sdio_data->func->dev,
                                        2048, GFP_KERNEL);
    if (!sdio_data->rx_buffer)
        return -ENOMEM;

    sdio_data->tx_buffer = devm_kmalloc(&sdio_data->func->dev,
                                        2048, GFP_KERNEL);
    if (!sdio_data->tx_buffer)
        return -ENOMEM;

    /* Initialize flow control counters */
    atomic_set(&sdio_data->active_rx_urbs, 0);
    atomic_set(&sdio_data->active_tx_urbs, 0);
    sdio_data->error_count = 0;
    sdio_data->irq_count = 0;

    /* Enable SDIO function */
    sdio_claim_host(sdio_data->func);
    ret = sdio_enable_func(sdio_data->func);
    if (ret) {
        aml_bt_err(dev, "Failed to enable SDIO function: %d\n", ret);
        sdio_release_host(sdio_data->func);
        return ret;
    }
    ret = sdio_set_block_size(sdio_data->func, 512);
    sdio_release_host(sdio_data->func);
    if (ret) {
        aml_bt_err(dev, "Failed to set SDIO block size: %d\n", ret);
        sdio_claim_host(sdio_data->func);
        sdio_disable_func(sdio_data->func);
        sdio_release_host(sdio_data->func);
        return ret;
    }

    /* Register interrupt handler without touching unknown chip registers */
    sdio_claim_host(sdio_data->func);
    ret = sdio_claim_irq(sdio_data->func, aml_bt_sdio_irq_handler);
    if (ret) {
        aml_bt_err(dev, "Failed to register IRQ handler: %d\n", ret);
        sdio_disable_func(sdio_data->func);
        sdio_release_host(sdio_data->func);
        return ret;
    }

    sdio_release_host(sdio_data->func);

    aml_bt_info(dev, "SDIO transport opened with flow control enabled\n");

    return 0;
}

/**
 * aml_bt_sdio_close - Close SDIO transport
 * @dev: AML BT device
 */
static int aml_bt_sdio_close(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    struct sk_buff *skb;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    aml_bt_info(dev, "Closing SDIO transport\n");

    /* Cancel pending work */
    cancel_delayed_work_sync(&sdio_data->recovery_work);

    /* Flush TX queue */
    while ((skb = skb_dequeue(&sdio_data->tx_queue)) != NULL)
        kfree_skb(skb);

    sdio_claim_host(sdio_data->func);

    /* Release interrupt handler */
    sdio_release_irq(sdio_data->func);

    /* Disable SDIO function */
    sdio_disable_func(sdio_data->func);

    sdio_release_host(sdio_data->func);

    aml_bt_info(dev, "SDIO transport closed (IRQs: %u, RX errors: %u, TX errors: %u)\n",
                sdio_data->irq_count, sdio_data->rx_errors, sdio_data->tx_errors);

    return 0;
}

/**
 * aml_bt_sdio_probe - SDIO device probe callback
 * @func: SDIO function
 * @id: Device ID
 */
static int aml_bt_sdio_probe(struct sdio_func *func,
                             const struct sdio_device_id *id)
{
    struct aml_bt_sdio_data *sdio_data;
    struct aml_bt_dev *dev;
    int ret;

    dev_info(&func->dev, "Probing SDIO device: %04x:%04x\n",
             func->vendor, func->device);

    /* Allocate device structure */
    if (id && (id->device == SDIO_PRODUCT_ID_W2L_A ||
               id->device == SDIO_PRODUCT_ID_W2L_B ||
               id->device == SDIO_PRODUCT_ID_W2L_C ||
               id->device == SDIO_PRODUCT_ID_W2L_D ||
               id->device == SDIO_PRODUCT_ID_W2L_E ||
               id->device == SDIO_PRODUCT_ID_W2L_F))
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W2L, &dev);
    else if (id && (id->device == SDIO_PRODUCT_ID_W2_A ||
                    id->device == SDIO_PRODUCT_ID_W2_B))
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W2, &dev);
    else if (id && (id->device == SDIO_PRODUCT_ID_W1U_A ||
                    id->device == SDIO_PRODUCT_ID_W1U_B ||
                    id->vendor == SDIO_VENDOR_ID_AML_EFUSE ||
                    id->vendor == SDIO_VENDOR_ID_AML))
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W1U, &dev);
    else
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W1, &dev);
    if (ret)
        return ret;

    if (dev->platform == AML_BT_W2L)
        strlcpy(dev->fw_name, "aml/w2l_bt_15p4_fw_uart.bin",
                sizeof(dev->fw_name));
    else if (dev->platform == AML_BT_W2)
        strlcpy(dev->fw_name, "aml/w2_bt_fw_uart.bin",
                sizeof(dev->fw_name));
    else if (id && id->vendor == SDIO_VENDOR_ID_AML_EFUSE)
        strlcpy(dev->fw_name, "aml/w1u_bt_fw_uart.bin",
                sizeof(dev->fw_name));
    else
        strlcpy(dev->fw_name, "aml/w1_bt_fw_uart.bin",
                sizeof(dev->fw_name));

    /* Allocate SDIO-specific data */
    sdio_data = devm_kzalloc(&func->dev, sizeof(*sdio_data), GFP_KERNEL);
    if (!sdio_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    sdio_data->func = func;
    dev->priv = sdio_data;
    dev->transport = AML_BT_SDIO;
    dev->open = aml_bt_sdio_open;
    dev->close = aml_bt_sdio_close;
    dev->send = aml_bt_sdio_send;

    /* Set up TX queue */
    skb_queue_head_init(&sdio_data->tx_queue);

    /* Initialize work handlers */
    INIT_WORK(&dev->rx_work, aml_bt_sdio_rx_work);
    INIT_WORK(&dev->tx_work, aml_bt_sdio_tx_work);
    INIT_DELAYED_WORK(&sdio_data->recovery_work, aml_bt_sdio_recovery_work);

    /* Initialize flow control counters */
    atomic_set(&sdio_data->active_rx_urbs, 0);
    atomic_set(&sdio_data->active_tx_urbs, 0);
    sdio_data->error_count = 0;

    /* Register driver data */
    dev_set_drvdata(&func->dev, dev);
    sdio_set_drvdata(func, dev);

    /* Register with HCI core */
    ret = aml_bt_register_device(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to register device: %d\n", ret);
        aml_bt_free_dev(dev);
        return ret;
    }

    aml_bt_info(dev, "SDIO device registered with flow control support\n");

    return 0;
}

/**
 * aml_bt_sdio_remove - SDIO device remove callback
 * @func: SDIO function
 */
static void aml_bt_sdio_remove(struct sdio_func *func)
{
    struct aml_bt_dev *dev = sdio_get_drvdata(func);

    if (!dev)
        return;

    aml_bt_info(dev, "SDIO device removed\n");

    /* Unregister from HCI core */
    aml_bt_unregister_device(dev);

    /* Free device */
    aml_bt_free_dev(dev);
}

static struct sdio_driver aml_bt_sdio_driver = {
    .name = "aml_bt_sdio",
    .id_table = aml_bt_sdio_table,
    .probe = aml_bt_sdio_probe,
    .remove = aml_bt_sdio_remove,
};

module_sdio_driver(aml_bt_sdio_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth SDIO Transport Driver");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);
