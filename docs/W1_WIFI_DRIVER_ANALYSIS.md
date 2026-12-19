# W1 WiFi 驱动现状详细分析（重构前基线，历史参考）

> 记录日期：2026-12-18；历史标注：2026-12-20
> **重要**：本文描述的是 **mac80211 重构前** 的旧 `vlsicomm`/vmac 驱动，相关 `vlsicomm.ko`、内嵌固件 `fucode_em4.h`、`crypto/`、`rc80211_minstrel*` 等已在 Stage E 删除。当前 W1 WiFi 实现请见 [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) 和 [CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)；本文仅作为重构基线和历史对照保留。
> 分析范围：重构前的 `aml_bt_modern/wifi/w1/`（重点 `wifi/w1/vmac`）。

---

## 1. 总体结论

重构前 W1 WiFi 是从 `w1-aml/project_w1` 移植过来的 vendor vmac 驱动，不是 mac80211 驱动：

- 使用 `cfg80211` 注册 `wiphy`/`net_device`；
- 但扫描、连接、认证、关联、MLME、速率控制、聚合、加密、P2P、AP、省电等大部分逻辑由驱动内部的 `wifi_mac_*` 和 `wifi_drv_*` 实现；
- SDIO 访问和固件/HAL 协议是 Amlogic 私有实现；
- 代码规模大、全局状态多、历史兼容分支多，仍含有大量 Android/vendor 代码和旧内核条件编译；
- 适合作为“现代 API 风格重构”的基础，但若改 mac80211，需要重写 host MAC/MLME 层，只复用底层 SDIO/HAL/固件/电源/校准能力。

---

## 2. 源码规模、构建与模块

### 2.1 目录和规模

路径：`wifi/w1/vmac`

- 约 162 个文件，141 个 `.c/.h`，约 91,302 行 C/H 代码（含 `crypto/` 与头文件）。
- 主要文件规模：

| 文件 | 行数 | 作用 |
|---|---:|---|
| `wifi_cfg80211.c` | 7274 | cfg80211 ops、vendor commands、wiphy/netdev 注册 |
| `wifi_mac_recv.c` | 5128 | host MAC 收包解析、管理帧/数据帧处理 |
| `wifi_mac_if.c` | 4526 | MAC 层对外入口、TX/RX 入口、接口生命周期 |
| `wifi_mac_xmit.c` | 3931 | MAC 层发送、帧构造/管理帧 |
| `wifi_hal.c` | 3656 | HAL 核心、TX/RX 线程、HAL/驱动回调 |
| `wifi_drv_xmit.c` | 3247 | 驱动层 TX 队列、WMM、A-MPDU、重传 |
| `wifi_mac_sta.c` | 2448 | STA 表、连接/断开、管理帧状态机 |
| `wifi_mac_scan.c` | 2325 | 扫描状态机、Probe Request/Response 处理 |
| `wifi_hal_cmd.c` | 2223 | 固件命令、STA/key/信道/RF/校准命令 |
| `wifi_hal_platform.c` | 1210 | 平台初始化、固件下载、RF/时钟、模块参数 |
| `w1_sdio/w1_sdio.c` | 1529 | `aml_sdio.ko`：SDIO 驱动、电源、EFUSE、BT 共享 |
| `wifi_sdio.c` | 2181 | vlsicomm 侧 SDIO/HIF 适配、PMU 配置、scatter 请求 |

其他重要模块：

- `wifi_hal_txdesc.c`：TX descriptor 构造；
- `wifi_hif.c`：HIF 命令/事件 FIFO、TX/RX 调度；
- `wifi_mac_power.c`：省电、U-APSD、WOW、PS Poll、Null Data；
- `wifi_mac_p2p.c`：P2P/WFD、NOA/OppPS；
- `wifi_mac_encrypt.c` + `crypto/`：WEP/TKIP/CCMP/CMAC/WPI/SHA/AES 实现；
- `rc80211_minstrel*.c`：自带 minstrel 速率控制；
- `wifi_mac_amsdu.c`：A-MSDU；
- `wifi_pt_*.c`、`wifi_iwpriv_cmd.c`：产测/私有 ioctl/私有命令；
- `wifi_drv_capture.c`、`wifi_drv_statistic.c`：抓包统计/调试。

### 2.2 模块结构

重构前的构建产物为两个模块：

1. `aml_sdio.ko`
   - 源文件：`w1_sdio/w1_sdio.c`
   - 职责：注册 `sdio_driver`、管理 SDIO func1..7、底层 CMD52/CMD53/块传输、共享 SDIO function 指针、DMA buffer、EFUSE、PMU 上电/下电、BT/WiFi 共享标志。
   - 导出大量 GPL 符号和全局状态（见第 9 节）。

