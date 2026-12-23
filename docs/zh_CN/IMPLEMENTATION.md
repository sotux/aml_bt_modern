# AML 蓝牙驱动现代化项目 - 实现完整手册（已按旧驱动核对）

> 修订说明（2026-12-20）：本文档已根据 `aml_bt/`、`w1-aml/`、`w2-aml/` 旧驱动实现和当前代码修正文件路径、传输协议、固件格式、上电时序、模块模型及 W1 WiFi 状态。硬件协议细节详见 [LEGACY_* 文档](./INDEX.md)。

## 项目概述

**目标**：在 Linux 5.15+ 内核上重新实现 Amlogic W1/W1U/W2/W2L 蓝牙驱动，支持 USB/SDIO/UART/PCIe 传输，兼容既有 Amlogic 固件与配置格式（`aml_bt.conf`、`w*_bt_fw_*.bin`）。

**当前状态**：
- 核心、传输层、平台层、固件加载、HCI 命令队列、数据通道、PM、DT 模块均已建立并可编译。
- **硬件验证范围：W1 蓝牙（SDIO + UART）和 W1 WiFi（SDIO mac80211）已经过实机验证**；W1U/W2/W2L 与 W2 PCIe 仅完成对照旧驱动源码的静态审计与交叉编译验证，尚未硬件测试。
- 已完成与旧驱动的关键对齐（详见 [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md)）：
  - 固件解析为真实裸头（W1/W2/W2L 8 字节，W1U 12 字节 + ADD，W2L 384K ROM），固件名按平台完整选择；
  - 传输架构更正：W1/W1U/W2/W2L 的 SDIO 与 W2 PCIe 均只做侧带，HCI 与固件下载走 UART；只有 USB 使用内核 HCI + SRAM rings（见第四轮修正）；
  - UART 修复 `tty_set_ldisc()` 清零 `receive_room` 与 H4 `rx_need` 过早完成导致的 TCI 超时；TCI 顺序为 `update_baudrate → uart_prepare → download_fw`；W1U SDIO ADD patch 经 `uart_prepare` 回调按旧 `/dev/stpbt` 顺序执行；
  - SDIO W1 上电/下电；W2/W2L SDIO 只做低功耗标志/RC list/GPIO/PM 并启动 UART HCI；移除虚构 SDIO HCI ring/固件下载；功能号（W1/W1U func5、W2/W2L func7）、SRAM func2/`0x8040`、MISC_CTRL func 路由、PM 弱符号分别修正；
  - USB ring 偏移语义、W1U 固件头/ADD、W1U/W2/W2L `powersave_clear`/复位/初始化顺序、W2 48B `ManfData` 写 `0x514970`、W2L 15.4 仅限 W2L、INIT_FLAG/TX 队列初始化；
  - PCIe 重写为 W2-only UART HCI 侧带驱动，BAR2/BAR4 映射按旧表，不再虚构 W2L/PCIe ring/固件下载。
- 核心/共存能力已具备：`read_reg/write_reg/read_mem/write_mem` 与传输层 PM 回调；`input_btrcu` 与 `RG_AON_A17` 按键上报；`/dev/aml_thread`、`/dev/aml_zigbee`、`aml_rclist`/`bt_logctrl` sysfs；UART `HCI_15P4_PKT` 分帧分流。
- 仍需实机验证：W1U/W2/W2L USB/SDIO/UART、W2 PCIe、W2 CBW `BT_INTR_TRANS_FLAG`/`rxrd` 与 `cbw_inline`、W2L 15.4 记录对齐及各平台实际 suspend/resume。
- 真实硬件细节以 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)、[LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) 和各传输文档为准。

---

## 第一部分：整体架构

详见 [ARCHITECTURE.md](./ARCHITECTURE.md)。

```
BlueZ (hci_core)
   │
   ▼
core/: aml_bt_core.c（设备/HCI 回调/配置/debugfs）
       aml_bt_hci.c（命令队列，最多 10 条，3s 超时，重试上限 3）
       aml_bt_data.c（ACL/SCO 通道管理与统计）
       aml_bt_pm.c（OFF/SLEEP/ACTIVE 状态机与统计）
       aml_bt_dt.c（DT 解析：platform/firmware/GPIO/IRQ/时钟）
   │ open/close/send
   ▼
transport/: usb/aml_bt_usb.c   sdio/aml_bt_sdio.c
            uart/aml_bt_uart.c pci/aml_bt_pcie.c
   │ 通过 CBW / SDIO func / tty ldisc / PCIe BAR
   ▼
硬件: BT PMU(0xf03000) / AON(0xf00000) / ICCM(0x00300000) /
      DCCM(0x00400000) / 共享 SRAM rings / 15.4 FIFO
```

### 1.1 模块依赖关系（Kbuild 实际模块）

`Kbuild` 中每个 `.c` 编译为独立模块：

| 模块 | 源文件 | 说明 |
|------|--------|------|
| `core/aml_bt_core.ko` | `core/aml_bt_core.c` | 核心设备/HCI 回调/配置/debugfs |
| `core/aml_bt_hci.ko` | `core/aml_bt_hci.c` | HCI 命令队列与超时 |
| `core/aml_bt_data.ko` | `core/aml_bt_data.c` | ACL/SCO 通道管理与统计 |
| `core/aml_bt_dt.ko` | `core/aml_bt_dt.c` | 设备树解析与唤醒中断 |
| `core/aml_bt_pm.ko` | `core/aml_bt_pm.c` | 软件电源状态机与 PM ops |
| `transport/usb/aml_bt_usb.ko` | `transport/usb/aml_bt_usb.c` | USB CBW + SRAM rings；唯一由驱动自身承载 HCI 的传输 |
| `transport/sdio/aml_bt_sdio.ko` | `transport/sdio/aml_bt_sdio.c` | SDIO func1/2/5/7 侧带（电源/AON/RC/GPIO/PM）；W1/W1U/W2/W2L HCI 均走 UART |
| `transport/uart/aml_bt_uart.ko` | `transport/uart/aml_bt_uart.c` | ttyS1 H4 + TCI 固件下载 |
| `transport/pci/aml_bt_pcie.ko` | `transport/pci/aml_bt_pcie.c` | W2-only PCIe 侧带；HCI 走 UART |
| `platform/aml_bt_platform.ko` | `platform/aml_bt_platform.c` | 平台检测/配置抽象 |
| `platform/aml_bt_w1.ko` / `aml_bt_w2.ko` / `aml_bt_w2l.ko` | `platform/aml_bt_w*.c` | 平台辅助：可选 `bififo` 时钟；无 MMIO/IRQ/DMA 代码 |
| `firmware/aml_bt_firmware.ko` | `firmware/aml_bt_firmware.c` | 固件加载/校验框架（已支持真实裸头与平台固件名） |

> 模块间导出符号统一使用 `EXPORT_SYMBOL_GPL`，确保其它 GPL 模块通过 `symbol_get()` 获取符号时可用；Linux 5.15 的 `__symbol_get()` 会拒绝非 `GPL_ONLY` 符号。

### 1.2 关键数据结构

