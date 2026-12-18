# AML Bluetooth Driver - 架构设计（已按旧驱动源码核对）

> 本文档已对照 `aml_bt/`、`w1-aml/`、`w2-aml/` 旧版驱动源码修订（2026-12-17）。
> 硬件寄存器、FIFO 布局、上电/下载协议的权威说明见：
> - [LEGACY_DRIVER_OVERVIEW.md](./LEGACY_DRIVER_OVERVIEW.md)
> - [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)
> - [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)
> - [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md)
> - [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md)
> - [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md)
> - [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md)
> - [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md)

## 1. 整体架构

```
┌──────────────────────────────────────────────────────────────┐
│                 BlueZ / Linux Bluetooth Core                 │
│                  (net/bluetooth/hci_*.c)                     │
└──────────────────────────────────────────────────────────────┘
                 ▲ hci_recv_frame()   │ hdev->send()
                 │                     ▼
┌──────────────────────────────────────────────────────────────┐
│                 core/ (设备与协议公共层)                     │
│  aml_bt_core.c : 设备分配/注册、HCI 回调、debugfs、配置加载   │
│  aml_bt_hci.c  : HCI 命令队列（10 条/3s 超时/重试上限 3）     │
│  aml_bt_data.c : ACL/SCO 通道管理、MTU 与统计                 │
│  aml_bt_pm.c   : 电源状态机（OFF/SLEEP/ACTIVE）与统计         │
│  aml_bt_dt.c   : 设备树解析（平台/GPIO/IRQ/时钟/固件名）      │
└──────────────────────────────────────────────────────────────┘
        │ dev->open/close/send          │ fw_name / config / PM
        ▼                               ▼
┌────────────────────────────┐   ┌────────────────────────────┐
│ transport/ 传输层          │   │ platform/ 平台层           │
│  usb/aml_bt_usb.c          │   │  aml_bt_platform.c 平台检测│
│  sdio/aml_bt_sdio.c        │   │  aml_bt_w1.c / w2.c / w2l.c│
│  uart/aml_bt_uart.c        │   └────────────────────────────┘
│  pci/aml_bt_pcie.c         │   ┌────────────────────────────┐
└────────────────────────────┘   │ firmware/aml_bt_firmware.c │
        │                         └────────────────────────────┘
        ▼
┌──────────────────────────────────────────────────────────────┐
│                 芯片硬件接口（Amlogic combo 芯片）            │
│  USB CBW / SDIO func1/2/5/7 / UART H4+TCI / PCIe BAR         │
│  BT PMU(0xf03000)、AON(0xf00000)、ICCM(0x00300000)、         │
│  DCCM(0x00400000)、共享 SRAM FIFO（事件/数据/命令/TX 队列）  │
└──────────────────────────────────────────────────────────────┘
```

### 1.1 旧驱动的关键硬件模型（现代实现必须遵循）

1. **Amlogic combo 芯片（W1/W1U/W2/W2L）的 BT 与 WiFi 共用芯片**：
   - BT 控制寄存器（BT PMU `0xf03000`、AON `0xf00000`）和 BT 内部 RAM 不是可直接 `ioremap` 的 SoC MMIO，而是通过 SDIO/USB/PCIe/UART 的专有命令访问的芯片内部 AHB 地址空间。
   - 旧驱动中 WiFi 驱动拥有物理总线并导出访问接口（`g_w1_hif_ops` / `w2_g_hif_sdio_ops` / `g_auc_hif_ops`）；BT 驱动是上层平台驱动。
   - 现代驱动自行注册 usb/sdio/pci 驱动，但访问这些寄存器的协议语义仍应与旧驱动一致。
2. **W1/W1U SDIO 的 HCI 走 UART**：SDIO 只负责 BT PMU 上电、补丁下载、低功耗控制与 GPIO 唤醒；HCI 数据/控制在主机 UART（默认 `/dev/ttyS1`，H4，115200→4M）。现代 `transport/sdio/aml_bt_sdio.c` 对 W1（0x8888:0x8888）设置 `hci_via_uart=true`，调用 `aml_bt_uart_start()`。
3. **W2/W2L SDIO 与 USB**：HCI 数据通过共享 SRAM FIFO 环形队列传输（见第 5 节）。
4. **W2L** 额外有 15.4（Thread/Zigbee）通道（`HCI_15P4_PKT=0x10`）和独立 RX/TX FIFO（`0x00702000/0x00703000`）。
5. **固件格式是裸头**（无 magic）：
   - W1/W2/W2L：8 字节头 `[iccm_total(含ROM), dccm_size]`；
   - W1U：12 字节头 `[iccm_total, add_size, dccm_size]`，SDIO 仅下载 15KB ADD patch 到 `0x00a12800`。
   - 详见 [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)。

### 1.2 WiFi 驱动栈现状（蓝牙之外）

- `wifi/w1/`：已从 `w1-aml/project_w1` 复制并适配，构建产物为 `aml_sdio.ko` 与 `vlsicomm.ko`。
- `wifi/w2/`：**尚未移植**。旧 W2 WiFi 位于 `w2-aml/aml_drv`（fullmac + `aml_bus`，支持 SDIO/USB/PCIe，生成 `w2.ko`/`w2_comm.ko`），架构与 W1 vmac 不同；W2 WiFi 当前明确暂不移植。
- 因此，目前蓝牙驱动中涉及“WiFi 公共驱动协同”的接口（`bus_suspend_cnt`、WiFi alive/ops 等）主要按旧驱动协议预留，尚未与 W2 WiFi 驱动联调。
- 完整现状与后续移植清单见 [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md)。

