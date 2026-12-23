# Agent.md

面向在此仓库中工作的 AI/工程助手的项目约束与操作指南。

## 1. 项目定位

`aml_bt_modern` 是 Amlogic W1/W1U/W2/W2L 蓝牙驱动的现代 Linux 内核实现，目标是替代旧版：

- `../aml_bt/`：通用 Amlogic BT 驱动
- `../w1-aml/`：W1/W1U 平台驱动
- `../w2-aml/`：W2/W2L 平台驱动

核心目标：Linux 5.15+（重点为 CoreELEC 使用的 `linux-amlogic`）、现代内核驱动模型、兼容旧固件与 `aml_bt.conf`、保留既有硬件时序。

**旧驱动源码是硬件协议、寄存器地址、时序和配置语义的最终依据。** 不要凭经验或其它平台推断芯片行为。

## 2. 硬件验证状态（必须如实说明）

- **W1 蓝牙（SDIO + UART）和 W1 WiFi（SDIO mac80211）已经过实机验证。**
- W1U/W2/W2L 的 USB/SDIO/UART、W2 PCIe 只完成了旧源码对照和交叉编译验证，未做硬件测试。
- 修改非 W1 路径时必须先对照旧驱动；无法确认的行为应在回复和文档中明确标注“未实机验证”，不得声称已验证。

## 3. 关键架构不变量

修改代码前先阅读：

- `docs/zh_CN/ARCHITECTURE.md`
- `docs/zh_CN/IMPLEMENTATION.md`
- `docs/zh_CN/API.md`
- `docs/zh_CN/LEGACY_MODERN_MAPPING.md`
- 对应的 `docs/zh_CN/LEGACY_*.md` 参考文档

必须保持以下架构结论：

1. **只有 USB 在驱动内承载 HCI**：W1U/W2/W2L USB 使用 Amlogic 私有 CBW + 共享 SRAM rings，由驱动注册 HCI。
2. **所有 SDIO 平台与 W2 PCIe 的 HCI 都走 UART**：SDIO（W1/W1U/W2/W2L）和 PCIe（仅 W2）只做电源/AON/RC list/GPIO/PM 侧带功能；固件下载与 HCI 注册由 `transport/uart/aml_bt_uart.c` 完成。不要恢复已删除的 SDIO/PCIe HCI ring。
3. **W1U SDIO ADD patch 顺序**：UART 流程为 `update_baudrate -> dev->uart_prepare -> download_fw`；`uart_prepare` 回调执行 W1U ADD patch，对应旧 `hciattach` 的 `/dev/stpbt` 顺序。
4. **W2L 15.4 数据面仅存在于 USB**：`HCI_15P4_PKT(0x10)` 的独立 RX/TX FIFO 只对 W2L USB 生效；W2 不应误走 15.4 路径。
5. **固件格式为真实裸头**：W1/W2/W2L 8 字节头；W1U 12 字节头含 ADD 区；W2L ROM 384K。固件名必须按平台选择，不要恢复虚构 magic/segment 格式。
6. **PMU/AON 只能通过传输层访问**：`platform/aml_bt_w*.c` 仅管理可选 `bififo` 时钟并记录传输模式；虚构的 MMIO/IRQ/电源/DMA/cache/HW 加速代码已移除。不要重新引入虚构的 SoC MMIO 寄存器模型。
7. **PM 符号按平台区分**：W2 使用 `w2_g_wifi_pm.bus_suspend_cnt`；W2L SDIO 旧代码使用 `g_wifi_pm.drv_suspend_cnt`；W2L USB 不依赖 `w2_g_wifi_pm`。不要直接引用未定义/弱数据符号（clang 会生成 GOT 重定位，arm64 5.15 模块加载器不支持）；统一用 `symbol_get()`/`symbol_put()` 运行时查找，符号缺失时跳过并告警。
8. **RC list 地址**：W1U SDIO `0xa163c0`，W1U USB `0x93bba0`，W2/W2L `0x514940`。
9. **配置字段分离**：`ManfData` 解析到独立 `manf_data[48]`（W2 USB 下载后写 `0x514970`），`APCF_config_manf_data` 使用独立缓冲区。UART `0xFC22` wakeup 参数按旧 `hciattach` 语义处理，不要混用这两个配置。

## 4. 目录与模块

