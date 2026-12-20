# 文档索引

> 最后更新：2026-12-20
> English: [docs/en/INDEX.md](../en/INDEX.md)
> 说明：本次整理将中文文档迁入 `docs/zh_CN/`，并在 `docs/en/` 提供英文对应版本；早期 Phase 1-4 阶段文档、会话总结和 `.phase*_verified` 标记已清理；当前状态以本索引、[WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md) 和 [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) 为准。

## 快速导航

### 入门与开发
1. [README.md](../../README.md)：项目概况、模块清单、构建与快速测试
2. [ARCHITECTURE.md](./ARCHITECTURE.md)：系统架构、传输层与硬件访问模型
3. [IMPLEMENTATION.md](./IMPLEMENTATION.md)：实现手册（构建、模块、固件、设备树、流程）
4. [TESTING.md](./TESTING.md)：测试步骤与验证方法
5. [TROUBLESHOOTING.md](./TROUBLESHOOTING.md)：故障排查、诊断与隔离参数
6. [Agent.md](../../Agent.md)：仓库约定与文档维护入口

### WiFi / 固件分析
| 文档 | 内容 | 更新日期 |
|------|------|---------|
| [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md) | WiFi 移植现状：W1 已移植，W2 未移植/暂不移植 | 2026-12-20 |
| [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) | W1 WiFi mac80211 架构、实现状态、验证记录与剩余限制 | 2026-12-20 |
| [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md) | W1 WiFi 性能优化方案、实施记录与实测结果（对齐 mt76 TXQ/批处理/SDIO 架构） | 2026-12-20 |
| [SDIO_MULTIPROTOCOL_OPTIMIZATION.md](./SDIO_MULTIPROTOCOL_OPTIMIZATION.md) | 参考 Silicon Labs linux-sdio-driver 的 W1 SDIO 多协议总线、并发锁与吞吐优化方案及实施计划 | 2026-12-20 |
| [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) | W1 mac80211 已实现能力、实机验证与硬件/OS 限制 | 2026-12-19 |
| [W1_WIFI_DRIVER_ANALYSIS.md](./W1_WIFI_DRIVER_ANALYSIS.md) | 重构前旧 W1 WiFi（vlsicomm）驱动基线分析（历史参考） | 2026-12-20 |
| [W1_FIRMWARE_REVERSE.md](./W1_FIRMWARE_REVERSE.md) | W1 蓝牙固件逆向分析 | 2026-12-18 |

## 完整文档清单

### 核心文档
| 文档 | 说明 | 更新日期 |
|------|------|---------|
| [README.md](../../README.md) | 项目概况与快速开始 | 2026-12-20 |
| [API.md](./API.md) | 源码 API 参考（结构体/函数/回调） | 2026-12-20 |
| [ARCHITECTURE.md](./ARCHITECTURE.md) | 系统架构与硬件访问模型 | 2026-12-20 |
| [IMPLEMENTATION.md](./IMPLEMENTATION.md) | 实现手册 | 2026-12-20 |
| [TESTING.md](./TESTING.md) | 测试指南 | 2026-12-20 |
| [TROUBLESHOOTING.md](./TROUBLESHOOTING.md) | 故障排查与调试参数 | 2026-12-20 |

### 旧驱动参考文档
基于 `aml_bt/`、`w1-aml/`、`w2-aml/` 旧版源码整理，用于重构对照：

| 文档 | 说明 |
|------|------|
| [LEGACY_DRIVER_OVERVIEW.md](./LEGACY_DRIVER_OVERVIEW.md) | 旧驱动源码结构、芯片/传输矩阵、模块加载与字符设备 |
| [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) | 上电/下电/复位/休眠唤醒时序与 PMU/AON 寄存器 |
| [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) | 固件文件格式、RAM 布局、下载流程、配置与 MAC/ManfData |
| [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md) | USB 传输层：CBW 协议、SRAM FIFO、RX/TX、HCI 接口 |
| [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md) | SDIO 传输层：Function 规划、CMD52/CMD53、地址窗口 |
| [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md) | UART/hciattach：TCI 命令、固件下载、波特率切换、coex |
| [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md) | HCI 数据面、RC 列表、功耗管理、恢复机制、共存 |
| [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md) | 旧实现到 `aml_bt_modern` 的映射与差异清单 |

