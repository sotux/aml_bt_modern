# 旧驱动 → `aml_bt_modern` 映射与差异/坑点清单

本文档把前几份旧驱动分析文档中的关键实现，对应到 `aml_bt_modern` 现有代码位置，并列出已发现的明显差异与风险点，供修复新驱动时参考。

---

## 1. 模块映射

| 旧驱动实现 | `aml_bt_modern` 对应位置 | 说明 |
|-----------|--------------------------|------|
| `w1u/common.h` 的 HCI 常量/FIFO/IOCTL | `core/aml_bt.h`、`core/aml_bt_data.h`、`transport/*` | 现代头文件中许多寄存器/FIFO 常量尚未与旧驱动完全对齐（见下文） |
| `amlbt_hci_dev_init/open/close/flush/send` | `core/aml_bt_core.c`、`core/aml_bt_hci.c` | 现代拆分为 core + hci 命令队列模块；需确认 FIFO/轮询数据面与 hci_send 的衔接 |
| `amlbt_process_evt/data_to_skb` + `amlbt_hci_receive` | `transport/usb/aml_bt_usb.c` (`deliver_event/acl/sco/15p4`)、`transport/sdio/aml_bt_sdio.c`、`core/aml_bt_data.c` | 现代 USB/SDIO 各自在 poll_work 中组装 skb |
| `amlbt_res_init/deinit`、FIFO 读写指针 | `transport/usb/aml_bt_usb.c` (`open/close`、`poll_work`)、`transport/sdio/aml_bt_sdio.c` | 需要按旧驱动固定 SRAM 地址与控制位校验 |
| `amlbt_load_conf` | `core/aml_bt_core.c: aml_bt_load_config()` | 旧配置键名/位域需完全一致 |
| `amlbt_load_firmware/download_firmware` | `firmware/aml_bt_firmware.c`（新格式！）、`transport/usb/aml_bt_usb.c: aml_bt_usb_load_firmware()`、`transport/sdio/aml_bt_sdio.c: aml_bt_sdio_load_firmware()`、`transport/uart/aml_bt_uart.c: aml_bt_uart_download_fw()` | 见下文固件格式与下载差异 |
| `config_bt_pmu_reg()`（W1/W1U SDIO 上电/下电） | `transport/sdio/aml_bt_sdio.c: aml_bt_sdio_w1_power_on()` | 已移植上电序列（含 AON_A15 清理、host_req 保活、A14/A17/A20/A18/A22/A12、FSM 等待），但没有下电序列 `power_off` |
| `amlbt_sw_reset()` | `transport/usb/aml_bt_usb.c: load_firmware()` 中 `0xf03058` 写入 | W1U/W2/W2L 复位值略有不同（W2 USB 仅 PHY|CPU） |
| `amlbt_aon_addr_bit_set/clr/get`、`powersave_clear`、`wake_fw`、suspend/resume | `core/aml_bt_pm.c`、`platform/aml_bt_w1/w2/w2l.c`、`transport/sdio/...` | 现代 platform 层使用自造的 `AML_W1_REG_POWER_CTRL` 等 MMIO 寄存器模型，与真实 Amlogic PMU/AON 寄存器不一致（见下文） |
| `rc_list.c`（RC 列表、wakeup source） | 暂无直接对应（`core/aml_bt_core.c` 有配置/manfdata 解析） | 需要补充 sysfs 接口、固件共享区写入与 wakeup source 管理 |
| `aml_hciattach`（UART 下载 + 参数） | `transport/uart/aml_bt_uart.c` | 现代已内嵌到内核（kernel tty ldisc + hci_dev），但流程不完整（见下文） |
| `aml_multibt.c`（自动识别/加载模块） | 无（由 DT/设备驱动 probe 自动匹配） | 现代驱动依赖 DT/设备 ID，不再需要用户态 insmod 流程 |
| `coex_driver`（AML HCI UART 协议、15.4/Thread/Zigbee/btlog） | `transport/uart/aml_bt_uart.c`、`core/aml_bt_data.*` | 现代 UART 仅处理 H4 HCI；15.4/coex 分流/字符设备/btlog 未见对应实现 |
| `aml_bt_rf.txt`/`aml_bt.conf`/manfdata | `core/aml_bt_core.c` 解析 | 现代解析器应覆盖所有键与 W1UManfData/APCF_config_manf_data |
| W2 USB `w2_auc_cmd_rxrd_set`、CBW resv 内联数据、BT_INTR_TRANS_FLAG | `transport/usb/aml_bt_usb.c` | 现代 CBW 结构/命令流程较简化，缺少这些协议细节（需确认是否影响固件） |