| 路径 | 作用 |
|------|------|
| `core/` | 核心设备、HCI 命令队列、数据通道、DT、PM、配置解析 |
| `transport/usb/` | USB CBW + SRAM HCI rings |
| `transport/sdio/` | SDIO 侧带、PMU/AON、RC list、W2/W2L 功能号路由 |
| `transport/uart/` | TCI 固件下载、H4/15.4 ldisc、hci_dev 注册 |
| `transport/pci/` | W2-only PCIe 侧带 + UART HCI 启动 |
| `platform/` | 平台识别与配置；`aml_bt_w*.c` 仅管理可选 `bififo` 时钟，无 MMIO 模型 |
| `firmware/` | 固件名称选择、裸头解析、`aml_bt.conf` 与固件文件 |
| `wifi/w1/` | W1 WiFi：`vmac/` 仅保留共享 SDIO/PMU 层（`aml_sdio.ko`）、mac80211 所需 HAL 头文件、`wifi_hal_txdesc.c` 与 RF 配置；`mac80211/` 是实机验证的 `aml_w1_mac80211.ko`（HT/VHT80、WPA2/WEP/TKIP/PMF、P2P、A-MPDU、PS/WoWLAN 等）；旧 `vlsicomm` 栈已删除；W2 WiFi 未移植且暂不移植 |
| `docs/zh_CN/` | 中文文档：架构、实现、测试、排障、旧驱动分析与 WiFi/固件分析文档 |
| `docs/en/` | `docs/zh_CN/` 的英文对应文档；修改中文文档时需同步更新 |

`Kbuild` 中每个 `.c` 编译为独立模块。新增文件时同步更新 `Kbuild` 与文档。

## 5. 构建与验证

常用交叉编译命令（CoreELEC 构建树）：

```bash
cd "$HOME/projects/coreelec/aml_bt_modern"
B="$HOME/projects/coreelec/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22"
K=$(ls -d "$B"/build/linux-* | head -1)
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C "$K" M="$PWD" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- \
  CONFIG_AML_BT_CORE=m CONFIG_AML_BT_HCI_UART=m \
  CONFIG_AML_BT_UART_AM57XX=m CONFIG_AML_BT_SDIO=m \
  CONFIG_AML_BT_USB=m modules
```

- 编译是当前环境能做的最低验证；硬件行为必须在目标板上验证。
- 不要把编译通过等同于硬件验证通过。
- 构建后会生成大量 `*.o`、`*.ko`、`*.mod*`、`.*.cmd`、`*.o.d`、`modules.order`、`Module.symvers`，提交前清理：

```bash
find . -type f \( \
  -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' \
  -o -name '*.mod.o' -o -name '.*.cmd' -o -name '*.o.d' \
  -o -name 'modules.order' -o -name 'Module.symvers' \
\) -delete
```

WiFi 模块由 CoreELEC `package.mk` 在 `wifi/w1/vmac`（`aml_sdio.ko`）和 `wifi/w1/mac80211`（`aml_w1_mac80211.ko`）下编译；`wifi/w1/vmac` 需先构建以生成 `Module.symvers`，mac80211 构建时通过 `KBUILD_EXTRA_SYMBOLS` 引用。Stage E 已删除旧 `vlsicomm` 栈，`modules-load.d`/`modprobe.d` 默认加载 `wifi_dummy`、`aml_sdio`、`aml_w1_mac80211`。

```bash
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/vmac M="$PWD/wifi/w1/vmac" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- modules

PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/mac80211 M="$PWD/wifi/w1/mac80211" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- \
  KBUILD_EXTRA_SYMBOLS="$PWD/wifi/w1/vmac/Module.symvers" modules
```

## 6. 调试与排障要点

- `docs/zh_CN/TROUBLESHOOTING.md` 记录了 W1 UART/A2DP 停顿、W1 WiFi 持续传输问题及当前诊断/隔离参数。
- UART H4 接收必须维持 `tty->receive_room` 与 `receive_buf2` 实现，否则 TCI 命令会超时。
- HCI `send` 回调可能在原子上下文执行：传输层只入队并调度 work，不得睡眠。
- UART TX 不能丢弃部分写入；保留 `tx_skb`、`TTY_DO_WRITE_WAKEUP` 和 pacing/续传逻辑。
- SDIO W2/W2L 功能号与访问路由容易混淆：寄存器/AON 走 `bt_func`，W2/W2L SRAM/RC list 走 func2 + `0x8040`，MISC_CTRL 在 W1/W1U 经 func2、W2/W2L 经 func1。
- USB 共享 SRAM 指针使用环内偏移，不是绝对地址。
- 不要把“WiFi PMU/RF 关闭”或“加载/不加载 WiFi”测试结论误写成根因；W1 BT PMU 启动依赖 WiFi 固件握手。

## 7. 编码规范