## 2. 核心模块

### 2.1 核心驱动 `core/aml_bt_core.c`

**职责**：
- `aml_bt_alloc_dev(dev, platform, &out)`：分配 `struct aml_bt_dev`、`hci_alloc_dev`、初始化队列/锁/debugfs，绑定 HCI 回调与 transport 回调。
- `aml_bt_register_device()`：根据 `dev->transport` 设置 `hdev->bus`（USB/SDIO/UART/PCIE）并 `hci_register_dev()`。
- HCI 回调：`aml_bt_open/close/send/setup/shutdown/flush`，以及 `set_bdaddr`（`HCI_VSC_WRITE_BD_ADDR 0xfc1a`）、`set_diag`。
- `aml_bt_load_config()`：通过 `request_firmware("aml/aml_bt.conf")` 读取配置（`BtChip/BtPowerOn/BtSink/BtAntenna/FirmwareMode/ChangePinMux/BrDigitGain/EdrDigitGain/Btfwlog/Btfactory/Btsystem/CanSwitchSBT/BtIsolation/ManfData/W1UManfData/APCF_config_manf_data` 等）。
- debugfs：`/sys/kernel/debug/aml_btz/{stats,config,debug_level}`。
- `aml_bt_dev_reset()`：清队列、统计、可选复位 GPIO、重新请求固件（`request_firmware` 只缓存镜像，不刷入硬件）。

**状态机**：
```
[未初始化] --alloc--> [已分配] --register--> [已注册]
     --hci open (aml_bt_open)--> [RUNNING]（dev->open(dev) 启动传输，再 dev_reset）
     --hci close (aml_bt_close)--> [已停止] --unregister--> [释放]
```
说明：
- 固件刷入硬件发生在传输层 `open`（例如 USB `aml_bt_usb_load_firmware`、SDIO `aml_bt_sdio_load_firmware`、W1 SDIO 延迟工作项 `aml_bt_sdio_w1_start_work` 调 UART `aml_bt_uart_start`）。
- 旧驱动在 probe 阶段不加载/启动 BT，而是字符设备 open（触发下载）和 close（注册 HCI）分阶段进行；现代由 HCI open 统一触发。

### 2.2 HCI 命令处理 `core/aml_bt_hci.c`

- `struct aml_bt_cmd_queue`：`pending` / `active` 链表、`timeout_timer`、`max_commands=AML_BT_MAX_COMMANDS(10)`、统计计数。
- `aml_bt_cmd_send(dev, skb, flags)`：
  - 提取 `opcode`；首次最多 1 条 in-flight（`active` 为空且 `num_pending < max` 立即发送），其它排队；
  - 通过 `hdev->send` 发往传输层；
  - 超时 `AML_BT_CMD_TIMEOUT_MS=3000`，默认 `max_retries=3`（`AML_BT_CMD_FLAG_NO_RETRY` 可禁用）。
- `aml_bt_cmd_process_event()`：仅处理 `HCI_EV_CMD_COMPLETE (0x0e)`，匹配 `opcode` 后从 `active` 移除、清 pending、完成同步等待。
- `aml_bt_cmd_send_sync()`：使用 `dev->cmd_complete` 等待 `AML_BT_CMD_FLAG_SYNC` 命令完成。
- 注意：BlueZ 自身也管理 HCI 命令超时；此队列是额外软件跟踪层，使用时应避免与传输层重复重试。

### 2.3 数据包处理 `core/aml_bt_data.c`

- `aml_bt_data_chan_add/remove`：ACL handle 的 MTU、统计链表管理。
- `aml_bt_data_send_acl/recv_acl`：封装/转发 ACL skb，并统计（当前实现是通道统计与转发抽象，具体分片/重组仍由 BlueZ HCI core 与传输层队列完成）。
- `aml_bt_data_send_sco/recv_sco`：SCO 帧统计/转发；旧驱动 USB/SDIO 中 SCO TX 未实现（`case HCI_SCODATA_PKT` 为空），新驱动需按协议补全。
- `aml_bt_data_cleanup()`：清理通道链表。

### 2.4 功耗管理 `core/aml_bt_pm.c`

- 软件状态机：`AML_BT_POWER_OFF / SLEEP / ACTIVE`，`aml_bt_enter_sleep()` / `aml_bt_exit_sleep()` / `aml_bt_set_power_state()` / `aml_bt_get_power_state()`。
- 定时器：`AML_BT_PM_SLEEP_TIMEOUT=180000ms`（3 min），`AML_BT_PM_WAKEUP_TIME=50ms`。
- `dev_pm_ops`：`aml_bt_suspend/resume`、runtime PM、统计 `aml_bt_pm_get_stats()`。
- `enter_sleep()`/`exit_sleep()` 已接入 `dev->transport_suspend/resume` 回调：真实 AON/PMU 操作由 SDIO/USB/PCIe 传输层通过寄存器回调完成（见第 7 节及 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)）；`core` 自身仍保持平台无关的抽象状态机。

### 2.5 设备树支持 `core/aml_bt_dt.c`

