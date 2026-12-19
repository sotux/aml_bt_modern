# AML Bluetooth Driver - 架构设计（已按旧驱动源码核对）

> 本文档已对照 `aml_bt/`、`w1-aml/`、`w2-aml/` 旧版驱动源码和当前实现修订（2026-12-20）。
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
2. **所有 SDIO 平台（W1/W1U/W2/W2L）的 HCI 都走 UART**：旧 `amlbt_iface[]` 将 `aml_w1`/`aml_w1u_s`/`aml_w2_s` 映射为 `aml`（H4），`aml_w2l_s` 映射为 `aml_15p4`；SDIO 只负责 BT PMU/AON 电源标志、固件补丁（W1U ADD）、低功耗控制、GPIO 唤醒与 RC list。现代 `transport/sdio/aml_bt_sdio.c` 对 W1/W1U/W2/W2L 均不注册 SDIO HCI ring，而是通过延迟工作项启动 `aml_bt_uart_start()`，由 UART 下载固件并注册 `hci0`。
3. **USB 平台使用内核 HCI + USB CBW/SRAM rings**：W1U/W2/W2L USB 设备由 `transport/usb/aml_bt_usb.c` 注册 HCI，HCI 数据通过共享 SRAM FIFO 环形队列传输（见第 5 节）。USB HCI 与 SDIO/PCIe 的 UART HCI 是两条独立路径。
4. **PCIe 平台（仅 W2）同样走 UART HCI**：旧 `w2_pcie_bt.c` 与 `aml_w2_p`（UART 类型 `aml`）只做 PCIe BAR 上的 AON/PMU、RC list、GPIO/输入与 PM；固件与 HCI 由 UART 承担。现代已按此重建，不再实现 PCIe HCI ring/固件下载。
5. **W2L** 的 15.4（Thread/Zigbee）通道（`HCI_15P4_PKT=0x10`）在旧内核驱动中只存在于 USB 独立 RX/TX FIFO（`0x00702000/0x00703000`），UART 侧由 `coex_driver`/`aml_15p4` 处理；SDIO 未见 15.4 数据面实现。现代 USB 的 15.4 路径仅对 W2L 生效。
6. **固件格式是裸头**（无 magic）：
   - W1/W2/W2L：8 字节头 `[iccm_total(含ROM), dccm_size]`；
   - W1U：12 字节头 `[iccm_total, add_size, dccm_size]`，SDIO 仅下载 15KB ADD patch 到 `0x00a12800`。
   - 详见 [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)。

### 1.2 WiFi 驱动栈现状（蓝牙之外）

- `wifi/w1/`：W1 WiFi Stage A–I 完成并在实机验证（含 HT/VHT80、硬件 CAM、A-MPDU/PS/WoWLAN、AP/P2P GO/monitor、TX 吞吐和持续传输/SFTP 稳定性修正）；`w1/vmac` 仅保留共享 SDIO/PMU 驱动 `aml_sdio.ko` 与 HAL 头文件/TX descriptor 复用文件，WiFi 协议栈由 `w1/mac80211` 的 `aml_w1_mac80211.ko` 提供；旧 `vlsicomm` 栈已删除。W1 WiFi 固件为 `firmware/w1_wifi_fw.bin`。
- `wifi/w2/`：**尚未移植**。旧 W2 WiFi 位于 `w2-aml/aml_drv`（fullmac + `aml_bus`，支持 SDIO/USB/PCIe，生成 `w2.ko`/`w2_comm.ko`），架构与 W1 vmac 不同；W2 WiFi 当前明确暂不移植。
- 因此，目前蓝牙驱动中涉及“WiFi 公共驱动协同”的接口（`bus_suspend_cnt`、WiFi alive/ops 等）主要按旧驱动协议预留，尚未与 W2 WiFi 驱动联调。
- 完整现状与后续移植清单见 [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md)。

## 2. 核心模块

