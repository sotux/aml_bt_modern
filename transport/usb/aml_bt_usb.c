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
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/firmware.h>
#include <linux/crc32.h>
#include <linux/pm.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../core/aml_bt.h"
#include "../core/aml_bt_hci.h"
#include "../core/aml_bt_pm.h"

#define USB_VENDOR_ID_AML_EFUSE 0x1B8E
#define USB_PRODUCT_ID_W1U_A    0x4C55
#define USB_PRODUCT_ID_W1U_B    0x0541
#define USB_PRODUCT_ID_W2_A     0x0601
#define USB_PRODUCT_ID_W2_B     0x0641
#define USB_PRODUCT_ID_W2L_A    0x0801
#define USB_PRODUCT_ID_W2L_B    0x0809
#define USB_PRODUCT_ID_W2L_C    0x0811
#define USB_PRODUCT_ID_W2L_D    0x0841
#define USB_PRODUCT_ID_W2L_E    0x0849
#define USB_PRODUCT_ID_W2L_F    0x0851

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
#define AML_BT_HCI_15P4_PKT     0x10
#define AML_BT_W2L_15P4_RX_BASE 0x702000
#define AML_BT_W2L_15P4_TX_BASE 0x703000
#define AML_BT_W2L_15P4_SIZE    0x800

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
    struct mutex usb_lock;
    struct delayed_work poll_work;
    bool firmware_started;
    unsigned int ep;

    u32 rx_event_base;
    u32 rx_data_base;
    u32 rx_type_size;
    u32 rx_event_size;
    u32 rx_data_size;
    u32 rx_type_r;
    u32 rx_event_r;
    u32 rx_data_r;
    u32 cmd_fifo_base;
    u32 cmd_fifo_size;
    u32 cmd_fifo_r;
    u32 cmd_fifo_w;
    u32 status_addr;
    u32 poll_len;
    u32 sink_mode;
    u32 rx15_r;
    u32 rx15_size;
    u8 *rx15_buf;
    bool suspended;
    
    /* URB pools for RX and TX */
    struct urb_pool rx_pool;
    struct urb_pool tx_pool;
    
    /* RX buffer and state */
    u8 *rx_buffer;
    int rx_size;
    u8 *poll_meta;
    u8 *poll_data;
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
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W1U_A) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W1U_B) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2_A) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2_B) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_A) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_B) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_C) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_D) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_E) },
    { USB_DEVICE(USB_VENDOR_ID_AML_EFUSE, USB_PRODUCT_ID_W2L_F) },
    { }  /* Terminating entry */
};

MODULE_DEVICE_TABLE(usb, aml_bt_usb_table);

#define AML_SIG_CBW                 0x43425355
#define AML_TAG_CBW                 0x5da729a0
#define AML_XFER_TO_DEVICE          0
#define AML_XFER_TO_HOST            0x80
#define AML_USB_CONTROL_MSG_TIMEOUT 3000

#define AML_USB_CMD_DOWNLOAD_WIFI   0xc1
#define AML_USB_CMD_START_WIFI      0xc2
#define AML_USB_CMD_STOP_WIFI       0xc3
#define AML_USB_CMD_READ_REG        0xc4
#define AML_USB_CMD_WRITE_REG       0xc5
#define AML_USB_CMD_READ_PACKET     0xc6
#define AML_USB_CMD_WRITE_PACKET    0xc7
#define AML_USB_CMD_WRITE_SRAM      0xc8
#define AML_USB_CMD_READ_SRAM       0xc9
#define AML_USB_CMD_DOWNLOAD_BT     0xca
#define AML_USB_CMD_GET_TX_CFM      0xcb
#define AML_USB_CMD_OTHER           0xcc

#define AML_BT_REG_DEV_RESET        0xf03058
#define AML_BT_REG_RAM_PD           0xf03050
#define AML_BT_REG_PMU_A15          0xf0303c
#define AML_BT_REG_PMU_POWER_CFG    0xf03040
#define AML_BT_REG_PMU_A16          0xf03040
#define AML_BT_REG_DF_A194          0xf06308
#define AML_BT_REG_FW_MODE          0xf000e0
#define AML_BT_REG_AON_A53          0xf000d4
#define AML_BT_REG_AON_A59          0xf000ec

#define AML_BT_W1_ICCM_ROM_SIZE     (256 * 1024)
#define AML_BT_W1_DCCM_SIZE         (64 * 1024)
#define AML_BT_W1_ICCM_BASE         0x00300000
#define AML_BT_W1_DCCM_BASE         0x00400000
#define AML_BT_W1_ADD_BASE          0x00a12800
#define AML_BT_W1_DOMAIN_REG        0x8150
#define AML_BT_W1_EVENT_BASE        0x93b260
#define AML_BT_W1_DATA_BASE         0x938000
#define AML_BT_W1_CMD_BASE          0x93c260
#define AML_BT_W1_MEM_BASE          0x93b060
#define AML_BT_W1_STATUS_ADDR       0x93d7fc
#define AML_BT_W1_POLL_LEN          2364
#define AML_BT_W1_DATA_SIZE         (1032 * 4)
#define AML_BT_W1_TYPE_SIZE         256
#define AML_BT_W1_EVENT_SIZE        2048

#define AML_BT_W2_ICCM_ROM_SIZE     (256 * 1024)
#define AML_BT_W2L_ICCM_ROM_SIZE    (384 * 1024)
#define AML_BT_W2_EVENT_BASE        0x514000
#define AML_BT_W2_DATA_BASE         0x500000
#define AML_BT_W2_CMD_BASE          0x518000
#define AML_BT_W2_MEM_BASE          0x510000
#define AML_BT_W2_STATUS_ADDR       0x5101fc
#define AML_BT_W2_MANF_DATA_ADDR    0x514970
#define AML_BT_W2_MANF_DATA_LEN     48
#define AML_BT_USB_TX_Q_NUM         8
#define AML_BT_USB_TX_Q_LEN         1032
#define AML_BT_USB_TX_Q_MAX_PRIO    0xffffffffU
#define AML_BT_USB_TX_INFO_ADDR_W1  0x93b078
#define AML_BT_USB_TX_BASE_W1       0x939020
#define AML_BT_USB_TX_INFO_ADDR_W2  0x510018
#define AML_BT_USB_TX_BASE_W2       0x508000

struct aml_bt_usb_cbw {
    u32 sig;
    u32 tag;
    u32 data_len;
    u8 flag;
    u8 lun;
    u8 len;
    u32 cdb[4];
    u8 reserved[481];
} __packed;

static unsigned int poll_ms;
module_param(poll_ms, uint, 0644);
MODULE_PARM_DESC(poll_ms, "Override USB poll interval in ms (0 = auto 8ms/1ms sink mode)");

static bool cbw_inline;
module_param(cbw_inline, bool, 0644);
MODULE_PARM_DESC(cbw_inline, "Use CBW reserved inline data for short W2 SRAM writes (default: false)");

