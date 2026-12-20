# Detailed Analysis of the Current W1 WiFi Driver (Pre-Refactoring Baseline, Historical Reference)

> Recorded: 2026-12-18; Historical annotation: 2026-12-20
> **Important**: This document describes the legacy `vlsicomm`/vmac driver **before the mac80211 refactoring**. The related `vlsicomm.ko`, embedded firmware `fucode_em4.h`, `crypto/`, `rc80211_minstrel*`, etc. have been removed in Stage E. For the current W1 WiFi implementation, see [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) and [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md); this document is retained only as a refactoring baseline and historical comparison.
> Analysis scope: pre-refactoring `aml_bt_modern/wifi/w1/` (focus on `wifi/w1/vmac`).

---

## 1. Overall Conclusion

Before the refactoring, W1 WiFi was a vendor vmac driver ported from `w1-aml/project_w1`, not a mac80211 driver:

- It uses `cfg80211` to register `wiphy`/`net_device`;
- However, most logic—scanning, connection, authentication, association, MLME, rate control, aggregation, encryption, P2P, AP, power saving, etc.—is implemented internally by the driver's `wifi_mac_*` and `wifi_drv_*`;
- SDIO access and firmware/HAL protocols are Amlogic private implementations;
- The codebase is large, has much global state and many historical compatibility branches, and still contains a lot of Android/vendor code and old-kernel conditionals;
- It is suitable as a foundation for a "modern API style refactoring", but changing to mac80211 requires rewriting the host MAC/MLME layer, reusing only the low-level SDIO/HAL/firmware/power/calibration capabilities.

---

## 2. Source Size, Build, and Modules

### 2.1 Directory and Size

Path: `wifi/w1/vmac`

- About 162 files, 141 `.c/.h` files, and about 91,302 lines of C/H code (including `crypto/` and header files).
- Main file sizes:

| File | Lines | Purpose |
|---|---:|---|
| `wifi_cfg80211.c` | 7274 | cfg80211 ops, vendor commands, wiphy/netdev registration |
| `wifi_mac_recv.c` | 5128 | host MAC receive parsing, management frame/data frame processing |
| `wifi_mac_if.c` | 4526 | MAC layer external entry points, TX/RX entry points, interface lifecycle |
| `wifi_mac_xmit.c` | 3931 | MAC layer transmission, frame construction/management frames |
| `wifi_hal.c` | 3656 | HAL core, TX/RX threads, HAL/driver callbacks |
| `wifi_drv_xmit.c` | 3247 | driver-layer TX queue, WMM, A-MPDU, retransmission |
| `wifi_mac_sta.c` | 2448 | STA table, connect/disconnect, management frame state machine |
| `wifi_mac_scan.c` | 2325 | scan state machine, Probe Request/Response handling |
| `wifi_hal_cmd.c` | 2223 | firmware commands, STA/key/channel/RF/calibration commands |
| `wifi_hal_platform.c` | 1210 | platform initialization, firmware download, RF/clock, module parameters |
| `w1_sdio/w1_sdio.c` | 1529 | `aml_sdio.ko`: SDIO driver, power, EFUSE, BT sharing |
| `wifi_sdio.c` | 2181 | vlsicomm-side SDIO/HIF adaptation, PMU configuration, scatter requests |

Other important modules:

- `wifi_hal_txdesc.c`: TX descriptor construction;
- `wifi_hif.c`: HIF command/event FIFOs, TX/RX scheduling;
- `wifi_mac_power.c`: power saving, U-APSD, WOW, PS Poll, Null Data;
- `wifi_mac_p2p.c`: P2P/WFD, NOA/OppPS;
- `wifi_mac_encrypt.c` + `crypto/`: WEP/TKIP/CCMP/CMAC/WPI/SHA/AES implementation;
- `rc80211_minstrel*.c`: built-in minstrel rate control;
- `wifi_mac_amsdu.c`: A-MSDU;
- `wifi_pt_*.c`, `wifi_iwpriv_cmd.c`: production testing/private ioctl/private commands;
- `wifi_drv_capture.c`, `wifi_drv_statistic.c`: packet capture statistics/debugging.

### 2.2 Module Structure

Before the refactoring, the build produced two modules:

1. `aml_sdio.ko`
   - Source file: `w1_sdio/w1_sdio.c`
   - Responsibilities: register `sdio_driver`, manage SDIO func1..7, low-level CMD52/CMD53/block transfer, shared SDIO function pointers, DMA buffers, EFUSE, PMU power-on/power-off, BT/WiFi shared flags.
   - Exports many GPL symbols and global state (see Section 9).

