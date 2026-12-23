# Legacy Driver → `aml_bt_modern` Mapping and Difference List

This document maps the key implementations of the legacy drivers `aml_bt/`, `w1-aml/`, and `w2-aml/` to the current `aml_bt_modern` code, and records items that have been fixed and items that remain to be verified.

> **Last updated**: 2026-12-20
> **Hardware verification status**: **W1 Bluetooth (SDIO + UART) and W1 WiFi (SDIO mac80211)** have been verified on real hardware; W1U/W2/W2L Bluetooth and W2 PCIe have only completed source-code comparison and cross-compilation verification, and have not yet been hardware-tested.

---

## 1. Module Mapping

| Legacy driver implementation | `aml_bt_modern` corresponding location | Current status |
|-----------|--------------------------|----------|
| HCI constants/FIFO/IOCTL in `w1u/common.h` | `core/aml_bt.h`, `core/aml_bt_data.h`, `transport/*` | Core constants and per-platform register/shared-memory layouts have been completed per the legacy source |
| `amlbt_hci_dev_init/open/close/flush/send` | `core/aml_bt_core.c`, `core/aml_bt_hci.c` | Split into core + HCI command queue; USB data path aligned |
| `amlbt_process_evt/data_to_skb` + `amlbt_hci_receive` | `transport/usb/aml_bt_usb.c`, `transport/uart/aml_bt_uart.c`, `core/aml_bt_data.c` | **USB only** parses SRAM rings via poll_work; SDIO/PCIe HCI goes over UART H4 |
| `amlbt_res_init/deinit`, FIFO read/write pointers | `transport/usb/aml_bt_usb.c` | In-ring offsets, INIT_FLAG, 8 TX queue descriptors, and W2L 15.4 pointer reset implemented |
| `amlbt_load_conf` | `core/aml_bt_core.c: aml_bt_load_config()` | `ManfData` and `APCF_config_manf_data` parsing separated; `W1UManfData`/`Manfcnt` retained |
| Firmware loading/download | `firmware/aml_bt_firmware.c`, `transport/{usb,uart}/...` | Real raw headers and platform firmware names unified; SDIO/PCIe do not download firmware (go over UART) |
| `config_bt_pmu_reg()` (W1/W1U SDIO power on/off) | `transport/sdio/aml_bt_sdio.c: aml_bt_sdio_w1_power_on/off()` | Power on/off ported (including host_req, A14/A17/A20/A18/A22/A12, FSM wait, WiFi weak callback) |
| `amlbt_sw_reset()` | `transport/usb/aml_bt_usb.c: aml_bt_usb_sw_reset()` | W2 writes `5→4`, W1U/W2L write `7→4`; invoked in the legacy open order |
| `amlbt_aon_addr_bit_set/clr/get`, `powersave_clear`, `wake_fw`, suspend/resume | `transport/{usb,sdio,pci}/...`, `core/aml_bt_pm.c` | Real register access is in transport callbacks; PM integrated into core suspend/resume |
| `rc_list.c` (RC list, wakeup source) | `core/aml_bt_core.c`, `core/aml_bt_dt.c` | `aml_rclist`/`bt_logctrl` sysfs, `input_btrcu`, and `RG_AON_A17` key reporting implemented |
| `aml_hciattach` (UART download + parameters) | `transport/uart/aml_bt_uart.c` | Embedded kernel tty ldisc + hci_dev; firmware, TCI, wakeup, BDADDR aligned |
| `aml_multibt.c` (auto-detect/load modules) | None (DT/bus ID auto-probe) | No userspace insmod required |
| `coex_driver` (15.4/Thread/Zigbee/btlog) | `transport/uart/aml_bt_uart.c`, `core/aml_bt_core.c` | H4 `0x10` framing, `/dev/aml_thread`, `/dev/aml_zigbee` char devices, and `bt_logctrl`/`aml_rclist` sysfs attributes implemented |
| `aml_bt_rf.txt`/`aml_bt.conf`/manfdata | `core/aml_bt_core.c` | Full-key parsing of `aml_bt.conf`; the legacy `#if 0` rf file path is not enabled |
| W2 USB `w2_auc_cmd_rxrd_set`, CBW resv inline data, BT_INTR_TRANS_FLAG | `transport/usb/aml_bt_usb.c` | Optional `cbw_inline` path implemented (disabled by default); WiFi common-driver cooperation needs hardware testing |

