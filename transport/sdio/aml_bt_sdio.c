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
#include <linux/mmc/card.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/pm.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../core/aml_bt.h"
#include "../core/aml_bt_hci.h"
#include "../core/aml_bt_pm.h"
#include "../uart/aml_bt_uart.h"

/* SDIO device IDs */
#define HCI_15P4_PKT            0x10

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

#define AML_BT_REG_DEV_RESET        0xf03058
#define AML_BT_REG_RAM_PD           0xf03050
#define AML_BT_REG_PMU_POWER_CFG    0xf03040
#define AML_BT_REG_DF_A194          0xf06308
#define AML_BT_REG_FW_MODE          0xf000e0
#define AML_BT_REG_AON_A53          0xf000d4
#define AML_BT_REG_AON_A59          0xf000ec
#define AML_BT_REG_PMU_A15          0xf0303c
#define AML_BT_REG_PMU_A16          0xf03040

#define AML_BT_W1_ICCM_ROM_SIZE     (256 * 1024)
#define AML_BT_W1_DCCM_SIZE         (64 * 1024)
#define AML_BT_W1_ICCM_BASE         0x00300000
#define AML_BT_W1_DCCM_BASE         0x00400000
#define AML_BT_W1_ADD_BASE          0x00a12800
#define AML_BT_W1_EVENT_BASE        0x93b260
#define AML_BT_W1_DATA_BASE         0x938000
#define AML_BT_W1_CMD_BASE          0x93c260
#define AML_BT_W2_EVENT_BASE        0x514000
#define AML_BT_W2_DATA_BASE         0x500000
#define AML_BT_W2_CMD_BASE          0x518000

/* Device private data for SDIO */
struct aml_bt_sdio_data {
    struct sdio_func *func;
    struct sdio_func *bt_func;
    struct sdio_func *map_func;
    struct sdio_func *sram_func;
    struct mutex sdio_lock;
    struct delayed_work poll_work;
    bool firmware_started;
    bool ring_debug_logged;
    bool hci_via_uart;
    u32 bt_base_reg;
    u32 sram_base_reg;
    u32 misc_ctrl_reg;
    u32 bt_misc_disable_bit;
    u32 rx_event_base;
    u32 rx_data_base;
    u32 rx_type_size;
    u32 rx_event_size;
    u32 rx_data_size;
    /* Ring pointers are offsets relative to each ring start (0..size-1),
     * matching the firmware/vendor convention.
     */
    u32 rx_type_r;
    u32 rx_event_r;
    u32 rx_data_r;
    u32 rx15_r;
    u32 rx15_size;
    u8 *rx15_buf;
    u32 cmd_fifo_base;
    u32 cmd_fifo_size;
    u32 cmd_fifo_r;
    u32 cmd_fifo_w;

    /* Ring work buffers (kept off the kernel stack) */
    u8 *rx_meta_buf;
    u8 *rx_type_buf;
    u8 *rx_event_buf;
    u8 *rx_data_buf;

    /* RX buffer and state */
    u8 *rx_buffer;
    u16 rx_expected_len;
    u8 rx_pkt_type;
    int rx_state;
    
    /* TX buffer and queue */
    u8 *tx_buffer;
    struct sk_buff_head tx_queue;

    /* DMA-capable bounce buffer for SDIO transfers */
    u8 *dma_buf;
    u32 dma_buf_size;
    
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

static struct sdio_func *aml_bt_sdio_find_func(struct aml_bt_sdio_data *data,
                                               unsigned int num)
{
    struct mmc_card *card = data->func->card;
    int i;

    for (i = 0; i < card->sdio_funcs; i++) {
        if (card->sdio_func[i]->num == num)
            return card->sdio_func[i];
    }
    return NULL;
}

static bool aml_bt_sdio_owns_func(struct aml_bt_dev *dev, struct sdio_func *func)
{
    return func && sdio_get_drvdata(func) == dev;
}

static int aml_bt_sdio_xfer_read(struct aml_bt_sdio_data *data,
                                 struct sdio_func *func,
                                 u32 addr, void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    sdio_claim_host(func);
    if (len > 8)
        ret = sdio_memcpy_fromio(func, data->dma_buf, addr & 0x1ffff, len);
    else
        ret = sdio_readsb(func, data->dma_buf, addr & 0x1ffff, len);
    sdio_release_host(func);

    if (!ret)
        memcpy(buf, data->dma_buf, len);
    return ret;
}

static int aml_bt_sdio_xfer_write(struct aml_bt_sdio_data *data,
                                  struct sdio_func *func,
                                  u32 addr, const void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    memcpy(data->dma_buf, buf, len);

    sdio_claim_host(func);
    if (len > 8)
        ret = sdio_memcpy_toio(func, addr & 0x1ffff, data->dma_buf, len);
    else
        ret = sdio_writesb(func, addr & 0x1ffff, data->dma_buf, len);
    sdio_release_host(func);
    return ret;
}

static int aml_bt_sdio_inc_write(struct aml_bt_sdio_data *data,
                                 struct sdio_func *func,
                                 u32 addr, const void *buf, u32 len);

static int aml_bt_sdio_inc_read(struct aml_bt_sdio_data *data,
                                struct sdio_func *func,
                                u32 addr, void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    sdio_claim_host(func);
    ret = sdio_memcpy_fromio(func, data->dma_buf, addr & 0x1ffff, len);
    sdio_release_host(func);

    if (!ret)
        memcpy(buf, data->dma_buf, len);
    return ret;
}

static int aml_bt_sdio_setup_map(struct aml_bt_sdio_data *data)
{
    /*
     * Legacy W1/W1U access RG_SDIO_IF_MISC_CTRL (0x5080) through SDIO
     * function 2 (the WiFi register window), while the func5 base-address
     * register 0x8150 and PMU host-req byte 0x231 live on function 1.
     */
    struct sdio_func *reg_func =
        (data->hci_via_uart && data->sram_func) ?
        data->sram_func : data->map_func;
    u32 misc;
    int ret;

    if (!reg_func)
        return -ENODEV;

    ret = aml_bt_sdio_inc_read(data, reg_func, data->misc_ctrl_reg,
                               &misc, sizeof(misc));
    if (ret)
        return ret;
    if (!(misc & BIT(data->bt_misc_disable_bit))) {
        misc |= BIT(data->bt_misc_disable_bit);
        ret = aml_bt_sdio_inc_write(data, reg_func, data->misc_ctrl_reg,
                                    &misc, sizeof(misc));
    }
    return ret;
}

static int aml_bt_sdio_inc_write(struct aml_bt_sdio_data *data,
                                 struct sdio_func *func,
                                 u32 addr, const void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    memcpy(data->dma_buf, buf, len);

    sdio_claim_host(func);
    ret = sdio_memcpy_toio(func, addr & 0x1ffff, data->dma_buf, len);
    sdio_release_host(func);
    return ret;
}

static int aml_bt_sdio_write_map_word(struct aml_bt_sdio_data *data,
                                      u32 address, u32 value)
{
    if (!data->map_func)
        return -ENODEV;
    return aml_bt_sdio_inc_write(data, data->map_func, address,
                                 &value, sizeof(value));
}

static int aml_bt_sdio_set_base_reg(struct aml_bt_sdio_data *data,
                                    u32 reg, u32 base)
{
    if (!data->map_func)
        return -ENODEV;
    return aml_bt_sdio_inc_write(data, data->map_func,
                                 reg, &base, sizeof(base));
}

static int aml_bt_sdio_set_base(struct aml_bt_sdio_data *data, u32 base)
{
    return aml_bt_sdio_set_base_reg(data, data->bt_base_reg, base);
}

static int aml_bt_sdio_map_and_write(struct aml_bt_sdio_data *data,
                                     u32 address, const u8 *buf, u32 len)
{
    struct sdio_func *bt = data->bt_func;
    u32 base = address & 0xfffe0000;
    u32 offset = address & 0x1ffff;
    int ret;

    if (!data->map_func || !bt)
        return -ENODEV;

    mutex_lock(&data->sdio_lock);
    ret = aml_bt_sdio_set_base(data, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_write(data, bt, offset, buf, len);
    mutex_unlock(&data->sdio_lock);
    return ret;
}

static int aml_bt_sdio_map_and_read(struct aml_bt_sdio_data *data,
                                    u32 address, u8 *buf, u32 len)
{
    struct sdio_func *bt = data->bt_func;
    u32 base = address & 0xfffe0000;
    u32 offset = address & 0x1ffff;
    int ret;

    if (!data->map_func || !bt)
        return -ENODEV;

    mutex_lock(&data->sdio_lock);
    ret = aml_bt_sdio_set_base(data, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_read(data, bt, offset, buf, len);
    mutex_unlock(&data->sdio_lock);
    return ret;
}

static int aml_bt_sdio_read_word(struct aml_bt_sdio_data *data,
                                 u32 address, u32 *value)
{
    __le32 raw;
    int ret = aml_bt_sdio_map_and_read(data, address, (u8 *)&raw, 4);
    if (!ret)
        *value = le32_to_cpu(raw);
    return ret;
}

static int aml_bt_sdio_write_word(struct aml_bt_sdio_data *data,
                                  u32 address, u32 value)
{
    __le32 raw = cpu_to_le32(value);
    return aml_bt_sdio_map_and_write(data, address, (u8 *)&raw, 4);
}

static int aml_bt_sdio_read_reg_cb(struct aml_bt_dev *dev, u32 addr,
                                   u32 *val)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_read_word(data, addr, val);
}

static int aml_bt_sdio_write_reg_cb(struct aml_bt_dev *dev, u32 addr,
                                    u32 val)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_write_word(data, addr, val);
}

static int aml_bt_sdio_read_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                   u8 *buf, u32 len)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_map_and_read(data, addr, buf, len);
}

static int aml_bt_sdio_write_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                    const u8 *buf, u32 len)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_map_and_write(data, addr, buf, len);
}

static int aml_bt_sdio_aon_update(struct aml_bt_dev *dev, u32 addr,
                                   u32 set, u32 clear)
{
    struct aml_bt_sdio_data *data = dev->priv;
    u32 reg;
    int ret;

    ret = aml_bt_sdio_read_word(data, addr, &reg);
    if (ret)
        return ret;
    reg &= ~clear;
    reg |= set;
    return aml_bt_sdio_write_word(data, addr, reg);
}