2. `vlsicomm.ko`
   - Source files: `vmac/*.c` + `vmac/crypto/*.c` (the Makefile also wildcards `rf_t9026/*.c`, but that directory no longer exists)
   - Actually contains: HAL, HIF, MLME/MAC, TX/RX, cfg80211, rate control, encryption, P2P, power saving, production testing, debugging.
   - The `SDIO_BUILD_IN` path in `wifi_sdio.c` shares `w1_g_w1_hwif_sdio` with `aml_sdio.ko`.

`wifi_sdio.c` also contains an independent SDIO driver implementation under `#ifndef SDIO_BUILD_IN`, but the current Makefile defines `-DSDIO_BUILD_IN`, so that branch does not participate in the current build.

### 2.3 Key Build Macros

Current main configuration of `wifi/w1/vmac/Makefile`:

- `-DCONFIG_SDIO_IF`, `-DSDIO_BUILD_IN`: use the shared SDIO layer in `aml_sdio.ko`;
- `-DHAL_FPGA_VER`, `-DFPGA`: enable the FPGA/real-hardware HAL path rather than `HAL_SIM_VER`;
- `-DPROJECT_W1`: W1 firmware/memory layout;
- `-DRF_T9026`, `-DUSE_T902X_RF`: RF configuration;
- `-DCONFIG_AML_CFG80211`, `-DCONFIG_P2P`, `-DCONFIG_WFD`: cfg80211/P2P;
- `-DCONFIG_MAC_SUPPORT`: MAC/EFUSE support;
- `-DCONFIG_CONCURRENT_MODE`, `-DSRAM_CONCURRENT`;
- `-DAML_WPA3`, `-DDYNAMIC_BW`, `-DCTS_VERIFIER_GAS`, `-DFW_RF_CALIBRATION`;
- `-DWIFI_CAPTURE`: packet capture/debugging;
- `vmac1` defaults to `p2p-dev-wlan0`.

The build still uses a large amount of `EXTRA_CFLAGS`, an old-style Makefile, and `create_version_file.pl` to generate `print_version.c`, and has not been fully converted to the modern Kbuild variable style.

---

## 3. Startup and Initialization Flow

### 3.1 `aml_sdio.ko` Loading

Entry: `w1_sdio/w1_sdio.c`

```text
aml_w1_sdio_insmod()
  -> aml_init_wlan_mem()           // preallocate TX desc/RX buffer
  -> w1_aml_w1_sdio_init()
       -> kzalloc(sdio_dma_buf[func])  // multiple SDIO DMA bounce buffers
       -> sdio_register_driver(&aml_w1_sdio_driver)
```

`aml_w1_sdio_probe()` is triggered for all functions on the SDIO card:

- First call `aml_w1_sdio_sync_bt_func()` to find and enable func5, saving it to `w1_g_w1_hwif_sdio.sdio_func_if[SDIO_FUNC5]`;
- For func5 itself, return `-ENODEV`; it is not bound as an ordinary WiFi function by `aml_sdio.ko`;
- For func1/2/3/4/6/7, call `sdio_enable_func`, set block size 512, and save `sdio_func_if[func->num]`;
- When func1..func7 are all available, call `aml_w1_sdio_init_ops()`:
  - fill `w1_g_w1_hif_ops` callbacks such as `hi_bottom_read/write`, `hi_read_reg32`, `hi_write_sram`, `hi_get_scatreq`, `hi_rcv_frame`, `bt_hi_*`, `hif_suspend`;
  - set `w1_w1_sdio_after_porbe = 1`.

Key shared variables:

- `w1_g_w1_hwif_sdio`: all SDIO function pointers and HIF state;
- `w1_g_w1_hif_ops`: low-level access ops shared by WiFi/BT;
- `w1_w1_sdio_after_porbe`, `w1_w1_sdio_driver_insmoded`, `w1_wifi_in_insmod`, `w1_wifi_in_rmmod`, `w1_wifi_hal_probe_done`;
- `w1_host_wake_w1_req`, `w1_host_suspend_req`, `w1_host_resume_req` (registered by the vlsicomm HAL);
- `w1_aml_wifi_sdio_power_lock/unlock()`, protecting WiFi/BT power state during SDIO access;
- `w1_wifi_sdio_access`, controlling whether SDIO access is allowed during firmware recovery.

### 3.2 `vlsicomm.ko` Loading

Entry: `wifi_hal_platform.c::aml_insmod()`

```text
aml_insmod()
  -> read module parameters; if wifi_init_disable=1 return directly (BT-only debug mode)
  -> print_driver_version()
  -> aml_sdio_init()
       -> power-on GPIO/power sequence
       -> ensure aml_sdio driver is registered and wait for func1/2/7 to be ready
       -> w1_set_wifi_bt_sdio_driver_bit(POWER_ON, WIFI)
       -> hal_init_priv()
       -> hal_create_thread()        // 4 kthreads
       -> vm_cfg80211_set_parent_dev()
       -> aml_sdio_calibration()
       -> config_pmu_reg(ON)
       -> callback->dev_probe()      // drv_dev_probe()
       -> hi_enable_scat()/aml_sdio_enable_irq(func1)
```