`struct aml_bt_dev`（`core/aml_bt.h`）包含：
- `hci_dev *hdev`, `device *dev`, `list_head list`
- `enum aml_bt_platform platform`（W1/W1U/W2/W2L）、`enum aml_bt_transport transport`（USB/SDIO/UART/PCIE）
- 资源：`base`, `irq`, `mem_res`, `clk_core/clk_peri`, `reset`, `vddio`, `reset_gpio/enable_gpio/btwakeup_gpio/hostwake_gpio`, `wake_irq`, `wake_irq_requested`, `wake_work_initialized`, `input_dev`, `input_registered`, `wakeup_source`, `wake_work`
- 状态：`flags`（`AML_BT_FLAG_RUNNING/RESET/TX_FLOW/RX_FLOW`），`spinlock_t lock`
- 队列：`workqueue`, `rx_work/tx_work/fw_load_work`, `rx_queue/tx_queue`, `acl_channels` + `acl_channels_lock`
- 配置/固件：`config`（`aml_bt_config`），`fw`, `fw_name[256]`
- 命令/PM：`cmd_queue`, `cmd_complete`, `cmd_result`，`pm_data`
- 传输回调：`open/close/send`、`read_reg/write_reg/read_mem/write_mem`、`transport_suspend/transport_resume`、`send_15p4`、`uart_prepare`（W1U SDIO ADD patch 插入点）、`priv`、`coex`

配置项（`aml/aml_bt.conf`）与旧驱动一致，字段映射见 `core/aml_bt.h: struct aml_bt_config`（`BtChip`, `BtPowerOn`, `BtRecovery`, `BtSink`, `BtAntenna`, `FirmwareMode`, `ChangePinMux`, `BrDigitGain`, `EdrDigitGain`, `Btfwlog`, `Btfactory`, `Btsystem`, `CanSwitchSBT`, `BtIsolation`, `ManfData`, `W1UManfData`, `APCF_config_manf_data`, `Manfcnt`）。其中 `ManfData` 单独解析到 `manf_data[48]`，与 `apcf_manf_data[256]` 分离，仅 W2 USB 固件下载后写 `0x514970`。

---

## 第二部分：核心实现细节

### 2.1 设备生命周期（`core/aml_bt_core.c`）

```
transport probe (usb/sdio/uart/pcie)
  → aml_bt_alloc_dev(&client_dev, platform, &dev)
      分配 aml_bt_dev、hci_alloc_dev、初始化队列/锁/workqueue/debugfs/PM/命令队列和默认配置
  → transport 设置 dev->open/close/send、dev->transport、dev->fw_name
  → aml_bt_register_device(dev)
      hdev->bus = HCI_USB/SDIO/UART/VIRTUAL（PCIE）
      hdev->open/close/send/setup/shutdown/flush/set_bdaddr/set_diag
      可选 input/wakeup IRQ（仅当 dev->read_reg 存在）
      hci_register_dev()、sysfs、coex_init()、加入全局列表

<HCI open (hciconfig hci0 up)>
  → aml_bt_open(hdev)
      set RUNNING；aml_bt_load_config()；dev->open(dev)（传输层启动/下载固件/poll）
      aml_bt_dev_reset(dev)（清队列/统计/GPIO 复位；不重新加载或刷写固件）

<HCI close>
  → aml_bt_close(hdev)
      clear RUNNING；dev->close(dev)；flush_workqueue()
  → aml_bt_unregister_device() → hci_unregister_dev() → aml_bt_free_dev()
```

注意：旧驱动在 probe 阶段也不启动硬件；USB 旧流程通过 `/dev/aml_btusb` 的 open 触发固件下载、close 注册 HCI，SDIO 旧流程由用户态 hciattach 打开 `/dev/stpbt` 触发 ADD patch 并 attach UART。现代 USB 由 HCI open 触发 `dev->open`；SDIO（W1/W1U/W2/W2L）与 W2 PCIe 通过探测后的延迟工作项启动 `aml_bt_uart_start()` 并在 UART 中注册 HCI（无需用户态字符设备）。

### 2.2 HCI 命令队列（`core/aml_bt_hci.c`）

- `aml_bt_cmd_queue_init()`：初始化 `pending/active` 列表、锁、timer、`max_commands=10`。
- `aml_bt_cmd_send(dev, skb, flags)`：
  - 立即发送条件：`num_pending < max_commands && list_empty(&active)`；
  - 否则入 `pending`；
  - 发送后启动 3s timer；默认 `max_retries=3`（`NO_RETRY` 为 0）；
  - flags：`URGENT`, `NO_RETRY`, `SYNC`。
- 超时处理 `aml_bt_cmd_timeout_handler()`：未超限则重试，超限则移除并记录错误；
- `aml_bt_cmd_process_event()`：匹配 `HCI_EV_CMD_COMPLETE` 的 opcode，移除 active、complete 同步等待；
- 其它：`aml_bt_cmd_get_status/get_stats/cancel/cancel_all/cleanup`。

### 2.3 数据包处理（`core/aml_bt_data.c`）

- 通道对象：`aml_bt_acl_chan`（handle, tx_mtu, rx_mtu, 统计）和 `aml_bt_sco_chan`（handle, air_coding, frame_size, 统计）；
- 函数：`aml_bt_data_chan_add/remove`、`send_acl/recv_acl`、`send_sco/recv_sco`、`get_chan_stats/clear_stats/cleanup`；
- 分片/重组由 HCI core（BlueZ）及传输层队列处理，本模块以通道跟踪和统计为主；旧驱动 USB/SDIO 未实现 SCO TX，需要补全。

### 2.4 功耗管理（`core/aml_bt_pm.c`）

- 状态：`AML_BT_POWER_OFF(0)` / `SLEEP(1)` / `ACTIVE(2)`；`AML_BT_PM_SLEEP_TIMEOUT=180000ms` 和 `AML_BT_PM_WAKEUP_TIME=50ms` 仅为保留常量，当前没有自动睡眠定时器（timer handler 为空）；
- 函数：`aml_bt_pm_init/cleanup`、`enter_sleep/exit_sleep`、`set/get_power_state`、`wakeup_irq`、`suspend/resume`、`runtime_suspend/resume`、`get_stats`、`aml_bt_pm_ops`；
- `enter_sleep()` 调用 `hci_suspend_dev()`、`dev->transport_suspend()`，关闭 `enable_gpio` 和 clocks；`exit_sleep()` 恢复 clocks/GPIO、调用 `dev->transport_resume()`、`hci_resume_dev()` 和 `aml_bt_handle_wake_keys()`。真实 AON/PMU/共享 SDIO 电源时序由传输层完成（见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)）。

### 2.5 设备树（`core/aml_bt_dt.c`）

- 匹配表：`aml,w1-bt`, `aml,w1u-bt`, `aml,w2-bt`, `aml,w2l-bt`；
- 属性：`aml,platform`（w1/w1u/w2/w2l）、`aml,firmware`、`aml,clk-rate`、`aml,power-domain`、`interrupts`、`clocks`（`core`/`peripheral`）、`reset-gpios`、`enable-gpios`/`bt_en-gpios`、`btwakeup-gpios`、`hostwake-gpios`；
- `aml_bt_parse_dt()` 设置 `dev->platform/irq/clk_*/gpio*`，并为 `btwakeup` 注册下降沿 IRQ → `aml_bt_wakeup_isr()` → `aml_bt_wake_work()` + `wakeup_source`；
- 旧驱动 DT 节点名 `aml_bt` + `btwakeup-gpios`（`of_find_node_by_name`）；现代已兼容该节点属性并注册 `input_btrcu` 输入设备，唤醒后读取 `RG_AON_A17(0xf00044)` bit5/6、清位并上报 `KEY_POWER`/`KEY_NETFLIX(468)`。

