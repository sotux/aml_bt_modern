# AML Bluetooth Driver - API 参考（按实际源码核对）

> 本文档按 `core/*.h`、`platform/*.h`、`firmware/*.h`、`transport/uart/*.h` 的实际声明修订（2026-12-17）。
> 未在此列出的 `transport/usb/*.c`、`transport/sdio/*.c`、`transport/pci/*.c` 函数均为 `static` 内部实现，通过 `dev->open/close/send` 回调接入核心层，不构成对外 API。

---

## 1. 核心设备 API（`core/aml_bt.h`, `core/aml_bt_core.c`）

```c
/* 设备分配/释放 */
int aml_bt_alloc_dev(struct device *pdev, enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev);
void aml_bt_free_dev(struct aml_bt_dev *dev);

/* HCI 注册 */
int aml_bt_register_device(struct aml_bt_dev *dev);
int aml_bt_unregister_device(struct aml_bt_dev *dev);

/* HCI 回调 */
int aml_bt_open(struct hci_dev *hdev);
int aml_bt_close(struct hci_dev *hdev);
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb);
int aml_bt_setup(struct hci_dev *hdev);
int aml_bt_shutdown(struct hci_dev *hdev);
int aml_bt_flush(struct hci_dev *hdev);

/* 设备复位 / 配置 / 固件 */
int aml_bt_dev_reset(struct aml_bt_dev *dev);
int aml_bt_load_config(struct aml_bt_dev *dev);
int aml_bt_load_firmware(struct aml_bt_dev *dev);       /* 仅 request_firmware 缓存，不刷硬件 */
void aml_bt_release_firmware(struct aml_bt_dev *dev);

/* 中断 */
irqreturn_t aml_bt_irq_handler(int irq, void *data);

/* 电源 */
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
```

说明：
- `aml_bt_alloc_dev()` 创建 `hci_dev` 并设置 `hdev->open/close/send/setup/shutdown/flush/set_diag/set_bdaddr`；`transport` 由传输层在调用后填写。
- `aml_bt_send()` 只做包类型统计/校验（CMD/ACL/SCO/0x10/0xff）并调用 `dev->send(dev, skb)`；不直接访问硬件。
- `aml_bt_dev_reset()` 清空 RX/TX 队列、统计、可选翻转 `reset_gpio`、重新 `request_firmware()`（不向硬件刷写；真正刷写由传输层 `open` 完成）。
- `aml_bt_register_device()` 将 `dev->transport` 映射为 `hdev->bus`：USB→`HCI_USB`，SDIO→`HCI_SDIO`，UART→`HCI_UART`，PCIE→`HCI_VIRTUAL`。

### 1.1 枚举与核心结构

```c
enum aml_bt_platform {
    AML_BT_W1 = 0x01,
    AML_BT_W1U = 0x02,
    AML_BT_W2 = 0x03,
    AML_BT_W2L = 0x04,
};

enum aml_bt_transport {
    AML_BT_USB = 0,
    AML_BT_SDIO = 1,
    AML_BT_UART = 2,
    AML_BT_PCIE = 3,
};
```

`struct aml_bt_dev` 实际成员（节选）：

```c
struct aml_bt_dev {
    struct hci_dev *hdev;
    struct device *dev;
    struct list_head list;
    enum aml_bt_platform platform;
    enum aml_bt_transport transport;

    /* 资源 */
    void __iomem *base;
    int irq;
    struct resource *mem_res;
    struct clk *clk_core, *clk_peri;
    struct reset_control *reset;
    struct regulator *vddio;
    struct gpio_desc *reset_gpio, *enable_gpio, *btwakeup_gpio, *hostwake_gpio;
    int wake_irq;
    struct wakeup_source *wakeup_source;
    struct work_struct wake_work;

    /* 状态/队列 */
    unsigned long flags;                 /* AML_BT_FLAG_RUNNING/RESET/TX_FLOW/RX_FLOW */
    spinlock_t lock;
    struct workqueue_struct *workqueue;
    struct work_struct rx_work, tx_work;
    struct delayed_work fw_load_work;
    struct sk_buff_head rx_queue, tx_queue;
    struct list_head acl_channels;
    spinlock_t acl_channels_lock;
    struct { u32 tx_pkts, rx_pkts, tx_errors, rx_errors, interrupts; } stats;

    /* 配置/固件/调试 */
    struct aml_bt_config config;
    const struct firmware *fw;
    char fw_name[256];
    struct dentry *debugfs_dir;
    int debug_level;

    /* HCI 命令队列与 PM */
    struct aml_bt_cmd_queue *cmd_queue;
    struct completion cmd_complete;
    int cmd_result;
    void *pm_data;

    /* 传输层私有与回调 */
    void *priv;
    int (*open)(struct aml_bt_dev *dev);
    int (*close)(struct aml_bt_dev *dev);
    int (*send)(struct aml_bt_dev *dev, struct sk_buff *skb);
};
```