## 推荐阅读路径

### 快速了解
```
README.md
  ↓
ARCHITECTURE.md
  ↓
WIFI_PORTING_STATUS.md + W1_WIFI_MAC80211_PLAN.md
```

### 开发与调试
```
IMPLEMENTATION.md
  ↓
API.md
  ↓
TESTING.md
  ↓
TROUBLESHOOTING.md
```

### 硬件/固件细节
```
LEGACY_DRIVER_OVERVIEW.md
  ↓
LEGACY_POWER_SEQUENCE.md + LEGACY_FIRMWARE_LOADING.md
  ↓
LEGACY_TRANSPORT_{USB,SDIO,UART}.md + LEGACY_HCI_AND_PM.md
  ↓
LEGACY_MODERN_MAPPING.md
```

## 文档更新历史

### 2026-12-20
- 将中文文档迁入 `docs/zh_CN/` 并在 `docs/en/` 新增英文对应版本；`CAPABILITY_MATRIX.md` 一并迁入 `docs/zh_CN/` 并提供英文版；`Agent.md` 增加中英文 `API.md` 同步规则；
- 按当前源码对齐 `API.md`：补齐导出符号（wakeup/input/rc list/wake key）、DT/PM/传输回调行为、UART 模块参数、SDIO 诊断导出和错误码；
- 新增 [SDIO_MULTIPROTOCOL_OPTIMIZATION.md](./SDIO_MULTIPROTOCOL_OPTIMIZATION.md)，参考 Silicon Labs linux-sdio-driver 规划 W1 SDIO 多协议总线仲裁、批量 claim 与 IRQ 事务优化；
- 实施并记录 W1 WiFi 性能优化（TX buffer 复用、SDIO 大聚合直写、A-MPDU 聚合级 status、8-MPDU、mac80211 TXQ、RX 批量提交），实测数据与未实施项见 [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md) 第 8 节；
- 新增 [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md)，按 mt76 架构规划 W1 WiFi TXQ、SDIO 热路径、completion 批处理和 RX 优化优先级；
- 全面清理 README 与 docs 中过期的历史排障记录、旧 `vlsicomm`/`bt_coexist`/`wifi_radio_disable` 调试内容、旧镜像/未提交状态说明和陈旧阶段描述；
- 对齐当前源码：生命周期/复位/固件、平台检测、PM 行为、模块参数默认值、W1 WiFi Stage A–I 状态、`firmware/w1_wifi_fw.bin`、`w1_health` 诊断和 `/dev/aml_thread`/`/dev/aml_zigbee` 字符设备与 sysfs 属性；
- 将 `W1_WIFI_DRIVER_ANALYSIS.md` 明确为重构前历史基线。

### 2026-12-19
- 清理过期的 `PHASE2_*`、`PHASE3_*`、`PHASE4_*` 文档、`ROADMAP*`、`SESSION_SUMMARY.md`、phase 验证脚本和 `.phase3_verified`/`.phase4_verified` 标记；
- 更新 [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) 与 [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md)，补充 WEP/TKIP/PMF、P2P GO、monitor、AP 5 GHz VHT80、ARP agent/PM 和硬件/OS 限制；
- 重写文档索引，按当前仓库实际文档列出导航。

### 2026-12-18
- 新增 W1 WiFi 驱动现状分析、mac80211 重构方案、W1 固件逆向分析及 8 个 `LEGACY_*` 旧驱动参考文档；
- 更新 `README.md`、`ARCHITECTURE.md`、`IMPLEMENTATION.md`、`API.md`、`TROUBLESHOOTING.md`、`TESTING.md` 以对齐旧驱动硬件细节。

### 2026-12-17
- 完成旧驱动源码对照与 `WIFI_PORTING_STATUS.md`，明确 W1 已移植、W2 WiFi 暂不移植。