- `compatible`：`aml,w1-bt`、`aml,w1u-bt`、`aml,w2-bt`、`aml,w2l-bt`（`aml_bt_of_match_table`）。
- 属性：`aml,platform`（w1/w1u/w2/w2l）、`aml,firmware`、`aml,clk-rate`、`aml,power-domain`、`reset-gpios`、`enable-gpios`/`bt_en-gpios`、`btwakeup-gpios`、`hostwake-gpios`、`interrupts`、`clocks`（`core`/`peripheral`）。
- `aml_bt_parse_dt()`：解析上述属性；`btwakeup` GPIO 下降沿中断 → `aml_bt_wakeup_isr()` → `aml_bt_wake_work()` 并注册 `wakeup_source`。
- 已兼容旧驱动 `of_find_node_by_name(NULL, "aml_bt")` + `btwakeup-gpios`（同时支持 `devm_gpiod_get_optional("btwakeup")`）；注册 `input_btrcu`，唤醒后读取 `RG_AON_A17(0xf00044)` bit5/6、清位并上报 `KEY_POWER`/`KEY_NETFLIX(468)`。

## 3. 平台层 `platform/`

- `aml_bt_platform.c`：`aml_bt_platform_detect_type()`（优先 `aml,platform`，否则 `aml,hw-rev`，默认 W2）、`aml_bt_platform_get_config()`（可选 ioremap 资源、IRQ、features、fw_version）、`aml_bt_platform_name()`。
- `aml_bt_w1.c` / `aml_bt_w2.c` / `aml_bt_w2l.c`：独立 platform driver，仅记录平台识别/配置信息。第三轮已移除对 `AML_W?__REG_*` / `0xc1000000` 等虚构平台 MMIO 寄存器的映射与读写；平台探测不再访问 SoC 寄存器。
- **重要约束**：真实 BT 控制/状态为芯片 AHB 域（`0xf03000` PMU、`0xf00000` AON、`0x00300000` ICCM、`0x00400000` DCCM），只能通过传输层命令访问（由 `struct aml_bt_dev` 的 `read_reg/write_reg/read_mem/write_mem` 回调提供）：
  - USB：CBW `CMD_READ_REG/CMD_WRITE_REG/CMD_READ_SRAM/CMD_WRITE_SRAM`；
  - SDIO：func5（W1/W1U）或 func7（W2/W2L）的寄存器/SRAM 窗口（`RG_SCFG_FUNCx_BADDR_A` 配置高 15 位地址）；
  - PCIe：BAR 映射后的 AON/CPU 域；
  - UART：TCI `0xfef0/0xfef1` 厂商命令。
  - 因此平台驱动中基于 `ioremap` 的 PMU/IRQ 寄存器实现仅适用于旧 SoC 集成式 BT，不适用于 combo 芯片；W1 SDIO 真正的上电时序已在 `transport/sdio/aml_bt_sdio.c: aml_bt_sdio_w1_power_on()` 中移植。

## 4. 传输层 `transport/`

### 4.1 USB（`transport/usb/aml_bt_usb.c`）

**协议**：Amlogic 自定义 **USB CBW** 命令（512 字节，`sig=0x43425355`, `tag=0x5da729a0`, `flag=0 OUT / 0x80 IN`, `cdb[0]=opcode`, `cdb[1]=addr`, `cdb[2]=data/len`）：
- opcode：`CMD_READ_REG=0xC4`、`CMD_WRITE_REG=0xC5`、`CMD_READ_SRAM=0xC8`、`CMD_WRITE_SRAM=0xC9`、`CMD_OTHER_CMD=0xCA`、`CMD_DOWNLOAD_BT=0xC1` 等（见旧驱动 `enum auc_cmd`）。
- 端点：W1/W1U 使用 EP1（`usb_data->ep=1`）；W2/W2L 使用 EP2（`usb_data->ep=2`）。命令阶段用 bulk OUT（命令+CBW），读寄存器/读 SRAM 再 bulk IN；写 SRAM 先 CBW 再 bulk OUT 数据。
- 旧驱动寄存器写数据直接放 CBW 的 `cdb[2]`，W2（`w2_usb.c`）还支持在 CBW `resv[401]` 携带 RX read pointer 确认（`UPDATE_FLAG 0x11223344`）以及长度 <477 时 CBW 内联 SRAM 数据（`auc_build_cbw_add_data`）；W2 的 `BT_INTR_TRANS_FLAG=0xc6a780c2` 为 BT 读命令标志。

**共享 SRAM 布局（旧驱动/硬件语义）**：

| 区域 | W1U | W2 / W2L |
|------|-----|----------|
| Rx Queue (DATA) | `0x938000` len 4128 | `0x500000` len 4128 |
| Tx Queue (8×1032) | `0x939020` | `0x508000` |
| Register RAM | `0x93b060`(512B) | `0x510000`(512B) |
| Event/指针区 | `0x93b260` len 2364(+RC/MAC) | `0x514000` len 2364 |
| Command FIFO | `0x93c260` len 2048 | `0x518000` len 4096 |
| DRIVER_FW_STATUS | `0x93d7fc` | `0x5101fc` |
| 15.4 FIFO (W2L) | - | RX `0x702000`/TX `0x703000` (各 0x800) |

Event/指针区偏移：`+0x00` type r，`+0x04` event r，`+0x0c` data r，`+0x10` data w，`+0x14` sink_mode，`+0x20` type w，`+0x24` event w，`+0x3c` type ring(256B)，`+0x13c` event ring(2048B)，`+0x20` 等。

**关键更正——环形指针语义**：
- 固件环形缓冲区读写指针存放的是 **环内偏移**（0..size-1），不是绝对 SRAM 地址。
- 旧驱动 `gdsl_fifo_init()` 把 `r/w` 初始化为 0，`gdsl_fifo_get_data()/copy_data()` 按 `base_addr + offset` 访问，并把偏移写回固件指针寄存器（`& 0xff` 或 `& 0x1fff` 掩码）。
- 现代 SDIO 与 USB 均按环内偏移实现，并在 open/init_rings 时把读写指针复位为 0；W2L 15.4 的第二个读指针（meta+8）也在读指针回写时一并更新。

