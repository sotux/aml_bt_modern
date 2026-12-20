# WiFi Driver Porting Status

> Recorded date: 2026-12-17 (updated 2026-12-20)
> Conclusion: **W1 WiFi has been ported and the mac80211 refactoring is complete; W2 (and W2L-related WiFi) has not been ported, and this round explicitly does not port W2 WiFi.**

---

## 1. Current Modern Repository Status

### 1.1 W1 WiFi: mac80211 Implementation Complete (Stage A–I)

Location: [wifi/w1](../../wifi/w1)

- Protocol stack: mac80211 driver `wifi/w1/mac80211` (`aml_w1_mac80211.ko`), verified on a real W1 device for STA/AP/P2P, HT20/HT40/VHT80, hardware CAM (WEP40/WEP104/TKIP/CCMP) and PMF, A-MPDU/Block Ack, PS, WoWLAN/ARP agent mapping, monitor/Action injection, AP 5 GHz VHT80, as well as TX throughput and sustained transfer/SFTP stability fixes;
- Shared layer: `wifi/w1/vmac/w1_sdio/w1_sdio.c` builds `aml_sdio.ko`, providing shared SDIO/PMU access to the mac80211 driver via `w1_get_sdio_bus_ops()` GPL ops;
- The legacy `vlsicomm` protocol stack (`wifi_mac_*.c`, legacy `wifi_cfg80211.c`, `rc80211_minstrel*`, legacy `wifi_drv_*`/HAL implementations, `crypto/`, Android/legacy kernel code and the `vmac1` hack) has been removed;
- `wifi/w1/vmac/` keeps only the shared SDIO/PMU implementation, HAL headers required by mac80211, `wifi_hal_txdesc.c` and RF/config files (about 46 files); `wifi/w1/mac80211/` contains `w1_mac80211.c`, `w1_sdio.c`, `w1_hal.c`, `w1_tx.c`, `w1_rx.c`, `w1_keys.c`, `w1_txdesc.c`; see `docs/en/CAPABILITY_MATRIX.md` for the capability matrix;
- `firmware/w1_wifi_fw.bin` is the W1 WiFi main firmware, loaded by the driver via `request_firmware("aml/w1_wifi_fw.bin")`;
- CoreELEC `package.mk` builds `aml_sdio.ko` + `aml_w1_mac80211.ko`; `modules-load.d` loads `wifi_dummy`, `aml_sdio`, `aml_w1_mac80211`, and `modprobe.d` uses `softdep aml_w1_mac80211 pre: wifi_dummy aml_sdio`.

For detailed implementation and testing see:
- [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md)
- [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md)
- Legacy driver source analysis (historical reference): [W1_WIFI_DRIVER_ANALYSIS.md](./W1_WIFI_DRIVER_ANALYSIS.md)

### 1.2 W2 WiFi: Not Ported

- Under `aml_bt_modern/wifi/` there is only `w1/`; **there is no `w2/` or `w2l/` directory**.
- All WiFi-related commits in the repository Git history are for W1 (`feat: add initial W1 SDIO WiFi stack under modern tree` and subsequent W1 SDIO fixes).
- The only W2/W2L-related implementation in `aml_bt_modern` is Bluetooth transport/platform code; there is no W2 WiFi driver.
- `aml_bt_modern/firmware/` contains only Bluetooth firmware and `w1_wifi_fw.bin`; there is no W2 WiFi firmware/RF configuration.
- CoreELEC [package.mk](../../../CoreELEC/projects/Amlogic-ce/packages/linux-drivers/amlogic/aml_bt_modern/package.mk) does not build or install any W2 WiFi modules or firmware.

---

## 2. Legacy W2 WiFi Source Status

Location: [w2-aml](../../../w2-aml)

| Item | Legacy W1 WiFi (`w1-aml`) | Legacy W2 WiFi (`w2-aml`) |
|------|----------------------|----------------------|
| Architecture | vmac / softmac style | fullmac (`aml_drv/fullmac`) + common `aml_bus` |
| Source directories | `project_w1/vmac`, `project_w1/common` | `aml_drv/`, `aml_drv/fullmac/`, `aml_drv/aml_bus/`, `common/` |
| File scale | About 207 (including root Makefile) | About 185 (including firmware, RF, scripts) |
| Bus | SDIO | SDIO / USB / PCIe |
| Built modules (legacy) | `aml_sdio.ko`, `vlsicomm.ko` (now `aml_sdio.ko`, `aml_w1_mac80211.ko`) | `w2.ko`, `w2_comm.ko` (`CONFIG_AML_FULLMAC=m`) |
| Main firmware | W1 WiFi firmware/config | `wifi_w2_fw_{sdio,usb,pcie}.bin`, `wifi_w2_revC_fw_{sdio,usb,pcie}.bin` |
| RF/config files | `aml_wifi_rf*.txt`, `aml_wifi_drv_cfg_0.conf` | `aml_w2_rf_*.txt`, `aml_wifi_rf.txt`, `aml_custom_config.txt`, `aml_country_pwr_limit.txt`, `rwnx_*.ini`, `agcram*.bin` |

Additional notes:
- The legacy W2 driver's `fullmac/Makefile` still contains legacy kernel version checks (`VERSION`/`PATCHLEVEL`), `mkvers.sh`/`mklink.sh`, `CUR_DIR` and other legacy build assumptions; it cannot be directly placed into the modern `Kbuild`/CoreELEC external module build and needs re-adaptation.
- Only one set of W2 fullmac source (`w2-aml`) is found in the workspace; there is no separate W2L WiFi source directory. Whether W2L directly reuses this driver must be confirmed later on real hardware/source configuration.

---

## 3. Work Required If W2 WiFi Porting Is Resumed Later

1. Copy `w2-aml/aml_drv` (`fullmac` + `aml_bus` + headers) to `aml_bt_modern/wifi/w2/`, excluding `.git` and legacy build temporary files.
2. Organize the headers, RF configuration, ini files and firmware list from `w2-aml/common` into the modern directory structure, and adapt the `request_firmware()` paths (the current driver requests `aml/wifi_w2_fw_*.bin`, `aml/aml_w2_rf_*.txt`, etc.).
3. Rewrite/adapt the `wifi/w2` Makefile/Kbuild:
   - Fix Linux 5.15 APIs, compiler warnings and legacy kernel macros;
   - Correctly generate `aml_version_gen.h`/`version.h`;
   - Generate `w2.ko` and `w2_comm.ko`.
4. Update the CoreELEC `package.mk`:
   - Add the `wifi/w2` build;
   - Install `w2.ko`, `w2_comm.ko` and all W2 WiFi firmware/RF/config files to `/lib/firmware/aml/`;
   - Adjust `modules-load.d`/`modprobe.d` to avoid conflicts with W1 modules.
5. Bus adaptation shared with Bluetooth:
   - SDIO: handle sharing of func1/2/5/7 with the BT SDIO driver, `bus_suspend_cnt`/`bus_err` protection, and coordination between `w2_comm` exported ops and BT `aml_bt_sdio`;
   - USB/PCIe: handle interface/device binding conflicts with BT USB/PCIe transport.
6. Verify scanning, connection, throughput, suspend/resume and coexistence with BT on a real W2/W2L device.

---

## 4. Current Decision

- **W2 WiFi is not ported for now**, keeping the existing W1 WiFi status.
- This document only records the current status and the scope of future porting, to avoid mistakenly assuming that W2 WiFi is available in the new driver.