`struct aml_bt_config` 字段：`chip_type`, `power_on`, `recovery`, `bt_sink`, `antenna`, `firmware_mode`, `pin_mux`, `br_digit_gain`, `edr_digit_gain`, `fwlog`, `factory`, `system`, `can_switch_sbt`, `isolation`, `manf_cnt`（旧配置 `Manfcnt` 掩码）, `w1u_manf_rows`, `apcf_manf_len`, `mac[6]`, `rc_list[8][6]`, `rc_count`, `coex_state`, `apcf_manf_data[256]`, `w1u_manf_data[16][16]`。

默认 HCI 缓冲区限制：
```c
#define AML_BT_MAX_HCI_CMD   260
#define AML_BT_MAX_HCI_EVENT 260
#define AML_BT_MAX_ACL_RX    1021
#define AML_BT_MAX_ACL_TX    1021
#define AML_BT_MAX_SCO_RX    64
#define AML_BT_MAX_SCO_TX    64
```

---

## 2. HCI 命令队列 API（`core/aml_bt_hci.h`, `core/aml_bt_hci.c`）

```c
int aml_bt_cmd_queue_init(struct aml_bt_dev *dev);
void aml_bt_cmd_queue_cleanup(struct aml_bt_dev *dev);

int aml_bt_cmd_send(struct aml_bt_dev *dev, struct sk_buff *skb, u8 flags);
int aml_bt_cmd_send_sync(struct aml_bt_dev *dev, struct sk_buff *skb,
                         unsigned int timeout_ms);
int aml_bt_cmd_process_event(struct aml_bt_dev *dev, u8 event_code,
                             struct sk_buff *skb);
int aml_bt_cmd_get_status(struct aml_bt_dev *dev, u16 *pending, u16 *active);
int aml_bt_cmd_timeout_check(struct aml_bt_dev *dev);
int aml_bt_cmd_cancel(struct aml_bt_dev *dev, u16 opcode);
void aml_bt_cmd_cancel_all(struct aml_bt_dev *dev);
int aml_bt_cmd_get_stats(struct aml_bt_dev *dev, u32 *sent,
                         u32 *completed, u32 *errors);
```

- `flags`：`AML_BT_CMD_FLAG_URGENT (BIT0)`、`AML_BT_CMD_FLAG_NO_RETRY (BIT1)`、`AML_BT_CMD_FLAG_SYNC (BIT2)`。
- 超时：`AML_BT_CMD_TIMEOUT_MS = 3000`（jiffies 换算）；最大并发 `AML_BT_MAX_COMMANDS = 10`；默认重试上限 `3`（`NO_RETRY` 为 0）。
- `aml_bt_cmd_process_event()` 仅识别 `HCI_EV_CMD_COMPLETE (0x0e)` 并按 `opcode` 匹配 `active` 命令；用于传输层 `deliver_event`。

---

## 3. 数据通道 API（`core/aml_bt_data.h`, `core/aml_bt_data.c`）