---

## 2. 关键不一致与高风险点

### 2.1 固件格式（最重要）

- **真实固件格式**（旧驱动/实际 bin）：无 magic，裸 u32 头：
  - W1/W2/W2L：8 字节头 `[iccm_total(含ROM), dccm_size]` + ROM + ICCM + DCCM；
    - W1：`iccm_total=0x50000`，ROM=0x40000，ICCM=0x10000，DCCM=0x10000；文件 393224 字节；
    - W2：`iccm_total=0x80000`，ROM=0x40000，ICCM=0x40000，DCCM=0x20000；文件 655368 字节；
    - W2L：`iccm_total=0x98000`，ROM=0x60000(384K)，ICCM=0x38000，DCCM=0x20000；文件 753672 字节。
  - W1U：**12 字节头** `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]` + ROM 0x40000 + ICCM 0x10000 + ADD 0x3c00 + DCCM 0x10000；文件 408588 字节。
- `firmware/aml_bt_firmware.h` 中定义的 `struct aml_bt_firmware_header { magic=0x414D4C01; ... segment_count; checksum }` 以及固件路径 `amlogic/aml_bt_{w1,w2,w2l}.bin` **与实际 Amlogic 固件完全不符**。当前 `aml_bt_usb/sdio/uart` 虽绕过了该格式自行解析，但 `aml_bt_load_firmware_image()` / 校验逻辑无法用于真实固件，需要改为解析真实裸头（或同时兼容）。
- 现代 `aml_bt_uart_download_fw()` 仅按 8 字节头 + 256K ROM 解析：W1U（12 字节头+ADD 区）和 W2L（384K ROM）会解析错误；也未处理 W1U 特殊 `0x0cc0006f` 判断和 `/dev/stpbt` 触发。
- 现代 USB `aml_bt_usb_load_firmware()`：
  - W1U 读取 `dccm_size` 自偏移 4（实际是 add_size），并用 `dccm = fw->data + iccm_total + 8`、`dccm_len = 64K`，遗漏 4 字节头偏移差异和 ADD 区（旧 W1U USB 驱动本身也存在 +8 偏移问题，但至少使用固定 0x10000 长度；需按 12 字节头修正）；
  - 未设置 `REG_PMU_POWER_CFG` 的 antenna/sink（反而写 0，会用 0 覆盖并清空 RF/sink 配置位！）；
  - 未配置 `RG_AON_A53`(digit gain/system 等)、`RG_AON_A59`(fw_log)、`REG_FW_MODE`/`REG_DF_A194`(W2系列)；
  - `REG_RAM_PD_SHUTDWONW_SW` 写在下载之后而不是下载前；
  - 未对 W2/W2L 做下载回读校验；
  - W1U 下载状态轮询超时 300ms（旧驱动无限等待 FW 清 bit0；300ms 可能过短）。
- 现代 SDIO `aml_bt_sdio_load_firmware()` 已兼容 12 字节头/ADD，但仍缺少：
  - `REG_DF_A194` isolation、`REG_FW_MODE`（W2L）、`RG_AON_A53` 的 gain/pin_mux/factory 位、`RG_AON_A59` fw_log 设置；
  - `AML_BT_REG_PMU_POWER_CFG` 的 antenna/sink 实际写入（当前代码读出再原样写回）；
  - W1U `add_size` 下载时的源缓冲（它下载 ADD 但随后 W1U 跳过 ICCM/DCCM —— 与旧 SDIO 一致，但旧代码还会写 `0x8150` 配置，现代已调用 `write_map_word(0x8150)`，需验证）；
  - W2/W2L 上电 PMU handshake（旧 W1 的 `config_bt_pmu_reg` 只移植到 W1；W2/W2L 的 BT 上电依赖 WiFi/外部，需确认是否需要 `AON_A24` powersave/wake 位）。

### 2.2 上电/PMU 模型

