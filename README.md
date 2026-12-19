# AML Bluetooth Modern Driver - 项目说明

## 概述

面向 Linux 5.15+ 内核的 Amlogic 蓝牙驱动重构项目，目标是用现代内核驱动模型（platform/usb/sdio/pci driver、标准 HCI core、dev_pm_ops、设备树）替代旧版 `aml_bt` 驱动，同时保持与现有 Amlogic 固件、`aml_bt.conf` 配置和硬件协议的兼容。

> 重要：本文档已按旧驱动源码（`aml_bt/`、`w1-aml/`、`w2-aml/`）核对并修正（2026-12-18 第四轮）。**目前只有 W1（SDIO+UART）经过实机验证，其余平台仅完成源码审计与编译验证。**硬件寄存器、FIFO 布局、固件格式和上电时序请以 `docs/LEGACY_*.md` 为准。

### 支持的平台与传输

| 芯片 | 传输 | 说明 |
|------|------|------|
| W1 | SDIO + UART | SDIO func1/5 负责 BT PMU 上下电/低功耗；HCI 走 `ttyS1`（H4，115200→4M）；已实机验证 |
| W1U | USB / SDIO(+UART) / UART | USB 使用 CBW + 共享 SRAM rings；SDIO 只负责 ADD patch（经 UART `uart_prepare` 回调触发），HCI 走 UART |
| W2 | USB / SDIO(+UART) / PCIe(+UART) / UART | USB 使用 CBW + 共享 SRAM rings；SDIO/PCIe 只做侧带，HCI 走 UART |
| W2L | USB / SDIO(+UART) / UART | 在 W2 基础上 USB 支持 15.4 专用 FIFO（`0x702000/0x703000`）；SDIO 只做侧带，HCI 走 UART；384K ROM |

### 当前状态

- 代码结构：core / transport / platform / firmware / wifi / docs 已建立，`Kbuild` 将各源文件编译为独立模块（总源码约 10k 行 C/H）。
- 已完成的关键对齐：
  - 固件解析为真实裸头（W1/W2/W2L 8 字节；W1U 12 字节+ADD；W2L ROM 384K），固件名按平台完整选择；
  - 传输架构：**只有 USB 使用内核 HCI + CBW/SRAM rings**；W1/W1U/W2/W2L SDIO 与 W2 PCIe 只做电源/AON/RC list/GPIO/PM 侧带，HCI 与固件下载走 UART；已移除虚构的 SDIO/PCIe HCI ring 与固件下载路径；
  - UART：修复 `tty_set_ldisc()` 清零 `receive_room` 与 H4 `rx_need` 过早完成导致的 TCI 超时；TCI 顺序为 `update_baudrate → uart_prepare → download_fw`；W1U SDIO ADD patch 通过 `uart_prepare` 回调按旧 `/dev/stpbt` 顺序执行；`0xFC22` wakeup 参数严格按旧 `hciattach`（W1 不发、W1U `Manfcnt`/`W1UManfData`、W2/W2L 默认 APCF）；BDADDR 与流控顺序完整；
  - SDIO：W1 上电/下电；W1U/W2/W2L 延迟工作项启动 UART HCI；功能号（W1/W1U func5、W2/W2L func7）、SRAM func2/`0x8040`、MISC_CTRL func 路由、W1U ADD 顺序、W1U SDIO RC list `0xa163c0`、PM 符号（W2 `w2_g_wifi_pm`、W2L `g_wifi_pm` 通过 `symbol_get()` 运行时查找）均已修正；
  - USB：W1U/W2/W2L 复位与初始化顺序按旧驱动（W2/W2L `powersave_clear`，`sw_reset` W2=5→4、W1U/W2L=7→4）；W1U 12 字节头/ADD 偏移；W2 下载后写 48B `ManfData` 到 `0x514970`；15.4 FIFO 仅 W2L 生效；`DRIVER_FW_STATUS INIT_FLAG` 与 8 TX 队列描述符初始化；
  - PCIe：重写为 W2-only UART HCI 侧带驱动，BAR2/BAR4 按旧 `w2_pcie_ep_addr_range` 表映射；不再虚构 W2L PCIe/PCIe ring/PCIe 固件下载；
  - 核心/共存：`read_reg/write_reg/read_mem/write_mem` 与 transport PM 回调；`input_btrcu` 与 `RG_AON_A17` 按键上报；`/dev/aml_thread`、`/dev/aml_zigbee`、`aml_rclist`/`bt_logctrl`；UART `HCI_15P4_PKT` 分帧分流；
  - W1 A2DP：`acl_pace_ms=10` + 强制/自动恢复 CENTRAL 链路角色；EDR 默认启用，支持 `br_only_addrs` 静态按地址禁用 EDR，以及 `auto_br_only` 自动检测 completion 停顿并原地降级该地址为 BR-only（ECH-E9 音箱自动降级，QCY/Redmi 耳机保持 EDR），实测播放稳定（详见 [docs/TROUBLESHOOTING.md](./docs/TROUBLESHOOTING.md)）。