2. `vlsicomm.ko`
   - 源文件：`vmac/*.c` + `vmac/crypto/*.c`（Makefile 还会 wildcard `rf_t9026/*.c`，该目录已不存在）
   - 实际包含：HAL、HIF、MLME/MAC、TX/RX、cfg80211、速率控制、加密、P2P、省电、产测、调试。
   - `wifi_sdio.c` 的 `SDIO_BUILD_IN` 路径与 `aml_sdio.ko` 共享 `w1_g_w1_hwif_sdio`。

`wifi_sdio.c` 中还存在 `#ifndef SDIO_BUILD_IN` 的独立 SDIO 驱动实现，但当前 Makefile 定义了 `-DSDIO_BUILD_IN`，该分支不参与当前构建。

### 2.3 关键编译宏

`wifi/w1/vmac/Makefile` 当前主要配置：

- `-DCONFIG_SDIO_IF`、`-DSDIO_BUILD_IN`：使用 `aml_sdio.ko` 共享 SDIO 层；
- `-DHAL_FPGA_VER`、`-DFPGA`：启用 FPGA/真实硬件 HAL 路径，而不是 `HAL_SIM_VER`；
- `-DPROJECT_W1`：W1 固件/内存布局；
- `-DRF_T9026`、`-DUSE_T902X_RF`：RF 配置；
- `-DCONFIG_AML_CFG80211`、`-DCONFIG_P2P`、`-DCONFIG_WFD`：cfg80211/P2P；
- `-DCONFIG_MAC_SUPPORT`：MAC/EFUSE 支持；
- `-DCONFIG_CONCURRENT_MODE`、`-DSRAM_CONCURRENT`；
- `-DAML_WPA3`、`-DDYNAMIC_BW`、`-DCTS_VERIFIER_GAS`、`-DFW_RF_CALIBRATION`；
- `-DWIFI_CAPTURE`：抓包/调试；
- `vmac1` 默认 `p2p-dev-wlan0`。

构建仍使用大量 `EXTRA_CFLAGS`、旧式 Makefile、`create_version_file.pl` 生成 `print_version.c`，没有完全转换为现代 Kbuild 变量风格。

---

## 3. 启动与初始化流程

### 3.1 `aml_sdio.ko` 加载

入口：`w1_sdio/w1_sdio.c`

```text
aml_w1_sdio_insmod()
  -> aml_init_wlan_mem()           // 预分配 TX desc/RX buffer
  -> w1_aml_w1_sdio_init()
       -> kzalloc(sdio_dma_buf[func])  // 多个 SDIO DMA 中转 buffer
       -> sdio_register_driver(&aml_w1_sdio_driver)
```

`aml_w1_sdio_probe()` 对 SDIO 卡上的所有 function 触发：

- 先 `aml_w1_sdio_sync_bt_func()` 查找并启用 func5，保存到 `w1_g_w1_hwif_sdio.sdio_func_if[SDIO_FUNC5]`；
- 对 func5 本身返回 `-ENODEV`，不由 `aml_sdio.ko` 作为普通 WiFi function 绑定；
- 对 func1/2/3/4/6/7 执行 `sdio_enable_func`、设置 block size 512、保存 `sdio_func_if[func->num]`；
- 当 func1..func7 都可用时调用 `aml_w1_sdio_init_ops()`：
  - 填充 `w1_g_w1_hif_ops` 的 `hi_bottom_read/write`、`hi_read_reg32`、`hi_write_sram`、`hi_get_scatreq`、`hi_rcv_frame`、`bt_hi_*`、`hif_suspend` 等回调；
  - 设置 `w1_w1_sdio_after_porbe = 1`。

关键共享变量：

- `w1_g_w1_hwif_sdio`：所有 SDIO function 指针、HIF 状态；
- `w1_g_w1_hif_ops`：WiFi/BT 共用的底层访问 ops；
- `w1_w1_sdio_after_porbe`、`w1_w1_sdio_driver_insmoded`、`w1_wifi_in_insmod`、`w1_wifi_in_rmmod`、`w1_wifi_hal_probe_done`；
- `w1_host_wake_w1_req`、`w1_host_suspend_req`、`w1_host_resume_req`（由 vlsicomm HAL 注册）；
- `w1_aml_wifi_sdio_power_lock/unlock()`，在 SDIO 访问期间保护 WiFi/BT 电源状态；
- `w1_wifi_sdio_access`，控制固件恢复期间是否允许访问 SDIO。

### 3.2 `vlsicomm.ko` 加载

入口：`wifi_hal_platform.c::aml_insmod()`

```text
aml_insmod()
  -> 读取模块参数；若 wifi_init_disable=1 直接返回（BT-only 调试模式）
  -> print_driver_version()
  -> aml_sdio_init()
       -> 上电 GPIO/电源时序
       -> 确保 aml_sdio 驱动已注册并等待 func1/2/7 就绪
       -> w1_set_wifi_bt_sdio_driver_bit(POWER_ON, WIFI)
       -> hal_init_priv()
       -> hal_create_thread()        // 4 个 kthread
       -> vm_cfg80211_set_parent_dev()
       -> aml_sdio_calibration()
       -> config_pmu_reg(ON)
       -> callback->dev_probe()      // drv_dev_probe()
       -> hi_enable_scat()/aml_sdio_enable_irq(func1)
```