struct aml_bt_wifi_pm_legacy {
    atomic_t bus_suspend_cnt;
    atomic_t drv_suspend_cnt;
    atomic_t is_shut_down;
    atomic_t wifi_enable;
    atomic_t wifi_suspend_state;
};

extern struct aml_bt_wifi_pm_legacy w2_g_wifi_pm __attribute__((weak));

static struct aml_bt_wifi_pm_legacy *aml_bt_sdio_wifi_pm(void)
{
    return &w2_g_wifi_pm;
}

static bool aml_bt_sdio_fw_in_sleep(struct aml_bt_sdio_data *data)
{
    u32 val;
    u32 state;

    if (aml_bt_sdio_read_word(data, AML_BT_REG_PMU_A15, &val))
        return false;
    state = val & 0xf;
    return state == 0x8 || state == 0x7;
}

static int aml_bt_sdio_wake_fw(struct aml_bt_sdio_data *data)
{
    u32 val;
    int ret;

    ret = aml_bt_sdio_read_word(data, AML_BT_REG_PMU_A16, &val);
    if (ret)
        return ret;
    val &= ~BIT(0);
    val |= BIT(1);
    return aml_bt_sdio_write_word(data, AML_BT_REG_PMU_A16, val);
}

static int aml_bt_sdio_transport_suspend(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;
    struct aml_bt_wifi_pm_legacy *pm;
    int ret = 0;

    if (!data)
        return -ENODEV;

    if (dev->platform == AML_BT_W1)
        return 0;

    if (dev->platform == AML_BT_W1U) {
        aml_bt_sync_rc_list(dev, false);
        return aml_bt_sdio_aon_update(dev, 0xf000d0, BIT(26), 0);
    }

    pm = aml_bt_sdio_wifi_pm();
    if (pm && atomic_read(&pm->bus_suspend_cnt) != 0) {
        aml_bt_warn(dev, "SDIO suspend skipped: WiFi bus_suspend_cnt=%d\n",
                    atomic_read(&pm->bus_suspend_cnt));
        return 0;
    }

    aml_bt_sync_rc_list(dev, false);
    ret = aml_bt_sdio_aon_update(dev, 0xf00060, BIT(26), BIT(25));
    if (ret)
        return ret;
    return 0;
}

static int aml_bt_sdio_transport_resume(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;
    struct aml_bt_wifi_pm_legacy *pm;
    u32 val;
    int ret, i, retry;

    if (!data)
        return -ENODEV;

    if (dev->platform == AML_BT_W1)
        return 0;

    if (dev->platform == AML_BT_W1U)
        return aml_bt_sdio_aon_update(dev, 0xf000d0, 0, BIT(26));

    pm = aml_bt_sdio_wifi_pm();
    if (pm) {
        for (i = 0; i < 100; i++) {
            if (atomic_read(&pm->bus_suspend_cnt) == 0)
                break;
            usleep_range(10000, 10000);
        }
        if (i == 100) {
            aml_bt_warn(dev, "SDIO resume: WiFi still suspended\n");
            return 0;
        }
    }

    ret = aml_bt_sdio_aon_update(dev, 0xf00060, BIT(25), 0);
    if (ret)
        return ret;
    usleep_range(1000, 1000);

    for (retry = 0; retry < 4; retry++) {
        if (aml_bt_sdio_fw_in_sleep(data)) {
            usleep_range(1000, 1000);
            aml_bt_sdio_wake_fw(data);
        }
        for (i = 0; i < 6; i++) {
            if (!aml_bt_sdio_read_word(data, 0xf00044, &val) &&
                !(val & BIT(29)))
                break;
            usleep_range(10000, 10000);
        }
        if (i < 6)
            break;
    }
    if (retry == 4)
        aml_bt_warn(dev, "SDIO resume: BT firmware wake timeout\n");

    aml_bt_sync_rc_list(dev, true);
    return 0;
}

