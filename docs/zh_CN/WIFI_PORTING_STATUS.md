# WiFi 驱动移植现状

> 记录日期：2026-12-17（2026-12-20 更新）
> 结论：**W1 WiFi 已移植并完成 mac80211 重构；W2（以及 W2L 相关 WiFi）尚未移植，本轮明确暂不移植 W2 WiFi。**

---

## 1. 当前现代仓库状态

### 1.1 W1 WiFi：mac80211 实现完成（Stage A–I）

位置：[wifi/w1](../../wifi/w1)

- 协议栈：mac80211 驱动 `wifi/w1/mac80211`（`aml_w1_mac80211.ko`），已在 W1 实机验证 STA/AP/P2P、HT20/HT40/VHT80、硬件 CAM（WEP40/WEP104/TKIP/CCMP）与 PMF、A-MPDU/Block Ack、PS、WoWLAN/ARP agent 映射、monitor/Action 注入、AP 5 GHz VHT80，以及 TX 吞吐和持续传输/SFTP 稳定性修正；
- 共享层：`wifi/w1/vmac/w1_sdio/w1_sdio.c` 构建 `aml_sdio.ko`，通过 `w1_get_sdio_bus_ops()` GPL ops 向 mac80211 驱动提供共享 SDIO/PMU 访问；
- 旧 `vlsicomm` 协议栈（`wifi_mac_*.c`、旧 `wifi_cfg80211.c`、`rc80211_minstrel*`、旧 `wifi_drv_*`/HAL 实现、`crypto/`、Android/旧内核代码和 `vmac1` hack）已删除；
- `wifi/w1/vmac/` 只保留共享 SDIO/PMU 实现、mac80211 依赖的 HAL 头文件、`wifi_hal_txdesc.c` 及 RF/配置文件（约 46 个文件）；`wifi/w1/mac80211/` 包含 `w1_mac80211.c`、`w1_sdio.c`、`w1_hal.c`、`w1_tx.c`、`w1_rx.c`、`w1_keys.c`、`w1_txdesc.c`；能力矩阵见 `docs/zh_CN/CAPABILITY_MATRIX.md`；
- `firmware/w1_wifi_fw.bin` 为 W1 WiFi 主固件，驱动通过 `request_firmware("aml/w1_wifi_fw.bin")` 加载；
- CoreELEC `package.mk` 构建 `aml_sdio.ko` + `aml_w1_mac80211.ko`；`modules-load.d` 加载 `wifi_dummy`、`aml_sdio`、`aml_w1_mac80211`，`modprobe.d` 使用 `softdep aml_w1_mac80211 pre: wifi_dummy aml_sdio`。

详细实现与测试见：
- [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md)
- [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md)
- 旧驱动源码分析（历史参考）：[W1_WIFI_DRIVER_ANALYSIS.md](./W1_WIFI_DRIVER_ANALYSIS.md)

### 1.2 W2 WiFi：未移植

- `aml_bt_modern/wifi/` 下只有 `w1/`，**没有 `w2/` 或 `w2l/` 目录**。
- 仓库 Git 历史中 WiFi 相关提交全部是 W1（`feat: add initial W1 SDIO WiFi stack under modern tree` 及后续 W1 SDIO 修复）。
- `aml_bt_modern` 中与 W2/W2L 相关的实现只有蓝牙传输/平台代码，没有 W2 WiFi 驱动。
- `aml_bt_modern/firmware/` 只有蓝牙固件和 `w1_wifi_fw.bin`，没有 W2 WiFi 固件/RF 配置。
- CoreELEC [package.mk](../../../CoreELEC/projects/Amlogic-ce/packages/linux-drivers/amlogic/aml_bt_modern/package.mk) 未构建、也未安装任何 W2 WiFi 模块或固件。

---

## 2. 旧 W2 WiFi 源码情况

位置：[w2-aml](../../../w2-aml)

