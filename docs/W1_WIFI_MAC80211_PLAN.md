# W1 WiFi mac80211 重构方案

> 记录日期：2026-12-18；更新日期：2026-12-20
> 目标：在保留 W1 SDIO/HAL/固件下载/电源与 BT 协作能力的前提下，实现基于 Linux mac80211 的 W1 WiFi host 驱动。
> 当前状态：**阶段 A–I 已在 W1 实机验证**：2.4/5 GHz HT/VHT80、WPA2-PSK/CCMP 硬件 CAM（WEP40/WEP104、TKIP、PMF/MFP）、A-MPDU/Block Ack、PS、WoWLAN/ARP agent、P2P GO、monitor/Action 注入、AP 5 GHz VHT80、TX 吞吐与持续传输/SFTP 稳定性均已验证；BT `hci0` 保持工作。CoreELEC `package.mk` 已指向最终驱动提交并构建 `aml_sdio.ko` + `aml_w1_mac80211.ko`。

---

## 1. 可行性结论

W1 WiFi 重构保留了 W1 SDIO、HAL、固件下载、RF 校准、PMU/BT 协作等底层能力，把 host MAC/MLME/速率控制/接口管理交给 mac80211。实机审计确认 W1 固件可以收发标准 802.11 帧，mac80211 生成的 Probe/Auth/Assoc/EAPOL/data 帧都能经 W1 TX descriptor 发送；私有部分是 TX/RX descriptor、STA/CAM key 表、A-MPDU 和固件事件协议，现已在 `wifi/w1/mac80211/` 中完成映射。

---

## 2. 实际架构

```text
wifi/w1/
├── vmac/                     # 共享 SDIO/PMU 层（aml_sdio.ko）
│   ├── w1_sdio/w1_sdio.c     # SDIO 总线、PMU、EFUSE、WiFi/BT 共享 ops
│   ├── wifi_hal_txdesc.c     # 共享 TX descriptor 构造（由 w1_txdesc.c 包含）
│   └── ...                   # HAL 头文件、RF/配置文件
└── mac80211/                 # mac80211 core（aml_w1_mac80211.ko）
    ├── w1_mac80211.c         # ieee80211_alloc_hw/register_hw、ieee80211_ops
    ├── w1_sdio.c             # 固件下载、IRQ、PMU 回调、w1_health 诊断
    ├── w1_hal.c              # HAL 命令、寄存器、RF/校准、STA/key/BA
    ├── w1_tx.c               # ieee80211_ops.tx -> W1 TX descriptor / A-MPDU
    ├── w1_rx.c               # SDIO RX -> ieee80211_rx_irqsafe
    ├── w1_txdesc.c           # 包含 ../vmac/wifi_hal_txdesc.c
    ├── w1_keys.c             # set_key / CAM / 加密能力
    └── CAPABILITY_MATRIX.md  # 能力、实机验证和限制
```

- 两个模块：`aml_sdio.ko`（共享 SDIO/PMU 层）和 `aml_w1_mac80211.ko`（mac80211 驱动）；
- 跨模块导出统一 `EXPORT_SYMBOL_GPL`，通过 `w1_get_sdio_bus_ops()` 交互；
- 同一张 SDIO 卡由 `aml_sdio.ko` 统一管理 func1/2/5/7、power、clock、suspend/resume；
- 旧 `vlsicomm`/vmac 协议栈已移除，不再与 mac80211 并存。

---

## 3. 能力审计结论

详细能力、限制和逐项实机结果见 [CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)。

### 3.1 实机审计结论（2026-12-19）

