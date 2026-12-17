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

- 代码结构：core / transport / platform / firmware / tools / docs 已建立，`Kbuild` 将各源文件编译为独立模块（总源码约 9.9k 行 C/H）。
- **实现尚未与真实硬件完全对齐**，主要缺口见 [docs/LEGACY_MODERN_MAPPING.md](./docs/LEGACY_MODERN_MAPPING.md) 和 [docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md) 第 10 节，包括：
  - 真实固件格式为裸头（W1/W2/W2L 8 字节；W1U 12 字节+ADD；W2L ROM 384K），与 `firmware/aml_bt_firmware.h` 中的自定义 magic/segment 结构不同；
  - combo 芯片 BT PMU/AON 寄存器（`0xf03000`/`0xf00000`）只能通过 USB CBW / SDIO func / PCIe / UART TCI 访问，不能作为普通 MMIO 映射；`platform/aml_bt_w*.c` 的自有寄存器模型仅兼容旧 SoC 集成式 BT；
  - USB ring 指针应为环内偏移（现代 USB open 仍混用绝对基址）、W1U 固件头 +8 偏移、下载后寄存器配置不完整；
  - SDIO 缺少 W1U/W2 下电与 suspend/resume AON 位握手、W2/W2L 配置寄存器与回读校验；缺少 GPIO 按键（`RG_AON_A17` bit5/6）上报；
  - UART 固件名/头解析、APCF/ManfData/RF 参数/efuse MAC/15.4 coex 未完成；
  - PM 状态机未操作真实 PMU/AON 寄存器；PCIe 下载/配置序列未完整移植；
  - USB/SDIO 数据面为 20ms 轮询共享 rings（非硬件数据中断），SCO TX 未实现。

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
- CoreELEC 打包（`package.mk`）使用 `kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`；固件（`aml_bt.conf`、`w*_bt_fw_*.bin`、`btd`、`btiw`）安装到 `/lib/firmware/aml/`。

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
├── tools/（phase3/phase4 检查脚本）
└── docs/（核心文档 + LEGACY_* 旧驱动参考文档）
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