static u32 aml_bt_sdio_le32(const u8 *p)
{
    return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static int aml_bt_sdio_download_block(struct aml_bt_sdio_data *data,
                                      u32 target, const u8 *src, u32 len)
{
    struct sdio_func *func = data->sram_base_reg ?
                             data->sram_func : data->bt_func;
    u32 base_reg = data->sram_base_reg ?
                   data->sram_base_reg : data->bt_base_reg;
    u8 *check;
    u32 off = 0;
    int ret = 0;

    if (!func || !data->map_func)
        return -ENODEV;

    check = kmalloc(4096, GFP_KERNEL);
    if (!check)
        return -ENOMEM;

    while (off < len) {
        u32 chunk = min_t(u32, len - off, 4096);
        u32 addr = target + off;
        u32 base = addr & 0xfffe0000;
        u32 window_off = addr & 0x1ffff;

        mutex_lock(&data->sdio_lock);
        ret = aml_bt_sdio_set_base_reg(data, base_reg, base);
        if (!ret)
            ret = aml_bt_sdio_xfer_write(data, func, window_off,
                                         src + off, chunk);
        if (!ret)
            ret = aml_bt_sdio_xfer_read(data, func, window_off,
                                        check, chunk);
        mutex_unlock(&data->sdio_lock);
        if (ret)
            goto out;
        if (memcmp(check, src + off, chunk)) {
            ret = -EIO;
            goto out;
        }
        off += chunk;
    }

out:
    kfree(check);
    return ret;
}

static int aml_bt_sdio_load_firmware(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    const struct firmware *fw;
    u32 iccm_total, dccm_size, add_size = 0, hdr_size = 8;
    u32 rom_size, iccm_len, dccm_len;
    u32 reg;
    const u8 *iccm, *dccm, *add = NULL;
    int ret;

    if (!dev->fw_name[0])
        return 0;
    ret = request_firmware(&fw, dev->fw_name, dev->dev);
    if (ret) {
        aml_bt_err(dev, "request_firmware(%s) failed: %d\n",
                   dev->fw_name, ret);
        return ret;
    }

    if (fw->size < 8) {
        aml_bt_err(dev, "firmware %s too small: %zu\n",
                   dev->fw_name, fw->size);
        ret = -EINVAL;
        goto out;
    }

    ret = aml_bt_sdio_setup_map(data);
    if (ret) {
        aml_bt_err(dev, "setup_map failed: %d\n", ret);
        goto out;
    }

    iccm_total = aml_bt_sdio_le32(fw->data);
    dccm_size = aml_bt_sdio_le32(fw->data + 4);

    if (dev->platform == AML_BT_W1U) {
        if (fw->size < 12) {
            aml_bt_err(dev, "W1U firmware too small: %zu\n", fw->size);
            ret = -EINVAL;
            goto out;
        }
        add_size = aml_bt_sdio_le32(fw->data + 4);
        dccm_size = aml_bt_sdio_le32(fw->data + 8);
        hdr_size = 12;
        if (dccm_size == 0x0cc0006f) {
            data->firmware_started = true;
            aml_bt_info(dev, "firmware has no SRAM image to download, skipping\n");
            goto out;
        }
        if (fw->size < hdr_size + iccm_total + add_size + dccm_size) {
            aml_bt_err(dev, "W1U firmware truncated: %zu\n", fw->size);
            ret = -EINVAL;
            goto out;
        }
        add = fw->data + hdr_size + iccm_total;
        aml_bt_info(dev, "W1U: downloading ADD block: addr=%#x len=%#x\n",
                    AML_BT_W1_ADD_BASE, add_size);
        ret = aml_bt_sdio_write_map_word(data, 0x8150,
                                         AML_BT_W1_ADD_BASE & 0xfffe0000);
        if (!ret)
            ret = aml_bt_sdio_download_block(data, AML_BT_W1_ADD_BASE,
                                             add, add_size);
        if (ret) {
            aml_bt_err(dev, "W1U: download ADD block failed: %d\n", ret);
            goto out;
        }
        reg = 0;
        ret = aml_bt_sdio_read_word(data, AML_BT_REG_AON_A53, &reg);
        if (!ret) {
            reg &= 0xff7fffff;
            reg |= (dev->config.system & 1) << 23;
            ret = aml_bt_sdio_write_word(data, AML_BT_REG_AON_A53, reg);
        }
        if (!ret)
            data->firmware_started = true;
        goto out;
    }

    if (dev->platform == AML_BT_W2L)
        rom_size = 384 * 1024;
    else
        rom_size = AML_BT_W1_ICCM_ROM_SIZE;

    if (dev->platform == AML_BT_W2L) {
        ret = aml_bt_sdio_write_word(data, AML_BT_REG_DEV_RESET,
                                     (7 << 16) | 7);
        if (ret)
            goto out;
        msleep(1);
        ret = aml_bt_sdio_write_word(data, AML_BT_REG_DEV_RESET,
                                     (4 << 16) | 4);
        if (ret)
            goto out;
        msleep(1);
    }

    if (fw->size < hdr_size + iccm_total + dccm_size) {
        aml_bt_err(dev, "firmware size invalid: size=%zu need=%u\n",
                   fw->size, hdr_size + iccm_total + dccm_size);
        ret = -EINVAL;
        goto out;
    }

    iccm_len = iccm_total > rom_size ? iccm_total - rom_size : 0;
    dccm_len = dccm_size;
    iccm = fw->data + hdr_size + rom_size;
    dccm = fw->data + hdr_size + iccm_total;

    aml_bt_info(dev, "fw parsed: iccm=%#x dccm=%#x size=%zu\n",
                iccm_len, dccm_len, fw->size);

    aml_bt_info(dev, "downloading ICCM: addr=%#x len=%#x\n",
                AML_BT_W1_ICCM_BASE + rom_size, iccm_len);
    ret = aml_bt_sdio_download_block(data,
                                     AML_BT_W1_ICCM_BASE + rom_size,
                                     iccm, iccm_len);
    if (ret) {
        aml_bt_err(dev, "download ICCM failed: %d\n", ret);
        goto out;
    }
    aml_bt_info(dev, "downloading DCCM: addr=%#x len=%#x\n",
                AML_BT_W1_DCCM_BASE, dccm_len);
    ret = aml_bt_sdio_download_block(data, AML_BT_W1_DCCM_BASE,
                                     dccm, dccm_len);
    if (ret) {
        aml_bt_err(dev, "download DCCM failed: %d\n", ret);
        goto out;
    }

    ret = aml_bt_sdio_read_word(data, AML_BT_REG_DF_A194, &reg);
    if (ret)
        goto out;
    reg &= ~0x3U;
    reg |= dev->config.isolation & 0x3;
    ret = aml_bt_sdio_write_word(data, AML_BT_REG_DF_A194, reg);
    if (ret)
        goto out;

    if (dev->platform == AML_BT_W2L) {
        ret = aml_bt_sdio_read_word(data, AML_BT_REG_FW_MODE, &reg);
        if (ret)
            goto out;
        reg &= ~0x3U;
        reg |= dev->config.firmware_mode & 0x3;
        ret = aml_bt_sdio_write_word(data, AML_BT_REG_FW_MODE, reg);
        if (ret)
            goto out;
    }

    ret = aml_bt_sdio_read_word(data, AML_BT_REG_PMU_POWER_CFG, &reg);
    if (ret)
        goto out;
    reg &= 0xedffffff;
    reg |= (dev->config.antenna << 28) | (dev->config.bt_sink << 25);
    ret = aml_bt_sdio_write_word(data, AML_BT_REG_PMU_POWER_CFG, reg);
    if (ret)
        goto out;

    ret = aml_bt_sdio_read_word(data, AML_BT_REG_AON_A53, &reg);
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
    ret = aml_bt_sdio_write_word(data, AML_BT_REG_AON_A53, reg);
    if (ret)
        goto out;

    ret = aml_bt_sdio_read_word(data, AML_BT_REG_AON_A59, &reg);
    if (ret)
        goto out;
    reg &= ~0x3U;
    reg |= dev->config.fwlog & 0x3;
    ret = aml_bt_sdio_write_word(data, AML_BT_REG_AON_A59, reg);
    if (ret)
        goto out;

    ret = aml_bt_sdio_write_word(data, AML_BT_REG_DEV_RESET, 0);
    if (ret)
        goto out;
    msleep(50);
    data->firmware_started = true;
    aml_bt_info(dev, "Amlogic SDIO firmware downloaded and started\n");

out:
    release_firmware(fw);
    return ret;
}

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
    u32 tmp;
    int ret;

    if (!sdio_data || !sdio_data->func)
        return -ENODEV;

    mutex_lock(&sdio_data->sdio_lock);
    ret = aml_bt_sdio_xfer_read(sdio_data, sdio_data->func, reg, &tmp, sizeof(tmp));
    mutex_unlock(&sdio_data->sdio_lock);

    if (!ret)
        *val = tmp;
    else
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

    mutex_lock(&sdio_data->sdio_lock);
    ret = aml_bt_sdio_xfer_write(sdio_data, sdio_data->func, reg, &val, sizeof(val));
    mutex_unlock(&sdio_data->sdio_lock);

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

    mutex_lock(&sdio_data->sdio_lock);
    ret = aml_bt_sdio_xfer_read(sdio_data, sdio_data->func,
                                SDIO_RX_FIFO_REG, buf, len);
    mutex_unlock(&sdio_data->sdio_lock);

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

    mutex_lock(&sdio_data->sdio_lock);
    ret = aml_bt_sdio_xfer_write(sdio_data, sdio_data->func,
                                 SDIO_TX_FIFO_REG, buf, len);
    mutex_unlock(&sdio_data->sdio_lock);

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
    if (sdio_data->firmware_started)
        queue_delayed_work(system_wq, &sdio_data->poll_work,
                           msecs_to_jiffies(1));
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
    u32 i, slot = 8, handle, aligned, prio;
    u32 tx_base, info_base;
    u32 desc[8 * 4];
    bool found;
    u8 *buf;

    if (!sdio_data || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags))
        return;
    tx_base = dev->platform == AML_BT_W1 ||
              dev->platform == AML_BT_W1U ? 0x939020 : 0x508000;
    info_base = dev->platform == AML_BT_W1 ||
                dev->platform == AML_BT_W1U ? 0x93b078 : 0x510018;

    while (!skb_queue_empty(&sdio_data->tx_queue)) {
        skb = skb_dequeue(&sdio_data->tx_queue);
        if (!skb)
            break;

        aligned = (skb->len + 3) & ~3U;
        if (aligned > 1032) {
            kfree_skb(skb);
            sdio_data->tx_errors++;
            continue;
        }
        handle = skb->len >= 2 ? get_unaligned_le16(skb->data) & 0xfff : 0;
        buf = kmemdup(skb->data, skb->len, GFP_ATOMIC);
        if (!buf) {
            skb_queue_head(&sdio_data->tx_queue, skb);
            break;
        }
        if (aligned > skb->len)
            memset(buf + skb->len, 0, aligned - skb->len);

        if (aml_bt_sdio_map_and_read(sdio_data, info_base,
                                     (u8 *)desc, sizeof(desc))) {
            kfree(buf);
            skb_queue_head(&sdio_data->tx_queue, skb);
            queue_delayed_work(system_wq, &sdio_data->recovery_work,
                               msecs_to_jiffies(20));
            break;
        }

        slot = 8;
        prio = 0;
        for (i = 0; i < 8; i++) {
            /* status: 0=unused, 1=used, 2=complete */
            if (desc[i * 4 + 2] == 2) {
                desc[i * 4] = 0xffffffff;
                desc[i * 4 + 1] = 0;
                desc[i * 4 + 2] = 0;
                aml_bt_sdio_write_word(sdio_data, info_base + i * 16,
                                       0xffffffff);
                aml_bt_sdio_write_word(sdio_data, info_base + i * 16 + 4, 0);
                aml_bt_sdio_write_word(sdio_data, info_base + i * 16 + 8, 0);
            }
            if (desc[i * 4 + 2] == 0 && slot == 8)
                slot = i;
        }
        if (slot == 8) {
            kfree(buf);
            skb_queue_head(&sdio_data->tx_queue, skb);
            queue_delayed_work(system_wq, &sdio_data->recovery_work,
                               msecs_to_jiffies(20));
            break;
        }

        /* Vendor ordering: next prio = max prio of same handle + 1,
         * starting from 0 for a new handle.
         */
        found = false;
        prio = 0;
        for (i = 0; i < 8; i++) {
            if (desc[i * 4 + 1] == handle) {
                if (desc[i * 4] >= prio)
                    prio = desc[i * 4];
                found = true;
            }
        }
        if (!found)
            prio = 0xffffffff;
        prio++;

        if (aml_bt_sdio_map_and_write(sdio_data,
                                      tx_base + slot * 1032,
                                      buf, aligned) ||
            aml_bt_sdio_write_word(sdio_data,
                                   info_base + slot * 16,
                                   prio) ||
            aml_bt_sdio_write_word(sdio_data,
                                   info_base + slot * 16 + 4,
                                   handle) ||
            aml_bt_sdio_write_word(sdio_data,
                                   info_base + slot * 16 + 8,
                                   1)) {
            kfree(buf);
            skb_queue_head(&sdio_data->tx_queue, skb);
            sdio_data->tx_errors++;
            queue_delayed_work(system_wq, &sdio_data->recovery_work,
                               msecs_to_jiffies(20));
            break;
        }
        kfree(buf);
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
static u32 aml_bt_sdio_ring_diff(u32 r, u32 w, u32 size);

static int aml_bt_sdio_send(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    u32 r, w, aligned, off, first;
    u8 *buf;
    u32 used, free;

    if (!dev || !sdio_data || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        kfree_skb(skb);
        return -ENODEV;
    }

    if (bt_cb(skb)->pkt_type != HCI_COMMAND_PKT &&
        bt_cb(skb)->pkt_type != HCI_ACLDATA_PKT &&
        bt_cb(skb)->pkt_type != HCI_SCODATA_PKT) {
        if (bt_cb(skb)->pkt_type != HCI_15P4_PKT &&
            bt_cb(skb)->pkt_type != 0xff) {
            kfree_skb(skb);
            return -EINVAL;
        }
        if (dev->platform == AML_BT_W2L &&
            bt_cb(skb)->pkt_type == HCI_15P4_PKT) {
            u32 r, w, aligned, off, first;
            u32 used, space;
            u8 *buf;
            aligned = (skb->len + 3) & ~3U;
            buf = kmemdup(skb->data, skb->len, GFP_KERNEL);
            if (!buf) {
                kfree_skb(skb);
                return -ENOMEM;
            }
            if (aligned > skb->len)
                memset(buf + skb->len, 0, aligned - skb->len);
            if (!aml_bt_sdio_read_word(sdio_data, 0x514028, &r) &&
                !aml_bt_sdio_read_word(sdio_data, 0x51402c, &w)) {
                used = aml_bt_sdio_ring_diff(r & 0x7ff, w & 0x7ff,
                                             0x800);
                space = used >= 0x800 ? 0 : 0x800 - used - 1;
                if (aligned > space) {
                    kfree(buf);
                    kfree_skb(skb);
                    return -EAGAIN;
                }
                off = w & 0x7ff;
                first = min_t(u32, aligned, 0x800 - off);
                aml_bt_sdio_map_and_write(sdio_data, 0x703000 + off,
                                          buf, first);
                if (first < aligned)
                    aml_bt_sdio_map_and_write(sdio_data, 0x703000,
                                              buf + first,
                                              aligned - first);
                w = (w + aligned) & 0x7ff;
                aml_bt_sdio_write_word(sdio_data, 0x51402c, w);
            }
            kfree(buf);
            kfree_skb(skb);
            return 0;
        }
        kfree_skb(skb);
        return -ENOTSUPP;
    }

    if (bt_cb(skb)->pkt_type == HCI_COMMAND_PKT) {
        aligned = (skb->len + 3) & ~3U;
        buf = kmalloc(aligned, GFP_KERNEL);
        if (!buf) {
            kfree_skb(skb);
            return -ENOMEM;
        }
        memcpy(buf, skb->data, skb->len);
        if (aligned > skb->len)
            memset(buf + skb->len, 0, aligned - skb->len);

        if (aml_bt_sdio_read_word(sdio_data,
                                  dev->platform == AML_BT_W1 ||
                                  dev->platform == AML_BT_W1U ?
                                  0x93b060 : 0x510000, &r) ||
            aml_bt_sdio_read_word(sdio_data,
                                  dev->platform == AML_BT_W1 ||
                                  dev->platform == AML_BT_W1U ?
                                  0x93b064 : 0x510004, &w)) {
            kfree(buf);
            kfree_skb(skb);
            return -EIO;
        }
        if (w >= r)
            used = w - r;
        else
            used = sdio_data->cmd_fifo_size - r + w;
        free = sdio_data->cmd_fifo_size - used - 1;
        if (aligned > free) {
            kfree(buf);
            skb_queue_head(&sdio_data->tx_queue, skb);
            queue_work(system_wq, &dev->tx_work);
            return -EBUSY;
        }
        /* w is a ring-relative offset (0..cmd_fifo_size-1). */
        off = w;
        first = min_t(u32, aligned, sdio_data->cmd_fifo_size - off);
        if (aml_bt_sdio_map_and_write(sdio_data,
                                      sdio_data->cmd_fifo_base + off,
                                      buf, first) ||
            (first < aligned &&
             aml_bt_sdio_map_and_write(sdio_data,
                                       sdio_data->cmd_fifo_base,
                                       buf + first, aligned - first))) {
            kfree(buf);
            kfree_skb(skb);
            return -EIO;
        }
        w = (off + aligned) % sdio_data->cmd_fifo_size;
        if (dev->platform == AML_BT_W1 ||
            dev->platform == AML_BT_W1U)
            r = 0x93b064;
        else
            r = 0x510004;
        aml_bt_sdio_write_word(sdio_data, r, w);
        kfree(buf);
        kfree_skb(skb);
        return 0;
    }

    aligned = (skb->len + 3) & ~3U;
    if (aligned > 1032) {
        kfree_skb(skb);
        return -EMSGSIZE;
    }
    buf = kmemdup(skb->data, skb->len, GFP_KERNEL);
    if (!buf) {
        kfree_skb(skb);
        return -ENOMEM;
    }
    if (aligned > skb->len)
        memset(buf + skb->len, 0, aligned - skb->len);

    skb_queue_tail(&sdio_data->tx_queue, skb);
    set_bit(AML_BT_FLAG_TX_FLOW, &dev->flags);
    queue_work(system_wq, &dev->tx_work);
    kfree(buf);
    return 0;
}

/**
 * aml_bt_sdio_open - Open SDIO transport
 * @dev: AML BT device
 */
static u32 aml_bt_sdio_ring_diff(u32 r, u32 w, u32 size)
{
    if (w >= r)
        return w - r;
    return size - r + w;
}

static u32 aml_bt_sdio_ring_next(u32 r, u32 consumed, u32 base, u32 size)
{
    u64 next = (u64)(r - base) + consumed;
    next %= size;
    return base + (u32)next;
}

static int aml_bt_sdio_write_rx_read_ptrs(struct aml_bt_sdio_data *data)
{
    __le32 ptr;
    int ret;

    ptr = cpu_to_le32(data->rx_type_r);
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base,
                                    (u8 *)&ptr, sizeof(ptr));
    if (ret)
        return ret;

    ptr = cpu_to_le32(data->rx_event_r);
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 4,
                                    (u8 *)&ptr, sizeof(ptr));
    if (ret)
        return ret;

    ptr = cpu_to_le32(data->rx_data_r);
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 12,
                                    (u8 *)&ptr, sizeof(ptr));
    if (ret || !data->rx15_size)
        return ret;

    ptr = cpu_to_le32(data->rx15_r);
    return aml_bt_sdio_map_and_write(data, data->rx_event_base + 8,
                                     (u8 *)&ptr, sizeof(ptr));
}