---

## 2. Firmware, Transport, and Platform Model (Verified Against Legacy Source)

### 2.1 Firmware Format

Real firmware has no magic; it uses a raw u32 header:

- W1/W2/W2L: 8-byte header `[iccm_total(including ROM), dccm_size]` + ROM + ICCM + DCCM.
  - W1: `iccm_total=0x50000`, ROM=0x40000, ICCM=0x10000, DCCM=0x10000.
  - W2: `iccm_total=0x80000`, ROM=0x40000, ICCM=0x40000, DCCM=0x20000.
  - W2L: `iccm_total=0x98000`, ROM=0x60000(384K), ICCM=0x38000, DCCM=0x20000.
- W1U: 12-byte header `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]` + ROM 0x40000 + ICCM 0x10000 + ADD 0x3c00 + DCCM 0x10000.
  - Special value `dccm_size == 0x0cc0006f` is handled via the legacy compatibility path;
  - The W1U SDIO ADD patch is downloaded separately by the UART `uart_prepare` callback to `0x00a12800` after the baud rate update, and the UART firmware download skips the ADD area.

Platform firmware names: W1 `aml/w1_bt_fw_uart.bin`, W1U `aml/w1u_bt_fw_uart.bin` (USB: `aml/w1u_bt_fw_usb.bin`), W2 `aml/w2_bt_fw_uart.bin` (USB: `aml/w2_bt_fw_usb.bin`), W2L `aml/w2l_bt_15p4_fw_uart.bin` (USB: `aml/w2l_bt_15p4_fw_usb.bin`). Modern `firmware/aml_bt_firmware.c` returns the full name per platform and parses the real raw header, no longer relying on a fictional magic/segment format. W1 WiFi firmware is `firmware/w1_wifi_fw.bin`.

### 2.2 Power-On and PMU/PM Model

- `platform/aml_bt_w1.c`/`w2.c`/`w2l.c` only manage the optional `bififo` clock and log the transport mode; the fictional MMIO/IRQ/power and DMA/cache/HW-acceleration code has been removed, and they no longer ioremap or access fictional registers such as `AML_W1_REG_POWER_CTRL`/`0xc1000000`.
- All real AON/PMU access goes through the transport layer's `read_reg/write_reg/read_mem/write_mem`:
  - W1/W1U SDIO: func1 `0x231` host_req + func5 register window; PMU A11-A22/AON; W1 power on/off fully ported.
  - W1U/W2/W2L USB: CBW access to `0xf030xx`, AON, and SRAM.
  - W2/W2L SDIO: func7 register window + func2 SRAM (`0x8040`); W2L MISC_CTRL via func1.
  - W2 PCIe: after BAR mapping, access AON/PMU/RC list (sideband only; HCI goes over UART).
- Platform differences:
  - W1U uses `RG_AON_A52`, suspend sets bit26, resume clears bit26;
  - W2/W2L use `RG_AON_A24` (bit24 active, bit25 disable sleep, bit26 suspend, bit27 shutdown); W2L shutdown/clear-flag additionally uses `RG_AON_A16 bit28`;
  - On resume, if in PMU sleep state (`PMU_A15 & 0xf` is 7/8), write `PMU_A16` to wake, and poll `RG_AON_A17 bit29` until cleared;
  - WiFi suspend counter symbols: W2 uses `w2_g_wifi_pm.bus_suspend_cnt`; legacy W2L SDIO uses a different symbol `g_wifi_pm.drv_suspend_cnt`; modern code weak-references each respectively and skips the handshake with a warning when the symbol is missing;
  - Legacy W2L USB does not depend on `w2_g_wifi_pm`; modern W2L USB has removed that wait.