/* Forward declarations */
static void aml_bt_usb_tx_work(struct work_struct *work);
static struct urb *urb_pool_get(struct urb_pool *pool);
static void urb_pool_put(struct urb_pool *pool, struct urb *urb);

static void aml_bt_usb_build_cbw(struct aml_bt_usb_cbw *cbw,
                                 u8 direction, u32 data_len,
                                 u8 command, u32 address,
                                 u32 data, u32 length)
{
    memset(cbw, 0, sizeof(*cbw));
    cbw->sig = cpu_to_le32(AML_SIG_CBW);
    cbw->tag = cpu_to_le32(AML_TAG_CBW);
    cbw->data_len = cpu_to_le32(data_len);
    cbw->flag = direction;
    cbw->lun = 0;
    cbw->len = 16;
    cbw->cdb[0] = cpu_to_le32(command);
    cbw->cdb[1] = cpu_to_le32(address);
    cbw->cdb[2] = cpu_to_le32(data);
    cbw->cdb[3] = cpu_to_le32(length);
}

static int aml_bt_usb_bulk_command(struct aml_bt_usb_data *usb_data,
                                   u8 direction, u32 data_len,
                                   u8 command, u32 address,
                                   u32 value, u32 length,
                                   u8 *data)
{
    struct aml_bt_usb_cbw cbw;
    unsigned int actual = 0;
    int ret;
    unsigned int ep = usb_data->ep ? usb_data->ep : 1;
    unsigned int pipe;

    mutex_lock(&usb_data->usb_lock);
    aml_bt_usb_build_cbw(&cbw, direction, data_len, command,
                         address, value, length);

    if (cbw_inline && direction == AML_XFER_TO_DEVICE && data &&
        data_len && data_len < 401 && usb_data->ep == 2) {
        memcpy(cbw.reserved + 1, data, data_len);
        cbw.reserved[479] = 0xff;
        cbw.reserved[480] = 0xff;
        pipe = usb_sndbulkpipe(usb_data->udev, ep);
        ret = usb_bulk_msg(usb_data->udev, pipe, &cbw, sizeof(cbw),
                           &actual, AML_USB_CONTROL_MSG_TIMEOUT);
        goto out;
    }

    pipe = usb_sndbulkpipe(usb_data->udev, ep);
    ret = usb_bulk_msg(usb_data->udev, pipe, &cbw, sizeof(cbw),
                       &actual, AML_USB_CONTROL_MSG_TIMEOUT);
    if (ret)
        goto out;

    if (direction == AML_XFER_TO_HOST) {
        if (data && data_len) {
            pipe = usb_rcvbulkpipe(usb_data->udev, ep);
            ret = usb_bulk_msg(usb_data->udev, pipe, data, data_len,
                               &actual, AML_USB_CONTROL_MSG_TIMEOUT);
        }
    } else if (data && data_len) {
        pipe = usb_sndbulkpipe(usb_data->udev, ep);
        ret = usb_bulk_msg(usb_data->udev, pipe, data, data_len,
                           &actual, AML_USB_CONTROL_MSG_TIMEOUT);
    }

out:
    mutex_unlock(&usb_data->usb_lock);
    return ret;
}

static int aml_bt_usb_read_word(struct aml_bt_usb_data *usb_data,
                                u32 address, u32 *value)
{
    __le32 data;
    int ret = aml_bt_usb_bulk_command(usb_data, AML_XFER_TO_HOST, 4,
                                      AML_USB_CMD_READ_REG, address,
                                      0, 4, (u8 *)&data);
    if (!ret)
        *value = le32_to_cpu(data);
    return ret;
}

static int aml_bt_usb_write_word(struct aml_bt_usb_data *usb_data,
                                 u32 address, u32 value)
{
    return aml_bt_usb_bulk_command(usb_data, AML_XFER_TO_DEVICE, 0,
                                   AML_USB_CMD_WRITE_REG, address,
                                   value, 4, NULL);
}

static int aml_bt_usb_read_sram(struct aml_bt_usb_data *usb_data,
                                u32 address, u8 *data, u32 len)
{
    if (!len || len > 20 * 1024)
        return -EINVAL;
    return aml_bt_usb_bulk_command(usb_data, AML_XFER_TO_HOST, len,
                                   AML_USB_CMD_READ_SRAM, address,
                                   0, len, data);
}

static int aml_bt_usb_write_sram(struct aml_bt_usb_data *usb_data,
                                 u32 address, const u8 *data, u32 len)
{
    if (!len || len > 20 * 1024)
        return -EINVAL;
    return aml_bt_usb_bulk_command(usb_data, AML_XFER_TO_DEVICE, len,
                                   AML_USB_CMD_WRITE_SRAM, address,
                                   0, len, (u8 *)data);
}

static int aml_bt_usb_read_reg_cb(struct aml_bt_dev *dev, u32 addr,
                                  u32 *val)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;

    if (!usb_data)
        return -ENODEV;
    return aml_bt_usb_read_word(usb_data, addr, val);
}

static int aml_bt_usb_write_reg_cb(struct aml_bt_dev *dev, u32 addr,
                                   u32 val)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;

    if (!usb_data)
        return -ENODEV;
    return aml_bt_usb_write_word(usb_data, addr, val);
}

static int aml_bt_usb_read_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                  u8 *buf, u32 len)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;

    if (!usb_data)
        return -ENODEV;
    return aml_bt_usb_read_sram(usb_data, addr, buf, len);
}

static int aml_bt_usb_write_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                   const u8 *buf, u32 len)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;

    if (!usb_data)
        return -ENODEV;
    return aml_bt_usb_write_sram(usb_data, addr, buf, len);
}

struct aml_bt_usb_wifi_pm {
    atomic_t bus_suspend_cnt;
    atomic_t drv_suspend_cnt;
    atomic_t is_shut_down;
    atomic_t wifi_enable;
    atomic_t wifi_suspend_state;
};

extern struct aml_bt_usb_wifi_pm w2_g_wifi_pm __attribute__((weak));

static int aml_bt_usb_aon_update(struct aml_bt_usb_data *usb_data, u32 addr,
                                 u32 set, u32 clear)
{
    u32 reg;
    int ret;

    ret = aml_bt_usb_read_word(usb_data, addr, &reg);
    if (ret)
        return ret;
    reg &= ~clear;
    reg |= set;
    return aml_bt_usb_write_word(usb_data, addr, reg);
}

static bool aml_bt_usb_fw_in_sleep(struct aml_bt_usb_data *usb_data)
{
    u32 reg;

    if (aml_bt_usb_read_word(usb_data, AML_BT_REG_PMU_A15, &reg))
        return false;
    return (reg & 0xf) == 0x7 || (reg & 0xf) == 0x8;
}

static int aml_bt_usb_wake_fw(struct aml_bt_usb_data *usb_data)
{
    return aml_bt_usb_aon_update(usb_data, AML_BT_REG_PMU_A16, BIT(1),
                                 BIT(0));
}