### 2.1 核心驱动 `core/aml_bt_core.c`

**职责**：
- `aml_bt_alloc_dev(dev, platform, &out)`：分配 `struct aml_bt_dev`、`hci_alloc_dev`，初始化队列/锁/workqueue/debugfs/PM/命令队列及默认配置；不设置 HCI 回调和 `hdev->bus`。
- `aml_bt_register_device()`：根据 `dev->transport` 设置 `hdev->bus`（USB/SDIO/UART/PCIE）和 HCI 回调；仅当 `dev->read_reg` 存在时初始化 input/wakeup IRQ；调用 `hci_register_dev()`、`aml_bt_sysfs_register()`、`aml_bt_coex_init()` 并加入全局列表。
- HCI 回调：`aml_bt_open/close/send/setup/shutdown/flush`，以及 `set_bdaddr`（`HCI_VSC_WRITE_BD_ADDR 0xfc1a`）、`set_diag`。
- `aml_bt_load_config()`：通过 `request_firmware("aml/aml_bt.conf")` 读取配置（`BtChip/BtPowerOn/BtSink/BtAntenna/FirmwareMode/ChangePinMux/BrDigitGain/EdrDigitGain/Btfwlog/Btfactory/Btsystem/CanSwitchSBT/BtIsolation/ManfData/W1UManfData/APCF_config_manf_data` 等）。
- debugfs：`/sys/kernel/debug/aml_btz/{stats,config,debug_level}`；`/sys/class/bluetooth/...` 下提供 `aml_rclist`/`bt_logctrl` sysfs 属性，共存/15.4 字符设备为 `/dev/aml_thread`、`/dev/aml_zigbee`。
- `aml_bt_dev_reset()`：清队列、统计、可选复位 GPIO；不重新加载或刷写固件（固件下载/启动由传输层 `open`/UART 路径完成）。
- `aml_bt_load_firmware()`：辅助函数，通过 `request_firmware()` 缓存镜像到 `dev->fw`，当前树内没有调用者。

**状态机**：
```
[未初始化] --alloc--> [已分配] --register--> [已注册]
     --hci open (aml_bt_open)--> [RUNNING]（dev->open(dev) 启动传输，再 dev_reset）
     --hci close (aml_bt_close)--> [已停止] --unregister--> [释放]
```
说明：
- USB 的固件刷入发生在 HCI `open` → `aml_bt_usb_open()` → `aml_bt_usb_load_firmware()`；SDIO/PCIe 的固件与 HCI 均走 UART：probe 后的延迟工作项调用 `aml_bt_uart_start()`，UART 依次完成 TCI 波特率、传输层 pre-firmware 回调（W1U SDIO ADD patch）、TCI 固件下载、HCI 注册。
- 旧驱动在 probe 阶段不加载/启动 BT，而是字符设备 open（触发下载）/SDIO 触发与 UART attach 分阶段进行；现代 SDIO/PCIe 由延迟工作项统一触发，USB 由 HCI open 触发。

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
- `AML_BT_PM_SLEEP_TIMEOUT=180000ms` 和 `AML_BT_PM_WAKEUP_TIME=50ms` 仅作为常量保留；当前没有自动睡眠定时器（timer handler 为空，不会按 180s 自动进入睡眠）。
- `dev_pm_ops`：`aml_bt_suspend/resume`、runtime PM、统计 `aml_bt_pm_get_stats()`。
- `enter_sleep()` 调用 `hci_suspend_dev()`、`dev->transport_suspend()`、关闭 `enable_gpio` 和 clocks；`exit_sleep()` 恢复 clocks/GPIO、调用 `dev->transport_resume()`、`hci_resume_dev()` 和 `aml_bt_handle_wake_keys()`。真实 AON/PMU/共享 SDIO 电源时序由传输层（如 `aml_sdio` 共享 ops）完成。

