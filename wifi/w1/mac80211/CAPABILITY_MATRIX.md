# W1 WiFi mac80211 Capability Matrix

> Date: 2026-12-19
> Status: Stage A PoC, Stage B, Stage C, Stage D, Stage E, the VHT/CAM stage, and the follow-up capability stage **verified on W1 hardware**: STA/AP on 2.4 GHz/5 GHz HT20/HT40 and 1x1 VHT80, WPA2-PSK/CCMP, WEP40/WEP104 and TKIP with W1 hardware CAM, PMF/MFP, WMM/RTS/CTS/short-preamble/retry config, TX ACK status, AP/P2P ROC and P2P device, P2P GO, monitor RX and Action-frame injection, A-MPDU/Block Ack (TX and RX), mac80211 PS and WoWLAN/ARP-agent suspend command mapping with shared SDIO GPL bus ops; VHT capability, HT RX LDPC/RX STBC advertising and hardware CAM encryption verified; BT `hci0` stays up while WiFi is active.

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
| TX | Yes (Stage B/D/CAM + performance) | Maps legacy, HT and VHT MCS rates, fallback-rate slots, retry count, NoAck, RTS/CTS, short-GI, short-preamble via `wifi_conf_mib`, LDPC flag pass-through, protection/PMF flag; waits for free TX pages and caps in-flight MPDUs (16). Supports single-MPDU, A-MPDU (up to 8 MPDUs per aggregate; 6 was the prior stable cap, 12 was tested and regressed) and WPA2-CCMP A-MSDU (legacy-compatible cap 3212 bytes) via `TX_AMSDU`/`SUPPORT_FAST_XMIT`; one CAM PN/TX descriptor per A-MSDU MPDU with legacy delimiter/padding `AGGR_len`, sub-descriptors, `MpduNum`/`aggr_page_num` and composite SDIO FUNC4 write; TX aggregate buffer is reused, large FUNC4 aggregates bypass the shared-layer bounce copy, and the TX worker wakes immediately on completion IRQs. Registers `.wake_tx_queue` and drains mac80211 TXQs with `ieee80211_next_txq()`/`ieee80211_tx_dequeue()` (caching `hw_key` metadata under RCU); management/control frames continue via `.tx`. For `info->control.hw_key` frames maps cipher/key index to descriptor `EncryptType`/`KeyId`, fills `TxOption.PN` from per-STA/group CAM replay counters, and adds WEP/TKIP/CCMP crypto extension length (8/20/16 bytes) to `AGGR_len`/delimiters; `WIFI_IS_PMF` is set only for protected frames without `hw_key`, so mac80211 software-encrypted frames bypass CAM. TKIP/CCMP 48-bit TX PN exhaustion returns `-EOVERFLOW` and aborts TX rather than reusing a nonce. Reports ACK / no-ACK-transmitted / failure and retry counts, grouping completed MPDUs of an A-MPDU into one aggregate-level `IEEE80211_TX_STAT_AMPDU` status (`ampdu_len`/`ampdu_ack_len`) through `ieee80211_tx_status_irqsafe()` with `REPORTS_TX_ACK_STATUS`; deauth (`fc=0x00c0`), protected Action (`fc=0x40d0`) and injected Action (`fc=0x00d0`) frames were explicitly observed with TX status. |
| RX | Yes (Stage B/D/CAM + performance) | Parses W1 RX descriptors into `ieee80211_rx_status` (primary channel/BW, legacy/HT/VHT rate, RSSI, short-GI, decrypt/MIC/ICV/keymiss flags); batches raw 802.11 frames (including A-MPDU/A-MSDU MPDUs; A-MSDU is split by mac80211 after hardware CAM decryption) through `ieee80211_rx_list()` under `local_bh_disable()+rcu_read_lock()` and delivers processed skbs with `netif_receive_skb_list()`; mac80211 performs Block Ack reordering. Hardware CAM decrypted frames (`RxDecryptType != RX_PHY_NOWEP && !keymiss_err`) are marked `RX_FLAG_DECRYPTED|RX_FLAG_IV_STRIPPED|RX_FLAG_MIC_STRIPPED`; key-miss frames are passed raw for mac80211 software fallback; MIC/ICV error frames are dropped. |
| Crypto / hardware CAM | Yes (CAM stage) | `set_key` installs WEP40/WEP104/TKIP/CCMP keys into W1 CAM via `UniCast_Key_Set_Cmd`/`Multicast_Key_Set_Cmd`/`Reset_Key_Cmd` using a 48-entry driver key table and `key->hw_key_idx`; WEP always uses the multicast key table; W1 TKIP key layout (temporal, RX MIC, TX MIC) is reordered from mac80211 layout; peer/group PN counters start at 1 and are updated per TX descriptor with 48-bit overflow protection. MFP (`IEEE80211_KEY_FLAG_RX_MGMT`) and BIP/unsupported ciphers return `-EOPNOTSUPP` so mac80211 keeps software crypto; RX frames with `keymiss_err` also fall back to mac80211 software parsing. `MFP_CAPABLE` and BIP cipher suites are advertised. Verified WPA2-PSK/CCMP (STA 5 GHz VHT80 and AP 2.4 GHz HT20), WEP40/WEP104 and TKIP on both AP and STA paths, and PMF-required AP (`ieee80211w=2`, station `MFP: yes`, group CCMP CAM plus pairwise/management software fallback); AP `start_ap` no longer clears a group key installed before start (required for WEP AP). |
| Conf TX / WMM | Yes (Stage B) | `conf_tx` maps mac80211 AC numbering (VO/VI/BE/BK) to W1 AC numbering (BE/BK/VI/VO), converts CW exponents and sends `AC_*_Param_Cmd`; RTS threshold, ERP CTS protection, short preamble, slot time and long/short retry limits are mapped and verified via driver configuration logs. |
| TX status / ACK | Yes (Stage B) | Reports `IEEE80211_TX_STAT_ACK` for acknowledged unicast, `IEEE80211_TX_STAT_NOACK_TRANSMITTED` for successful no-ACK frames, ACK RSSI when valid, and combined long+short retry count. |
| Interface modes / combinations | Yes (Stage C) | Advertises managed, AP, monitor, P2P-client, P2P-GO and P2P-device; declares `ieee80211_iface_combination` with one STA/AP/P2P-client/P2P-GO interface plus one P2P-device on a single channel. P2P-device creation was verified with `iw dev wlan0 interface add ... type __p2pdev`. P2P-GO creation (`p2p_group_add freq=2437`), WPA2-PSK/CCMP association and data from a host STA were verified; `NL80211_FEATURE_P2P_GO_CTWIN`/`OPPPS` are advertised and `BSS_CHANGED_P2P_PS` maps CTWindow to `P2P_OPPPS_CWEND_IRQ_ENABLE_CMD` (wpa_supplicant 2.12 accepted `ctwindow=10`; OPPPS enable bit/NoA was not emitted by the test tool). |
| Monitor / RX filter | Yes (follow-up stage) | Monitor interface captures beacons/probe requests and accepts injected radiotap Action frames (`fc=0x00d0`) through the regular TX path. `configure_filter` accepts software-filterable flags (`FIF_ALLMULTI`, `FIF_CONTROL`, `FIF_OTHER_BSS`, `FIF_BCN_PRBRESP_PROMISC`, `FIF_PROBE_REQ`) and rejects `FIF_FCSFAIL`/`FIF_PLCPFAIL`; W1 firmware uploads all RX frames and exposes no host-visible RX filter command/register. |
| A-MPDU / Block Ack | Yes (Stage D) | Implements `.ampdu_action` TX_START/TX_OPERATIONAL/TX_STOP and RX_START/RX_STOP, maps `Add_BA_Struct` (`ADDBA_OK_CMD`, initiator/responder roles) and `Delete_TxBA_Struct` (`Del_BA_CMD`), keeps a 64-entry BA table keyed by station MAC/TID, and cleans sessions on station removal/interface stop. TX aggregates QoS frames only when mac80211 marks `IEEE80211_TX_CTL_AMPDU` and a TX BA session is active; non-aggregated fallback remains unchanged. |
| Power save | Yes (Stage D) | Advertises `SUPPORTS_PS`/`PS_NULLFUNC_STACK`; maps `IEEE80211_CONF_CHANGE_PS` to W1 `Power_Save_Cmd` (`PS_DOZE`/`PS_ACTIVE`), W1 PMU `HOST_SLEEP_REQ` and firmware wake callback state machine. mac80211 handles nullfunc/PS-Poll/TIM in software; U-APSD client is not advertised because mac80211 5.15 rejects U-APSD with `PS_NULLFUNC_STACK`. |
| WoWLAN / suspend-resume | Yes (Stage D + follow-up) | Registers `WIPHY_WOWLAN_ANY/MAGIC_PKT/DISCONNECT/EAP_IDENTITY_REQ/4WAY_HANDSHAKE` with up to 4 patterns of 52 bytes; `.suspend` maps configured associated-STA WoW to `WoW_Enable_Cmd` + `Add_Pattern_Cmd`, `.resume` disables WoW, resyncs W1 RX/TX SDIO pointers via `GET_SDIO_PTR_CMD` and TX done counters; `.set_wakeup` propagates `device_set_wakeup_enable()`. Non-WoW suspend returns 1 so mac80211 performs normal interface deconfigure/restart. SDIO PM suspend/resume callbacks call shared `hif_suspend` and preserve shared BT/PMU sequencing. On STA suspend `.suspend` enables `ARP_Agent_Cmd` with the netdev IPv4 and up to 3 IPv6 addresses, and `.resume` disables it; `pm_test=devices` validated the command sequence and pointer resync, but a real deep-suspend magic-packet wake was not safely testable on this box. |
| AP mode | Yes (Stage C + follow-up) | `start_ap`, `stop_ap`, and `bss_info_changed` (`BSS_CHANGED_BEACON`, `BSS_CHANGED_BEACON_ENABLED`, `BSS_CHANGED_BEACON_INT`, ERP preamble/slot) map to W1 `Bcn_Frm_Addr_Cmd`, `BCNInterval_Cmd` and `Beacon_Enable_Cmd`, plus W1 `TxDescPage`/`OtherTxPage` beacon buffer construction. mac80211 5.15 has no driver `set_beacon`/`change_beacon` callbacks; beacon updates arrive through `BSS_CHANGED_BEACON` and are rebuilt with `ieee80211_beacon_get()`. Verified WPA2-PSK/CCMP AP on 2.4 GHz HT20, WEP40/WEP104/TKIP AP, PMF-required AP and 5 GHz VHT80 AP (80 MHz beacon/VHT Operation IE, host `Width: 80 MHz, center1: 5775 MHz`, VHT-MCS association and 1400-byte ping 0% loss after rate adaptation). Note: the CoreELEC/test wpa_supplicant build lacks `CONFIG_IEEE80211AC`, so an 802.11ac-enabled wpa_supplicant is required to advertise AP VHT80 in the beacon. |
| P2P / remain-on-channel | Yes (Stage C) | `remain_on_channel` switches the W1 channel and signals `ieee80211_ready_on_channel()`; delayed work signals `ieee80211_remain_on_channel_expired()` and restores the operating channel when associated/AP. `cancel_remain_on_channel` cancels the work and restores the channel without an expiry event. Verified ROC start/expiry and cancellation via `iw dev wlan0 offchannel` and interface-down cancellation. Management/action frames use the normal mac80211 TX path (`w1_tx`); mac80211 5.15 has no separate driver `mgmt_tx` callback. TX status for management frames was verified via wpa_supplicant AP auth/assoc/deauth. |
| AP station/AID lifecycle | Yes (Stage C) | `sta_state` registers/unregisters AP stations using `sta->aid` with `RegStaID_CMD`/`UnRegStaID_CMD`, keeps a MAC-to-AID table, and TX uses the station AID (low byte) for AP unicast, 0 for group/unknown AP frames, and 1 for STA mode. Verified AID 1 on the first client; station unregister on client disconnect and beacon/TIM update were observed. |