`hal_init_priv()` / `hal_ops_attach()` 将 HAL 回调注册到驱动侧，并设置：

- `w1_host_wake_w1_req = hal_wake_fw_req`；
- `w1_host_suspend_req = aml_sdio_pm_suspend`；
- `w1_host_resume_req = aml_sdio_pm_resume`；
- `hal_get_drv_func()` 返回 `hal_call_back_table`。

`hal_create_thread()` 创建四个内核线程：

- `work_thread amlwifi`（HAL 工作任务）；
- `rx_proc amlwifi`（RX FDB 解析）；
- `txok amlwifi`（TX 完成处理）；
- `hi_irq amlwifi`（中断/任务处理）。

线程使用 `down_interruptible`、信号量、`kthread_run`、`complete_and_exit`/`kthread_complete_and_exit` 等老式结构，是重构时重点清理对象。

### 3.3 `drv_dev_probe()` 设备侧初始化

入口：`wifi_drv_main.c::drv_dev_probe()`

```text
drv_dev_probe()
  -> hal_probe()
       -> hal_download_wifi_fw_img()
       -> hal_host_init()
       -> hal_tx_desc_init()
  -> aml_wifi_set_mac_addr()
  -> aml_driv_attach(drv_priv, wm_mac)
  -> wifi_mac_entry(wm_mac, drv_priv)
  -> 创建 vmac0/vmac1（默认 wlan0 / p2p-dev-wlan0）
  -> wifi_mac_sta_attach()
  -> register_inetaddr_notifier/register_inet6addr_notifier
  -> drv_hal_enable_coexist(...)
  -> register_netdevice(wlan0 / vmac1)
```

`hal_call_back_table`（`wifi_drv_main.c`）将 HAL 回调绑定到驱动：

- `intr_tx_handle`、`intr_tx_ok_timeout`、`intr_tx_pkt_clear`
- `intr_rx_handle`
- `intr_bcn_send`、`intr_dtim_send`、`intr_ba_recv`
- `intr_gotodeepsleep`、`intr_gotowakeup`
- `intr_p2p_opps_cwend`、`intr_p2p_noa_start`
- `intr_ba_recv`、`intr_tx_nulldata_handle`、`intr_beacon_miss_handle`
- `drv_intr_bt_info_change`、`drv_pwrsave_wake_req`
- `dev_probe` / `dev_remove` 等。

---

## 4. 固件、RF 配置与 EFUSE

### 4.1 主 WiFi 固件

与蓝牙固件不同，W1 WiFi 主固件目前是**编译进驱动的静态数组**：

- `wifi/w1/common/fucode_em4.h`（约 1.1 MB）：
  - `static unsigned char fwICCM[] = { ... }`
  - `static unsigned char fwDCCM[] = { ... }`
- `wifi_hal_platform.c::hal_download_wifi_fw_img()` 直接引用 `fwICCM`/`fwDCCM`：
  1. 配置 MAC/SRAM function 地址窗口；
  2. 关闭 PHY reset/设置 BB PLL/系统时钟；
  3. 下载 ICCM（`PROJECT_W1`：`ICCM_ROM_LEN=96K`，`ICCM_RAM_LEN=64K`，总 `ICCM_ALL_LEN=160K`）；
  4. 按块下载 DCCM（`DCCM_LEN=48K`）；
  5. 清 SRAM、配置固件区域、启动 RISC-V CPU（`RG_WIFI_CPU_CTRL bit16`，`RG_PMU_A22` 清 reset）；
  6. 可选 `ICCM_CHECK` 回读校验。

对重构的意义：

- 主固件目前不走 `request_firmware()`，而是内嵌数组；
- 如果要做现代驱动，可考虑将固件提取为 `/lib/firmware/aml/w1_wifi_fw.bin` 并用 `request_firmware()` 加载，或至少在重构初期保持内嵌以保证兼容；
- 需要保持 `ICCM_ROM/ICCM_RAM/DCCM` 布局和启动寄存器顺序不变。

### 4.2 RF 配置

`wifi_hal_cmd.c::get_cali_param()` 使用标准 `request_firmware()`：

- 先读 EFUSE chip ID；
- 请求 `aml/aml_wifi_rf_%04x.txt`；
- 按模块厂商回退 `aml_wifi_rf_iton.txt` / `aml_wifi_rf_ampak.txt` / `aml_wifi_rf_fn_link.txt` / `aml_wifi_rf.txt`；
- 解析校准参数、功率表、CCA ED、RF 数量等；
- 还有其他 `request_firmware()` 调用用于 RF/校准配置。

### 4.3 `aml_wifi_drv_cfg_0.conf` 与文件访问（重要发现）

当前 `wifi_common.c` 的通用文件读写实现几乎全部放在旧内核条件内：