/*
 * Reset all firmware ring pointers to offset 0 and initialize the TX queue
 * descriptor table. Mirrors the vendor driver's post-firmware init: the
 * pointer registers hold ring-relative offsets, not SRAM addresses.
 */
static int aml_bt_sdio_init_rings(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    u32 zero = 0;
    u32 cmd_r, cmd_w, info_base;
    u32 desc[8 * 4];
    int i, ret;

    if (dev->platform == AML_BT_W1 || dev->platform == AML_BT_W1U) {
        cmd_r = 0x93b060;
        cmd_w = 0x93b064;
        info_base = 0x93b078;
    } else {
        cmd_r = 0x510000;
        cmd_w = 0x510004;
        info_base = 0x510018;
    }

    /* RX type/event/data read pointers */
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 4,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 12,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;

    /* RX data write pointer and type/event write pointers */
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 0x10,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 0x20,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;
    ret = aml_bt_sdio_map_and_write(data, data->rx_event_base + 0x24,
                                    (u8 *)&zero, sizeof(zero));
    if (ret)
        goto out;

    /* HCI command FIFO read/write pointers */
    ret = aml_bt_sdio_write_word(data, cmd_r, 0);
    if (ret)
        goto out;
    ret = aml_bt_sdio_write_word(data, cmd_w, 0);
    if (ret)
        goto out;

    /* TX queue slots: prio=max, handle=0, status=UNUSED */
    for (i = 0; i < 8; i++) {
        desc[i * 4] = 0xffffffff;
        desc[i * 4 + 1] = 0;
        desc[i * 4 + 2] = 0;
        desc[i * 4 + 3] = 0;
    }
    ret = aml_bt_sdio_map_and_write(data, info_base, (u8 *)desc,
                                    sizeof(desc));
out:
    return ret;
}