### 2.5 设备树支持 `core/aml_bt_dt.c`

- `compatible`：`aml,w1-bt`、`aml,w1u-bt`、`aml,w2-bt`、`aml,w2l-bt`（`aml_bt_of_match_table`）。
- 属性：`aml,platform`（w1/w1u/w2/w2l）、`aml,firmware`、`aml,clk-rate`、`aml,power-domain`、`reset-gpios`、`enable-gpios`/`bt_en-gpios`、`btwakeup-gpios`、`hostwake-gpios`、`interrupts`、`clocks`（`core`/`peripheral`）。
- `aml_bt_parse_dt()`：解析上述属性；`btwakeup` GPIO 下降沿中断 → `aml_bt_wakeup_isr()` → `aml_bt_wake_work()` 并注册 `wakeup_source`。
- 已兼容旧驱动 `of_find_node_by_name(NULL, "aml_bt")` + `btwakeup-gpios`（同时支持 `devm_gpiod_get_optional("btwakeup")`）；注册 `input_btrcu`，唤醒后读取 `RG_AON_A17(0xf00044)` bit5/6、清位并上报 `KEY_POWER`/`KEY_NETFLIX(468)`。

## 3. 平台层 `platform/`

- `aml_bt_platform.c`：`aml_bt_platform_detect_type()`（优先 `aml,platform`，否则 `aml,hw-rev`：≥0x30 W2L、≥0x20 W2、≥0x10 W1，默认 W2）、`aml_bt_platform_get_config()`（读取 IRQ、features、fw_version；MMIO resource 仅记录物理地址，`reg_base=NULL` 并警告，不 ioremap）、`aml_bt_platform_name()`。
- `aml_bt_w1.c` / `aml_bt_w2.c` / `aml_bt_w2l.c`：独立 platform driver，仅记录平台识别/配置信息；现代代码中 `dev->base` 始终为 NULL，不再 ioremap 或读写虚构的 `AML_W*_REG_*`/`0xc1000000` MMIO 模型（残留的硬件加速/DMA/cache 代码不会执行，属于平台抽象层的死代码，不能当作真实硬件能力）。
- `aml_bt_platform_type` 已补充 `AML_BT_PLATFORM_W1U=4`，`aml_bt_platform_name()` 同步支持。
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

**现代 USB 实现流程（已按旧 `w*_usb_bt.c` 逐项核对）**：
- `aml_bt_usb_probe()`：按 VID/PID 识别平台（W1U/W2/W2L），设置固件名，保存 `udev`、注册 HCI。
- `aml_bt_usb_open()`：
  - 初始化 TX work 队列、poll delayed work；按平台设置 SRAM 基址/大小/EP（EP1 或 EP2）；
  - W2/W2L 先执行 `aml_bt_usb_powersave_clear()`：W2 置 `AON_A24 bit24=1`、清 bit27/bit26；W2L 置 bit24=1、清 `AON_A16 bit28`、清 `AON_A24 bit26`；若 `PMU_A15&0xf` 为睡眠态（7/8）则写 `PMU_A16` 清 bit0/置 bit1 唤醒，并轮询 `AON_A17 bit29` 清零（50×20ms）；W1U 不执行该步骤（旧代码注释掉）。
  - 顺序按旧驱动：W1U `sw_reset(7/4) → load_firmware(RAM_PD=0、DEV_RESET=7、下载 ICCM/DCCM、PMU/A53 配置) → init_rings → DEV_RESET=0`；W2 `powersave_clear → sw_reset(5/4) → init_rings → load_firmware(含写 48 字节 ManfData 到 0x514970) → AON_A52 bit0=1 → DEV_RESET=0`；W2L `powersave_clear → init_rings → sw_reset(7/4) → load_firmware → DEV_RESET=0`。
  - 固件头/镜像：W1U 12 字节头（`iccm_total/add_size/dccm_size`），下载 ICCM 补丁与 DCCM（跳过 ADD 区；特殊 `dccm==0x0cc0006f` 走 8 字节兼容路径）；W1U 下载使用 RFU SRAM `0x938000` + `CMD_OTHER_CMD` 轮询 `DRIVER_FW_STATUS bit0`；W2/W2L 直接写 SRAM 并回读校验。
  - `init_rings()`：置 `DRIVER_FW_STATUS bit1(INIT_FLAG)`，复位 type/event/data/cmd 指针，写 8 个 TX 队列描述符；W2L 额外清零 15.4 RX/TX 指针（meta +0x08/+0x1c/+0x28/+0x2c），全部完成后清 INIT_FLAG。
  - 启动 poll delayed work（普通 8ms，`meta+20` 的 `sink_mode` 非 0 时 1ms；`poll_ms` 可覆盖）。