- **WiFi 栈现状**：`wifi/w1` 使用 mac80211 驱动 `aml_w1_mac80211.ko`（STA/AP/P2P、HT/VHT80、WPA2/WEP/TKIP/PMF、A-MPDU、PS、WoL/ARP agent 映射等已实现并完成实机验证），共享 SDIO/PMU 层为 `aml_sdio.ko`；旧 `vlsicomm` WiFi 栈已移除；`wifi/w2` 尚未移植，**W2 WiFi 当前暂不移植**，详见 [docs/WIFI_PORTING_STATUS.md](./docs/WIFI_PORTING_STATUS.md)、[docs/W1_WIFI_MAC80211_PLAN.md](./docs/W1_WIFI_MAC80211_PLAN.md) 和 [CAPABILITY_MATRIX.md](./wifi/w1/mac80211/CAPABILITY_MATRIX.md)。
- **剩余验证项**（详见 [docs/LEGACY_MODERN_MAPPING.md](./docs/LEGACY_MODERN_MAPPING.md) 和 [docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md) 第 10 节）：
  - **W1U/W2/W2L USB/SDIO/UART 与 W2 PCIe 均无硬件验证**（仅 W1 实机验证）；
  - `platform/aml_bt_w*.c` 仍残留未执行的 AI 生成 HW 加速/DMA/cache 死代码，`dev->base=NULL` 且不会访问 MMIO，后续可清理；
  - USB：W2 `BT_INTR_TRANS_FLAG`/`rxrd` 与 `cbw_inline` 默认关闭需实测；W2L 15.4 记录对齐待验证；
  - SDIO/PCIe 与未移植的 W2/W2L WiFi 驱动之间的 PM/电源协调（`w2_g_wifi_pm`/`g_wifi_pm` 通过 `symbol_get()` 运行时查找，缺失时跳过并告警）；
  - SCO TX 按旧驱动状态仍未实现。

---

## 构建

### 依赖

- Linux 5.15+ 内核源码/头文件（`KERNEL_SRC`，默认 `../linux-amlogic`）
- ARM64 交叉编译工具链（`ARCH=arm64 CROSS_COMPILE=...`）

### 编译

```bash
cd aml_bt_modern

make help            # 查看构建目标
make check_kernel    # 检查内核头文件
make modules         # 通过 Kbuild 编译所有模块（每个 .c 一个 .ko）
make modules_install
make clean
```