- **帧格式**：固件接受完整 802.11 帧；mac80211 生成的 Probe Request/Auth/Assoc/EAPOL/data 帧均可通过 W1 TX descriptor 发送，RX 返回原始 802.11 帧。固件负责 ACK/重传与 FCS 处理。
- **扫描**：不需要固件扫描；host 切信道（`CHANNEL_SWITCH_CMD`）后发送 Probe Request 即可，RX 收到 2.4/5 GHz beacon/probe response。`MAC_SCAN_CMD` 未使用。
- **STA 注册**：关联时通过 `sta_state` 映射到 `RegStaID_CMD`（STA ID 1）；CAM key 未匹配时硬件对受保护 RX 帧标 `keymiss_err=1`，驱动保留原始密文帧交给 mac80211 软件回退解密（只丢弃 `mic_err`/`icv_err`）。
- **TX descriptor**：支持 legacy/HT/VHT rate、重试、NoAck、RTS/CTS、fallback rate、short GI、LDPC、PMF/软件加密标志、A-MPDU/Block Ack，以及硬件 CAM（`EncryptType`/`KeyId`/`TxOption.PN`，按 station/组播维护 replay counter 和聚合加密扩展长度）；HT RX LDPC/RX STBC 1-stream 与 1x1 VHT80（MCS0-9）能力已广告；未广告 TX STBC、VHT160/80+80、beamforming。
- **RX descriptor**：提供 RSSI、rate、channel、bandwidth、decrypt/MIC/ICV/keymiss 状态；可填充 `ieee80211_rx_status`。
- **关键实机陷阱**：连接时必须下载 DPD `MEMDATA` 表（4 KB，SDIO func5），否则 >=18 Mbps 的高速率帧会以 `TX_DESCRIPTOR_STATUS_AGED` 失败；`DPD_CALIBRATION_EVENT` 的重下载 + `DPD_MEMORY_CMD` 路径已实现（基本连接测试中未观察到该事件）。另外必须调用 `SET_IEEE80211_DEV()` 设置 wiphy 父设备，且不能同时注册 `.sta_state` 与 `.sta_add/.sta_remove`；固件事件处理回写 4 字节 ACK，与 legacy `hi_soft_fw_event()` 保持一致。
- **BT 共存**：WiFi 关联与扫描期间 `hci0` 保持 `UP RUNNING PSCAN`，BT scan 正常；`COEXIST_CMD` 使能已加入初始化。

---

## 4. mac80211 接口映射（已实现）

### 4.1 `ieee80211_ops`

当前 `w1_ops` 实现：`tx`、`start`/`stop`、`add_interface`/`change_interface`/`remove_interface`、`config`、`bss_info_changed`、`configure_filter`、`set_rts_threshold`/`set_frag_threshold`、`conf_tx`、`set_key`、`sta_state`、`start_ap`/`stop_ap`、`remain_on_channel`/`cancel_remain_on_channel`、`sw_scan_start`/`sw_scan_complete`、`flush`、`ampdu_action`、`suspend`/`resume`、`set_wakeup`。

- 使用 mac80211 软件 MLME / SW scan（`max_scan_ssids=2`、`max_scan_ie_len=512`），不实现 `hw_scan`；AP beacon 通过 `bss_info_changed` 更新，`start_ap`/`stop_ap` 管理 AP 生命周期。
- 支持接口类型：STA、monitor、AP、P2P client、P2P GO、P2P device；`iface_combinations` 限制并发组合。
- 加密套件广告：WEP40/WEP104/TKIP/CCMP 由硬件 CAM 处理；MFP/BIP 管理加密套件（AES-CMAC、BIP-CMAC-256、BIP-GMAC-128/256）由 mac80211 软件加密处理。
- `SIGNAL_DBM`、`REPORTS_TX_ACK_STATUS`、`AMPDU_AGGREGATION`、`SUPPORTS_PS`、`PS_NULLFUNC_STACK`、`MFP_CAPABLE` 已启用；`max_rates=4`、`max_rate_tries=3`。
- 管理帧（Probe/Auth/Assoc/Deauth/Action）通过 `.tx` 数据路径发送，不使用 `.mgmt_tx`。

### 4.2 现有 W1 组件去留

| 现有组件 | 阶段 E 处理结果 |
|---|---|
| `w1_sdio/w1_sdio.c` | 保留为 `aml_sdio.ko` 共享 SDIO/PMU 总线层，导出 `w1_get_sdio_bus_ops()` GPL ops |
| `wifi_hal.c` | 删除（功能由 mac80211 驱动的 `w1_hal.c`/`w1_sdio.c` 接管） |
| `wifi_hal_cmd.c` | 删除（所需命令与 RF 校准已在 `w1_hal.c` 重构） |
| `wifi_hal_txdesc.c` | 保留，由 `w1_txdesc.c` 直接复用 |
| `wifi_drv_reg_ops.c` | 删除（所需寄存器访问已在 mac80211 HAL 中实现） |
| `wifi_cfg80211.c` | 删除，cfg80211/mac80211 由新驱动接管 |
| `wifi_mac_*.c` | 删除（MLME/STA/扫描/速率/加密/P2P/省电由 mac80211 接管） |
| `rc80211_minstrel*` | 删除，使用 mac80211 minstrel_ht |
| `crypto/` | 删除，WEP/TKIP/CCMP 使用 W1 硬件 CAM，MFP/BIP 使用 mac80211 软件加密 |
| `wifi_drv_xmit.c` | 删除，TX/A-MPDU 由新驱动实现 |
| `wifi_pt_*`、`wifi_iwpriv_cmd.c` | 删除（旧私有生产/调试入口） |
| `wifi_android.c` | 删除（Android 兼容代码移除） |