- 现代 `platform/aml_bt_w1.c`、`aml_bt_w2.c`、`aml_bt_w2l.c` 使用 `AML_W1_REG_POWER_CTRL`、`AML_W1_REG_IRQ_STATUS` 等通用 MMIO 寄存器模型（`platform_get_resource(IORESOURCE_MEM)`），这与旧驱动的芯片 PMU/AON/SDIO 寄存器（`0xf03000`/`0xf00000` 域，通过 USB CBW 或 SDIO 访问）**完全不同**。对 combo 芯片，这些 platform 驱动不应直接 ioremap 0xf03000（该域属于芯片内部 AHB 地址空间，仅能通过 SDIO/USB/PCIe 命令访问），否则 probe 要么拿不到资源，要么读写错误地址。
- 旧驱动的真正电源控制路径：
  - W1/W1U SDIO：SDIO func1 `0x231` host_req + func5 访问 PMU A11-A22/AON 寄存器（现代 SDIO 已部分移植 W1 上电，但缺少下电、WiFi 唤醒握手 `w1_host_wake_w1_req`、`A15` 清理时机/全寄存器回读）；
  - W1U USB：通过 USB CBW 写 `0xf03058`（reset）、`0xf03050`、`0xf03040` 等；
  - W2/W2L USB/SDIO/PCIe：同上，经 CBW/SDIO/PCIe 访问，使用 `AON_A24` 而非 `A52`；
  - W2L shutdown 使用 `AON_A16 bit28`。
- 现代 `core/aml_bt_pm.c` 只维护抽象状态机/定时器，没有和真实的 AON/PMU 寄存器交互（需补充到平台或传输层）。
- 旧驱动 `config_bt_pmu_reg()` 的精确时序见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) 第 2/3 节；现代 W1 上电已接近移植但注意：
  - 旧版在置 `A14=0x1f` 前会先读多个寄存器备份（仅日志用途）；
  - 旧版上电前会 `w1_set_wifi_bt_sdio_driver_bit`、等待 WiFi probe、检查 `w1_wifi_in_insmod`、`w1_host_wake_w1_req()`；
  - PMU FSM 等待在旧版无超时，现代已加 200×5ms 超时（改进）但需确保足够（旧驱动未设限，实际初始化可能较慢）。

### 2.3 传输层

- **USB**：
  - 现代 `transport/usb/aml_bt_usb.c` 已实现 CBW (`sig=0x43425355`, `tag=0x5da729a0`) 与 W1U/W2 SRAM FIFO 地址，但 `aml_bt_usb_bulk_command()` 对 `ep` 的选择、W2 的 `BT_INTR_TRANS_FLAG=0xc6a780c2`、`w2_auc_cmd_rxrd_set`、CBW 内联数据、以及 WiFi 公共驱动的 `g_auc_hif_ops` 共享访问（当前现代驱动自行 usb_bulk_msg，若 WiFi 驱动也在访问同一 USB 接口必须互斥/协调）均未体现。
  - 现代 USB probe 使用自己的 `usb_driver` 绑定 VID/PID；旧架构中 USB 接口属于 WiFi 公共驱动（`w1u_comm`/`w2_comm`），BT 通过其导出的 `g_udev`/ops 访问。若现代驱动单独绑定，可能与 WiFi 驱动冲突（同一 interface 只能一个驱动）或需要独立接口/多接口复合设备支持，需确认硬件 USB 描述符。
  - 现代 poll_work 中：
    - **指针语义（已核对旧驱动）**：固件指针寄存器保存的是环内偏移（0..size-1）。旧驱动 `gdsl_fifo_init()` 将 `r/w` 初始化为 0，`gdsl_fifo_get_data()/copy_data()` 用 `base_addr + offset` 访问，并用 `& 0xff`/`& 0x1fff` 掩码写回。
    - 现代 USB `aml_bt_usb_open()` 读到 `r==0` 时把 `rx_type_r/rx_event_r/rx_data_r` 改成 SRAM 绝对基址（`rx_event_base` 等），但 `meta+32/+36/+16` 读到的 type_w/event_w/data_w 仍是（或可能是）固件写入的偏移；`aml_bt_usb_ring_diff()` 直接做差会导致下溢/错位。需像现代 SDIO 一样统一使用环内偏移并在 `ring_next` 中使用 `base=0`，或在读写时统一加上 base 归一化。
    - 现代 `read_pointers` 写回到 `rx_event_base`（16 字节），与旧驱动一致。
    - 旧驱动正常 8ms/sink 1ms 且根据 sink_mode 动态调整；现代已在第三轮实现 `meta+20` 解析与动态 poll（`poll_ms` 可覆盖）。
    - 现代 type_ring 使用 `(type_off + i) & (size-1)` 假定 size 为 2 的幂（256 可以，但通用性需用模运算）。
    - 现代 ACL record 解析假定 record header 为 8 字节、handle 在 +4、len 在 +6；旧驱动 W1U/W2 的数据格式需对照（旧 `gdsl_read_data`/`process_data_to_skb` 解析为 4 字节对齐，头部布局可能不同），需要实测确认。
    - W2L 15.4 已在第三轮实现 RX/TX FIFO 与 coex 分流（见第 5 节）。
    - 现代 WD TX 命令/ACL 队列：检查是否实现了旧驱动 8 个 TX 队列 + prio/status 三元组更新（`aml_bt_usb_tx_work`/`send_hci_cmd` 需核对）；W1U 的 CMD FIFO 读/写指针地址应为 `0x93b060/0x93b064`（现代 open 正确使用）但 `AML_BT_W1_CMD_BASE=0x93c260` 与 2024 版 0x93c000 不同，应使用旧 `w1u_usb_bt.c` 的 0x93c260。
    - 现代 USB `open()` 中直接读取 meta 并在 load_firmware 后立即访问 SRAM，旧驱动还需要 `DRIVER_FW_STATUS (0x93d7fc/0x5101fc)` 的 INIT_FLAG 握手与 TX 队列初始化（写 128 字节队列状态区）。