**现代 USB 实现流程**：
- `aml_bt_usb_probe()`：按 VID/PID 识别平台（W1U/W2/W2L），设置固件名，保存 `udev`、注册 HCI。
- `aml_bt_usb_open()`：
  - 初始化 TX work 队列、poll delayed work；
  - 按平台设置 SRAM 基址/大小/EP（EP1 或 EP2）；
  - `aml_bt_usb_load_firmware()`：复位保持 `0xf03058=0x00070007 → msleep(1) → 0x00040004`，解析固件头，刷 ICCM/DCCM（W1U 使用 RFU SRAM `0x938000` + `CMD_OTHER_CMD` 轮询 `DRIVER_FW_STATUS bit0` 的旧式协议；W2/W2L 直接写 SRAM），写 `0xf03050`、`0xf03040`、`0xf03058=0` 启动；
  - 读 event meta 与命令 FIFO 指针；
  - 启动 poll delayed work（普通 8ms，检测到 `meta+20` 的 `sink_mode` 非 0 时 1ms；模块参数 `poll_ms` 可覆盖）。
- `aml_bt_usb_poll_work()`：读取 `POLL_TOTAL_LEN=2364` meta，解析 `sink_mode`，按偏移解析 type ring（4 字节项）→ event ring（event 记录 3+len 对齐 4 字节）→ data ring（ACL/SCO 记录：8 字节头，handle@+4, dlen@+6，数据@+8，4 字节对齐）→ `deliver_event/acl/sco/15p4()` → 事件调 `aml_bt_cmd_process_event()` + `hci_recv_frame()`，15.4 经 `aml_bt_coex_rx_15p4()` 分流到 `/dev/aml_thread`/`/dev/aml_zigbee`；写回 16 字节读指针（type/event/15.4/data）到 `rx_event_base`。W2L 额外读取 15.4 RX FIFO（`0x702000`，r/w 位于 meta+8/+28）。
- `aml_bt_usb_tx_work()`：
  - HCI CMD：读 CMD FIFO r/w 指针，环内写入数据（4 字节对齐，跨环分两段），更新 w 指针；
  - HCI ACL/SCO：扫描 8 个 TX 槽描述符（`info_base + i*16`：prio@+0, handle@+4, status@+8；status 0=UNUSED,1=USED,2=COMPLETE），找空槽，写数据到 `tx_base + slot*1032`，更新 prio=0xffffffff、handle、status=1；
  - 0x10/0xff（W2L 15.4 发送）：写 15.4 TX FIFO `0x703000`（环 0x800，读/写指针 `meta+40/+44`），FIFO 满时 `goto tx_done` 并等待 poll 重试。
- 现代 USB `aml_bt_usb_init_rings()` 已实现 `DRIVER_FW_STATUS bit1(INIT_FLAG)`、RX/CMD 零指针与 8 TX 队列描述符初始化。`aml_bt_usb_suspend/resume` 接入核心 PM，并在 suspend 时停止 poll、resume 时恢复。

### 4.2 SDIO（`transport/sdio/aml_bt_sdio.c`）

**SDIO 功能划分（旧驱动硬件事实）**：
- func1：自定义寄存器域（CMD52/53），包含 `RG_BT_SDIO_PMU_HOST_REQ=0x231`、`RG_SCFG_FUNCx_BADDR_A`、`RG_SDIO_IF_MISC_CTRL`（W1 在 `WIFI_SDIO_IF+0x80`，bit23；W2/W2L 同址，bit25）。
- func2：随机 RAM 访问（W2/W2L 的 FW 下载通道 `hi_random_ram_read/write`）。
- func5：W1/W1U 的 BT 寄存器/SRAM 窗口（高 17 位地址由 `RG_SCFG_FUNC5_BADDR_A` 写入 `addr & 0xfffe0000`）。
- func7：W2/W2L 的 BT 寄存器/SRAM 窗口（`RG_SCFG_FUNC7_BADDR_A`）。
- 现代代码已按平台选择：W1/W1U `bt_func=5, map_func=1, sram_func=2, bt_base_reg=0x8150, misc_disable_bit=23`；W2/W2L `bt_func=7, map_func=1, bt_base_reg=0x8170, misc_disable_bit=25`。

**访问原语**：
- CMD52 单字节（`sdio_readb/sdio_writeb`）用于 func1 寄存器（如 host_req）；
- CMD53（`sdio_memcpy_fromio/toio` 或 `sdio_readsb/writesb`）用于 SRAM/FIFO；地址取 `addr & 0x1ffff`，高 15 位写 BASE 寄存器；
- 旧驱动所有访问由 `wifi_bt_sdio_mutex` 串行化，并检查 `bus_suspend_cnt`/`bus_err`（挂起或恢复期间拒绝访问）。

