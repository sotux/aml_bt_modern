# AML Bluetooth Driver - API 参考（按实际源码核对）

> 本文档按 `core/*.h`、`platform/*.h`、`firmware/*.h`、`transport/uart/*.h`、`transport/sdio/*.h`、`transport/usb/*.c`、`transport/pci/*.c` 的公开声明及实际 `EXPORT_SYMBOL_GPL` 修订（2026-12-20）。
> 传输层私有实现（`transport/usb`、`transport/sdio`、`transport/pci`）除本文列出的导出符号外均为 `static` 函数；各传输层通过 `struct aml_bt_dev` 的回调字段或内部启动流程接入核心层（见第 9 节）。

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

/* 共存 / sysfs / 唤醒键 */
int aml_bt_coex_init(struct aml_bt_dev *dev);
void aml_bt_coex_cleanup(struct aml_bt_dev *dev);
int aml_bt_coex_rx_15p4(struct aml_bt_dev *dev, const u8 *packet, u32 len);
int aml_bt_sysfs_register(struct aml_bt_dev *dev);

/* 中断 */
irqreturn_t aml_bt_irq_handler(int irq, void *data);

/* 电源 */
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
```

说明：
- `aml_bt_alloc_dev()` 分配 `aml_bt_dev` 和 `hci_dev`，初始化锁/队列/workqueue/debugfs/PM/命令队列及默认配置，**不设置 HCI 回调和 `hdev->bus`**；`transport` 及传输回调由传输层填写。
- `aml_bt_register_device()` 设置 `hdev->bus`（USB→`HCI_USB`，SDIO→`HCI_SDIO`，UART→`HCI_UART`，PCIE→`HCI_VIRTUAL`）和 `open/close/send/setup/shutdown/flush/set_diag/set_bdaddr` 回调；仅当 `dev->read_reg` 存在时初始化 input/wakeup IRQ；随后 `hci_register_dev()`、`aml_bt_sysfs_register()`、`aml_bt_coex_init()` 并将设备加入全局列表。
- `aml_bt_open()` 设置 `AML_BT_FLAG_RUNNING`、调用 `aml_bt_load_config()`、执行 `dev->open()`，然后 `aml_bt_dev_reset()`。
- `aml_bt_send()` 只做包类型统计/校验（CMD/ACL/SCO/0x10/0xff）并调用 `dev->send(dev, skb)`；不直接访问硬件。
- `aml_bt_dev_reset()` 清空 RX/TX 队列、统计并可选翻转 `reset_gpio`；**不重新加载或刷写固件**（固件下载/启动由传输层 `open`/UART 路径完成）。
- `aml_bt_load_firmware()` 是辅助函数：通过 `request_firmware()` 将镜像缓存到 `dev->fw`，树内当前没有调用者；释放使用 `aml_bt_release_firmware()`。
- `aml_bt_load_config()` 读取 `aml/aml_bt.conf`（存在时）并解析 `BtChip`、`BtPowerOn`、`BtRecovery`、`BtSink`、`BtAntenna`、`FirmwareMode`、`ChangePinMux`、`BrDigitGain`、`EdrDigitGain`、`Btfwlog`、`Btfactory`、`Btsystem`、`CanSwitchSBT`、`BtIsolation`、`Manfcnt`、`APCF_config_manf_data`、`ManfData`、`W1UManfData` 等键；文件不存在时返回 0 并保留默认值。
- `aml_bt_unregister_device()` 只从全局链表移除并调用 `hci_unregister_dev()`；输入设备、唤醒 IRQ、sysfs、调试项和 workqueue 等资源由 `aml_bt_free_dev()` 统一清理（释放前应先停止/注销传输层）。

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
    bool wake_irq_requested;
    bool wake_work_initialized;
    struct input_dev *input_dev;
    bool input_registered;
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
    void *coex;
    int (*open)(struct aml_bt_dev *dev);
    int (*close)(struct aml_bt_dev *dev);
    int (*send)(struct aml_bt_dev *dev, struct sk_buff *skb);
    int (*read_reg)(struct aml_bt_dev *dev, u32 addr, u32 *val);
    int (*write_reg)(struct aml_bt_dev *dev, u32 addr, u32 val);
    int (*read_mem)(struct aml_bt_dev *dev, u32 addr, u8 *buf, u32 len);
    int (*write_mem)(struct aml_bt_dev *dev, u32 addr, const u8 *buf, u32 len);
    int (*transport_suspend)(struct aml_bt_dev *dev);
    int (*transport_resume)(struct aml_bt_dev *dev);
    int (*send_15p4)(struct aml_bt_dev *dev, struct sk_buff *skb);
    int (*uart_prepare)(struct aml_bt_dev *dev);
};
```