`hal_init_priv()` / `hal_ops_attach()` register the HAL callbacks on the driver side and set:

- `w1_host_wake_w1_req = hal_wake_fw_req`;
- `w1_host_suspend_req = aml_sdio_pm_suspend`;
- `w1_host_resume_req = aml_sdio_pm_resume`;
- `hal_get_drv_func()` returns `hal_call_back_table`.

`hal_create_thread()` creates four kernel threads:

- `work_thread amlwifi` (HAL work task);
- `rx_proc amlwifi` (RX FDB parsing);
- `txok amlwifi` (TX completion processing);
- `hi_irq amlwifi` (interrupt/task processing).

The threads use old-style constructs such as `down_interruptible`, semaphores, `kthread_run`, `complete_and_exit`/`kthread_complete_and_exit`, and are key cleanup targets during refactoring.

### 3.3 `drv_dev_probe()` Device-Side Initialization

Entry: `wifi_drv_main.c::drv_dev_probe()`

```text
drv_dev_probe()
  -> hal_probe()
       -> hal_download_wifi_fw_img()
       -> hal_host_init()
       -> hal_tx_desc_init()
  -> aml_wifi_set_mac_addr()
  -> aml_driv_attach(drv_priv, wm_mac)
  -> wifi_mac_entry(wm_mac, drv_priv)
  -> create vmac0/vmac1 (default wlan0 / p2p-dev-wlan0)
  -> wifi_mac_sta_attach()
  -> register_inetaddr_notifier/register_inet6addr_notifier
  -> drv_hal_enable_coexist(...)
  -> register_netdevice(wlan0 / vmac1)
```

`hal_call_back_table` (`wifi_drv_main.c`) binds HAL callbacks to the driver:

- `intr_tx_handle`, `intr_tx_ok_timeout`, `intr_tx_pkt_clear`
- `intr_rx_handle`
- `intr_bcn_send`, `intr_dtim_send`, `intr_ba_recv`
- `intr_gotodeepsleep`, `intr_gotowakeup`
- `intr_p2p_opps_cwend`, `intr_p2p_noa_start`
- `intr_ba_recv`, `intr_tx_nulldata_handle`, `intr_beacon_miss_handle`
- `drv_intr_bt_info_change`, `drv_pwrsave_wake_req`
- `dev_probe` / `dev_remove`, etc.

---

## 4. Firmware, RF Configuration, and EFUSE

### 4.1 Main WiFi Firmware

Unlike the Bluetooth firmware, the W1 WiFi main firmware is currently a **static array compiled into the driver**:

- `wifi/w1/common/fucode_em4.h` (about 1.1 MB):
  - `static unsigned char fwICCM[] = { ... }`
  - `static unsigned char fwDCCM[] = { ... }`
- `wifi_hal_platform.c::hal_download_wifi_fw_img()` directly references `fwICCM`/`fwDCCM`:
  1. configure MAC/SRAM function address windows;
  2. disable PHY reset/set BB PLL/system clock;
  3. download ICCM (`PROJECT_W1`: `ICCM_ROM_LEN=96K`, `ICCM_RAM_LEN=64K`, total `ICCM_ALL_LEN=160K`);
  4. download DCCM in blocks (`DCCM_LEN=48K`);
  5. clear SRAM, configure firmware area, start RISC-V CPU (`RG_WIFI_CPU_CTRL bit16`, clear reset in `RG_PMU_A22`);
  6. optional `ICCM_CHECK` read-back verification.

Implications for refactoring:

- The main firmware currently does not use `request_firmware()`, but is an embedded array;
- If building a modern driver, consider extracting the firmware to `/lib/firmware/aml/w1_wifi_fw.bin` and loading it with `request_firmware()`, or at least keep it embedded during early refactoring to ensure compatibility;
- The `ICCM_ROM/ICCM_RAM/DCCM` layout and startup register sequence must remain unchanged.

### 4.2 RF Configuration

`wifi_hal_cmd.c::get_cali_param()` uses the standard `request_firmware()`:

- First read the EFUSE chip ID;
- Request `aml/aml_wifi_rf_%04x.txt`;
- Fall back by module vendor to `aml_wifi_rf_iton.txt` / `aml_wifi_rf_ampak.txt` / `aml_wifi_rf_fn_link.txt` / `aml_wifi_rf.txt`;
- Parse calibration parameters, power tables, CCA ED, RF count, etc.;
- There are other `request_firmware()` calls for RF/calibration configuration.

### 4.3 `aml_wifi_drv_cfg_0.conf` and File Access (Important Finding)

Currently, almost the entire generic file read/write implementation in `wifi_common.c` is placed under old-kernel conditions:

- `retriveFromFile()` directly returns `0` when `LINUX_VERSION_CODE >= 5.15`;
- `storeToFile()` does not actually write on `>=5.15` and returns `0`;
- The entire `wifi_drv_config.c::drv_cfg_load_from_file()` is wrapped in `#if (LINUX_VERSION_CODE < 5.15)` and directly returns `0` on 5.15;
- RF result/packet capture file writing in `wifi_cfg80211.c` also relies heavily on the old-kernel `filp_open` path.

Practical impact:

- Although `aml_wifi_drv_cfg_0.conf` is installed into the firmware directory by CoreELEC, the current 5.15 driver path likely does not actually read it;
- The `WIFIMAC_PATH` file read/write path for the MAC address is invalid on 5.15; currently it mainly relies on EFUSE/default/random logic (needs confirmation on real hardware);
- `wifi_capture` and private debug file output paths basically do not work on 5.15;
- This is a part that needs priority replacement during refactoring: firmware/RF/board-level configuration should uniformly go through `request_firmware()`, DT/nvmem/EFUSE, and debugfs, rather than in-kernel `filp_open`.

### 4.4 EFUSE/MAC

- `wifi_hal_platform.c::aml_wifi_set_mac_addr()` first tries `wifi_get_mac()`/`aml_read_macaddr_from_file(WIFIMAC_PATH)`;
- Then reads EFUSE (`efuse_manual_read(0x1/0x2)`) to assemble the MAC;
- On failure, derives a random MAC from `get_jiffies_64()`;
- The old code also tries to write back to `WIFIMAC_PATH`, but that write-back path is invalid on 5.15.

---

## 5. SDIO/HIF/HAL Data Path

### 5.1 SDIO Function Assignment (Current W1 Configuration)

As seen from `w1_sdio.c` and `wifi_sdio.c`:

- func0: SDIO CCCR/CMD52 control;
- func1: register window, PMU host request (`0x221`/`0x231`), SDIO status (`0x23c`);
- func2: WiFi SRAM window;
- func4: TX scatter/data;
- func5: BT shared function (synchronized and enabled by `aml_sdio.ko`);
- func6: RX frame/data;
- func7: WiFi/BT related function window (current WiFi initialization requires func7 to exist).

`aml_w1_sdio_bottom_read/write()` is responsible for:

- checking `w1_wifi_sdio_access`;
- calling `w1_aml_wifi_sdio_power_lock/unlock()`;
- calling `w1_host_wake_w1_req()` to confirm WiFi firmware is accessible;
- reading func1 `0x23c` to check FW status (`0xF` means the chip is not powered on/not responding, `6` is the normal state);
- `sdio_claim_host()` + CMD52/CMD53/dma buffer;
- maintaining `AML_W1_BT_WIFI_MUTEX` to avoid simultaneous WiFi/BT access to shared SDIO.

### 5.2 HIF Ops

`aml_w1_sdio_init_ops()` fills `w1_g_w1_hif_ops` with:

- `hi_bottom_read/write`/`hi_bottom_read8/write8`;
- `hi_read_reg8/write_reg8/read_reg32/write_reg32`;
- `hi_write_cmd` (write command FIFO);
- `hi_write_sram/read_sram`;
- `hi_write_word/read_word`;
- `bt_hi_write/read_sram/word`;
- `hi_enable_scat/cleanup_scat/get_scatreq`;
- `hi_rcv_frame`;
- `hif_suspend`.

On top of this, `wifi_hif.c` implements:

- `CmdDownFifo` command FIFO (`hi_push_down_fifo()`);
- `fw_event_to_driver` event FIFO;
- TX scheduling `hi_tx_frame()`/`hal_tx_frame()`;
- TX completion processing;
- RX FDB ring reading.

### 5.3 HAL Threads and Interrupts

The HAL uses:

- `hal_irq_top()`: hard IRQ, only `up()` the semaphore to wake `hi_irq_thread`;
- `hal_rx_thread()`: reads `HW_RxDescripter_bit` private header + 802.11 frame from `hif->rx_fifo` (FDB/FDH/FDT/FDN);
- `hal_soft_rx_cs()`: checks MIC/keymiss/ICV/checksum, calls `intr_rx_handle`;
- `hal_txok_thread()`: processes TX completion events;
- `hal_work_thread()`: HAL work task.

`hal_soft_rx_cs()` on the `HAL_FPGA_VER` path:

- skips `HW_RxDescripter_bit`;
- checks `mic_err`/`keymiss_err`/`icv_err`;
- obtains the vmac ID from `RxA1match_id`/`bssidmatch_id`;
- calls `intr_rx_handle(drv_priv, skb, RSSI, rate, bw, channel, aggr, vid, keyid)`.

---

## 6. TX Path

### 6.1 Driver/MAC Layer Entry Points

Entry points are in `wifi_mac_if.c`:

- `wifi_mac_tx_send()`: data frame transmission;
- `wifi_mac_tx_mgmt_frm()`: management frame transmission;
- `wifi_mac_tx_complete()`/`wifi_mac_tx_status()`: completion/status handling.

Approximate path:

```text
netdev xmit
  -> wifi_mac_tx_send()
     -> wifi_mac_encap()/wifi_mac_build_txinfo()  // construct 802.11 frame/encryption/AMPDU marking
     -> drv_tx_start()/drv_send()                 // wifi_drv_xmit.c
        -> drv_tx_normal() or drv_tx_send_ampdu()
           -> drv_to_hal()                        // convert to hi_agg_tx_desc / hi_tx_priv_hdr
              -> hal_fill_agg_start()             // wifi_hal.c
              -> hal_tx_frame()                   // assemble SDIO scatter/TX queue
                 -> hif->hif_ops.hi_send_frame()  // SDIO func4 scatter transmit
```

### 6.2 Driver-Layer TX Scheduling

`wifi_drv_xmit.c` implements:

- 8 WMM/management queues and TX scoreboard;
- `drv_tx_prepare()`: constructs `drv_txdesc` according to rate control/retries/power/protection mode;
- `drv_tx_send_ampdu()`: collects pending MPDUs by TID, waits for batches according to `cfg_ampdu_subframes`, then hands off to HAL;
- `drv_tx_normal()`: single-frame transmission for non-aggregated frames;
- `drv_to_hal()`: converts `drv_txdesc` to `hi_agg_tx_desc` / `hi_tx_priv_hdr`, requests TX pages via `hal_fill_agg_start()`;
- `drv_tx_complete()`: fills back status based on HAL TX completion and notifies MAC.

### 6.3 HAL TX Descriptor

`wifi_hal_txdesc.c::hal_tx_desc_build()` fills `hi_agg_tx_desc`/`hi_tx_priv_hdr` into the hardware TX descriptor, including:

- rate/MCS/VHT, bandwidth, short GI, preamble, LDPC, STBC;
- ack policy/blockack/noack, RTS/CTS, ACK timeout, duration;
- STA ID, TID, KeyID, EncryptType, replay/counter;
- MPDU length/page, aggregation delimiter, burst;
- TX power, color/beamforming, etc.

This layer is tightly bound to W1's private hardware protocol, but it is also the core that needs to be reused in the mac80211 refactoring: only translate mac80211's `ieee80211_tx_info`/`ieee80211_sta` information into these fields, rather than keeping the old MAC layer.

---

## 7. RX Path

### 7.1 HAL RX

`hal_rx_thread()` reads the `HW_RxDescripter_bit` private header from the host RX FIFO:

- verify whether `RxLength` exceeds the remaining space in the ring;
- check `upload2host_flag`;
- handle FDB face FDH/FDT/FDN ring buffers;
- copy private header + MPDU into skb;
- call `hal_soft_rx_cs()`.

### 7.2 Driver/MAC RX

`wifi_drv_main.c::drv_intr_rx_ok()`:

- looks up the RX rate token table to fill `wifi_mac_rx_status` (RSSI, rate, bw, channel, TSF, vmac id, keyid);
- calls `wifi_mac_rx_complete()`.

`wifi_mac_if.c::wifi_mac_rx_complete()`:

- verifies the minimum frame length;
- looks up STA/interface;
- updates RSSI/SNR/rate;
- handles beacon average RSSI, automatic gain, power control, roaming;
- checks U-APSD/PS end;
- calls `drv_ops.rx_proc_frame()` to enter `wifi_drv_recv.c`'s A-MPDU/reorder/BA processing, and finally `wifi_mac_recv.c::wifi_mac_input()` parses the 802.11 protocol and delivers to netdev.

Differences between the current RX path and mac80211:

- The private `HW_RxDescripter_bit` needs to be converted to `ieee80211_rx_status`;
- A-MPDU reorder/BA scoreboard is maintained by `wifi_drv_recv.c` itself;
- 802.11 management/data parsing is done by `wifi_mac_recv.c` itself and cannot be fed directly into mac80211 at the same time.

---

## 8. MLME, Scanning, Connection, P2P, Rate Control, and Security

### 8.1 Scanning

`wifi_mac_scan.c`:

- maintains its own `wifi_mac_scan_state`, scan SSID matching, BSS sorting/caching, roaming candidates;
- uses `wifi_mac_start_scan()`/`wifi_mac_scan_rx()`/`wifi_mac_end_scan()`;
- controls firmware scanning/channel via HAL commands such as `phy_scan_cmd()`/`phy_switch_chan()`;
- scan results are reported by `wifi_cfg80211.c` via `cfg80211_inform_bss*()`;
- supports active scanning, Probe Request/Response, scan timeout, channel switching, GAS/P2P scan assistance.

