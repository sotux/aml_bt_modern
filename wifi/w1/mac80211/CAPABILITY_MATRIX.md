# W1 WiFi mac80211 Capability Matrix

> Date: 2026-12-19
> Status: Stage A PoC, Stage B, Stage C, Stage D, Stage E, and the VHT/CAM stage **verified on W1 hardware**: STA/AP on 2.4 GHz/5 GHz HT20/HT40 and 1x1 VHT80, WPA2-PSK/CCMP with W1 hardware CAM, WMM/RTS/CTS/short-preamble/retry config, TX ACK status, AP/P2P ROC and P2P device, A-MPDU/Block Ack (TX and RX), mac80211 PS and WoWLAN mapping with shared SDIO GPL bus ops; VHT capability, HT RX LDPC/RX STBC advertising and hardware CAM encryption verified; BT `hci0` stays up while WiFi is active.

## Implemented in `aml_w1_mac80211.ko`

| Area | Implemented | Notes |
|---|---|---|
| SDIO shared core | Yes (Stage D) | Consumes the immutable `aml_sdio.ko` GPL ops table `w1_get_sdio_bus_ops()` (`wake_w1`, PM suspend/resume, power lock, EFUSE/firmware helpers, IRQ number, SDIO func access); never registers a second SDIO driver or touches legacy global state directly. |
| W1 PMU power-on | Yes | Ported from legacy `config_pmu_reg(true)` sequence; calibration then PMU power-on matches legacy probe order. |
| Firmware download | Yes | Loads `aml/w1_wifi_fw.bin` through `request_firmware()`; raw layout is 160K ICCM (96K ROM + 64K RAM, RAM part downloaded) followed by 48K DCCM. Downloads through generic chunked SDIO SRAM writes/window switching, clears SRAM via a zeroed temporary buffer, and keeps the legacy RISC-V boot sequence. |
| Host/HAL init | Yes | Command FIFO, `HW_CONFIG`, RX SRAM base, SDIO misc control, IRQ enable; also sets `RG_WIFI_IF_FW2HST_MASK=0xffffffff`, `MAC_CONTROL|BIT(20)`, and enables `COEXIST_CMD`. |
| RF calibration | Yes | Loads `aml/aml_wifi_rf_<chip_id>.txt`, fallback `aml/aml_wifi_rf.txt`; sends `Cali_Param`, `WF2G_Txpwr_Param`, `WF5G_Txpwr_Param`, `Txpwr_Cffc_Cfg_Param`. |
| DPD calibration | Yes | On connect downloads the 4 KB `MEMDATA` table to `DPD_MEMORY_ADDR` via SDIO func5 and sends a connect channel switch. Required for reliable high-rate TX (without it >=18 Mbps frames fail with `TX_DESCRIPTOR_STATUS_AGED`). The `DPD_CALIBRATION_EVENT` path (re-download + `DPD_MEMORY_CMD`) is implemented for firmware-requested recalibration, but was not emitted during the basic connect test. |
| WiFi MAC address | Yes | Module parameter `mac_addr=...`, otherwise efuse 0x1/0x2, otherwise random locally-administered address. |
| GPIO IRQ | Yes | Uses `wifi_irq_num()` + threaded IRQ, matching legacy `USE_GPIO_IRQ=1`; `aml_sdio` wake callback is installed. |
| mac80211 registration | Yes | 2.4 GHz channels 1-14, 5 GHz channels 36-165, legacy rates 1-54 Mbps, HT 1x1 MCS0-7 (HT20/HT40, SGI20/40) and 1x1 VHT MCS0-9 (VHT80); HT advertises RX LDPC and RX STBC 1-stream; VHT cap `0x00000131` (max MPDU 7991, RX LDPC, short GI 80, RX STBC 1) with highest 390 Mbps; sets wiphy parent via `SET_IEEE80211_DEV()` so ethtool/cfg80211 `get_drvinfo` works. |
| Channel width | Yes | Uses `cfg80211_chan_def` center channel and primary offset (`SW_COFF_*`) for W1 `CHANNEL_SWITCH_CMD`; RX converts W1 center channel back to primary channel for `ieee80211_rx_status`. |
| STA interface | Yes | `add/change/remove_interface`, `config`, `bss_info_changed`, `sta_state` (register/unregister station ID 1). `sta_state` is used without `sta_add`/`sta_remove` (5.15 rejects both being present). |
| SW scan | Yes | Uses mac80211 SW scan; channel switches sent to firmware via `CHANNEL_SWITCH_CMD`. Probe Request/beacons/probe responses observed on 2.4 GHz and 5 GHz. Firmware `MAC_SCAN_CMD` is not required. |
| TX | Yes (Stage B/D/CAM) | Maps legacy, HT and VHT MCS rates, fallback-rate slots, retry count, NoAck, RTS/CTS, short-GI, short-preamble via `wifi_conf_mib`, LDPC flag pass-through, protection/PMF flag; waits for free TX pages and caps in-flight MPDUs (16). Supports single-MPDU and A-MPDU aggregate transmission (up to 6 MPDUs per aggregate, matching W1/BT coexist capability) with legacy delimiter/padding `AGGR_len`, sub-descriptors, `MpduNum`/`aggr_page_num` and composite SDIO FUNC4 write. For `info->control.hw_key` frames maps cipher/key index to descriptor `EncryptType`/`KeyId`, fills `TxOption.PN` from per-STA/group CAM replay counters, and adds WEP/TKIP/CCMP crypto extension length (8/20/16 bytes) to `AGGR_len`/delimiters; `WIFI_IS_PMF` is set only for protected frames without `hw_key`, so mac80211 software-encrypted frames bypass CAM. Reports ACK / no-ACK-transmitted / failure and retry counts through `ieee80211_tx_status_irqsafe()` with `REPORTS_TX_ACK_STATUS`. |
| RX | Yes (Stage B/D/CAM) | Parses W1 RX descriptors into `ieee80211_rx_status` (primary channel/BW, legacy/HT/VHT rate, RSSI, short-GI, decrypt/MIC/ICV/keymiss flags); passes raw 802.11 frames (including A-MPDU MPDUs) to `ieee80211_rx_irqsafe()` where mac80211 performs Block Ack reordering. Hardware CAM decrypted frames (`RxDecryptType != RX_PHY_NOWEP && !keymiss_err`) are marked `RX_FLAG_DECRYPTED|RX_FLAG_IV_STRIPPED|RX_FLAG_MIC_STRIPPED`; key-miss frames are passed raw for mac80211 software fallback; MIC/ICV error frames are dropped. |
| Crypto / hardware CAM | Yes (CAM stage) | `set_key` installs WEP40/WEP104/TKIP/CCMP keys into W1 CAM via `UniCast_Key_Set_Cmd`/`Multicast_Key_Set_Cmd`/`Reset_Key_Cmd` using a 48-entry driver key table and `key->hw_key_idx`; WEP always uses the multicast key table; W1 TKIP key layout (temporal, RX MIC, TX MIC) is reordered from mac80211 layout; peer/group PN counters start at 1 and are updated per TX descriptor. MFP (`IEEE80211_KEY_FLAG_RX_MGMT`) and unsupported ciphers return `-EOPNOTSUPP` so mac80211 keeps software crypto; RX frames with `keymiss_err` also fall back to mac80211 software parsing. WPA2-PSK/CCMP verified with CAM on STA 5 GHz VHT80 and AP 2.4 GHz HT20 (4 MB bidirectional TCP/HTTP MD5 match, disconnect/reconnect key cleanup and reinstall, zero `keymiss/mic/icv` errors). |
| Conf TX / WMM | Yes (Stage B) | `conf_tx` maps mac80211 AC numbering (VO/VI/BE/BK) to W1 AC numbering (BE/BK/VI/VO), converts CW exponents and sends `AC_*_Param_Cmd`; RTS threshold, ERP CTS protection, short preamble, slot time and long/short retry limits are mapped and verified via driver configuration logs. |
| TX status / ACK | Yes (Stage B) | Reports `IEEE80211_TX_STAT_ACK` for acknowledged unicast, `IEEE80211_TX_STAT_NOACK_TRANSMITTED` for successful no-ACK frames, ACK RSSI when valid, and combined long+short retry count. |
| Interface modes / combinations | Yes (Stage C) | Advertises managed, AP, monitor, P2P-client, P2P-GO and P2P-device; declares `ieee80211_iface_combination` with one STA/AP/P2P-client/P2P-GO interface plus one P2P-device on a single channel. P2P-device creation was verified with `iw dev wlan0 interface add ... type __p2pdev`. |
| A-MPDU / Block Ack | Yes (Stage D) | Implements `.ampdu_action` TX_START/TX_OPERATIONAL/TX_STOP and RX_START/RX_STOP, maps `Add_BA_Struct` (`ADDBA_OK_CMD`, initiator/responder roles) and `Delete_TxBA_Struct` (`Del_BA_CMD`), keeps a 64-entry BA table keyed by station MAC/TID, and cleans sessions on station removal/interface stop. TX aggregates QoS frames only when mac80211 marks `IEEE80211_TX_CTL_AMPDU` and a TX BA session is active; non-aggregated fallback remains unchanged. |
| Power save | Yes (Stage D) | Advertises `SUPPORTS_PS`/`PS_NULLFUNC_STACK`; maps `IEEE80211_CONF_CHANGE_PS` to W1 `Power_Save_Cmd` (`PS_DOZE`/`PS_ACTIVE`), W1 PMU `HOST_SLEEP_REQ` and firmware wake callback state machine. mac80211 handles nullfunc/PS-Poll/TIM in software; U-APSD client is not advertised because mac80211 5.15 rejects U-APSD with `PS_NULLFUNC_STACK`. |
| WoWLAN / suspend-resume | Yes (Stage D) | Registers `WIPHY_WOWLAN_ANY/MAGIC_PKT/DISCONNECT/EAP_IDENTITY_REQ/4WAY_HANDSHAKE` with up to 4 patterns of 52 bytes; `.suspend` maps configured associated-STA WoW to `WoW_Enable_Cmd` + `Add_Pattern_Cmd`, `.resume` disables WoW, resyncs W1 RX/TX SDIO pointers via `GET_SDIO_PTR_CMD` and TX done counters; `.set_wakeup` propagates `device_set_wakeup_enable()`. Non-WoW suspend returns 1 so mac80211 performs normal interface deconfigure/restart. SDIO PM suspend/resume callbacks call shared `hif_suspend` and preserve shared BT/PMU sequencing. |
| AP mode | Yes (Stage C) | `start_ap`, `stop_ap`, and `bss_info_changed` (`BSS_CHANGED_BEACON`, `BSS_CHANGED_BEACON_ENABLED`, `BSS_CHANGED_BEACON_INT`, ERP preamble/slot) map to W1 `Bcn_Frm_Addr_Cmd`, `BCNInterval_Cmd` and `Beacon_Enable_Cmd`, plus W1 `TxDescPage`/`OtherTxPage` beacon buffer construction. mac80211 5.15 has no driver `set_beacon`/`change_beacon` callbacks; beacon updates arrive through `BSS_CHANGED_BEACON` and are rebuilt with `ieee80211_beacon_get()`. Verified WPA2-PSK/CCMP AP with wpa_supplicant AP mode: beacon, probe response, auth/assoc, EAPOL/data and 1400-byte ping. |
| P2P / remain-on-channel | Yes (Stage C) | `remain_on_channel` switches the W1 channel and signals `ieee80211_ready_on_channel()`; delayed work signals `ieee80211_remain_on_channel_expired()` and restores the operating channel when associated/AP. `cancel_remain_on_channel` cancels the work and restores the channel without an expiry event. Verified ROC start/expiry and cancellation via `iw dev wlan0 offchannel` and interface-down cancellation. Management/action frames use the normal mac80211 TX path (`w1_tx`); mac80211 5.15 has no separate driver `mgmt_tx` callback. TX status for management frames was verified via wpa_supplicant AP auth/assoc/deauth. |
| AP station/AID lifecycle | Yes (Stage C) | `sta_state` registers/unregisters AP stations using `sta->aid` with `RegStaID_CMD`/`UnRegStaID_CMD`, keeps a MAC-to-AID table, and TX uses the station AID (low byte) for AP unicast, 0 for group/unknown AP frames, and 1 for STA mode. Verified AID 1 on the first client; station unregister on client disconnect and beacon/TIM update were observed. |