---

## 第三部分：传输层

### 3.1 USB（`transport/usb/aml_bt_usb.c`）

- VID `0x1B8E`，PID：
  - W1U：`0x4C55`, `0x0541`
  - W2：`0x0601`, `0x0641`
  - W2L：`0x0801`, `0x0809`, `0x0811`, `0x0841`, `0x0849`, `0x0851`
- **协议纠正**：不是通用的 HCI USB 端点（0x81/0x02 等常量目前仅定义未用于数据面），而是 Amlogic 私有 CBW 命令 + 共享 SRAM rings：
  - CBW 512B：`sig=0x43425355`, `tag=0x5da729a0`, `data_len`, `flag`（0/0x80）, `len=16`, `cdb[0..3]`（opcode/addr/param/len），`buf[480]`；
  - opcode（`enum auc_cmd`）：`CMD_DOWNLOAD_WIFI=0xC1`, `CMD_READ_REG=0xC4`, `CMD_WRITE_REG=0xC5`, `CMD_READ_SRAM=0xC8`, `CMD_WRITE_SRAM=0xC9`, `CMD_OTHER_CMD=0xCA` 等；
  - 端点：W1/W1U 使用 EP1；W2/W2L 使用 EP2；
  - W1U 固件刷写使用 `WF_SRAM_RFU_ADDR=0x938000` 中转：写 SRAM → `DRIVER_FW_STATUS(0x93d7fc) bit0=1` → `CMD_OTHER_CMD` 发目标地址/长度 → 等 FW 清 bit0；W2/W2L 直接写目标 SRAM。
- 共享内存地址、ring 记录格式、TX 8 槽位描述符（prio/handle/status）见 [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md)。
- 现代流程：`probe` 注册 HCI；`open` 按平台执行旧顺序：
  - W1U：`sw_reset(7→4)` → `load_firmware`（先 `RAM_PD=0`，下载前 `REG_DEV_RESET=7`，使用 RFU SRAM `0x938000` + `CMD_OTHER_CMD`，跳过 ADD）→ `init_rings` → `REG_DEV_RESET=0`；
  - W2：`powersave_clear`（A24 置24清27/26；PMU 睡眠则唤醒并等 A17 bit29 清零）→ `sw_reset(5→4)` → `init_rings` → `load_firmware`（下载后写 48 字节 `ManfData` 到 `0x514970`）→ `AON_A52 bit0=1` → `REG_DEV_RESET=0`；
  - W2L：`powersave_clear`（A24 置24清26、A16 清28）→ `init_rings`（额外清 15.4 指针 meta+0x08/0x1c/0x28/0x2c）→ `sw_reset(7→4)` → `load_firmware`（不写 ManfData）→ `REG_DEV_RESET=0`；
  - 启动动态 poll（普通 8ms / `meta+20` sink_mode 1ms，`poll_ms` 可覆盖）；`send` 入 `tx_queue` → `tx_work` 写 CMD FIFO/TX 槽（15.4 仅 W2L EP2）；`poll_work` 解析 type/event/data ring（15.4 仅 W2L）→ `hci_recv_frame()`；`close` 停止 work/清队列。
- 已修正：
  - ring 指针统一为环内偏移；W1U 12 字节头/ADD 偏移与下载前 `DEV_RESET=7` 修正；W2/W2L 复位状态值按旧代码（W2 5/4，W1U/W2L 7/4）；
  - `ManfData` 与 `APCF_config_manf_data` 配置解析分离；W2 下载后共享内存布局按旧 `RC list 0x514940 / ManfData 0x514970 / MAC 0x5149a0`；
  - `DRIVER_FW_STATUS INIT_FLAG` 与 8 TX 队列描述符初始化；W2L 15.4 TX FIFO `0x703000`，且 15.4 RX/TX 分支严格限制为 W2L。