- `aml_bt_usb_poll_work()`：解析 type ring → event/data ring → `deliver_*` → `aml_bt_cmd_process_event()` + `hci_recv_frame()`；15.4 仅当 `platform == AML_BT_W2L` 时解析独立 RX FIFO（`0x702000`，r/w 位于 meta+8/+28）并经 `aml_bt_coex_rx_15p4()` 分流；写回 type/event/15.4/data 读指针到 `rx_event_base+0/4/8/12`。
- `aml_bt_usb_tx_work()`：CMD 写 CMD FIFO 环并更新写指针；ACL/SCO 扫描 8 个 TX 槽描述符（`info_base + i*16`：prio@+0, handle@+4, status@+8）写入数据槽；`0x10/0xff` 15.4 分支仅允许 W2L（EP2），W2 不再误写 `0x703000`。
- PM：`aml_bt_usb_suspend/resume` 接入核心 PM。W1U 维护 `AON_A52 bit26`；W2 通过弱引用 `w2_g_wifi_pm.bus_suspend_cnt` 握手；W2L 旧 USB 不依赖 `w2_g_wifi_pm`（其 `g_wifi_pm` 仅用于 SDIO 路径），现代 W2L USB 不再等待 W2 WiFi PM 符号。suspend 写 rclist + `AON_A24 bit26=1/bit25=0`，resume 按 PMU 状态唤醒并等 `A17 bit29` 清零。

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