### 4.3 数据路径

#### TX

```text
wpa_supplicant/网络栈
  -> mac80211
     -> w1_ops.tx(hw, control, skb)
        -> 解析 ieee80211_tx_info（rate/retry/加密/ack）
        -> 构造 W1 TX descriptor
        -> w1 HAL / SDIO 发送
        -> TX status -> ieee80211_tx_status_irqsafe()
```

实现要点：

- mac80211 交给驱动的是标准 802.11 帧和 `ieee80211_tx_info`，不再经过旧 `wifi_mac_encap()`/`wifi_mac_build_txinfo()` 的私有 MLME 逻辑；
- 直接使用 `.tx`（非 TXQ 模型），解析 rate/retry/加密/ACK 信息并构造 W1 TX descriptor；A-MPDU 通过 `.ampdu_action` 建立 BA 会话；
- 子描述符缓冲偏移使用 `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)`，不能用 W1 `page_num * PAGE_LEN`（后者在少数帧长上会比实际 SDIO block 步长大一页，破坏 A-MPDU descriptor）；
- TX status 通过 `ieee80211_tx_status_irqsafe()` 回报 ACK/失败；固件 completion 计数和 inflight slot 由 `w1_health` 周期检查。

#### RX

```text
SDIO RX -> W1 RX descriptor
  -> 解析 802.11 帧与 radio status
  -> 填充 ieee80211_rx_status（频段/信道/RSSI/速率/加密等）
  -> ieee80211_rx_irqsafe(hw, skb)
```

实现要点：

- RX 直接进入 `w1_rx.c`，不经过旧 `wifi_mac_input_all()`/`wifi_mac_rx_complete()`；
- 保留 W1 RX descriptor 中的 RSSI/rate/channel/bandwidth、FCS/ICV/MIC/replay 状态并转换为 `ieee80211_rx_status`；管理帧交给 mac80211 处理；
- RX FIFO 读取跨过 `FDN` 边界时，按 SDIO block 对齐处理 wrap：只读取剩余 `host_remain`，把 `FDB + FDN` 的 block wrapper 复制到 `FDB`，按对齐长度推进 `FDT`/`rx_host_offset`，循环结束后发布 `FDH`/`FDT`。

#### 密钥与 STA

- `sta_state` 映射到 `RegStaID_CMD` / `UnRegStaID_CMD`（STA 模式 STA ID 1，AP 使用 AID）。
- `set_key` 映射到 W1 CAM 命令：`w1_keys.c` 维护 48 项 key 表和 `hw_key_idx`，将 WEP40/WEP104/TKIP/CCMP 写入 `UniCast_Key_Set_Cmd`/`Multicast_Key_Set_Cmd`/`Reset_Key_Cmd`；WEP 走 multicast key table，TKIP key 按 W1 的 temporal/RX MIC/TX MIC 布局重排。
- MFP (`RX_MGMT`) 或不支持的 cipher 返回 `-EOPNOTSUPP`，由 mac80211 软件加密；CAM 未匹配的 RX `keymiss_err` 帧也交给 mac80211 软件回退。TX 侧在 descriptor 填 `EncryptType`/`KeyId`/`TxOption.PN`，并按 cipher 计入 WEP 8 / TKIP 20 / CCMP 16 字节聚合扩展长度。

#### 扫描与连接

使用 mac80211 软件 MLME / SW scan：wpa_supplicant 发起 connect，mac80211 生成 Auth/Assoc 帧，驱动负责发送与 TX status；`sw_scan_start`/`sw_scan_complete` 中通过 `CHANNEL_SWITCH_CMD` 切信道并发送 Probe Request。W1 固件不执行扫描状态机，`MAC_SCAN_CMD` 未使用。

---

## 5. 实现状态与验证

阶段 A–E 以及后续 VHT、LDPC/STBC 广告、硬件 CAM 和持续传输稳定性阶段（统称 Stage A–I）均已完成。详细能力矩阵和逐项实机结果见 [CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)。

已在 [wifi/w1/mac80211](../wifi/w1/mac80211) 创建驱动，详细能力矩阵见
[wifi/w1/mac80211/CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)。

已实现：