## Stage-A hardware verification (2026-12-19)

Tested on CoreELEC 22 (kernel 5.15, W1 combo), with the legacy `vlsicomm` stack subsequently removed in Stage E and only `mac80211` + `aml_w1_mac80211.ko` driving W1 WiFi:

- `iw dev wlan0 scan`: SOTUX-AP on 5 GHz (channels 40/60) and beacons across 2.4/5 GHz received.
- `wpa_supplicant` WPA2-PSK/CCMP: auth, assoc, EAPOL key negotiation, `authorized: yes`, `associated: yes`.
- Static IPv4 + `ping`: 20 pings @0.1 s: 0% loss; 50 x 1400-byte pings @0.1 s at 54 Mbps: 0% loss, 4 tx retries, 0 tx failed; signal about -57 dBm.
- BT coexistence: `hci0` stayed `UP RUNNING PSCAN` during WiFi association/scan; `hcitool scan --flush` worked; no BT errors observed.
- Module unload/reload (`wlan0` down, `rmmod aml_w1_mac80211`) repeated cleanly.
- Driver diagnostics: module parameter `w1_debug=1` logs TX/RX frames, rates, and TX completion status; `w1_health=1` logs 2-second periodic IRQ/RX/TX/firmware-counter health lines and RX parse-reset warnings.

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