## Stage-A hardware verification (2026-12-19)

Tested on CoreELEC 22 (kernel 5.15, W1 combo), with the legacy `vlsicomm` stack subsequently removed in Stage E and only `mac80211` + `aml_w1_mac80211.ko` driving W1 WiFi:

- `iw dev wlan0 scan`: SOTUX-AP on 5 GHz (channels 40/60) and beacons across 2.4/5 GHz received.
- `wpa_supplicant` WPA2-PSK/CCMP: auth, assoc, EAPOL key negotiation, `authorized: yes`, `associated: yes`.
- Static IPv4 + `ping`: 20 pings @0.1 s: 0% loss; 50 x 1400-byte pings @0.1 s at 54 Mbps: 0% loss, 4 tx retries, 0 tx failed; signal about -57 dBm.
- BT coexistence: `hci0` stayed `UP RUNNING PSCAN` during WiFi association/scan; `hcitool scan --flush` worked; no BT errors observed.
- Module unload/reload (`wlan0` down, `rmmod aml_w1_mac80211`) repeated cleanly.
- Driver diagnostics: module parameter `w1_debug=1` logs TX/RX frames, rates, and TX completion status.

Bring-up findings recorded for future work:

- `cfg80211_get_drvinfo` panics from ethtool if `wiphy->dev.parent` is NULL; `SET_IEEE80211_DEV(hw, w1->dev)` is required before registration.
- W1 RX reports protected unicast/multicast frames with `keymiss_err=1` and `decrypt=0` when no CAM key is installed; these frames must reach mac80211 software decryption. Dropping only `mic_err || icv_err` works for CCMP data.
- Without the DPD memory table, high-rate TX (>=18 Mbps) fails with `TX_DESCRIPTOR_STATUS_AGED`; transmitting small frames would hide this. Keep DPD download/connect-event handling.
- `hal_tx_desc_init()` initializes `wifi_conf_mib` and the legacy rate/power tables; it must run after firmware download and before the first TX descriptor build.
- mac80211 `conf_tx` uses `IEEE80211_AC_VO/VI/BE/BK` = 0/1/2/3, while W1 uses BE/BK/VI/VO = 0/1/2/3; map ACs explicitly.
- For 40 MHz the W1 RX descriptor reports the center channel (e.g. 38 for primary channel 40); convert back to the primary channel before filling `ieee80211_rx_status`, otherwise mac80211 drops beacons/probe responses as off-channel.
- W1 `CHANNEL_SWITCH_CMD` takes the center channel and a primary-channel offset (`SW_COFF_U10M/U30M/L10M/L30M`), not just the primary channel number.
- HT rates require the DPD table and per-rate short-GI/bandwidth flags; `iw station dump` is a useful end-to-end check for negotiated MCS/BW/SGI.