**W1/W1U 上电时序（`config_bt_pmu_reg(BT_PWR_ON)`，已移植到 `aml_bt_sdio_w1_power_on`）**：
1. 确保 SDIO 公共驱动已 probe（旧驱动等待 `w1_sdio_after_porbe`），等待 WiFi insmod 完成；
2. SDIO func1 `0x231 |= BIT(5)` 保活；若 WiFi 驱动存在，先 `w1_host_wake_w1_req()` 唤醒 WiFi FW；
3. `RG_BT_PMU_A14=0x1f`（work flag + 解除 mask）；
4. `0x231 &= ~BIT(0)` 释放 PMU FSM，msleep(10)；
5. `A17=0x700`（pwr_off），`A20=0x0`（RAM 不断电），`A18=0x1700`（iso），`A22=0x704`（reset），每步 1ms/10ms；
6. `A12` 手动 bb reset 脉冲：`&=0xffffff3f`，依次写 `|0x80` / `|0xc0` / `|0x80` / `|0x00`，各 1ms；
7. 写 `0x231 |= (PMU_PWR_OFF<<1)|BIT(0)` → 再 `&=~0x1f` 释放；msleep(20)；
8. 轮询 `(RG_BT_PMU_A15 & 0xf) == PMU_ACT_MODE(0x6)`（每 5ms）。
9. 结束时清 `0x231 bit5` 保活。
- 下电序列（`config_bt_pmu_reg(BT_PWR_OFF)`）已在 `aml_bt_sdio_w1_power_off()` 实现，见 legacy 文档第 3 节。

**现代 SDIO 数据面**：
- `aml_bt_sdio_open()`：使能 func1/5（或7）、申请 SDIO IRQ（主要作为唤醒/状态信号）、加载固件、初始化 ring 指针与 TX 队列描述符、启动 20ms poll work。
- `aml_bt_sdio_poll_work()`：与 USB 类似的 ring-offset 解析（type/event/data），事件调用 `aml_bt_cmd_process_event()`，`deliver_*` 后 `hci_recv_frame()`；W2L 15.4 经 `aml_bt_coex_rx_15p4()` 分流；写回 type/event/15.4/data 读指针到 meta（`rx_event_base+0/4/8/12`）。
- `aml_bt_sdio_send()`：CMD 写 CMD FIFO 环并更新写指针；ACL/SCO 入 `tx_queue` 由 `tx_work` 处理；0x10/0xff 走 W2L 15.4 FIFO（`0x703000`，指针 `0x514028/0x51402c`）。
- PM：挂载 `aml_bt_pm_ops`；W1U 维护 `AON_A52 bit26`；W2/W2L 通过弱引用 `w2_g_wifi_pm` 检查 `bus_suspend_cnt`，suspend 写 rclist + `AON_A24 bit26=1/bit25=0`，resume 等 WiFi、置 bit25、按 PMU 状态唤醒 FW、等 `A17 bit29` 清零并清 rclist；W2L open 清 `AON_A16 bit28`。
- **W1（0x8888:0x8888）路径**：`probe_w1()` 不加载 SDIO 固件/不注册 HCI，而是 20ms 延迟工作项中执行 PMU 上电（最多 12 次、每次间隔 1s，因 WiFi FW 未唤醒时 PMU 无响应），然后 `aml_bt_uart_start()` 通过 UART 加载固件并注册 HCI。

### 4.3 UART（`transport/uart/aml_bt_uart.c`）

- 场景：W1/W1U SDIO 的 HCI 通道；旧用户态 `aml_hciattach` 的等价内核实现。
- 流程（`aml_bt_uart_start` / `aml_bt_uart_fw_init`）：
  1. 打开 `ttyS1`（`tty_kopen_exclusive`）并挂载自定义 line discipline（H4 接收解析）；
  2. 原始 termios（115200 8N1，流控）；
  3. `TCI_UPDATE_UART_BAUDRATE (0xfef2)`，参数 `[0x28,0x01,0xa3,0x00,0x09,0x70,0x00,0x00]`（写 `0x00a30128=0x00007009`），关闭流控后主机切 4M 再开流控；随后 TCI 写 `0xa70014=0x01000000`（bit24 置位，旧代码字节为 `00 00 00 01`）、`0xf03050=0` 并回读验证；
  4. `TCI_DOWNLOAD_BT_FW (0xfef3)` 以 248 字节包下载 ICCM 到 `0x000000+ROM_BASE`、DCCM 到 `0xd00000`；
  5. 写 `0xa70014=0`（清除 bit24，disable_event）、写 `0xf03040`（RF 参数：antenna<<28 / sink<<25）、写 `0xa7000c=0x08000000`、通过 `0xfef2` 写 `0xf03058=0x700` 启动 CPU、msleep(600)；
  6. `HCI_VSC_WRITE_BD_ADDR (0xfc1a)` 写 BDADDR（优先级：`aml_bt.conf` MAC → W1 eFuse BT MAC → `/etc/bluetooth/aml/bt_addr` / CoreELEC `/storage/.config/bt_addr` → 随机 22:22 前缀并持久化）；
  7. `HCI_OP_RESET`；注册 H4 `hci_dev`（Bus=UART），TX 走 tty write，RX ldisc 解析后 `hci_recv_frame()`。
- **旧工具对应**：`aml_hciattach` 的 `aml_init()` 还执行 `amlbt_get_mod()`、`amlbt_load_conf()`、`hw_config_set_rf_params()`（读 `aml_bt_rf.txt`/`a2dp_mode_cfg.txt`）、`W1U` 需先打开 `/dev/stpbt` 触发 SDIO 补丁、`aml_set_wakeup_para()`（0xfc22 写 ManfData/APCF）、`aml_hci_reset()`。
- **缺口**：现代 UART 固件名固定 `aml/w1_bt_fw_uart.bin`，头解析按 8 字节/256K ROM，不支持 W1U 12 字节头+ADD、W2/W2L 384K ROM；缺少上述参数下发/efuse MAC/15.4 coex 分流/`/dev/aml_thread`/`/dev/aml_zigbee`/`/dev/bt_logctrl`。

### 4.4 PCIe（`transport/pci/aml_bt_pcie.c`）