- **A-MPDU / Block Ack**: mac80211 TX BA and RX BA sessions were established (`ampdu tx start`, `ampdu rx start`, `addba` logs), and A-MPDU aggregates with `n=1..4` returned `TX_DESCRIPTOR_STATUS_OK` (`status=1`) in debug runs. A 4 MB and 16 MB TCP transfer in each direction between W1 AP (`W1TEST`, 2.4 GHz HT20, WPA2-PSK/CCMP) and a Linux host produced identical MD5 checksums (`device→host` and `host→device`), with ping continuing at 0% loss. The sustained-transfer follow-up later fixed the A-MPDU sub-descriptor stride and raised the stable aggregate cap to 8 MPDUs; 12 MPDUs was tested and regressed.
- **STA power save**: W1 STA on `SOTUX-IoT` (2.4 GHz, WPA2-PSK/CCMP); `iw dev wlan0 set power_save on` logged `Power_Save_Cmd` `PS_DOZE`/`PS_ACTIVE` transitions and host pings to the device completed 10/10 with 0% loss while power save was enabled; beacons and reboot/assoc traffic stayed functional.
- **WoWLAN**: `iw phy phyX wowlan enable magic-packet disconnect` succeeded and showed the enabled triggers; `.set_wakeup` was invoked. The full system suspend/resume wake-source path was not exercised in the automated session (requires a real suspend/wake event), but the WoW command, pattern, pointer-resync and shared SDIO PM callbacks are implemented.
- **Regression**: W1 AP with `w1_debug=0` remained associated and beaconing during bidirectional bulk traffic; BT `hci0` stayed `UP RUNNING PSCAN` with no BT errors; module unload/reload succeeded cleanly.
- **Firmware file**: `w1_wifi_fw.bin` was extracted from the original embedded arrays (`fwICCM` + `fwDCCM`), installed under `/lib/firmware/aml/`, and loaded via `request_firmware()` on hardware; module probe logged `firmware aml/w1_wifi_fw.bin downloaded`, found device ID `0x0631`, and WiFi scan + BT remained functional.
- **Stage E cleanup**: removed legacy `vlsicomm` sources (`wifi_mac_*.c`, old `wifi_cfg80211.c`, `rc80211_minstrel*`, legacy `wifi_drv_*`/`wifi_hal.c`/`wifi_hal_cmd.c`/`wifi_hif.c`/`wifi_crypto`, Android/old-kernel helpers and old `vmac1` hack). `aml_sdio.ko` and `aml_w1_mac80211.ko` build from the remaining shared headers/SDIO/TX-descriptor files, and CoreELEC `package.mk` builds and installs both modules.

