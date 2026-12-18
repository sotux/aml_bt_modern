/*
 * Amlogic Bluetooth Driver - Modern Implementation
 * Compatible with Linux Kernel 5.15+
 *
 * SPDX-License-Identifier: GPL-2.0+
 * Copyright (C) 2025 AML Bluetooth Project
 */

#ifndef __AML_BT_H__
#define __AML_BT_H__

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/gpio/consumer.h>
#include <linux/pm_wakeup.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

struct input_dev;

/* Driver version */
#define AML_BT_VERSION          "5.15.1-modern"
#define AML_BT_DRIVER_NAME      "aml_bt"

/* Platform types */
enum aml_bt_platform {
    AML_BT_W1 = 0x01,
    AML_BT_W1U = 0x02,
    AML_BT_W2 = 0x03,
    AML_BT_W2L = 0x04,
};

/* Transport interface types */
enum aml_bt_transport {
    AML_BT_USB = 0,
    AML_BT_SDIO = 1,
    AML_BT_UART = 2,
    AML_BT_PCIE = 3,
};

struct aml_bt_config {
    u32 chip_type;
    u32 power_on;
    u32 recovery;
    u32 bt_sink;
    u32 antenna;
    u32 firmware_mode;
    u32 pin_mux;
    u32 br_digit_gain;
    u32 edr_digit_gain;
    u32 fwlog;
    u32 factory;
    u32 system;
    u32 can_switch_sbt;
    u32 isolation;
    u32 manf_cnt;
    u32 w1u_manf_rows;
    u32 apcf_manf_len;
    u32 manf_data_len;
    u8 mac[6];
    u8 rc_list[8][6];
    u32 rc_count;
    u32 coex_state;
    u8 apcf_manf_data[256];
    u8 manf_data[48];
    u8 w1u_manf_data[16][16];
};

/* Device state flags */
#define AML_BT_FLAG_RUNNING     BIT(0)
#define AML_BT_FLAG_RESET       BIT(1)
#define AML_BT_FLAG_TX_FLOW     BIT(2)
#define AML_BT_FLAG_RX_FLOW     BIT(3)

/* Register offsets (platform-specific) */
#define AML_BT_REG_INT_STATUS   0x00
#define AML_BT_REG_INT_MASK     0x04
#define AML_BT_REG_CTRL         0x08
#define AML_BT_REG_STAT         0x0c

/* Interrupt bits */
#define AML_BT_INT_RX_READY     BIT(0)
#define AML_BT_INT_TX_DONE      BIT(1)
#define AML_BT_INT_ERROR        BIT(2)

/* Maximum packet sizes */
#define AML_BT_MAX_HCI_CMD      260
#define AML_BT_MAX_HCI_EVENT    260
#define AML_BT_MAX_ACL_RX       1021
#define AML_BT_MAX_ACL_TX       1021
#define AML_BT_MAX_SCO_RX       64
#define AML_BT_MAX_SCO_TX       64

/* Device private structure */
struct aml_bt_dev {
    struct hci_dev *hdev;
    struct device *dev;
    struct list_head list;
    
    /* Platform identification */
    enum aml_bt_platform platform;
    enum aml_bt_transport transport;
    
    /* Hardware resources */
    void __iomem *base;         /* Mapped IO memory */
    int irq;                    /* Interrupt number */
    struct resource *mem_res;   /* Memory resource */
    
    /* State management */
    unsigned long flags;
    spinlock_t lock;
    
    /* Power management */
    struct clk *clk_core;
    struct clk *clk_peri;
    struct reset_control *reset;
    struct regulator *vddio;
    struct gpio_desc *reset_gpio;
    struct gpio_desc *enable_gpio;
    struct gpio_desc *btwakeup_gpio;
    struct gpio_desc *hostwake_gpio;
    int wake_irq;
    bool wake_irq_requested;
    bool wake_work_initialized;
    struct input_dev *input_dev;
    bool input_registered;
    struct wakeup_source *wakeup_source;
    struct work_struct wake_work;
    struct aml_bt_config config;
    
    /* Firmware management */
    const struct firmware *fw;
    char fw_name[256];
    
    /* Work queues and tasklets */
    struct workqueue_struct *workqueue;
    struct work_struct rx_work;
    struct work_struct tx_work;
    struct delayed_work fw_load_work;
    
    /* RX/TX buffers */
    struct sk_buff_head rx_queue;
    struct sk_buff_head tx_queue;
    struct list_head acl_channels;
    spinlock_t acl_channels_lock;
    