- 已补齐：`cbw_inline` 可选 CBW reserved 内联数据（W2/ep2，<401 字节，`resv[479]/[480]=0xff`）默认关闭；`meta+20` 动态轮询；USB suspend/resume/reset_resume 接入核心 PM；W1U 维护 `AON_A52 bit26`，W2 弱引用 `w2_g_wifi_pm.bus_suspend_cnt`，W2L USB 不依赖 `w2_g_wifi_pm`。
- 仍需实机验证：W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` 与 `cbw_inline`；数据面固定为 CBW/SRAM 轮询。

### 3.2 SDIO（`transport/sdio/aml_bt_sdio.c`）

- SDIO ID：
  - W1：`0x8888:0x8888`
  - W1U：`0x1B8E:0x0500/0x0540`
  - W2：`0x1B8E:0x0600/0x0640`
  - W2L：`0x1B8E:0x0800/0x0810/0x0808/0x0840/0x0848/0x0850`
- **架构结论（旧源码核对）**：旧驱动所有 SDIO 芯片的 HCI 都走 UART（`aml_w1/aml_w1u_s/aml_w2_s → aml`，`aml_w2l_s → aml_15p4`）；旧 SDIO HCI ring/15.4 FIFO 代码并非实际路径，现代已整段移除。
- Function 划分与路由：
  - W1/W1U：BT/寄存器窗口走 func5（`bt_base_reg=0x8150`），MISC_CTRL `0x5080` 经 func2，SRAM 经 func2（W1U ADD 暴露），`map_func=1`；
  - W2/W2L：BT/寄存器窗口走 func7（`bt_base_reg=0x8170`），SRAM/RC list 经 func2 + `RG_SCFG_FUNC2_BADDR_A(0x8040)`，MISC_CTRL 经 func1，`misc_disable_bit=25`，`map_func=1`；
  - probe 按平台过滤功能号：W1/W1U 等 func5，W2/W2L 等 func7，不再因 W2/W2L 卡片同时存在 func5（WiFi rxdesc）而跳过 func7。
  - FUNC5/FUNC7 基址窗口访问已改为单次 `sdio_claim_host()` 作用域：BT `map_and_read/write`、`mem_read/write`、`setup_map`、`download_block` 使用 `*_locked` helper，在设置 `RG_SDIO_IF_MISC_CTRL`/`bt_base_reg`/`sram_base_reg` 后直接访问目标函数；W1 WiFi（`aml_sdio` + mac80211）通过总属主作用域合并状态读/RX 拷贝/TX 完成读取/清中断，并将 `bt_hi_read/write_word`、DPD 下载、SDIO 校准合并到同一次卡级 claim，跨驱动由 `sdio_claim_host()` 串行化。
- 现代流程：
  - `probe` 选择平台/固件名，设置 `hci_via_uart=true`（所有 SDIO），分配数据/flags；
  - W1：延迟工作项执行 `aml_bt_sdio_w1_power_on()`（func1 `0x231` host_req + WiFi 唤醒弱回调 + PMU 上电，最多 12 次、间隔 1s），成功后 `aml_bt_uart_start()`；remove 时执行 `aml_bt_sdio_w1_power_off()`；
  - W1U：延迟工作项使能 func1/func5 后直接 `aml_bt_uart_start()`；ADD patch 不再提前下载，而由 UART `dev->uart_prepare = aml_bt_sdio_w1u_uart_prepare()` 在“更新波特率之后、下载 UART 固件之前”执行：`setup_map → 清 AON_A52 bit26 → 下载 ADD 到 0x00a12800 → 回读写 AON_A53 system 位`；
  - W2/W2L：延迟工作项使能 func1/func7、`setup_map`，清低功耗标志（W2：A24 置24清27/26；W2L：A24 置24清26、A16 清28），再 `aml_bt_uart_start()`；不再走 SDIO 固件下载/HCI ring；
  - PM：挂载 `aml_bt_pm_ops`；W1 suspend/resume 维护 `AON_A15(0xf0003c) bit31`；W1U 维护 `AON_A52(0xf000d0) bit26`；W2 通过 `symbol_get(w2_g_wifi_pm)` 读取 `bus_suspend_cnt`；W2L 通过 `symbol_get(g_wifi_pm)` 读取旧 `drv_suspend_cnt`（两者符号不同，缺失时跳过并告警）；suspend 写 rclist + `AON_A24 bit26=1/bit25=0`，resume 按对应计数决定等待/跳过，置 bit25、检测 `PMU_A15` 睡眠态并 `wake_fw`、等 `A17 bit29` 清零、清 rclist；
  - RC list：W1U SDIO `0xa163c0`（旧 `FIFO_FW_SDIO_RC_LIST_ADDR`），W1U USB `0x93bba0`，W2/W2L `0x514940`；`bt_logctrl` 经 `RG_AON_A59(0xf000ec) bit[1:0]`。

### 3.3 UART（`transport/uart/aml_bt_uart.c`）

- 场景：W1/W1U/W2/W2L SDIO 与 W2 PCIe 的 HCI（默认 `ttyS1`，H4/15.4，115200→4M）。
- 实现：独占打开 tty（`tty_kopen_exclusive`）+ 自定义 line discipline；TCI 厂商命令：
  - `TCI_READ_REG=0xfef0`, `TCI_WRITE_REG=0xfef1`, `TCI_UPDATE_UART_BAUDRATE=0xfef2`, `TCI_DOWNLOAD_BT_FW=0xfef3`；
  - 固件下载：`RW_OPERATION_SIZE=248`，ICCM 地址 `0 + 256K`，DCCM 地址 `0xd00000`；
  - 启动 CPU 写 `0xa7000c=0x08000000`，通过 `0xfef2` 写 `0xf03058=0x700`，msleep(600)；
  - BDADDR 写 `0xfc1a`，HCI reset 后注册 H4 `hci_dev`（`HCI_UART`）。
- 已修正（对照 `aml_hciattach`）：
  - 修复 `tty_set_ldisc()` 将 `tty->receive_room` 置 0 导致 tty core 丢弃全部接收数据（`0xfef2` 必然超时）的问题：ldisc open 恢复 `receive_room=65536` 并实现 `receive_buf2`；
  - 按平台选择固件名（W1 `w1_bt_fw_uart.bin`、W1U `w1u_bt_fw_uart.bin`、W2 `w2_bt_fw_uart.bin`、W2L `w2l_bt_15p4_fw_uart.bin`）并解析真实头（W1/W2/W2L 8 字节，W1U 12 字节含 ADD 偏移与 `0x0cc0006f` 兼容判断，W2L 384K ROM）；
  - 波特率切换按旧时序关流控 115200 → 4M → 开流控，再写 `0xa70014=0x01000000`（bit24 置位，旧代码字节为 `00 00 00 01`）、`0xf03050=0` 并回读；
  - `0xFC22` wakeup 参数严格按旧 `hciattach`：W1 不下发；W1U `Manfcnt==0` 发默认 APCF payload `{19 ff 01 0a 0b}`，否则仅按 `W1UManfData` 位图分组，无有效分组返回 `-EINVAL`；W2/W2L 始终发旧硬编码默认 APCF payload，不使用配置 `ManfData`/`APCF_config_manf_data`；
  - RF 参数采用配置中的 `BtAntenna`/`BtSink` 写 `0xf03040`；TCI 顺序为 `update_baudrate → dev->uart_prepare（W1U SDIO ADD patch）→ download_fw`，未提供回调的 W1U 保留 `/dev/stpbt` fallback。
  - HCI TX 路径按 `hci_ldisc.c` 方式实现 tty 部分写续传：保存未写完的 `tx_skb`，设置 `TTY_DO_WRITE_WAKEUP`，在 ldisc `write_wakeup` 中重新调度 `tx_work`；不再在 UART xmit ring 满时丢弃 ACL/SCO 包。RX 回调处理完后调用 `tty_unthrottle`。
  - 实时诊断：收到 `HCI_EV_NUM_COMP_PKTS` 时统计主机已提交 ACL 数与控制器完成数；若连续 completion 间隔超过 100ms 且仍有在途 ACL，打印 `HCI completion gap`，同时输出 `tty_buf`/`room`/`txq`/`txskb`、最近 ACL 提交年龄、`tty->ops->write()` 返回 0/部分写入次数及最近 TX 阻塞年龄，用于区分控制器空口停顿和主机 UART TX 阻塞。
  - 模块参数 `flow_control`（默认 1）：为 0 时 UART 切换为 2-wire 模式、不使用 CTS/RTS 硬件流控；可在 `/storage/.config/modprobe.d/aml_bt_uart.conf` 中用 `options aml_bt_uart flow_control=0` 覆盖，用于排查 CTS 流控阻塞。同时补齐 `hdev->stat.byte_rx` 统计。
  - 模块参数 `max_acl_pkts`（默认 0 不限制）：在转发 `HCI_OP_READ_BUFFER_SIZE` 的 Command Complete 前，把控制器上报的 `acl_max_pkt` 截断到该值，用来验证 A2DP 停顿是否与主机一次占满 8 个 ACL buffer 有关（可写 `options aml_bt_uart max_acl_pkts=2` 测试）。
  - 模块参数 `acl_pace_ms`（默认 10）：限制主机连续向 UART 写出的 ACL 包最小间隔；实测配合 BR-only/CENTRAL 可避免 A2DP 突发导致 W1 控制器 completion 停顿和 PulseAudio 降 bitpool。设为 0 可关闭 pacing（会重新出现卡顿/停顿）。
  - completion gap 日志已补充 UART RX 侧信息（`rx_gap`、`rx_batches`、`rx_batch`），用于区分主机 RX 处理延迟和控制器真的未发 event。
  - 模块参数 `gap_probe_ms`（默认 0 禁用；诊断时可设为 300）：HCI 设备 UP 后由独立 ordered workqueue 周期检查；当仍有在途 ACL 且距上次 completion 超过该阈值时，在停顿期间主动发送 `Read RSSI`、`Read Link Quality`、`Read Failed Contact Counter`（200ms 超时）并打印 `HCI gap probe`，同时读取连接的 `hci_conn->mode/state`。若命令能快速返回而 ACL completion 仍不返回，说明控制器 CPU/固件仍在运行，问题在空口/RF/共存或连接状态；若命令也超时，则是控制器固件/UART 响应停顿。probe 在 `hdev->close` 只置位禁用、在 unregister 之后同步取消，避免与 `hci_dev_do_close()` 持有的 `req_lock` 形成锁反转。后续日志增加 `cmd_tx`/`byte_tx`/`cmd_cnt`（确认探针命令确实经 UART 发出而非被 HCI 命令信用挡住）、无连接参数的 `Read Local Version (0x1001)`（`ver` 字段：若 stop 期间 `ver` 仍快速返回而连接相关命令超时，说明控制器主命令处理器正常、仅链路层/空口停顿）、`Read Transmit Power Level (0x0c2d)` 与 `Read AFH Channel Map (0x1406)`（OGF 0x05/OCF 0x0006，原错误的 `0x0c06` 会被控制器以 Invalid HCI Command Parameters 拒绝；输出 `txp`、`afh mode/ch`），并在 `cmd_cnt=0` 时打印 deferred 而不继续排队命令。
  - W1 单天线/双天线测试：`antenna_override=1` 可切换单天线（`pmu_a16=0x95000000`），但长测仍出现周期性 completion gap，且 RSSI 从双天线约 -55dBm 降到约 -78~-83dBm，说明单天线不是修复方案；当前恢复默认使用 `aml_bt.conf` 的 `BtAntenna=2`。
  - 诊断/隔离模块参数：`antenna_override`（0/1/2，默认 -1 使用 `aml_bt.conf` 的 `BtAntenna`）与 `bt_sink_override`（0/1，默认 -1）可在 `/storage/.config/modprobe.d/aml_bt_uart.conf` 中强制覆盖 RF 参数，避免只改只读固件目录导致未生效；`max_acl_mtu` 可在 `HCI_OP_READ_BUFFER_SIZE` 响应中截断控制器上报的 `acl_mtu`，用于验证 ACL 分片大小假设。
  - 模块参数 `br_only`（默认 `false`）：设为 `true` 时在 HCI open 时将 `hdev->pkt_type` 置上 EDR 反掩码位（`2-DH*`/`3-DH*`），对所有设备全局禁用 EDR（BR-only），用于隔离 W1 EDR 传输导致的 completion 停顿/链路超时。
  - 模块参数 `br_only_addrs`（默认空）：逗号/空格分隔的远端蓝牙地址列表（如 `FC:58:FA:30:A0:47,AA:BB:CC:DD:EE:FF`），仅为列表中的设备禁用 EDR，其余设备保持 EDR。对外连接（`HCI_OP_CREATE_CONN`）在 `hdev_send` 中改写 `pkt_type` 为 `(hdev->pkt_type | EDR反掩码) & ACL_PTYPE_MASK`；入连接/已建链在角色切换 work 中额外发送 `HCI_OP_CHANGE_CONN_PTYPE` 限制为 BR-only。注意内核 `bdaddr_t` 在 HCI 传输中为小端存储，驱动按显示顺序解析后逆序比较。
  - 自动检测与降级：`auto_br_only`（默认 `true`）启用按 ACL 连接的 completion 统计，`auto_br_stall_ms`（默认 `500`）为判定阈值，`auto_br_min_outstanding`（默认 `2`）为最少在途 ACL 包数。驱动在 Connection Complete 时建立 handle→远端地址的跟踪项，在 TX 时记录每 handle 提交包数/最后 TX 时间，在 `HCI_EV_NUM_COMP_PKTS` 时更新每 handle 完成包数与最后 completion 时间；另以 delayed work 在存在多包在途时于最后 TX 后 `auto_br_stall_ms` 检查。仅当 `tx_pkts > comp_pkts`、在途数达到下限、且最后 TX 与最后 completion 均超过阈值时才判定为真实停顿（空闲期的 completion gap 因 `last_acl_age` 很小会被排除）。判定后把该地址加入运行期 `learned_br` 列表（最多 16 个），立即触发 role_work 对当前 ACL 发送 `HCI_OP_CHANGE_CONN_PTYPE`（等待 Command Status 超时 2s），后续该地址的 Create Connection 直接使用 BR-only；日志 `auto_br: completion stall ... learning BR-only`。学习列表在模块卸载/重启后清空，如需跨重启或避免首次连接的短暂降级停顿，可将地址加入 `br_only_addrs`。
  - 模块参数 `force_central`（默认 `true`）：注册 HCI 设备时设置 `hdev->link_mode |= HCI_LM_MASTER`，使主动建链保持 CENTRAL、并对入连接请求 Central；同时增加延迟角色切换 work：Connection Complete 后 300ms 检查所有 ACL 连接，若仍为 `HCI_ROLE_SLAVE` 则调用 `hci_conn_switch_role(conn, HCI_ROLE_MASTER)`；收到 Encryption Change（已加密）后 100ms 重试；收到失败的 Role Change 事件后间隔 300ms 重试（最多 10 次）。W1/音箱在未加密时会对 `Switch Role` 返回 `Role Change Not Allowed (0x21)`，加密后重试即可成功，因此必须重试而不能只在建链瞬间切换一次。
  - `aml_bt_sdio` 导出 `aml_bt_sdio_w1_read_pmu()`，`gap probe` 日志增加 `pmu_err`、`pmu_a14/a15/a16`（BT PMU，A15[3:0] 当前状态，6=ACT、8=SLEEP）和 `aon_a53`，用于判断停顿期间控制器 PMU 是否掉电/睡眠以及共享 AON 配置是否被改写。
  - 模块参数 `keepalive_ms`（默认 0 禁用）：HCI UP 后周期性发送 `Read Local Version`（50ms 超时），用于验证控制器是否因 HCI/UART 空闲进入异常低功耗状态。实测 `keepalive_ms=20` 会占用 HCI command credit/`req_lock` 干扰 BlueZ 连接流程，导致无法连接耳机，不建议使用；PMU 探针已确认 `pmu_a15=6` ACT，无需该参数。
  - 模块参数 `uart_baud`（默认 4000000）：动态改写 TCI `0xfef2` 的 UART 模式寄存器（`0x00a30128`，40MHz 时钟）并切换本地 tty 波特率，支持 1M/2M/3M/4M 用于排查 4M UART 时序/固件问题。
  - 按 `hci_uart` 默认行为设置 `HCI_QUIRK_RESET_ON_CLOSE` 并显式设置 `dev_type=HCI_PRIMARY`：固件初始化末尾已经发送过 HCI Reset，`hci_dev_open()` 初始化阶段不再重复发送 Reset，与旧 `hciattach + hci_uart` 流程一致。
  - BDADDR 优先级：`aml_bt.conf` 中配置的 MAC → W1 eFuse BT MAC（`word2[31:16]` + `word3`，对应旧 `AML_IWP_GET_BT_MAC`，由 `aml_bt_sdio_w1_read_efuse_mac()` 经 SDIO func5 访问 `0xf04000` eFuse 控制器读取）→ `/etc/bluetooth/aml/bt_addr` → CoreELEC `/storage/.config/bt_addr` → 生成 22:22 前缀随机地址并写回持久化文件。
- 共存/日志：
  - H4 RX 解析支持 `HCI_15P4_PKT(0x10)`（4 字节头，长度字段偏移 2/3 加 2），按首字节 `0xFA`/`0xF5` 分流到 `/dev/aml_thread`、`/dev/aml_zigbee`；字符设备写经 `send_15p4` 复用 UART TX 队列。
  - `bt_logctrl` 以传输设备 sysfs 属性提供，读写 `RG_AON_A59` bit[1:0]（经 `read_reg/write_reg`）；`aml_rclist` 同为 sysfs 属性。

### 3.4 PCIe（`transport/pci/aml_bt_pcie.c`，仅 W2）

- 旧 PCIe 蓝牙只对应 W2（VID `0x1F35`，PID `0x0602/0x0642/0x0682` 均由 `w2_bt` 处理）；`aml_hciattach` 的 `aml_w2_p` 走 UART `"aml"`，因此 **PCIe 只做 AON/PMU/RC list/GPIO/PM 侧带，HCI 与固件下载走 UART**，没有 PCIe HCI ring，也没有 W2L PCIe 变体。旧 `w2_pcie_bt.c` 的固件加载函数未被 hciattach 路径触发。
- 现代实现：
  - PID 0602/0642/0682 全部映射 `AML_BT_W2`，固件名 `aml/w2_bt_fw_uart.bin`，不注册 PCIe HCI（释放 `hdev`）；
  - BAR2/BAR4 映射严格采用旧 `w2_pcie_ep_addr_range` 表（BAR2：CPU `0x00000000/0x00200000`、DCCM `0x00d00000`、`0x00400000`、MAC `0x00a00000/0x00a10000`；BAR4：SYSTEM `0x60000000`、CPU `0x00300000/0x00500000`、`0x60800000/0x60400000/0x60b00000/0x60c00000`、AON `0x00f00000`）；
  - probe 后延迟工作项加载配置 → 清 W2 powersave 标志（A24 置24清27/26）→ `aml_bt_uart_start()`；
  - PM：弱引用 `w2_g_wifi_pm.bus_suspend_cnt`；suspend 写 rclist + A24 bit26=1/bit25=0；resume 置 bit25、按 `PMU_A15` 睡眠态写 `PMU_A16` 唤醒并轮询 `A17 bit29`（4 次重试×6×10ms）、同步 rclist。
- 仍需 W2 PCIe 实机验证 BAR 映射与旧 W2 WiFi 模块协同。

### 3.5 WiFi 驱动栈现状

- **W1 WiFi**：Stage A–I mac80211 驱动位于 `wifi/w1/mac80211/`（`aml_w1_mac80211.ko`），共享 SDIO/PMU 模块位于 `wifi/w1/vmac/`（`aml_sdio.ko`）。Stage A–I 已实机验证 2.4/5 GHz HT/VHT80、硬件 CAM（WEP40/WEP104/TKIP/CCMP）、MFP 软件回退、A-MPDU/Block Ack、PS、WoWLAN/ARP agent、AP/P2P GO/monitor/Action、AP 5 GHz VHT80、TX 吞吐与持续传输/SFTP 稳定性（相关根因和 `w1_health` 诊断见 [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md)）。
  - 旧 `vlsicomm` WiFi 协议栈（`wifi_mac_*.c`、`wifi_cfg80211.c`、`rc80211_minstrel*`、旧 `wifi_drv_*`/`wifi_hal.c`/`wifi_hal_cmd.c`/`wifi_hif.c`/`crypto`、Android/旧内核兼容代码和 `vmac1` hack）已在 Stage E 删除；
  - `wifi/w1/vmac/` 仅保留 `w1_sdio/w1_sdio.c`（导出 `w1_get_sdio_bus_ops()` GPL ops）、`wifi_hal_txdesc.c`、mac80211 编译所需 HAL 头文件和 RF/配置文件（约 46 个文件）；
  - `firmware/w1_wifi_fw.bin` 为 W1 WiFi 主固件（208 KiB 原始布局），驱动通过 `request_firmware("aml/w1_wifi_fw.bin")` 加载；
  - CoreELEC `package.mk` 依次构建 `aml_sdio.ko` 与 `aml_w1_mac80211.ko`，`modules-load.d` 加载 `wifi_dummy`、`aml_sdio`、`aml_w1_mac80211`；`modprobe.d` 的 `softdep aml_w1_mac80211 pre: wifi_dummy aml_sdio` 保证共享 SDIO 初始化顺序；
  - 原先 `vlsicomm` 的 `bt_coexist`/`wifi_radio_disable`/`wifi_init_disable` 调试参数随旧栈移除；当前 W1 WiFi 能力、测试与限制见 [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) 和 [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md)。
- W1 BT SDIO 上电与旧 `sdio_driver_bt/bt_hal_plateform.c` 对齐：
  - 通过 `symbol_get` 可选调用 `aml_sdio.ko` 导出的 `w1_set_wifi_bt_sdio_driver_bit()` 标记 BT alive（避免 WiFi 卸载时误注销共享 SDIO 驱动），并等待 `w1_wifi_in_insmod` 清零和 `w1_w1_sdio_after_porbe` 置位；
  - 置 `RG_BT_SDIO_PMU_HOST_REQ bit5` 后，在 `w1_aml_wifi_sdio_power_lock()` 保护下循环调用 `w1_host_wake_w1_req()`，确认 WiFi 固件处于 active 状态后再写 PMU 寄存器（旧驱动同顺序，带 5s 超时保护）；
  - `AON_A15` bit31/30 的清理移到 PMU 上电完成之后，与旧 platform probe 顺序一致；
  - W1/W1U 的 `RG_SDIO_IF_MISC_CTRL (0x5080)` 改为通过 SDIO function 2 访问（旧 `aml_w1_bt_hi_read_word` 经 `hi_read_word -> func2`），function 1 仅用于 `RG_SCFG_FUNC5_BADDR_A (0x8150)` 与 `RG_BT_SDIO_PMU_HOST_REQ (0x231)`；MISC_CTRL 读改写、`RG_SCFG_FUNC5_BADDR_A` 基址设置与 func5 访问现合并到单次 `sdio_claim_host()` 属主作用域；
  - 读取 BT PMU `A12` 快照的时机移到 `w1_host_wake_w1_req()` 之后，与旧 `config_bt_pmu_reg()` 完全一致；
  - `aml_sdio.ko` 的 WiFi 协调符号改为 `EXPORT_SYMBOL_GPL`：Linux 5.15 的 `symbol_get()` 对非 `GPL_ONLY` 导出符号直接返回 NULL，原 `EXPORT_SYMBOL` 导致以上握手代码实际上从未执行；同时缺少符号时 `request_module("aml_sdio")` 尝试加载公共 SDIO 驱动并打印日志。
  - 上电结束后清除 `RG_BT_SDIO_PMU_HOST_REQ (0x231) bit5`（旧 `config_bt_pmu_reg()` 在函数末尾的“clear wifi keep alive”步骤），不再将该保活位永久留在 1。
- **W2 WiFi**：**尚未移植**；现代树中无 `wifi/w2/`，`Kbuild`/CoreELEC `package.mk` 均未构建 W2 WiFi，`firmware/` 中也没有 `wifi_w2_fw_*.bin`/RF 配置。
- 旧 W2 WiFi 位于 `w2-aml/`，为 fullmac 架构（`aml_drv/fullmac` + `aml_drv/aml_bus`），支持 SDIO/USB/PCIe，构建 `w2.ko` + `w2_comm.ko`，与 W1 vmac 不能简单复制复用。
- 当前决策：**W2 WiFi 暂不移植**；后续移植范围、所需固件/RF 文件及 CoreELEC 集成步骤记录在 [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md)。

---

## 第四部分：固件格式与加载

**重要更正**：真实固件不是 `firmware/aml_bt_firmware.h` 中的 `AML_BT_FW_MAGIC 0x414D4C01` + segment 描述格式，也不是 `amlogic/aml_bt_w*.bin` 路径。

| 平台/接口 | 固件名（`request_firmware` 路径） | 头格式 | ROM/ICCM/DCCM |
|-----------|-----------------------------------|--------|---------------|
| W1 UART | `aml/w1_bt_fw_uart.bin` | 8B：`iccm_total=0x50000`, `dccm=0x10000` | ROM 256K, ICCM 64K, DCCM 64K |
| W1U UART/USB/SDIO | `aml/w1u_bt_fw_{uart,usb}.bin` | **12B**：`iccm_total=0x50000`, `add=0x3c00`, `dccm=0x10000` | ROM 256K, ICCM 64K, ADD 15K, DCCM 64K |
| W2 UART/USB/SDIO | `aml/w2_bt_fw_{uart,usb}.bin` | 8B：`iccm_total=0x80000`, `dccm=0x20000` | ROM 256K, ICCM 256K, DCCM 128K |
| W2L UART/USB/SDIO | `aml/w2l_bt_15p4_fw_{uart,usb}.bin` | 8B：`iccm_total=0x98000`, `dccm=0x20000` | ROM 384K, ICCM 224K, DCCM 128K |

- 下载地址：ICCM 目标 `BT_ICCM_AHB_BASE(0x00300000) + ROM_SIZE`，DCCM `0x00400000`；W1U SDIO ADD 目标 `0x00a12800`。
- 特殊判断：W1U 若 `dccm_size == 0x0cc0006f`（`W1U_ROM_START_CODE`），按 8 字节头兼容处理（把 `add_size` 当作 DCCM 大小），而非直接跳过全部下载；W1U SDIO 该值表示无 SRAM 补丁可跳过。
- UART TCI 下载地址使用逻辑基址 `ICCM_RAM_BASE=0x000000`、`DCCM_RAM_BASE=0xd00000`。
- 下载后寄存器配置（旧驱动）：
  - W1U USB：`REG_PMU_POWER_CFG`（清 `0xedffffff`，设 antenna<<28|sink<<25|can_switch_SBT<<21）、`RG_AON_A53`（清 `0xff7fffff`，system<<23）；
  - W2/W2L USB/SDIO：`REG_DF_A194` isolation、`REG_FW_MODE`（W2L/PCIe）、`REG_PMU_POWER_CFG`（清 `0xedffffff`）、`RG_AON_A53`（清 `0xff4f0000`/`0xffcf0000`，pin_mux<<20|factory<<21|system<<23 等，gain<<8|<<0）、`RG_AON_A59` fw_log（清 `0xfffffffc`）；最后 `REG_DEV_RESET=0`；
  - W1/W1U SDIO：`RG_AON_A53` system<<23；W1U 上电走 `config_bt_pmu_reg`。
- `firmware/aml_bt_firmware.c` 已改为真实裸头校验（不再使用虚构 magic/segment 格式），`aml_bt_get_firmware_name()` 返回 `aml/w*_bt_fw_uart.bin` 路径。
- 详细字段与各传输下载步骤见 [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)。

---

## 第五部分：平台层与硬件寄存器更正

- 真实芯片寄存器（通过传输层访问）：

| 寄存器 | 地址 | 作用 |
|--------|------|------|
| `RG_BT_PMU_A11` | `0xf0302c` | start_cpu_bnd/man；PMU FSM 锁死时用于触发 BND 解锁 |
| `RG_BT_PMU_A12` | `0xf03030` | rtc/osc/gated/bb_reset/iso/wake_int/start_cpu/ana_*/efuse 控制（bit6/7 bb_reset 手动脉冲用 0x40/0x80/0xc0） |
| `RG_BT_PMU_A13` | `0xf03034` | power_en 阈值/man |
| `RG_BT_PMU_A14` | `0xf03038` | bit0 work_flg, bit1 ana_xosc_msk, bit2 ana_dpll_msk, bit3 power_en_msk, bit4 aon_iso_en_msk；上电写 0x1f，下电写 0 |
| `RG_BT_PMU_A15` | `0xf0303c` | bit[3:0] PMU FSM 当前状态（0=PWR_OFF, 1=PWR_XOSC, 2=XOSC_WAIT, 3=XOSC_DPLL, 4=DPLL_WAIT, 5=DPLL_ACT, 6=ACT_MODE, 7=ACT_SLEEP, 8=SLEEP_MODE, 9=SLEEP_WAKE, a=WAKE_WAIT, b=WAKE_XOSC） |
| `RG_BT_PMU_A16` | `0xf03040` | power_cfg：bit0/1 唤醒控制（`wake_fw`: 清 bit0, 置 bit1）；bit30 禁止 FW 掉电；bit31 BT 已开机标志（WiFi 互检/共存：bit18 eSCO, bit19 slave, bit24 ACL, bit25 BLE, bit26 TDD）；亦是 `REG_PMU_POWER_CFG` |
| `RG_BT_PMU_A17` | `0xf03044` | pwr_off_sw[7:0]/hw[15:8]（上电 `0x700`、下电 `0x707` 等） |
| `RG_BT_PMU_A18` | `0xf03048` | iso_en_sw/hw（上电 `0x1700`、下电 `0x1787`） |
| `RG_BT_PMU_A19` | `0xf0304c` | ro_pwrup_ack |
| `RG_BT_PMU_A20` | `0xf03050` | rg_ram_pd_shutdown_sw（上电 0；`REG_RAM_PD_SHUTDWONW_SW` 同址） |
| `RG_BT_PMU_A22` | `0xf03058` | dev_reset_sw/hw；`REG_DEV_RESET` 同址：高 16 位写掩码、低 16 位值；bit0=PHY, bit1=MAC, bit2=CPU（`0x00070007` 全复位保持，`0x00040004` 仅 CPU 保持，`0` 释放启动；W2 `amlbt_sw_reset` 为 `((PHY\|CPU)<<16)\|(PHY\|CPU)`） |
| `REG_FW_MODE` | `0xf000e0` | bit[1:0] 固件模式（1=bt only, 2=15p4 only, 3=both） |
| `REG_DF_A194` | `0xf06308` | bit[1:0] isolation（W2/W2L） |
| `RG_AON_A15` | `0xf0003c` | W1 SDIO probe 清 bit30/31；suspend 置 bit31；resume 按唤醒源清除；remove 写 0 |
| `RG_AON_A16` | `0xf00040` | W2L shutdown 标志 bit28；WiFi 侧 shutdown 位 bit28 |
| `RG_AON_A17` | `0xf00044` | bit29 FW 唤醒完成（FW 清 0）；bit5 POWER 键、bit6 NETFLIX 键 |
| `RG_AON_A24` | `0xf00060` | W2/W2L：bit24 open/active，bit25 禁止 FW 睡眠，bit26 suspend，bit27 shutdown |
| `RG_AON_A52` | `0xf000d0` | W1U 的同类控制寄存器：bit24/25/26/27 语义同 A24 |
| `RG_AON_A53` | `0xf000d4` | bit0-7 BR gain，bit8-15 EDR gain，bit14 WiFi `prevent fw sleep`（WiFi 驱动），bit20 pin_mux，bit21 factory，bit23 system |
| `RG_AON_A55` | `0xf000dc` | W1U 旧注释代码中 bit29 等待 BT wake（未启用） |
| `RG_AON_A59` | `0xf000ec` | bit[1:0] fw_log 级别 |
| SDIO func1 `0x231` | - | `RG_BT_SDIO_PMU_HOST_REQ`：bit5 保活，bit0 请求有效，bit[4:1] 目标 PMU 状态（`PMU_PWR_OFF=0`, `PMU_SLEEP_MODE=8`） |
| `REG_FW_PC` | `0x200034` | FW PC 采样（右移 6 位），调试用 |

- `aml_bt_platform_get_config()` 读取 `IORESOURCE_MEM` 时只记录物理地址（`reg_base=NULL`）并打印警告，不进行 ioremap；`platform/aml_bt_w*.c` 中虚构的 `AML_W*_REG_*`/MMIO、IRQ、电源和 W2L HW 加速/DMA/cache 代码已移除，平台驱动仅管理可选 `bififo` 时钟；combo 芯片的 PMU/AON 应经传输层访问（usb/sdio/pci/uart）。
- W1/W1U SDIO 上电/下电完整时序（含 0x231 host_req、A12/A14/A15/A17/A18/A20/A22、FSM 等待与解锁）见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) 第 2/3 节。

---

## 第六部分：构建与集成

### 6.1 构建

```bash
make help            # 查看构建目标
make check_kernel    # 检查内核头文件（默认 ../linux-amlogic 或系统内核）
make modules         # 通过 Kbuild 编译所有 obj-m 模块
make modules_install
make clean
```

- CoreELEC 打包见 `package.mk`：`kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`；安装 `.ko` 到模块目录，固件（`aml_bt.conf`、`w*_bt_fw_*.bin`、`w1_wifi_fw.bin`、`btd`、`btiw`）到 `/lib/firmware/aml`。W1 WiFi 同时由 `wifi/w1/vmac` 构建 `aml_sdio.ko`、由 `wifi/w1/mac80211` 构建 `aml_w1_mac80211.ko`。
- 注意：顶层 `Makefile` 的 `MODULES` 仅列 `aml_bt_core.ko`，实际构建依赖 `Kbuild` 中逐个 `obj-m` 定义。

### 6.2 安装与加载

```bash
# 固件路径
/lib/firmware/aml/{aml_bt.conf,w1_bt_fw_uart.bin,w1u_bt_fw_uart.bin,w1u_bt_fw_usb.bin,w2_bt_fw_uart.bin,w2_bt_fw_usb.bin,w2l_bt_15p4_fw_uart.bin,w2l_bt_15p4_fw_usb.bin,w1_wifi_fw.bin}