### 8.2 Connection/MLME

`wifi_mac_sta.c` implements by itself:

- `wifi_mac_connect()`, `wifi_mac_sta_connect()`;
- Auth/Assoc/Deauth/Disassoc state handling;
- STA table, BSS, reconnect, timeout, roaming;
- connection results are reported by `wifi_cfg80211.c` via `cfg80211_connect_result()/cfg80211_connect_bss()/cfg80211_disconnected()`.

`wifi_cfg80211.c` registers cfg80211 with `wiphy_new(&vm_cfg80211_ops, ...)`, but its ops' `connect/scan/assoc/...` still call the driver's own MLME.

### 8.3 P2P/AP/Concurrency

- `wifi_mac_p2p.c`: P2P/WFD IE, P2P Device/GO, NOA/OppPS;
- `wifi_mac_beacon.c`: AP beacon/Dtim/Beacon transmission;
- `wifi_mac_concurrent.c`: STA+AP/P2P concurrency, channel switching/VSDB;
- `wifi_mac_monitor.c`: monitor/PGo virtual interface creation;
- `wifi_cfg80211.c`: `remain_on_channel`, `mgmt_tx`, `start_p2p_device`, `start_ap`, `change_beacon`, etc.

### 8.4 Rate Control

- `rc80211_minstrel.c`, `rc80211_minstrel_ht.c`, `rc80211_minstrel_init.c` are vendor's built-in minstrel implementation;
- `wifi_mac_rate.c`/`wifi_drv_xmit.c` use it to select rate/MCS/retry;
- `wifi_hal_txdesc.c` writes the selection result into the W1 TX descriptor.

### 8.5 Encryption/Keys

`wifi_mac_encrypt.c` + `crypto/`:

- supports ciphers such as NONE/WEP/TKIP/CCMP/CMAC/WPI;
- software implementation of TKIP MIC/CCMP, etc. (the crypto folder contains AES/CCM/GCM/SHA);
- also sends key/CAM table commands to HAL (`phy_clr_key`, `phy_set_cam_mode`, `phy_set_rekey_data`, `phy_register_sta_id`, etc.);
- `wifi_hal_cmd.c` constructs key commands and configures station ID/AID/MAC/encrypt flags.

For the mac80211 refactoring, security is a key mapping point: it must be confirmed whether the W1 hardware CAM must be involved, or whether encryption can be done entirely by mac80211 software.

### 8.6 Power Saving/WOW/suspend

`wifi_mac_power.c` implements:

- STA powersave/network sleep/full sleep;
- U-APSD, PS-Poll, Null Data, DTIM/beacon miss;
- WOW suspend/resume;
- TX buffer queues and wakeup flow.

`wifi_cfg80211.c`'s `.suspend`/`.resume` calls `wifi_mac_pwrsave_wow_suspend/resume()`, using `wifi_mac_pwrsave_wowlan` and custom suspend state rather than the modern mac80211 suspend flow.

---

## 9. WiFi/BT Sharing and PMU Coordination

### 9.1 Shared SDIO Layer

`aml_sdio.ko` is the SDIO foundation shared by WiFi/BT:

- `w1_g_w1_hwif_sdio` stores the `sdio_func *` for func1..7;
- `w1_g_w1_hif_ops` exports low-level access;
- `w1_set_wifi_bt_sdio_driver_bit()` maintains the WiFi/BT alive bitmap; the SDIO driver is truly unregistered only when both sides have been unloaded;
- `w1_aml_wifi_sdio_power_lock/unlock()` serves as power/access mutual exclusion;
- `w1_host_wake_w1_req()` can be registered by vlsicomm as `hal_wake_fw_req()` to wake WiFi firmware before SDIO access;
- `w1_host_suspend_req`/`w1_host_resume_req` are provided by vlsicomm;
- `w1_wifi_sdio_access` controls whether access is allowed during FW recovery;
- `w1_w1_sdio_after_porbe`/`w1_w1_sdio_driver_insmoded` indicate shared SDIO driver state.

Note: Currently, the `aml_bt_sdio` side (BT driver) also depends on this shared SDIO layer; the mac80211 refactoring cannot simply fully privatize the SDIO driver, otherwise W1 BT startup will be affected.

### 9.2 PMU/Coexistence Registers

`wifi_sdio.c::config_pmu_reg(bool is_power_on)`:

- configures `RG_PMU_A12/A14/A16/A17/A18/A20/A22/AON30`, etc.;
- sets the PMU target state via `SDIO_FUNC1 0x221` (`RG_SDIO_PMU_HOST_REQ`);
- calls `wifi_mac`/HAL PMU/firmware handshake during power-on/power-off.

`wifi_hal.c`:

- `hal_wake_fw_req()`: handshakes with the shared SDIO layer via `w1_host_wake_w1_req`;
- `hal_check_fw_wake()`/`hal_get_fw_ps_status()`/`hal_set_fw_wake()`;
- `aml_wifi_bt_coexist_hw_off_start()` etc.: when `bt_coexist=0`, clears `RG_PMU_A16 bit31` and `RG_COEX_WF_OWNER_CTRL bit28`, for BT-only coexistence isolation;
- `wifi_radio_disable` module parameter: at runtime calls `aml_disable_wifi()`/`aml_enable_wifi()`, truly disabling/restoring WiFi PMU/RF;
- `wifi_init_disable` module parameter: skips the full `aml_insmod()` initialization at load time, keeping only `aml_sdio.ko` for BT use (BT-only debugging).

The fate of these diagnostic/debug parameters needs to be decided during refactoring; at minimum they should not become part of the main driver API.

---

## 10. Major Technical Debt and Refactoring Risks

### 10.1 Major Technical Debt

1. **Custom MLME coexisting with cfg80211**: If switching directly to mac80211, it must be completely replaced rather than partially retained.
2. **Much global state and many cross-module symbols**: global variables/function pointers shared such as `w1_g_w1_hwif_sdio`, `w1_g_w1_hif_ops`, `w1_w1_sdio_after_porbe`, `w1_host_*`, `w1_sdio_wifi_bt_alive`.
3. **Complex kernel version conditionals**: many `LINUX_VERSION_CODE < 5.15 / < 4.x` branches; some functionality is actually a no-op on 5.15:
   - file read/write/MAC persistence/driver configuration loading are compiled out;
   - RF result and packet capture file write paths are invalid.
4. **Embedded firmware**: `fucode_em4.h` is compiled into `vlsicomm.ko` as a 1.1 MB static array, which does not conform to the standard `request_firmware()` model.
5. **Huge built-in protocol stack**: `wifi_mac_recv.c`, `wifi_mac_if.c`, `wifi_mac_xmit.c`, `wifi_mac_sta.c`, `wifi_mac_scan.c`, `wifi_mac_power.c`, etc. total tens of thousands of lines and cannot simply be kept running in parallel under mac80211.
6. **Asynchronous/thread model**: 4 kthreads + semaphores + multiple spinlocks/tasklets/work; complex lifecycle; high risk in module unload/hotplug/recovery paths.
7. **Mixed debugging/production testing/private ioctl**: `wifi_pt_*`, `wifi_iwpriv_cmd.c`, `wifi_drv_capture.c`, `wifi_android.c` are coupled with production paths.
8. **Android/old platform paths**: many conditional branches such as `CONFIG_HAS_WAKELOCK`, `CONFIG_AML_PLATFORM_ANDROID`, `CONFIG_GXL`, `HAL_FPGA_VER`/`HAL_SIM_VER`.
9. **Historical MAC interface naming behavior**: the driver defaults to `vmac1="p2p-dev-wlan0"`, which conflicts with mac80211 managing the P2P device interface itself; it should be removed during refactoring or decided by user space.
10. **Tight coupling of Power/PMU/BT coexistence**: W1 BT depends on WiFi PMU handshake, SDIO power lock, and WiFi-side firmware loading first; it cannot be split as just an ordinary WiFi driver.

### 10.2 Direct Risks During mac80211 Refactoring

- W1 firmware may not accept unencrypted/encrypted frames, STA registration, and BA negotiation generated by mac80211;
- TX descriptor semantics do not fully match mac80211 `ieee80211_tx_info` (rate/retry/ack/aggregation/encryption);
- RX descriptor needs mapping to `ieee80211_rx_status`, and the old `wifi_mac_recv.c` handles too much parsing;
- Scanning: the interaction between `phy_scan_cmd()`/channel switching and mac80211 SW scan needs real hardware testing;
- Power saving: the old W1 powersave/WOW/UAPSD conflicts with the mac80211 PS state machine;
- Interface creation: the old driver creates `wlan0`/`vmac1` and multiple wiphys itself; mac80211 uses `ieee80211_alloc_hw` + `add_interface`;
- BT compatibility: mac80211 driver load/unload order must not break shared handshakes such as `w1_host_wake_w1_req`.

---

## 11. Refactoring Split Towards mac80211

### 11.1 Reusable W1 Foundations

- SDIO bus access, function mapping, and retry/error handling;
- Firmware download register sequence and CPU start sequence (reuse after switching to `request_firmware()`);
- RF configuration file parsing and calibration parameters;
- EFUSE/MAC reading (change to DT/nvmem/EFUSE standard path);
- PMU/AON/BT shared power handshake;
- TX/RX private descriptor format definitions;
- HAL register/command encoding.

### 11.2 Old MAC Layer to Replace/Remove