`struct aml_bt_config` 字段：`chip_type`, `power_on`, `recovery`, `bt_sink`, `antenna`, `firmware_mode`, `pin_mux`, `br_digit_gain`, `edr_digit_gain`, `fwlog`, `factory`, `system`, `can_switch_sbt`, `isolation`, `manf_cnt`（旧配置 `Manfcnt` 掩码）, `w1u_manf_rows`, `apcf_manf_len`, `manf_data_len`, `mac[6]`, `rc_list[8][6]`, `rc_count`, `coex_state`, `apcf_manf_data[256]`, `manf_data[48]`, `w1u_manf_data[16][16]`。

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

- `struct aml_bt_cmd_queue`：`lock`、`pending`/`active` 链表、`timeout_timer`、`max_commands`、`num_pending`、`total_sent/total_completed/total_errors`。
- `struct aml_bt_cmd_entry`：`list`、`hdr`、`skb`、`opcode`、`flags`、`deadline`、`retries`、`max_retries`。
- `flags`：`AML_BT_CMD_FLAG_URGENT (BIT0)`、`AML_BT_CMD_FLAG_NO_RETRY (BIT1)`、`AML_BT_CMD_FLAG_SYNC (BIT2)`。
- 超时：`AML_BT_CMD_TIMEOUT_MS = 3000`、`AML_BT_CMD_TIMEOUT_JIFFIES = msecs_to_jiffies(AML_BT_CMD_TIMEOUT_MS)`；最大并发 `AML_BT_MAX_COMMANDS = 10`；默认重试上限 `3`（`NO_RETRY` 为 0）。
- `aml_bt_cmd_process_event()` 仅识别 `HCI_EV_CMD_COMPLETE (0x0e)` 并按 `opcode` 匹配 `active` 命令；其他事件返回 `-ENOTSUPP`，未匹配命令返回 `-ENOENT`。`aml_bt_cmd_send()` 在已有 active 命令时排队到 `pending`；`aml_bt_cmd_timeout_check()` 可手动触发超时处理。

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

数据结构：`struct aml_bt_acl_chan`（list, handle, tx_mtu, rx_mtu, lock, stats）、`struct aml_bt_sco_chan`（handle, air_coding, frame_size, lock, stats）；数据包类型 `enum aml_bt_data_type`（`AML_BT_DATA_ACL/SCO/LE`）；音频编码 `AML_BT_AUDIO_ULAW/ALAW/LINEAR`。

- `aml_bt_data_chan_add()`：`tx_mtu`/`rx_mtu` 为 0 时分别使用 `AML_BT_MAX_ACL_TX`（1021）/`AML_BT_MAX_ACL_RX`（1021）。
- `aml_bt_data_send_acl()`/`send_sco()` 校验 HCI 头后调用 `dev->send()`；无传输回调时释放 skb 并返回 `-ENODEV`。
- `aml_bt_data_recv_acl()`/`recv_sco()` 更新 ACL channel 统计（仅 ACL）后通过 `hci_recv_frame()` 上交 HCI 核心，不做额外重组；`get_chan_stats()` 找不到 channel 返回 `-ENOENT`；`clear_stats()` handle=0 时清空全部 channel；`cleanup()` 从链表摘除全部 channel（对象由 devm 管理）。

---

## 4. 设备树 / 唤醒键 / input API（`core/aml_bt_dt.h`, `core/aml_bt_dt.c`, `core/aml_bt.h`）

```c
int aml_bt_parse_dt(struct device_node *node, struct aml_bt_dev *dev);
int aml_bt_get_platform_type(struct device_node *node);
int aml_bt_get_firmware_name(struct device_node *node, char *name, size_t size);
unsigned long aml_bt_get_clk_rate(struct device_node *node);
int aml_bt_get_irq(struct device_node *node, struct aml_bt_dev *dev);
struct gpio_desc *aml_bt_get_gpio(struct device *dev, const char *name);
struct clk *aml_bt_get_clk(struct device *dev, const char *name);
int aml_bt_init_wakeup_irq(struct aml_bt_dev *dev);
void aml_bt_cleanup_wakeup_irq(struct aml_bt_dev *dev);
int aml_bt_input_init(struct aml_bt_dev *dev);
void aml_bt_input_cleanup(struct aml_bt_dev *dev);
int aml_bt_sync_rc_list(struct aml_bt_dev *dev, bool clear);

extern const struct of_device_id aml_bt_of_match_table[];
```