## Stage-B hardware verification (2026-12-19)

- **5 GHz HT40**: SOTUX-AP at channel 40 (primary 5200 MHz, center 5190 MHz, width 40 MHz), WPA2-PSK/CCMP; negotiated TX/RX MCS7 40 MHz short GI (`iw station dump`: 150.0 MBit/s), 30 x 1400-byte pings at 0.1 s: 0% loss, beacon RX active.
- **2.4 GHz HT20**: SOTUX-IoT at channel 6 (2437 MHz, width 20 MHz), WPA2-PSK/CCMP; negotiated MCS7 short GI (72.2 MBit/s), short preamble active, ERP CTS protection observed (`cts=1` in TX debug), 30 x 1400-byte pings at 0.1 s: 0% loss.
- **Control paths**: `iw phy <phy> set retry short 3 long 7` produced `retry limits long=7 short=3`; `iw phy <phy> set rts 100` produced `rts=1` in TX descriptor building; `short preamble 0 -> 1` and `slot time` updates observed; WMM `conf_tx` implements the mac80211 VO/VI/BE/BK to W1 BE/BK/VI/VO AC mapping.
- **BT coexistence**: `hci0` stayed up during both 2.4 GHz and 5 GHz WiFi runs.
- **Known scope limits at Stage B**: HT LDPC/STBC/VHT and A-MPDU were not advertised yet, and hardware CAM was not used. These were superseded by later stages: A-MPDU in Stage D, and HT LDPC/RX STBC, 1x1 VHT and hardware CAM in the VHT/CAM stage.