**现代 SDIO 实现（已按旧 `w1u/w2/w2l_*_sdio_bt.c` 核对并移除虚构的 SDIO HCI ring）**：
- **功能号选择**：W1/W1U 使用 func5（`bt_func=5`, `map_func=1`, `sram_func=2`, `bt_base_reg=0x8150`, `misc_ctrl_func2=true`，MISC_CTRL bit23 经 func2 访问）；W2/W2L 使用 func7（`bt_func=7`, `map_func=1`, `sram_func=2`, `bt_base_reg=0x8170`, `sram_base_reg=0x8040`, `misc_disable_bit=25`，MISC_CTRL 经 func1 访问）。旧 W2/W2L 卡片同时存在 func5（WiFi rxdesc），现代 probe 按芯片家族过滤功能号，W2/W2L 不再因 func5 存在而跳过 func7。
- **访问路由**：寄存器/AON 访问走 `bt_func`（W1 func5 / W2 func7）和 `bt_base_reg`；W2/W2L SRAM/RC list 访问走 `sram_func`（func2）和 `RG_SCFG_FUNC2_BADDR_A=0x8040`；W1U ADD 暴露走 func5 与 func2 MISC_CTRL。
- **W1 路径**：`probe_w1()` 延迟工作项执行 PMU 上电（含 func1 `0x231` host_req、WiFi 唤醒弱回调、A14/A17/A20/A18/A22/A12、FSM 等待与 AON_A15 bit30/31 清零），然后 `aml_bt_uart_start()` 通过 UART 下载固件并注册 HCI；`transport_suspend/resume` 维护 `AON_A15(f0003c) bit31`（旧 sdio_driver_bt 平台回调语义）。
- **W1U 路径**：不注册 SDIO HCI、不调用 SDIO 固件加载器；延迟工作项使能 func1/func5 并启动 `aml_bt_uart_start()`。UART 在 TCI 波特率更新之后、TCI 固件下载之前回调 `dev->uart_prepare = aml_bt_sdio_w1u_uart_prepare()`，执行清 `AON_A52 bit26` → `setup_map` → 下载 15KB ADD patch 到 `0x00a12800` → 回读写 `AON_A53` system 位，严格匹配旧 `hciattach` 的“baud → /dev/stpbt ADD patch → UART firmware”顺序。W1U SDIO RC list 地址为旧 `FIFO_FW_SDIO_RC_LIST_ADDR=0xa163c0`（USB 仍为 `0x93bba0`）。
- **W2/W2L 路径**：不注册 SDIO HCI、不再通过 SDIO 重复下载固件/HCI ring；延迟工作项使能 func1/func7、`setup_map()`，按平台清低功耗标志（W2：`AON_A24` 置 bit24 清 bit27/26；W2L：`AON_A24` 置 bit24 清 bit26，另清 `AON_A16(f00040) bit28`），然后调用 `aml_bt_uart_start()`；UART 负责实际固件下载（`w2_bt_fw_uart.bin` / `w2l_bt_15p4_fw_uart.bin`）与 HCI 注册。
- **PM**：挂载 `aml_bt_pm_ops`；W1U 维护 `AON_A52 bit26`；W2 弱引用 `w2_g_wifi_pm.bus_suspend_cnt`，W2L 弱引用旧 `g_wifi_pm`（`drv_suspend_cnt`）——两者符号名不同，分别检查/跳过；suspend 写 rclist + `AON_A24 bit26=1/bit25=0`，resume 检查对应 suspend 计数后置 bit25、按 `PMU_A15` 睡眠态唤醒 FW、等 `A17 bit29` 清零，W2/W2L 清 rclist。
- **RC list**：W1U SDIO 0xa163c0，W1U USB 0x93bba0，W2/W2L 0x514940（经各自 SRAM 通道而非寄存器窗口）。

### 4.3 UART（`transport/uart/aml_bt_uart.c`）

- 场景：所有 SDIO 平台（W1/W1U/W2/W2L）与 W2 PCIe 的 HCI 通道；旧用户态 `aml_hciattach` 的等价内核实现。
- 流程（`aml_bt_uart_start` / `aml_bt_uart_fw_init`）：
  1. 打开 `ttyS1`（`tty_kopen_exclusive`）并挂载自定义 line discipline（H4 接收解析）；
  2. 原始 termios（115200 8N1，流控）；
  3. `TCI_UPDATE_UART_BAUDRATE (0xfef2)`，写 `0x00a30128` 波特率分频，关闭流控后主机切 4M 再开流控；随后 TCI 写 `0xa70014=0x01000000`（bit24 置位）、`0xf03050=0` 并回读验证；
  4. 若传输层提供 `dev->uart_prepare`（W1U SDIO）则在此时调用，否则 W1U 保留 `/dev/stpbt` fallback；执行顺序为旧 `hciattach` 的“baud → W1U SDIO ADD patch → UART firmware”；
  5. `TCI_DOWNLOAD_BT_FW (0xfef3)` 以 248 字节包下载 ICCM 到 `ROM_BASE`、DCCM 到 `0xd00000`；固件名按平台选择（W1 `w1_bt_fw_uart.bin`、W1U `w1u_bt_fw_uart.bin`、W2 `w2_bt_fw_uart.bin`、W2L `w2l_bt_15p4_fw_uart.bin`），头解析支持 W1U 12 字节头+ADD 跳过及 `0x0cc0006f` 兼容、W2L 384K ROM；
  6. 写 `0xa70014=0`（disable_event）、写 `0xf03040`（RF 参数：antenna<<28 / sink<<25）、写 `0xa7000c=0x08000000`、通过 `0xfef2` 写 `0xf03058=0x700` 启动 CPU、msleep(600)；
  7. `HCI_VSC_WRITE_BD_ADDR (0xfc1a)` 写 BDADDR（优先级：`aml_bt.conf` MAC → W1 eFuse BT MAC → `/etc/bluetooth/aml/bt_addr` / CoreELEC `/storage/.config/bt_addr` → 随机 22:22 前缀并持久化）；
  8. `0xFC22` wakeup 参数：W1 不下发；W1U 当 `Manfcnt==0` 时发送默认 APCF payload `{19 ff 01 0a 0b}`，否则按 `Manfcnt` 位图拼接 `W1UManfData` 分组（无有效分组返回 `-EINVAL`）；W2/W2L 始终发送旧代码硬编码的默认 APCF payload（不使用配置 `ManfData`/`APCF_config_manf_data`）；
  9. `HCI_OP_RESET`；注册 H4 `hci_dev`（Bus=UART），TX 走 tty write，RX ldisc 解析后 `hci_recv_frame()`。
