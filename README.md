# AML Bluetooth Modern Driver - 项目说明

## 概述

面向 Linux 5.15+ 内核的 Amlogic 蓝牙与 W1 WiFi 驱动重构项目，目标是用现代内核驱动模型（platform/usb/sdio/pci driver、标准 HCI core、mac80211、dev_pm_ops、设备树）替代旧版 `aml_bt` / `vlsicomm` 驱动，同时保持与现有 Amlogic 固件、`aml_bt.conf` 配置和硬件协议的兼容。

> 重要：蓝牙部分已按旧驱动源码（`aml_bt/`、`w1-aml/`、`w2-aml/`）核对；**目前只有 W1（蓝牙 SDIO+UART、WiFi SDIO）经过实机验证，其余平台仅完成源码审计与编译验证。**硬件寄存器、FIFO 布局、固件格式和上电时序请以 `docs/zh_CN/LEGACY_*.md` 为准。

### 支持的平台与传输

| 芯片 | 传输 | 说明 |
|------|------|------|
| W1 | SDIO + UART | SDIO func1/5 负责 BT PMU 上下电/低功耗；HCI 走 `ttyS1`（H4，115200→4M）；已实机验证 |
| W1U | USB / SDIO(+UART) / UART | USB 使用 CBW + 共享 SRAM rings；SDIO 只负责 ADD patch（经 UART `uart_prepare` 回调触发），HCI 走 UART |
| W2 | USB / SDIO(+UART) / PCIe(+UART) / UART | USB 使用 CBW + 共享 SRAM rings；SDIO/PCIe 只做侧带，HCI 走 UART |
| W2L | USB / SDIO(+UART) / UART | 在 W2 基础上 USB 支持 15.4 专用 FIFO（`0x702000/0x703000`）；SDIO 只做侧带，HCI 走 UART；384K ROM |

### 当前状态

- 代码结构：core / transport / platform / firmware / wifi / docs 已建立；蓝牙 `Kbuild` 将各源文件编译为独立模块，W1 WiFi 由 `wifi/w1/vmac`（`aml_sdio.ko`）和 `wifi/w1/mac80211`（`aml_w1_mac80211.ko`）构建。
- 已完成的关键对齐：
  - 固件解析为真实裸头（W1/W2/W2L 8 字节；W1U 12 字节+ADD；W2L ROM 384K），固件名按平台完整选择；
  - 传输架构：**蓝牙侧只有 USB 使用内核 HCI + CBW/SRAM rings**；W1/W1U/W2/W2L SDIO 与 W2 PCIe 只做电源/AON/RC list/GPIO/PM 侧带，HCI 与固件下载走 UART；已移除虚构的 SDIO/PCIe HCI ring 与固件下载路径；
  - UART：修复 `tty_set_ldisc()` 清零 `receive_room` 与 H4 `rx_need` 过早完成导致的 TCI 超时；TCI 顺序为 `update_baudrate → uart_prepare → download_fw`；W1U SDIO ADD patch 通过 `uart_prepare` 回调按旧 `/dev/stpbt` 顺序执行；`0xFC22` wakeup 参数严格按旧 `hciattach`（W1 不发、W1U `Manfcnt`/`W1UManfData`、W2/W2L 默认 APCF）；BDADDR 与流控顺序完整；
  - SDIO：W1 上电/下电；W1U/W2/W2L 延迟工作项启动 UART HCI；功能号（W1/W1U func5、W2/W2L func7）、SRAM func2/`0x8040`、MISC_CTRL func 路由、W1U ADD 顺序、W1U SDIO RC list `0xa163c0`、PM 符号（W2 `w2_g_wifi_pm`、W2L `g_wifi_pm` 通过 `symbol_get()` 运行时查找）均已修正；
  - USB：W1U/W2/W2L 复位与初始化顺序按旧驱动（W2/W2L `powersave_clear`，`sw_reset` W2=5→4、W1U/W2L=7→4）；W1U 12 字节头/ADD 偏移；W2 下载后写 48B `ManfData` 到 `0x514970`；15.4 FIFO 仅 W2L 生效；`DRIVER_FW_STATUS INIT_FLAG` 与 8 TX 队列描述符初始化；
  - PCIe：重写为 W2-only UART HCI 侧带驱动，BAR2/BAR4 按旧 `w2_pcie_ep_addr_range` 表映射；不再虚构 W2L PCIe/PCIe ring/PCIe 固件下载；
  - 核心/共存：`read_reg/write_reg/read_mem/write_mem` 与 transport PM 回调；`input_btrcu` 与 `RG_AON_A17` 按键上报；`/dev/aml_thread`、`/dev/aml_zigbee` 字符设备与 `aml_rclist`/`bt_logctrl` sysfs 属性；UART `HCI_15P4_PKT` 分帧分流；
  - W1 A2DP：`acl_pace_ms=10` + 强制/自动恢复 CENTRAL 链路角色；EDR 默认启用，支持 `br_only_addrs` 静态按地址禁用 EDR，以及 `auto_br_only` 自动检测 completion 停顿并原地降级该地址为 BR-only（ECH-E9 音箱自动降级，QCY/Redmi 耳机保持 EDR），实测播放稳定（详见 [docs/zh_CN/TROUBLESHOOTING.md](./docs/zh_CN/TROUBLESHOOTING.md)）。
