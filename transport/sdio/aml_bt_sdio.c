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

#define AML_BT_W1_RG_AON_A15        0xf0003c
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
    bool misc_ctrl_func2;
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

static int aml_bt_sdio_xfer_read_locked(struct aml_bt_sdio_data *data,
                                        struct sdio_func *func,
                                        u32 addr, void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    if (len > 8)
        ret = sdio_memcpy_fromio(func, data->dma_buf, addr & 0x1ffff, len);
    else
        ret = sdio_readsb(func, data->dma_buf, addr & 0x1ffff, len);

    if (!ret)
        memcpy(buf, data->dma_buf, len);
    return ret;
}

static int aml_bt_sdio_xfer_write_locked(struct aml_bt_sdio_data *data,
                                         struct sdio_func *func,
                                         u32 addr, const void *buf, u32 len)
{
    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    memcpy(data->dma_buf, buf, len);
    if (len > 8)
        return sdio_memcpy_toio(func, addr & 0x1ffff, data->dma_buf,
                                len);
    return sdio_writesb(func, addr & 0x1ffff, data->dma_buf, len);
}

static int aml_bt_sdio_inc_write_locked(struct aml_bt_sdio_data *data,
                                        struct sdio_func *func,
                                        u32 addr, const void *buf, u32 len);

static int aml_bt_sdio_inc_read_locked(struct aml_bt_sdio_data *data,
                                       struct sdio_func *func,
                                       u32 addr, void *buf, u32 len)
{
    int ret;

    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    ret = sdio_memcpy_fromio(func, data->dma_buf, addr & 0x1ffff, len);
    if (!ret)
        memcpy(buf, data->dma_buf, len);
    return ret;
}

static int aml_bt_sdio_inc_write_locked(struct aml_bt_sdio_data *data,
                                        struct sdio_func *func,
                                        u32 addr, const void *buf, u32 len)
{
    if (!func || !data->dma_buf || !data->dma_buf_size)
        return -ENODEV;
    if (len > data->dma_buf_size)
        return -EINVAL;

    memcpy(data->dma_buf, buf, len);
    return sdio_memcpy_toio(func, addr & 0x1ffff, data->dma_buf, len);
}

static int aml_bt_sdio_inc_write(struct aml_bt_sdio_data *data,
                                 struct sdio_func *func,
                                 u32 addr, const void *buf, u32 len)
{
    int ret;

    if (!func)
        return -ENODEV;
    sdio_claim_host(func);
    ret = aml_bt_sdio_inc_write_locked(data, func, addr, buf, len);
    sdio_release_host(func);
    return ret;
}