- **现代实现**：配置解析已拆分 `ManfData`（独立 `manf_data[48]`，供 W2 USB 写 `0x514970`）与 `APCF_config_manf_data`；W1U/W2/W2L 固件名和头解析按平台完整支持；H4 解析和 coex 字符设备 `/dev/aml_thread`、`/dev/aml_zigbee` 已实现，`aml_rclist`/`bt_logctrl` 为设备 sysfs 属性。

### 4.4 PCIe（`transport/pci/aml_bt_pcie.c`，仅 W2）

- 旧 `w2_pcie_bt.c` 只支持 W2（VID `0x1F35`，PID `0x0602/0x0642/0x0682` 均由 `w2_bt` 以 `AMLBT_IF_TYPE=1538` 处理）；对应 `aml_hciattach` 的 `aml_w2_p` 走 UART `"aml"`，因此 **PCIe 只承担 AON/PMU/RC list/GPIO/PM 侧带功能，HCI 与固件下载走 UART**，没有 PCIe HCI ring，也没有 W2L PCIe 变体。旧 `w2_pcie_bt.c` 中的固件加载函数未被 `hciattach` 路径触发。
- 现代代码已按此重建：
  - 所有 PCIe ID（0602/0642/0682）均分配 `AML_BT_W2`，固件名 `aml/w2_bt_fw_uart.bin`，不注册 PCIe HCI（释放 `hdev`）；不再虚构 W2L PCIe/384K ROM/PCIe ring。
  - BAR 映射严格按旧 `aml_w2_pci.c` 的 `w2_pcie_ep_addr_range` 表：BAR2 表项（CPU `0x00000000`、`0x00200000`、DCCM `0x00d00000`、`0x00400000`、MAC `0x00a00000`/`0x00a10000`）与 BAR4 表项（SYSTEM `0x60000000`、CPU `0x00300000`、`0x60800000`、`0x60400000`、`0x60b00000`、`0x60c00000`、AON `0x00f00000`、CPU `0x00500000`）。
  - 延迟工作项加载配置 → 清 W2 powersave 标志（`AON_A24` 置 bit24、清 bit27/26）→ 调用 `aml_bt_uart_start()` 走 UART 下载固件/注册 HCI。
  - PM：弱引用 `w2_g_wifi_pm.bus_suspend_cnt` 检查 WiFi 挂起；suspend 写 rclist + `AON_A24 bit26=1/bit25=0`；resume 置 bit25、按 `PMU_A15` 睡眠态写 `PMU_A16` 唤醒并轮询 `AON_A17 bit29`（4 次重试×6×10ms）。
- 仍需 W2 PCIe 实机验证 BAR 映射与旧 W2 WiFi 模块协同；W2 WiFi 当前未移植（见 1.2 节）。