- 遵循现有内核 C 风格与 SPDX 头（`SPDX-License-Identifier: GPL-2.0+`）。
- 做精确、完整、外科手术式修改；修复与当前任务紧耦合的问题，不重构无关代码。
- 不修改 `../aml_bt`、`../w1-aml`、`../w2-aml` 旧驱动源码；它们只作为参考。
- 配置键名和位域必须与旧驱动一致；新增/修改配置时同步更新 `struct aml_bt_config`、解析逻辑、默认值和文档。
- 涉及寄存器/共享内存地址时注明来源旧文件或 `docs/zh_CN/LEGACY_*.md`，避免魔法数无依据。
- 不要在驱动中引入阻塞操作到原子上下文；使用已有的锁/队列/工作队列约定。
- 所有模块导出符号统一使用 `EXPORT_SYMBOL_GPL`；Linux 5.15 的 `symbol_get()` 仅接受 `GPL_ONLY` 导出符号，使用 `EXPORT_SYMBOL` 会导致跨模块动态获取返回 NULL。
- 修改行为后同步更新相关文档（`README.md` 及 `docs/zh_CN/` 下的相关文档），并同步更新 `docs/en/` 中对应的英文文档。
- **每次更新源码后必须同步核对 `docs/zh_CN/API.md` 和 `docs/en/API.md`**：凡涉及 `core/*.h`、`platform/*.h`、`firmware/*.h`、`transport/sdio/*.h`、`transport/uart/*.h`、导出符号（`EXPORT_SYMBOL_GPL`）、结构体字段/枚举/配置字段、函数签名或回调约定，都必须在同一提交或紧随的文档提交中同步更新中英文两份 `API.md`，避免 API 参考与源码不一致。

## 8. 提交与 CoreELEC 集成

提交信息使用清晰的 `fix:`/`feat:`/`docs:` 前缀，提交末尾附：

```text
Co-authored-by: Copilot <223556219+Copilot@users.noreply.github.com>
```

提交并推送 `aml_bt_modern` 后，如需让 CoreELEC 使用新版本：

1. 获取完整 commit SHA：`git rev-parse HEAD`。
2. 下载对应 GitHub archive 并计算 SHA256：

```bash
curl -L --fail -sS \
  "https://github.com/sotux/aml_bt_modern/archive/<FULL_SHA>.tar.gz" \
  -o /tmp/aml_bt_modern-<FULL_SHA>.tar.gz
sha256sum /tmp/aml_bt_modern-<FULL_SHA>.tar.gz
```

3. 更新
   `../CoreELEC/projects/Amlogic-ce/packages/linux-drivers/amlogic/aml_bt_modern/package.mk`
   中的 `PKG_VERSION` 和 `PKG_SHA256`。
4. 在 CoreELEC 仓库提交并推送 `package.mk` 变更，并清理临时下载文件。

注意：CoreELEC 仓库当前工作分支通常是 `coreelec-22`；`aml_bt_modern` 使用 `master`。

## 9. 文档索引

优先按以下顺序阅读：

1. `docs/zh_CN/INDEX.md`：中文文档导航（英文对应：`docs/en/INDEX.md`）
2. `docs/zh_CN/ARCHITECTURE.md`：当前架构与硬件访问模型
3. `docs/zh_CN/IMPLEMENTATION.md`：模块、传输、固件与时序实现
4. `docs/zh_CN/API.md`：实际源码 API 参考（结构体、函数、导出符号、回调约定）；每次修改源码后必须同步更新，并同步 `docs/en/API.md`
5. `docs/zh_CN/LEGACY_MODERN_MAPPING.md`：旧驱动映射、已修正项与剩余验证项
6. `docs/zh_CN/LEGACY_POWER_SEQUENCE.md`、`docs/zh_CN/LEGACY_FIRMWARE_LOADING.md`、`docs/zh_CN/LEGACY_TRANSPORT_*.md`：旧驱动硬件细节
7. `docs/zh_CN/TESTING.md`、`docs/zh_CN/TROUBLESHOOTING.md`：测试步骤与排障记录
8. `docs/zh_CN/W1_FIRMWARE_REVERSE.md`：W1 固件逆向分析
9. `docs/zh_CN/WIFI_PORTING_STATUS.md`：WiFi 栈移植现状
10. `docs/zh_CN/W1_WIFI_MAC80211_PLAN.md` 与 `docs/zh_CN/CAPABILITY_MATRIX.md`：W1 mac80211 架构、验证记录与当前实现能力
11. `docs/zh_CN/W1_WIFI_DRIVER_ANALYSIS.md`：重构前旧 `vlsicomm` 驱动的历史基线（非当前实现）

> `docs/zh_CN/` 与 `docs/en/` 一一对应；更新任一中文文档时需同步更新对应英文文档及两份 `INDEX.md`。