static void aml_bt_sdio_deliver_event(struct aml_bt_dev *dev,
                                      const u8 *packet, u32 len)
{
    struct sk_buff *skb = bt_skb_alloc(len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, len);
    hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
    if (len >= 2)
        aml_bt_cmd_process_event(dev, packet[0], skb);
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_sdio_deliver_acl(struct aml_bt_dev *dev,
                                    const u8 *packet, u32 len)
{
    struct sk_buff *skb = bt_skb_alloc(len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, len);
    hci_skb_pkt_type(skb) = HCI_ACLDATA_PKT;
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_sdio_deliver_sco(struct aml_bt_dev *dev,
                                     const u8 *packet, u32 len)
{
    struct sk_buff *skb = bt_skb_alloc(len, GFP_ATOMIC);
    if (!skb)
        return;
    skb_put_data(skb, packet, len);
    hci_skb_pkt_type(skb) = HCI_SCODATA_PKT;
    hci_recv_frame(dev->hdev, skb);
}

static void aml_bt_sdio_deliver_15p4(struct aml_bt_dev *dev,
                                     const u8 *packet, u32 len)
{
    aml_bt_coex_rx_15p4(dev, packet, len);
}

static void aml_bt_sdio_poll_work(struct work_struct *work)
{
    struct aml_bt_sdio_data *data =
        container_of(work, struct aml_bt_sdio_data, poll_work.work);
    struct aml_bt_dev *dev = sdio_get_drvdata(data->func);
    u8 *meta = data->rx_meta_buf;
    u8 *type_ring = data->rx_type_buf;
    u8 *event_ring = data->rx_event_buf;
    u8 *data_ring = data->rx_data_buf;
    u32 type_w, event_w, data_w, rx15_w = 0;
    u32 type_diff, event_diff, data_diff, rx15_diff = 0;
    u32 i, type_count, type_consumed = 0;
    int ret;

    if (!dev || !data->firmware_started || !meta || !type_ring ||
        !event_ring || !data_ring)
        goto resched;

    ret = aml_bt_sdio_map_and_read(data, data->rx_event_base,
                                   meta, 2364);
    if (ret) {
        data->rx_errors++;
        if (data->rx_errors > 10)
            aml_bt_dev_reset(dev);
        goto resched;
    }

    type_w = get_unaligned_le32(meta + 32);
    event_w = get_unaligned_le32(meta + 36);
    data_w = get_unaligned_le32(meta + 16);

    if (!data->ring_debug_logged) {
        data->ring_debug_logged = true;
        aml_bt_info(dev, "RX ring offsets: type r=%u w=%u, event r=%u w=%u, data r=%u w=%u\n",
                    data->rx_type_r, type_w, data->rx_event_r, event_w,
                    data->rx_data_r, data_w);
    }

    type_diff = aml_bt_sdio_ring_diff(data->rx_type_r,
                                      type_w,
                                      data->rx_type_size);
    type_count = type_diff & ~3U;
    if (!type_count)
        goto update;

    ret = aml_bt_sdio_map_and_read(data,
                                   data->rx_event_base + 0x3c,
                                   type_ring, data->rx_type_size);
    if (ret)
        goto resched;

    event_diff = aml_bt_sdio_ring_diff(data->rx_event_r,
                                       event_w,
                                       data->rx_event_size);
    data_diff = aml_bt_sdio_ring_diff(data->rx_data_r,
                                      data_w,
                                      data->rx_data_size);

    if (event_diff)
        aml_bt_sdio_map_and_read(data,
                                 data->rx_event_base + 0x13c,
                                 event_ring, data->rx_event_size);
    if (data_diff)
        aml_bt_sdio_map_and_read(data,
                                 data->rx_data_base,
                                 data_ring, data->rx_data_size);

    if (data->rx15_size) {
        rx15_w = get_unaligned_le32(meta + 28);
        rx15_diff = aml_bt_sdio_ring_diff(data->rx15_r, rx15_w,
                                          data->rx15_size);
        if (rx15_diff &&
            aml_bt_sdio_map_and_read(data, 0x702000, data->rx15_buf,
                                     data->rx15_size))
            goto resched;
    }

    for (i = 0; i < type_count; i += 4) {
        u8 type = type_ring[(data->rx_type_r + i) %
                            data->rx_type_size];
        if (type == HCI_EVENT_PKT) {
            u32 evt_off = data->rx_event_r;
            u8 code = event_ring[(evt_off + 1) %
                                      data->rx_event_size];
            u8 param_len = event_ring[(evt_off + 2) %
                                      data->rx_event_size];
            u32 consumed = (3 + param_len + 3) & ~3U;
            u8 *pkt;
            u32 j;
            if (consumed > event_diff)
                break;
            pkt = kmalloc(2 + param_len, GFP_ATOMIC);
            if (pkt) {
                pkt[0] = code;
                pkt[1] = param_len;
                for (j = 0; j < param_len; j++)
                    pkt[2 + j] =
                        event_ring[(evt_off + 3 + j) %
                                   data->rx_event_size];
                aml_bt_sdio_deliver_event(dev, pkt, 2 + param_len);
                kfree(pkt);
            }
            data->rx_event_r =
                aml_bt_sdio_ring_next(data->rx_event_r,
                                      consumed, 0,
                                      data->rx_event_size);
            event_diff -= consumed;
            type_consumed += 4;
        } else if (type == HCI_ACLDATA_PKT ||
                   type == HCI_SCODATA_PKT) {
            u32 data_off = data->rx_data_r;
            u16 dlen = ((u16)data_ring[(data_off + 6) %
                                       data->rx_data_size]) |
                       ((u16)data_ring[(data_off + 7) %
                                       data->rx_data_size] << 8);
            u32 consumed = ((8 + dlen + 3) & ~3U);
            u8 *pkt;
            u32 j;
            u16 handle;
            if (dlen > 1024)
                break;
            handle = ((u16)data_ring[(data_off + 4) %
                                     data->rx_data_size]) |
                     ((u16)data_ring[(data_off + 5) %
                                     data->rx_data_size] << 8);
            if (consumed > data_diff)
                break;
            pkt = kmalloc(4 + dlen, GFP_ATOMIC);
            if (pkt) {
                put_unaligned_le16(handle, pkt);
                put_unaligned_le16(dlen, pkt + 2);
                for (j = 0; j < dlen; j++)
                    pkt[4 + j] =
                        data_ring[(data_off + 8 + j) %
                                  data->rx_data_size];
                if (type == HCI_SCODATA_PKT)
                    aml_bt_sdio_deliver_sco(dev, pkt, 4 + dlen);
                else
                    aml_bt_sdio_deliver_acl(dev, pkt, 4 + dlen);
                kfree(pkt);
            }
            data->rx_data_r =
                aml_bt_sdio_ring_next(data->rx_data_r,
                                      consumed, 0,
                                      data->rx_data_size);
            data_diff -= consumed;
            type_consumed += 4;
        } else {
            type_consumed += 4;
        }
    }

    data->rx_type_r =
        aml_bt_sdio_ring_next(data->rx_type_r,
                              type_consumed, 0,
                              data->rx_type_size);

update:
    aml_bt_sdio_write_rx_read_ptrs(data);

resched:
    if (data->firmware_started)
        queue_delayed_work(system_wq, &data->poll_work,
                           msecs_to_jiffies(20));
}

static int aml_bt_sdio_open(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *sdio_data = dev->priv;
    bool irq_claimed = false;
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

    /* Ring work buffers (avoid large kernel-stack usage in poll_work) */
    if (!sdio_data->rx_meta_buf) {
        sdio_data->rx_meta_buf = devm_kmalloc(&sdio_data->func->dev,
                                              2364, GFP_KERNEL);
        sdio_data->rx_type_buf = devm_kmalloc(&sdio_data->func->dev,
                                              sdio_data->rx_type_size,
                                              GFP_KERNEL);
        sdio_data->rx_event_buf = devm_kmalloc(&sdio_data->func->dev,
                                               sdio_data->rx_event_size,
                                               GFP_KERNEL);
        sdio_data->rx_data_buf = devm_kmalloc(&sdio_data->func->dev,
                                              sdio_data->rx_data_size,
                                              GFP_KERNEL);
        if (!sdio_data->rx_type_buf || !sdio_data->rx_event_buf ||
            !sdio_data->rx_data_buf)
            return -ENOMEM;
    }

    /* Initialize flow control counters */
    atomic_set(&sdio_data->active_rx_urbs, 0);
    atomic_set(&sdio_data->active_tx_urbs, 0);
    sdio_data->error_count = 0;
    sdio_data->irq_count = 0;
    mutex_init(&sdio_data->sdio_lock);

    if (sdio_data->map_func && aml_bt_sdio_owns_func(dev, sdio_data->map_func)) {
        sdio_claim_host(sdio_data->map_func);
        ret = sdio_enable_func(sdio_data->map_func);
        if (!ret)
            ret = sdio_set_block_size(sdio_data->map_func, 512);
        sdio_release_host(sdio_data->map_func);
        if (ret)
            goto err_cleanup;
    }
    if (sdio_data->bt_func && aml_bt_sdio_owns_func(dev, sdio_data->bt_func)) {
        sdio_claim_host(sdio_data->bt_func);
        ret = sdio_enable_func(sdio_data->bt_func);
        if (!ret)
            ret = sdio_set_block_size(sdio_data->bt_func, 512);
        sdio_release_host(sdio_data->bt_func);
        if (ret)
            goto err_cleanup;
    }

    /* Register interrupt handler without touching unknown chip registers */
    sdio_claim_host(sdio_data->func);
    ret = sdio_claim_irq(sdio_data->func, aml_bt_sdio_irq_handler);
    if (ret) {
        aml_bt_err(dev, "Failed to register IRQ handler: %d\n", ret);
        sdio_release_host(sdio_data->func);
        goto err_cleanup;
    }
    irq_claimed = true;
    sdio_release_host(sdio_data->func);
    aml_bt_info(dev, "SDIO IRQ registered, loading firmware\n");

    if (dev->platform == AML_BT_W2 || dev->platform == AML_BT_W2L) {
        ret = aml_bt_sdio_aon_update(dev, 0xf00060,
                                     BIT(24),
                                     BIT(27) | BIT(26));
        if (ret) {
            aml_bt_err(dev, "Failed to clear BT low-power flags: %d\n",
                       ret);
            goto err_cleanup;
        }
        if (dev->platform == AML_BT_W2L) {
            ret = aml_bt_sdio_aon_update(dev, 0xf00040, 0, BIT(28));
            if (ret) {
                aml_bt_err(dev, "Failed to clear W2L shutdown flag: %d\n",
                           ret);
                goto err_cleanup;
            }
        }
    }

    ret = aml_bt_sdio_load_firmware(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to load/start SDIO firmware: %d\n", ret);
        goto err_cleanup;
    }

    /* Ring pointers are ring-relative offsets and start at 0. */
    sdio_data->rx_type_r = 0;
    sdio_data->rx_event_r = 0;
    sdio_data->rx_data_r = 0;
    sdio_data->rx15_r = 0;
    sdio_data->ring_debug_logged = false;

    ret = aml_bt_sdio_init_rings(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to initialize SDIO rings: %d\n", ret);
        goto err_cleanup;
    }

    INIT_DELAYED_WORK(&sdio_data->poll_work,
                      aml_bt_sdio_poll_work);
    sdio_data->firmware_started = true;
    queue_delayed_work(system_wq, &sdio_data->poll_work,
                       msecs_to_jiffies(20));

    aml_bt_info(dev, "SDIO transport opened with firmware and HCI ring support\n");

    return 0;

err_cleanup:
    if (irq_claimed) {
        sdio_claim_host(sdio_data->func);
        sdio_release_irq(sdio_data->func);
        sdio_release_host(sdio_data->func);
    }
    /*
     * Do not disable bt_func/map_func here. On W1/W1U, function 5
     * (bt_func) and function 1 (map_func) are shared with the Wi-Fi
     * SDIO stack, which relies on them remaining enabled.
     */
    return ret;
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

    sdio_data->firmware_started = false;
    cancel_delayed_work_sync(&sdio_data->poll_work);
    cancel_delayed_work_sync(&sdio_data->recovery_work);

    /* Flush TX queue */
    while ((skb = skb_dequeue(&sdio_data->tx_queue)) != NULL)
        kfree_skb(skb);

    sdio_claim_host(sdio_data->func);

    /* Release interrupt handler */
    sdio_release_irq(sdio_data->func);
    sdio_release_host(sdio_data->func);

    if (dev->platform == AML_BT_W2 || dev->platform == AML_BT_W2L)
        aml_bt_sdio_aon_update(dev, 0xf00060, 0, BIT(24));

    /* bt_func/map_func are shared with the Wi-Fi SDIO stack; keep enabled */

    aml_bt_info(dev, "SDIO transport closed (IRQs: %u, RX errors: %u, TX errors: %u)\n",
                sdio_data->irq_count, sdio_data->rx_errors, sdio_data->tx_errors);

    return 0;
}

/* -------------------------------------------------------------------------
 * W1 (0x8888:0x8888) support
 *
 * On W1 modules the SDIO interface is only used for the BT PMU power-up
 * sequence; the Bluetooth HCI itself is carried by the host UART (ttyS1)
 * using H4 framing.  Firmware download and HCI registration are handled
 * by the UART transport (aml_bt_uart).
 * ------------------------------------------------------------------------- */

/* Vendor W1 BT PMU registers (SDIO func5 mapped addresses) */
#define AML_BT_W1_RG_AON_A15        0xf0003c
#define AML_BT_W1_RG_AON_A53        0xf000d4
#define AML_BT_W1_RG_BT_PMU_A12     0xf03030
#define AML_BT_W1_RG_BT_PMU_A14     0xf03038
#define AML_BT_W1_RG_BT_PMU_A15     0xf0303c
#define AML_BT_W1_RG_BT_PMU_A16     0xf03040
#define AML_BT_W1_RG_BT_PMU_A17     0xf03044
#define AML_BT_W1_RG_BT_PMU_A18     0xf03048
#define AML_BT_W1_RG_BT_PMU_A20     0xf03050
#define AML_BT_W1_RG_BT_PMU_A22     0xf03058

#define AML_BT_W1_EFUSE_CNTL1       0xf04004
#define AML_BT_W1_EFUSE_CNTL3       0xf0400c
#define AML_BT_W1_EFUSE_CNTL4       0xf04010
#define AML_BT_W1_EFUSE_BT_MAC_L    0x2
#define AML_BT_W1_EFUSE_BT_MAC_H    0x3

/* SDIO function1 (cmd52) BT PMU host request register */
#define AML_BT_W1_RG_PMU_HOST_REQ   0x231

#define AML_BT_W1_PMU_PWR_OFF       0x0
#define AML_BT_W1_PMU_ACT_MODE      0x6

static int aml_bt_sdio_read8(struct aml_bt_sdio_data *data,
                             struct sdio_func *func, u32 addr, u8 *val)
{
    int err = 0;

    if (!func || !data)
        return -ENODEV;

    sdio_claim_host(func);
    *val = sdio_readb(func, addr & 0x1ffff, &err);
    sdio_release_host(func);
    return err;
}

static int aml_bt_sdio_write8(struct aml_bt_sdio_data *data,
                              struct sdio_func *func, u32 addr, u8 val)
{
    int err = 0;

    if (!func || !data)
        return -ENODEV;

    sdio_claim_host(func);
    sdio_writeb(func, val, addr & 0x1ffff, &err);
    sdio_release_host(func);
    return err;
}

static int aml_bt_sdio_w1_host_req(struct aml_bt_sdio_data *data,
                                   u8 clr, u8 set)
{
    u8 val;
    int ret;

    ret = aml_bt_sdio_read8(data, data->map_func,
                            AML_BT_W1_RG_PMU_HOST_REQ, &val);
    if (ret)
        return ret;

    val &= ~clr;
    val |= set;
    return aml_bt_sdio_write8(data, data->map_func,
                              AML_BT_W1_RG_PMU_HOST_REQ, val);
}

/*
 * The vendor BT driver coordinates with the W1 WiFi SDIO common driver
 * (aml_sdio.ko) before touching the shared BT PMU:
 *   - mark the BT SDIO driver alive so WiFi unload keeps the SDIO core;
 *   - wait until WiFi module probing has finished;
 *   - wake the WiFi firmware through the exported wake callback.
 * Keep the same ordering and keep the references optional so old/new
 * module combinations still bind.
 */
extern unsigned char (*w1_host_wake_w1_req)(void);
extern unsigned char w1_wifi_in_insmod;
extern unsigned char w1_w1_sdio_after_porbe;
extern void w1_aml_wifi_sdio_power_lock(void);
extern void w1_aml_wifi_sdio_power_unlock(void);
extern void w1_set_wifi_bt_sdio_driver_bit(bool is_register, int shift);

#define AML_BT_W1_WIFI_TIMEOUT_MS   5000

static void aml_bt_sdio_w1_set_alive(struct aml_bt_dev *dev, bool alive)
{
    void (*set_bit_fn)(bool, int);

    set_bit_fn = symbol_get(w1_set_wifi_bt_sdio_driver_bit);
    if (set_bit_fn) {
        set_bit_fn(alive, 0);
        symbol_put(w1_set_wifi_bt_sdio_driver_bit);
    } else if (alive) {
        aml_bt_info(dev, "W1: WiFi SDIO alive helper unavailable\n");
    }
}

static void aml_bt_sdio_w1_wait_wifi_ready(struct aml_bt_dev *dev)
{
    unsigned char *in_insmod;
    unsigned char *after_probe;
    unsigned long timeout;
    bool requested = false;

    in_insmod = symbol_get(w1_wifi_in_insmod);
    after_probe = symbol_get(w1_w1_sdio_after_porbe);
    if ((!in_insmod || !after_probe) && !requested) {
        requested = true;
        request_module("aml_sdio");
        if (!in_insmod)
            in_insmod = symbol_get(w1_wifi_in_insmod);
        if (!after_probe)
            after_probe = symbol_get(w1_w1_sdio_after_porbe);
    }
    if (!in_insmod && !after_probe) {
        aml_bt_info(dev, "W1: WiFi SDIO core symbols unavailable, skipping wait\n");
        return;
    }

    timeout = jiffies + msecs_to_jiffies(AML_BT_W1_WIFI_TIMEOUT_MS);
    while (time_before(jiffies, timeout)) {
        bool insmod = in_insmod ? READ_ONCE(*in_insmod) : false;
        bool probed = after_probe ? READ_ONCE(*after_probe) : true;

        if (!insmod && probed)
            break;
        msleep(10);
    }

    if (in_insmod)
        symbol_put(w1_wifi_in_insmod);
    if (after_probe)
        symbol_put(w1_w1_sdio_after_porbe);
}

static int aml_bt_sdio_w1_wake_wifi(struct aml_bt_dev *dev)
{
    unsigned char (**wake_sym)(void);
    void (*lock_fn)(void);
    void (*unlock_fn)(void);
    unsigned long timeout;
    int ret = 0;

    wake_sym = symbol_get(w1_host_wake_w1_req);
    if (!wake_sym) {
        aml_bt_info(dev, "W1: WiFi wake callback unavailable, skipping wake\n");
        return 0;
    }

    lock_fn = symbol_get(w1_aml_wifi_sdio_power_lock);
    unlock_fn = symbol_get(w1_aml_wifi_sdio_power_unlock);

    if (lock_fn)
        lock_fn();

    timeout = jiffies + msecs_to_jiffies(AML_BT_W1_WIFI_TIMEOUT_MS);
    for (;;) {
        unsigned char (*wake_fn)(void) = READ_ONCE(*wake_sym);

        if (wake_fn && wake_fn()) {
            ret = 0;
            break;
        }
        if (time_after(jiffies, timeout)) {
            /* Keep legacy behavior when WiFi module is not loaded. */
            ret = wake_fn ? -ETIMEDOUT : 0;
            break;
        }
        msleep(10);
    }

    if (unlock_fn)
        unlock_fn();

    if (lock_fn)
        symbol_put(w1_aml_wifi_sdio_power_lock);
    if (unlock_fn)
        symbol_put(w1_aml_wifi_sdio_power_unlock);
    symbol_put(w1_host_wake_w1_req);

    if (ret)
        aml_bt_warn(dev, "W1: WiFi firmware wake timed out\n");
    else
        aml_bt_info(dev, "W1: WiFi firmware wake handshake complete\n");
    return ret;
}

/*
 * Port of the vendor config_bt_pmu_reg(BT_PWR_ON) sequence from
 * sdio_driver_bt/bt_hal_plateform.c.  Brings the BT PMU FSM to
 * PMU_ACT_MODE so the boot ROM starts running.
 */
static int aml_bt_sdio_w1_power_on(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    u32 a12 = 0, a15 = 0;
    int i, ret;

    /* keep the shared WiFi/BT SDIO block alive */
    ret = aml_bt_sdio_w1_host_req(data, 0, BIT(5));
    if (ret) {
        aml_bt_err(dev, "W1: PMU host_req keep-alive failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_sdio_w1_wake_wifi(dev);
    if (ret)
        return ret;

    /* Legacy reads the PMU snapshot only after the WiFi wake handshake. */
    aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A12, &a12);

    /* BT work flag && xosc/bbpll/ao_iso/pmu mask */
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A14, 0x1f);
    if (ret)
        goto fail;

    /* release pmu fsm : bit0 */
    ret = aml_bt_sdio_w1_host_req(data, BIT(0), 0);
    if (ret)
        goto fail;
    msleep(10);

    /* reset bt, then release bt */
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A17, 0x700);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A20, 0x0);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A18, 0x1700);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A22, 0x704);
    msleep(10);

    /* rg_bb_reset_man */
    a12 &= 0xffffff3f;
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A12, a12 | 0x80);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A12, a12 | 0xc0);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A12, a12 | 0x80);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A12, a12 | 0x00);
    msleep(1);

    /* set bt pmu fsm to PMU_PWR_OFF, then release it */
    ret = aml_bt_sdio_w1_host_req(data, 0,
                                  AML_BT_W1_PMU_PWR_OFF << 1 | BIT(0));
    if (ret)
        goto fail;
    ret = aml_bt_sdio_w1_host_req(data, 0x1f, 0);
    if (ret)
        goto fail;
    msleep(20);

    /* wait for the PMU FSM to reach PMU_ACT_MODE */
    for (i = 0; i < 200; i++) {
        if (!aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A15, &a15) &&
            (a15 & 0xf) == AML_BT_W1_PMU_ACT_MODE)
            break;
        msleep(5);
    }

    if ((a15 & 0xf) != AML_BT_W1_PMU_ACT_MODE) {
        aml_bt_err(dev, "W1: BT PMU did not reach active mode: 0x%x\n", a15);
        return -ETIMEDOUT;
    }

    /* Legacy clears the host keep-alive bit once the PMU is active. */
    aml_bt_sdio_w1_host_req(data, BIT(5), 0);

    aml_bt_info(dev, "W1: BT PMU active (A15=0x%x)\n", a15);
    return 0;