- 复用 `aml_sdio.ko` 共享 W1 SDIO ops，维护 `w1_host_wake_w1_req` 唤醒回调；
- W1 PMU 上电/校准顺序、`request_firmware("aml/w1_wifi_fw.bin")` 文件化固件下载（160K ICCM + 48K DCCM，通用 SDIO SRAM 分块写入）、CPU 启动；
- host/HAL 初始化、命令 FIFO、EFUSE MAC 地址、RF 校准文件解析与命令发送；
- GPIO threaded IRQ、RX FIFO 读取、TX descriptor 构建与 SDIO func4 发送；
- mac80211 2.4G/5G 信道、legacy/HT/VHT 1x1 速率、STA + monitor 接口、SW scan、硬件 CAM（WEP/WEP104/TKIP/CCMP 均已实机验证）、MFP/不支持 cipher 的软件回退；
- 阶段 B：HT20/HT40（MCS0-7，SGI20/40）、40 MHz 中心信道与 primary offset、W1 RX 中心信道到 primary 信道转换、`REPORTS_TX_ACK_STATUS` 与 ACK/no-ACK/retry 状态、WMM `conf_tx` AC 映射、RTS/CTS、short preamble、slot time、long/short retry limit 映射；
- 阶段 C：AP 模式（`start_ap`/`stop_ap`、`bss_info_changed` 驱动 beacon buffer/interval/enable、`ieee80211_beacon_get()` 模板更新、W1 `TxDescPage`/`OtherTxPage` 构造）；STA/AP station AID 生命周期映射到 `sta_state` 与 `RegStaID_CMD`/`UnRegStaID_CMD`，AP TX 使用 AID、组播使用 0；`remain_on_channel`/`cancel_remain_on_channel`（ROC ready/expired、通道恢复）；`ieee80211_iface_combination`（STA/AP/P2P-client/P2P-GO + P2P-device 单通道）；管理/动作帧通过 mac80211 正常 TX 路径发送并返回 TX status；
- 阶段 D：A-MPDU/Block Ack 映射（`.ampdu_action` TX/RX 会话、`ADDBA_OK_CMD`/`Del_BA_CMD`、64 项 BA 表、最多 6 MPDU A-MPDU、legacy `AGGR_len`/delimiter/padding、子描述符和组合 SDIO FUNC4 写）；mac80211 PS 流程（`SUPPORTS_PS`/`PS_NULLFUNC_STACK`、`IEEE80211_CONF_CHANGE_PS` -> W1 `Power_Save_Cmd` `PS_DOZE`/`PS_ACTIVE`、PMU `HOST_SLEEP_REQ`、固件唤醒状态机）；WoWLAN/suspend-resume 映射（`WIPHY_WOWLAN_*`、`Add_Pattern_Cmd`、`WoW_Enable_Cmd`、`GET_SDIO_PTR_CMD` 指针恢复、`.set_wakeup`、共享 SDIO PM 回调）；共享 SDIO/PMU 接口收敛为 `w1_get_sdio_bus_ops()` GPL ops；
- 阶段 E：删除旧 `vlsicomm` WiFi 栈源码（`wifi_mac_*.c`、旧 `wifi_cfg80211.c`、`rc80211_minstrel*`、旧 `wifi_drv_*`/`wifi_hal.c`/`wifi_hal_cmd.c`/`wifi_hif.c`/`wifi_crypto`、Android/旧内核兼容代码、旧 `vmac1` 命名 hack）；保留 `aml_sdio.ko` 共享 SDIO/PMU 层、mac80211 所需 HAL 头文件、`wifi_hal_txdesc.c` 和 RF/配置文件；CoreELEC `package.mk` 改为构建 `aml_sdio.ko` + `aml_w1_mac80211.ko`，`modules-load.d`/`modprobe.d` 切换为新模块；
- VHT/CAM 阶段：HT LDPC/RX STBC 与 1x1 VHT80 MCS0-9 能力广告；`w1_keys.c` 的 48 项 CAM key 表、cipher 映射、WEP multicast key table 规则和 TKIP key 布局重排；`w1_hal.c` 的 `UniCast_Key_Set_Cmd`/`Multicast_Key_Set_Cmd`/`Reset_Key_Cmd` 封装与 replay counter 初始化；TX descriptor 的 `EncryptType`/`KeyId`/`TxOption.PN`、按 station/组播更新 PN、聚合加密扩展长度；RX 硬件解密帧 `RX_FLAG_DECRYPTED|RX_FLAG_IV_STRIPPED|RX_FLAG_MIC_STRIPPED` 标记与 `keymiss_err` 软件回退；接口/AP/STA 生命周期 key 清理；
- 后续能力阶段：TKIP/CCMP 48-bit TX PN 溢出保护（`-EOVERFLOW` 丢弃，禁止 nonce 重用）；`w1_op_start_ap()` 保留 mac80211 预安装的 WEP group key；`MFP_CAPABLE` + AES-CMAC/BIP cipher suites；`ARP_Agent_Cmd` 的 STA suspend/resume IPv4/IPv6 地址收集与启停；`NL80211_FEATURE_P2P_GO_CTWIN/OPPPS` 与 `BSS_CHANGED_P2P_PS` -> `P2P_OPPPS_CWEND_IRQ_ENABLE_CMD`；`configure_filter` 仅接受 software flags 并拒绝无法提供的 FCS/PLCP 错误过滤；
- `w1_txdesc.c` 复用保持下来的共享 `wifi_hal_txdesc.c`；
- 固件文件化：将原 `fucode_em4.h` 的 `fwICCM`/`fwDCCM` 提取为 `firmware/w1_wifi_fw.bin`（208 KiB 原始布局），驱动通过标准 `request_firmware()` 读取并用通用 SDIO SRAM 分块写入路径下载，删除内嵌数组头文件。