- `retriveFromFile()` 在 `LINUX_VERSION_CODE >= 5.15` 时直接返回 `0`；
- `storeToFile()` 在 `>=5.15` 时不做实际写入，返回 `0`；
- `wifi_drv_config.c::drv_cfg_load_from_file()` 整段被 `#if (LINUX_VERSION_CODE < 5.15)` 包围，在 5.15 上直接返回 `0`；
- `wifi_cfg80211.c` 中的 RF 结果/抓包文件写入也大量依赖旧内核 `filp_open` 路径。

实际影响：

- `aml_wifi_drv_cfg_0.conf` 虽然被 CoreELEC 安装到固件目录，当前 5.15 驱动路径很可能未真正读取它；
- MAC 地址的 `WIFIMAC_PATH` 文件读写路径在 5.15 上失效，当前主要依赖 EFUSE/默认/random 逻辑（需结合实机确认）；
- `wifi_capture`、私有 debug 文件输出路径在 5.15 上基本不工作；
- 这是重构时需要优先替换的部分：固件/RF/板级配置统一走 `request_firmware()`、DT/nvmem/EFUSE 和 debugfs，而不是内核态 `filp_open`。

### 4.4 EFUSE/MAC

- `wifi_hal_platform.c::aml_wifi_set_mac_addr()` 先尝试 `wifi_get_mac()`/`aml_read_macaddr_from_file(WIFIMAC_PATH)`；
- 再读取 EFUSE（`efuse_manual_read(0x1/0x2)`）拼接 MAC；
- 失败则用 `get_jiffies_64()` 派生随机 MAC；
- 旧代码还会尝试写回 `WIFIMAC_PATH`，但在 5.15 上该写回路径已失效。

---

## 5. SDIO/HIF/HAL 数据路径

### 5.1 SDIO function 分配（当前 W1 配置）

从 `w1_sdio.c` 和 `wifi_sdio.c` 可见：

- func0：SDIO CCCR/CMD52 控制；
- func1：寄存器窗口、PMU host request（`0x221`/`0x231`）、SDIO status（`0x23c`）；
- func2：WiFi SRAM 窗口；
- func4：TX scatter/data；
- func5：BT 共享 function（由 `aml_sdio.ko` 同步并启用）；
- func6：RX frame/data；
- func7：WiFi/BT 相关功能窗口（当前 WiFi 初始化要求 func7 存在）。

`aml_w1_sdio_bottom_read/write()` 负责：

- 检查 `w1_wifi_sdio_access`；
- 调用 `w1_aml_wifi_sdio_power_lock/unlock()`；
- 调用 `w1_host_wake_w1_req()` 确认 WiFi 固件可访问；
- 读 func1 `0x23c` 检查 FW 状态（`0xF` 表示芯片未上电/不响应，`6` 为正常状态）；
- `sdio_claim_host()` + CMD52/CMD53/dma buffer；
- 维护 `AML_W1_BT_WIFI_MUTEX`，避免 WiFi/BT 同时访问共享 SDIO。

### 5.2 HIF ops

`aml_w1_sdio_init_ops()` 将 `w1_g_w1_hif_ops` 填充为：

- `hi_bottom_read/write`/`hi_bottom_read8/write8`；
- `hi_read_reg8/write_reg8/read_reg32/write_reg32`；
- `hi_write_cmd`（写 command FIFO）；
- `hi_write_sram/read_sram`；
- `hi_write_word/read_word`；
- `bt_hi_write/read_sram/word`；
- `hi_enable_scat/cleanup_scat/get_scatreq`；
- `hi_rcv_frame`；
- `hif_suspend`。

`wifi_hif.c` 在此基础上实现：

- `CmdDownFifo` 命令 FIFO（`hi_push_down_fifo()`）；
- `fw_event_to_driver` 事件 FIFO；
- TX 调度 `hi_tx_frame()`/`hal_tx_frame()`；
- TX 完成处理；
- RX FDB ring 读取。

### 5.3 HAL 线程和中断

HAL 使用：

- `hal_irq_top()`：硬中断，只 `up()` 信号量唤醒 `hi_irq_thread`；
- `hal_rx_thread()`：从 `hif->rx_fifo`（FDB/ FDH/FDT/FDN）读取 `HW_RxDescripter_bit` 私有头 + 802.11 帧；
- `hal_soft_rx_cs()`：检查 MIC/keymiss/ICV/checksum，调用 `intr_rx_handle`；
- `hal_txok_thread()`：处理 TX 完成事件；
- `hal_work_thread()`：HAL 工作任务。

`hal_soft_rx_cs()` 在 `HAL_FPGA_VER` 路径中：

- 跳过 `HW_RxDescripter_bit`；
- 检查 `mic_err`/`keymiss_err`/`icv_err`；
- 根据 `RxA1match_id`/`bssidmatch_id` 得到 vmac ID；
- 调用 `intr_rx_handle(drv_priv, skb, RSSI, rate, bw, channel, aggr, vid, keyid)`。

---

## 6. TX 路径

### 6.1 驱动/MAC 层入口