- **SDIO**：
  - 现代 `transport/sdio/aml_bt_sdio.c` 已实现 func5(bt)/func1(map)/func2(sram) 选择、17 位窗口（`addr & 0x1ffff`）、misc_ctrl、以及 W1 上电序列，但需核对：
    - SDIO func 映射：W1/W1U `bt_func=5`, `map_func=1`, `sram_func=2`；W2/W2L 旧 `w2_sdio.c` 使用 func7 访问 BT 寄存器/SRAM，func2 random RAM 下载，现代 `aml_bt_sdio_probe` 中过滤 `func->num != 5 && !=7`，并对 W1/W1U/W2/W2L 的 func 分配需完整对齐（见 [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md)）；
    - `RG_SDIO_IF_MISC_CTRL` 地址/位号：W1 旧 `w1_sdio.h` 中 `WIFI_SDIO_IF + 0x80`，具体基址需从 `wifi_sdio_if_addr.h`/`w1_sdio.h` 确认；现代代码写死 `misc_ctrl_reg = 0x5080`（位于 BT AHB 空间还是 SDIO func1 寄存器空间？需确认）。旧 W1 代码通过 `hi_read_reg32/write_reg32`（func1）访问 `RG_SDIO_IF_MISC_CTRL`，bit23；W2 通过 self_define 域（func1）访问 `RG_SDIO_IF_MISC_CTRL`（`WIFI_SDIO_IF+0x80`），bit25，并写 `RG_SCFG_FUNC7_BADDR_A`。
    - 旧 W1U SDIO 不下载 ICCM/DCCM（仅 ADD patch）——现代已遵循；旧 W2/W2L SDIO 下载 ICCM/DCCM 并**回读 memcmp 校验**，现代 `aml_bt_sdio_download_block` 是否校验需确认；
    - W2/W2L 的 `hi_random_ram_write/read`（func2）与 W1 的 func5 写方式不同；现代对 W1U/W2 可能混用 func5/2；
    - 现代 SDIO 没有 SDIO suspend/resume 的 `AON_A24/A52 bit25/26` 握手（`aml_bt_pm.c` 抽象状态未写寄存器），也没有 GPIO 唤醒后清 `RG_AON_A17 bit5/6` 上报 input 事件的实现（现代 `core/aml_bt_dt.c` 有 wake work，但只做唤醒，不读 A17 按键）。
    - W1U/W2 SDIO 的 `hci_via_uart=true` 只在 W1 分支设置；W2/W2L SDIO 旧驱动同样不承载 HCI（HCI 走 UART/coex），需确认现代是否对 W2/W2L SDIO 也启动 UART HCI 传输，而非尝试通过 SDIO 注册 HCI。
  - 现代 SDIO probe 的 W2/W2L 分支未调用 PMU 上电/`config_bt_pmu_reg`（旧 W1 由 `sdio_driver_bt` 负责，W2/W2L 可能由 WiFi 驱动上电），需确认上电责任。