阶段 B 实机验收（2026-12-19）：

- 5 GHz HT40：channel 40（primary 5200 MHz，center 5190 MHz，40 MHz），WPA2-PSK/CCMP，`iw station dump` 显示 TX/RX MCS7 40 MHz short GI 150 Mbps；1400 字节 ping 30/30，0% 丢包。
- 2.4 GHz HT20：channel 6（2437 MHz，20 MHz），WPA2-PSK/CCMP，MCS7 short GI 72.2 Mbps，short preamble 生效，ERP CTS protection 发送（TX debug `cts=1`）；1400 字节 ping 30/30，0% 丢包。
- 配置映射验证：`iw phy set retry short 3 long 7` 触发 `retry limits long=7 short=3`；`iw phy set rts 100` 触发 TX `rts=1`；`short preamble`、`slot time` 日志确认生效；`conf_tx` 实现 mac80211 VO/VI/BE/BK 到 W1 BE/BK/VI/VO 的 AC 映射。
- 安全性：阶段 B 当时先使用 mac80211 软件加密路径（`set_key` 返回 `-EOPNOTSUPP`）验证 WPA2-PSK/CCMP；后续阶段 F 已替换为 W1 硬件 CAM，WEP/WEP104/TKIP/CCMP 均实机验证，MFP/BIP 仍由 mac80211 软件处理。
- BT 共存：WiFi 活动期间 `hci0` 保持工作。

阶段 C 实机验收（2026-12-19）：

- 2.4 GHz HT20 AP：`wpa_supplicant` AP mode（WPA2-PSK/CCMP，channel 6）启动，host client 成功认证/关联/EAPOL，`authorized: yes`、`associated: yes`，TX MCS7 short GI 72.2 Mbps；20 x 1400 字节 ping 0% 丢包；station join/leave 触发`RegStaID_CMD`/`UnRegStaID_CMD` 与 beacon/TIM 更新；AP stop 时 beacon disable 正常。
- Beacon：`iw dev ap0 ap start` 写入的精简 beacon 在 host 扫描中被发现（channel 6，带 TIM）；AP 启动需在 W1 `CHANNEL_SWITCH_CMD` 中设置 `res[0]=1`（soft-AP bit），否则 firmware 不发送 beacon。
- ROC/P2P：`iw dev wlan0 offchannel 2437 1000` 触发 ROC start/expired；5000 ms ROC 中 `ip link set wlan0 down` 触发 ROC cancelled；P2P-device 接口可创建；P2P-client/P2P-GO/P2P-device 接口模式已广告；管理帧（auth/assoc/probe response/deauth）经 mac80211 TX 路径发送并返回 TX status。
- BT 共存：AP 活动期间 `hci0` 保持 UP RUNNING PSCAN。

阶段 D 实机验收（2026-12-19）：

- A-MPDU/BA：STA/AP 双向建立 TX/RX BA 会话；`n=1..4` A-MPDU 完成状态为 `status=1`；AP（2.4 GHz HT20，WPA2-PSK/CCMP）与 host 之间 4 MB/16 MB 双向 TCP 传输 MD5 一致，ping 0% 丢包；单次聚合限制为 6 MPDU 后高吞吐稳定，避免更大突发导致 W1 固件挂起。
- 省电：STA 连接 `SOTUX-IoT`（2.4 GHz WPA2-PSK/CCMP），`iw dev wlan0 set power_save on` 触发 `Power_Save_Cmd`/PMU host sleep 状态切换；省电开启期间 host ping 设备 10/10，0% 丢包。
- WoWLAN/PM：`iw phy phyX wowlan enable magic-packet disconnect` 配置成功并触发 `.set_wakeup`；WoW 命令、pattern、指针恢复和共享 SDIO PM 回调已实现；完整系统 suspend/wake 源未在自动测试中触发。
- BT 共存：AP 高吞吐与 STA 省电测试期间 `hci0` 保持 `UP RUNNING PSCAN`。

阶段 E 清理与构建验收（2026-12-19）：