## Stage-C hardware verification (2026-12-19)

- **AP (2.4 GHz HT20)**: `wpa_supplicant` AP mode (`mode=2`, WPA2-PSK/CCMP, channel 6, HT20) on `ap0`; host client associated with `authorized: yes`, `associated: yes`, `tx bitrate 72.2 MBit/s MCS 7 short GI`; 20 x 1400-byte pings at 0.1 s: 0% loss. `iw dev ap0 station dump` showed AID 1, `preamble short`, WMM yes, CTS protection yes.
- **Beacon path**: `iw dev ap0 ap start` with a crafted beacon was observed by a host scan on channel 6 with RSSI -22 dBm, TIM included; `wpa_supplicant` AP beacon updates (including TIM update on station join/leave) were observed in driver logs (`beacon buf len=208`, page 1).
- **AP cleanup**: driving the `ap0` interface down / stopping `wpa_supplicant` produced `beacon disable`/`stop AP` and `unregister sta vid=0 aid=1` cleanly; a subsequent `wpa_supplicant` restart and station reconnect worked.
- **ROC**: `iw dev wlan0 offchannel 2437 1000` produced `ROC chan=6 freq=2437 duration=1000` followed by `ROC expired`; a 5000 ms ROC followed by `ip link set wlan0 down` produced `ROC cancelled` through `cancel_remain_on_channel`.
- **P2P**: P2P-client/P2P-GO/P2P-device interface modes are advertised; `iw dev wlan0 interface add p2p-dev0 type __p2pdev` succeeded and `iw dev` showed a P2P-device wdev. Management frames (auth/assoc/probe response/deauth) were transmitted through the normal mac80211 TX path and returned TX status events to wpa_supplicant.
- **BT coexistence**: `hci0` remained `UP RUNNING PSCAN` while the W1 AP was active.
- **Important AP bring-up finding**: W1 `CHANNEL_SWITCH_CMD` requires `Channel_Switch.res[0] = 1` (soft-AP mode bit) when starting AP; without it the firmware did not transmit beacons. The driver now sets this bit based on `w1->ap_mode`. Also note that `iw ap start` only programs the beacon; authentication/association needs a userspace MLME (wpa_supplicant AP mode or hostapd). Background wpa_supplicant/connman scans temporarily pause AP beacons via mac80211 `BSS_CHANGED_BEACON_ENABLED`; stop/disable WiFi management during beacon-only tests.