static int aml_bt_usb_powersave_clear(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    int ret, i;

    if (dev->platform == AML_BT_W2) {
        ret = aml_bt_usb_aon_update(usb_data, 0xf00060, BIT(24),
                                    BIT(27) | BIT(26));
        if (ret)
            return ret;
    } else if (dev->platform == AML_BT_W2L) {
        ret = aml_bt_usb_aon_update(usb_data, 0xf00060, BIT(24), BIT(26));
        if (ret)
            return ret;
        ret = aml_bt_usb_aon_update(usb_data, 0xf00040, 0, BIT(28));
        if (ret)
            return ret;
    } else {
        return 0;
    }

    if (aml_bt_usb_fw_in_sleep(usb_data)) {
        usleep_range(1000, 1000);
        ret = aml_bt_usb_wake_fw(usb_data);
        if (ret)
            return ret;
    }
    for (i = 0; i < 50; i++) {
        u32 reg;

        if (aml_bt_usb_read_word(usb_data, 0xf00044, &reg))
            return -EIO;
        if (!(reg & BIT(29)))
            break;
        usleep_range(20000, 20000);
    }
    return 0;
}

static int aml_bt_usb_sw_reset(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    u32 reset = dev->platform == AML_BT_W2 ?
                ((5U << 16) | 5U) : ((7U << 16) | 7U);
    int ret;

    ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_DEV_RESET, reset);
    if (ret)
        return ret;
    msleep(1);
    return aml_bt_usb_write_word(usb_data, AML_BT_REG_DEV_RESET,
                                 (4U << 16) | 4U);
}

static int aml_bt_usb_transport_suspend(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;
    struct aml_bt_usb_wifi_pm *pm;
    u32 reg;
    int ret;

    if (!usb_data)
        return -ENODEV;
    if (dev->platform == AML_BT_W1U) {
        aml_bt_sync_rc_list(dev, false);
        ret = aml_bt_usb_read_word(usb_data, 0xf000d0, &reg);
        if (ret)
            return ret;
        return aml_bt_usb_write_word(usb_data, 0xf000d0, reg | BIT(26));
    }

    if (dev->platform == AML_BT_W2) {
        pm = &w2_g_wifi_pm;
        if (pm && atomic_read(&pm->bus_suspend_cnt) != 0) {
            aml_bt_warn(dev,
                        "USB suspend skipped: WiFi bus_suspend_cnt=%d\n",
                        atomic_read(&pm->bus_suspend_cnt));
            return 0;
        }
    }
    aml_bt_sync_rc_list(dev, false);
    ret = aml_bt_usb_read_word(usb_data, 0xf00060, &reg);
    if (ret)
        return ret;
    reg &= ~BIT(25);
    reg |= BIT(26);
    return aml_bt_usb_write_word(usb_data, 0xf00060, reg);
}

static int aml_bt_usb_transport_resume(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev ? dev->priv : NULL;
    struct aml_bt_usb_wifi_pm *pm;
    u32 reg;
    int ret, i, retry;

    if (!usb_data)
        return -ENODEV;
    if (dev->platform == AML_BT_W1U) {
        ret = aml_bt_usb_read_word(usb_data, 0xf000d0, &reg);
        if (ret)
            return ret;
        return aml_bt_usb_write_word(usb_data, 0xf000d0,
                                     reg & ~BIT(26));
    }

    if (dev->platform == AML_BT_W2) {
        pm = &w2_g_wifi_pm;
        if (pm) {
            for (i = 0; i < 100; i++) {
                if (atomic_read(&pm->bus_suspend_cnt) == 0)
                    break;
                usleep_range(10000, 10000);
            }
            if (i == 100) {
                aml_bt_warn(dev, "USB resume: WiFi still suspended\n");
                return 0;
            }
        }
    }

    ret = aml_bt_usb_read_word(usb_data, 0xf00060, &reg);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, 0xf00060, reg | BIT(25));
    if (ret)
        return ret;
    usleep_range(1000, 1000);

    for (retry = 0; retry < 4; retry++) {
        ret = aml_bt_usb_read_word(usb_data, 0xf0303c, &reg);
        if (!ret && ((reg & 0xf) == 0x7 || (reg & 0xf) == 0x8)) {
            usleep_range(1000, 1000);
            if (!aml_bt_usb_read_word(usb_data, 0xf03040, &reg)) {
                reg &= ~BIT(0);
                reg |= BIT(1);
                aml_bt_usb_write_word(usb_data, 0xf03040, reg);
            }
        }
        for (i = 0; i < 6; i++) {
            if (!aml_bt_usb_read_word(usb_data, 0xf00044, &reg) &&
                !(reg & BIT(29)))
                break;
            usleep_range(10000, 10000);
        }
        if (i < 6)
            break;
    }
    if (retry == 4)
        aml_bt_warn(dev, "USB resume: BT firmware wake timeout\n");

    aml_bt_sync_rc_list(dev, true);
    return 0;
}