## VHT / CAM hardware verification (2026-12-19)

- **Capability advertising**: `iw phy phy1 info` shows HT RX LDPC, RX STBC 1-stream and MAX_AMSDU on 2.4/5 GHz, VHT Capabilities `0x00000131` (max MPDU 7991, RX LDPC, short GI 80, RX STBC 1), 1x1 VHT MCS0-9 and highest 390 Mbps. No TX STBC, VHT160/80+80 or beamforming advertising.
- **STA 5 GHz VHT80**: associated to `SOTUX-AP` at 5200 MHz with `rx bitrate 390.0 MBit/s VHT-MCS 9 80MHz`; CCMP key logs `ucast key ... type=4 idx=0` and `mcast key ... type=4 idx=1`; RX `decrypt=4`, TX `enc=4 kid=0`; 4 MB TCP GET/PUT MD5 matched in both directions; disconnect/reconnect cleared and reinstalled CAM keys; ping 0% loss and `keymiss/mic/icv` counters stayed 0.
- **AP 2.4 GHz HT20**: standalone `wpa_supplicant` AP mode (WPA2-PSK/CCMP, channel 6, 10.42.0.1/24) with a host STA; unicast CAM `sta=1`, multicast CAM `kid=0/2`; 4 MB HTTP GET/PUT MD5 matched in both directions (`box->host` and `host->box`); ping 0% loss; client disconnect cleared pairwise/multicast keys and AP stop issued reset-all-keys.
- **Not hardware-tested**: WEP40/WEP104/TKIP CAM paths (implemented; test APs did not expose these ciphers), MFP/PMF (intentionally software fallback), AP 5 GHz VHT80.
- **Driver note**: `w1_hal_init()` initializes the CAM replay-counter spinlock (`pn_spinlock`) before any key install or TX PN update.

