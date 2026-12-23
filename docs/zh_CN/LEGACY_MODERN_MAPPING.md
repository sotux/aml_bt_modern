# 旧驱动 → `aml_bt_modern` 映射与差异清单

本文档把旧驱动 `aml_bt/`、`w1-aml/`、`w2-aml/` 的关键实现映射到 `aml_bt_modern` 当前代码，并记录已修正项与剩余验证项。

> **更新日期**：2026-12-20
> **硬件验证状态**：**W1 蓝牙（SDIO + UART）和 W1 WiFi（SDIO mac80211）** 已经过实机验证；W1U/W2/W2L 蓝牙与 W2 PCIe 仅完成源码对照与交叉编译验证，尚未硬件测试。

---

## 1. 模块映射

| 旧驱动实现 | `aml_bt_modern` 对应位置 | 当前状态 |
|-----------|--------------------------|----------|
| `w1u/common.h` 的 HCI 常量/FIFO/IOCTL | `core/aml_bt.h`、`core/aml_bt_data.h`、`transport/*` | 核心常量与各平台寄存器/共享内存布局已按旧源码补齐 |
| `amlbt_hci_dev_init/open/close/flush/send` | `core/aml_bt_core.c`、`core/aml_bt_hci.c` | 拆分 core + HCI 命令队列；USB 数据面已对齐 |
| `amlbt_process_evt/data_to_skb` + `amlbt_hci_receive` | `transport/usb/aml_bt_usb.c`、`transport/uart/aml_bt_uart.c`、`core/aml_bt_data.c` | **仅 USB** 由 poll_work 解析 SRAM rings；SDIO/PCIe 的 HCI 走 UART H4 |
| `amlbt_res_init/deinit`、FIFO 读写指针 | `transport/usb/aml_bt_usb.c` | 环内偏移、INIT_FLAG、8 TX 队列描述符、W2L 15.4 指针复位已实现 |
| `amlbt_load_conf` | `core/aml_bt_core.c: aml_bt_load_config()` | `ManfData` 与 `APCF_config_manf_data` 已分离解析；`W1UManfData`/`Manfcnt` 保留 |
| 固件加载/下载 | `firmware/aml_bt_firmware.c`、`transport/{usb,uart}/...` | 真实裸头与平台固件名已统一；SDIO/PCIe 不下载固件（走 UART） |
| `config_bt_pmu_reg()`（W1/W1U SDIO 上下电） | `transport/sdio/aml_bt_sdio.c: aml_bt_sdio_w1_power_on/off()` | 上电/下电已移植（含 host_req、A14/A17/A20/A18/A22/A12、FSM 等待、WiFi 弱回调） |
| `amlbt_sw_reset()` | `transport/usb/aml_bt_usb.c: aml_bt_usb_sw_reset()` | W2 写 `5→4`，W1U/W2L 写 `7→4`；按旧 open 顺序调用 |
| `amlbt_aon_addr_bit_set/clr/get`、`powersave_clear`、`wake_fw`、suspend/resume | `transport/{usb,sdio,pci}/...`、`core/aml_bt_pm.c` | 真实寄存器访问在传输层回调；PM 接入核心 suspend/resume |
| `rc_list.c`（RC 列表、wakeup source） | `core/aml_bt_core.c`、`core/aml_bt_dt.c` | `aml_rclist`/`bt_logctrl` sysfs、`input_btrcu` 与 `RG_AON_A17` 按键已实现 |
| `aml_hciattach`（UART 下载 + 参数） | `transport/uart/aml_bt_uart.c` | 内嵌内核 tty ldisc + hci_dev；固件、TCI、wakeup、BDADDR 已对齐 |
| `aml_multibt.c`（自动识别/加载模块） | 无（DT/总线 ID 自动 probe） | 不需要用户态 insmod |
| `coex_driver`（15.4/Thread/Zigbee/btlog） | `transport/uart/aml_bt_uart.c`、`core/aml_bt_core.c` | H4 `0x10` 分帧、`/dev/aml_thread`、`/dev/aml_zigbee` 字符设备、`bt_logctrl`/`aml_rclist` sysfs 属性已实现 |
| `aml_bt_rf.txt`/`aml_bt.conf`/manfdata | `core/aml_bt_core.c` | `aml_bt.conf` 全键解析；旧 `#if 0` 的 rf 文件路径不启用 |
| W2 USB `w2_auc_cmd_rxrd_set`、CBW resv 内联数据、BT_INTR_TRANS_FLAG | `transport/usb/aml_bt_usb.c` | `cbw_inline` 可选路径已实现（默认关闭）；WiFi 公共驱动协作需实测 |