## Stage-D hardware verification (2026-12-19)

- **A-MPDU / Block Ack**: mac80211 TX BA and RX BA sessions were established (`ampdu tx start`, `ampdu rx start`, `addba` logs), and A-MPDU aggregates with `n=1..4` returned `TX_DESCRIPTOR_STATUS_OK` (`status=1`) in debug runs. A 4 MB and 16 MB TCP transfer in each direction between W1 AP (`W1TEST`, 2.4 GHz HT20, WPA2-PSK/CCMP) and a Linux host produced identical MD5 checksums (`device→host` and `host→device`), with ping continuing at 0% loss. Limiting aggregates to 6 MPDUs avoids a W1 firmware hang observed with larger aggregate bursts under sustained high-throughput traffic.
- **STA power save**: W1 STA on `SOTUX-IoT` (2.4 GHz, WPA2-PSK/CCMP); `iw dev wlan0 set power_save on` logged `Power_Save_Cmd` `PS_DOZE`/`PS_ACTIVE` transitions and host pings to the device completed 10/10 with 0% loss while power save was enabled; beacons and reboot/assoc traffic stayed functional.
- **WoWLAN**: `iw phy phyX wowlan enable magic-packet disconnect` succeeded and showed the enabled triggers; `.set_wakeup` was invoked. The full system suspend/resume wake-source path was not exercised in the automated session (requires a real suspend/wake event), but the WoW command, pattern, pointer-resync and shared SDIO PM callbacks are implemented.
- **Regression**: W1 AP with `w1_debug=0` remained associated and beaconing during bidirectional bulk traffic; BT `hci0` stayed `UP RUNNING PSCAN` with no BT errors; module unload/reload succeeded cleanly.
- **Firmware file**: `w1_wifi_fw.bin` was extracted from the original embedded arrays (`fwICCM` + `fwDCCM`), installed under `/lib/firmware/aml/`, and loaded via `request_firmware()` on hardware; module probe logged `firmware aml/w1_wifi_fw.bin downloaded`, found device ID `0x0631`, and WiFi scan + BT remained functional.
- **Stage E cleanup**: removed legacy `vlsicomm` sources (`wifi_mac_*.c`, old `wifi_cfg80211.c`, `rc80211_minstrel*`, legacy `wifi_drv_*`/`wifi_hal.c`/`wifi_hal_cmd.c`/`wifi_hif.c`/`wifi_crypto`, Android/old-kernel helpers and old `vmac1` hack). `aml_sdio.ko` and `aml_w1_mac80211.ko` build from the remaining shared headers/SDIO/TX-descriptor files, and CoreELEC `package.mk` builds and installs both modules.