fail:
    aml_bt_err(dev, "W1: BT PMU power on failed: %d\n", ret);
    return ret;
}

#define AML_BT_W1_POWER_ATTEMPTS    12

static int aml_bt_sdio_w1_power_off(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    u32 a12 = 0, a15 = 0, a16 = 0;
    int i, ret;

    ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A12, &a12);
    if (ret)
        return ret;
    ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A15, &a15);
    if (ret)
        return ret;

    ret = aml_bt_sdio_read_word(data, 0xf03040, &a16);
    if (ret)
        return ret;
    a16 |= BIT(30);
    ret = aml_bt_sdio_write_word(data, 0xf03040, a16);
    if (ret)
        return ret;

    a16 &= ~BIT(0);
    ret = aml_bt_sdio_write_word(data, 0xf03040, a16);
    if (ret)
        return ret;
    msleep(10);
    a16 &= ~BIT(1);
    ret = aml_bt_sdio_write_word(data, 0xf03040, a16);
    if (ret)
        return ret;
    msleep(10);

    if ((a15 & 0xf) == 0x8) {
        a16 |= BIT(1);
        aml_bt_sdio_write_word(data, 0xf03040, a16);
        msleep(10);
    }

    a16 &= ~BIT(31);
    aml_bt_sdio_write_word(data, 0xf03040, a16);
    msleep(1);

    for (i = 0; i < 50; i++) {
        if (!aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A15, &a15) &&
            (a15 & 0xf) == AML_BT_W1_PMU_ACT_MODE)
            break;
        msleep(10);
    }

    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A12, a12 | 0xc0);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A22, 0x707);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A18, 0x1787);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A20, 0x0);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A17, 0x707);
    msleep(1);
    aml_bt_sdio_write_word(data, AML_BT_W1_RG_BT_PMU_A14, 0x0);

    aml_bt_sdio_w1_host_req(data, 0, (8 << 1) | BIT(0));
    aml_bt_sdio_w1_host_req(data, BIT(5), 0);

    aml_bt_info(dev, "W1: BT PMU powered off\n");
    return 0;
}

static int aml_bt_sdio_w1_efuse_read_word(struct aml_bt_sdio_data *data,
                                          u32 addr, u32 *value)
{
    u32 tmp, rdata = 0;
    int i, ret;

    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL4, 0x1f1f01be);
    if (ret)
        goto out;
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL1, 0x80000000);
    if (ret)
        goto out;
    udelay(2);

    tmp = 0xe0000000;
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, tmp);
    if (ret)
        goto out;
    udelay(1);

    tmp &= ~BIT(31);
    tmp |= BIT(30) | BIT(29);
    tmp &= ~BIT(28);
    tmp |= addr & 0x1fff;
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, tmp);
    if (ret)
        goto out;

    tmp |= BIT(28);
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, tmp);
    if (ret)
        goto out;
    udelay(1);

    tmp &= ~BIT(28);
    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, tmp);
    if (ret)
        goto out;

    ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL1, 0);
    if (ret)
        goto out;
    ret = aml_bt_sdio_read_word(data, AML_BT_W1_EFUSE_CNTL3, &tmp);
    if (ret)
        goto out;

    for (i = 0; i < 4; i++) {
        tmp = (tmp & ~(0x7 << 24)) | ((u32)i << 24);
        ret = aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, tmp);
        if (ret)
            goto out;
        ret = aml_bt_sdio_read_word(data, AML_BT_W1_EFUSE_CNTL3, &tmp);
        if (ret)
            goto out;
        rdata |= ((tmp >> 16) & 0xff) << (8 * i);
    }

    *value = rdata;

