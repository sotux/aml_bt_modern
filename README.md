# AML Bluetooth Modern Driver - 项目说明

## 概述

面向 Linux 5.15+ 内核的 Amlogic 蓝牙驱动重构项目，目标是用现代内核驱动模型（platform/usb/sdio/pci driver、标准 HCI core、dev_pm_ops、设备树）替代旧版 `aml_bt` 驱动，同时保持与现有 Amlogic 固件、`aml_bt.conf` 配置和硬件协议的兼容。

> 重要：本文档已按旧驱动源码（`aml_bt/`、`w1-aml/`、`w2-aml/`）核对并修正（2026-12-17）。硬件寄存器、FIFO 布局、固件格式和上电时序请以 `docs/LEGACY_*.md` 为准。

### 支持的平台与传输

| 芯片 | 传输 | 说明 |
|------|------|------|
| W1 | SDIO + UART | SDIO func1/5 负责 BT PMU 上电/补丁/低功耗；HCI 走 `ttyS1`（H4，115200→4M） |
| W1U | USB / SDIO(+UART) / UART | USB 使用 CBW + 共享 SRAM rings；SDIO 仅下载 15KB ADD patch，HCI 走 UART |
| W2 | USB / SDIO / PCIe / UART | USB/SDIO 使用共享 SRAM rings；PCIe 经 BAR 访问 AON/CPU 域 |
| W2L | USB / SDIO / PCIe / UART | 在 W2 基础上支持 15.4 专用 FIFO（`0x702000/0x703000`）；384K ROM |

### 当前状态

- 代码结构：core / transport / platform / firmware / tools / docs 已建立，`Kbuild` 将各源文件编译为独立模块（总源码约 10k 行 C/H）。
- 已完成的关键对齐：
  - 固件解析改为真实裸头（W1/W2/W2L 8 字节；W1U 12 字节+ADD；W2L ROM 384K），`firmware/aml_bt_firmware.*` 与 USB/SDIO/UART/PCIe 均已按真实格式校验/解析；
  - UART：修复 `tty_set_ldisc()` 将 `receive_room` 清零以及 H4 状态机 `rx_need` 过早完成导致 TCI 命令收不到应答（`0xfef2` 超时）的根因；按平台选择 UART/W1U/W2/W2L 固件并解析头；补齐 `0xFC22` wakeup/ManfData 参数、流控切换顺序、BDADDR 配置；
  - SDIO：W1 分支移植 PMU 上电与下电（`config_bt_pmu_reg`）；W1U 改为 SDIO 仅下载 ADD patch、HCI 走 UART；W2/W2L 按旧驱动补齐 `REG_DF_A194`/`REG_FW_MODE`/`REG_PMU_POWER_CFG`/`RG_AON_A53`/`RG_AON_A59` 的读改写与回读校验，并处理 AON 低功耗标志；
  - USB：ring 指针统一为环内偏移；修正 W1U 12 字节头/ADD 偏移；补齐复位保持、RAM PD、下载后寄存器配置、回读校验、`DRIVER_FW_STATUS INIT_FLAG` 与 8 个 TX 队列描述符初始化；修正 W2L 15.4 TX FIFO 地址；
  - PCIe：补齐复位/下载后配置、共享 FIFO 初始化与 RX ring 偏移处理；修复 `PMU_POWER_CFG` 被写 0 的问题；
  - W1 A2DP：默认改为 BR-only + `acl_pace_ms=10`，并强制/自动恢复 CENTRAL 链路角色（含加密后重试 role switch）；实测配合关闭 WiFi 扫描时连续 120s 播放稳定，保留 WiFi 与 Kodi 88.2k 播放路径仍在继续定位（详见 [docs/TROUBLESHOOTING.md](./docs/TROUBLESHOOTING.md) 的 2026-12-17 最新定位）。
- **WiFi 栈现状**：`wifi/w1` 已从 `w1-aml` 复制并适配（生成 `aml_sdio.ko`、`vlsicomm.ko`）；`wifi/w2` 尚未移植，**W2 WiFi 当前暂不移植**，详见 [docs/WIFI_PORTING_STATUS.md](./docs/WIFI_PORTING_STATUS.md)。
- **仍存在的缺口**（详见 [docs/LEGACY_MODERN_MAPPING.md](./docs/LEGACY_MODERN_MAPPING.md) 和 [docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md) 第 10 节）：
  - `platform/aml_bt_w*.c` 的通用 MMIO 寄存器模型仍只适用于旧 SoC 集成式 BT；combo 芯片真实 PMU/AON 只能通过传输层访问；
  - SDIO/USB 的系统 suspend/resume 与 WiFi 驱动 `bus_suspend_cnt`/`drv_suspend_cnt` 握手、GPIO 唤醒按键（`RG_AON_A17` bit5/6）与 input 上报尚未实现；
  - UART 缺少 15.4/coex 分流与 `/dev/aml_thread`、`/dev/aml_zigbee`、`/dev/bt_logctrl`（已实现 W1 eFuse BT MAC 读取与 `/etc/bluetooth/aml/bt_addr` / CoreELEC `/storage/.config/bt_addr` 持久化回退）；
  - USB 缺少 W2 `BT_INTR_TRANS_FLAG`/`rxrd` 确认、CBW 内联数据细节；W2L 15.4 RX 未实现；
  - USB/SDIO/PCIe 数据面为 20ms 轮询共享 rings（非硬件数据中断）；`core/aml_bt_pm.c` 仍未直接操作真实 PMU/AON；
  - PCIe BAR 地址映射与旧 WiFi 公共驱动的协同仍需在实机验证。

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
- CoreELEC 打包（`package.mk`）的蓝牙部分使用 `kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`；WiFi 部分目前只构建 `wifi/w1/vmac`（`aml_sdio.ko`、`vlsicomm.ko`）。蓝牙固件（`aml_bt.conf`、`w*_bt_fw_*.bin`、`btd`、`btiw`）与 W1 WiFi 配置安装到 `/lib/firmware/aml/`。W2 WiFi 尚未移植且暂不移植。

### 加载

```bash
# 按依赖顺序加载（可用 modprobe 借助 modules.dep）
sudo modprobe aml_bt_core
sudo modprobe aml_bt_platform aml_bt_firmware aml_bt_hci aml_bt_data aml_bt_dt aml_bt_pm
sudo modprobe aml_bt_usb      # 或 aml_bt_sdio / aml_bt_uart / aml_bt_pcie

hciconfig -a
```

说明：现代驱动不再依赖 `/dev/aml_btusb`、`/dev/stpbt` 字符设备和 `aml_hciattach` 用户态工具；W1 SDIO 在探测后的延迟工作项中执行 PMU 上电并启动 UART HCI（`ttyS1`）。请勿同时让旧 `hciattach`/`btattach` 占用 `ttyS1`。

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
│   └── w1/（已从 w1-aml 移植；W2 WiFi 未移植且暂不移植）
├── tools/（phase3/phase4 检查脚本）
└── docs/（核心文档 + LEGACY_* 旧驱动参考文档 + WIFI_PORTING_STATUS.md）
```

---

## 固件文件说明（legacy 兼容）

- 实际运行时路径：`/lib/firmware/aml/`（`request_firmware("aml/...")`）。
- `w1*_fw_*.bin` / `w2*_fw_*.bin`：Amlogic W1/W1U/W2/W2L 蓝牙固件镜像（裸头格式：W1/W2/W2L 8 字节，W1U 12 字节 + 15KB ADD 区）。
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

**最后更新**: 2026-12-17

**项目状态**: 🟡 驱动框架已建立，正按旧驱动硬件细节进行对齐与调试