---

## 2. 固件、传输与平台模型（已按旧源码核对）

### 2.1 固件格式

真实固件无 magic，为裸 u32 头：

- W1/W2/W2L：8 字节头 `[iccm_total(含 ROM), dccm_size]` + ROM + ICCM + DCCM。
  - W1：`iccm_total=0x50000`，ROM=0x40000，ICCM=0x10000，DCCM=0x10000。
  - W2：`iccm_total=0x80000`，ROM=0x40000，ICCM=0x40000，DCCM=0x20000。
  - W2L：`iccm_total=0x98000`，ROM=0x60000(384K)，ICCM=0x38000，DCCM=0x20000。
- W1U：12 字节头 `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]` + ROM 0x40000 + ICCM 0x10000 + ADD 0x3c00 + DCCM 0x10000。
  - 特殊值 `dccm_size == 0x0cc0006f` 按旧代码兼容路径处理；
  - W1U SDIO ADD 补丁由 UART `uart_prepare` 回调在波特率更新后单独下载到 `0x00a12800`，UART 固件下载跳过 ADD 区。

平台固件名：W1 `aml/w1_bt_fw_uart.bin`、W1U `aml/w1u_bt_fw_uart.bin`（USB 为 `aml/w1u_bt_fw_usb.bin`）、W2 `aml/w2_bt_fw_uart.bin`（USB 为 `aml/w2_bt_fw_usb.bin`）、W2L `aml/w2l_bt_15p4_fw_uart.bin`（USB 为 `aml/w2l_bt_15p4_fw_usb.bin`）。现代 `firmware/aml_bt_firmware.c` 已按平台返回完整名称并解析真实裸头，不再依赖虚构 magic/segment 格式。W1 WiFi 固件为 `firmware/w1_wifi_fw.bin`。

### 2.2 上电与 PMU/PM 模型

- `platform/aml_bt_w1.c`/`w2.c`/`w2l.c` 仅管理可选 `bififo` 时钟并记录传输模式；已移除虚构的 MMIO/IRQ/电源及 DMA/cache/HW 加速代码，不再 ioremap 或访问 `AML_W1_REG_POWER_CTRL`/`0xc1000000` 等虚构寄存器。
- 真实 AON/PMU 访问一律通过传输层的 `read_reg/write_reg/read_mem/write_mem`：
  - W1/W1U SDIO：func1 `0x231` host_req + func5 寄存器窗口；PMU A11-A22/AON；W1 上电/下电完整移植。
  - W1U/W2/W2L USB：CBW 访问 `0xf030xx`、AON 与 SRAM。
  - W2/W2L SDIO：func7 寄存器窗口 + func2 SRAM（`0x8040`）；W2L MISC_CTRL 经 func1。
  - W2 PCIe：BAR 映射后访问 AON/PMU/RC list（仅侧带，HCI 走 UART）。
- 平台差异：
  - W1U 使用 `RG_AON_A52`，suspend 置 bit26、resume 清 bit26；
  - W2/W2L 使用 `RG_AON_A24`（bit24 active、bit25 禁止睡眠、bit26 suspend、bit27 shutdown）；W2L shutdown/清标志额外使用 `RG_AON_A16 bit28`；
  - resume 在 PMU 睡眠态（`PMU_A15 & 0xf` 为 7/8）时写 `PMU_A16` 唤醒，并轮询 `RG_AON_A17 bit29` 清零；
  - WiFi 挂起计数符号：W2 使用 `w2_g_wifi_pm.bus_suspend_cnt`；W2L SDIO 旧代码使用不同符号 `g_wifi_pm.drv_suspend_cnt`；现代分别弱引用，符号缺失时跳过握手并告警；
  - W2L USB 旧代码不依赖 `w2_g_wifi_pm`，现代 W2L USB 已移除该等待。
