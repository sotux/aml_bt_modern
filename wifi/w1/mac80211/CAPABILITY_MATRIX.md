# W1 WiFi mac80211 Stage-A Capability Matrix

> Date: 2026-12-18  
> Status: initial Stage-A skeleton, cross-compiled only; **not hardware verified**.

## Implemented in `aml_w1_mac80211.ko`

| Area | Implemented | Notes |
|---|---|---|
| SDIO shared core | Yes | Consumes `aml_sdio.ko` (`w1_g_w1_hif_ops`, `w1_g_w1_hwif_sdio`); never registers a second SDIO driver. |
| W1 PMU power-on | Yes | Ported from legacy `config_pmu_reg(true)` sequence; calibration then PMU power-on matches legacy probe order. |
| Firmware download | Yes | Embedded `fwICCM` (160K = 96K ROM + 64K RAM) and `fwDCCM` (48K); RISC-V boot sequence matches legacy `hal_download_wifi_fw_img()`. |
| Host/HAL init | Yes | Command FIFO, `HW_CONFIG`, RX SRAM base, SDIO misc control, IRQ enable. |
| RF calibration | Yes | Loads `aml/aml_wifi_rf_<chip_id>.txt`, fallback `aml/aml_wifi_rf.txt`; sends `Cali_Param`, `WF2G_Txpwr_Param`, `WF5G_Txpwr_Param`, `Txpwr_Cffc_Cfg_Param`. |
| WiFi MAC address | Yes | Module parameter `mac_addr=...`, otherwise efuse 0x1/0x2, otherwise random locally-administered address. |
| GPIO IRQ | Yes | Uses `wifi_irq_num()` + threaded IRQ, matching legacy `USE_GPIO_IRQ=1`; `aml_sdio` wake callback is installed. |
| mac80211 registration | Yes | 2.4 GHz channels 1-14, 5 GHz channels 36-165, legacy rates 1-54 Mbps. |
| STA interface | Partial | `add/change/remove_interface`, `config`, `bss_info_changed`, `sta_state` register station ID 1. |
| SW scan | Partial | Uses mac80211 SW scan; channel switches are sent to firmware via `CHANNEL_SWITCH_CMD`. |
| TX | Partial | Single-MPDU, non-aggregated; TX ring waits for free pages; completion reports ACK/retry status. |
| RX | Partial | Parses W1 RX descriptors into `ieee80211_rx_status`; passes raw 802.11 frames to `ieee80211_rx_irqsafe()`. |
| SW crypto | Partial | `set_key` returns `-EOPNOTSUPP`, so mac80211 performs software encryption/decryption. Hardware CAM is not used. |
| Conf TX / WMM | Partial | `conf_tx` maps mac80211 AC parameters to W1 `AC_*_Param_Cmd`. |

## Not implemented yet

- AP mode (`start_ap`, beacon/probe-response management, DTIM, `set_tim`).
- P2P Device / remain-on-channel / `mgmt_tx` / action frame injection.
- Hardware encryption/CAM key offload; RX replay/FCS/ICV validation beyond dropping MIC/keymiss/ICV errors.
- HT/VHT capabilities advertising (descriptor mapping exists but 5.15 `ht_cap`/`vht_cap` not filled).
- A-MPDU aggregation / Block Ack.
- Power save / U-APSD / WoW / suspend-resume.
- Broadcast/multicast and packet-injection handling outside the basic TX path.
- Firmware download from `/lib/firmware`; `fucode_em4.h` remains embedded like the legacy driver.
- BT coexistence tuning beyond preserving the shared SDIO/PMU wake callback.

## Build

The new module is intentionally **not** built by CoreELEC `package.mk` yet; the legacy `vlsicomm` driver remains the default image path.

```bash
cd /home/zheng/projects/coreelec/aml_bt_modern
B=/home/zheng/projects/coreelec/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22
K=$(ls -d "$B"/build/linux-* | head -1)

# First build the shared aml_sdio module (legacy vmac tree)
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/vmac M="$PWD/wifi/w1/vmac" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- modules

# Then build the new mac80211 module and resolve aml_sdio exports
PATH="$B/toolchain/lib/clang/bin:$B/toolchain/bin:$PATH" \
make -C wifi/w1/mac80211 M="$PWD/wifi/w1/mac80211" \
  KERNEL_SRC="$K" ARCH=arm64 LLVM=1 \
  CROSS_COMPILE=aarch64-libreelec-linux-gnu- \
  KBUILD_EXTRA_SYMBOLS="$PWD/wifi/w1/vmac/Module.symvers" modules
```

Loading both `vlsicomm.ko` and `aml_w1_mac80211.ko` is unsupported; they both own W1 WiFi PMU/firmware and would register conflicting WiFi interfaces.