- W2/W2L 的 PCIe 设备（VID `0x1F35`，PID `0x0602/0x0642` 等）映射 BAR0/2/4；通过 BAR 访问 AON/CPU 域。
- 旧 `w2_pcie_bt.c` 的关键流程：
  1. 复位保持 `REG_DEV_RESET = ((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)` → 1ms → `(CPU<<16)|CPU`；
  2. 逐字（4 字节）写 ICCM 到 `0x00300000+ROM_SIZE`、DCCM 到 `0x00400000`，每字立即回读比对；
  3. 配置 `REG_DF_A194`(isolation)、`REG_FW_MODE`、`REG_PMU_POWER_CFG`(antenna/sink)、`RG_AON_A53`(pin_mux/factory/gain)、`RG_AON_A59`(fw_log)；
  4. 写 `REG_DEV_RESET=0` 启动 CPU，50ms 后采 `REG_FW_PC(0x200034)` 三次。
- 现代 PCIe 驱动已实现上述寄存器配置、下载校验、BAR 映射与 ring 队列；第三轮补齐寄存器/共享内存回调、suspend/resume（A24/A52、PMU 唤醒、A17 bit29 等待、RC list 同步）与 `aml_bt_pm_ops`，仍需实机验证 BAR/旧 WiFi 驱动协同。

## 5. HCI 数据流（更正）

```
发送（userspace → controller）:
  BlueZ hci_send_frame()
    → hdev->send = aml_bt_send()
        ├─ 统计 cmd_tx/acl_tx/sco_tx
        ├─ 分派: dev->send(dev, skb)   （传输层）
        └─ 传输层:
            USB : 入 tx_queue → tx_work → CBW 写 CMD FIFO 或 TX 槽位/15.4 FIFO
            SDIO: CMD 写 CMD FIFO；ACL/SCO 入 tx_queue → tx_work
            UART: 入 tx_queue → tx_work（H4 帧，ACL pacing/部分写续传）
            PCIe: 写 TX 槽位/CMD FIFO

接收（controller → userspace）:
  固件写共享 SRAM rings（type/event/data，偏移指针）
    → 传输层 poll_work（USB 动态 8ms/1ms；SDIO 20ms）
        ├─ 解析 type ring → event ring → data ring（W2L 另解析 15.4 FIFO）
        └─ deliver_event() → aml_bt_cmd_process_event() + hci_recv_frame()
           deliver_acl/sco() → hci_recv_frame()
           deliver_15p4() → aml_bt_coex_rx_15p4() → /dev/aml_thread 或 /dev/aml_zigbee
```
注意：
- 这不是“硬件数据就绪中断 → 读寄存器”模型；旧驱动和现代 USB/SDIO 都是轮询 SRAM rings。SDIO 的 `sdio_claim_irq` 仅作唤醒信号，未驱动数据读取。
- Event 记录格式：type ring 每项 4 字节；event ring 中记录为 `[type?][event_code][plen][params...]` 对齐 4 字节；data ring 记录头 8 字节（handle@+4、dlen@+6、data@+8，4 字节对齐）。
- 旧驱动对 W1U 的 `CMD FIFO` 读清指针写回（16 字节）与 TX 队列 prio/handle/status 三元组更新需在现代实现中严格对齐（尤其 W2/W2L 的 `0x500000/0x508000/0x510000/0x514000/0x518000` 和 W1U 的 `0x938000/0x939020/0x93b060/0x93b260/0x93c260`）。

## 6. 中断处理与唤醒

- 旧驱动主要中断是 **BT 唤醒 GPIO**（DT 节点 `aml_bt` 的 `btwakeup-gpios`，下降沿）：IRQ handler 仅 `schedule_work(&wake_work)`，在 work 中读取 `RG_AON_A17`：
  - bit5 = POWER 键，bit6 = NETFLIX 键，清位后通过 input 设备 `input_btdrv` 上报 `KEY_POWER`/`KEY_NETFLIX`；
  - `irq_handle` 控制是否处理（suspend/resume 时切换）。
- 现代 `aml_bt_dt.c` 已注册 `input_btrcu`，`aml_bt_wakeup_isr` → `aml_bt_wake_work` 会激活 `wakeup_source`、读取并清理 `RG_AON_A17` bit5/6、上报按键，然后调用 `aml_bt_wakeup_irq()` 退出睡眠。
- 平台/传输层 IRQ（`aml_bt_irq_handler`、`aml_bt_w1/w2/w2l_irq_handler`）存在但数据面不依赖它们；对于 combo 芯片，真实中断状态应通过 AON 寄存器查询。

## 7. 功耗与休眠时序（真实硬件）

详见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)。核心要点：