static u32 aml_bt_usb_le32(const u8 *p)
{
    return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static int aml_bt_usb_download_block(struct aml_bt_usb_data *usb_data,
                                     u32 target, const u8 *data, u32 len)
{
    u8 *check = NULL;
    u32 off = 0;
    u32 status;
    int ret;
    int i;

    if (usb_data->ep != 1) {
        check = kmalloc(4096, GFP_KERNEL);
        if (!check)
            return -ENOMEM;
    }

    while (off < len) {
        u32 chunk = min_t(u32, len - off, 4096);

        if (usb_data->ep == 1) {
            ret = aml_bt_usb_write_sram(usb_data, 0x938000,
                                        data + off, chunk);
            if (ret)
                goto out;
            ret = aml_bt_usb_read_word(usb_data, AML_BT_W1_STATUS_ADDR,
                                       &status);
            if (ret)
                goto out;
            status |= 1;
            ret = aml_bt_usb_write_word(usb_data, AML_BT_W1_STATUS_ADDR,
                                        status);
            if (ret)
                goto out;
            ret = aml_bt_usb_bulk_command(usb_data, AML_XFER_TO_HOST,
                                          chunk, AML_USB_CMD_OTHER,
                                          target + off, 0, chunk, NULL);
            if (ret)
                goto out;
            for (i = 0; i < 5000; i++) {
                ret = aml_bt_usb_read_word(usb_data,
                                           AML_BT_W1_STATUS_ADDR,
                                           &status);
                if (ret)
                    goto out;
                if (!(status & 1))
                    break;
                usleep_range(1000, 2000);
            }
            if (status & 1) {
                ret = -ETIMEDOUT;
                goto out;
            }
        } else {
            ret = aml_bt_usb_write_sram(usb_data, target + off,
                                        data + off, chunk);
            if (ret)
                goto out;
            ret = aml_bt_usb_read_sram(usb_data, target + off, check,
                                       chunk);
            if (ret)
                goto out;
            if (memcmp(check, data + off, chunk)) {
                ret = -EIO;
                goto out;
            }
        }
        off += chunk;
    }

    ret = 0;
out:
    kfree(check);
    return ret;
}

static int aml_bt_usb_load_firmware(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    const struct firmware *fw;
    u32 iccm_total, add_size = 0, dccm_size, hdr_size = 8;
    u32 rom_size, iccm_len, dccm_len;
    u32 reg;
    const u8 *iccm, *dccm;
    int ret;

    if (!dev->fw_name[0])
        return 0;

    ret = request_firmware(&fw, dev->fw_name, dev->dev);
    if (ret) {
        aml_bt_err(dev, "Failed to load firmware '%s': %d\n",
                   dev->fw_name, ret);
        return ret;
    }
    if (fw->size < 8) {
        ret = -EINVAL;
        goto out;
    }

    if (dev->platform == AML_BT_W1U) {
        if (fw->size < 12) {
            ret = -EINVAL;
            goto out;
        }
        iccm_total = aml_bt_usb_le32(fw->data);
        add_size = aml_bt_usb_le32(fw->data + 4);
        dccm_size = aml_bt_usb_le32(fw->data + 8);
        if (dccm_size == 0x0cc0006f) {
            dccm_size = add_size;
            add_size = 0;
            hdr_size = 8;
        } else {
            hdr_size = 12;
        }
        rom_size = AML_BT_W1_ICCM_ROM_SIZE;
    } else {
        iccm_total = aml_bt_usb_le32(fw->data);
        dccm_size = aml_bt_usb_le32(fw->data + 4);
        rom_size = dev->platform == AML_BT_W2L ?
                   AML_BT_W2L_ICCM_ROM_SIZE : AML_BT_W2_ICCM_ROM_SIZE;
    }

    ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_RAM_PD, 0);
    if (ret)
        goto out;

    if (dev->platform == AML_BT_W1U) {
        ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_DEV_RESET, 0x7);
        if (ret)
            goto out;
    }

    if (fw->size < hdr_size + iccm_total + add_size + dccm_size) {
        aml_bt_err(dev, "Firmware truncated: %zu\n", fw->size);
        ret = -EINVAL;
        goto out;
    }

    iccm_len = iccm_total > rom_size ? iccm_total - rom_size : 0;
    dccm_len = dccm_size;
    iccm = fw->data + hdr_size + rom_size;
    dccm = fw->data + hdr_size + iccm_total + add_size;

    ret = aml_bt_usb_download_block(usb_data,
                                    AML_BT_W1_ICCM_BASE + rom_size,
                                    iccm, iccm_len);
    if (ret)
        goto out;
    ret = aml_bt_usb_download_block(usb_data,
                                    AML_BT_W1_DCCM_BASE,
                                    dccm, dccm_len);
    if (ret)
        goto out;

    if (dev->platform == AML_BT_W1U) {
        ret = aml_bt_usb_read_word(usb_data,
                                   AML_BT_REG_PMU_POWER_CFG, &reg);
        if (ret)
            goto out;
        reg &= 0xeddfffff;
        reg |= (dev->config.antenna << 28) |
               (dev->config.bt_sink << 25) |
               (dev->config.can_switch_sbt << 21);
        ret = aml_bt_usb_write_word(usb_data,
                                    AML_BT_REG_PMU_POWER_CFG, reg);
        if (ret)
            goto out;
        ret = aml_bt_usb_read_word(usb_data, AML_BT_REG_AON_A53, &reg);
        if (ret)
            goto out;
        reg &= 0xff7fffff;
        reg |= (dev->config.system & 1) << 23;
        ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_AON_A53, reg);
        if (ret)
            goto out;
    } else {
        ret = aml_bt_usb_read_word(usb_data, AML_BT_REG_DF_A194, &reg);
        if (ret)
            goto out;
        reg &= ~0x3U;
        reg |= dev->config.isolation & 0x3;
        ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_DF_A194, reg);
        if (ret)
            goto out;

        if (dev->platform == AML_BT_W2L) {
            ret = aml_bt_usb_read_word(usb_data,
                                       AML_BT_REG_FW_MODE, &reg);
            if (ret)
                goto out;
            reg &= ~0x3U;
            reg |= dev->config.firmware_mode & 0x3;
            ret = aml_bt_usb_write_word(usb_data,
                                        AML_BT_REG_FW_MODE, reg);
            if (ret)
                goto out;
        }

        ret = aml_bt_usb_read_word(usb_data,
                                   AML_BT_REG_PMU_POWER_CFG, &reg);
        if (ret)
            goto out;
        reg &= 0xedffffff;
        reg |= (dev->config.antenna << 28) |
               (dev->config.bt_sink << 25);
        ret = aml_bt_usb_write_word(usb_data,
                                    AML_BT_REG_PMU_POWER_CFG, reg);
        if (ret)
            goto out;

        ret = aml_bt_usb_read_word(usb_data, AML_BT_REG_AON_A53, &reg);
        if (ret)
            goto out;
        if (dev->platform == AML_BT_W2L) {
            reg &= 0xffcf0000;
            reg |= (dev->config.pin_mux << 20) |
                   (dev->config.factory << 21);
        } else {
            reg &= 0xff4f0000;
            reg |= (dev->config.pin_mux << 20) |
                   (dev->config.factory << 21) |
                   (dev->config.system << 23);
        }
        reg |= ((dev->config.edr_digit_gain & 0xff) << 8) |
               (dev->config.br_digit_gain & 0xff);
        ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_AON_A53, reg);
        if (ret)
            goto out;

        ret = aml_bt_usb_read_word(usb_data, AML_BT_REG_AON_A59, &reg);
        if (ret)
            goto out;
        reg &= ~0x3U;
        reg |= dev->config.fwlog & 0x3;
        ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_AON_A59, reg);
        if (ret)
            goto out;

        if (dev->platform == AML_BT_W2) {
            ret = aml_bt_usb_write_sram(usb_data,
                                        AML_BT_W2_MANF_DATA_ADDR,
                                        dev->config.manf_data,
                                        AML_BT_W2_MANF_DATA_LEN);
            if (ret)
                goto out;
        }
    }

    aml_bt_info(dev, "Amlogic firmware downloaded (ICCM=%#x DCCM=%#x)\n",
                iccm_len, dccm_len);
    ret = 0;

out:
    release_firmware(fw);
    return ret;
}