入口在 `wifi_mac_if.c`：

- `wifi_mac_tx_send()`：数据帧发送；
- `wifi_mac_tx_mgmt_frm()`：管理帧发送；
- `wifi_mac_tx_complete()`/`wifi_mac_tx_status()`：完成/状态处理。

大致路径：

```text
netdev xmit
  -> wifi_mac_tx_send()
     -> wifi_mac_encap()/wifi_mac_build_txinfo()  // 构造 802.11 帧/加密/AMPDU 标记
     -> drv_tx_start()/drv_send()                 // wifi_drv_xmit.c
        -> drv_tx_normal() 或 drv_tx_send_ampdu()
           -> drv_to_hal()                        // 转成 hi_agg_tx_desc / hi_tx_priv_hdr
              -> hal_fill_agg_start()             // wifi_hal.c
              -> hal_tx_frame()                   // 组装 SDIO scatter/TX 队列
                 -> hif->hif_ops.hi_send_frame()  // SDIO func4 scatter 发送
```

### 6.2 驱动层 TX 调度

`wifi_drv_xmit.c` 实现：

- 8 个 WMM/管理队列及 TX scoreboard；
- `drv_tx_prepare()`：按速率控制/重试/功率/保护模式构造 `drv_txdesc`；
- `drv_tx_send_ampdu()`：按 TID 收集待发 MPDU，按 `cfg_ampdu_subframes` 等待批量，再交接 HAL；
- `drv_tx_normal()`：非聚合帧单帧发送；
- `drv_to_hal()`：将 `drv_txdesc` 转换为 `hi_agg_tx_desc` / `hi_tx_priv_hdr`，通过 `hal_fill_agg_start()` 申请 TX 页；
- `drv_tx_complete()`：根据 HAL TX 完成回填状态并通知 MAC。

### 6.3 HAL TX descriptor

`wifi_hal_txdesc.c::hal_tx_desc_build()` 将 `hi_agg_tx_desc`/`hi_tx_priv_hdr` 填充为硬件 TX descriptor，包含：

- rate/MCS/VHT、带宽、short GI、preamble、LDPC、STBC；
- ack policy/blockack/noack、RTS/CTS、ACK timeout、duration；
- STA ID、TID、KeyID、EncryptType、replay/counter；
- MPDU length/page、aggregation delimiter、burst；
- TX power、color/beamforming 等。

这层与 W1 私有硬件协议强绑定，但也是 mac80211 重构中需要复用的核心：只需将 mac80211 的 `ieee80211_tx_info`/`ieee80211_sta` 信息翻译成这些字段，而不是保留旧 MAC 层。

---

## 7. RX 路径

### 7.1 HAL RX

`hal_rx_thread()` 从 host RX FIFO 读取 `HW_RxDescripter_bit` 私有头：

- 校验 `RxLength` 是否超过环内剩余；
- 检查 `upload2host_flag`；
- 处理 FDB face FDH/FDT/FDN 环形缓冲区；
- 复制私有头 + MPDU 到 skb；
- 调用 `hal_soft_rx_cs()`。

### 7.2 驱动/MAC RX

`wifi_drv_main.c::drv_intr_rx_ok()`：

- 根据 RX rate token 查表填充 `wifi_mac_rx_status`（RSSI、rate、bw、channel、TSF、vmac id、keyid）；
- 调用 `wifi_mac_rx_complete()`。

`wifi_mac_if.c::wifi_mac_rx_complete()`：

- 校验最小帧长；
- 查找 STA/接口；
- 更新 RSSI/SNR/rate；
- 处理 beacon 平均 RSSI、自动增益、功率控制、roaming；
- 检查 U-APSD/PS end；
- 调用 `drv_ops.rx_proc_frame()` 进入 `wifi_drv_recv.c` 的 A-MPDU/reorder/BA 处理，最终 `wifi_mac_recv.c::wifi_mac_input()` 解析 802.11 协议并送入 netdev。

当前 RX 路径与 mac80211 的差异：

- 私有 `HW_RxDescripter_bit` 需要转换成 `ieee80211_rx_status`；
- A-MPDU reorder/BA 由 `wifi_drv_recv.c` 自己维护 scoreboard；
- 802.11 管理/数据解析由 `wifi_mac_recv.c` 自己完成，不能直接同时输入 mac80211。

---

## 8. MLME、扫描、连接、P2P、速率控制与安全

### 8.1 扫描

`wifi_mac_scan.c`：

- 自行维护 `wifi_mac_scan_state`、扫描 SSID 匹配、BSS 排序/缓存、roaming candidate；
- 使用 `wifi_mac_start_scan()`/`wifi_mac_scan_rx()`/`wifi_mac_end_scan()`；
- 通过 `phy_scan_cmd()`/`phy_switch_chan()` 等 HAL 命令控制固件扫描/信道；
- 扫描结果由 `wifi_cfg80211.c` 通过 `cfg80211_inform_bss*()` 上报；
- 支持主动扫描、Probe Request/Response、扫描超时、信道切换、GAS/P2P 扫描辅助。