- compatible：`aml,w1-bt` / `aml,w1u-bt` / `aml,w2-bt` / `aml,w2l-bt`，另兼容旧字符串 `amlogic,aml-bt` / `amlogic, aml-bt`（映射为 W1）。
- 属性常量：`aml,platform`、`aml,firmware`、`aml,clk-rate`、`aml,power-domain`、`aml,features`、`aml,fw-version`；`aml,platform` 支持 `w1`/`w1u`/`w2`/`w2l`，未知字符串返回 `-EINVAL`；缺省时按 compatible 回退，无匹配返回 `-ENODEV`。`aml_bt_get_clk_rate()` 默认返回 24 MHz。
- `aml_bt_parse_dt()` 解析 platform、IRQ（失败时告警并使用 0）、`core`/`peripheral` clocks、clock rate、`reset`/`enable`/`bt_en`/`btwakeup`/`hostwake` GPIO 和 DT 固件名；调用 `aml_bt_init_wakeup_irq()` 初始化 `btwakeup` 唤醒 IRQ（`btwakeup` GPIO 或旧 `aml_bt` 节点 `btwakeup-gpios`，下降沿触发，工作项执行 `aml_bt_handle_wake_keys()` → `aml_bt_wakeup_irq()`）和 `wakeup_source`。
- `aml_bt_input_init()` 注册名称为 `input_btrcu` 的 input 设备，上报 `KEY_POWER` 和 Netflix 键（468）；`aml_bt_input_cleanup()` 在已注册时注销并释放 input 设备。
- `aml_bt_sync_rc_list()` 将 `config.rc_list`（最多 8 项、每项 6 字节）同步到传输层共享内存：W1 直接返回 0，W1U SDIO 使用 `0xa163c0`、W1U USB 使用 `0x93bba0`，W2/W2L 使用 `0x514940`（`AML_BT_RC_LIST_ADDR`）；`clear=true` 时写入全零列表。`aml_rclist` sysfs 写入后也会调用它。
- `core/aml_bt_dt.h` 与 `firmware/aml_bt_firmware.h` 均声明名为 `aml_bt_get_firmware_name()` 的不同接口：前者从 DT 的 `aml,firmware` 属性读取名称，后者按 `enum aml_bt_platform_type` 返回默认固件名；调用时需按所在模块包含对应头文件。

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
int aml_bt_handle_wake_keys(struct aml_bt_dev *dev);
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
int aml_bt_runtime_suspend(struct device *dev);
int aml_bt_runtime_resume(struct device *dev);
int aml_bt_pm_get_stats(struct aml_bt_dev *dev, u64 *sleep_ms,
                        u64 *active_ms, u32 *sleep_count);