out:
    aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL3, 0xe0000000);
    aml_bt_sdio_write_word(data, AML_BT_W1_EFUSE_CNTL1, 0x88000000);
    return ret;
}

int aml_bt_sdio_w1_read_efuse_mac(struct aml_bt_dev *dev, u8 mac[6])
{
    struct aml_bt_sdio_data *data;
    u32 word2, word3;
    int ret;

    if (!dev || dev->platform != AML_BT_W1 || !mac)
        return -EOPNOTSUPP;

    data = dev->priv;
    if (!data || !data->bt_func || !data->map_func)
        return -ENODEV;

    ret = aml_bt_sdio_w1_efuse_read_word(data, AML_BT_W1_EFUSE_BT_MAC_L,
                                         &word2);
    if (ret)
        return ret;
    ret = aml_bt_sdio_w1_efuse_read_word(data, AML_BT_W1_EFUSE_BT_MAC_H,
                                         &word3);
    if (ret)
        return ret;

    mac[0] = (word3 >> 24) & 0xff;
    mac[1] = (word3 >> 16) & 0xff;
    mac[2] = (word3 >> 8) & 0xff;
    mac[3] = word3 & 0xff;
    mac[4] = (word2 >> 24) & 0xff;
    mac[5] = (word2 >> 16) & 0xff;

    if (is_zero_ether_addr(mac) || is_broadcast_ether_addr(mac) ||
        is_multicast_ether_addr(mac))
        return -ENOENT;

    return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_sdio_w1_read_efuse_mac);

int aml_bt_sdio_w1_read_pmu(struct aml_bt_dev *dev, u32 regs[4])
{
    struct aml_bt_sdio_data *data;
    int ret;

    if (!dev || dev->platform != AML_BT_W1 || !regs)
        return -EOPNOTSUPP;

    data = dev->priv;
    if (!data || !data->bt_func || !data->map_func)
        return -ENODEV;

    regs[0] = 0;
    regs[1] = 0;
    regs[2] = 0;
    regs[3] = 0;

    ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A14, &regs[0]);
    if (ret)
        return ret;
    ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A15, &regs[1]);
    if (ret)
        return ret;
    ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_BT_PMU_A16, &regs[2]);
    if (ret)
        return ret;
    return aml_bt_sdio_read_word(data, AML_BT_W1_RG_AON_A53, &regs[3]);
}
EXPORT_SYMBOL_GPL(aml_bt_sdio_w1_read_pmu);

static void aml_bt_sdio_w1_start_work(struct work_struct *work)
{
    struct aml_bt_dev *dev =
        container_of(work, struct aml_bt_dev, fw_load_work.work);
    struct aml_bt_sdio_data *data = dev->priv;
    int attempt, ret;

    if (!data)
        return;

    aml_bt_load_config(dev);

    if (data->bt_func && aml_bt_sdio_owns_func(dev, data->bt_func)) {
        sdio_claim_host(data->bt_func);
        ret = sdio_enable_func(data->bt_func);
        if (!ret)
            ret = sdio_set_block_size(data->bt_func, 512);
        sdio_release_host(data->bt_func);
        if (ret)
            aml_bt_warn(dev, "W1: enable BT SDIO func failed: %d\n", ret);
    }

    aml_bt_sdio_w1_set_alive(dev, true);
    aml_bt_sdio_w1_wait_wifi_ready(dev);

    /*
     * The WiFi firmware has to be awake before the BT PMU FSM reacts.
     * WiFi is loaded independently, so retry for a while instead of
     * failing the very first attempt.
     */
    ret = -EIO;
    for (attempt = 0; attempt < AML_BT_W1_POWER_ATTEMPTS; attempt++) {
        ret = aml_bt_sdio_setup_map(data);
        if (!ret)
            ret = aml_bt_sdio_w1_power_on(dev);
        if (!ret)
            break;
        aml_bt_warn(dev, "W1: BT PMU power on attempt %d failed: %d\n",
                    attempt + 1, ret);
        msleep(1000);
    }

    if (ret) {
        aml_bt_err(dev, "W1: giving up on BT PMU power on: %d\n", ret);
        aml_bt_sdio_w1_set_alive(dev, false);
        return;
    }

    /* Match the legacy platform probe: clear AON wake/suspend bits after power-on */
    {
        u32 aon;

        if (!aml_bt_sdio_read_word(data, AML_BT_W1_RG_AON_A15, &aon)) {
            u32 cleared = aon & ~(BIT(31) | BIT(30));

            if (cleared != aon)
                aml_bt_sdio_write_word(data, AML_BT_W1_RG_AON_A15, cleared);
        }
    }

    ret = aml_bt_uart_start(dev);
    if (ret) {
        aml_bt_err(dev, "W1: UART HCI start failed: %d\n", ret);
        aml_bt_sdio_w1_set_alive(dev, false);
    }
}

/*
 * W1U modules use the same split architecture as W1: the SDIO function
 * only receives the 15KB ADD patch, while HCI and the main firmware are
 * handled over UART by aml_bt_uart.
 */
static int aml_bt_sdio_w1u_download_add(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    const struct firmware *fw;
    u32 iccm_total, add_size, dccm_size;
    const u8 *add;
    int ret = 0;

    if (!dev->fw_name[0])
        return 0;

    ret = request_firmware(&fw, dev->fw_name, dev->dev);
    if (ret) {
        aml_bt_err(dev, "W1U: request_firmware(%s) failed: %d\n",
                   dev->fw_name, ret);
        return ret;
    }

    if (fw->size < 12) {
        aml_bt_err(dev, "W1U: firmware %s too small: %zu\n",
                   dev->fw_name, fw->size);
        ret = -EINVAL;
        goto out;
    }

    iccm_total = aml_bt_sdio_le32(fw->data);
    add_size = aml_bt_sdio_le32(fw->data + 4);
    dccm_size = aml_bt_sdio_le32(fw->data + 8);

    if (dccm_size == 0x0cc0006f) {
        aml_bt_info(dev, "W1U: firmware has no SRAM code to download\n");
        goto out;
    }

    if (!add_size) {
        aml_bt_info(dev, "W1U: firmware has no ADD patch, skipping\n");
        goto out;
    }

    if (fw->size < 12 + iccm_total + add_size + dccm_size) {
        aml_bt_err(dev, "W1U: firmware truncated: %zu\n", fw->size);
        ret = -EINVAL;
        goto out;
    }

    add = fw->data + 12 + iccm_total;
    aml_bt_info(dev, "W1U: downloading ADD patch: addr=%#x len=%#x\n",
                AML_BT_W1_ADD_BASE, add_size);

    ret = aml_bt_sdio_write_map_word(data, data->bt_base_reg,
                                     AML_BT_W1_ADD_BASE & 0xfffe0000);
    if (ret) {
        aml_bt_err(dev, "W1U: write map word failed: %d\n", ret);
        goto out;
    }

    ret = aml_bt_sdio_download_block(data, AML_BT_W1_ADD_BASE,
                                     add, add_size);
    if (ret)
        goto out;

    {
        u32 reg;

        ret = aml_bt_sdio_read_word(data, 0xf000d4, &reg);
        if (ret)
            goto out;
        reg &= 0xff7fffff;
        reg |= (dev->config.system & 1) << 23;
        ret = aml_bt_sdio_write_word(data, 0xf000d4, reg);
    }

out:
    release_firmware(fw);
    return ret;
}

static void aml_bt_sdio_w1u_start_work(struct work_struct *work)
{
    struct aml_bt_dev *dev =
        container_of(work, struct aml_bt_dev, fw_load_work.work);
    struct aml_bt_sdio_data *data = dev->priv;
    int attempt, ret = -EIO;

    if (!data)
        return;

    aml_bt_load_config(dev);

    if (data->bt_func && aml_bt_sdio_owns_func(dev, data->bt_func)) {
        sdio_claim_host(data->bt_func);
        ret = sdio_enable_func(data->bt_func);
        if (!ret)
            ret = sdio_set_block_size(data->bt_func, 512);
        sdio_release_host(data->bt_func);
        if (ret)
            aml_bt_warn(dev, "W1U: enable BT SDIO func failed: %d\n",
                        ret);
    }

    for (attempt = 0; attempt < AML_BT_W1_POWER_ATTEMPTS; attempt++) {
        ret = aml_bt_sdio_setup_map(data);
        if (!ret)
            ret = aml_bt_sdio_aon_update(dev, 0xf000d0, 0, BIT(26));
        if (!ret)
            ret = aml_bt_sdio_w1u_download_add(dev);
        if (!ret) {
            ret = aml_bt_uart_start(dev);
            if (!ret)
                return;
            aml_bt_err(dev, "W1U: UART HCI start failed: %d\n", ret);
        } else {
            aml_bt_warn(dev, "W1U: SDIO ADD download attempt %d failed: %d\n",
                        attempt + 1, ret);
        }
        msleep(500);
    }

    aml_bt_err(dev, "W1U: giving up on UART HCI start: %d\n", ret);
}