## VHT / CAM hardware verification (2026-12-19)

- **Capability advertising**: `iw phy phy1 info` shows HT RX LDPC and RX STBC 1-stream on 2.4/5 GHz, VHT Capabilities `0x00000131` (max MPDU 7991, RX LDPC, short GI 80, RX STBC 1), 1x1 VHT MCS0-9 and highest 390 Mbps. No TX STBC, VHT160/80+80, beamforming or MAX_AMSDU advertising.
- **STA 5 GHz VHT80**: associated to `SOTUX-AP` at 5200 MHz with `rx bitrate 390.0 MBit/s VHT-MCS 9 80MHz`; CCMP key logs `ucast key ... type=4 idx=0` and `mcast key ... type=4 idx=1`; RX `decrypt=4`, TX `enc=4 kid=0`; 4 MB TCP GET/PUT MD5 matched in both directions; disconnect/reconnect cleared and reinstalled CAM keys; ping 0% loss and `keymiss/mic/icv` counters stayed 0.
- **AP 2.4 GHz HT20**: standalone `wpa_supplicant` AP mode (WPA2-PSK/CCMP, channel 6, 10.42.0.1/24) with a host STA; unicast CAM `sta=1`, multicast CAM `kid=0/2`; 4 MB HTTP GET/PUT MD5 matched in both directions (`box->host` and `host->box`); ping 0% loss; client disconnect cleared pairwise/multicast keys and AP stop issued reset-all-keys.
- **Not hardware-tested**: WEP40/WEP104/TKIP CAM paths (implemented; test APs did not expose these ciphers), MFP/PMF (intentionally software fallback), AP 5 GHz VHT80.
- **Driver note**: `w1_hal_init()` initializes the CAM replay-counter spinlock (`pn_spinlock`) before any key install or TX PN update.

## Not implemented yet

- Explicit FCS error reporting (firmware strips FCS); hardware CAM replay-counter overflow handling and hardware validation of WEP/TKIP keys.
- TX STBC, DCM, VHT160/80+80, beamforming, and 2x2 MIMO (hardware is 1x1).
- U-APSD client mode: mac80211 5.15 rejects U-APSD with `PS_NULLFUNC_STACK`; W1 power save is exposed through the mac80211 PS/nullfunc stack path. Legacy W1 software U-APSD trigger logic is not ported.
- Full system-level WoWLAN wake-source validation (real suspend/wake event), ARP offload and IPv6 neighbor offload.
- `configure_filter` firmware RX filter mapping (`phy_set_rx_filter`), monitor/injection promiscuous modes.
- Deauth/Action frame explicit TX verification beyond AP management status; full P2P GO/client workflow and Wi-Fi Display/NoA firmware commands.
- BT coexistence tuning beyond preserving the shared SDIO/PMU wake callback and enabling `COEXIST_CMD`.

## Build

Stage E removed the legacy `vlsicomm` WiFi stack. CoreELEC `package.mk` now builds the shared `aml_sdio.ko` module and `aml_w1_mac80211.ko`; `modules-load.d` loads `wifi_dummy`, `aml_sdio` and `aml_w1_mac80211`, and `modprobe.d` expresses the `wifi_dummy`/`aml_sdio` soft dependency. `wifi/w1/vmac/` retains only the shared SDIO/PMU implementation, the shared HAL headers, `wifi_hal_txdesc.c` and RF/config files needed by the new driver.

```bash
cd /home/zheng/projects/coreelec/aml_bt_modern
B=/home/zheng/projects/coreelec/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22
K=$(ls -d "$B"/build/linux-* | head -1)

# First build the shared aml_sdio module
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/vmac M="$PWD/wifi/w1/vmac" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- modules

# Then build the mac80211 module and resolve aml_sdio exports
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/mac80211 M="$PWD/wifi/w1/mac80211" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- \
  KBUILD_EXTRA_SYMBOLS="$PWD/wifi/w1/vmac/Module.symvers" modules
```