| 平台/寄存器 | 操作 |
|------------|------|
| W1U / W2 / W2L | `RG_AON_A52`（W1U）或 `RG_AON_A24`（W2/W2L）：bit24 open/active，bit25 禁止 FW 睡眠（1=禁止），bit26 suspend，bit27 shutdown；W2L shutdown 使用 `RG_AON_A16 bit28` |
| 所有平台 | `RG_AON_A17 bit29` = FW 唤醒完成（FW 清 0）；等待此位清零，超时 50ms×最多重试 3 次 |
| 所有平台 | `RG_BT_PMU_A15 & 0xf` = PMU FSM 状态（0=PWR_OFF … 6=ACT_MODE, 8=SLEEP_MODE）；`RG_BT_PMU_A16 bit0/1` 控制唤醒 FW（清 bit0、置 bit1）；bit30 禁止 FW 掉电；bit31 表示 BT 已开机（WiFi 侧用于共存/挂起握手） |
| W1/W1U SDIO | SDIO func1 `0x231` host_req（bit5 保活，bit0 请求有效，bit[4:1] 目标 PMU 态）；完整上电时序见 4.2 节 |
| suspend 流程（W2/W2L） | `if (bus_suspend_cnt==0)`: 写 rclist 到 FW → 置 AON_A24 bit26 → 清 bit25（允许 FW 睡眠）；否则报错；`irq_handle=0` |
| resume 流程 | 若 `bus_suspend_cnt!=0`：排队/延迟 resume（W2L 检查 `drv_suspend_cnt`）；否则置 bit25（禁止 FW 睡眠）→ 若 PMU 在睡眠态（A15&0xf 为 7/8）调用 `wake_fw()` → 轮询 A17 bit29 清零（50ms×3 次）→ 清 rclist → 按 `get_resume_method()` 设置 `irq_handle` |
| WiFi/BT 协同 | WiFi USB suspend 等待 BT 清 `AON_A24 bit25`（最长 8s），再等 WiFi `drv_suspend_cnt`（12s）；BT 读 `bus_suspend_cnt` 决定是否等待 |
| shutdown | 写 rclist → 置 AON_A24 bit27（W2L 额外 AON_A16 bit28）；WiFi 侧调用 `g_bt_shutdown_func` 后写 AON_A16 bit28 |

**当前现代 PM 状态**：`core/aml_bt_pm.c` 仅状态机和统计，未与上述寄存器交互；`platform/aml_bt_w1/w2/w2l.c` 使用自造 MMIO 寄存器，需要在传输层/平台层补充真实 AON/PMU 操作。

## 8. 错误恢复

- 传输层 poll 读取失败累计（现代阈值 >10 次）→ `aml_bt_dev_reset(dev)`。
- `aml_bt_dev_reset()`：清 RX/TX 队列和统计、可选 GPIO 复位、重新 `request_firmware`；不建议在端口未关闭时直接重刷固件（旧驱动通过 `BT_DRV_STATE_RECOVERY` 标记并重新 open 字符设备完成）。
- 旧 USB 驱动状态：`BT_DRV_STATE_SUSPEND_ENTRY/SUSPEND/RESUME/RECOVERY`；RECOVERY 时置 `usb_irq_task_quit=1`、complete `comp`、唤醒等待队列；`res_deinit` 在 recovery 下跳过写 FIFO 指针。
- 旧驱动 `USB_END_LOCK`/`USB_BEGIN_LOCK` 串行化所有 CBW；2024 版在 `bus_err`/`bus_reset_ongoing` 时等待 `0xa10004==0x1b8e` 并置 `bt_recovery=1`。
- SDIO 旧驱动在 `bus_suspend_cnt!=0`、`bus_err` 或 `is_recy_ongoing` 时拒绝寄存器/SRAM 访问。

## 9. 内存与并发

实际 `struct aml_bt_dev`（`core/aml_bt.h`）关键成员：
- 标识：`hdev`、`dev`、`platform`、`transport`、`flags`、`lock(spinlock_t)`；
- 资源：`base`、`irq`、`mem_res`、`clk_core/clk_peri`、`reset`、`vddio`、`reset_gpio/enable_gpio/btwakeup_gpio/hostwake_gpio`、`wake_irq`、`wakeup_source`、`wake_work`；
- 队列/工作：`workqueue`、`rx_work/tx_work`、`fw_load_work`、`rx_queue/tx_queue`、`acl_channels` + `acl_channels_lock`；
- 命令/PM：`cmd_queue`、`cmd_complete/cmd_result`、`pm_data`；
- 传输回调：`open/close/send`。

并发注意：
- HCI 命令队列使用 `cmd_queue->lock(spinlock_t)`；`hci_core` 的 `hdev->send` 可能在原子上下文调用，传输层 `send` 必须只入队 + `queue_work`，不得睡眠。
- 传输层 SRAM 访问需要互斥（旧驱动 `auc_usb_mutex`、SDIO `wifi_bt_sdio_mutex`/`sdio_lock`）。
- USB `poll_work`/`tx_work` 与 HCI close 需要同步取消（`cancel_delayed_work_sync`/`cancel_work_sync`），避免 UAF。

## 10. 已修复项与剩余缺口（对旧驱动）

已修复（2026-12-17 第二轮）：
1. 固件格式：`firmware/aml_bt_firmware.*` 已改为真实裸头解析（W1/W2/W2L 8 字节，W1U 12 字节+ADD，W2L 384K ROM）；各传输不再使用虚构 magic/segment 格式。
2. UART：修复 `tty_set_ldisc()` 清零 `tty->receive_room` 以及 H4 状态机 `rx_need` 过早完成（`0xfef2` 超时）的根因；按平台选择固件/头解析；补齐 `0xFC22` wakeup/ManfData 参数、W1U 8 字节头兼容判断与流控时序。
3. SDIO：W1 已移植上电与下电序列；W1U 改为 SDIO 仅下载 ADD patch + UART HCI；W2/W2L 补齐 `REG_DF_A194`/`REG_FW_MODE`/`REG_PMU_POWER_CFG`/`RG_AON_A53`/`RG_AON_A59` 读改写与回读校验；W2/W2L open/close 更新 AON_A24 位。
4. USB：ring 指针统一为环内偏移；W1U 12 字节头/ADD 偏移修正；补齐复位保持、RAM PD、下载后寄存器配置、回读校验、`DRIVER_FW_STATUS INIT_FLAG` 与 TX 队列描述符初始化；修正 W2L 15.4 TX FIFO 地址。
5. PCIe：补齐下载后寄存器配置、FIFO/TX 队列初始化与 RX ring 偏移处理，修复 `REG_PMU_POWER_CFG` 被写 0。