- `Kbuild` 实际编译模块：`core/aml_bt_core.ko`、`core/aml_bt_hci.ko`、`core/aml_bt_data.ko`、`core/aml_bt_dt.ko`、`core/aml_bt_pm.ko`、`transport/usb/aml_bt_usb.ko`、`transport/sdio/aml_bt_sdio.ko`、`transport/uart/aml_bt_uart.ko`、`transport/pci/aml_bt_pcie.ko`、`platform/aml_bt_platform.ko`、`platform/aml_bt_w1.ko`、`platform/aml_bt_w2.ko`、`platform/aml_bt_w2l.ko`、`firmware/aml_bt_firmware.ko`。
- CoreELEC 打包（`package.mk`）的蓝牙部分使用 `kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`；WiFi 部分先构建 `wifi/w1/vmac`（`aml_sdio.ko` 共享 SDIO/PMU 层），再构建 `wifi/w1/mac80211`（`aml_w1_mac80211.ko`）。蓝牙固件（`aml_bt.conf`、`w*_bt_fw_*.bin`、`btd`、`btiw`）与 W1 WiFi RF/配置安装到 `/lib/firmware/aml/`。W2 WiFi 尚未移植且暂不移植。

### 加载

```bash
# 按依赖顺序加载（可用 modprobe 借助 modules.dep）
sudo modprobe aml_bt_core
sudo modprobe aml_bt_platform aml_bt_firmware aml_bt_hci aml_bt_data aml_bt_dt aml_bt_pm
sudo modprobe aml_bt_usb      # 或 aml_bt_sdio / aml_bt_uart / aml_bt_pcie

hciconfig -a
```

说明：现代驱动不再依赖 `/dev/aml_btusb`、`/dev/stpbt` 字符设备和 `aml_hciattach` 用户态工具；W1/W1U/W2/W2L SDIO 与 W2 PCIe 在探测后的延迟工作项中执行各自上电/侧带初始化并启动 UART HCI（`ttyS1`）；USB 由 HCI open 触发固件下载与 rings 初始化。请勿同时让旧 `hciattach`/`btattach` 占用 `ttyS1`。

---