- **WiFi 栈现状**：`wifi/w1` 使用 mac80211 驱动 `aml_w1_mac80211.ko`（STA/AP/P2P、HT/VHT80、硬件 CAM/WEP/TKIP/CCMP/PMF、A-MPDU、PS、WoL/ARP agent 映射、monitor/Action 注入、TX 吞吐与持续传输稳定性修正均已实现并完成实机验证；已完成 TX buffer 复用、SDIO 大聚合直写、聚合级 A-MPDU status、8-MPDU 聚合、mac80211 TXQ 调度、RX 批量提交和 RX `page_pool`/`build_skb` skb 缓冲池/回收性能优化），共享 SDIO/PMU 层为 `aml_sdio.ko`；旧 `vlsicomm` WiFi 栈已移除；`wifi/w2` 尚未移植，**W2 WiFi 当前暂不移植**，详见 [docs/zh_CN/WIFI_PORTING_STATUS.md](./docs/zh_CN/WIFI_PORTING_STATUS.md)、[docs/zh_CN/W1_WIFI_MAC80211_PLAN.md](./docs/zh_CN/W1_WIFI_MAC80211_PLAN.md)、[docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md) 和 [CAPABILITY_MATRIX.md](./docs/zh_CN/CAPABILITY_MATRIX.md)。
- **剩余验证项**（详见 [docs/zh_CN/LEGACY_MODERN_MAPPING.md](./docs/zh_CN/LEGACY_MODERN_MAPPING.md) 和 [docs/zh_CN/ARCHITECTURE.md](./docs/zh_CN/ARCHITECTURE.md) 第 10 节）：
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
- CoreELEC 打包（`package.mk`）的蓝牙部分使用 `kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`；WiFi 部分先构建 `wifi/w1/vmac`（`aml_sdio.ko` 共享 SDIO/PMU 层），再构建 `wifi/w1/mac80211`（`aml_w1_mac80211.ko`）。蓝牙固件（`aml_bt.conf`、`w*_bt_fw_*.bin`、`btd`、`btiw`）、W1 WiFi 固件（`w1_wifi_fw.bin`）及 W1 WiFi RF/配置安装到 `/lib/firmware/aml/`。W2 WiFi 尚未移植且暂不移植。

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
│   ├── w1_wifi_fw.bin
│   ├── w1_bt_fw_uart.bin, w1u_bt_fw_uart.bin, w1u_bt_fw_usb.bin
│   ├── w2_bt_fw_uart.bin, w2_bt_fw_usb.bin
│   ├── w2l_bt_15p4_fw_uart.bin, w2l_bt_15p4_fw_usb.bin
│   └── btd, btiw
├── wifi/
│   └── w1/
│       ├── vmac/（aml_sdio.ko 共享 SDIO/PMU 层、HAL 头文件、wifi_hal_txdesc.c、RF 配置）
│       └── mac80211/（w1_mac80211.c、w1_sdio.c、w1_hal.c、w1_tx.c、w1_rx.c、w1_keys.c、w1_txdesc.c）
├── docs/zh_CN/（中文文档：核心文档 + LEGACY_* 旧驱动参考文档 + WiFi/固件分析文档）
└── docs/en/（English translations of docs/zh_CN）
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