static int aml_bt_usb_init_rings(struct aml_bt_dev *dev)
{
    struct aml_bt_usb_data *usb_data = dev->priv;
    u32 event_base = usb_data->rx_event_base;
    u32 mem_base = usb_data->ep == 1 ? AML_BT_W1_MEM_BASE :
                                       AML_BT_W2_MEM_BASE;
    u32 tx_info_addr = usb_data->ep == 1 ?
                       AML_BT_USB_TX_INFO_ADDR_W1 :
                       AML_BT_USB_TX_INFO_ADDR_W2;
    __le32 tx_info[AML_BT_USB_TX_Q_NUM * 4];
    u32 status;
    int i, ret;

    ret = aml_bt_usb_read_word(usb_data, usb_data->status_addr, &status);
    if (ret)
        return ret;
    status |= BIT(1);
    ret = aml_bt_usb_write_word(usb_data, usb_data->status_addr, status);
    if (ret)
        return ret;

    ret = aml_bt_usb_write_word(usb_data, event_base + 0x00, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, event_base + 0x04, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, event_base + 0x0c, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, event_base + 0x10, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, event_base + 0x20, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, event_base + 0x24, 0);
    if (ret)
        return ret;
    if (dev->platform == AML_BT_W2L) {
        ret = aml_bt_usb_write_word(usb_data, event_base + 0x08, 0);
        if (ret)
            return ret;
        ret = aml_bt_usb_write_word(usb_data, event_base + 0x1c, 0);
        if (ret)
            return ret;
        ret = aml_bt_usb_write_word(usb_data, event_base + 0x28, 0);
        if (ret)
            return ret;
        ret = aml_bt_usb_write_word(usb_data, event_base + 0x2c, 0);
        if (ret)
            return ret;
    }
    ret = aml_bt_usb_write_word(usb_data, mem_base + 0x00, 0);
    if (ret)
        return ret;
    ret = aml_bt_usb_write_word(usb_data, mem_base + 0x04, 0);
    if (ret)
        return ret;

    memset(tx_info, 0, sizeof(tx_info));
    for (i = 0; i < AML_BT_USB_TX_Q_NUM; i++) {
        tx_info[i * 4] = cpu_to_le32(AML_BT_USB_TX_Q_MAX_PRIO);
        tx_info[i * 4 + 1] = 0;
        tx_info[i * 4 + 2] = 0;
    }
    ret = aml_bt_usb_write_sram(usb_data, tx_info_addr,
                                (u8 *)tx_info, sizeof(tx_info));
    if (ret)
        return ret;

    ret = aml_bt_usb_read_word(usb_data, usb_data->status_addr, &status);
    if (ret)
        return ret;
    status &= ~BIT(1);
    ret = aml_bt_usb_write_word(usb_data, usb_data->status_addr, status);
    if (ret)
        return ret;

    usb_data->rx_type_r = 0;
    usb_data->rx_event_r = 0;
    usb_data->rx_data_r = 0;
    usb_data->cmd_fifo_r = 0;
    usb_data->cmd_fifo_w = 0;
    return 0;
}

static u32 aml_bt_usb_ring_diff(u32 r, u32 w, u32 size)
{
    if (w >= r)
        return w - r;
    return size - r + w;
}

static u32 aml_bt_usb_ring_next(u32 r, u32 consumed, u32 size)
{
    return (r + consumed) % size;
}

static u32 aml_bt_usb_ring_space(u32 r, u32 w, u32 size)
{
    u32 used;

    if (w >= r)
        used = w - r;
    else
        used = size - (r - w);
    if (used >= size)
        return 0;
    return size - used - 1;
}

static unsigned long aml_bt_usb_poll_delay(struct aml_bt_usb_data *data)
{
    unsigned int ms = READ_ONCE(poll_ms);

    if (!ms)
        ms = data->sink_mode ? 1 : 8;
    return max_t(unsigned long, 1, msecs_to_jiffies(ms));
}