## 5. HCI 数据流（更正）

```
发送（userspace → controller）:
  BlueZ hci_send_frame()
    → hdev->send = aml_bt_send()
        ├─ 统计 cmd_tx/acl_tx/sco_tx
        ├─ 分派: dev->send(dev, skb)   （传输层）
        └─ 传输层:
            USB : 入 tx_queue → tx_work → CBW 写 CMD FIFO 或 TX 槽位（W2L 另有 15.4 FIFO）
            UART: 入 tx_queue → tx_work（H4 帧，ACL pacing/部分写续传；W1/W1U/W2/W2L SDIO 与 W2 PCIe 共用）
            SDIO/PCIe: 不承载 HCI；仅电源/AON/RC list/GPIO/PM 侧带

接收（controller → userspace）:
  USB: 固件写共享 SRAM rings（type/event/data，环内偏移指针）
    → aml_bt_usb_poll_work（动态 8ms/1ms）
        ├─ 解析 type ring → event ring → data ring（仅 W2L 另解析 15.4 FIFO）
        └─ deliver_event() → aml_bt_cmd_process_event() + hci_recv_frame()
           deliver_acl/sco() → hci_recv_frame()
           deliver_15p4() → aml_bt_coex_rx_15p4() → /dev/aml_thread 或 /dev/aml_zigbee
  UART: tty input → 自定义 line discipline H4 解析（支持 0x10 15.4）
        → hci_recv_frame() 或 aml_bt_coex_rx_15p4()
```
注意：
- USB 是“固件写共享 SRAM rings → 主机轮询”模型；SDIO/PCIe 的 HCI 走 UART，不读取 SDIO/PCIe HCI ring。
- Event 记录格式：type ring 每项 4 字节；event ring 中记录为 `[type?][event_code][plen][params...]` 对齐 4 字节；data ring 记录头 8 字节（handle@+4、dlen@+6、data@+8，4 字节对齐）。
- 旧 SDIO/USB 中的 `CMD FIFO` 读清指针/TX 队列 prio/handle/status 三元组语义仅现代 USB 使用；旧 SDIO HCI ring 代码并非旧驱动真实路径，现代已移除。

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

**当前现代 PM 状态**：`core/aml_bt_pm.c` 在 suspend/resume 中调用传输层 `transport_suspend/transport_resume`；真实 AON/PMU 操作由 SDIO/USB/PCIe 传输层通过各自寄存器/共享内存回调完成，`platform/aml_bt_w1/w2/w2l.c` 仅保留平台识别信息且 `dev->base=NULL`，不访问虚构 MMIO 寄存器。

## 8. 错误恢复

- 传输层 poll 读取失败累计（现代阈值 >10 次）→ `aml_bt_dev_reset(dev)`。
- `aml_bt_dev_reset()`：清 RX/TX 队列和统计、可选 GPIO 复位；不重新加载/刷写固件，恢复通常需要重新 open/重启相应传输或设备（旧驱动通过 `BT_DRV_STATE_RECOVERY` 标记并重新 open 字符设备完成）。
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