```c
int aml_bt_data_chan_add(struct aml_bt_dev *dev, u16 handle,
                         u16 tx_mtu, u16 rx_mtu);
int aml_bt_data_chan_remove(struct aml_bt_dev *dev, u16 handle);

int aml_bt_data_send_acl(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_recv_acl(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_send_sco(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_recv_sco(struct aml_bt_dev *dev, struct sk_buff *skb);

int aml_bt_data_get_chan_stats(struct aml_bt_dev *dev, u16 handle,
                               u32 *tx_pkts, u32 *rx_pkts,
                               u32 *tx_bytes, u32 *rx_bytes);
int aml_bt_data_clear_stats(struct aml_bt_dev *dev, u16 handle);
void aml_bt_data_cleanup(struct aml_bt_dev *dev);
```

数据结构：`struct aml_bt_acl_chan`（handle, tx_mtu, rx_mtu, lock, stats）、`struct aml_bt_sco_chan`（handle, air_coding, frame_size, lock, stats）；音频编码 `AML_BT_AUDIO_ULAW/ALAW/LINEAR`。

---

## 4. 设备树 API（`core/aml_bt_dt.h`, `core/aml_bt_dt.c`）

```c
int aml_bt_parse_dt(struct device_node *node, struct aml_bt_dev *dev);
int aml_bt_get_platform_type(struct device_node *node);
int aml_bt_get_firmware_name(struct device_node *node, char *name, size_t size);
unsigned long aml_bt_get_clk_rate(struct device_node *node);
int aml_bt_get_irq(struct device_node *node, struct aml_bt_dev *dev);
struct gpio_desc *aml_bt_get_gpio(struct device *dev, const char *name);
struct clk *aml_bt_get_clk(struct device *dev, const char *name);

extern const struct of_device_id aml_bt_of_match_table[];
```

- compatible：`aml,w1-bt` / `aml,w1u-bt` / `aml,w2-bt` / `aml,w2l-bt`。
- 属性常量：`aml,platform`、`aml,firmware`、`aml,clk-rate`、`aml,power-domain`；旧驱动兼容字符串 `amlogic,aml-bt` / `amlogic, aml-bt`（现代代码中定义为宏，fallback 逻辑以实际实现为准）。
- `aml_bt_parse_dt()` 会为 `btwakeup` GPIO 注册下降沿 IRQ 并创建 `wakeup_source`；`btwakeup_gpio` 对应属性 `btwakeup-gpios`。

---

## 5. 电源管理 API（`core/aml_bt_pm.h`, `core/aml_bt_pm.c`）

```c
enum aml_bt_power_state {
    AML_BT_POWER_OFF = 0,
    AML_BT_POWER_SLEEP = 1,
    AML_BT_POWER_ACTIVE = 2,
};

int aml_bt_pm_init(struct aml_bt_dev *dev);
void aml_bt_pm_cleanup(struct aml_bt_dev *dev);
int aml_bt_enter_sleep(struct aml_bt_dev *dev);
int aml_bt_exit_sleep(struct aml_bt_dev *dev);
int aml_bt_set_power_state(struct aml_bt_dev *dev,
                           enum aml_bt_power_state state);
enum aml_bt_power_state aml_bt_get_power_state(struct aml_bt_dev *dev);
int aml_bt_wakeup_irq(struct aml_bt_dev *dev);
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
int aml_bt_runtime_suspend(struct device *dev);
int aml_bt_runtime_resume(struct device *dev);
int aml_bt_pm_get_stats(struct aml_bt_dev *dev, u64 *sleep_ms,
                        u64 *active_ms, u32 *sleep_count);
extern const struct dev_pm_ops aml_bt_pm_ops;
```

- 常量：`AML_BT_PM_SLEEP_TIMEOUT=180000`（ms），`AML_BT_PM_WAKEUP_TIME=50`（ms）。
- 当前为软件状态机/统计层，**不操作**真实 PMU/AON 寄存器；硬件序列待补（见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)）。

---

## 6. 平台抽象 API（`platform/aml_bt_platform.h`, `platform/aml_bt_platform.c`）

```c
enum aml_bt_platform_type {
    AML_BT_PLATFORM_W1 = 1,
    AML_BT_PLATFORM_W2 = 2,
    AML_BT_PLATFORM_W2L = 3,
};

struct aml_bt_platform_config {
    enum aml_bt_platform_type type;
    void __iomem *reg_base;
    phys_addr_t reg_phys;
    unsigned int irq;
    u32 features;
    u32 fw_version;
};

int aml_bt_platform_detect_type(struct platform_device *pdev);
int aml_bt_platform_get_config(struct platform_device *pdev,
                               struct aml_bt_platform_config *cfg);
const char *aml_bt_platform_name(enum aml_bt_platform_type type);
```

