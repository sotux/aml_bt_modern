# 文档索引

## 📖 快速导航

### 👤 新手入门
1. 从 [README.md](../README.md) 开始了解项目概况
2. 查看 [docs/ARCHITECTURE.md](./ARCHITECTURE.md) 理解设计架构
3. 按照 [docs/TESTING.md](./TESTING.md) 进行测试

### 👨‍💻 开发人员
1. 查阅 [docs/API.md](./API.md) 了解API接口
2. 参考 [docs/IMPLEMENTATION.md](./IMPLEMENTATION.md) 获取实现细节
3. 遇到问题查看 [docs/TROUBLESHOOTING.md](./TROUBLESHOOTING.md)

### 📊 项目管理
1. [docs/ROADMAP.md](./ROADMAP.md) - 完整项目路线图
2. [docs/PHASE4_COMPLETION.md](./PHASE4_COMPLETION.md) - Phase 4完成报告
3. [docs/SESSION_SUMMARY.md](./SESSION_SUMMARY.md) - 开发会话总结

---

## 📚 完整文档清单

### 核心文档

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[README.md](../README.md)** | 项目概况和快速开始指南 | 2026-12-11 |
| **[API.md](./API.md)** | 完整API参考手册 | 2026-12-11 |
| **[ARCHITECTURE.md](./ARCHITECTURE.md)** | 系统架构和设计说明 | 2026-12-11 |
| **[TESTING.md](./TESTING.md)** | 测试指南和自动化脚本 | 2026-12-11 |
| **[TROUBLESHOOTING.md](./TROUBLESHOOTING.md)** | 故障排查和常见问题 | 2026-12-11 |

### 实现文档

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[IMPLEMENTATION.md](./IMPLEMENTATION.md)** | 完整实现指南 | 2026-12-17 |
| **[WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md)** | WiFi 移植现状：W1 已移植；W2 未移植且暂不移植 | 2026-12-17 |
| **[PHASE2_IMPLEMENTATION_DETAIL.md](./PHASE2_IMPLEMENTATION_DETAIL.md)** | Phase 2技术细节 | 2026-12-11 |
| **[PHASE2_QUICKREF.md](./PHASE2_QUICKREF.md)** | Phase 2快速参考 | 原始 |

### 旧驱动参考文档（新增）

基于 `aml_bt/`、`w1-aml/`、`w2-aml/` 旧版源码整理，用于重构对照：

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[LEGACY_DRIVER_OVERVIEW.md](./LEGACY_DRIVER_OVERVIEW.md)** | 旧驱动源码结构、芯片/传输矩阵、模块加载与字符设备 | 2026-12-17 |
| **[LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)** | 上电/下电/复位/休眠唤醒时序与 PMU/AON 寄存器 | 2026-12-17 |
| **[LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)** | 固件文件格式、RAM 布局、USB/SDIO/UART/PCIe 下载流程、配置与 MAC/ManfData | 2026-12-17 |
| **[LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md)** | USB 传输层：CBW 协议、SRAM FIFO 映射、RX 轮询/TX 队列、HCI 接口 | 2026-12-17 |
| **[LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md)** | SDIO 传输层：Function 规划、CMD52/CMD53、地址窗口、SDIO BT 驱动 | 2026-12-17 |
| **[LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md)** | UART/hciattach：TCI 厂商命令、固件下载、波特率切换、15.4/coex | 2026-12-17 |
| **[LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md)** | HCI 数据面、RC 列表、功耗管理、恢复机制、调试与共存驱动 | 2026-12-17 |
| **[LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md)** | 旧实现到 `aml_bt_modern` 的映射与差异/坑点清单 | 2026-12-17 |

### 固件逆向分析（新增）

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[W1_FIRMWARE_REVERSE.md](./W1_FIRMWARE_REVERSE.md)** | W1 蓝牙固件 `w1_bt_fw_uart.bin` 逆向分析：镜像布局、启动流程、HCI 分发、UART/ACL 通路与 A2DP 停顿线索 | 2026-12-18 |
| **[W1_WIFI_DRIVER_ANALYSIS.md](./W1_WIFI_DRIVER_ANALYSIS.md)** | W1 WiFi 驱动现状详细分析（模块结构、初始化、固件/HAL、TX/RX、MLME、安全、PM、技术债），作为重构基线 | 2026-12-18 |
| **[W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md)** | W1 WiFi mac80211 重构方案、能力审计、接口映射与分阶段实施计划 | 2026-12-18 |
| **[CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)** | W1 WiFi mac80211 Stage-A 已实现/未实现能力矩阵与独立构建命令 | 2026-12-18 |