- `core/aml_bt_pm.c` 只维护状态机/统计，并在 suspend/resume 时调用 `transport_suspend/transport_resume`。

### 2.3 传输架构（第四轮重点修正）

- **USB（W1U/W2/W2L）**：唯一由驱动自身注册 HCI 并使用 CBW + SRAM rings 的传输。
  - 固件下载后/初始化顺序按平台区分：W1U `sw_reset → load_fw → init_rings → DEV_RESET=0`；W2 `powersave_clear → sw_reset → init_rings → load_fw → AON_A52 bit0 → DEV_RESET=0`；W2L `powersave_clear → init_rings → sw_reset → load_fw → DEV_RESET=0`。
  - W2 下载后写 48 字节 `ManfData` 到 `0x514970`；W2L 正常路径不写。
  - 15.4 RX/TX FIFO（`0x702000/0x703000`，meta 指针 +8/+28/+40/+44）仅 W2L 使用；W2 的 15.4 分支已禁止。
  - 端点：W1/W1U 用 EP1；W2/W2L 用 EP2。
- **SDIO（W1/W1U/W2/W2L）**：全部只做侧带，HCI 与固件下载走 UART。
  - 旧 `amlbt_iface[]`：`aml_w1`/`aml_w1u_s`/`aml_w2_s → aml`（H4）；`aml_w2l_s → aml_15p4`。此前现代实现中的 SDIO HCI ring/15.4 数据面属于错误推断，已删除。
  - 功能号：W1/W1U 用 func5 + func1/2；W2/W2L 用 func7 + func1/2；W2/W2L 不再因存在 func5（WiFi rxdesc）而跳过 func7。
  - 访问路由：寄存器/AON 走 `bt_func` + `bt_base_reg`（W1 0x8150 / W2 0x8170）；W2/W2L SRAM/RC list 走 func2 + `0x8040`；MISC_CTRL（0x5080）W1/W1U 经 func2、W2/W2L 经 func1。
  - W1U SDIO ADD patch 由 UART `uart_prepare` 执行（`setup_map → 清 AON_A52 bit26 → download_add`），严格位于“更新波特率之后、下载 UART 固件之前”；未注册回调时保留 `/dev/stpbt` fallback。
  - W1 probe 延迟工作项执行 PMU 上电后启动 `aml_bt_uart_start()`；W2/W2L 延迟工作项使能 func1/func7、清低功耗标志后启动 `aml_bt_uart_start()`。
- **UART（所有 SDIO 平台 + W2 PCIe）**：
  - TCI 流程：`update_baudrate → dev->uart_prepare → download_fw → disable_event → RF/CPU 启动 → BDADDR → wakeup 0xFC22 → HCI reset`。
  - `0xFC22` wakeup 参数按旧 `hciattach`：W1 不下发；W1U `Manfcnt==0` 发默认 APCF `{19 ff 01 0a 0b}`，否则仅用 `W1UManfData` 位图分组；W2/W2L 始终发旧硬编码默认 APCF payload，不使用配置 `ManfData`/`APCF_config_manf_data`。
- **PCIe（仅 W2）**：
  - 旧 `w2_pcie_bt.c` 仅支持 W2（PID 0602/0642/0682）；HCI 走 UART `aml`，PCIe 只做 AON/PMU/RC list/GPIO/PM 侧带。没有 W2L PCIe 变体，也没有 PCIe HCI ring/固件下载路径。
  - 现代 BAR2/BAR4 映射按旧 `w2_pcie_ep_addr_range` 表；probe 后延迟工作项清 A24 powersave 标志并启动 `aml_bt_uart_start()`。

### 2.4 HCI / 数据面 / 配置