- 删除旧的 `vlsicomm` 协议栈实现；裁剪后的 `wifi/w1/vmac` 只保留共享 SDIO/PMU 实现、mac80211 依赖的 HAL 头文件、`wifi_hal_txdesc.c` 与 RF/配置文件（共约 46 个文件）；
- 新的 `wifi/w1/vmac/Makefile` 只构建 `aml_sdio.ko`，`wifi/w1/mac80211/Makefile` 构建 `aml_w1_mac80211.ko`；两个模块在 CoreELEC 构建树通过 `kernel_make` 路径构建成功；
- CoreELEC `package.mk`、`modules-load.d`、`modprobe.d` 已切换为加载 `aml_sdio` + `aml_w1_mac80211`，不再构建/加载 `vlsicomm`。

阶段 F（VHT/CAM）实机验收（2026-12-19）：

- 能力广告：`iw phy phy1 info` 显示 2.4/5 GHz HT RX LDPC、RX STBC 1-stream，VHT Capabilities `0x00000131`（max MPDU 7991、RX LDPC、short GI 80、RX STBC 1），1x1 MCS0-9，最高 390 Mbps；未广告 TX STBC、VHT160/80+80、80+80 和 beamforming。
- STA 5 GHz VHT80：连接 `SOTUX-AP`（5200 MHz），`rx bitrate 390.0 MBit/s VHT-MCS 9 80MHz`；CCMP CAM key 安装日志 `ucast key ... type=4 idx=0`、`mcast key ... type=4 idx=1`，RX `decrypt=4`、TX `enc=4 kid=0`；host 与盒子之间 4 MB TCP GET/PUT 双向 MD5 一致；断连/重连后 key 正确清除并重装，ping 0% 丢包，`keymiss/mic/icv` 错误计数为 0。
- AP 2.4 GHz HT20：wpa_supplicant AP mode（WPA2-PSK/CCMP，channel 6，10.42.0.1/24）与 host STA；单播/组播 CAM key（单播 `sta=1`，组播 `kid=0/2`）；4 MB HTTP GET/PUT 双向 MD5 一致（盒子→host 和 host→盒子）；ping 0% 丢包；断连清除 pairwise/multicast key，stop AP 执行 reset all keys。
- 阶段 F 当时未覆盖、后续阶段已补齐验证：WEP40/WEP104/TKIP CAM 路径、MFP/PMF 软件回退、AP 5 GHz VHT80（见阶段 G）；真实深睡 WoWLAN 唤醒仍未完成硬件验证。
- 驱动注意：`w1_hal_init()` 必须在 key 安装/TX PN 更新前初始化 CAM replay counter 的自旋锁 `pn_spinlock`。

阶段 G（后续能力）实机验收（2026-12-19，按难度从低到高）：

- **低：WEP/TKIP**：WEP40/WEP104/TKIP 的双向 AP/STA 关联和 1400-byte ping 0% loss；日志确认 `enc/decrypt` 对应 cipher，无 `mic/icv/keymiss` 错误；修复 `w1_op_start_ap()` 清除预装 WEP group key 的问题。
- **低：Deauth/Action**：确认 `fc=0x00c0`（Deauth）、`fc=0x40d0`（protected Action）、`fc=0x00d0`（monitor 注入 Action）通过 mac80211 TX 路径和完成状态。
- **低：monitor/过滤**：monitor 捕获 beacon/probe request，AF_PACKET 注入 radiotap Action；`configure_filter` 仅软件过滤，拒绝 `FIF_FCSFAIL/FIF_PLCPFAIL`。
- **中：PMF/MFP**：`ieee80211w=2` AP + host STA 成功，`MFP: yes`，组播 CCMP CAM、pairwise/管理帧软件回退，ping 0% loss。
- **中：P2P GO**：`p2p-wlan0-1` P2P-GO 创建、WPA2-PSK/CCMP 关联和 ping 0% loss；CTWindow 属性映射到 `P2P_OPPPS_CWEND_IRQ_ENABLE_CMD`；OPPPS/NoA 当前测试工具未发出。
- **中：AP 5 GHz VHT80**：需启用 `CONFIG_IEEE80211AC` 的 wpa_supplicant；beacon 含 VHT Operation（80 MHz/center 155），host 显示 80 MHz/center 5775 MHz，VHT-MCS 关联、20 x 1400-byte ping 0% loss（平均约 4 ms，初始连接可能有速率自适应延迟峰值）。CoreELEC 默认 wpa_supplicant 未开启该选项，普通配置只生成 HT40 beacon（测试工具限制，不是驱动限制）。
- **中：CAM PN 溢出保护**：TKIP/CCMP 达到 48-bit 上限返回 `-EOVERFLOW` 并停止 TX，防止 nonce 重用；未做 2^48 帧实际回绕测试。
- **中：ARP agent/PM 命令路径**：`pm_test=devices` 确认 suspend 时 `ARP_Agent_Cmd` 启用（IPv4 及最多 3 个 IPv6 地址）和 resume 禁用，WoW/filters/pointer resync 日志顺序正确；模拟 resume 后 W1 SDIO 数据路径需重启恢复。真实深睡 magic-packet 唤醒因无 RTC wakealarm/远程环境未完成验证；IPv6 offload 未单独验证。