- **UART**：
  - 现代 `transport/uart/aml_bt_uart.c` 已移植 TCI 0xfef0-0xfef3、波特率 115200→4M、下载、启动 CPU、BDADDR、HCI reset，但：
    - 固件名固定 `aml/w1_bt_fw_uart.bin`（应跟随平台：W1U `w1u_bt_fw_uart.bin`、W2 `w2_bt_fw_uart.bin`、W2L `w2l_bt_15p4_fw_uart.bin`）；
    - 固件头解析固定 8 字节/256K ROM，不支持 W1U 12 字节头/add 区、W2L 384K ROM；W1U 还需打开 `/dev/stpbt`（SDIO 侧补丁）或由 SDIO 驱动提前完成；
    - 缺少 `aml_set_wakeup_para`（ManfData/W1UManfData/APCF 通过 0xfc22 写入）；
    - 缺少 `hw_config_set_rf_params`（`aml_bt_rf.txt`/`a2dp_mode_cfg.txt` 及对应厂商命令）；
    - 已修正 `aml_bt_uart_update_baudrate()`：下载前写 `0xa70014=0x01000000`（bit24 置位，与旧 `aml_tci_write_reg` 字节 `00 00 00 01` 一致）而非错误的 `0x01`；下载后 `aml_disable_event` 写 `0xa70014=0` 清除 bit24；
    - `aml_bt_uart_set_rf_params()` 直接覆盖 `0xf03040` 整个寄存器（旧代码也是写 `reg_data` 到 0xf03040，但 `aml_get_config_params` 可能包含更多位；旧 W1U USB 用掩码 `0xedffffff` 修改）。需确认位定义（antenna<<28, sink<<25 是 W2/W2L，W1U 还有 can_switch_SBT 等）。
    - `aml_bt_uart_set_bdaddr()` 已实现 W1 eFuse BT MAC 读取：优先使用 `aml_bt_sdio_w1_read_efuse_mac()` 从 eFuse word2[31:16]+word3 取得地址，其次读取 `/etc/bluetooth/aml/bt_addr` / CoreELEC `/storage/.config/bt_addr`，无有效地址时生成 22:22 前缀随机地址并持久化到可写路径，最后写 `HCI_VSC_WRITE_BD_ADDR`；
    - 缺少 15.4 / HCI_UART_LL / coex 分流与字符设备（`/dev/aml_thread`, `/dev/aml_zigbee`, `/dev/bt_logctrl`）；
    - 现代 ldisc 直接自己写 tty 和注册 hci_dev，不经过内核 `hci_uart` 框架（旧架构用 hci_uart + proto "AML"）；需确认 tty 速率设置/流控（CRTSCTS）与 `TCSETS` 调用正确（`aml_bt_uart_set_termios` 中 baud 参数需正确编码）。

- **PCIe**：
  - 现代 `transport/pci/aml_bt_pcie.c` 需对照旧 `w2_pcie_bt.c`：AON 地址域映射、`w2_aml_pci_read_for_bt/write_for_bt` 的 `AML_ADDR_CPU/AON` 分域、逐字写 ICCM/DCCM 并回读校验、以及 reset/configure 序列（现代文件约 455 行，未见完整固件下载时序，需核对）。

### 2.4 HCI / 数据面 / 配置

- 现代 `core/aml_bt_data.c` 实现了通道管理与 ACL/SCO 发送/接收抽象，但需与真实 SRAM FIFO 的记录格式对接（旧 W1U/W2/W2L 的 type/event/data FIFO、index FIFO、4 字节对齐记录头）。
- 现代 `core/aml_bt_hci.c` 实现了命令队列/超时管理（最多 10 条），旧驱动没有独立命令队列（直接 FIFO 写）。新命令队列需确保不重复发送或与固件流控一致（旧驱动由固件 TX queue/status 管理 ACL，不管理 HCI cmd 的完成事件匹配；BlueZ 自己管理 cmd 超时）。
- 现代 `core/aml_bt_core.c` 配置解析 `aml_bt_parse_config_line()` 需覆盖旧配置所有键及 `ManfData`/`W1UManfData`/`APCF_config_manf_data`，检查默认 `system`（W2 SDIO 默认 1、其它 0）等差异。
- 现代 `core/aml_bt_dt.c`：DT 使用 `aml_bt_wake_work` + `aml_bt_wakeup_isr`（下降沿），但：
  - 旧驱动唤醒后读取 `RG_AON_A17` bit5/6 上报 `KEY_POWER`/`KEY_NETFLIX`（input 设备 `input_btrcu`）；现代已在第三轮实现按键读取/input 注册（见第 5 节）；
  - 旧驱动 DT 节点名 `aml_bt` + 属性 `btwakeup-gpios`，现代 `aml_bt_get_platform_type()` 的 compatible 表需包含实际 DTS 使用的 compatible（见旧 DTS/`DEVICE_TREE_*` 文档）。