第四轮核对修正（2026-12-18）：
1. 传输架构更正：旧驱动 W1/W1U/W2/W2L 的 SDIO 与 W2 PCIe 均不承载 HCI，HCI 与固件下载均走 UART；只有 USB 使用内核 HCI + SRAM rings。现代已移除 SDIO/PCIe 虚构的 HCI ring/固件下载，并让 SDIO/PCIe probe 后经延迟工作项启动 `aml_bt_uart_start()`。
2. SDIO：
   - 功能号按平台区分：W1/W1U func5，W2/W2L func7；W2/W2L 不再因 func5（WiFi rxdesc）存在而跳过 func7。
   - 访问路由：寄存器/AON 走 `bt_func` + `bt_base_reg`（W1 0x8150 / W2 0x8170）；W2/W2L SRAM/RC list 走 func2 + `0x8040`；MISC_CTRL 在 W1/W1U 经 func2、W2/W2L 经 func1。
   - W1U ADD patch 由 UART `dev->uart_prepare` 在“更新波特率之后、下载 UART 固件之前”触发（`setup_map → 清 AON_A52 bit26 → download_add`），保留 `/dev/stpbt` fallback；W1U SDIO RC list 地址修正为 `0xa163c0`（USB 仍为 `0x93bba0`）。
   - W2/W2L 启动时按旧 SDIO 路径清低功耗标志（W2：A24 置24清27/26；W2L：A24 置24清26，A16 清28）。
   - PM：W2 弱引用 `w2_g_wifi_pm.bus_suspend_cnt`，W2L 弱引用 `g_wifi_pm.drv_suspend_cnt`；W1 suspend/resume 维护 AON_A15 bit31。
3. USB：
   - W1U 12 字节头/ADD 偏移修正；W2/W2L 补齐 `powersave_clear`、复位与初始化顺序、下载后寄存器配置与回读校验。
   - `ManfData` 与 `APCF_config_manf_data` 配置解析分离；W2 下载后写 48 字节 `ManfData` 到 `0x514970`，W2L 不写。
   - W2L 15.4 FIFO 指针复位与发送路径仅限 W2L（EP2）；W2 不再误走 15.4；PM 符号按平台区分，W2L USB 不等待 `w2_g_wifi_pm`。
4. UART：
   - 固件名与头解析覆盖 W1U/W2/W2L；`0xFC22` wakeup 参数严格按旧 `hciattach`：W1 不下发；W1U `Manfcnt==0` 发默认 APCF，否则只用 `W1UManfData` 分组；W2/W2L 始终发旧硬编码默认 APCF，不使用配置 ManfData/APCF。
   - TCI 顺序改为 `update_baudrate → uart_prepare → download_fw`。
5. PCIe：重写为 W2-only UART HCI 侧带驱动，不再虚构 W2L/PCIe ring/固件下载；BAR2/BAR4 映射按旧 `w2_pcie_ep_addr_range` 表；实现 A24 powersave/suspend/resume、PMU 唤醒、A17 bit29 等待与 RC list 同步。

仍需实机验证 / 保留差异：
1. **硬件验证状态**：W1 SDIO+UART 蓝牙和 W1 SDIO mac80211 WiFi 已经过实机验证；W1U/W2/W2L 的 UART/USB/SDIO、W2 PCIe 均只完成源码对照与编译验证，未实机验证。
2. USB：W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` 属于 WiFi 公共驱动与固件之间的 CBW 携带协议，当前 BT 传输未强制启用（`cbw_inline` 默认关闭，可在实测确认后打开）；USB 数据面固定为 CBW/SRAM 轮询（已移除未使用的 URB pool 死代码）。
3. SDIO/USB/PCIe 的 W2 WiFi 挂起握手弱引用 `w2_g_wifi_pm`；W2L SDIO 使用 `g_wifi_pm`；若对应 WiFi 驱动未加载则跳过握手并告警。
4. W2L 15.4 USB FIFO 帧格式/环形指针偏移按旧 `w2l_usb_bt.c` 实现，仍需 W2L 硬件验证。
5. RF 参数仍以 `aml_bt.conf` 的 `BtAntenna`/`BtSink` 为准；旧 `#if 0` 的 `aml_bt_rf.txt`/`a2dp_mode_cfg.txt` 解析未启用。
6. `platform/aml_bt_w*.c` 仍残留未执行的 AI 生成 HW 加速/DMA/cache 死代码，`dev->base` 为 NULL 且不会访问 MMIO，后续可清理。

---

**最后更新**: 2026-12-20（对齐当前生命周期、PM、平台层、W1 WiFi 状态与 W1 实机验证范围）