static int aml_bt_sdio_probe_w1(struct sdio_func *func)
{
    struct aml_bt_sdio_data *sdio_data;
    struct aml_bt_dev *dev;
    int ret;

    ret = aml_bt_alloc_dev(&func->dev, AML_BT_W1, &dev);
    if (ret)
        return ret;

    /* W1 HCI is registered by the UART transport, not the SDIO core dev. */
    if (dev->hdev) {
        hci_free_dev(dev->hdev);
        dev->hdev = NULL;
    }

    sdio_data = devm_kzalloc(&func->dev, sizeof(*sdio_data), GFP_KERNEL);
    if (!sdio_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    sdio_data->func = func;
    sdio_data->dma_buf_size = 4096;
    sdio_data->dma_buf = devm_kmalloc(&func->dev, sdio_data->dma_buf_size,
                                      GFP_KERNEL | GFP_DMA);
    if (!sdio_data->dma_buf) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    sdio_data->map_func = aml_bt_sdio_find_func(sdio_data, 1);
    sdio_data->bt_func = aml_bt_sdio_find_func(sdio_data, 5);
    sdio_data->sram_func = aml_bt_sdio_find_func(sdio_data, 2);
    sdio_data->bt_base_reg = 0x8150;
    sdio_data->misc_ctrl_reg = 0x5080;
    sdio_data->bt_misc_disable_bit = 23;
    sdio_data->hci_via_uart = true;
    mutex_init(&sdio_data->sdio_lock);

    dev->priv = sdio_data;
    dev->transport = AML_BT_SDIO;
    dev->read_reg = aml_bt_sdio_read_reg_cb;
    dev->write_reg = aml_bt_sdio_write_reg_cb;
    dev->read_mem = aml_bt_sdio_read_mem_cb;
    dev->write_mem = aml_bt_sdio_write_mem_cb;
    dev->transport_suspend = aml_bt_sdio_transport_suspend;
    dev->transport_resume = aml_bt_sdio_transport_resume;

    dev_set_drvdata(&func->dev, dev);
    sdio_set_drvdata(func, dev);
    aml_bt_input_init(dev);
    aml_bt_init_wakeup_irq(dev);
    aml_bt_sysfs_register(dev);
    aml_bt_coex_init(dev);

    INIT_DELAYED_WORK(&dev->fw_load_work, aml_bt_sdio_w1_start_work);
    schedule_delayed_work(&dev->fw_load_work, msecs_to_jiffies(20));

    aml_bt_info(dev, "W1 SDIO device registered (HCI via UART)\n");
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

    /*
     * Amlogic SDIO cards expose Wi-Fi and Bluetooth on different functions.
     * On combo cards where function 5 exists, BT must stay on function 5 and
     * function 7 is reserved for Wi-Fi. Only use function 7 as a BT fallback
     * when function 5 is not present.
     */
    if (func->num != 5 && func->num != 7) {
        dev_dbg(&func->dev,
                "Skipping non-Bluetooth SDIO function %u\n", func->num);
        return -ENODEV;
    }
    if (func->num == 7 && func->card && func->card->sdio_func[5]) {
        dev_info(&func->dev,
                 "Skipping SDIO function 7 because function 5 exists\n");
        return -ENODEV;
    }

    /* W1 (0x8888:0x8888): the Bluetooth HCI runs over the host UART */
    if (id && id->vendor == SDIO_VENDOR_ID_AML &&
        id->device == SDIO_PRODUCT_ID_AML)
        return aml_bt_sdio_probe_w1(func);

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
                    id->vendor == SDIO_VENDOR_ID_AML_EFUSE))
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W1U, &dev);
    else
        ret = aml_bt_alloc_dev(&func->dev, AML_BT_W1, &dev);
    if (ret)
        return ret;

    if (dev->platform == AML_BT_W1U ||
        (id && id->vendor == SDIO_VENDOR_ID_AML_EFUSE)) {
        /* W1U HCI is registered by the UART transport. */
        if (dev->hdev) {
            hci_free_dev(dev->hdev);
            dev->hdev = NULL;
        }
    }

    if (dev->platform == AML_BT_W2L)
        strlcpy(dev->fw_name, "aml/w2l_bt_15p4_fw_uart.bin",
                sizeof(dev->fw_name));
    else if (dev->platform == AML_BT_W2)
        strlcpy(dev->fw_name, "aml/w2_bt_fw_uart.bin",
                sizeof(dev->fw_name));
    else if (dev->platform == AML_BT_W1U ||
             (id && id->vendor == SDIO_VENDOR_ID_AML_EFUSE))
        strlcpy(dev->fw_name, "aml/w1u_bt_fw_uart.bin",
                sizeof(dev->fw_name));
    else
        strlcpy(dev->fw_name, "aml/w1_bt_fw_uart.bin",
                sizeof(dev->fw_name));

    /* W1U: HCI is carried over UART, SDIO only downloads the ADD patch. */
    if (dev->platform == AML_BT_W1U) {
        sdio_data = devm_kzalloc(&func->dev, sizeof(*sdio_data),
                                 GFP_KERNEL);
        if (!sdio_data) {
            aml_bt_free_dev(dev);
            return -ENOMEM;
        }

        sdio_data->func = func;
        sdio_data->dma_buf_size = 4096;
        sdio_data->dma_buf = devm_kmalloc(&func->dev,
                                          sdio_data->dma_buf_size,
                                          GFP_KERNEL | GFP_DMA);
        if (!sdio_data->dma_buf) {
            aml_bt_free_dev(dev);
            return -ENOMEM;
        }

        sdio_data->map_func = aml_bt_sdio_find_func(sdio_data, 1);
        sdio_data->bt_func = aml_bt_sdio_find_func(sdio_data, 5);
        sdio_data->sram_func = aml_bt_sdio_find_func(sdio_data, 2);
        sdio_data->bt_base_reg = 0x8150;
        sdio_data->misc_ctrl_reg = 0x5080;
        sdio_data->bt_misc_disable_bit = 23;
        sdio_data->hci_via_uart = true;
        mutex_init(&sdio_data->sdio_lock);

        dev->priv = sdio_data;
        dev->transport = AML_BT_SDIO;
        dev->read_reg = aml_bt_sdio_read_reg_cb;
        dev->write_reg = aml_bt_sdio_write_reg_cb;
        dev->read_mem = aml_bt_sdio_read_mem_cb;
        dev->write_mem = aml_bt_sdio_write_mem_cb;
        dev->transport_suspend = aml_bt_sdio_transport_suspend;
        dev->transport_resume = aml_bt_sdio_transport_resume;

        dev_set_drvdata(&func->dev, dev);
        sdio_set_drvdata(func, dev);
        aml_bt_input_init(dev);
        aml_bt_init_wakeup_irq(dev);
        aml_bt_sysfs_register(dev);
        aml_bt_coex_init(dev);

        INIT_DELAYED_WORK(&dev->fw_load_work,
                          aml_bt_sdio_w1u_start_work);
        schedule_delayed_work(&dev->fw_load_work,
                              msecs_to_jiffies(20));

        aml_bt_info(dev, "W1U SDIO device registered (HCI via UART)\n");
        return 0;
    }

    /* Allocate SDIO-specific data */
    sdio_data = devm_kzalloc(&func->dev, sizeof(*sdio_data), GFP_KERNEL);
    if (!sdio_data) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }

    sdio_data->func = func;
    sdio_data->dma_buf_size = 4096;
    sdio_data->dma_buf = devm_kmalloc(&func->dev, sdio_data->dma_buf_size,
                                      GFP_KERNEL | GFP_DMA);
    if (!sdio_data->dma_buf) {
        aml_bt_free_dev(dev);
        return -ENOMEM;
    }
    sdio_data->map_func = aml_bt_sdio_find_func(sdio_data, 1);
    if (dev->platform == AML_BT_W1 ||
        dev->platform == AML_BT_W1U) {
        sdio_data->bt_func = aml_bt_sdio_find_func(sdio_data, 5);
        sdio_data->sram_func = aml_bt_sdio_find_func(sdio_data, 2);
        sdio_data->bt_base_reg = 0x8150;
        sdio_data->misc_ctrl_reg = 0x5080;
        sdio_data->bt_misc_disable_bit = 23;
        sdio_data->rx_event_base = 0x93b260;
        sdio_data->rx_data_base = 0x938000;
        sdio_data->rx_type_size = 256;
        sdio_data->rx_event_size = 2048;
        sdio_data->rx_data_size = 1032 * 4;
        sdio_data->cmd_fifo_base = 0x93c260;
        sdio_data->cmd_fifo_size = 2048;
    } else {
        sdio_data->bt_func = aml_bt_sdio_find_func(sdio_data, 7);
        sdio_data->sram_func = aml_bt_sdio_find_func(sdio_data, 2);
        sdio_data->bt_base_reg = 0x8170;
        sdio_data->sram_base_reg = 0x8040;
        sdio_data->misc_ctrl_reg = 0x5080;
        sdio_data->bt_misc_disable_bit = 25;
        sdio_data->rx_event_base = 0x514000;
        sdio_data->rx_data_base = 0x500000;
        sdio_data->rx_type_size = 256;
        sdio_data->rx_event_size = 2048;
        sdio_data->rx_data_size = 4128;
        sdio_data->cmd_fifo_base = 0x518000;
        sdio_data->cmd_fifo_size = 4096;
    }
    dev->priv = sdio_data;
    dev->transport = AML_BT_SDIO;
    dev->open = aml_bt_sdio_open;
    dev->close = aml_bt_sdio_close;
    dev->send = aml_bt_sdio_send;
    dev->read_reg = aml_bt_sdio_read_reg_cb;
    dev->write_reg = aml_bt_sdio_write_reg_cb;
    dev->read_mem = aml_bt_sdio_read_mem_cb;
    dev->write_mem = aml_bt_sdio_write_mem_cb;
    dev->transport_suspend = aml_bt_sdio_transport_suspend;
    dev->transport_resume = aml_bt_sdio_transport_resume;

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
    struct aml_bt_sdio_data *sdio_data;

    if (!dev)
        return;

    sdio_data = dev->priv;
    if (sdio_data && sdio_data->hci_via_uart) {
        aml_bt_info(dev, "SDIO device removed (HCI via UART)\n");
        cancel_delayed_work_sync(&dev->fw_load_work);
        aml_bt_uart_stop();
        if (dev->platform == AML_BT_W1) {
            aml_bt_sdio_w1_power_off(dev);
            aml_bt_sdio_w1_set_alive(dev, false);
        }
        sdio_set_drvdata(func, NULL);
        aml_bt_free_dev(dev);
        return;
    }

    aml_bt_info(dev, "SDIO device removed\n");

    /*
     * close() is called from hci_unregister_dev() and handles IRQ/workqueue
     * teardown. Duplicating synchronous cancel here can race with that path.
     */

    /* Unregister from HCI core */
    aml_bt_unregister_device(dev);
    sdio_set_drvdata(func, NULL);

    /* Free device */
    aml_bt_free_dev(dev);
}

static struct sdio_driver aml_bt_sdio_driver = {
    .name = "aml_bt_sdio",
    .id_table = aml_bt_sdio_table,
    .probe = aml_bt_sdio_probe,
    .remove = aml_bt_sdio_remove,
    .drv = {
        .pm = &aml_bt_pm_ops,
    },
};

module_sdio_driver(aml_bt_sdio_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth SDIO Transport Driver");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);