### 8.2 连接/MLME

`wifi_mac_sta.c` 自行实现：

- `wifi_mac_connect()`、`wifi_mac_sta_connect()`；
- Auth/Assoc/Deauth/Disassoc 状态处理；
- STA 表、BSS、重连、超时、roaming；
- 连接结果由 `wifi_cfg80211.c` 调用 `cfg80211_connect_result()/cfg80211_connect_bss()/cfg80211_disconnected()` 上报。

`wifi_cfg80211.c` 使用 `wiphy_new(&vm_cfg80211_ops, ...)` 注册 cfg80211，但其 ops 中的 `connect/scan/assoc/...` 仍调用驱动自己的 MLME。

### 8.3 P2P/AP/并发

- `wifi_mac_p2p.c`：P2P/WFD IE、P2P Device/GO、NOA/OppPS；
- `wifi_mac_beacon.c`：AP beacon/Dtim/Beacon 发送；
- `wifi_mac_concurrent.c`：STA+AP/P2P 并发、信道切换/VSDB；
- `wifi_mac_monitor.c`：monitor/PGo 虚拟接口创建；
- `wifi_cfg80211.c`：`remain_on_channel`、`mgmt_tx`、`start_p2p_device`、`start_ap`、`change_beacon` 等。

### 8.4 速率控制

- `rc80211_minstrel.c`、`rc80211_minstrel_ht.c`、`rc80211_minstrel_init.c` 是 vendor 自带的 minstrel 实现；
- `wifi_mac_rate.c`/`wifi_drv_xmit.c` 使用它选择 rate/MCS/retry；
- `wifi_hal_txdesc.c` 将选择结果写入 W1 TX descriptor。

### 8.5 加密/密钥

`wifi_mac_encrypt.c` + `crypto/`：

- 支持 NONE/WEP/TKIP/CCMP/CMAC/WPI 等 cipher；
- 软件实现 TKIP MIC/CCMP 等（crypto 文件夹含 AES/CCM/GCM/SHA）；
- 同时向 HAL 下发 key/CAM 表命令（`phy_clr_key`、`phy_set_cam_mode`、`phy_set_rekey_data`、`phy_register_sta_id` 等）；
- `wifi_hal_cmd.c` 构造 key 命令，配置 station ID/AID/MAC/encrypt 标志。

对 mac80211 重构而言，security 是关键映射点：必须确认 W1 硬件 CAM 是否必须参与，或可以完全由 mac80211 软件加密。

### 8.6 省电/WOW/suspend

`wifi_mac_power.c` 实现：

- STA powersave/network sleep/full sleep；
- U-APSD、PS-Poll、Null Data、DTIM/beacon miss；
- WOW suspend/resume；
- TX 缓冲队列和唤醒流程。

`wifi_cfg80211.c` 的 `.suspend`/`.resume` 调用 `wifi_mac_pwrsave_wow_suspend/resume()`，使用 `wifi_mac_pwrsave_wowlan` 和自定义 suspend 状态，而不是现代 mac80211 suspend 流程。

---

## 9. WiFi/BT 共享与 PMU 协作

### 9.1 共享 SDIO 层

`aml_sdio.ko` 是 WiFi/BT 共享的 SDIO 底座：

- `w1_g_w1_hwif_sdio` 保存 func1..7 的 `sdio_func *`；
- `w1_g_w1_hif_ops` 导出底层访问；
- `w1_set_wifi_bt_sdio_driver_bit()` 维护 WiFi/BT alive bitmap，只有两边都卸载时才真正 unregister SDIO driver；
- `w1_aml_wifi_sdio_power_lock/unlock()` 作为电源/访问互斥；
- `w1_host_wake_w1_req()` 可由 vlsicomm 注册为 `hal_wake_fw_req()`，在访问 SDIO 前唤醒 WiFi 固件；
- `w1_host_suspend_req`/`w1_host_resume_req` 由 vlsicomm 提供；
- `w1_wifi_sdio_access` 控制 FW recovery 时是否允许访问；
- `w1_w1_sdio_after_porbe`/`w1_w1_sdio_driver_insmoded` 表示共享 SDIO 驱动状态。

注意：当前 `aml_bt_sdio` 侧（BT 驱动）也依赖该 SDIO 共享层；mac80211 重构不能把 SDIO 驱动简单完全私有化，否则 W1 BT 启动会受影响。

### 9.2 PMU/共存寄存器

`wifi_sdio.c::config_pmu_reg(bool is_power_on)`：

- 配置 `RG_PMU_A12/A14/A16/A17/A18/A20/A22/AON30` 等；
- 通过 `SDIO_FUNC1 0x221`（`RG_SDIO_PMU_HOST_REQ`）设置 PMU 目标状态；
- 上电/下电时调用 `wifi_mac`/HAL 的 PMU/固件握手。

`wifi_hal.c`：