## Follow-up capability hardware verification (2026-12-19)

按实现/验证难度从低到高完成并验证的项目：

- **低难度：WEP40/WEP104/TKIP**：host `NetworkManager` 作为 WEP AP 与盒子 STA、盒子 wpa_supplicant AP 与 host STA 两个方向均完成关联和 1400-byte ping（0% loss），日志分别出现 `mcast key type=5/2`、TX `enc=1/2/5`、RX `decrypt=1/2/5`，无 `mic/icv/keymiss` 错误。修复 `w1_op_start_ap()` 在 WEP AP 中误清除 mac80211 预先安装的组 key 的问题。
- **低难度：Deauth/Action 帧**：在 AP 启动/STA 本地去认证、PMF protected Action 和 monitor 注入 Action 场景下分别观察到 `fc=0x00c0`、`fc=0x40d0`、`fc=0x00d0` 的 TX 和完成状态。
- **低难度：monitor/configure_filter**：monitor 接口可捕获 beacon/probe request，并可通过 AF_PACKET 注入 radiotap Action 帧；`configure_filter` 日志确认接受 software flags，明确拒绝无法提供的 `FIF_FCSFAIL/FIF_PLCPFAIL`。
- **中难度：PMF/MFP**：广告 `MFP_CAPABLE` 和 BIP cipher suites；AP `ieee80211w=2` + host STA 成功关联，`iw station dump` 显示 `MFP: yes`；组播 CCMP 走 CAM，pairwise/BIP 管理帧走 mac80211 软件回退，ping 0% loss。
- **中难度：P2P GO**：wpa_supplicant 创建 `p2p-wlan0-1` P2P-GO（`DIRECT-XF`，WPA2-PSK/CCMP），host STA 成功关联并 ping 0% loss；`P2P GO ctwindow=10` 被接受并映射到 `P2P_OPPPS_CWEND_IRQ_ENABLE_CMD`。OPPPS enable bit/NoA 未由当前 wpa_supplicant 测试工具发出，需继续明确为 API/工具限制。
- **中难度：AP 5 GHz VHT80**：在启用 `CONFIG_IEEE80211AC=y` 的 wpa_supplicant AP 下，beacon 含 VHT Capabilities/VHT Operation（center 155、width 80 MHz），host `iw` 显示 80 MHz/center 5775 MHz，VHT-MCS 关联和数据可达（20 x 1400-byte ping 0% loss，平均约 4 ms；初始连接/扫描期间可能受速率自适应影响出现延迟峰值）。默认 CoreELEC wpa_supplicant 未启用 `CONFIG_IEEE80211AC`，因此普通 AP 配置只会产生 HT40 beacon，这不是 W1 驱动限制。
- **中难度：CAM PN 溢出保护**：`assign_tx_desc_pn()` 对 TKIP/CCMP 检查 48-bit PN 上限并在耗尽时返回 `-EOVERFLOW`，TX 路径丢弃帧等待 rekey，避免 nonce 重用；没有实际发送 2^48 帧做硬件回绕测试。
- **中难度：ARP agent / suspend-resume 命令路径**：STA suspend 时发送 `ARP_Agent_Cmd`，启用 netdev IPv4 和最多 3 个 IPv6 地址；resume 时禁用。`pm_test=devices` 验证了 `suspend -> arp agent enable -> WoW -> filters` 和 `resume -> WoW disable -> arp agent disable` 日志顺序。该模拟 resume 后 W1 SDIO RX/TX 数据路径需重启恢复；真实深睡和 magic-packet 唤醒因盒子无 `/sys/class/rtc/rtc0/wakealarm` 且远程无法承担唤醒失败风险，未安全验证。IPv6 地址收集/命令字段已实现，但 IPv6 邻居 offload 未单独验证。