    /* Statistics */
    struct {
        u32 tx_pkts;
        u32 rx_pkts;
        u32 tx_errors;
        u32 rx_errors;
        u32 interrupts;
    } stats;
    
    /* Debug and logging */
    struct dentry *debugfs_dir;
    int debug_level;
    
    /* Phase 4: HCI command queue */
    struct aml_bt_cmd_queue *cmd_queue;
    struct completion cmd_complete;
    int cmd_result;
    
    /* Phase 4: Power management */
    void *pm_data;
    
    /* Platform-specific data */
    void *priv;
    void *coex;

    /* Transport callbacks */
    int (*open)(struct aml_bt_dev *dev);
    int (*close)(struct aml_bt_dev *dev);
    int (*send)(struct aml_bt_dev *dev, struct sk_buff *skb);

    /* Optional register and shared-memory access for AON/PMU and RC list */
    int (*read_reg)(struct aml_bt_dev *dev, u32 addr, u32 *val);
    int (*write_reg)(struct aml_bt_dev *dev, u32 addr, u32 val);
    int (*read_mem)(struct aml_bt_dev *dev, u32 addr, u8 *buf, u32 len);
    int (*write_mem)(struct aml_bt_dev *dev, u32 addr, const u8 *buf, u32 len);
    int (*transport_suspend)(struct aml_bt_dev *dev);
    int (*transport_resume)(struct aml_bt_dev *dev);
    int (*send_15p4)(struct aml_bt_dev *dev, struct sk_buff *skb);
    int (*uart_prepare)(struct aml_bt_dev *dev);
};

/* Transport callbacks */
struct aml_bt_transport_ops {
    int (*open)(struct aml_bt_dev *dev);
    int (*close)(struct aml_bt_dev *dev);
    int (*send)(struct hci_dev *hdev, struct sk_buff *skb);
    int (*recv)(struct aml_bt_dev *dev, struct sk_buff *skb);
};

/* Function prototypes */
int aml_bt_register_device(struct aml_bt_dev *dev);
int aml_bt_unregister_device(struct aml_bt_dev *dev);

/* Core HCI callbacks */
int aml_bt_open(struct hci_dev *hdev);
int aml_bt_close(struct hci_dev *hdev);
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb);
int aml_bt_setup(struct hci_dev *hdev);
int aml_bt_shutdown(struct hci_dev *hdev);
int aml_bt_flush(struct hci_dev *hdev);

/* Common utilities */
int aml_bt_alloc_dev(struct device *pdev, enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev);
void aml_bt_free_dev(struct aml_bt_dev *dev);

/* Power management */
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);

/* Device-tree, wakeup key and input helpers */
int aml_bt_init_wakeup_irq(struct aml_bt_dev *dev);
void aml_bt_cleanup_wakeup_irq(struct aml_bt_dev *dev);
int aml_bt_input_init(struct aml_bt_dev *dev);
void aml_bt_input_cleanup(struct aml_bt_dev *dev);
int aml_bt_handle_wake_keys(struct aml_bt_dev *dev);
int aml_bt_sync_rc_list(struct aml_bt_dev *dev, bool clear);
int aml_bt_coex_init(struct aml_bt_dev *dev);
void aml_bt_coex_cleanup(struct aml_bt_dev *dev);
int aml_bt_coex_rx_15p4(struct aml_bt_dev *dev, const u8 *packet, u32 len);
int aml_bt_sysfs_register(struct aml_bt_dev *dev);

/* Firmware loading */
int aml_bt_load_firmware(struct aml_bt_dev *dev);
void aml_bt_release_firmware(struct aml_bt_dev *dev);
int aml_bt_dev_reset(struct aml_bt_dev *dev);
int aml_bt_load_config(struct aml_bt_dev *dev);

/* Interrupt handling */
irqreturn_t aml_bt_irq_handler(int irq, void *data);

/* Logging macros (parameter must not be named "dev": the member is "dev") */
#define aml_bt_dbg(_bt, fmt, ...) \
    dev_dbg((_bt)->dev, fmt, ##__VA_ARGS__)
#define aml_bt_info(_bt, fmt, ...) \
    dev_info((_bt)->dev, fmt, ##__VA_ARGS__)
#define aml_bt_warn(_bt, fmt, ...) \
    dev_warn((_bt)->dev, fmt, ##__VA_ARGS__)
#define aml_bt_err(_bt, fmt, ...) \
    dev_err((_bt)->dev, fmt, ##__VA_ARGS__)

#endif /* __AML_BT_H__ */