extern const struct dev_pm_ops aml_bt_pm_ops;
```

- 常量：`AML_BT_PM_SLEEP_TIMEOUT=180000`（ms），`AML_BT_PM_WAKEUP_TIME=50`（ms）；当前没有自动睡眠定时器（timer handler 为空，这两个常量未被用于自动切换）。
- 状态机在 `AML_BT_POWER_OFF/SLEEP/ACTIVE` 之间切换：`aml_bt_enter_sleep()` 调用 `hci_suspend_dev()`、`dev->transport_suspend()`，关闭 `enable_gpio` 和 clocks；重复进入睡眠返回 `-EALREADY`。`aml_bt_exit_sleep()` 恢复 clocks/GPIO、`dev->transport_resume()`、`hci_resume_dev()` 并调用 `aml_bt_handle_wake_keys()`；非睡眠状态调用返回 `-EALREADY`。
- `aml_bt_handle_wake_keys()` 通过 `dev->read_reg/write_reg` 读取 `0xf00044`（AON A17）的 bit5/bit6，清除对应位并通过 input 设备上报 `KEY_POWER` / Netflix 键（468）；无寄存器回调或无 input 设备时安全返回。
- `aml_bt_wakeup_irq()` 在睡眠状态下调用 `aml_bt_exit_sleep()`，否则返回 0。
- 真实的 AON/PMU 寄存器访问和 WiFi/BT 共享电源时序由传输层（如 SDIO/共享 `aml_sdio` ops）完成；PM 层本身只保留状态/统计和上述回调编排。

---

## 6. 平台抽象 API（`platform/aml_bt_platform.h`, `platform/aml_bt_platform.c`）

```c
enum aml_bt_platform_type {
    AML_BT_PLATFORM_W1 = 1,
    AML_BT_PLATFORM_W2 = 2,
    AML_BT_PLATFORM_W2L = 3,
    AML_BT_PLATFORM_W1U = 4,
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

- `aml_bt_platform_detect_type()`：无 `of_node` 返回 `-ENODEV`；先读 `aml,platform`（`w1`/`w1u`/`w2`/`w2l`）；否则按 `aml,hw-rev` 判断（≥0x30 W2L，≥0x20 W2，≥0x10 W1），默认 W2。
- `aml_bt_platform_get_config()`：检测平台类型、读取 `IORESOURCE_MEM` 的物理地址但**不 ioremap**（`reg_base=NULL`，如存在 MMIO resource 会打印警告，提示使用传输层寄存器访问）、读取 IRQ（缺失时告警并设为 0）、`aml,features`、`aml,fw-version`。
- 头文件仅保留平台类型、配置结构（`aml_bt_platform_config`）和配置 helper；已移除未使用的 `struct aml_bt_platform_ops`、`struct aml_bt_platform_device` 及平台头文件中的 `AML_BT_FEAT_*`、`AML_BT_POWER_*`、`AML_BT_FLAG_*` 常量。
- 注意：平台驱动 `platform/aml_bt_w1/w2/w2l.c` 中虚构的 MMIO/IRQ/电源及 HW 加速/DMA/cache 代码已移除，现仅管理可选 `bififo` 时钟；真实 BT PMU/AON 寄存器需经传输层命令访问，详见 [ARCHITECTURE.md](./ARCHITECTURE.md) 第 3/5 节。

---

## 7. 固件镜像 API（`firmware/aml_bt_firmware.h`, `firmware/aml_bt_firmware.c`）

```c
const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type);
int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data, size_t size);
int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name);
```

- 当前实现按真实 Amlogic 裸头校验：W1/W2/W2L 为 8 字节头 `[iccm_total, dccm_size]`；W1U 为 12 字节头 `[iccm_total, add_size, dccm_size]`（`dccm_size == 0x0cc0006f` 时按 8 字节头兼容处理，`dccm_size=add_size`、`add_size=0`）；`iccm_total` 含 ROM（W1/W1U/W2 `0x40000`，W2L `0x60000`）。校验要求 `rom_size <= iccm_total <= rom_size + 1 MiB`、`dccm_size <= 1 MiB`、`add_size <= 256 KiB` 且 `hdr_size + iccm_total + add_size + dccm_size <= size`。`aml_bt_load_firmware_image()` 会 `request_firmware()`、校验后释放，不做硬件下载。
- `aml_bt_get_firmware_name()` 返回 `aml/w1_bt_fw_uart.bin`、`aml/w1u_bt_fw_uart.bin`、`aml/w2_bt_fw_uart.bin`、`aml/w2l_bt_15p4_fw_uart.bin`，未知类型返回 `NULL`；USB/PCIe/SDIO 传输 probe 会设置对应传输使用的固件名（如 `w1u_bt_fw_usb.bin`、`w2_bt_fw_usb.bin`、`w2l_bt_15p4_fw_usb.bin`）。
- W1 WiFi 固件 `firmware/w1_wifi_fw.bin` 由 `aml_w1_mac80211` 直接通过 `request_firmware("aml/w1_wifi_fw.bin")` 加载，不在本蓝牙固件校验 API 中。详细布局见 [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)。

---

## 8. UART 传输公开 API 与 SDIO 诊断导出（`transport/uart/aml_bt_uart.h`, `transport/sdio/aml_bt_sdio.c`）

```c
int aml_bt_uart_start(struct aml_bt_dev *dev);
void aml_bt_uart_stop(void);
bool aml_bt_uart_ready(void);

int aml_bt_sdio_w1_read_efuse_mac(struct aml_bt_dev *dev, u8 mac[6]);
int aml_bt_sdio_w1_read_pmu(struct aml_bt_dev *dev, u32 regs[4]);
```

- `aml_bt_uart_start()` 打开 `ttyS1`、执行 TCI 固件下载、注册 `HCI_UART` HCI 设备；若已有 transport 正在运行返回 `-EBUSY`。`aml_bt_uart_stop()` 可在未启动时安全调用，负责注销 HCI、取消延迟工作、关闭 tty 并释放状态。`aml_bt_uart_ready()` 在 UART transport 已启动时为真。
- SDIO/PCIe 侧带路径在延迟工作项中启动 UART：W1 SDIO 为 `aml_bt_sdio_probe_w1` → `aml_bt_sdio_w1_start_work`（PMU 上电后调用 `aml_bt_uart_start()`）；W1U SDIO 为 `aml_bt_sdio_w1u_start_work`（通过 `dev->uart_prepare` 在更新波特率之后、UART 固件下载之前下载 ADD patch）；W2/W2L SDIO 为 `aml_bt_sdio_uart_start_work`；W2 PCIe 为 `aml_bt_pcie_start_work`。USB 传输使用自己的 CBW/SRAM rings，不经过 UART HCI 启动。
- 当前实现默认设备 `ttyS1`、H4 协议、TCI `0xfef0`-`0xfef3`，默认 115200 启动后升到 4M；按平台选择 `aml/w{1,1u,2,2l...}_bt_fw_uart.bin` 并解析真实裸头，支持 0xFC22 wakeup/ManfData 参数。`force_central=true`（默认）时设置 `hdev->link_mode |= HCI_LM_MASTER`，并跳过额外的 `HCI_QUIRK_RESET_ON_CLOSE` 复位。
- UART 模块参数（`transport/uart/aml_bt_uart.c`）：
  - `flow_control`（bool，默认 true）：启用 UART CTS/RTS 硬件流控。
  - `max_acl_pkts`（uint，默认 0）：限制上报给 HCI core 的控制器 ACL 包数，0 不限制。
  - `acl_pace_ms`（uint，默认 10）：写入 UART 的 ACL 包最小间隔，0 禁用。
  - `gap_probe_ms`（uint，默认 0）：ACL completion 间隔超过阈值时用诊断 HCI 命令探测控制器，0 禁用。
  - `keepalive_ms`（uint，默认 0）：周期性 HCI keepalive 间隔，0 禁用。
  - `uart_baud`（uint，默认 4000000）：运行波特率。
  - `antenna_override`（int，默认 -1）：覆盖 `BtAntenna`（0/1/2，-1 使用固件配置）。
  - `bt_sink_override`（int，默认 -1）：覆盖 `BtSink`（0/1，-1 使用固件配置）。
  - `br_only`（bool，默认 false）：对所有设备禁用 EDR 包类型。
  - `br_only_addrs`（charp，默认 NULL）：逗号/空格分隔的远端 BD 地址列表，强制这些地址使用 BR-only。
  - `auto_br_only`（bool，默认 true）：ACL completion 停顿后自动将该 ACL 链路降级为 BR-only。
  - `auto_br_stall_ms`（uint，默认 500）：自动 BR-only 停顿阈值，0 禁用。
  - `auto_br_min_outstanding`（uint，默认 2）：自动 BR-only 检测所需的最小在途 ACL 包数。
  - `force_central`（bool，默认 true）：强制本地设备作为 ACL 链路的 central。
  - `max_acl_mtu`（uint，默认 0）：限制上报给 HCI core 的控制器 ACL MTU，0 不限制。
- SDIO 导出的 W1 诊断辅助函数：`aml_bt_sdio_w1_read_efuse_mac(dev, mac)` 从 W1 eFuse（word 0x2/0x3）读取并校验 BT MAC（仅 W1 支持，非法/全零返回失败）；`aml_bt_sdio_w1_read_pmu(dev, regs[4])` 读取 W1 的 BT PMU/AON 寄存器（`regs[0..2]` 为 `0xf03038/0xf0303c/0xf03040`，`regs[3]` 为 `0xf000d4`）；非 W1 平台返回 `-EOPNOTSUPP`。
- SDIO 窗口访问约定：`transport/sdio/aml_bt_sdio.c` 的 `map_and_read/write`、`mem_read/write`、`setup_map`、`download_block` 现在在同一个 `sdio_claim_host()` 作用域内完成 `RG_SDIO_IF_MISC_CTRL`/`bt_base_reg`/`sram_base_reg` 基址设置与 func5/func7 目标访问（内部使用 `*_locked` helper）；与 W1 共享层 `aml_sdio.ko` 的 FUNC5 窗口访问通过卡级 host claim 串行化。W1 `aml_sdio` 的 `struct amlw_hif_ops` 还提供可选 `hi_bus_claim()/hi_bus_release()` 属主作用域（当前任务可嵌套跳过重复锁/claim），供 WiFi IRQ、BT 字访问、DPD 下载与 SDIO 校准批量使用；不改变已导出的符号签名。

---

## 9. 传输层回调约定

传输层通过设置 `struct aml_bt_dev` 的字段与核心交互（回调类型直接定义在 `core/aml_bt.h`；`struct aml_bt_transport_ops` 仅为头文件中的未使用声明，当前实现不使用它）：

```c
dev->transport = AML_BT_USB | AML_BT_SDIO | AML_BT_UART | AML_BT_PCIE;
dev->priv      = transport_private;
dev->fw_name   = "aml/<firmware>.bin";

/* USB（HCI 由核心注册时设置） */
dev->open      = int (*)(struct aml_bt_dev *dev);
dev->close     = int (*)(struct aml_bt_dev *dev);
dev->send      = int (*)(struct aml_bt_dev *dev, struct sk_buff *skb);

/* SDIO / PCIe / USB 共享：寄存器/共享内存访问和 PM */
dev->read_reg  = int (*)(struct aml_bt_dev *dev, u32 addr, u32 *val);
dev->write_reg = int (*)(struct aml_bt_dev *dev, u32 addr, u32 val);
dev->read_mem  = int (*)(struct aml_bt_dev *dev, u32 addr, u8 *buf, u32 len);
dev->write_mem = int (*)(struct aml_bt_dev *dev, u32 addr, const u8 *buf, u32 len);
dev->transport_suspend = int (*)(struct aml_bt_dev *dev);
dev->transport_resume  = int (*)(struct aml_bt_dev *dev);

/* UART / W1U SDIO */
dev->send_15p4 = int (*)(struct aml_bt_dev *dev, struct sk_buff *skb);
dev->uart_prepare = int (*)(struct aml_bt_dev *dev);
```

- UART HCI 路径（SDIO W1/W1U/W2/W2L、PCIe W2 以及 UART 直接路径）由 `transport/uart/aml_bt_uart.c` 自己注册 `HCI_UART` 设备；这些 SDIO/PCIe 驱动不设置 `dev->open/close/send`，而是设置寄存器/内存/PM 回调和延迟启动工作项，或调用 `aml_bt_uart_start()`。`dev->send_15p4` 在 UART 启动时设置，供 coex 15.4 数据发送使用。
- USB 驱动设置 `dev->open/close/send` 与 `read_reg/write_reg/read_mem/write_mem`、`transport_suspend/resume`，由核心的 `aml_bt_open()/aml_bt_send()` 调用；USB 模块参数 `poll_ms`（uint，默认 0，自动 8ms/1ms sink 模式）、`cbw_inline`（bool，默认 false，短 W2 SRAM 写使用 CBW reserved inline data）定义在 `transport/usb/aml_bt_usb.c`。
- `dev->open()`：开始传输（下载/启动固件、初始化 ring、启动 poll work 等）；
- `dev->send()`：接收来自 `aml_bt_send()` 的 skb（`bt_cb(skb)->pkt_type` 区分 CMD/ACL/SCO/0x10/0xff），应只入队或提交异步工作；
- `dev->close()`：停止 work、清队列、释放 IRQ/资源；
- `dev->read_reg/write_reg` 用于 AON/PMU、wake key 和 sysfs `bt_logctrl`；`write_mem`/`read_mem` 用于 RC list 等共享内存；缺失时相关辅助功能返回 `-EOPNOTSUPP` 或跳过。

---

## 10. 返回值约定

- 成功：0 或正值；失败：负 errno。
- 常用错误码：`-EINVAL`（参数错误）、`-ENOMEM`、`-ENODEV`（设备/transport 不可用）、`-EBUSY`（transport 已运行或 HCI 已打开）、`-ETIMEDOUT`（HCI 命令超时）、`-ENOTSUPP`（HCI event 非 CMD_COMPLETE 等不支持操作）、`-EOPNOTSUPP`（缺少寄存器回调或平台不支持）、`-ENOENT`（channel/命令/DT 固件名未找到）、`-EALREADY`（重复进入/退出睡眠）、`-ENAMETOOLONG`（DT 固件名过长）。

---

**最后更新**: 2026-12-20