## TX throughput follow-up (2026-12-19)

- **TX completion wake**: `w1_tx_complete_irq()` now resolves pending delayed work and wakes `w1_tx_work` immediately for every completion batch; the previous fixed 2 ms self-reschedule could keep the work pending and add 6-7 ms burst gaps at high throughput.
- **A-MPDU status for minstrel**: firmware reports each MPDU of an A-MPDU separately. `w1_tx_complete_irq()` now sets `IEEE80211_TX_STAT_AMPDU`, `ampdu_len=1` and `ampdu_ack_len` per MPDU after clearing stale status flags, so minstrel processes TX success/retry feedback (previously aggregated frames were ignored by minstrel HT).
- **Aggregation scheduling**: while the queue has backlog, `w1_tx_work()` waits for completions to free enough of the 16 in-flight slots to build a full 6-MPDU aggregate instead of repeatedly sending one-MPDU aggregates. A 4 ms fallback timer (cancelled by completion IRQs) prevents a missing completion from stalling the TX queue.
- **Retry policy**: `hw->max_rate_tries` set to 3, matching the legacy W1 minstrel configuration. `W1_TX_MAX_INFLIGHT` remains 16; higher values (32/64) produced excessive retries/loss or firmware stalls and were rejected.
- **Measured with iperf3 3.18 on the box** (`SOTUX-AP`, 5 GHz VHT80 80 MHz, WPA2-CCMP, host wired to the same AP LAN, 1400-byte UDP, host NIC connected only via Ethernet):
  - Before these fixes: box TX TCP ~20-24 Mbit/s, UDP ~23 Mbit/s at VHT MCS7-9.
  - After fixes, default minstrel: UDP up to ~80 Mbit/s (0.04-0.4% loss in quiet intervals; sustained 10 s ~70 Mbit/s), TCP up to ~68-72 Mbit/s in quiet intervals (rotates with channel retries, 27-68 Mbit/s over longer runs).
  - Fixed VHT-MCS4 (`iw dev wlan0 set bitrates vht-mcs-5 1:4 sgi-5`): UDP 88.6 Mbit/s, 0% loss; TCP 78 Mbit/s sender / 72.9 Mbit/s receiver with 0 TCP retransmits.
  - Host-to-box TCP (box RX) in the same setup: ~112-114 Mbit/s.