## 项目结构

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
│   └── btd, btiw
├── wifi/
│   └── w1/（aml_sdio.ko + aml_w1_mac80211.ko；W2 WiFi 未移植且暂不移植）
└── docs/（核心文档 + LEGACY_* 旧驱动参考文档 + WiFi/固件分析文档）
```

---

## 固件文件说明（legacy 兼容）

- 实际运行时路径：`/lib/firmware/aml/`（`request_firmware("aml/...")`）。
- `w1*_fw_*.bin` / `w2*_fw_*.bin`：Amlogic W1/W1U/W2/W2L 蓝牙固件镜像（裸头格式：W1/W2/W2L 8 字节，W1U 12 字节 + 15KB ADD 区）。
- `w1_wifi_fw.bin`：W1 WiFi 主固件（160K ICCM + 48K DCCM 原始镜像），mac80211 驱动通过 `request_firmware("aml/w1_wifi_fw.bin")` 加载并经 SDIO 下载。
- `aml_bt.conf`：与旧驱动一致的配置键（`BtChip`, `BtPowerOn`, `BtSink`, `BtAntenna`, `FirmwareMode`, `BrDigitGain`, `EdrDigitGain`, `ManfData`, `W1UManfData`, `Btsystem`, `BtIsolation` 等）。
- `btd`、`btiw`：旧栈配套的用户态固件辅助二进制（现代内核驱动不直接使用）。

---

## 文档

所有文档位于 `docs/`：

| 文档 | 说明 |
|------|------|
| [docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md) | 经旧驱动核对的架构设计与硬件访问模型 |
| [docs/API.md](./docs/API.md) | 实际源码 API 参考（结构体/函数/回调） |
| [docs/IMPLEMENTATION.md](./docs/IMPLEMENTATION.md) | 实现手册（构建、模块、流程、固件、DT） |
| [docs/TESTING.md](./docs/TESTING.md) | 测试指南 |
| [docs/TROUBLESHOOTING.md](./docs/TROUBLESHOOTING.md) | 故障排查 |
| [docs/WIFI_PORTING_STATUS.md](./docs/WIFI_PORTING_STATUS.md) | WiFi 移植现状（W1 已移植、W2 未移植/暂不移植） |
| [docs/W1_WIFI_MAC80211_PLAN.md](./docs/W1_WIFI_MAC80211_PLAN.md) | W1 WiFi mac80211 重构方案与阶段验收记录 |
| [wifi/w1/mac80211/CAPABILITY_MATRIX.md](./wifi/w1/mac80211/CAPABILITY_MATRIX.md) | W1 mac80211 能力、实机验证和限制 |
| [docs/W1_FIRMWARE_REVERSE.md](./docs/W1_FIRMWARE_REVERSE.md) | W1 蓝牙固件逆向分析 |
| [docs/W1_WIFI_DRIVER_ANALYSIS.md](./docs/W1_WIFI_DRIVER_ANALYSIS.md) | 旧 W1 WiFi 驱动分析基线 |
| [docs/INDEX.md](./docs/INDEX.md) | 文档索引（含旧驱动参考文档清单） |
| [docs/LEGACY_*.md](./docs/INDEX.md) | 旧驱动源码分析：上电时序、固件加载、USB/SDIO/UART 传输、HCI/PM、现代映射 |

---

## 快速测试

```bash
# 加载模块后
dmesg | tail -50
hciconfig -a
hciconfig hci0 up
hcitool scan
```

详细步骤见 [docs/TESTING.md](./docs/TESTING.md)，常见问题见 [docs/TROUBLESHOOTING.md](./docs/TROUBLESHOOTING.md)。

---

## 许可证

**GPL v2 或更新版本**（源码头部 SPDX 标识符）。

---

## 变更日志

### 2026-12-19 W1 WiFi mac80211 Stage A–E
- 完成 mac80211 W1 WiFi 驱动（`aml_w1_mac80211.ko`）：STA/AP/P2P、HT20/HT40、软件加密、A-MPDU/Block Ack、mac80211 PS、WoWLAN/suspend-resume 映射与共享 SDIO/PMU GPL ops；
- 实机验证 A-MPDU 双向大流量 MD5、AP/STA、省电与 BT 共存；
- 移除旧 `vlsicomm` WiFi 栈源码，`aml_sdio.ko` + `aml_w1_mac80211.ko` 成为唯一 W1 WiFi 构建/加载路径。

### 2026-12-18 第四轮旧驱动核对
- 核对 W1U/W2/W2L SDIO/USB/UART 与 W2 PCIe：纠正 SDIO/PCIe HCI 架构、功能号/访问路由、USB 顺序与寄存器语义、UART wakeup 参数、PM 弱符号、W1U SDIO RC list 与 ADD patch 顺序
- 更新 `README.md`、`docs/ARCHITECTURE.md`、`docs/IMPLEMENTATION.md`、`docs/LEGACY_MODERN_MAPPING.md`

### 2026-12-17 WiFi 现状记录
- 新增 [docs/WIFI_PORTING_STATUS.md](./docs/WIFI_PORTING_STATUS.md)，记录 W1 WiFi 移植现状与 W2 WiFi 未移植/暂不移植的决策。

### 2026-12-17 文档校正
- 根据旧驱动源码修订 `docs/ARCHITECTURE.md`、`docs/API.md`、`docs/IMPLEMENTATION.md`、`docs/TROUBLESHOOTING.md`、`README.md`，新增 `docs/LEGACY_*.md` 参考文档
- 修正：CBW/SDIO/UART/PCIe 传输模型、共享 SRAM FIFO 与 ring 偏移、PMU/AON 寄存器地址与位域、固件裸头格式、模块/文件清单、PM 与恢复流程

### 2026-12-11 Phase 4
- HCI 命令处理、数据通道、设备树、功耗管理模块建立

### 2026-12-11 Phase 3
- 平台驱动与固件加载框架

### 2026-12-11 Phase 2
- USB/SDIO 传输驱动初版

### 2026-12-11 Phase 1
- 核心驱动框架

---

**最后更新**: 2026-12-18

**项目状态**: 🟡 W1 已实机验证；其余平台已按旧驱动源码静态核对并通过编译，待硬件验证