### 项目进度文档

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[ROADMAP.md](./ROADMAP.md)** | 完整项目路线图 (Phase 1-5) | 2026-12-11 |
| **[PHASE2_COMPLETION.md](./PHASE2_COMPLETION.md)** | Phase 2完成报告 | 原始 |
| **[PHASE2_STATUS.md](./PHASE2_STATUS.md)** | Phase 2状态报告 | 原始 |
| **[PHASE2_CHECKLIST.md](./PHASE2_CHECKLIST.md)** | Phase 2检查清单 | 原始 |
| **[PHASE3_PLAN.md](./PHASE3_PLAN.md)** | Phase 3执行计划 | 原始 |
| **[PHASE3_STARTUP.md](./PHASE3_STARTUP.md)** | Phase 3启动指南 | 原始 |
| **[PHASE3_COMPLETION.md](./PHASE3_COMPLETION.md)** | Phase 3完成报告 | 原始 |
| **[PHASE4_COMPLETION.md](./PHASE4_COMPLETION.md)** | Phase 4完成报告 | 2026-12-11 |
| **[ROADMAP_UPDATE_REPORT.md](./ROADMAP_UPDATE_REPORT.md)** | 路线图更新报告 | 原始 |

### 其他文档

| 文档 | 说明 | 更新日期 |
|------|------|---------|
| **[SESSION_SUMMARY.md](./SESSION_SUMMARY.md)** | 开发会话总结 | 原始 |

---

## 🗺️ 推荐阅读路径

### 路径1: 快速了解 (30分钟)
```
README.md (概览)
  ↓
ARCHITECTURE.md (第1-2部分)
  ↓
PHASE4_COMPLETION.md (成就总结)
```

### 路径2: 深入学习 (2小时)
```
ARCHITECTURE.md (完整)
  ↓
API.md (核心API部分)
  ↓
IMPLEMENTATION.md (选读)
  ↓
TESTING.md (测试方法)
```

### 路径3: 开发从零开始 (全天)
```
README.md
  ↓
ARCHITECTURE.md
  ↓
IMPLEMENTATION.md
  ↓
API.md
  ↓
TESTING.md
  ↓
TROUBLESHOOTING.md
  ↓
ROADMAP.md (Phase 5计划)
```

### 路径4: 故障排查 (按需)
```
TROUBLESHOOTING.md (查找问题)
  ↓
TESTING.md (验证)
  ↓
ARCHITECTURE.md (理解原理)
  ↓
API.md (查看接口)
```

---

## 📊 文档统计

- **总文档数**: 28个（含 8 个 LEGACY_* 旧驱动参考文档）
- **核心文档**: 5个 (README, API, ARCHITECTURE, TESTING, TROUBLESHOOTING)
- **旧驱动参考文档**: 8个 (LEGACY_*)
- **实现文档**: 4个（新增 WIFI_PORTING_STATUS.md）
- **进度文档**: 10个
- **其他文档**: 1个

**总字数**: ~80,000字

---

## 🔄 文档更新历史

### 2026-12-18 (最新)
- ✅ 新增 W1 WiFi 驱动现状详细分析与 mac80211 重构方案文档
- ✅ 更新 W1 WiFi 现状与重构准备材料
- ✅ 实现 W1 WiFi mac80211 Stage-A 骨架（`wifi/w1/mac80211`），交叉编译通过，尚未实机验证

### 2026-12-17
- ✅ 分析旧驱动 `aml_bt/`、`w1-aml/`、`w2-aml/`，新增 8 个 `LEGACY_*` 参考文档
- ✅ 按旧驱动源码修正 `ARCHITECTURE.md`、`IMPLEMENTATION.md`、`API.md`、`TROUBLESHOOTING.md`、`TESTING.md`、`README.md`
- ✅ 修正：传输层协议（USB CBW/SDIO func/UART TCI/PCIe）、共享 SRAM 与 ring 偏移指针、PMU/AON 寄存器、固件裸头格式、模块文件清单、PM 与恢复流程
- ✅ 第二轮驱动修复：UART `receive_room` 导致 TCI 超时、W1U SDIO ADD+UART、SDIO/USB/PCIe 固件与寄存器配置、USB ring 偏移与初始化、真实固件格式校验；同步更新 README/ARCHITECTURE/IMPLEMENTATION/TROUBLESHOOTING 与映射文档状态
- ✅ 新增 `WIFI_PORTING_STATUS.md`：记录 W1 WiFi 已从 `w1-aml` 移植、W2 WiFi 尚未移植且暂不移植的现状

### 2026-12-11
- ✅ 创建标准文档 (API, ARCHITECTURE, TESTING, TROUBLESHOOTING)
- ✅ 整理所有文档到docs/目录
- ✅ 更新README.md反映Phase 4完成状态

### 原始版本
- Phase 1-4实现文档
- 路线图和进度报告
- 技术细节和参考资料

---

## 💡 文档使用建议

1. **查找信息**: 使用Ctrl+F在当前文档搜索
2. **全局搜索**: 在docs/目录使用grep或IDE搜索功能
3. **版本控制**: 通过git log追踪文档变更历史
4. **离线访问**: 下载完整docs/目录离线查看

---

## 📞 获取帮助

如果找不到所需信息：

1. 查看 [TROUBLESHOOTING.md](./TROUBLESHOOTING.md) 的"获取帮助"部分
2. 检查 [SESSION_SUMMARY.md](./SESSION_SUMMARY.md) 获取完整上下文
3. 查阅 [ROADMAP.md](./ROADMAP.md) 了解项目方向

---

**文档最后更新**: 2026-12-18

**项目状态**: 🟡 驱动框架完成，正按旧驱动硬件细节对齐调试