主要文档位于 `docs/zh_CN/`（中文）和 `docs/en/`（English），W1 WiFi 能力矩阵位于 `docs/zh_CN/CAPABILITY_MATRIX.md`（English: `docs/en/CAPABILITY_MATRIX.md`）；英文索引见 [docs/en/INDEX.md](./docs/en/INDEX.md)：

| 文档 | 说明 |
|------|------|
| [docs/zh_CN/ARCHITECTURE.md](./docs/zh_CN/ARCHITECTURE.md) | 经旧驱动核对的架构设计与硬件访问模型 |
| [docs/zh_CN/API.md](./docs/zh_CN/API.md) | 实际源码 API 参考（结构体/函数/回调） |
| [docs/zh_CN/IMPLEMENTATION.md](./docs/zh_CN/IMPLEMENTATION.md) | 实现手册（构建、模块、流程、固件、DT） |
| [docs/zh_CN/TESTING.md](./docs/zh_CN/TESTING.md) | 测试指南 |
| [docs/zh_CN/TROUBLESHOOTING.md](./docs/zh_CN/TROUBLESHOOTING.md) | 故障排查 |
| [docs/zh_CN/WIFI_PORTING_STATUS.md](./docs/zh_CN/WIFI_PORTING_STATUS.md) | WiFi 移植现状（W1 已移植、W2 未移植/暂不移植） |
| [docs/zh_CN/W1_WIFI_MAC80211_PLAN.md](./docs/zh_CN/W1_WIFI_MAC80211_PLAN.md) | W1 WiFi mac80211 架构、实现状态与验证记录 |
| [docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md) | W1 WiFi 性能优化方案、实施记录与实测结果（对齐 mt76 TXQ/批处理/SDIO 架构） |
| [docs/zh_CN/CAPABILITY_MATRIX.md](./docs/zh_CN/CAPABILITY_MATRIX.md) | W1 mac80211 能力、实机验证和限制 |
| [docs/zh_CN/W1_FIRMWARE_REVERSE.md](./docs/zh_CN/W1_FIRMWARE_REVERSE.md) | W1 蓝牙固件逆向分析 |
| [docs/zh_CN/W1_WIFI_DRIVER_ANALYSIS.md](./docs/zh_CN/W1_WIFI_DRIVER_ANALYSIS.md) | 重构前旧 `vlsicomm` W1 WiFi 驱动基线（历史参考） |
| [docs/zh_CN/INDEX.md](./docs/zh_CN/INDEX.md) | 中文文档索引（含旧驱动参考文档清单） |
| [docs/en/INDEX.md](./docs/en/INDEX.md) | English documentation index |
| [docs/zh_CN/LEGACY_*.md](./docs/zh_CN/INDEX.md) | 旧驱动源码分析：上电时序、固件加载、USB/SDIO/UART 传输、HCI/PM、现代映射 |

---

## 快速测试

```bash
# 加载模块后
dmesg | tail -50
hciconfig -a
hciconfig hci0 up
hcitool scan
```

详细步骤见 [docs/zh_CN/TESTING.md](./docs/zh_CN/TESTING.md)，常见问题见 [docs/zh_CN/TROUBLESHOOTING.md](./docs/zh_CN/TROUBLESHOOTING.md)。

---

## 许可证

**GPL v2 或更新版本**（源码头部 SPDX 标识符）。

---

## 变更日志