| 项目 | W1 旧 WiFi (`w1-aml`) | W2 旧 WiFi (`w2-aml`) |
|------|----------------------|----------------------|
| 架构 | vmac / softmac 风格 | fullmac（`aml_drv/fullmac`）+ 公共 `aml_bus` |
| 源码目录 | `project_w1/vmac`、`project_w1/common` | `aml_drv/`、`aml_drv/fullmac/`、`aml_drv/aml_bus/`、`common/` |
| 文件规模 | 约 207 个（含根 Makefile） | 约 185 个（含固件、RF、脚本） |
| 总线 | SDIO | SDIO / USB / PCIe |
| 构建模块（旧） | `aml_sdio.ko`、`vlsicomm.ko`（现为 `aml_sdio.ko`、`aml_w1_mac80211.ko`） | `w2.ko`、`w2_comm.ko`（`CONFIG_AML_FULLMAC=m`） |
| 主要固件 | W1 WiFi 固件/配置 | `wifi_w2_fw_{sdio,usb,pcie}.bin`、`wifi_w2_revC_fw_{sdio,usb,pcie}.bin` |
| RF/配置文件 | `aml_wifi_rf*.txt`、`aml_wifi_drv_cfg_0.conf` | `aml_w2_rf_*.txt`、`aml_wifi_rf.txt`、`aml_custom_config.txt`、`aml_country_pwr_limit.txt`、`rwnx_*.ini`、`agcram*.bin` |

补充：
- W2 旧驱动的 `fullmac/Makefile` 仍包含旧式内核版本判断（`VERSION`/`PATCHLEVEL`）、`mkvers.sh`/`mklink.sh`、`CUR_DIR` 等旧构建假设，不能直接放入现代 `Kbuild`/CoreELEC 外部模块构建，需要重新适配。
- 工作区中只看到一套 W2 fullmac 源码 `w2-aml`；没有独立的 W2L WiFi 源码目录。W2L 是否直接复用该驱动需后续在实机/源码配置上确认。

---

## 3. 后续如恢复 W2 WiFi 移植，需要完成的工作

1. 将 `w2-aml/aml_drv`（`fullmac` + `aml_bus` + 头文件）复制到 `aml_bt_modern/wifi/w2/`，排除 `.git`、旧构建临时文件。
2. 将 `w2-aml/common` 中的头文件、RF 配置、ini、固件清单整理到现代目录结构，并适配 `request_firmware()` 路径（当前驱动请求 `aml/wifi_w2_fw_*.bin`、`aml/aml_w2_rf_*.txt` 等）。
3. 重写/适配 `wifi/w2` 的 Makefile/Kbuild：
   - 修复 Linux 5.15 API、编译器警告与旧内核宏；
   - 正确生成 `aml_version_gen.h`/`version.h`；
   - 生成 `w2.ko` 和 `w2_comm.ko`。
4. 更新 CoreELEC `package.mk`：
   - 增加 `wifi/w2` 构建；
   - 安装 `w2.ko`、`w2_comm.ko` 及全部 W2 WiFi 固件/RF/配置文件至 `/lib/firmware/aml/`；
   - 调整 `modules-load.d`/`modprobe.d`，避免与 W1 模块冲突。
5. 与蓝牙共用总线适配：
   - SDIO：处理 func1/2/5/7 与 BT SDIO 驱动的共享、`bus_suspend_cnt`/`bus_err` 保护、`w2_comm` 导出 ops 与 BT `aml_bt_sdio` 的协同；
   - USB/PCIe：处理与 BT USB/PCIe 传输的接口/设备绑定冲突。
6. 在 W2/W2L 实机上验证扫描、连接、吞吐、休眠唤醒及与 BT 共存。

---

## 4. 当前决策

- **W2 WiFi 暂不移植**，保持现有 W1 WiFi 状态。
- 本文档仅记录现状与后续移植范围，避免后续误认为 W2 WiFi 已在新驱动中可用。