- `hal_wake_fw_req()`：通过 `w1_host_wake_w1_req` 与共享 SDIO 层握手；
- `hal_check_fw_wake()`/`hal_get_fw_ps_status()`/`hal_set_fw_wake()`；
- `aml_wifi_bt_coexist_hw_off_start()` 等：当 `bt_coexist=0` 时清理 `RG_PMU_A16 bit31`、`RG_COEX_WF_OWNER_CTRL bit28`，用于 BT-only 共存隔离；
- `wifi_radio_disable` 模块参数：运行时调用 `aml_disable_wifi()`/`aml_enable_wifi()`，真正关闭/恢复 WiFi PMU/RF；
- `wifi_init_disable` 模块参数：加载时跳过 `aml_insmod()` 完整初始化，仅保留 `aml_sdio.ko` 供 BT 使用（BT-only 调试）。

这些诊断/调试参数需要在重构时决定去留，至少不应成为主驱动 API 的一部分。

---

## 10. 主要技术债与重构风险

### 10.1 大的技术债

1. **自研 MLME 与 cfg80211 并存**：如果直接切 mac80211，必须彻底替换而非部分保留。
2. **全局状态和跨模块符号多**：`w1_g_w1_hwif_sdio`、`w1_g_w1_hif_ops`、`w1_w1_sdio_after_porbe`、`w1_host_*`、`w1_sdio_wifi_bt_alive` 等全局变量/函数指针共享。
3. **内核版本条件复杂**：大量 `LINUX_VERSION_CODE < 5.15 / < 4.x` 分支，部分功能在 5.15 下实际为 no-op：
   - 文件读写/MAC 持久化/驱动配置加载被编译剔除；
   - RF 结果和抓包文件写路径失效。
4. **固件内嵌**：`fucode_em4.h` 作为 1.1 MB static 数组编译进 `vlsicomm.ko`，不符合标准 `request_firmware()` 模型。
5. **自带协议栈庞大**：`wifi_mac_recv.c`、`wifi_mac_if.c`、`wifi_mac_xmit.c`、`wifi_mac_sta.c`、`wifi_mac_scan.c`、`wifi_mac_power.c` 等约数万行，不能简单保留在 mac80211 下并行运行。
6. **异步/线程模型**：4 个 kthread + 信号量 + 多个 spinlock/tasklet/work，生命周期复杂；模块卸载/热插拔/恢复路径风险高。
7. **调试/产测/私有 ioctl 混杂**：`wifi_pt_*`、`wifi_iwpriv_cmd.c`、`wifi_drv_capture.c`、`wifi_android.c` 与生产路径耦合。
8. **Android/旧平台路径**：`CONFIG_HAS_WAKELOCK`、`CONFIG_AML_PLATFORM_ANDROID`、`CONFIG_GXL`、`HAL_FPGA_VER`/`HAL_SIM_VER` 等条件分支很多。
9. **MAC 接口命名历史行为**：驱动默认 `vmac1="p2p-dev-wlan0"`，与 mac80211 自己管理 P2P device 接口存在冲突，重构时要移除或由用户态决定。
10. **Power/PMU/BT 共存强耦合**：W1 BT 依赖 WiFi PMU 握手、SDIO power lock 和 WiFi 侧固件先加载；不能只按普通 WiFi 驱动拆分。

### 10.2 mac80211 重构时的直接风险

- W1 固件可能不接受 mac80211 生成的未加密/加密帧、STA 注册和 BA 协商方式；
- TX descriptor 与 mac80211 `ieee80211_tx_info` 语义不完全一致（rate/retry/ack/聚合/加密）；
- RX descriptor 需要映射到 `ieee80211_rx_status`，而且旧 `wifi_mac_recv.c` 承担了过多解析；
- 扫描：`phy_scan_cmd()`/信道切换与 mac80211 SW scan 的交互需要实测；
- 省电：旧 W1 powersave/WOW/UAPSD 与 mac80211 PS 状态机冲突；
- 接口创建：旧驱动自己创建 `wlan0`/`vmac1` 和多个 wiphy；mac80211 使用 `ieee80211_alloc_hw` + `add_interface`；
- BT 兼容：mac80211 驱动加载/卸载顺序不能破坏 `w1_host_wake_w1_req` 等共享握手。

---

## 11. 面向 mac80211 的重构切分

### 11.1 可复用的 W1 基础

- SDIO 总线访问、function 映射和重试/错误处理；
- 固件下载寄存器序列和 CPU 启动序列（改成 `request_firmware()` 后复用）；
- RF 配置文件解析和校准参数；
- EFUSE/MAC 读取（改为 DT/nvmem/EFUSE 标准路径）；
- PMU/AON/BT 共享电源握手；
- TX/RX 私有描述符格式定义；
- HAL 寄存器/命令编码。

### 11.2 需要替换/删除的旧 MAC 层

