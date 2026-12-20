# Amlogic 旧版 BT 驱动源码总览

本文档基于以下旧驱动源码整理，用于 `aml_bt_modern` 重构时对照实现：

- `aml_bt/`：BT 内核驱动、用户态 `aml_hciattach`、共存驱动 `coex_driver`
- `w1-aml/`：W1 系列 WiFi/BT 共用芯片的 WiFi 驱动、PMU/接口寄存器定义
- `w2-aml/`：W2/W2L 系列 WiFi/BT 共用芯片的 WiFi 驱动、PMU/接口寄存器定义

> 旧驱动的核心设计特点：**WiFi 驱动拥有物理总线（USB/SDIO/PCIe）和芯片供电/PMU，BT 驱动作为上层平台驱动复用 WiFi 驱动导出的总线操作接口**。这一点与 `aml_bt_modern` 将平台/传输层独立出来的设计差异很大，是移植时需要重点注意的地方。

---

## 1. 芯片与传输矩阵

| 芯片家族 | 传输方式 | 内核驱动入口 | 固件文件 | 备注 |
|---------|---------|-------------|---------|------|
| W1 | UART | `aml_hciattach` + `coex_driver` | `w1_bt_fw_uart.bin` | 早期芯片，HCI/下载均走 UART H4/H5 |
| W1 | SDIO | `sdio_driver_bt`(`sdio_bt`) | `w1_bt_fw_uart.bin`（SDIO 仅做上电/补丁/唤醒） | 与 WiFi 共用 SDIO，HCI 走 UART |
| W1U | UART | `aml_hciattach` | `w1u_bt_fw_uart.bin` | 带 15KB additional ICCM |
| W1U | SDIO | `w1u/w1u_sdio_bt.c`(+`sdio_driver_bt`) | `w1u_bt_fw_uart.bin` | SDIO 负责上电/补丁下载/唤醒，HCI 走 UART |
| W1U | USB | `w1u/w1u_usb_bt.c` | `w1u_bt_fw_usb.bin` | 字符设备 `/dev/aml_btusb`，自行注册 HCI |
| W2 | UART | `aml_hciattach` | `w2_bt_fw_uart.bin` | 432KB ICCM + 128KB DCCM |
| W2 | SDIO | `w2/w2_sdio_bt.c` | `w2_bt_fw_uart.bin` | 字符设备 `/dev/stpbt`，上电/固件走 SDIO |
| W2 | USB | `w2/w2_usb_bt.c` | `w2_bt_fw_usb.bin` | 字符设备 `/dev/aml_btusb` |
| W2 | PCIe | `w2/w2_pcie_bt.c`（`w2_bt_entry.c` 中 `amlbt_w2p_init` 默认被注释掉） | `w2_bt_fw_uart.bin` | 通过 AON 域 PCIe 访问 BT |
| W2L | UART | `aml_hciattach` + `coex_driver` | `w2l_bt_15p4_fw_uart.bin` | 支持 BT + 15.4(zigbee/thread)，384KB ROM |
| W2L | SDIO | `w2l/w2l_sdio_bt.c` | `w2l_bt_15p4_fw_uart.bin` | `/dev/stpbt` |
| W2L | USB | `w2l/w2l_usb_bt.c` | `w2l_bt_15p4_fw_usb.bin` | `/dev/aml_btusb`，含 15.4 专用 FIFO |
| 2024 统一驱动 | USB/SDIO 自适应 | `usb_driver_bt/amlbt.c` | 同 W1U/W2/W2L | 单模块同时走字符设备下载 + HCI |

### 接口类型编码（`amlbt_if_type`）

来自 `aml_bt/aml_bt/w1u/common.h`、`w2l/common.h`：

```c
#define AMLBT_PD_ID_INTF        0x7        /* bit[2:0] 接口类型 */
#define AMLBT_PD_ID_FAMILY      (0x1f<<9)  /* 家族编码 */
#define AMLBT_INTF_SDIO         0x0
#define AMLBT_INTF_USB          0x01
#define AMLBT_INTF_PCIE         0x02
#define AMLBT_FAMILY_W1         (0x01<<9)
#define AMLBT_FAMILY_W1U        (0x02<<9)
#define AMLBT_FAMILY_W2         (0x03<<9)
#define AMLBT_FAMILY_W2L        (0x04<<9)
```