- `core/aml_bt_pm.c` only maintains the state machine/statistics and calls `transport_suspend/transport_resume` on suspend/resume.

### 2.3 Transport Architecture (Key Fixes in Round 4)

- **USB (W1U/W2/W2L)**: the only transport that registers HCI itself and uses CBW + SRAM rings.
  - Post-firmware-download/initialization order differs by platform: W1U `sw_reset → load_fw → init_rings → DEV_RESET=0`; W2 `powersave_clear → sw_reset → init_rings → load_fw → AON_A52 bit0 → DEV_RESET=0`; W2L `powersave_clear → init_rings → sw_reset → load_fw → DEV_RESET=0`.
  - After download, W2 writes 48-byte `ManfData` to `0x514970`; the normal W2L path does not write it.
  - 15.4 RX/TX FIFO (`0x702000/0x703000`, meta pointers +8/+28/+40/+44) is used only by W2L; the W2 15.4 branch is disabled.
  - Endpoints: W1/W1U use EP1; W2/W2L use EP2.
- **SDIO (W1/W1U/W2/W2L)**: all are sideband only; HCI and firmware download go over UART.
  - Legacy `amlbt_iface[]`: `aml_w1`/`aml_w1u_s`/`aml_w2_s → aml` (H4); `aml_w2l_s → aml_15p4`. The earlier modern SDIO HCI ring/15.4 data path was a wrong inference and has been deleted.
  - Function numbers: W1/W1U use func5 + func1/2; W2/W2L use func7 + func1/2; W2/W2L no longer skip func7 because func5 (WiFi rxdesc) is present.
  - Access routing: registers/AON go via `bt_func` + `bt_base_reg` (W1 0x8150 / W2 0x8170); W2/W2L SRAM/RC list go via func2 + `0x8040`; MISC_CTRL (0x5080) goes via func2 for W1/W1U and via func1 for W2/W2L.
  - The W1U SDIO ADD patch is executed by UART `uart_prepare` (`setup_map → clear AON_A52 bit26 → download_add`), strictly between "after baud rate update" and "before UART firmware download"; if no callback is registered, the `/dev/stpbt` fallback is retained.
  - The W1 probe deferred work item starts `aml_bt_uart_start()` after PMU power-on; the W2/W2L deferred work item enables func1/func7, clears the low-power flags, then starts `aml_bt_uart_start()`.
- **UART (all SDIO platforms + W2 PCIe)**:
  - TCI flow: `update_baudrate → dev->uart_prepare → download_fw → disable_event → RF/CPU start → BDADDR → wakeup 0xFC22 → HCI reset`.
  - `0xFC22` wakeup parameters follow legacy `hciattach`: W1 does not send it; W1U sends the default APCF `{19 ff 01 0a 0b}` when `Manfcnt==0`, otherwise only uses `W1UManfData` bitmap grouping; W2/W2L always send the legacy hard-coded default APCF payload, without using the configured `ManfData`/`APCF_config_manf_data`.
- **PCIe (W2 only)**:
  - Legacy `w2_pcie_bt.c` supports only W2 (PID 0602/0642/0682); HCI goes over UART `aml`, and PCIe is only AON/PMU/RC list/GPIO/PM sideband. There is no W2L PCIe variant, and no PCIe HCI ring/firmware download path.
  - Modern BAR2/BAR4 mapping follows the legacy `w2_pcie_ep_addr_range` table; the post-probe deferred work item clears the A24 powersave flag and starts `aml_bt_uart_start()`.

### 2.4 HCI / Data Path / Configuration