- **Limitation**: higher VHT MCS (8/9) have high hardware retry/PER on this AP/link; minstrel may still probe them and cause TCP throughput variation, while fixed MCS4 is the most reliable high-throughput setting. The W1 SDIO TX pipeline saturates around 90 Mbit/s UDP in these tests.

## Sustained-transfer / SFTP stability follow-up (2026-12-19)

- **Symptom**: host wired (WiFi off) -> box STA over `SOTUX-AP` (5 GHz VHT80, WPA2-CCMP, Ethernet unplugged), 600 MB SFTP upload dropped from >10 MB/s to ~10 KiB/s and stalled; subsequently the link disconnected with `CTRL-EVENT-BEACON-LOSS`, local disconnect reason 4, and auth timeouts. Reproduced deterministically with `sftp` (512 MB chunked file) both to `/dev/null` and to `/storage`, typically after 12-50 MB, while `dd | ssh ... 'cat > /dev/null'` could sustain 2 GB.
- **W1 wedge signature**: `w1_health=1` showed host TX inflight slots pinned at 16, `done`/`pagedone` frozen, and firmware SRAM `txdoneframecounter`/`txpagecounter` (`fwf`/`fwp`) frozen as well while firmware event type 4 continued; `w1_irq_thread` stopped seeing `TX_OK`/`RX_OK` and the RX pointer stopped advancing. Disabling Bluetooth did not change the failure; limiting TX to non-aggregated or single-MPDU A-MPDU (`max_agg=1`) allowed a 512 MB SFTP upload to complete, isolating the issue to multi-MPDU A-MPDU TX.
- **Root cause 1 - A-MPDU sub-descriptor stride**: `w1_tx_send_frames()` placed each MPDU at `page_num * PAGE_LEN` bytes in the combined SDIO FUNC4 buffer. `page_num` comes from `hal_calc_mpdu_page()` (W1 per-page headers) and is one page larger than the SDIO block stride `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` for frame lengths 401-408, 901-920, 1401-1432 and 1901-1944 bytes. When such a frame appeared inside a multi-MPDU aggregate, the following sub-descriptor was written at the wrong offset, corrupting the firmware descriptor stream and wedging TX. Fixed by using the legacy `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` stride for buffer size/offsets while keeping `page_num` for page accounting, `aggr_page_num` and `tx_page_offset`. The 6-MPDU aggregate cap is retained.
- **Root cause 2 - RX FIFO wrap alignment**: `w1_rx_irq()` now matches legacy `hi_soft_rx_irq()`: when a FUNC6 read reaches `rx_fifo.FDN`, read only `host_remain`, compute SDIO block padding via `sdio_align_size()`, copy the wrapper bytes from `FDB + FDN` to `FDB`, advance `FDT`/`rx_host_offset` by the aligned length, and publish `FDH`/`FDT` after the loop. This keeps the software RX pointer aligned with hardware auto-updated `RDPTR` (`SDIO_UPDATE_HOST_RDPTR=1`) across host FIFO wraps under sustained RX load; 2 GB `dd | ssh` + concurrent scans had previously failed at ~1.15 GB with the same wedged signature and passed after the fix.
- **Validation** (BT blocked during isolation unless noted; box Ethernet used only for management):
  - 512 MB and 2 GB SFTP uploads to `/dev/null` with default 6-MPDU aggregation: pass, ~11.2 MB/s, link remained associated.
  - 2 GB SFTP upload to `/storage` (SD card): pass, file size 2147483648 bytes, ~10.6 MB/s, no BEACON-LOSS/auth timeout/RX parse reset.
  - 512 MB SFTP with Bluetooth enabled (`hci0` UP RUNNING) and five concurrent `iw dev wlan0 scan` runs: link stayed associated; short 128 MB SFTP with BT enabled returned RC=0.