实际模块参数取值（见 `aml_hciattach/aml_multibt.c` 的 `aml_drv[]`）：

| 模块 | `amlbt_if_type` | 含义 |
|------|-----------------|------|
| `aml_w1u_s` | 1280 (`0x500`) | W1U + SDIO |
| `aml_w1u` | 1281 (`0x501`) | W1U + USB |
| `aml_w2_s` | 1536 (`0x600`) | W2 + SDIO |
| `aml_w2_u` | 1537 (`0x601`) | W2 + USB |
| `aml_w2_p` | 1538 (`0x602`) | W2 + PCIe |
| `aml_w2l_s` | 2048 (`0x800`) | W2L + SDIO |
| `aml_w2l_u` | 2049 (`0x801`) | W2L + USB |

家族低 3 位之外还有 `FAMILY_VER`（bit6-8），例如 0x500 中的 0x100 即版本位。

---

## 2. 源码目录结构

### 2.1 `aml_bt/aml_bt/`（BT 驱动主体）

```
aml_bt/aml_bt/
├── w1u/                       # W1U 系列（USB + SDIO）
│   ├── w1u_bt_entry.c         # module_init：按 amlbt_if_type 分发 SDIO/USB
│   ├── w1u_usb_bt.c           # W1U USB 驱动（字符设备+HCI，4184行）
│   ├── w1u_sdio_bt.c          # W1U SDIO 驱动（上电/补丁/唤醒）
│   ├── common.c/h             # FIFO 工具、HCI 常量、IOCTL 定义
│   ├── rc_list.c/h            # 遥控器列表 sysfs、写固件、PM wakeup lock
│   ├── debug_dev.c/h          # debugfs/sysfs 调试节点
│   └── Makefile
├── w2/                        # W2 系列（USB + SDIO + PCIe）
│   ├── w2_bt_entry.c
│   ├── w2_usb_bt.c
│   ├── w2_sdio_bt.c
│   ├── w2_pcie_bt.c
│   ├── common.c/h, rc_list.c/h, debug_dev.c/h
├── w2l/                       # W2L 系列（USB + SDIO，带 15.4 FIFO）
│   ├── w2l_bt_entry.c
│   ├── w2l_usb_bt.c
│   ├── w2l_sdio_bt.c
│   ├── common.c/h, rc_list.c/h, debug_dev.c/h
├── sdio_driver_bt/            # W1/W1U SDIO 共用总线与 PMU 控制
│   ├── w1_sdio.c/h            # SDIO 底层读写（CMD52/CMD53）+ 导出 hif ops
│   ├── bt_hal_plateform.c/h   # BT SDIO 平台驱动、BT 上电/下电时序 config_bt_pmu_reg
│   ├── chip_pmu_reg.h         # 通用 PMU 寄存器
│   ├── chip_intf_reg.h        # AON/INTF 寄存器
│   ├── rf_d_top_reg.h, wifi_*_addr.h 等寄存器定义
├── usb_driver_bt/             # 2024 统一驱动
│   ├── amlbt.c                # USB/SDIO 自适应，含固件下载协议与 HCI
│   ├── amlbt.h
├── aml_hciattach/             # 用户态工具（UART/USB 固件下载 + HCI attach）
│   ├── hciattach.c            # 主流程/参数解析/设备识别
│   ├── hciattach_aml.c        # UART HCI 初始化与固件下载（TCI 命令）
│   ├── hciattach_aml_usb.c    # USB 字符设备初始化与固件/寄存器命令
│   ├── aml_multibt.c          # 自动识别芯片/接口、insmod/modprobe、rfkill 电源
│   ├── aml_conf.c/h           # aml_bt.conf 解析
│   ├── aml_comm.c/h           # 模块表、MAC/版本读写工具
│   ├── bt_fucode.h            # 内置 UART 固件数组（W1/W1U/W2/W2L）
│   ├── aml_bt.conf            # 配置文件示例
│   ├── aml_bt_rf.txt, a2dp_mode_cfg.txt
├── coex_driver/               # HCI UART 协议扩展（AML 协议、15.4 分流、btlog）
│   ├── hci_aml.c/h            # hci_uart_proto 注册
│   ├── hci_aml_thread.c/h     # Thread 协议字符设备 /dev/aml_thread
│   ├── hci_aml_zigbee.c/h     # Zigbee 字符设备 /dev/aml_zigbee
│   ├── hci_aml_btlog.c/h      # btlog 控制设备
└── firmware/                  # 预置固件与工具文件
    ├── btd, btiw, *.bin
```