- `wifi_cfg80211.c`'s `cfg80211_ops` implementation;
- `wifi_mac_if.c`/`wifi_mac_xmit.c`/`wifi_mac_recv.c`/`wifi_mac_sta.c`/`wifi_mac_scan.c`/`wifi_mac_power.c`/`wifi_mac_p2p.c`/`wifi_mac_beacon.c`/`wifi_mac_concurrent.c`;
- `rc80211_minstrel*`;
- `wifi_mac_encrypt.c` + `crypto/` (depends on whether hardware CAM or mac80211 software encryption is used);
- the private retransmission/aggregation scheduling part of `wifi_drv_xmit.c`;
- the private A-MPDU reorder/BA part of `wifi_drv_recv.c` (switch to mac80211 BA/reorder, or map according to hardware capability).

### 11.3 Recommended Refactoring Order

1. Solidify the SDIO/HAL/firmware/power boundaries; first extract a reusable HAL API;
2. Write a minimal `w1_mac80211` STA PoC (SW scan + SW MLME + `tx`/`rx` + `sta_add/state` + `set_key`);
3. Verify frame format via packet capture/real-hardware ping;
4. Then add AP/P2P/aggregation/powersave/BT PM;
5. Finally remove the old `vmac` code, keeping the legacy branch until mac80211 parity.

For specific phases and acceptance criteria, see [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md).

---

## 12. Key File Index

| Feature | File |
|---|---|
| SDIO device driver/shared functions | `wifi/w1/vmac/w1_sdio/w1_sdio.c` |
| SDIO port/PMU/scatter/ops | `wifi/w1/vmac/wifi_sdio.c` |
| HIF command/event/transmit | `wifi/w1/vmac/wifi_hif.c` |
| HAL core/threads/TX-RX | `wifi/w1/vmac/wifi_hal.c` |
| HAL commands/CFG/RF calibration | `wifi/w1/vmac/wifi_hal_cmd.c` |
| HAL platform/firmware download/module parameters | `wifi/w1/vmac/wifi_hal_platform.c` |
| TX descriptor | `wifi/w1/vmac/wifi_hal_txdesc.c` |
| Driver TX/BA/scheduling | `wifi/w1/vmac/wifi_drv_xmit.c` |
| Driver RX/reorder | `wifi/w1/vmac/wifi_drv_recv.c` |
| MAC device/TX-RX entry | `wifi/w1/vmac/wifi_mac_if.c` |
| MAC transmit/management frames | `wifi/w1/vmac/wifi_mac_xmit.c` |
| MAC receive/parsing | `wifi/w1/vmac/wifi_mac_recv.c` |
| STA/connection/MLME | `wifi/w1/vmac/wifi_mac_sta.c` |
| Scanning | `wifi/w1/vmac/wifi_mac_scan.c` |
| Power saving/WOW/UAPSD | `wifi/w1/vmac/wifi_mac_power.c` |
| P2P/WFD/NOA | `wifi/w1/vmac/wifi_mac_p2p.c` |
| Encryption/CAM | `wifi/w1/vmac/wifi_mac_encrypt.c`, `wifi/w1/vmac/crypto/` |
| cfg80211/vendor commands | `wifi/w1/vmac/wifi_cfg80211.c` |
| Rate control | `wifi/w1/vmac/rc80211_minstrel*.c` |
| Module entry/initialization | `wifi/w1/vmac/wifi_hal_platform.c` |
| Production testing/private ioctl | `wifi/w1/vmac/wifi_pt_*.c`, `wifi/w1/vmac/wifi_iwpriv_cmd.c` |
| W1 firmware static array | `wifi/w1/common/fucode_em4.h` |
| RF/driver configuration | `wifi/w1/vmac/aml_wifi_rf*.txt`, `wifi/w1/vmac/aml_wifi_drv_cfg_0.conf` |

---

## 13. Confirmation Items Required Before Refactoring (Historical Checklist)

> These confirmation items were completed in subsequent Stages A–I; see [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) for results. The following content is retained only as baseline records.

- [ ] Confirm on real W1 hardware that the firmware version/download flow corresponding to the current `fucode_em4.h` is reproducible;
- [ ] Confirm the firmware command set required by the minimal mac80211 PoC (STA add/remove, channel, scan, key, TX/RX);
- [ ] Confirm whether the W1 TX descriptor can be fully mapped from mac80211 `ieee80211_tx_info`;
- [ ] Confirm the field mapping from the RX private descriptor to `ieee80211_rx_status`;
- [ ] Confirm whether hardware CAM/encryption can be replaced by mac80211 software encryption;
- [ ] Confirm the power-up/power-down, suspend/resume, and EFUSE read timing between the shared SDIO layer and BT;
- [ ] Decide whether to migrate the embedded firmware to the `/lib/firmware/aml/` `request_firmware()` path;
- [ ] Keep the `vmac` legacy module as a fallback; do not switch the production default driver in the same commit.