- 现代 `core/aml_bt_pm.c` 没有实现旧驱动的 AON/PMU 低功耗标志与握手（`AON_A24/A52 bit24-27`、`AON_A17 bit29`、`RG_BT_PMU_A15/16` sleep/wake、`bus_suspend_cnt`、WiFi 8s 等待 handshake），需要补齐到各传输/芯片平台实现中。
- 现代代码没有 RC 列表 sysfs（`rc_list.c`）、manfdata 写固件共享内存（`FIFO_FW_MANFDATA_ADDR`/`FIFO_FW_MAC_ADDR`）以及 `dev_attr` 交互；BlueZ 侧可能依赖 `bt_addr`/配置。
- 现代代码未见 `DRIVER_FW_STATUS` 的 INIT_FLAG 握手和 8 TX 队列初始化写入（需对照 `amlbt_res_init` 补齐）。

### 2.5 平台/驱动模型

- 旧驱动 Model：**WiFi 公共驱动拥有总线，BT 驱动是平台驱动**，通过导出的全局 ops（`g_w1_hif_ops`/`w2_g_hif_sdio_ops`/`g_auc_hif_ops`）访问；`amlbt_if_type` 选择芯片/接口。
- 现代 Model：BT 自己注册 `platform_driver`/`usb_driver`/`sdio_driver`/`pci_driver`，各自直接访问总线/MMIO/DMA。对于 combo 芯片：
  - 若 WiFi 与 BT 在同一 USB 接口/SDIO 卡上，现代驱动需避免与 WiFi 驱动争抢设备；可能需要绑定到同一多功接口、使用共享总线层或 DT 指定的子功能；
  - SDIO 上现代驱动直接注册 sdio_driver 并 `sdio_claim_irq`，与 WiFi 驱动可能冲突（同一 SDIO card 的不同 function 由同一个 card 驱动管理；内核允许多个 function 驱动，但共享 clock/power 需协调，且 `sdio_func` 的 func1/2/5 可能被 WiFi 驱动占用，不能重复 `sdio_enable_func`）。
  - 旧驱动的 WiFi/BT 电源协同标志（`bus_suspend_cnt`、`wifi_enable`、`g_sdio_wifi_bt_alive`、`AON` 位）需要在现代模型中重新建立。
  - 现代 platform/w1/w2/w2l 的 MMIO 自创寄存器映射应删除或改为真实通过传输层访问芯片寄存器。

---

## 3. 建议补齐顺序（结合旧驱动文档）

1. **固件格式解析统一**：实现真实裸头解析（W1/W2/W2L 8 字节，W1U 12 字节，含 ROM 偏移/ADD 区/特殊 `0x0cc0006f`），替换 `firmware/aml_bt_firmware.h` 的虚构 magic 格式或加兼容分支。
2. **传输层 FIFO/协议对齐**：
   - USB：按旧 `amlbt_res_init` 完整写初始 FIFO 指针/8 TX 队列/DRIVER_FW_STATUS 位；实现 CMD FIFO 与 ACL TX 队列（prio/index/status）及读指针回写；校验 RX 指针/记录格式；补齐 W2 的 CBW 细节与 WiFi 共享接口协调。
   - SDIO：补齐 W2/W2L func7 + func2 路径、下载回读校验、misc_ctrl/base 地址设置、PMU 上电/下电、AON 低功耗位。
   - UART：按平台选 fw、统一头解析、补 APCF/wakeup/RF 参数、/dev/stpbt 触发、15.4/coex 支持（EFUSE/MAC 持久化已完成）。
   - PCIe：补全固件下载与寄存器配置。