### 2.2 `w1-aml/` 与 `w2-aml/`（WiFi 驱动与寄存器定义）

- 物理总线驱动：`w1-aml/project_w1/vmac/w1_sdio/w1_sdio.c`、`w2-aml/aml_drv/aml_bus/{w2_sdio.c,w2_usb.c,aml_w2_pci.c}`。
- 寄存器定义：`*/common/chip_bt_pmu_reg.h`（BT PMU A0-A22 位域）、`chip_intf_reg.h`（AON 寄存器位域）、`chip_pmu_reg.h`、`wifi_*_addr.h`。
- WiFi 与 BT 的电源/共存握手：WiFi 驱动会读写 `RG_BT_PMU_A16`、`RG_AON_A24/A53/A54` 等寄存器；例如 `w2-aml/aml_drv/aml_bus/usb_common.c` 在 USB suspend 时等待 BT 驱动把 `AON_A24 bit25` 清零并最长等待 8 秒。
- `w2-aml/aml_drv/aml_bus/w2_sdio.c` 导出 `bt_hi_read_sram/write_sram/read_word/write_word`，W2/W2L SDIO BT 驱动通过 `w2_g_hif_sdio_ops` 调用。
- W2/W2L USB 的 `w2_usb.c` 导出 `hi_write_word_for_bt / hi_read_word_for_bt / hi_write_sram_for_bt / hi_read_sram_for_bt`，供 2024 版 `amlbt.c` 通过 `g_auc_hif_ops` 调用。

---

## 3. 模块加载与设备节点

### 3.1 用户态加载链

`aml_hciattach/aml_multibt.c` 中 `aml_drv[]` 定义了每个平台需要加载的两个模块：

```c
{"aml_w1",    {{"aml_sdio",   ""},              {"sdio_bt", ""}}},
{"aml_w1u",   {{"w1u_comm",   "bus_type=usb"},  {"w1u_bt",  "amlbt_if_type=1281"}}},
{"aml_w1u_s", {{"w1u_comm",   "bus_type=sdio"}, {"w1u_bt",  "amlbt_if_type=1280"}}},
{"aml_w2_s",  {{"w2_comm",    "bus_type=sdio"}, {"w2_bt",   "amlbt_if_type=1536"}}},
{"aml_w2_p",  {{"w2_comm",    "bus_type=pci"},  {"w2_bt",   "amlbt_if_type=1538"}}},
{"aml_w2_u",  {{"w2_comm",    "bus_type=usb"},  {"w2_bt",   "amlbt_if_type=1537"}}},
{"aml_w2l_s", {{"w2l_comm",   "bus_type=sdio"}, {"w2l_bt",  "amlbt_if_type=2048"}}},
{"aml_w2l_u", {{"w2l_comm",   "bus_type=usb"},  {"w2l_bt",  "amlbt_if_type=2049"}}},
```

- 先加载 WiFi/公共总线驱动（`*_comm` / `aml_sdio`），再加载 BT 驱动（`*_bt` / `sdio_bt`）。
- 识别方式：`aml_multibt.c` 扫描 `/sys/bus/{pci,sdio,usb}/devices/*/uevent`，按 VID/PID 表匹配出 `amlbt_name`（如 `aml_w2_u`），再 `insmod`/`modprobe` 对应模块。
- 电源类型：`POWER_EVENT_EN/RESET/DEF` 决定是否通过 `/dev/wifi_power` 的 `CLR_BT_POWER_BIT` 或 rfkill `bt-dev` 控制供电。

### 3.2 字符设备节点