- **Diagnostics**: `w1_health=1` periodic line reports IRQ status, FW RX pointer vs `rxhost`, RX FIFO head/tail, TX inflight/free pages, TX queue length, host completion/page counters, `tx_page_offset`, FW event counter and firmware completion/page counters (`fwf`/`fwp`).

## Remaining hardware/OS limitations and unverified items

- **Firmware/W1 hardware limits**：RX descriptor 和 firmware 已剥离 FCS，无 per-frame FCS/PLCP 错误上报字段；硬件为 1x1，不支持 TX STBC/DCM/VHT160/80+80/beamforming/2x2 MIMO；无 host-visible RX filter 命令/寄存器，`configure_filter` 只能做软件 flags。
- **mac80211/cfg80211 5.15 限制**：`PS_NULLFUNC_STACK` 下 mac80211 不允许 U-APSD；没有标准 P2P GO NoA 设置 API（legacy `P2P_NoA_ENABLE_CMD` 为 Android 私有路径），当前仅通过 `BSS_CHANGED_P2P_PS` 映射 CTWindow/OPPPS。
- **未完成的安全/PM 硬件验证**：完整系统级 WoWLAN 深睡唤醒源验证、ARP/IPv6 offload 的真实深睡效果；CAM replay counter 实际 48-bit 回绕测试（代码保护已实现）。
- **BT 共存**：保持共享 SDIO/PMU wake 回调和 `COEXIST_CMD`，未做额外 BT 共存参数调优。

## Build

Stage E removed the legacy `vlsicomm` WiFi stack. CoreELEC `package.mk` now builds the shared `aml_sdio.ko` module and `aml_w1_mac80211.ko`; `modules-load.d` loads `wifi_dummy`, `aml_sdio` and `aml_w1_mac80211`, and `modprobe.d` expresses the `wifi_dummy`/`aml_sdio` soft dependency. `wifi/w1/vmac/` retains only the shared SDIO/PMU implementation, the shared HAL headers, `wifi_hal_txdesc.c` and RF/config files needed by the new driver.

```bash
cd "$HOME/projects/coreelec/aml_bt_modern"
B="$HOME/projects/coreelec/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22"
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

## Performance optimization follow-up (2026-12-20)

- Implemented and hardware-verified: A-MSDU TX/RX for WPA2-CCMP (TX frame `len=3072 enc=4`, RX `len=3072 decrypt=4 mic=0 keymiss=0 agg=1`; cap 3212 bytes, one CAM PN per A-MSDU MPDU; fixed VHT-MCS4 TCP ~94 Mbit/s / UDP ~121 Mbit/s, auto TCP ~92 Mbit/s / UDP ~125 Mbit/s), TX aggregate buffer reuse, direct SDIO FUNC4 FIFO write for large aggregates (no per-aggregate GFP_DMA bounce copy) with the shared-layer PMU status check folded into the same host-claim/mutex section, immediate TX completion wake, aggregate-level A-MPDU TX status (proper `ampdu_len`/`ampdu_ack_len`), 8-MPDU aggregation, mac80211 TXQ scheduling via `.wake_tx_queue`, and RX batch delivery with `ieee80211_rx_list()`/`netif_receive_skb_list()` under the same BH-disabled/RCU section.
- Measured on the W1 box with wired host and WiFi-only data path: fixed VHT-MCS4 box→host TCP ~73–83 Mbit/s, UDP ~100–107 Mbit/s; host→box TCP ~115 Mbit/s; 512 MB transfers in both directions completed (53 s box→host / 30 s host→box in the final run) with `w1_health` showing `infl=0` and no `rx parse reset`/beacon loss.
- Auto minstrel may still probe MCS7–9 on this AP with high hardware retries and lower TCP throughput; aggregate TX status now gives minstrel accurate A-MPDU feedback, but no fixed-rate override is enabled by default. Full details and commit list are in [docs/W1_WIFI_PERFORMANCE_OPTIMIZATION.md](../../../docs/W1_WIFI_PERFORMANCE_OPTIMIZATION.md) section 8.