3. **上电/PMU 时序**：把旧 `config_bt_pmu_reg`（上电+下电）以及各平台 `AON_A24/A52`/`A17`/`A16`/`PMU_A15/16` 序列落到平台/传输层；去掉虚构 MMIO 寄存器。
4. **HCI 数据面**：完成 event/ACL/SCO/15.4 skb 组装、TX 队列与流控、驱动状态恢复/重下、SCO 支持。
5. **PM 与共存**：补 suspend/resume/shutdown 的 AON 位与 WiFi 握手、GPIO 唤醒/按键上报、RC 列表/wakeup source、sysfs 接口。
6. **配置兼容**：确保 `aml_bt.conf` 所有键与掩码与旧驱动一致（尤其 `REG_PMU_POWER_CFG` 的 `0xedffffff` 掩码、`RG_AON_A53` 各平台掩码、`RG_AON_A59`、`REG_DF_A194`）。

---

## 4. 第二轮修复状态（2026-12-17）

已落地：
- 固件裸头解析统一到 `firmware/aml_bt_firmware.*` 及 USB/SDIO/UART/PCIe，移除虚构 magic/segment 依赖。
- UART 修复 `tty->receive_room == 0`（由 `tty_set_ldisc()` 造成）导致 TCI 0xfef2 及后续命令超时的根因；按平台选固件、解析 W1U 12 字节头/ADD 与 0x0cc0006f 兼容、补齐 0xFC22 wakeup/ManfData 与流控时序。
- SDIO：W1 上电/下电；W1U SDIO 仅下载 ADD patch 后走 UART HCI；W2/W2L 的 `REG_DF_A194`/`REG_FW_MODE`/`REG_PMU_POWER_CFG`/`RG_AON_A53`/`RG_AON_A59` 配置和 AON 低功耗标志。
- USB：ring 偏移语义、W1U 12 字节头/ADD、复位保持/下载后配置/回读校验、INIT_FLAG 与 TX 队列初始化、W2L 15.4 TX 基址。
- PCIe：下载后配置、FIFO/TX 初始化、RX ring 偏移解析与读指针回写。
- 配置解析：修正 `APCF_config_manf_data` 误覆盖 `Manfcnt` 的问题，补充 `W1UManfData` 行数记录。

仍未完成：系统 suspend/resume 与 WiFi `bus_suspend_cnt` 握手、GPIO 按键上报、UART 15.4/coex 字符设备、USB W2 私有 CBW 细节与 W2L 15.4 RX、平台层虚构 MMIO 清理、PCIe BAR 映射实机验证。


## 5. 第三轮修复状态（2026-12-17）

已落地：
- 核心：`struct aml_bt_dev` 增加真实寄存器/共享内存与 transport PM 回调；`core/aml_bt_dt.c` 实现 `input_btrcu`（`KEY_POWER`/`KEY_NETFLIX=468`）与 `RG_AON_A17` 按键处理、旧 `aml_bt` 节点 `btwakeup-gpios` 兼容；`core/aml_bt_pm.c` 挂接 transport suspend/resume；`core/aml_bt_core.c` 统一提供 `/dev/aml_thread`、`/dev/aml_zigbee` 与 `aml_rclist`/`bt_logctrl` sysfs（RC list W1U `0x93bba0`、W2/W2L `0x514940`）。
- SDIO：`.drv.pm = &aml_bt_pm_ops`；W1U A52 bit26；W2/W2L 弱引用 `w2_g_wifi_pm` 的 `bus_suspend_cnt` 握手与 A24/A17/PMU resume 序列；W2L A16 bit28 清理；W2L 15.4 RX/TX FIFO（修正 TX 基址 `0x703000`）。
- UART：`HCI_15P4_PKT` 4 字节头解析与 coex 分流；`APCF_config_manf_data` 真正下发；W1U `/dev/stpbt` 触发；字符设备发送经 `send_15p4` 进入 UART TX 队列。
- USB：可选的 CBW reserved inline 数据（`cbw_inline=1`）；`sink_mode` 动态 poll（8ms/1ms，`poll_ms` 覆盖）；W2L 15.4 RX/TX FIFO；USB PM 回调及 TX 满队修复。
- PCIe：真实寄存器/共享内存回调与 PM；平台层 `aml_bt_w*.c` 移除虚构 MMIO 寄存器操作。

仍需硬件/组合栈验证：
- W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` 属于 WiFi 公共驱动的 CBW 携带协议，BT 侧未强制启用；`cbw_inline` 默认关闭。
- `w2_g_wifi_pm` 弱符号在 WiFi 驱动未加载时为空（跳过握手并告警）。
- W2L 15.4 FIFO 记录对齐/流控、PCIe BAR 与旧 WiFi 驱动协同、各平台真实 suspend/resume 均需实机确认。