static void aml_bt_usb_deliver_event(struct aml_bt_dev *dev,
                                     const u8 *packet, u32 packet_len)
{
    struct sk_buff *skb;

    if (packet_len < 2)
        return;
    skb = bt_skb_alloc(packet_len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, packet_len);
    hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
    if (packet_len >= 2)
        aml_bt_cmd_process_event(dev, packet[0], skb);
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_usb_deliver_acl(struct aml_bt_dev *dev,
                                   const u8 *packet, u32 packet_len)
{
    struct sk_buff *skb;

    if (packet_len < 4)
        return;
    skb = bt_skb_alloc(packet_len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, packet_len);
    hci_skb_pkt_type(skb) = HCI_ACLDATA_PKT;
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_usb_deliver_sco(struct aml_bt_dev *dev,
                                   const u8 *packet, u32 packet_len)
{
    struct sk_buff *skb;

    if (packet_len < 3)
        return;
    skb = bt_skb_alloc(packet_len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, packet_len);
    hci_skb_pkt_type(skb) = HCI_SCODATA_PKT;
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_usb_deliver_15p4(struct aml_bt_dev *dev,
                                    const u8 *packet, u32 packet_len)
{
    aml_bt_coex_rx_15p4(dev, packet, packet_len);
}

static void aml_bt_usb_poll_work(struct work_struct *work)
{
    struct aml_bt_usb_data *usb_data =
        container_of(work, struct aml_bt_usb_data, poll_work.work);
    struct aml_bt_dev *dev = usb_get_intfdata(usb_data->intf);
    u8 *meta = usb_data->poll_meta;
    u8 *type_ring = meta + 0x3c;
    u8 *event_ring = meta + 0x13c;
    u8 *data_ring = usb_data->poll_data;
    u32 type_r, type_w, event_w, data_w, rx15_w = 0;
    u32 type_diff, event_diff, data_diff, rx15_diff = 0;
    u32 i;
    int ret;

    if (!dev || !usb_data->firmware_started || !meta || !data_ring ||
        usb_data->suspended)
        return;

    ret = aml_bt_usb_read_sram(usb_data, usb_data->rx_event_base,
                               meta, usb_data->poll_len);
    if (ret) {
        usb_data->rx_errors++;
        if (usb_data->rx_errors > 10)
            aml_bt_dev_reset(dev);
        goto resched;
    }

    type_w = get_unaligned_le32(meta + 32);
    event_w = get_unaligned_le32(meta + 36);
    data_w = get_unaligned_le32(meta + 16);
    usb_data->sink_mode = get_unaligned_le32(meta + 20);
    type_r = usb_data->rx_type_r;

    type_diff = aml_bt_usb_ring_diff(type_r, type_w,
                                     usb_data->rx_type_size);
    if (type_diff) {
        u32 type_count = type_diff & ~3U;
        u32 type_off = type_r % usb_data->rx_type_size;
        {
            event_diff = aml_bt_usb_ring_diff(usb_data->rx_event_r,
                                              event_w,
                                              usb_data->rx_event_size);
            data_diff = aml_bt_usb_ring_diff(usb_data->rx_data_r,
                                             data_w,
                                             usb_data->rx_data_size);
            if (data_diff)
                aml_bt_usb_read_sram(usb_data,
                                     usb_data->rx_data_base,
                                     data_ring,
                                     usb_data->rx_data_size);

            if (usb_data->ep == 2 && dev->platform == AML_BT_W2L &&
                usb_data->rx15_size) {
                rx15_w = get_unaligned_le32(meta + 28);
                rx15_diff = aml_bt_usb_ring_diff(usb_data->rx15_r,
                                                 rx15_w,
                                                 usb_data->rx15_size);
                if (rx15_diff &&
                    aml_bt_usb_read_sram(usb_data,
                                         AML_BT_W2L_15P4_RX_BASE,
                                         usb_data->rx15_buf,
                                         usb_data->rx15_size))
                    goto update;
            }

            u32 type_consumed = 0;
            for (i = 0; i < type_count; i += 4) {
                u8 type = type_ring[(type_off + i) &
                                    (usb_data->rx_type_size - 1)];
                if (type == HCI_EVENT_PKT) {
                    u32 evt_off = usb_data->rx_event_r %
                                  usb_data->rx_event_size;
                    u8 code, param_len;
                    u32 consumed;
                    if (evt_off >= usb_data->rx_event_size)
                        break;
                    code = event_ring[(evt_off + 1) %
                                      usb_data->rx_event_size];
                    param_len = event_ring[(evt_off + 2) %
                                           usb_data->rx_event_size];
                    consumed = (3 + param_len + 3) & ~3U;
                    if (consumed > event_diff)
                        break;
                    {
                        u8 *pkt = kmalloc(2 + param_len, GFP_ATOMIC);
                        if (pkt) {
                            u32 j;
                            pkt[0] = code;
                            pkt[1] = param_len;
                            for (j = 0; j < param_len; j++)
                                pkt[2 + j] =
                                    event_ring[(evt_off + 3 + j) %
                                               usb_data->rx_event_size];
                            aml_bt_usb_deliver_event(dev, pkt,
                                                     2 + param_len);
                            kfree(pkt);
                        }
                    }
                    usb_data->rx_event_r =
                        aml_bt_usb_ring_next(usb_data->rx_event_r,
                                             consumed,
                                             usb_data->rx_event_size);
                    event_diff -= consumed;
                    type_consumed += 4;
                } else if (type == HCI_ACLDATA_PKT ||
                           type == HCI_SCODATA_PKT) {
                    u32 data_off = usb_data->rx_data_r %
                                   usb_data->rx_data_size;
                    u16 dlen;
                    u32 record_len, consumed;
                    u16 handle;
                    u32 j;
                    u8 *pkt;

                    handle = ((u16)data_ring[(data_off + 4) %
                                             usb_data->rx_data_size]) |
                             ((u16)data_ring[(data_off + 5) %
                                             usb_data->rx_data_size] << 8);
                    dlen = ((u16)data_ring[(data_off + 6) %
                                           usb_data->rx_data_size]) |
                           ((u16)data_ring[(data_off + 7) %
                                           usb_data->rx_data_size] << 8);
                    record_len = 8 + dlen;
                    consumed = (record_len + 3) & ~3U;
                    if (consumed > data_diff)
                        break;
                    pkt = kmalloc(4 + dlen, GFP_ATOMIC);
                    if (pkt) {
                        put_unaligned_le16(handle, pkt);
                        put_unaligned_le16(dlen, pkt + 2);
                        for (j = 0; j < dlen; j++)
                            pkt[4 + j] =
                                data_ring[(data_off + 8 + j) %
                                          usb_data->rx_data_size];
                        if (type == HCI_SCODATA_PKT)
                            aml_bt_usb_deliver_sco(dev, pkt,
                                                   4 + dlen);
                        else
                            aml_bt_usb_deliver_acl(dev, pkt,
                                                   4 + dlen);
                        kfree(pkt);
                    }
                    usb_data->rx_data_r =
                        aml_bt_usb_ring_next(usb_data->rx_data_r,
                                             consumed,
                                             usb_data->rx_data_size);
                    data_diff -= consumed;
                    type_consumed += 4;
                } else if (type == AML_BT_HCI_15P4_PKT &&
                           usb_data->rx15_size &&
                           dev->platform == AML_BT_W2L) {
                    u32 off = usb_data->rx15_r % usb_data->rx15_size;
                    u32 field = usb_data->rx15_buf[(off + 3) %
                                                   usb_data->rx15_size] |
                                ((u32)usb_data->rx15_buf[(off + 4) %
                                                     usb_data->rx15_size] << 8);
                    u32 total = (7 + field + 3) & ~3U;
                    u8 *pkt;
                    u32 j;

                    if (!rx15_diff || total > rx15_diff)
                        break;
                    pkt = kmalloc(total - 1, GFP_ATOMIC);
                    if (pkt) {
                        for (j = 0; j < total - 1; j++)
                            pkt[j] = usb_data->rx15_buf[(off + 1 + j) %
                                                        usb_data->rx15_size];
                        aml_bt_usb_deliver_15p4(dev, pkt, total - 1);
                        kfree(pkt);
                    }
                    usb_data->rx15_r =
                        aml_bt_usb_ring_next(usb_data->rx15_r, total,
                                             usb_data->rx15_size);
                    rx15_diff -= total;
                    type_consumed += 4;
                } else {
                    type_consumed += 4;
                }
            }
            usb_data->rx_type_r =
                aml_bt_usb_ring_next(type_r, type_consumed,
                                     usb_data->rx_type_size);
        }
    }

update:
    {
        __le32 read_pointers[4];
        read_pointers[0] = cpu_to_le32(usb_data->rx_type_r);
        read_pointers[1] = cpu_to_le32(usb_data->rx_event_r);
        read_pointers[2] = cpu_to_le32(usb_data->rx15_r);
        read_pointers[3] = cpu_to_le32(usb_data->rx_data_r);
        aml_bt_usb_write_sram(usb_data, usb_data->rx_event_base,
                              (u8 *)read_pointers, sizeof(read_pointers));
    }

resched:
    if (usb_data->firmware_started && !usb_data->suspended) {
        if (!skb_queue_empty(&usb_data->tx_queue))
            queue_work(system_wq, &usb_data->tx_work);
        queue_delayed_work(system_wq, &usb_data->poll_work,
                           aml_bt_usb_poll_delay(usb_data));
    }
}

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
    struct aml_bt_usb_data *usb_data =
        container_of(work, struct aml_bt_usb_data, tx_work);
    struct sk_buff *skb;
    struct aml_bt_dev *dev;

    if (!usb_data || !usb_data->intf)
        return;
    dev = usb_get_intfdata(usb_data->intf);
    if (!dev)
        return;

    while (!skb_queue_empty(&usb_data->tx_queue)) {
        skb = skb_dequeue(&usb_data->tx_queue);
        if (!skb)
            break;

        switch (bt_cb(skb)->pkt_type) {
        case HCI_COMMAND_PKT: {
            u32 r, w;
            u32 aligned = (skb->len + 3) & ~3U;
            u32 space;
            u32 first, off;
            u8 *buf = kzalloc(aligned, GFP_ATOMIC);
            if (!buf) {
                kfree_skb(skb);
                break;
            }
            memcpy(buf, skb->data, skb->len);
            if (aml_bt_usb_read_word(usb_data,
                                     usb_data->ep == 1 ?
                                     0x93b060 : 0x510000,
                                     &r) ||
                aml_bt_usb_read_word(usb_data,
                                     usb_data->ep == 1 ?
                                     0x93b064 : 0x510004,
                                     &w)) {
                kfree(buf);
                kfree_skb(skb);
                continue;
            }
            usb_data->cmd_fifo_r = r;
            usb_data->cmd_fifo_w = w;
            space = aml_bt_usb_ring_space(r, w,
                                          usb_data->cmd_fifo_size);
            if (aligned > space) {
                aml_bt_err(dev, "Amlogic command FIFO full\n");
                kfree(buf);
                skb_queue_head(&usb_data->tx_queue, skb);
                queue_delayed_work(system_wq, &usb_data->poll_work,
                                   aml_bt_usb_poll_delay(usb_data));
                goto tx_done;
            }
            off = w % usb_data->cmd_fifo_size;
            first = min_t(u32, aligned,
                          usb_data->cmd_fifo_size - off);
            if (aml_bt_usb_write_sram(usb_data,
                                      usb_data->cmd_fifo_base + off,
                                      buf, first)) {
                kfree(buf);
                kfree_skb(skb);
                break;
            }
            if (first < aligned &&
                aml_bt_usb_write_sram(usb_data,
                                      usb_data->cmd_fifo_base,
                                      buf + first,
                                      aligned - first)) {
                kfree(buf);
                kfree_skb(skb);
                break;
            }
            usb_data->cmd_fifo_w =
                aml_bt_usb_ring_next(usb_data->cmd_fifo_w,
                                     aligned,
                                     usb_data->cmd_fifo_size);
            aml_bt_usb_write_word(usb_data,
                                  usb_data->ep == 1 ?
                                  0x93b064 : 0x510004,
                                  usb_data->cmd_fifo_w);
            kfree(buf);
            kfree_skb(skb);
            break;
        }
        case AML_BT_HCI_15P4_PKT:
        case 0xff: {
            u32 aligned = (skb->len + 3) & ~3U;
            u32 r, w, off, first, space;
            u8 *buf;
            if (usb_data->ep != 2 || dev->platform != AML_BT_W2L) {
                kfree_skb(skb);
                break;
            }
            buf = kmemdup(skb->data, skb->len, GFP_ATOMIC);
            if (!buf) {
                kfree_skb(skb);
                break;
            }
            if (aligned > skb->len)
                memset(buf + skb->len, 0, aligned - skb->len);
            if (!aml_bt_usb_read_word(usb_data, 0x514028, &r) &&
                !aml_bt_usb_read_word(usb_data, 0x51402c, &w)) {
                space = aml_bt_usb_ring_space(r & 0x7ff, w & 0x7ff,
                                              AML_BT_W2L_15P4_SIZE);
                if (aligned > space) {
                    skb_queue_head(&usb_data->tx_queue, skb);
                    queue_delayed_work(system_wq, &usb_data->poll_work,
                                       aml_bt_usb_poll_delay(usb_data));
                    kfree(buf);
                    goto tx_done;
                }
                off = w & 0x7ff;
                first = min_t(u32, aligned, 0x800 - off);
                aml_bt_usb_write_sram(usb_data,
                                      AML_BT_W2L_15P4_TX_BASE + off,
                                      buf, first);
                if (first < aligned)
                    aml_bt_usb_write_sram(usb_data,
                                          AML_BT_W2L_15P4_TX_BASE,
                                          buf + first, aligned - first);
                w = (w + aligned) & 0x7ff;
                aml_bt_usb_write_word(usb_data, 0x51402c, w);
            }
            kfree(buf);
            kfree_skb(skb);
            break;
        }
        case HCI_ACLDATA_PKT:
        case HCI_SCODATA_PKT: {
            u32 i, slot = 8;
            u32 tx_base = usb_data->ep == 1 ? 0x939020 : 0x508000;
            u32 info_base = usb_data->ep == 1 ? 0x93b078 : 0x510018;
            u32 status;
            u32 handle = 0;
            u32 aligned = (skb->len + 3) & ~3U;
            u8 *buf = kzalloc(aligned, GFP_ATOMIC);

            if (!buf) {
                kfree_skb(skb);
                break;
            }
            memcpy(buf, skb->data, skb->len);
            if (skb->len >= 2)
                handle = get_unaligned_le16(skb->data) & 0xfff;

            for (i = 0; i < 8; i++) {
                if (aml_bt_usb_read_word(usb_data,
                                         info_base + i * 16 + 8,
                                         &status))
                    status = 1;
                if (status == 0) {
                    slot = i;
                    break;
                }
                if (status == 2) {
                    aml_bt_usb_write_word(usb_data,
                                          info_base + i * 16 + 8,
                                          0);
                }
            }
            if (slot < 8) {
                aml_bt_usb_write_sram(usb_data,
                                      tx_base + slot * 1032,
                                      buf, aligned);
                aml_bt_usb_write_word(usb_data,
                                      info_base + slot * 16,
                                      0xffffffff);
                aml_bt_usb_write_word(usb_data,
                                      info_base + slot * 16 + 4,
                                      handle);
                aml_bt_usb_write_word(usb_data,
                                      info_base + slot * 16 + 8,
                                      1);
            } else {
                aml_bt_err(dev, "Amlogic TX queue full\n");
                skb_queue_head(&usb_data->tx_queue, skb);
                queue_delayed_work(system_wq, &usb_data->poll_work,
                                   aml_bt_usb_poll_delay(usb_data));
                kfree(buf);
                goto tx_done;
            }
            kfree(buf);
            kfree_skb(skb);
            break;
        }
        default:
            aml_bt_warn(dev, "Unknown packet type: %d\n", bt_cb(skb)->pkt_type);
            kfree_skb(skb);
            continue;
        }
    }
tx_done:
    return;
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
    int ret;

    if (!usb_data || !usb_data->udev)
        return -ENODEV;

    aml_bt_info(dev, "Opening USB transport\n");
    mutex_lock(&usb_data->usb_lock);
    skb_queue_head_init(&usb_data->tx_queue);
    INIT_WORK(&usb_data->tx_work, aml_bt_usb_tx_work);
    INIT_DELAYED_WORK(&usb_data->poll_work, aml_bt_usb_poll_work);
    mutex_unlock(&usb_data->usb_lock);

    if (dev->platform == AML_BT_W1U) {
        usb_data->ep = 1;
        usb_data->rx_event_base = AML_BT_W1_EVENT_BASE;
        usb_data->rx_data_base = AML_BT_W1_DATA_BASE;
        usb_data->rx_type_size = AML_BT_W1_TYPE_SIZE;
        usb_data->rx_event_size = AML_BT_W1_EVENT_SIZE;
        usb_data->rx_data_size = AML_BT_W1_DATA_SIZE;
        usb_data->cmd_fifo_base = AML_BT_W1_CMD_BASE;
        usb_data->cmd_fifo_size = 2048;
        usb_data->status_addr = AML_BT_W1_STATUS_ADDR;
        usb_data->poll_len = AML_BT_W1_POLL_LEN;
    } else {
        usb_data->ep = 2;
        usb_data->rx_event_base = AML_BT_W2_EVENT_BASE;
        usb_data->rx_data_base = AML_BT_W2_DATA_BASE;
        usb_data->rx_type_size = 256;
        usb_data->rx_event_size = 2048;
        usb_data->rx_data_size = 4128;
        usb_data->cmd_fifo_base = AML_BT_W2_CMD_BASE;
        usb_data->cmd_fifo_size = 4096;
        usb_data->status_addr = AML_BT_W2_STATUS_ADDR;
        usb_data->poll_len = 2364;
    }

    if (dev->platform == AML_BT_W2 || dev->platform == AML_BT_W2L) {
        ret = aml_bt_usb_powersave_clear(dev);
        if (ret)
            return ret;
    }

    if (dev->platform == AML_BT_W1U) {
        ret = aml_bt_usb_sw_reset(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_load_firmware(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_init_rings(dev);
        if (ret)
            return ret;
    } else if (dev->platform == AML_BT_W2) {
        ret = aml_bt_usb_sw_reset(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_init_rings(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_load_firmware(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_aon_update(usb_data, 0xf000d0, BIT(0), 0);
        if (ret)
            return ret;
    } else {
        ret = aml_bt_usb_init_rings(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_sw_reset(dev);
        if (ret)
            return ret;
        ret = aml_bt_usb_load_firmware(dev);
        if (ret)
            return ret;
    }

    ret = aml_bt_usb_write_word(usb_data, AML_BT_REG_DEV_RESET, 0);
    if (ret)
        return ret;
    msleep(50);

    usb_data->suspended = false;
    usb_data->rx15_r = 0;
    usb_data->firmware_started = true;
    queue_delayed_work(system_wq, &usb_data->poll_work,
                       aml_bt_usb_poll_delay(usb_data));
    aml_bt_info(dev, "USB transport opened with legacy Amlogic protocol\n");
    return 0;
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

    usb_data->firmware_started = false;
    cancel_delayed_work_sync(&usb_data->poll_work);
    cancel_work_sync(&usb_data->tx_work);

    while ((skb = skb_dequeue(&usb_data->tx_queue)) != NULL)
        kfree_skb(skb);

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
    if (id && (id->idProduct == USB_PRODUCT_ID_W2L_A ||
               id->idProduct == USB_PRODUCT_ID_W2L_B ||
               id->idProduct == USB_PRODUCT_ID_W2L_C ||
               id->idProduct == USB_PRODUCT_ID_W2L_D ||
               id->idProduct == USB_PRODUCT_ID_W2L_E ||
               id->idProduct == USB_PRODUCT_ID_W2L_F))
        ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W2L, &dev);
    else if (id && (id->idProduct == USB_PRODUCT_ID_W2_A ||
                    id->idProduct == USB_PRODUCT_ID_W2_B))
        ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W2, &dev);
    else
        ret = aml_bt_alloc_dev(&intf->dev, AML_BT_W1U, &dev);
    if (ret)
        return ret;

    if (dev->platform == AML_BT_W2L)
        strlcpy(dev->fw_name, "aml/w2l_bt_15p4_fw_usb.bin",
                sizeof(dev->fw_name));
    else if (dev->platform == AML_BT_W2)
        strlcpy(dev->fw_name, "aml/w2_bt_fw_usb.bin",
                sizeof(dev->fw_name));
    else
        strlcpy(dev->fw_name, "aml/w1u_bt_fw_usb.bin",
                sizeof(dev->fw_name));

    /* Allocate USB-specific data */
    usb_data = devm_kzalloc(&intf->dev, sizeof(*usb_data), GFP_KERNEL);
    if (!usb_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    usb_data->udev = usb_get_dev(udev);
    usb_data->intf = intf;
    mutex_init(&usb_data->usb_lock);
    usb_data->poll_meta = devm_kmalloc(&intf->dev, 2364, GFP_KERNEL);
    usb_data->poll_data = devm_kmalloc(&intf->dev, 4128, GFP_KERNEL);
    usb_data->rx15_size = AML_BT_W2L_15P4_SIZE;
    usb_data->rx15_buf = devm_kmalloc(&intf->dev, usb_data->rx15_size,
                                      GFP_KERNEL);
    if (!usb_data->poll_meta || !usb_data->poll_data ||
        !usb_data->rx15_buf) {
        usb_put_dev(udev);
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    /* Initialize flow control */
    atomic_set(&usb_data->rx_active_urbs, 0);
    atomic_set(&usb_data->tx_active_urbs, 0);

    dev->priv = usb_data;
    dev->transport = AML_BT_USB;
    dev->open = aml_bt_usb_open;
    dev->close = aml_bt_usb_close;
    dev->send = aml_bt_usb_send;
    dev->read_reg = aml_bt_usb_read_reg_cb;
    dev->write_reg = aml_bt_usb_write_reg_cb;
    dev->read_mem = aml_bt_usb_read_mem_cb;
    dev->write_mem = aml_bt_usb_write_mem_cb;
    dev->transport_suspend = aml_bt_usb_transport_suspend;
    dev->transport_resume = aml_bt_usb_transport_resume;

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
    if (usb_data) {
        usb_data->firmware_started = false;
        cancel_delayed_work_sync(&usb_data->poll_work);
        cancel_work_sync(&usb_data->tx_work);
    }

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

static int aml_bt_usb_suspend(struct usb_interface *intf,
                               pm_message_t message)
{
    struct aml_bt_dev *dev = usb_get_intfdata(intf);
    struct aml_bt_usb_data *usb_data;
    int ret;

    if (!dev)
        return 0;
    usb_data = dev->priv;
    ret = aml_bt_suspend(&intf->dev);
    if (usb_data) {
        usb_data->suspended = true;
        cancel_delayed_work_sync(&usb_data->poll_work);
    }
    return ret;
}

static int aml_bt_usb_resume(struct usb_interface *intf)
{
    struct aml_bt_dev *dev = usb_get_intfdata(intf);
    struct aml_bt_usb_data *usb_data;
    int ret;

    if (!dev)
        return 0;
    usb_data = dev->priv;
    if (usb_data) {
        usb_data->suspended = false;
        if (usb_data->firmware_started)
            queue_delayed_work(system_wq, &usb_data->poll_work,
                               aml_bt_usb_poll_delay(usb_data));
    }
    ret = aml_bt_resume(&intf->dev);
    if (ret)
        aml_bt_warn(dev, "USB resume failed: %d\n", ret);
    return 0;
}

static int aml_bt_usb_reset_resume(struct usb_interface *intf)
{
    return aml_bt_usb_resume(intf);
}

static struct usb_driver aml_bt_usb_driver = {
    .name = "aml_bt_usb",
    .probe = aml_bt_usb_probe,
    .disconnect = aml_bt_usb_disconnect,
    .suspend = aml_bt_usb_suspend,
    .resume = aml_bt_usb_resume,
    .reset_resume = aml_bt_usb_reset_resume,
    .id_table = aml_bt_usb_table,
};

module_usb_driver(aml_bt_usb_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth USB Transport Driver");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);