阶段 H（TX 吞吐修正）实机验收（2026-12-19）：

- iperf3 3.18 交叉编译并放到盒子 `/storage/iperf3`；盒子 STA 连接 `SOTUX-AP`（5 GHz VHT80、WPA2-CCMP），host 仅用有线 `eno1`，盒子用源地址/策略路由隔离测试流量。BT 测试期间临时 rfkill block，避免共存干扰。
- 修正：
  - `w1_tx_complete_irq()` 对每个 MPDU 设置 `IEEE80211_TX_STAT_AMPDU`、`ampdu_len=1`、`ampdu_ack_len`，并清除旧 AMPDU 标志，使 minstrel HT 真正处理 A-MPDU 完成状态；
  - 去掉 `w1_tx_work()` 里会阻塞完成 IRQ 即时唤醒的 2 ms 自延迟；完成 IRQ 取消 fallback 定时器并立即唤醒 work；
  - 有 backlog 时等待完成释放 16 个 inflight 槽位中的足够槽位，优先发送完整 6-MPDU 聚合；4 ms fallback 定时器避免完成丢失导致队列永久卡死；
  - `hw->max_rate_tries` 对齐旧 W1 minstrel 设为 3；`W1_TX_MAX_INFLIGHT` 保持 16（32/64 会导致重传/丢包升高或固件卡死）。
- 测试结果（盒子→host）：修正前约 20-24 Mbit/s TCP、~23 Mbit/s UDP；修正后默认 minstrel 安静时段 UDP ~80 Mbit/s（10 s 持续约 70 Mbit/s）、TCP ~68-72 Mbit/s（长测随信道重传波动 27-68 Mbit/s）；固定 VHT-MCS4（`iw dev wlan0 set bitrates vht-mcs-5 1:4 sgi-5`）UDP 88.6 Mbit/s/0% loss、TCP 78/72.9 Mbit/s/0 TCP retrans；host→盒子 TCP ~112-114 Mbit/s。
- 限制：该 AP 链路上 VHT MCS8/9 硬件重传/PER 偏高，minstrel 会周期探测高 MCS 导致 TCP 波动；固定 MCS4 最稳定。W1 TX 管线在本次测试中 UDP 饱和约 90 Mbit/s。AP 模式本次未重新跑吞吐，但共用同一 TX 完成/聚合路径。

阶段 I（持续传输/SFTP 稳定性修正）实机验收（2026-12-19）：