- `wifi_cfg80211.c` 的 `cfg80211_ops` 实现；
- `wifi_mac_if.c`/`wifi_mac_xmit.c`/`wifi_mac_recv.c`/`wifi_mac_sta.c`/`wifi_mac_scan.c`/`wifi_mac_power.c`/`wifi_mac_p2p.c`/`wifi_mac_beacon.c`/`wifi_mac_concurrent.c`；
- `rc80211_minstrel*`；
- `wifi_mac_encrypt.c` + `crypto/`（取决于改用硬件 CAM 还是 mac80211 软件加密）；
- `wifi_drv_xmit.c` 的私有重传/聚合调度部分；
- `wifi_drv_recv.c` 的私有 A-MPDU reorder/BA 部分（改用 mac80211 BA/重排，或按硬件能力映射）。

### 11.3 建议的重构顺序

1. 固化 SDIO/HAL/固件/电源边界，先抽出可复用 HAL API；
2. 写最小 `w1_mac80211` STA PoC（SW scan + SW MLME + `tx`/`rx` + `sta_add/state` + `set_key`）；
3. 通过抓包/实机 ping 验证帧格式；
4. 再补 AP/P2P/aggregation/powersave/BT PM；
5. 最后删除旧 `vmac` 代码，保留 legacy 分支直到 mac80211 parity。

具体阶段与验收标准见 [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md)。

---

## 12. 关键文件索引

| 功能 | 文件 |
|---|---|
| SDIO 设备驱动/共享函数 | `wifi/w1/vmac/w1_sdio/w1_sdio.c` |
| SDIO 端口/PMU/scatter/ops | `wifi/w1/vmac/wifi_sdio.c` |
| HIF 命令/事件/发送 | `wifi/w1/vmac/wifi_hif.c` |
| HAL 核心/线程/收发 | `wifi/w1/vmac/wifi_hal.c` |
| HAL 命令/CFG/RF 校准 | `wifi/w1/vmac/wifi_hal_cmd.c` |
| HAL 平台/固件下载/模块参数 | `wifi/w1/vmac/wifi_hal_platform.c` |
| TX descriptor | `wifi/w1/vmac/wifi_hal_txdesc.c` |
| 驱动 TX/BA/调度 | `wifi/w1/vmac/wifi_drv_xmit.c` |
| 驱动 RX/reorder | `wifi/w1/vmac/wifi_drv_recv.c` |
| MAC 设备/收发入口 | `wifi/w1/vmac/wifi_mac_if.c` |
| MAC 发送/管理帧 | `wifi/w1/vmac/wifi_mac_xmit.c` |
| MAC 接收/解析 | `wifi/w1/vmac/wifi_mac_recv.c` |
| STA/连接/MLME | `wifi/w1/vmac/wifi_mac_sta.c` |
| 扫描 | `wifi/w1/vmac/wifi_mac_scan.c` |
| 省电/WOW/UAPSD | `wifi/w1/vmac/wifi_mac_power.c` |
| P2P/WFD/NOA | `wifi/w1/vmac/wifi_mac_p2p.c` |
| 加密/CAM | `wifi/w1/vmac/wifi_mac_encrypt.c`、`wifi/w1/vmac/crypto/` |
| cfg80211/vendor 命令 | `wifi/w1/vmac/wifi_cfg80211.c` |
| 速率控制 | `wifi/w1/vmac/rc80211_minstrel*.c` |
| 模块入口/初始化 | `wifi/w1/vmac/wifi_hal_platform.c` |
| 产测/私有 ioctl | `wifi/w1/vmac/wifi_pt_*.c`、`wifi/w1/vmac/wifi_iwpriv_cmd.c` |
| W1 固件静态数组 | `wifi/w1/common/fucode_em4.h` |
| RF/驱动配置 | `wifi/w1/vmac/aml_wifi_rf*.txt`、`wifi/w1/vmac/aml_wifi_drv_cfg_0.conf` |

---

## 13. 重构前必须完成的确认项（历史清单）

> 这些确认项已在后续 Stage A–I 中完成，结果见 [CAPABILITY_MATRIX.md](../wifi/w1/mac80211/CAPABILITY_MATRIX.md)。以下内容仅保留作为基线记录。

- [ ] 在 W1 实机上确认当前 `fucode_em4.h` 对应的固件版本/下载流程可复现；
- [ ] 确认 mac80211 最小 PoC 需要的固件命令集合（STA add/remove、channel、scan、key、TX/RX）；
- [ ] 确认 W1 TX descriptor 能否由 mac80211 `ieee80211_tx_info` 完整映射；
- [ ] 确认 RX 私有描述符到 `ieee80211_rx_status` 的字段映射；
- [ ] 确认硬件 CAM/加密是否可以由 mac80211 软件加密替代；
- [ ] 确认 SDIO 共享层与 BT 的上下电、suspend/resume、EFUSE 读取时序；
- [ ] 决定是否将内嵌固件迁移到 `/lib/firmware/aml/` 的 `request_firmware()` 路径；
- [ ] 保留 `vmac` legacy 模块作为回退，不要在同一次提交中切换生产默认驱动。