- `aml_bt_platform_detect_type()`：读 `aml,platform`（w1/w2/w2l）或 `aml,hw-rev`（<0x20 W1，<0x30 W2，≥0x30 W2L），默认 W2。
- `aml_bt_platform_get_config()`：可选映射 `IORESOURCE_MEM`、读取 IRQ、`aml,features`、`aml,fw-version`。
- 注意：平台驱动 `platform/aml_bt_w1/w2/w2l.c` 中定义的 0xc1000000 等 MMIO 寄存器模型不是 combo 芯片真实 BT PMU/AON 地址；真实寄存器需经传输层命令访问，详见 [ARCHITECTURE.md](./ARCHITECTURE.md) 第 3/5 节。

---

## 7. 固件镜像 API（`firmware/aml_bt_firmware.h`, `firmware/aml_bt_firmware.c`）

```c
const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type);
int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data, size_t size);
int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name);
```

- 当前实现按真实 Amlogic 裸头校验：W1/W2/W2L 为 8 字节头 `[iccm_total, dccm_size]`；W1U 为 12 字节头 `[iccm_total, add_size, dccm_size]`（`dccm_size == 0x0cc0006f` 时按 8 字节头兼容处理）；`iccm_total` 含 ROM（W1/W1U/W2 `0x40000`，W2L `0x60000`）。
- `aml_bt_get_firmware_name()` 返回 `aml/w1_bt_fw_uart.bin`、`aml/w2_bt_fw_uart.bin`、`aml/w2l_bt_15p4_fw_uart.bin`；USB/PCIe 固件名由各传输 probe 设置。详细布局见 [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)。

---

## 8. UART 传输公开 API（`transport/uart/aml_bt_uart.h`）

```c
int aml_bt_uart_start(struct aml_bt_dev *dev);
void aml_bt_uart_stop(void);
bool aml_bt_uart_ready(void);
```

- W1 SDIO 路径在 I/O 的 `aml_bt_sdio_probe_w1` → 延迟工作项 `aml_bt_sdio_w1_start_work` 中完成 PMU 上电后调用 `aml_bt_uart_start()`。
- 当前实现默认设备 `ttyS1`、H4 协议、TCI 0xfef0-0xfef3；按平台选择 `aml/w{1,1u,2,2l...}_bt_fw_uart.bin` 并解析真实裸头，支持 0xFC22 wakeup/ManfData 参数。W1U SDIO 由 SDIO 驱动先下载 ADD patch 后再调用 UART。

---

## 9. 传输层回调约定

传输层通过设置 `struct aml_bt_dev` 的以下字段与核心交互（无独立公开头文件）：

```c
dev->transport = AML_BT_USB | AML_BT_SDIO | AML_BT_UART | AML_BT_PCIE;
dev->priv      = transport_private;
dev->open      = int (*)(struct aml_bt_dev *dev);
dev->close     = int (*)(struct aml_bt_dev *dev);
dev->send      = int (*)(struct aml_bt_dev *dev, struct sk_buff *skb);
dev->fw_name   = "aml/<firmware>.bin";
```

- `dev->open()`：开始传输（下载/启动固件、初始化 ring、启动 poll work 等）；
- `dev->send()`：接收来自 `aml_bt_send()` 的 skb（`bt_cb(skb)->pkt_type` 区分 CMD/ACL/SCO/0x10/0xff），应只入队或提交异步工作；
- `dev->close()`：停止 work、清队列、释放 IRQ/资源。

---

## 10. 返回值约定

- 成功：0 或正值；失败：负 errno。
- 常用错误码：`-EINVAL`、`-ENOMEM`、`-ENODEV`、`-EBUSY`、`-ETIMEDOUT`、`-ENOTSUPP`（15.4 未支持等）、`-EMSGSIZE`（ACL 超 1032 字节等）。

---

**最后更新**: 2026-12-17