# 加载（按传输选择）
insmod core/aml_bt_core.ko           # 及其依赖模块（hci/data/dt/pm/platform/firmware）
insmod transport/usb/aml_bt_usb.ko   # 或 sdio/uart/pci
```

模块加载顺序需满足符号依赖（`depmod`/`modprobe` 或 `insmod` 顺序：core、platform、firmware、hci/data/dt/pm，最后 transport）。

---

## 第七部分：测试计划

- 详细命令与预期见 [TESTING.md](./TESTING.md)、问题排查见 [TROUBLESHOOTING.md](./TROUBLESHOOTING.md)。
- 关键验证点：
  1. 编译：`make modules` 0 警告；
  2. 枚举：`lsmod`、`dmesg`、`hciconfig -a`（USB 走驱动内 HCI+SRAM rings；SDIO 与 PCIe 走 UART HCI）；
  3. 固件下载日志：`request_firmware`、固件尺寸/头部解析、下载地址/长度、CPU 启动；
  4. USB ring 调试：`RX ring offsets: type r=... w=...`（应为 0..size-1 偏移；SDIO/PCIe HCI 走 UART，不使用 SDIO/PCIe HCI ring）；
  5. 功能：`hciconfig hci0 up`、`hcitool scan`、配对/连接、A2DP、SCO（需先补 SCO TX）、长稳；
  6. W1 WiFi：`iw dev`/`iw phy`、STA 2.4/5 GHz HT/VHT80、硬件 CAM/WPA2-CCMP、AP/P2P、A-MPDU、SFTP 持续传输；`w1_health=1` 检查 TX inflight/固件完成计数；
  7. PM：suspend/resume、WiFi 共存挂起握手（8s 等待）、GPIO 唤醒/按键上报。

---

## 第八部分：设备树示例（现代）

```dts
bluetooth: bt@0 {
    compatible = "aml,w2-bt";          /* 或 aml,w1-bt / aml,w1u-bt / aml,w2l-bt */
    aml,platform = "w2";               /* w1 / w1u / w2 / w2l */
    aml,firmware = "aml/w2_bt_fw_usb.bin";
    aml,clk-rate = <24000000>;

    interrupt-parent = <&gic>;
    interrupts = <0 234 IRQ_TYPE_LEVEL_HIGH>;

    clocks = <&clk CLKID_AML_BT>;
    clock-names = "core";

    reset-gpios = <&gpio GPIOX_10 GPIO_ACTIVE_LOW>;
    enable-gpios = <&gpio GPIOX_11 GPIO_ACTIVE_HIGH>;
    btwakeup-gpios = <&gpio GPIOX_12 GPIO_ACTIVE_LOW>;
    hostwake-gpios = <&gpio GPIOX_13 GPIO_ACTIVE_LOW>;

    status = "okay";
};
```

- 旧驱动 DTS 使用节点名 `aml_bt` + `btwakeup-gpios`，且不带 `aml,platform`；如需兼容旧 DTB，可在驱动增加对 `"amlogic,aml-bt"`/`"amlogic, aml-bt"` 的 fallback。
- USB/SDIO 设备由总线 ID 匹配，无需 DT 节点；`aml,firmware` 可按传输覆盖默认固件名。

---

## 附录：实际文件清单

```
aml_bt_modern/
├── Makefile / Kbuild
├── README.md
├── core/
│   ├── aml_bt.h, aml_bt_core.c
│   ├── aml_bt_hci.c/.h
│   ├── aml_bt_data.c/.h
│   ├── aml_bt_pm.c/.h
│   └── aml_bt_dt.c/.h
├── transport/
│   ├── usb/aml_bt_usb.c
│   ├── sdio/aml_bt_sdio.c
│   ├── uart/aml_bt_uart.c/.h
│   └── pci/aml_bt_pcie.c
├── platform/
│   ├── aml_bt_platform.c/.h
│   ├── aml_bt_w1.c
│   ├── aml_bt_w2.c
│   └── aml_bt_w2l.c
├── firmware/
│   ├── aml_bt_firmware.c/.h
│   ├── aml_bt.conf
│   ├── w1_bt_fw_uart.bin, w1u_bt_fw_uart.bin, w1u_bt_fw_usb.bin
│   ├── w2_bt_fw_uart.bin, w2_bt_fw_usb.bin
│   ├── w2l_bt_15p4_fw_uart.bin, w2l_bt_15p4_fw_usb.bin
│   ├── w1_wifi_fw.bin
│   └── btd, btiw
├── wifi/w1/（aml_sdio.ko + aml_w1_mac80211.ko）
├── docs/zh_CN/（中文文档：核心文档 + LEGACY_* 参考文档 + WiFi/固件分析文档）
└── docs/en/（`docs/zh_CN/` 的英文对应文档）
```

---

**最后更新**: 2026-12-20（对齐当前生命周期/PM/平台层/W1 WiFi 状态；W1 蓝牙与 W1 WiFi 均已实机验证）