static int aml_bt_sdio_setup_map(struct aml_bt_sdio_data *data)
{
    /*
     * Legacy W1/W1U access RG_SDIO_IF_MISC_CTRL (0x5080) through SDIO
     * function 2 (the WiFi register window), while the func5 base-address
     * register 0x8150 and PMU host-req byte 0x231 live on function 1.
     * Keep the read-modify-write under one host claim so it cannot
     * interleave with another driver's window access.
     */
    struct sdio_func *reg_func =
        (data->misc_ctrl_func2 && data->sram_func) ?
        data->sram_func : data->map_func;
    u32 misc;
    int ret;

    if (!reg_func)
        return -ENODEV;

    mutex_lock(&data->sdio_lock);
    sdio_claim_host(reg_func);
    ret = aml_bt_sdio_inc_read_locked(data, reg_func,
                                      data->misc_ctrl_reg, &misc,
                                      sizeof(misc));
    if (!ret && !(misc & BIT(data->bt_misc_disable_bit))) {
        misc |= BIT(data->bt_misc_disable_bit);
        ret = aml_bt_sdio_inc_write_locked(data, reg_func,
                                           data->misc_ctrl_reg, &misc,
                                           sizeof(misc));
    }
    sdio_release_host(reg_func);
    mutex_unlock(&data->sdio_lock);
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

static int aml_bt_sdio_set_base_reg_locked(struct aml_bt_sdio_data *data,
                                           u32 reg, u32 base)
{
    if (!data->map_func)
        return -ENODEV;
    return aml_bt_sdio_inc_write_locked(data, data->map_func,
                                        reg, &base, sizeof(base));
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
    sdio_claim_host(data->map_func);
    ret = aml_bt_sdio_set_base_reg_locked(data, data->bt_base_reg, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_write_locked(data, bt, offset, buf, len);
    sdio_release_host(data->map_func);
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
    sdio_claim_host(data->map_func);
    ret = aml_bt_sdio_set_base_reg_locked(data, data->bt_base_reg, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_read_locked(data, bt, offset, buf, len);
    sdio_release_host(data->map_func);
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

static int aml_bt_sdio_mem_read(struct aml_bt_sdio_data *data, u32 address,
                                u8 *buf, u32 len)
{
    struct sdio_func *func = data->sram_base_reg ?
                             data->sram_func : data->bt_func;
    u32 base_reg = data->sram_base_reg ?
                   data->sram_base_reg : data->bt_base_reg;
    u32 base = address & 0xfffe0000;
    u32 offset = address & 0x1ffff;
    int ret;

    if (!data->map_func || !func)
        return -ENODEV;

    mutex_lock(&data->sdio_lock);
    sdio_claim_host(data->map_func);
    ret = aml_bt_sdio_set_base_reg_locked(data, base_reg, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_read_locked(data, func, offset, buf, len);
    sdio_release_host(data->map_func);
    mutex_unlock(&data->sdio_lock);
    return ret;
}

static int aml_bt_sdio_mem_write(struct aml_bt_sdio_data *data, u32 address,
                                 const u8 *buf, u32 len)
{
    struct sdio_func *func = data->sram_base_reg ?
                             data->sram_func : data->bt_func;
    u32 base_reg = data->sram_base_reg ?
                   data->sram_base_reg : data->bt_base_reg;
    u32 base = address & 0xfffe0000;
    u32 offset = address & 0x1ffff;
    int ret;

    if (!data->map_func || !func)
        return -ENODEV;

    mutex_lock(&data->sdio_lock);
    sdio_claim_host(data->map_func);
    ret = aml_bt_sdio_set_base_reg_locked(data, base_reg, base);
    if (!ret)
        ret = aml_bt_sdio_xfer_write_locked(data, func, offset, buf, len);
    sdio_release_host(data->map_func);
    mutex_unlock(&data->sdio_lock);
    return ret;
}

static int aml_bt_sdio_read_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                   u8 *buf, u32 len)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_mem_read(data, addr, buf, len);
}

static int aml_bt_sdio_write_mem_cb(struct aml_bt_dev *dev, u32 addr,
                                    const u8 *buf, u32 len)
{
    struct aml_bt_sdio_data *data = dev ? dev->priv : NULL;

    if (!data)
        return -ENODEV;
    return aml_bt_sdio_mem_write(data, addr, buf, len);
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

struct aml_bt_wifi_pm_w2l {
    atomic_t bus_suspend_cnt;
    atomic_t drv_suspend_cnt;
    atomic_t is_suht_down;
    atomic_t wifi_enable;
};

extern struct aml_bt_wifi_pm_legacy w2_g_wifi_pm __attribute__((weak));
extern struct aml_bt_wifi_pm_w2l g_wifi_pm __attribute__((weak));

/*
 * Access legacy WiFi PM counters through symbol_get() rather than a direct
 * weak-symbol reference.  Clang emits ADR_GOT_PAGE/LD64_GOT_LO12_NC
 * relocations for undefined weak data symbols, which the 5.15 arm64 module
 * loader does not support (unsupported RELA relocation: 312).
 */
static struct aml_bt_wifi_pm_legacy *
aml_bt_sdio_wifi_pm_get(struct aml_bt_dev *dev)
{
    if (dev->platform == AML_BT_W2L)
        return (struct aml_bt_wifi_pm_legacy *)symbol_get(g_wifi_pm);
    if (dev->platform == AML_BT_W2)
        return symbol_get(w2_g_wifi_pm);
    return NULL;
}

static void aml_bt_sdio_wifi_pm_put(struct aml_bt_dev *dev)
{
    if (dev->platform == AML_BT_W2L)
        symbol_put(g_wifi_pm);
    else if (dev->platform == AML_BT_W2)
        symbol_put(w2_g_wifi_pm);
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

    if (dev->platform == AML_BT_W1) {
        u32 reg;

        ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_AON_A15, &reg);
        if (ret)
            return ret;
        return aml_bt_sdio_write_word(data, AML_BT_W1_RG_AON_A15,
                                      reg | BIT(31));
    }

    if (dev->platform == AML_BT_W1U) {
        aml_bt_sync_rc_list(dev, false);
        return aml_bt_sdio_aon_update(dev, 0xf000d0, BIT(26), 0);
    }

    pm = aml_bt_sdio_wifi_pm_get(dev);
    if (pm) {
        int cnt = atomic_read(&pm->bus_suspend_cnt);

        aml_bt_sdio_wifi_pm_put(dev);
        if (cnt != 0) {
            aml_bt_warn(dev, "SDIO suspend skipped: WiFi bus_suspend_cnt=%d\n",
                        cnt);
            return 0;
        }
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

    if (dev->platform == AML_BT_W1) {
        u32 reg;

        ret = aml_bt_sdio_read_word(data, AML_BT_W1_RG_AON_A15, &reg);
        if (ret)
            return ret;
        return aml_bt_sdio_write_word(data, AML_BT_W1_RG_AON_A15,
                                      reg & ~BIT(31));
    }

    if (dev->platform == AML_BT_W1U)
        return aml_bt_sdio_aon_update(dev, 0xf000d0, 0, BIT(26));

    pm = aml_bt_sdio_wifi_pm_get(dev);
    if (pm) {
        atomic_t *cnt = dev->platform == AML_BT_W2L ?
                        &pm->drv_suspend_cnt : &pm->bus_suspend_cnt;
        int val = atomic_read(cnt);

        aml_bt_sdio_wifi_pm_put(dev);
        if (val != 0) {
            aml_bt_warn(dev, "SDIO resume skipped: WiFi suspend count=%d\n",
                        val);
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
        sdio_claim_host(data->map_func);
        ret = aml_bt_sdio_set_base_reg_locked(data, base_reg, base);
        if (!ret)
            ret = aml_bt_sdio_xfer_write_locked(data, func, window_off,
                                                src + off, chunk);
        if (!ret)
            ret = aml_bt_sdio_xfer_read_locked(data, func, window_off,
                                               check, chunk);
        sdio_release_host(data->map_func);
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

/* -------------------------------------------------------------------------
 * W1 (0x8888:0x8888) support
 *
 * On W1 modules the SDIO interface is only used for the BT PMU power-up
 * sequence; the Bluetooth HCI itself is carried by the host UART (ttyS1)
 * using H4 framing.  Firmware download and HCI registration are handled
 * by the UART transport (aml_bt_uart).
 * ------------------------------------------------------------------------- */

/* Vendor W1 BT PMU registers (SDIO func5 mapped addresses) */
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

static int aml_bt_sdio_w1u_uart_prepare(struct aml_bt_dev *dev)
{
    struct aml_bt_sdio_data *data = dev->priv;
    int ret;

    ret = aml_bt_sdio_setup_map(data);
    if (ret)
        return ret;
    ret = aml_bt_sdio_aon_update(dev, 0xf000d0, 0, BIT(26));
    if (ret)
        return ret;
    return aml_bt_sdio_w1u_download_add(dev);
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

    if (data->map_func && !aml_bt_sdio_owns_func(dev, data->map_func)) {
        sdio_claim_host(data->map_func);
        ret = sdio_enable_func(data->map_func);
        if (!ret)
            ret = sdio_set_block_size(data->map_func, 512);
        sdio_release_host(data->map_func);
        if (ret)
            aml_bt_warn(dev, "W1U: enable SDIO map func failed: %d\n", ret);
    }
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

    /*
     * The ADD patch is downloaded by uart_prepare after the UART baud rate
     * update and before the UART firmware download, matching hciattach.
     */
    for (attempt = 0; attempt < AML_BT_W1_POWER_ATTEMPTS; attempt++) {
        ret = aml_bt_uart_start(dev);
        if (!ret)
            return;
        aml_bt_warn(dev, "W1U: UART HCI start attempt %d failed: %d\n",
                    attempt + 1, ret);
        msleep(500);
    }

    aml_bt_err(dev, "W1U: giving up on UART HCI start: %d\n", ret);
}

static void aml_bt_sdio_uart_start_work(struct work_struct *work)
{
    struct aml_bt_dev *dev =
        container_of(work, struct aml_bt_dev, fw_load_work.work);
    struct aml_bt_sdio_data *data = dev->priv;
    int attempt, ret = 0;

    if (!data)
        return;

    aml_bt_load_config(dev);

    if (data->map_func && !aml_bt_sdio_owns_func(dev, data->map_func)) {
        sdio_claim_host(data->map_func);
        ret = sdio_enable_func(data->map_func);
        if (!ret)
            ret = sdio_set_block_size(data->map_func, 512);
        sdio_release_host(data->map_func);
        if (ret)
            aml_bt_warn(dev, "enable SDIO map func failed: %d\n", ret);
    }
    if (data->bt_func && aml_bt_sdio_owns_func(dev, data->bt_func)) {
        sdio_claim_host(data->bt_func);
        ret = sdio_enable_func(data->bt_func);
        if (!ret)
            ret = sdio_set_block_size(data->bt_func, 512);
        sdio_release_host(data->bt_func);
        if (ret)
            aml_bt_warn(dev, "enable BT SDIO func failed: %d\n", ret);
    }

    ret = aml_bt_sdio_setup_map(data);
    if (!ret) {
        if (dev->platform == AML_BT_W2) {
            ret = aml_bt_sdio_aon_update(dev, 0xf00060, BIT(24),
                                         BIT(27) | BIT(26));
        } else {
            ret = aml_bt_sdio_aon_update(dev, 0xf00060, BIT(24), BIT(26));
            if (!ret)
                ret = aml_bt_sdio_aon_update(dev, 0xf00040, 0, BIT(28));
        }
    }
    if (ret) {
        aml_bt_warn(dev, "clear BT low-power flags failed: %d\n", ret);
        return;
    }

    for (attempt = 0; attempt < AML_BT_W1_POWER_ATTEMPTS; attempt++) {
        ret = aml_bt_uart_start(dev);
        if (!ret)
            return;
        aml_bt_warn(dev, "SDIO UART HCI start attempt %d failed: %d\n",
                    attempt + 1, ret);
        msleep(500);
    }
    aml_bt_err(dev, "giving up on SDIO UART HCI start: %d\n", ret);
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
    sdio_data->misc_ctrl_func2 = true;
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
    bool w2_family;
    int ret;

    dev_info(&func->dev, "Probing SDIO device: %04x:%04x\n",
             func->vendor, func->device);

    /*
     * W1/W1U expose the BT function on function 5, while W2/W2L use
     * function 7 for BT and function 5 belongs to the Wi-Fi driver
     * (rx-desc).  Function numbers must be matched per chip family; a
     * function 5 existing on a W2/W2L card must not hide function 7.
     */
    w2_family = id && (id->device == SDIO_PRODUCT_ID_W2_A ||
                       id->device == SDIO_PRODUCT_ID_W2_B ||
                       id->device == SDIO_PRODUCT_ID_W2L_A ||
                       id->device == SDIO_PRODUCT_ID_W2L_B ||
                       id->device == SDIO_PRODUCT_ID_W2L_C ||
                       id->device == SDIO_PRODUCT_ID_W2L_D ||
                       id->device == SDIO_PRODUCT_ID_W2L_E ||
                       id->device == SDIO_PRODUCT_ID_W2L_F);
    if ((w2_family && func->num != 7) ||
        (!w2_family && func->num != 5)) {
        dev_dbg(&func->dev,
                "Skipping SDIO function %u for %s family\n",
                func->num, w2_family ? "W2/W2L" : "W1/W1U");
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
        sdio_data->misc_ctrl_func2 = true;
        mutex_init(&sdio_data->sdio_lock);

        dev->priv = sdio_data;
        dev->transport = AML_BT_SDIO;
        dev->read_reg = aml_bt_sdio_read_reg_cb;
        dev->write_reg = aml_bt_sdio_write_reg_cb;
        dev->read_mem = aml_bt_sdio_read_mem_cb;
        dev->write_mem = aml_bt_sdio_write_mem_cb;
        dev->transport_suspend = aml_bt_sdio_transport_suspend;
        dev->transport_resume = aml_bt_sdio_transport_resume;
        dev->uart_prepare = aml_bt_sdio_w1u_uart_prepare;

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

    /*
     * W2/W2L SDIO is a combo Wi-Fi/BT interface where HCI runs over UART
     * (legacy hciattach "aml"/"aml_15p4").  The SDIO function only manages
     * BT power flags, GPIO wakeup, RC list and PM; firmware and HCI are
     * handled by aml_bt_uart.
     */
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
    sdio_data->bt_func = aml_bt_sdio_find_func(sdio_data, 7);
    sdio_data->sram_func = aml_bt_sdio_find_func(sdio_data, 2);
    sdio_data->bt_base_reg = 0x8170;
    sdio_data->sram_base_reg = 0x8040;
    sdio_data->misc_ctrl_reg = 0x5080;
    sdio_data->bt_misc_disable_bit = 25;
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

    INIT_DELAYED_WORK(&dev->fw_load_work, aml_bt_sdio_uart_start_work);
    schedule_delayed_work(&dev->fw_load_work, msecs_to_jiffies(20));

    aml_bt_info(dev, "SDIO device registered (HCI via UART)\n");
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