| 节点 | 所属驱动 | 用途 |
|------|---------|------|
| `/dev/aml_btusb` (`AML_BT_CHAR_DEVICE_NAME`) | W1U/W2/W2L USB、2024 `amlbt.c` | 触发固件下载/初始化、配置 BDADDR/厂商参数；HCI dev 在驱动内注册 |
| `/dev/stpbt` (`AML_BT_NOTE`) | W1U/W2/W2L SDIO BT、`sdio_driver_bt` | 打开触发 SDIO 侧上电/补丁下载；固件控制；`aml_hciattach` 中的 `BT_DEVICE_PATH` |
| `/dev/BT_sdiodev` / 类节点 `stpbt` | `sdio_driver_bt/bt_hal_plateform.c` | BT SDIO 电源驱动状态检查（open 时要求 `reg_config_complete`） |
| `/dev/aml_thread` | `coex_driver/hci_aml_thread.c` | 15.4 Thread 数据通道 |
| `/dev/aml_zigbee` | `coex_driver/hci_aml_zigbee.c` | 15.4 Zigbee 数据通道 |
| `/dev/bt_logctrl` | `coex_driver/hci_aml_btlog.c` | 固件日志控制（`RG_AON_A59` bit0-1） |

### 3.3 HCI 设备注册方式

- **USB (W1U/W2/W2L)**：驱动内 `amlbt_hci_dev_init()` 分配 `hci_dev`，设置 `open/close/flush/send`；字符设备打开完成固件下载，关闭时（`amlbt_char_close`）调用 `amlbt_register_hci_dev()` 注册到 BlueZ。
- **SDIO (W1U/W2/W2L)**：旧 `w1u/w2/w2l_sdio_bt.c` 只负责上电、固件/补丁、功耗与 GPIO 唤醒，**不包含 HCI 数据通路**；HCI 通常走 UART（`aml_hciattach` 以 `aml`/`aml_15p4` 类型挂接 `hci_uart`）。
- **UART**：`aml_hciattach` 完成固件下载后由 `hci_uart` 提供 HCI 设备，`coex_driver` 注册 `HCI_UART_LL` 协议的 "AML" 扩展（支持 15P4 帧）。
- **2024 `amlbt.c`**：单模块内同时具备 USB/SDIO 字符设备固件下载与 HCI 注册逻辑。

---

## 4. 关键公共结构

### 4.1 驱动状态机

`w1u_usb_bt.c` 中：

```c
#define BT_DRV_STATE_SUSPEND_ENTRY BIT(0)
#define BT_DRV_STATE_SUSPEND       BIT(1)
#define BT_DRV_STATE_RESUME        BIT(2)
#define BT_DRV_STATE_RECOVERY      BIT(3)

enum bt_drv_state { BT_DRV_NONE, BT_DRV_CLOSED, BT_DRV_SUSPEND_ENTRY,
                    BT_DRV_SUSPEND, BT_DRV_RESUME_ENTRY, BT_DRV_RESUME };
```

主循环 `amlbt_irq_task()` 周期性调用 `amlbt_drv_state_process()` 处理挂起/恢复/关闭/错误恢复，再处理一次轮询收到的数据。

### 4.2 日志级别

`w1u/common.h` 定义 `g_dbg_level` 与 `BTA/BTD/BTI/BTP/BTW/BTE/BTF` 宏，默认级别由模块参数传入（W2 驱动无 `g_dbg_level` 模块参数）。

### 4.3 配置与模块参数

通用模块参数：`amlbt_if_type`（芯片+接口）、`g_dbg_level`（W1U）、`polling_time`、`amlbt_ft_mode`（FT 测试模式）。

配置文件路径（驱动内 `request_firmware`）：`aml/aml_bt.conf`；SDIO W2/W2L 中部分代码使用 `aml_bt.conf`（注意路径差异）。

---

## 5. 相关文档

- [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) — 上电/下电/休眠唤醒时序
- [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) — 固件格式与下载流程
- [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md) — USB 传输层
- [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md) — SDIO 传输层
- [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md) — UART/hciattach 流程
- [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md) — HCI 数据面、功耗管理、共存与调试
- [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md) — 旧实现到 `aml_bt_modern` 的映射与差异/坑点清单