- 现象：host 有线、盒子 STA 无线（`SOTUX-AP` 5 GHz VHT80、WPA2-CCMP、网线拔掉）下，600 MB SFTP 上传从 >10 MB/s 掉到约 10 KiB/s 并停顿，随后出现 `CTRL-EVENT-BEACON-LOSS`、本地 reason=4 断连和认证超时。用 `sftp`（512 MB 文件）上传到 `/dev/null` 和 `/storage` 均可在 12-50 MB 内稳定复现，而 `dd | ssh ... 'cat > /dev/null'` 曾可持续 2 GB。
- W1 卡死特征：`w1_health=1` 显示 host `tx_inflight=16`、`done/pagedone` 冻结，同时固件 SRAM 的 `txdoneframecounter/txpagecounter`（`fwf/fwp`）也冻结，仅固件事件 type 4 继续；IRQ 不再出现 `TX_OK/RX_OK`，RX 指针不再前进。关闭蓝牙不影响复现；禁用聚合或仅单 MPDU A-MPDU（`max_agg=1`）时 512 MB SFTP 可完成，定位到多 MPDU A-MPDU TX。
- 根因 1（A-MPDU 子描述符步长）：`w1_tx_send_frames()` 原先按 `page_num * PAGE_LEN` 在 SDIO FUNC4 缓冲区中排列每个 MPDU。`page_num` 来自 `hal_calc_mpdu_page()`（包含 W1 每页头部开销），对 401-408、901-920、1401-1432、1901-1944 字节等帧长会比 SDIO 块步长 `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` 多一页；当这类帧出现在多 MPDU 聚合中时，后续子描述符写到错误偏移，破坏固件描述符流并卡死 TX。修正为按 legacy `hi_sdio_setup_scat_data()` 的 `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` 计算缓冲区大小和子描述符偏移，同时 `page_num` 仍用于页释放、`aggr_page_num` 和 `tx_page_offset`；保留 6 MPDU 聚合上限。
- 根因 2（RX FIFO 回绕对齐）：`w1_rx_irq()` 对齐 legacy `hi_soft_rx_irq()`：当 FUNC6 读取到达 `rx_fifo.FDN` 时只读 `host_remain`，用 `sdio_align_size()` 计算 SDIO 块填充，将 `FDB + FDN` 处的 wrapper 字节复制到 `FDB`，按对齐后长度推进 `FDT`/`rx_host_offset`，循环结束再发布 `FDH/FDT`。这样在 `SDIO_UPDATE_HOST_RDPTR=1` 下保持软件 RX 指针与硬件自动更新的 RDPTR 在 host FIFO 回绕时一致；此前 2 GB `dd | ssh` + 并发扫描在约 1.15 GB 处失败的卡死特征在加入该修复后消失。
- 验收结果（隔离时 `rfkill block bluetooth`，盒子有线仅用于管理）：
  - 512 MB 与 2 GB SFTP 上传到 `/dev/null`（默认 6-MPDU 聚合）：通过，约 11.2 MB/s，链路保持关联。
  - 2 GB SFTP 上传到 `/storage`（SD 卡）：通过，文件完整 2147483648 字节，约 10.6 MB/s，无 BEACON-LOSS/认证超时/RX parse reset。
  - 蓝牙开启（`hci0` UP RUNNING）且 512 MB SFTP 期间并发 5 次 `iw dev wlan0 scan`：链路保持关联；蓝牙开启下 128 MB SFTP 返回 RC=0。
- 诊断参数：`w1_health=1` 每 2 秒输出 IRQ 状态、FW RX 指针与 `rxhost`、RX FIFO 头尾、TX inflight/free pages、TX 队列长度、host 完成/页计数、`tx_page_offset`、FW 事件计数及固件完成/页计数（`fwf/fwp`），并在 RX 解析异常时打印 `rx parse reset` 警告。

尚未实现/未验证（硬件/OS 限制与剩余项）：

- W1 硬件/固件限制：FCS/PLCP 错误上报（RX descriptor 无字段且固件剥离 FCS）；1x1 硬件不支持 TX STBC/DCM、VHT160/80+80、beamforming、2x2 MIMO；无 host-visible RX filter 命令/寄存器；BT 共存仅保留共享 SDIO/PMU 回调和 `COEXIST_CMD`，未额外调优；
- mac80211 5.15 限制：`PS_NULLFUNC_STACK` 下不允许 U-APSD；无标准 P2P GO NoA 设置 API，仅实现 CTWindow/OPPPS 映射；
- 未完成硬件验证：完整系统级 WoWLAN 深睡唤醒、ARP/IPv6 offload 深睡效果、CAM replay counter 实际 48-bit 回绕。

---

## 6. 注意事项

1. **旧 MLME 已移除**：旧 `wifi_mac_*`/`wifi_cfg80211.c` 已删除，仅 mac80211 接管 MLME。
2. **W1 私有格式映射**：TX/RX descriptor、STA/CAM key 表、A-MPDU 机制和固件事件协议仍需按 W1 硬件行为处理；修改后应在 W1 实机回归，编译通过不等于协议兼容。
3. **加密**：WEP/WEP104/TKIP/CCMP 使用硬件 CAM；MFP/BIP 和不支持的 cipher 保留 mac80211 软件回退；RX `keymiss_err` 帧也回退到软件解密；TX descriptor 加密扩展长度与 CAM replay counter 必须与硬件状态一致。
4. **持续传输稳定性**：A-MPDU 子描述符必须使用 SDIO block 对齐步长，RX FIFO 回绕必须按 legacy 对齐规则处理，否则长时间传输会卡死 TX/RX；排查时启用 `w1_health=1`。
5. **BT 共享 SDIO**：W1 BT 依赖 WiFi/蓝牙共享 PMU 握手和 SDIO 访问；修改后需验证 BT 启动、扫描、唤醒和 suspend/resume。
6. **不引入 W2 逻辑**：当前 W1 driver 只面向 W1；W2/W2L WiFi 尚未移植。
7. **硬件限制**：1x1 硬件不支持 TX STBC/DCM、VHT160/80+80、beamforming、2x2 MIMO，且固件不上报 FCS/PLCP 错误、不提供 host-visible RX filter 命令。