- USB `poll_work`/`tx_work` align with legacy `gdsl_fifo` semantics: pointers store in-ring offsets, type/event/data rings are accessed by offset; the CMD FIFO, 8 TX slots (prio/handle/status), and `DRIVER_FW_STATUS INIT_FLAG` are implemented; W2L 15.4 is steered to the coex char devices.
- UART ldisc parses H4 and `HCI_15P4_PKT(0x10)`, supports ACL pacing/partial-write continuation, and steers 15.4 to `/dev/aml_thread`, `/dev/aml_zigbee`; the `bt_logctrl` sysfs attribute reads/writes `RG_AON_A59 bit[1:0]`, and the `aml_rclist` sysfs attribute synchronizes the RC list.
- `core/aml_bt_dt.c` registers `input_btrcu`; the wake work reads `RG_AON_A17 bit5/6` to report `KEY_POWER`/`KEY_NETFLIX(468)`, compatible with the legacy `aml_bt` node `btwakeup-gpios`.
- Configuration parsing now separates `ManfData` (`manf_data[48]`) from `APCF_config_manf_data` (`apcf_manf_data[256]`), fixing the issue where `APCF_config_manf_data` erroneously overwrote `Manfcnt`.

### 2.5 Driver/Bus Ownership

- In the legacy driver, the WiFi common driver owned the bus and BT accessed it through shared ops; modern BT registers its own platform/USB/SDIO/PCIe drivers. The W1 combo stack weak-references WiFi coordination symbols in `aml_sdio.ko` via `symbol_get`.
- The W2/W2L WiFi driver (`w2-aml/aml_drv` fullmac) has not been ported yet; the handshakes involving `w2_g_wifi_pm`/`g_wifi_pm` are skipped with a warning when the WiFi driver is not loaded.
- WiFi/BT coordination between W1 SDIO and the shared `aml_sdio.ko` has been verified on real W1 hardware (BT `hci0` and W1 WiFi can work simultaneously); multi-function sharing, `sdio_enable_func`/IRQ, and PM coordination for W2/W2L still need hardware verification.

---

## 3. Remaining Verification Items

1. W1U/W2/W2L USB/SDIO/UART and W2 PCIe have no real-hardware verification.
2. USB: W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` and `cbw_inline` are disabled by default and need hardware testing to confirm; the data path is fixed as CBW/SRAM polling.
3. W2L 15.4 USB FIFO record alignment/flow control needs hardware verification.
4. PM/power coordination between W2/W2L SDIO/PCIe and the corresponding WiFi common driver.
5. (Cleaned up) Residual HW-acceleration/DMA/cache/MMIO/IRQ dead code in `platform/aml_bt_w*.c` has been removed; only optional `bififo` clock management remains.
6. SCO TX remains unimplemented as in the legacy driver state (legacy USB/SDIO `case HCI_SCODATA_PKT` is empty).

---

## 4. Historical Round Summary

- Round 2 (2026-12-17): Unified real firmware raw headers; fixed UART `receive_room`/H4 TCI timeout; W1 SDIO power on/off; USB ring offsets/INIT_FLAG/TX queues.
- Round 3 (2026-12-17): Core registers/shared memory and transport PM callbacks; `input_btrcu`, coex char devices, `aml_rclist`/`bt_logctrl`; UART 15.4 framing; USB dynamic polling and W2L 15.4; platform layer stopped using fictional MMIO.
- Round 4 (2026-12-18): Corrected the transport architecture (SDIO/PCIe do not carry HCI); fixed W1U/W2/W2L USB order and register semantics; fixed SDIO function numbers/routing/PM symbols/W1U RC list/ADD order; rewrote W2 PCIe as UART HCI sideband; aligned UART wakeup parameters strictly with legacy `hciattach`; only W1 verified on real hardware.
- Subsequent stages (2026-12-19/20): W1 WiFi mac80211 driver completed Stages A–I and fixed TX A-MPDU/RX FIFO sustained-transfer stability issues; both W1 Bluetooth and W1 WiFi have completed real-hardware verification.