### 2026-12-20 W1 WiFi 性能优化
- 完成 9 个独立优化提交：TX buffer 复用、SDIO FUNC4 大聚合跳过 bounce copy、completion 即时唤醒、聚合级 A-MPDU TX status、8-MPDU 聚合、mac80211 TXQ 调度、RX 批量提交、RX 批量栈处理 BH 上下文修复、共享 SDIO 大聚合状态检查合并、A-MSDU（CCMP/CAM）；每步均通过 iperf3/512 MB 稳定性回归并 push。
- A-MSDU 扩展（`3655e06`）：上限从 3212 提升到 legacy BW80 的 7935 字节，并按 224-page TX pool 半池限制 A-MPDU 聚合，保持两个聚合在途；主机 AX210 VHT80 直连实测盒子→主机 TCP ~235 Mbit/s、UDP ~284 Mbit/s，512 MB 19 s。WEP/TKIP A-MSDU 不支持（mac80211 RX 丢弃、hostapd 禁用 HT/VHT）。
- 实测参考（经 SOTUX-AP）：A-MSDU（3212 字节版本）固定 VHT-MCS4 约 TCP 94 Mbit/s、UDP 121 Mbit/s；自动速率 TCP ~92 Mbit/s、UDP ~125 Mbit/s；512 MB 双向传输 45 s / 43 s，无 `infl` 卡死、无 `rx parse reset`/beacon loss/soft lockup。详见 [docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md) 第 8 节。
- RX skb 缓冲池（`b7a861b`）：RX 路径改用 `page_pool`（order-2 页片段）+ `build_skb()` 复用 skb 数据缓冲，分配失败回退 `dev_alloc_skb()`；`w1_health` 增加 `pool=hits/fallback`。主机 AX210 VHT80 直连主机→盒子实测 512 MB TCP 49.0 s（87.6 Mbit/s）、20 s UDP 132.2 Mbit/s（0 loss），`pool=596165/0`、`infl=0/free=224`，无泄漏/告警；FIFO 循环复用仍保留一次 FIFO→skb 拷贝，未采用不安全的 FIFO 直接 build_skb。

### 2026-12-20 文档清理
- 将中文文档迁入 `docs/zh_CN/` 并在 `docs/en/` 新增英文对应版本；`CAPABILITY_MATRIX.md` 迁入 `docs/zh_CN/` 并配套英文版；`API.md` 已按当前源码对齐（导出符号、DT/PM/传输回调、UART 参数、错误码）；
- 新增 `docs/zh_CN/W1_WIFI_PERFORMANCE_OPTIMIZATION.md`，规划 W1 WiFi 向 mt76 TXQ/批处理/SDIO 架构对齐的性能优化路线；
- 删除过期的阶段/排查记录，统一 `README.md`、`docs/zh_CN/` 的当前实现、模块名、sysfs/字符设备、构建参数和验证状态；
- 更正 PM 定时器、设备生命周期、平台检测、WiFi Stage 状态和 W2 WiFi 说明。

### 2026-12-19 W1 WiFi mac80211 完整实现与稳定性修正
- 完成并实机验证 `aml_w1_mac80211.ko` + `aml_sdio.ko`：STA/AP/P2P-GO/client、HT/VHT80、硬件 CAM（WEP/TKIP/CCMP）、PMF、A-MPDU/Block Ack、PS、WoWLAN/ARP agent、monitor/Action 注入；
- TX 吞吐修正：A-MPDU 完成状态、即时完成唤醒、6-MPDU 聚合调度与 4ms fallback、retry 策略；
- 持续传输/SFTP 稳定性修正：A-MPDU 子描述符按 legacy SDIO 块步长写入（修复特定帧长导致固件 TX 卡死），RX host FIFO 回绕时对齐 SDIO wrapper 并同步 `RDPTR`；新增 `w1_health` 诊断参数；
- 移除旧 `vlsicomm` WiFi 栈源码，`aml_sdio.ko` + `aml_w1_mac80211.ko` 成为唯一 W1 WiFi 构建/加载路径。

### 2026-12-18 旧驱动核对
- 核对 W1U/W2/W2L SDIO/USB/UART 与 W2 PCIe：纠正 SDIO/PCIe HCI 架构、功能号/访问路由、USB 顺序与寄存器语义、UART wakeup 参数、PM 弱符号、W1U SDIO RC list 与 ADD patch 顺序；
- 按设备 BR-only 策略与 `auto_br_only` 自动降级、`force_central` 角色恢复。

### 2026-12-17 文档校正
- 根据旧驱动源码修订架构/API/实现/测试/故障排查文档，新增 `docs/zh_CN/LEGACY_*.md` 参考文档。

---

**最后更新**: 2026-12-20

**项目状态**: 🟡 W1 蓝牙与 W1 WiFi 已实机验证；其余平台已按旧驱动源码静态核对并通过编译，待硬件验证