- USB `poll_work`/`tx_work` 与旧 `gdsl_fifo` 语义对齐：指针保存环内偏移，type/event/data ring 按偏移访问；CMD FIFO、8 TX 槽位（prio/handle/status）和 `DRIVER_FW_STATUS INIT_FLAG` 已实现；W2L 15.4 分流到 coex 字符设备。
- UART ldisc 解析 H4 与 `HCI_15P4_PKT(0x10)`，ACL pacing/部分写续传，15.4 分流到 `/dev/aml_thread`、`/dev/aml_zigbee`；`bt_logctrl` sysfs 属性读写 `RG_AON_A59 bit[1:0]`，`aml_rclist` sysfs 属性同步 RC 列表。
- `core/aml_bt_dt.c` 注册 `input_btrcu`，唤醒工作读取 `RG_AON_A17 bit5/6` 上报 `KEY_POWER`/`KEY_NETFLIX(468)`，兼容旧 `aml_bt` 节点 `btwakeup-gpios`。
- 配置解析已分开 `ManfData`（`manf_data[48]`）与 `APCF_config_manf_data`（`apcf_manf_data[256]`），修复 `APCF_config_manf_data` 误覆盖 `Manfcnt` 的问题。

### 2.5 驱动/总线归属

- 旧驱动由 WiFi 公共驱动拥有总线，BT 通过共享 ops 访问；现代 BT 自行注册 platform/USB/SDIO/PCIe 驱动。W1 组合栈通过 `symbol_get` 弱引用 `aml_sdio.ko` 的 WiFi 协调符号。
- W2/W2L WiFi 驱动（`w2-aml/aml_drv` fullmac）尚未移植；涉及 `w2_g_wifi_pm`/`g_wifi_pm` 的握手在 WiFi 驱动未加载时跳过并告警。
- W1 SDIO 与共享 `aml_sdio.ko` 的 WiFi/BT 协调已在 W1 实机验证（BT `hci0` 与 W1 WiFi 可同时工作）；W2/W2L 的多 function 共享、`sdio_enable_func`/IRQ 及 PM 协调仍需实机验证。

---

## 3. 当前剩余验证项

1. W1U/W2/W2L USB/SDIO/UART、W2 PCIe 均无实机验证。
2. USB：W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` 与 `cbw_inline` 默认关闭，需实测确认；数据面固定为 CBW/SRAM 轮询。
3. W2L 15.4 USB FIFO 记录对齐/流控需硬件验证。
4. W2/W2L SDIO/PCIe 与对应 WiFi 公共驱动的 PM/电源协调。
5. （已清理）`platform/aml_bt_w*.c` 的 HW 加速/DMA/cache/MMIO/IRQ 死代码已移除，仅保留可选 `bififo` 时钟管理。
6. SCO TX 仍按旧驱动状态保持未实现（旧 USB/SDIO `case HCI_SCODATA_PKT` 为空）。

---

## 4. 历史轮次摘要

- 第二轮（2026-12-17）：统一真实固件裸头；修复 UART `receive_room`/H4 TCI 超时；W1 SDIO 上下电；USB ring 偏移/INIT_FLAG/TX 队列。
- 第三轮（2026-12-17）：核心寄存器/共享内存与 transport PM 回调；`input_btrcu`、coex 字符设备、`aml_rclist`/`bt_logctrl`；UART 15.4 分帧；USB 动态轮询与 W2L 15.4；平台层停止虚构 MMIO。
- 第四轮（2026-12-18）：纠正传输架构（SDIO/PCIe 不承载 HCI）；修正 W1U/W2/W2L USB 顺序与寄存器语义；修正 SDIO 功能号/路由/PM 符号/W1U RC list/ADD 顺序；重写 W2 PCIe 为 UART HCI 侧带；UART wakeup 参数严格对齐旧 `hciattach`；只有 W1 经过实机验证。
- 后续阶段（2026-12-19/20）：W1 WiFi mac80211 驱动完成 Stage A–I 并修复 TX A-MPDU/RX FIFO 持续传输稳定性问题；W1 蓝牙与 W1 WiFi 均完成实机验证。