第三轮补齐（2026-12-17，按旧驱动继续对齐）：
1. 核心基础设施：
   - `struct aml_bt_dev` 增加 `read_reg/write_reg/read_mem/write_mem` 与 `transport_suspend/transport_resume/send_15p4` 回调；SDIO/USB/PCIe 设置真实寄存器/共享内存访问回调。
   - `core/aml_bt_dt.c` 注册 `input_btrcu` input 设备（`KEY_POWER` 与旧定义 `KEY_NETFLIX=468`），支持 `dev->btwakeup_gpio` 和旧 `aml_bt` 节点 `btwakeup-gpios`；唤醒工作读取 `RG_AON_A17(0xf00044)` bit5/6、清位并上报按键。
   - `core/aml_bt_pm.c` 的 suspend/resume 接入 transport 回调：sleep 前调用 `transport_suspend`，resume 时先 `transport_resume` 再 `hci_resume_dev()` 并检查 A17 按键。
   - `core/aml_bt_core.c` 统一实现 15.4 coex 字符设备 `/dev/aml_thread`、`/dev/aml_zigbee`（读侧 `[0x10][4B 15.4 头][payload]` 流式队列，写侧按 H4 类型经 `send_15p4`/`send` 下发），以及在传输设备上创建 `aml_rclist` 与 `bt_logctrl` sysfs 属性。
   - `aml_rclist` 写入 `RC list` 共享内存：W1U `0x93bba0`，W2/W2L `0x514940`；`bt_logctrl` 通过真实寄存器访问 `RG_AON_A59(0xf000ec)` bit[1:0]。
2. SDIO：挂载 `aml_bt_pm_ops`（`.drv.pm`）；W1U suspend 置 `AON_A52(0xf000d0)` bit26、resume 清 bit26；W2/W2L 通过弱引用 `w2_g_wifi_pm` 等待/检查 `bus_suspend_cnt` 后执行 `suspend: 写 rclist + A24 bit26=1/bit25=0`、`resume: 等 WiFi + A24 bit25=1 + PMU 睡眠检测/唤醒 + 等 A17 bit29 清零 + 清 rclist`；W2L open 清 `AON_A16 bit28`；新增 W2L 15.4 RX FIFO（`0x702000`/meta offset 8/28）解析与 TX FIFO（`0x703000`）修正。
3. UART：H4 解析器支持 `HCI_15P4_PKT(0x10)`，按 4 字节头（长度字段在偏移 2/3，`+2`）分帧并分流到 coex 队列；W2/W2L `0xFC22` 优先使用配置的 `APCF_config_manf_data`/`ManfData`（支持 `0122FC...` 命令头或裸 payload），W1U 保留 `W1UManfData` 分组逻辑；W1U 下载前打开/关闭 `/dev/stpbt` 触发 SDIO ADD patch 流程；字符设备发送经 `send_15p4` 复用 UART TX 队列（保留 pacing/部分写续传）。
4. USB：`aml_bt_usb_bulk_command` 增加可选 CBW reserved 内联数据路径（`cbw_inline=1` 且 W2/ep2、长度 <401，`reserved[479/480]=0xff`）；`poll_work` 解析 `meta+20` 的 `sink_mode` 动态切换轮询间隔（普通 8ms / sink 1ms，可用 `poll_ms` 覆盖）；W2L 15.4 RX（`0x702000`/meta offset 8/28）与 TX（`0x703000`/meta offset 40/44）完整接入；USB suspend/resume/reset_resume 调用核心 PM 并在挂起时停止轮询、恢复时重新调度；TX FIFO 满改为 `goto tx_done` 避免忙循环并由 poll 重试。
5. PCIe：补齐寄存器/共享内存回调与 suspend/resume（含 A24/A52、PMU 睡眠唤醒、A17 bit29 等待、RC list 同步），挂载 `aml_bt_pm_ops`。
6. 平台层：`platform/aml_bt_w1.c`/`w2.c`/`w2l.c` 不再对平台 MMIO 资源做虚构寄存器映射/上电/中断操作，仅记录平台信息；真实 AON/PMU 访问全部由传输层回调完成。

仍需实机验证 / 保留差异：
1. USB：W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` 属于 WiFi 公共驱动与固件之间的 CBW 携带协议，当前 BT 传输未强制启用（`cbw_inline` 默认关闭，可在实测确认后打开）；URB pool 仍未用于实际数据面，数据面仍为 poll work。
2. SDIO/USB 的 W2/W2L WiFi 挂起握手通过弱符号引用 `w2_g_wifi_pm`：若 WiFi 驱动未先加载，会跳过握手并打印告警；需要在组合栈加载顺序/旧 WiFi 模块上实机确认。
3. W2L 15.4 FIFO 帧格式/环形指针偏移按旧 `w2l_usb_bt.c` 实现，仍需在 W2L 硬件上验证记录对齐与流控。
4. PCIe BAR 映射与旧 WiFi 公共驱动的协同、以及各平台真实 suspend/resume 时序仍需实机验证。
5. RF 参数仍以 `aml_bt.conf` 的 `BtAntenna`/`BtSink` 为准（与旧驱动实际生效路径一致）；旧 `#if 0` 的 `aml_bt_rf.txt`/`a2dp_mode_cfg.txt` 解析未启用。

---

**最后更新**: 2026-12-17（第三轮：补齐核心 PM/input/coex、SDIO/USB/UART/PCIe 主要 gap）
