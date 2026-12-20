# AML Bluetooth Driver Modernization Project - Complete Implementation Manual (Verified Against Legacy Drivers)

> Revision note (2026-12-20): This document has been corrected against the `aml_bt/`, `w1-aml/`, and `w2-aml/` legacy driver implementations and the current code for file paths, transport protocols, firmware formats, power-on sequences, module models, and W1 WiFi status. For hardware protocol details, see the [LEGACY_* documents](./INDEX.md).

## Project Overview

**Goal**: Reimplement the Amlogic W1/W1U/W2/W2L Bluetooth driver on Linux 5.15+ kernels, supporting USB/SDIO/UART/PCIe transports, and compatible with existing Amlogic firmware and configuration formats (`aml_bt.conf`, `w*_bt_fw_*.bin`).

**Current status**:
- The core, transport layer, platform layer, firmware loading, HCI command queue, data channels, PM, and DT modules are all in place and buildable.
- **Hardware verification scope: W1 Bluetooth (SDIO + UART) and W1 WiFi (SDIO mac80211) have been verified on real hardware**; W1U/W2/W2L and W2 PCIe have only completed static audit against the legacy driver source and cross-compilation verification, with no hardware testing yet.
- Key alignments with the legacy drivers completed (see [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md) for details):
  - Firmware parsing uses real raw headers (W1/W2/W2L 8 bytes, W1U 12 bytes + ADD, W2L 384K ROM), with full firmware name selection per platform;
  - Transport architecture corrected: W1/W1U/W2/W2L SDIO and W2 PCIe are all sideband only, with HCI and firmware download going over UART; only USB uses kernel HCI + SRAM rings (see Round 4 fixes);
  - UART fixes for TCI timeouts caused by `tty_set_ldisc()` zeroing `receive_room` and premature H4 `rx_need` completion; TCI order is `update_baudrate → uart_prepare → download_fw`; the W1U SDIO ADD patch is executed through the `uart_prepare` callback in the legacy `/dev/stpbt` order;
  - SDIO W1 power on/off; W2/W2L SDIO only performs low-power flags/RC list/GPIO/PM and starts UART HCI; fictional SDIO HCI ring/firmware download removed; function numbers (W1/W1U func5, W2/W2L func7), SRAM func2/`0x8040`, MISC_CTRL func routing, and PM weak symbols each corrected;
  - USB ring offset semantics, W1U firmware header/ADD, W1U/W2/W2L `powersave_clear`/reset/initialization order, W2 48B `ManfData` written to `0x514970`, W2L 15.4 restricted to W2L only, INIT_FLAG/TX queue initialization;
  - PCIe rewritten as a W2-only UART HCI sideband driver, with BAR2/BAR4 mapping per the legacy table; fictional W2L/PCIe ring/firmware download removed.
- Core/coexistence capabilities are in place: `read_reg/write_reg/read_mem/write_mem` and transport-layer PM callbacks; `input_btrcu` and `RG_AON_A17` key reporting; `/dev/aml_thread`, `/dev/aml_zigbee`, `aml_rclist`/`bt_logctrl` sysfs; UART `HCI_15P4_PKT` framing and steering.
- Still needing hardware verification: W1U/W2/W2L USB/SDIO/UART, W2 PCIe, W2 CBW `BT_INTR_TRANS_FLAG`/`rxrd` and `cbw_inline`, W2L 15.4 record alignment, and actual suspend/resume on each platform.
- For real hardware details, refer to [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md), [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md), and the respective transport documents.

---

## Part 1: Overall Architecture

See [ARCHITECTURE.md](./ARCHITECTURE.md) for details.

```
BlueZ (hci_core)
   │
   ▼
core/: aml_bt_core.c (device/HCI callbacks/config/debugfs)
       aml_bt_hci.c (command queue, up to 10 entries, 3s timeout, retry limit 3)
       aml_bt_data.c (ACL/SCO channel management and statistics)
       aml_bt_pm.c (OFF/SLEEP/ACTIVE state machine and statistics)
       aml_bt_dt.c (DT parsing: platform/firmware/GPIO/IRQ/clocks)
   │ open/close/send
   ▼
transport/: usb/aml_bt_usb.c   sdio/aml_bt_sdio.c
            uart/aml_bt_uart.c pci/aml_bt_pcie.c
   │ via CBW / SDIO func / tty ldisc / PCIe BAR
   ▼
Hardware: BT PMU(0xf03000) / AON(0xf00000) / ICCM(0x00300000) /
      DCCM(0x00400000) / shared SRAM rings / 15.4 FIFO
```

### 1.1 Module Dependencies (Actual Kbuild Modules)

Each `.c` in `Kbuild` is built as an independent module:

| Module | Source file | Description |
|------|--------|------|
| `core/aml_bt_core.ko` | `core/aml_bt_core.c` | Core device/HCI callbacks/config/debugfs |
| `core/aml_bt_hci.ko` | `core/aml_bt_hci.c` | HCI command queue and timeouts |
| `core/aml_bt_data.ko` | `core/aml_bt_data.c` | ACL/SCO channel management and statistics |
| `core/aml_bt_dt.ko` | `core/aml_bt_dt.c` | Device tree parsing and wake interrupt |
| `core/aml_bt_pm.ko` | `core/aml_bt_pm.c` | Software power state machine and PM ops |
| `transport/usb/aml_bt_usb.ko` | `transport/usb/aml_bt_usb.c` | USB CBW + SRAM rings; the only transport that carries HCI itself in the driver |
| `transport/sdio/aml_bt_sdio.ko` | `transport/sdio/aml_bt_sdio.c` | SDIO func1/2/5/7 sideband (power/AON/RC/GPIO/PM); W1/W1U/W2/W2L HCI all go over UART |
| `transport/uart/aml_bt_uart.ko` | `transport/uart/aml_bt_uart.c` | ttyS1 H4 + TCI firmware download |
| `transport/pci/aml_bt_pcie.ko` | `transport/pci/aml_bt_pcie.c` | W2-only PCIe sideband; HCI goes over UART |
| `platform/aml_bt_platform.ko` | `platform/aml_bt_platform.c` | Platform detection/configuration abstraction |
| `platform/aml_bt_w1.ko` / `aml_bt_w2.ko` / `aml_bt_w2l.ko` | `platform/aml_bt_w*.c` | Platform identification/configuration; `dev->base=NULL`, residual MMIO/DMA code does not execute |
| `firmware/aml_bt_firmware.ko` | `firmware/aml_bt_firmware.c` | Firmware loading/validation framework (now supports real raw headers and platform firmware names) |

> Inter-module exported symbols uniformly use `EXPORT_SYMBOL_GPL` to ensure other GPL modules can obtain symbols via `symbol_get()`; Linux 5.15's `__symbol_get()` rejects non-`GPL_ONLY` symbols.

### 1.2 Key Data Structures

`struct aml_bt_dev` (`core/aml_bt.h`) contains:
- `hci_dev *hdev`, `device *dev`, `list_head list`
- `enum aml_bt_platform platform` (W1/W1U/W2/W2L), `enum aml_bt_transport transport` (USB/SDIO/UART/PCIE)
- Resources: `base`, `irq`, `mem_res`, `clk_core/clk_peri`, `reset`, `vddio`, `reset_gpio/enable_gpio/btwakeup_gpio/hostwake_gpio`, `wake_irq`, `wake_irq_requested`, `wake_work_initialized`, `input_dev`, `input_registered`, `wakeup_source`, `wake_work`
- State: `flags` (`AML_BT_FLAG_RUNNING/RESET/TX_FLOW/RX_FLOW`), `spinlock_t lock`
- Queues: `workqueue`, `rx_work/tx_work/fw_load_work`, `rx_queue/tx_queue`, `acl_channels` + `acl_channels_lock`
- Configuration/firmware: `config` (`aml_bt_config`), `fw`, `fw_name[256]`
- Commands/PM: `cmd_queue`, `cmd_complete`, `cmd_result`, `pm_data`
- Transport callbacks: `open/close/send`, `read_reg/write_reg/read_mem/write_mem`, `transport_suspend/transport_resume`, `send_15p4`, `uart_prepare` (W1U SDIO ADD patch insertion point), `priv`, `coex`

Configuration items (`aml/aml_bt.conf`) are consistent with the legacy driver; field mapping is in `core/aml_bt.h: struct aml_bt_config` (`BtChip`, `BtPowerOn`, `BtRecovery`, `BtSink`, `BtAntenna`, `FirmwareMode`, `ChangePinMux`, `BrDigitGain`, `EdrDigitGain`, `Btfwlog`, `Btfactory`, `Btsystem`, `CanSwitchSBT`, `BtIsolation`, `ManfData`, `W1UManfData`, `APCF_config_manf_data`, `Manfcnt`). Among them, `ManfData` is parsed separately into `manf_data[48]`, separated from `apcf_manf_data[256]`, and only W2 USB writes it to `0x514970` after firmware download.

---

## Part 2: Core Implementation Details

### 2.1 Device Lifecycle (`core/aml_bt_core.c`)

```
transport probe (usb/sdio/uart/pcie)
  → aml_bt_alloc_dev(&client_dev, platform, &dev)
      allocates aml_bt_dev, hci_alloc_dev, initializes queues/locks/workqueue/debugfs/PM/command queue and default config
  → transport sets dev->open/close/send, dev->transport, dev->fw_name
  → aml_bt_register_device(dev)
      hdev->bus = HCI_USB/SDIO/UART/VIRTUAL（PCIE）
      hdev->open/close/send/setup/shutdown/flush/set_bdaddr/set_diag
      optional input/wakeup IRQ (only when dev->read_reg exists)
      hci_register_dev(), sysfs, coex_init(), add to global list

<HCI open (hciconfig hci0 up)>
  → aml_bt_open(hdev)
      set RUNNING; aml_bt_load_config(); dev->open(dev) (transport start/download firmware/poll)
      aml_bt_dev_reset(dev) (clear queues/stats/GPIO reset; does not reload or flash firmware)

<HCI close>
  → aml_bt_close(hdev)
      clear RUNNING; dev->close(dev); flush_workqueue()
  → aml_bt_unregister_device() → hci_unregister_dev() → aml_bt_free_dev()
```

Note: The legacy driver also does not start the hardware at probe time; the legacy USB flow triggers firmware download via `/dev/aml_btusb` open and registers HCI on close, while the legacy SDIO flow has userspace hciattach open `/dev/stpbt` to trigger the ADD patch and attach UART. Modern USB triggers `dev->open` from HCI open; SDIO (W1/W1U/W2/W2L) and W2 PCIe start `aml_bt_uart_start()` from a post-probe deferred work item and register HCI in UART (no userspace char device needed).

### 2.2 HCI Command Queue (`core/aml_bt_hci.c`)

- `aml_bt_cmd_queue_init()`: initializes `pending/active` lists, lock, timer, `max_commands=10`.
- `aml_bt_cmd_send(dev, skb, flags)`:
  - Immediate send condition: `num_pending < max_commands && list_empty(&active)`;
  - Otherwise enqueue to `pending`;
  - Start a 3s timer after sending; default `max_retries=3` (`NO_RETRY` is 0);
  - flags: `URGENT`, `NO_RETRY`, `SYNC`.
- Timeout handling `aml_bt_cmd_timeout_handler()`: retries if under the limit, otherwise removes and logs an error;
- `aml_bt_cmd_process_event()`: matches the opcode of `HCI_EV_CMD_COMPLETE`, removes active, completes synchronous wait;
- Others: `aml_bt_cmd_get_status/get_stats/cancel/cancel_all/cleanup`.

### 2.3 Packet Processing (`core/aml_bt_data.c`)

- Channel objects: `aml_bt_acl_chan` (handle, tx_mtu, rx_mtu, statistics) and `aml_bt_sco_chan` (handle, air_coding, frame_size, statistics);
- Functions: `aml_bt_data_chan_add/remove`, `send_acl/recv_acl`, `send_sco/recv_sco`, `get_chan_stats/clear_stats/cleanup`;
- Fragmentation/reassembly is handled by the HCI core (BlueZ) and transport queues; this module focuses on channel tracking and statistics; legacy USB/SDIO did not implement SCO TX, which needs to be completed.

### 2.4 Power Management (`core/aml_bt_pm.c`)

- States: `AML_BT_POWER_OFF(0)` / `SLEEP(1)` / `ACTIVE(2)`; `AML_BT_PM_SLEEP_TIMEOUT=180000ms` and `AML_BT_PM_WAKEUP_TIME=50ms` are retained constants only, and there is currently no automatic sleep timer (the timer handler is empty);
- Functions: `aml_bt_pm_init/cleanup`, `enter_sleep/exit_sleep`, `set/get_power_state`, `wakeup_irq`, `suspend/resume`, `runtime_suspend/resume`, `get_stats`, `aml_bt_pm_ops`;
- `enter_sleep()` calls `hci_suspend_dev()`, `dev->transport_suspend()`, and shuts down `enable_gpio` and clocks; `exit_sleep()` restores clocks/GPIO, calls `dev->transport_resume()`, `hci_resume_dev()` and `aml_bt_handle_wake_keys()`. Real AON/PMU/shared SDIO power sequencing is performed by the transport layer (see [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)).

### 2.5 Device Tree (`core/aml_bt_dt.c`)

- Match table: `aml,w1-bt`, `aml,w1u-bt`, `aml,w2-bt`, `aml,w2l-bt`;
- Properties: `aml,platform` (w1/w1u/w2/w2l), `aml,firmware`, `aml,clk-rate`, `aml,power-domain`, `interrupts`, `clocks` (`core`/`peripheral`), `reset-gpios`, `enable-gpios`/`bt_en-gpios`, `btwakeup-gpios`, `hostwake-gpios`;
- `aml_bt_parse_dt()` sets `dev->platform/irq/clk_*/gpio*`, and registers a falling-edge IRQ for `btwakeup` → `aml_bt_wakeup_isr()` → `aml_bt_wake_work()` + `wakeup_source`;
- The legacy driver DT node name is `aml_bt` + `btwakeup-gpios` (`of_find_node_by_name`); the modern driver is compatible with that node attribute and registers the `input_btrcu` input device, reading `RG_AON_A17(0xf00044)` bit5/6 after wakeup, clearing the bits, and reporting `KEY_POWER`/`KEY_NETFLIX(468)`.

---

## Part 3: Transport Layer

### 3.1 USB (`transport/usb/aml_bt_usb.c`)

- VID `0x1B8E`, PID:
  - W1U: `0x4C55`, `0x0541`
  - W2: `0x0601`, `0x0641`
  - W2L: `0x0801`, `0x0809`, `0x0811`, `0x0841`, `0x0849`, `0x0851`
- **Protocol correction**: This is not a generic HCI USB endpoint (constants like 0x81/0x02 are currently only defined and not used in the data path), but Amlogic private CBW commands + shared SRAM rings:
  - CBW 512B: `sig=0x43425355`, `tag=0x5da729a0`, `data_len`, `flag` (0/0x80), `len=16`, `cdb[0..3]` (opcode/addr/param/len), `buf[480]`;
  - opcode (`enum auc_cmd`): `CMD_DOWNLOAD_WIFI=0xC1`, `CMD_READ_REG=0xC4`, `CMD_WRITE_REG=0xC5`, `CMD_READ_SRAM=0xC8`, `CMD_WRITE_SRAM=0xC9`, `CMD_OTHER_CMD=0xCA`, etc.;
  - Endpoints: W1/W1U use EP1; W2/W2L use EP2;
  - W1U firmware flashing uses `WF_SRAM_RFU_ADDR=0x938000` as relay: write SRAM → `DRIVER_FW_STATUS(0x93d7fc) bit0=1` → `CMD_OTHER_CMD` sends target address/length → wait for FW to clear bit0; W2/W2L write target SRAM directly.
- Shared memory addresses, ring record formats, and TX 8-slot descriptors (prio/handle/status) are in [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md).
- Modern flow: `probe` registers HCI; `open` follows the legacy order per platform:
  - W1U: `sw_reset(7→4)` → `load_firmware` (first `RAM_PD=0`, before download `REG_DEV_RESET=7`, uses RFU SRAM `0x938000` + `CMD_OTHER_CMD`, skips ADD) → `init_rings` → `REG_DEV_RESET=0`;
  - W2: `powersave_clear` (A24 sets bit24, clears bit27/26; if PMU is asleep, wake and wait for A17 bit29 clear) → `sw_reset(5→4)` → `init_rings` → `load_firmware` (writes 48-byte `ManfData` to `0x514970` after download) → `AON_A52 bit0=1` → `REG_DEV_RESET=0`;
  - W2L: `powersave_clear` (A24 sets bit24 clears bit26, A16 clears bit28) → `init_rings` (additionally clears 15.4 pointer meta+0x08/0x1c/0x28/0x2c) → `sw_reset(7→4)` → `load_firmware` (does not write ManfData) → `REG_DEV_RESET=0`;
  - Start dynamic poll (normal 8ms / `meta+20` sink_mode 1ms, `poll_ms` can override); `send` enqueues to `tx_queue` → `tx_work` writes CMD FIFO/TX slots (15.4 only W2L EP2); `poll_work` parses type/event/data rings (15.4 only W2L) → `hci_recv_frame()`; `close` stops work/clears queues.
- Fixed:
  - Ring pointers uniformly use in-ring offsets; W1U 12-byte header/ADD offset and pre-download `DEV_RESET=7` fixed; W2/W2L reset state values per legacy code (W2 5/4, W1U/W2L 7/4);
  - `ManfData` and `APCF_config_manf_data` configuration parsing separated; post-download shared memory layout for W2 per legacy `RC list 0x514940 / ManfData 0x514970 / MAC 0x5149a0`;
  - `DRIVER_FW_STATUS INIT_FLAG` and 8 TX queue descriptor initialization; W2L 15.4 TX FIFO `0x703000`, and 15.4 RX/TX branches strictly restricted to W2L.
- Added: optional `cbw_inline` CBW reserved inline data (W2/ep2, <401 bytes, `resv[479]/[480]=0xff`) disabled by default; `meta+20` dynamic polling; USB suspend/resume/reset_resume hooked into core PM; W1U maintains `AON_A52 bit26`, W2 weak-references `w2_g_wifi_pm.bus_suspend_cnt`, W2L USB does not depend on `w2_g_wifi_pm`.
- Still needing hardware verification: W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` and `cbw_inline`; the data path is fixed as CBW/SRAM polling.

### 3.2 SDIO (`transport/sdio/aml_bt_sdio.c`)

- SDIO IDs:
  - W1: `0x8888:0x8888`
  - W1U: `0x1B8E:0x0500/0x0540`
  - W2: `0x1B8E:0x0600/0x0640`
  - W2L: `0x1B8E:0x0800/0x0810/0x0808/0x0840/0x0848/0x0850`
- **Architecture conclusion (verified against legacy source)**: In the legacy driver, HCI for all SDIO chips goes over UART (`aml_w1/aml_w1u_s/aml_w2_s → aml`, `aml_w2l_s → aml_15p4`); the legacy SDIO HCI ring/15.4 FIFO code was not an actual path and has been removed entirely in the modern driver.
- Function division and routing:
  - W1/W1U: BT/register window via func5 (`bt_base_reg=0x8150`), MISC_CTRL `0x5080` via func2, SRAM via func2 (W1U ADD exposed), `map_func=1`;
  - W2/W2L: BT/register window via func7 (`bt_base_reg=0x8170`), SRAM/RC list via func2 + `RG_SCFG_FUNC2_BADDR_A(0x8040)`, MISC_CTRL via func1, `misc_disable_bit=25`, `map_func=1`;
  - probe filters function numbers per platform: W1/W1U wait for func5, W2/W2L wait for func7, and no longer skip func7 because W2/W2L cards also expose func5 (WiFi rxdesc).
  - FUNC5/FUNC7 base-window accesses now use one `sdio_claim_host()` scope: BT `map_and_read/write`, `mem_read/write`, `setup_map`, and `download_block` use `*_locked` helpers after programming `RG_SDIO_IF_MISC_CTRL`/`bt_base_reg`/`sram_base_reg`; W1 WiFi (`aml_sdio` + mac80211) uses the bus-owner scope to batch status read/RX copy/TX completion fetch/IRQ clear and groups `bt_hi_read/write_word`, DPD download, and SDIO calibration into the same card-level claim, with cross-driver serialization via `sdio_claim_host()`.
- Modern flow:
  - `probe` selects platform/firmware name, sets `hci_via_uart=true` (all SDIO), allocates data/flags;
  - W1: deferred work item executes `aml_bt_sdio_w1_power_on()` (func1 `0x231` host_req + WiFi wake weak callback + PMU power-on, up to 12 attempts, 1s interval), then `aml_bt_uart_start()` on success; on remove executes `aml_bt_sdio_w1_power_off()`;
  - W1U: deferred work item enables func1/func5 then directly calls `aml_bt_uart_start()`; the ADD patch is no longer downloaded ahead of time, but is executed by UART through `dev->uart_prepare = aml_bt_sdio_w1u_uart_prepare()` between "after baud rate update" and "before UART firmware download": `setup_map → clear AON_A52 bit26 → download ADD to 0x00a12800 → read/write back AON_A53 system bit`;
  - W2/W2L: deferred work item enables func1/func7, `setup_map`, clears low-power flags (W2: A24 set bit24 clear bit27/26; W2L: A24 set bit24 clear bit26, A16 clear bit28), then `aml_bt_uart_start()`; no longer uses SDIO firmware download/HCI ring;
  - PM: attaches `aml_bt_pm_ops`; W1 suspend/resume maintains `AON_A15(0xf0003c) bit31`; W1U maintains `AON_A52(0xf000d0) bit26`; W2 uses `symbol_get(w2_g_wifi_pm)` to read `bus_suspend_cnt`; W2L uses `symbol_get(g_wifi_pm)` to read the legacy `drv_suspend_cnt` (the two symbols differ, skipped with a warning if missing); suspend writes rclist + `AON_A24 bit26=1/bit25=0`, resume decides wait/skip based on the corresponding counter, sets bit25, detects `PMU_A15` sleep state and `wake_fw`, waits for `A17 bit29` to clear, clears rclist;
  - RC list: W1U SDIO `0xa163c0` (legacy `FIFO_FW_SDIO_RC_LIST_ADDR`), W1U USB `0x93bba0`, W2/W2L `0x514940`; `bt_logctrl` via `RG_AON_A59(0xf000ec) bit[1:0]`.

### 3.3 UART (`transport/uart/aml_bt_uart.c`)

- Use cases: HCI for W1/W1U/W2/W2L SDIO and W2 PCIe (default `ttyS1`, H4/15.4, 115200→4M).
- Implementation: exclusive tty open (`tty_kopen_exclusive`) + custom line discipline; TCI vendor commands:
  - `TCI_READ_REG=0xfef0`, `TCI_WRITE_REG=0xfef1`, `TCI_UPDATE_UART_BAUDRATE=0xfef2`, `TCI_DOWNLOAD_BT_FW=0xfef3`;
  - Firmware download: `RW_OPERATION_SIZE=248`, ICCM address `0 + 256K`, DCCM address `0xd00000`;
  - Start CPU writes `0xa7000c=0x08000000`, via `0xfef2` writes `0xf03058=0x700`, msleep(600);
  - BDADDR written to `0xfc1a`, after HCI reset registers H4 `hci_dev` (`HCI_UART`).
- Fixed (against `aml_hciattach`):
  - Fixed the issue where `tty_set_ldisc()` sets `tty->receive_room` to 0, causing the tty core to drop all received data (`0xfef2` inevitably times out): ldisc open restores `receive_room=65536` and implements `receive_buf2`;
  - Firmware name selected per platform (W1 `w1_bt_fw_uart.bin`, W1U `w1u_bt_fw_uart.bin`, W2 `w2_bt_fw_uart.bin`, W2L `w2l_bt_15p4_fw_uart.bin`) and real header parsed (W1/W2/W2L 8 bytes, W1U 12 bytes including ADD offset and `0x0cc0006f` compatibility check, W2L 384K ROM);
  - Baud rate switching follows the legacy sequence: disable flow control 115200 → 4M → enable flow control, then write `0xa70014=0x01000000` (bit24 set, legacy code bytes `00 00 00 01`), `0xf03050=0` and read back;
  - `0xFC22` wakeup parameters strictly follow legacy `hciattach`: W1 does not send it; W1U sends the default APCF payload `{19 ff 01 0a 0b}` when `Manfcnt==0`, otherwise groups only by `W1UManfData` bitmap, returning `-EINVAL` if there is no valid group; W2/W2L always send the legacy hard-coded default APCF payload, without using the configured `ManfData`/`APCF_config_manf_data`;
  - RF parameters use `BtAntenna`/`BtSink` from configuration written to `0xf03040`; TCI order is `update_baudrate → dev->uart_prepare (W1U SDIO ADD patch) → download_fw`, and W1U without a callback retains the `/dev/stpbt` fallback.
  - HCI TX path implements tty partial-write continuation as in `hci_ldisc.c`: saves the unwritten `tx_skb`, sets `TTY_DO_WRITE_WAKEUP`, and reschedules `tx_work` in ldisc `write_wakeup`; ACL/SCO packets are no longer dropped when the UART xmit ring is full. The RX callback calls `tty_unthrottle` after processing.
  - Real-time diagnostics: when `HCI_EV_NUM_COMP_PKTS` is received, counts host-submitted ACL packets vs. controller completions; if the consecutive completion gap exceeds 100ms while ACL packets are still in flight, prints `HCI completion gap`, along with `tty_buf`/`room`/`txq`/`txskb`, age of the most recent ACL submission, number of 0/partial returns from `tty->ops->write()`, and age of the most recent TX stall, to distinguish controller air-interface stalls from host UART TX stalls.
  - Module parameter `flow_control` (default 1): when 0, UART switches to 2-wire mode and does not use CTS/RTS hardware flow control; can be overridden in `/storage/.config/modprobe.d/aml_bt_uart.conf` with `options aml_bt_uart flow_control=0`, for troubleshooting CTS flow-control stalls. Also completes `hdev->stat.byte_rx` statistics.
  - Module parameter `max_acl_pkts` (default 0, unlimited): before forwarding the `HCI_OP_READ_BUFFER_SIZE` Command Complete, clamps the controller-reported `acl_max_pkt` to this value, to verify whether A2DP stalls are related to the host occupying all 8 ACL buffers at once (can test with `options aml_bt_uart max_acl_pkts=2`).
  - Module parameter `acl_pace_ms` (default 10): enforces the minimum interval between consecutive ACL packets written by the host to UART; in practice combined with BR-only/CENTRAL it avoids A2DP bursts causing W1 controller completion stalls and PulseAudio bitpool drops. Set to 0 to disable pacing (stuttering/stalls will reappear).
  - completion gap logs now include UART RX-side information (`rx_gap`, `rx_batches`, `rx_batch`), to distinguish host RX processing delay from the controller genuinely not sending events.
  - Module parameter `gap_probe_ms` (default 0, disabled; can be set to 300 during diagnostics): after the HCI device is UP, an independent ordered workqueue checks periodically; when ACL packets are still in flight and the time since the last completion exceeds the threshold, during the stall actively sends `Read RSSI`, `Read Link Quality`, `Read Failed Contact Counter` (200ms timeout) and prints `HCI gap probe`, while reading the connected `hci_conn->mode/state`. If commands return quickly while ACL completions do not, the controller CPU/firmware is still running and the problem is in the air interface/RF/coexistence or connection state; if commands also time out, the controller firmware/UART response is stalled. The probe only sets a disabled flag in `hdev->close` and cancels synchronously after unregister, avoiding a lock inversion with the `req_lock` held by `hci_dev_do_close()`. Subsequent logs add `cmd_tx`/`byte_tx`/`cmd_cnt` (confirming the probe command was actually sent via UART rather than blocked by HCI command credit), connection-independent `Read Local Version (0x1001)` (`ver` field: if `ver` still returns quickly during the stall while connection-related commands time out, the controller main command handler is healthy and only the link layer/air interface is stalled), `Read Transmit Power Level (0x0c2d)` and `Read AFH Channel Map (0x1406)` (OGF 0x05/OCF 0x0006; the previously wrong `0x0c06` is rejected by the controller with Invalid HCI Command Parameters; outputs `txp`, `afh mode/ch`), and when `cmd_cnt=0` prints deferred instead of continuing to queue commands.
  - W1 single-antenna/dual-antenna test: `antenna_override=1` can switch to single antenna (`pmu_a16=0x95000000`), but long tests still show periodic completion gaps, and RSSI drops from about -55dBm with dual antennas to about -78~-83dBm, showing that single antenna is not a fix; currently reverted to the default using `BtAntenna=2` from `aml_bt.conf`.
  - Diagnostic/isolation module parameters: `antenna_override` (0/1/2, default -1 uses `BtAntenna` from `aml_bt.conf`) and `bt_sink_override` (0/1, default -1) can force-override RF parameters in `/storage/.config/modprobe.d/aml_bt_uart.conf`, avoiding the problem of only modifying the read-only firmware directory and having no effect; `max_acl_mtu` can clamp the controller-reported `acl_mtu` in the `HCI_OP_READ_BUFFER_SIZE` response, to verify ACL fragmentation size assumptions.
  - Module parameter `br_only` (default `false`): when set to `true`, sets the EDR inverse mask bits (`2-DH*`/`3-DH*`) on `hdev->pkt_type` at HCI open, globally disabling EDR (BR-only) for all devices, to isolate completion stalls/link timeouts caused by W1 EDR transfers.
  - Module parameter `br_only_addrs` (default empty): comma/space-separated list of remote Bluetooth addresses (e.g. `FC:58:FA:30:A0:47,AA:BB:CC:DD:EE:FF`), disabling EDR only for devices in the list while others keep EDR. Outbound connections (`HCI_OP_CREATE_CONN`) rewrite `pkt_type` in `hdev_send` to `(hdev->pkt_type | EDR inverse mask) & ACL_PTYPE_MASK`; incoming/already-established links additionally send `HCI_OP_CHANGE_CONN_PTYPE` in the role-switch work to restrict them to BR-only. Note that the kernel `bdaddr_t` is stored little-endian in HCI transport; the driver parses it in display order and then compares in reverse order.
  - Auto-detection and downgrade: `auto_br_only` (default `true`) enables per-ACL-connection completion statistics, `auto_br_stall_ms` (default `500`) is the decision threshold, and `auto_br_min_outstanding` (default `2`) is the minimum number of in-flight ACL packets. On Connection Complete, the driver creates a handle→remote address tracking entry; on TX it records per-handle submitted packet count/last TX time; on `HCI_EV_NUM_COMP_PKTS` it updates per-handle completed packet count and last completion time; additionally a delayed work checks `auto_br_stall_ms` after the last TX when multiple packets are in flight. Only when `tx_pkts > comp_pkts`, the in-flight count reaches the minimum, and both the last TX and last completion exceed the threshold is it judged a real stall (idle-period completion gaps are excluded because `last_acl_age` is small). After judging, the address is added to the runtime `learned_br` list (up to 16 entries), immediately triggering role_work to send `HCI_OP_CHANGE_CONN_PTYPE` for the current ACL (waiting for Command Status with 2s timeout), and subsequent Create Connection for that address uses BR-only directly; log `auto_br: completion stall ... learning BR-only`. The learned list is cleared after module unload/restart; to persist across restarts or avoid the brief downgrade stall on first connection, add the address to `br_only_addrs`.
  - Module parameter `force_central` (default `true`): when registering the HCI device, sets `hdev->link_mode |= HCI_LM_MASTER`, making active connections stay CENTRAL and requesting Central for incoming connections; also adds a delayed role-switch work: checks all ACL connections 300ms after Connection Complete, calling `hci_conn_switch_role(conn, HCI_ROLE_MASTER)` if still `HCI_ROLE_SLAVE`; retries 100ms after Encryption Change (encrypted); retries every 300ms after a failed Role Change event (up to 10 times). W1/speakers return `Role Change Not Allowed (0x21)` for `Switch Role` when unencrypted, and retrying after encryption succeeds, so retries are required rather than switching only once at connection time.
  - `aml_bt_sdio` exports `aml_bt_sdio_w1_read_pmu()`; `gap probe` logs add `pmu_err`, `pmu_a14/a15/a16` (BT PMU, A15[3:0] current state, 6=ACT, 8=SLEEP) and `aon_a53`, to determine whether the controller PMU powers down/sleeps during the stall and whether the shared AON configuration has been overwritten.
  - Module parameter `keepalive_ms` (default 0, disabled): periodically sends `Read Local Version` (50ms timeout) after HCI UP, to verify whether the controller enters an abnormal low-power state due to HCI/UART idleness. In practice `keepalive_ms=20` consumes HCI command credit/`req_lock` and interferes with the BlueZ connection flow, making headset connection impossible, so it is not recommended; the PMU probe has confirmed `pmu_a15=6` ACT, so this parameter is unnecessary.
  - Module parameter `uart_baud` (default 4000000): dynamically rewrites the UART mode register of TCI `0xfef2` (`0x00a30128`, 40MHz clock) and switches the local tty baud rate, supporting 1M/2M/3M/4M for troubleshooting 4M UART timing/firmware issues.
  - Sets `HCI_QUIRK_RESET_ON_CLOSE` per `hci_uart` default behavior and explicitly sets `dev_type=HCI_PRIMARY`: HCI Reset has already been sent at the end of firmware initialization, so the `hci_dev_open()` initialization stage does not send Reset again, consistent with the legacy `hciattach + hci_uart` flow.
  - BDADDR priority: MAC configured in `aml_bt.conf` → W1 eFuse BT MAC (`word2[31:16]` + `word3`, corresponding to legacy `AML_IWP_GET_BT_MAC`, read by `aml_bt_sdio_w1_read_efuse_mac()` via SDIO func5 accessing the `0xf04000` eFuse controller) → `/etc/bluetooth/aml/bt_addr` → CoreELEC `/storage/.config/bt_addr` → generate a random address with 22:22 prefix and write back to the persistent file.
- Coexistence/logging:
  - H4 RX parsing supports `HCI_15P4_PKT(0x10)` (4-byte header, length field at offset 2/3 plus 2), steering by first byte `0xFA`/`0xF5` to `/dev/aml_thread`, `/dev/aml_zigbee`; char device writes reuse the UART TX queue via `send_15p4`.
  - `bt_logctrl` is provided as a transport device sysfs attribute, reading/writing `RG_AON_A59` bit[1:0] (via `read_reg/write_reg`); `aml_rclist` is also a sysfs attribute.

### 3.4 PCIe (`transport/pci/aml_bt_pcie.c`, W2 only)

- Legacy PCIe Bluetooth corresponds only to W2 (VID `0x1F35`, PIDs `0x0602/0x0642/0x0682` all handled by `w2_bt`); `aml_hciattach`'s `aml_w2_p` uses UART `"aml"`, so **PCIe only performs AON/PMU/RC list/GPIO/PM sideband, with HCI and firmware download going over UART**; there is no PCIe HCI ring and no W2L PCIe variant. The firmware loading function in legacy `w2_pcie_bt.c` was not triggered by the hciattach path.
- Modern implementation:
  - PIDs 0602/0642/0682 all map to `AML_BT_W2`, firmware name `aml/w2_bt_fw_uart.bin`, and do not register PCIe HCI (releasing `hdev`);
  - BAR2/BAR4 mapping strictly uses the legacy `w2_pcie_ep_addr_range` table (BAR2: CPU `0x00000000/0x00200000`, DCCM `0x00d00000`, `0x00400000`, MAC `0x00a00000/0x00a10000`; BAR4: SYSTEM `0x60000000`, CPU `0x00300000/0x00500000`, `0x60800000/0x60400000/0x60b00000/0x60c00000`, AON `0x00f00000`);
  - Post-probe deferred work item loads configuration → clears W2 powersave flags (A24 set bit24 clear bit27/26) → `aml_bt_uart_start()`;
  - PM: weak-references `w2_g_wifi_pm.bus_suspend_cnt`; suspend writes rclist + A24 bit26=1/bit25=0; resume sets bit25, writes `PMU_A16` to wake based on `PMU_A15` sleep state and polls `A17 bit29` (4 retries × 6 × 10ms), and synchronizes rclist.
- W2 PCIe BAR mapping and coordination with the legacy W2 WiFi module still need hardware verification.

### 3.5 WiFi Driver Stack Status

- **W1 WiFi**: The Stage A–I mac80211 driver is in `wifi/w1/mac80211/` (`aml_w1_mac80211.ko`), and the shared SDIO/PMU module is in `wifi/w1/vmac/` (`aml_sdio.ko`). Stages A–I have been hardware-verified for 2.4/5 GHz HT/VHT80, hardware CAM (WEP40/WEP104/TKIP/CCMP), MFP software fallback, A-MPDU/Block Ack, PS, WoWLAN/ARP agent, AP/P2P GO/monitor/Action, AP 5 GHz VHT80, TX throughput, and sustained-transfer/SFTP stability (related root causes and `w1_health` diagnostics are in [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md)).
  - The legacy `vlsicomm` WiFi stack (`wifi_mac_*.c`, `wifi_cfg80211.c`, `rc80211_minstrel*`, legacy `wifi_drv_*`/`wifi_hal.c`/`wifi_hal_cmd.c`/`wifi_hif.c`/`crypto`, Android/legacy-kernel compatibility code and the `vmac1` hack) was deleted in Stage E;
  - `wifi/w1/vmac/` retains only `w1_sdio/w1_sdio.c` (exporting `w1_get_sdio_bus_ops()` GPL ops), `wifi_hal_txdesc.c`, and the HAL headers and RF/config files needed to build mac80211 (about 46 files);
  - `firmware/w1_wifi_fw.bin` is the main W1 WiFi firmware (208 KiB raw layout), loaded by the driver via `request_firmware("aml/w1_wifi_fw.bin")`;
  - CoreELEC `package.mk` builds `aml_sdio.ko` and `aml_w1_mac80211.ko` in order; `modules-load.d` loads `wifi_dummy`, `aml_sdio`, `aml_w1_mac80211`; `modprobe.d`'s `softdep aml_w1_mac80211 pre: wifi_dummy aml_sdio` guarantees the shared SDIO initialization order;
  - The former `vlsicomm` `bt_coexist`/`wifi_radio_disable`/`wifi_init_disable` debug parameters were removed with the legacy stack; for current W1 WiFi capabilities, tests, and limitations see [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) and [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md).
- W1 BT SDIO power-on aligned with legacy `sdio_driver_bt/bt_hal_plateform.c`:
  - Optionally calls `w1_set_wifi_bt_sdio_driver_bit()` exported by `aml_sdio.ko` via `symbol_get` to mark BT alive (avoiding mistakenly unregistering the shared SDIO driver when WiFi unloads), and waits for `w1_wifi_in_insmod` to clear and `w1_w1_sdio_after_porbe` to be set;
  - After setting `RG_BT_SDIO_PMU_HOST_REQ bit5`, loops `w1_host_wake_w1_req()` under the protection of `w1_aml_wifi_sdio_power_lock()` to confirm the WiFi firmware is active before writing PMU registers (same order as the legacy driver, with 5s timeout protection);
  - Cleanup of `AON_A15` bit31/30 is moved to after PMU power-on completes, consistent with the legacy platform probe order;
  - W1/W1U `RG_SDIO_IF_MISC_CTRL (0x5080)` changed to access via SDIO function 2 (legacy `aml_w1_bt_hi_read_word` via `hi_read_word -> func2`), with function 1 used only for `RG_SCFG_FUNC5_BADDR_A (0x8150)` and `RG_BT_SDIO_PMU_HOST_REQ (0x231)`; MISC_CTRL read-modify-write, `RG_SCFG_FUNC5_BADDR_A` setup, and func5 access are now combined in one `sdio_claim_host()` owner scope;
  - Reading the BT PMU `A12` snapshot is moved to after `w1_host_wake_w1_req()`, completely consistent with legacy `config_bt_pmu_reg()`;
  - `aml_sdio.ko`'s WiFi coordination symbols changed to `EXPORT_SYMBOL_GPL`: Linux 5.15's `symbol_get()` returns NULL directly for non-`GPL_ONLY` exported symbols, so the previous `EXPORT_SYMBOL` meant the above handshake code never actually executed; when symbols are missing, `request_module("aml_sdio")` attempts to load the common SDIO driver and logs a message.
  - After power-on completes, clear `RG_BT_SDIO_PMU_HOST_REQ (0x231) bit5` (the "clear wifi keep alive" step at the end of legacy `config_bt_pmu_reg()`), no longer leaving this keep-alive bit permanently at 1.
- **W2 WiFi**: **Not ported yet**; the modern tree has no `wifi/w2/`, neither `Kbuild` nor CoreELEC `package.mk` builds W2 WiFi, and `firmware/` has no `wifi_w2_fw_*.bin`/RF configuration.
- Legacy W2 WiFi is in `w2-aml/`, using a fullmac architecture (`aml_drv/fullmac` + `aml_drv/aml_bus`), supporting SDIO/USB/PCIe, building `w2.ko` + `w2_comm.ko`; it cannot be simply copied/reused with W1 vmac.
- Current decision: **W2 WiFi will not be ported for now**; the scope for a later port, required firmware/RF files, and CoreELEC integration steps are recorded in [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md).

---

## Part 4: Firmware Format and Loading

**Important correction**: Real firmware is not the `AML_BT_FW_MAGIC 0x414D4C01` + segment description format in `firmware/aml_bt_firmware.h`, nor is it the `amlogic/aml_bt_w*.bin` path.

| Platform/interface | Firmware name (`request_firmware` path) | Header format | ROM/ICCM/DCCM |
|-----------|-----------------------------------|--------|---------------|
| W1 UART | `aml/w1_bt_fw_uart.bin` | 8B: `iccm_total=0x50000`, `dccm=0x10000` | ROM 256K, ICCM 64K, DCCM 64K |
| W1U UART/USB/SDIO | `aml/w1u_bt_fw_{uart,usb}.bin` | **12B**: `iccm_total=0x50000`, `add=0x3c00`, `dccm=0x10000` | ROM 256K, ICCM 64K, ADD 15K, DCCM 64K |
| W2 UART/USB/SDIO | `aml/w2_bt_fw_{uart,usb}.bin` | 8B: `iccm_total=0x80000`, `dccm=0x20000` | ROM 256K, ICCM 256K, DCCM 128K |
| W2L UART/USB/SDIO | `aml/w2l_bt_15p4_fw_{uart,usb}.bin` | 8B: `iccm_total=0x98000`, `dccm=0x20000` | ROM 384K, ICCM 224K, DCCM 128K |

- Download addresses: ICCM target `BT_ICCM_AHB_BASE(0x00300000) + ROM_SIZE`, DCCM `0x00400000`; W1U SDIO ADD target `0x00a12800`.
- Special check: if W1U has `dccm_size == 0x0cc0006f` (`W1U_ROM_START_CODE`), handle it as an 8-byte header compatibility path (treating `add_size` as DCCM size) rather than skipping the entire download; for W1U SDIO this value indicates there is no SRAM patch and it can be skipped.
- UART TCI download uses logical base addresses `ICCM_RAM_BASE=0x000000`, `DCCM_RAM_BASE=0xd00000`.
- Post-download register configuration (legacy driver):
  - W1U USB: `REG_PMU_POWER_CFG` (clear `0xedffffff`, set antenna<<28|sink<<25|can_switch_SBT<<21), `RG_AON_A53` (clear `0xff7fffff`, system<<23);
  - W2/W2L USB/SDIO: `REG_DF_A194` isolation, `REG_FW_MODE` (W2L/PCIe), `REG_PMU_POWER_CFG` (clear `0xedffffff`), `RG_AON_A53` (clear `0xff4f0000`/`0xffcf0000`, pin_mux<<20|factory<<21|system<<23 etc., gain<<8|<<0), `RG_AON_A59` fw_log (clear `0xfffffffc`); finally `REG_DEV_RESET=0`;
  - W1/W1U SDIO: `RG_AON_A53` system<<23; W1U power-on goes through `config_bt_pmu_reg`.
- `firmware/aml_bt_firmware.c` has been changed to real raw header validation (no longer using the fictional magic/segment format), and `aml_bt_get_firmware_name()` returns the `aml/w*_bt_fw_uart.bin` path.
- For detailed fields and per-transport download steps, see [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md).

---

## Part 5: Platform Layer and Hardware Register Corrections

- Real chip registers (accessed via the transport layer):

| Register | Address | Function |
|--------|------|------|
| `RG_BT_PMU_A11` | `0xf0302c` | start_cpu_bnd/man; used to trigger BND unlock when the PMU FSM is stuck |
| `RG_BT_PMU_A12` | `0xf03030` | rtc/osc/gated/bb_reset/iso/wake_int/start_cpu/ana_*/efuse control (bit6/7 bb_reset manual pulse uses 0x40/0x80/0xc0) |
| `RG_BT_PMU_A13` | `0xf03034` | power_en threshold/man |
| `RG_BT_PMU_A14` | `0xf03038` | bit0 work_flg, bit1 ana_xosc_msk, bit2 ana_dpll_msk, bit3 power_en_msk, bit4 aon_iso_en_msk; write 0x1f on power-on, 0 on power-off |
| `RG_BT_PMU_A15` | `0xf0303c` | bit[3:0] PMU FSM current state (0=PWR_OFF, 1=PWR_XOSC, 2=XOSC_WAIT, 3=XOSC_DPLL, 4=DPLL_WAIT, 5=DPLL_ACT, 6=ACT_MODE, 7=ACT_SLEEP, 8=SLEEP_MODE, 9=SLEEP_WAKE, a=WAKE_WAIT, b=WAKE_XOSC) |
| `RG_BT_PMU_A16` | `0xf03040` | power_cfg: bit0/1 wake control (`wake_fw`: clear bit0, set bit1); bit30 disable FW power-down; bit31 BT powered-on flag (WiFi cross-check/coexistence: bit18 eSCO, bit19 slave, bit24 ACL, bit25 BLE, bit26 TDD); also `REG_PMU_POWER_CFG` |
| `RG_BT_PMU_A17` | `0xf03044` | pwr_off_sw[7:0]/hw[15:8] (power-on `0x700`, power-off `0x707`, etc.) |
| `RG_BT_PMU_A18` | `0xf03048` | iso_en_sw/hw (power-on `0x1700`, power-off `0x1787`) |
| `RG_BT_PMU_A19` | `0xf0304c` | ro_pwrup_ack |
| `RG_BT_PMU_A20` | `0xf03050` | rg_ram_pd_shutdown_sw (power-on 0; `REG_RAM_PD_SHUTDWONW_SW` at the same address) |
| `RG_BT_PMU_A22` | `0xf03058` | dev_reset_sw/hw; `REG_DEV_RESET` at the same address: upper 16 bits write mask, lower 16 bits value; bit0=PHY, bit1=MAC, bit2=CPU (`0x00070007` all held in reset, `0x00040004` CPU held only, `0` released to start; W2 `amlbt_sw_reset` is `((PHY\|CPU)<<16)\|(PHY\|CPU)`) |
| `REG_FW_MODE` | `0xf000e0` | bit[1:0] firmware mode (1=bt only, 2=15p4 only, 3=both) |
| `REG_DF_A194` | `0xf06308` | bit[1:0] isolation (W2/W2L) |
| `RG_AON_A15` | `0xf0003c` | W1 SDIO probe clears bit30/31; suspend sets bit31; resume clears per wake source; remove writes 0 |
| `RG_AON_A16` | `0xf00040` | W2L shutdown flag bit28; WiFi-side shutdown bit bit28 |
| `RG_AON_A17` | `0xf00044` | bit29 FW wake complete (FW clears to 0); bit5 POWER key, bit6 NETFLIX key |
| `RG_AON_A24` | `0xf00060` | W2/W2L: bit24 open/active, bit25 disable FW sleep, bit26 suspend, bit27 shutdown |
| `RG_AON_A52` | `0xf000d0` | W1U equivalent control register: bit24/25/26/27 semantics same as A24 |
| `RG_AON_A53` | `0xf000d4` | bit0-7 BR gain, bit8-15 EDR gain, bit14 WiFi `prevent fw sleep` (WiFi driver), bit20 pin_mux, bit21 factory, bit23 system |
| `RG_AON_A55` | `0xf000dc` | bit29 in legacy W1U commented-out code waits for BT wake (not enabled) |
| `RG_AON_A59` | `0xf000ec` | bit[1:0] fw_log level |
| SDIO func1 `0x231` | - | `RG_BT_SDIO_PMU_HOST_REQ`: bit5 keep-alive, bit0 request valid, bit[4:1] target PMU state (`PMU_PWR_OFF=0`, `PMU_SLEEP_MODE=8`) |
| `REG_FW_PC` | `0x200034` | FW PC sampling (shift right 6 bits), for debugging |

- When `aml_bt_platform_get_config()` reads `IORESOURCE_MEM`, it only records the physical address (`reg_base=NULL`) and prints a warning, without ioremapping; `AML_W*_REG_*` (0xc1000000 etc.) in `platform/aml_bt_w*.c` are self-invented register models that do not match the real chip, and with `dev->base=NULL` they will not execute; combo-chip PMU/AON should be accessed via the transport layer (usb/sdio/pci/uart).
- For the complete W1/W1U SDIO power-on/off sequence (including 0x231 host_req, A12/A14/A15/A17/A18/A20/A22, FSM waits and unlock), see Sections 2/3 of [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md).

---

## Part 6: Build and Integration

### 6.1 Build

```bash
make help            # Show build targets
make check_kernel    # Check kernel headers (default ../linux-amlogic or system kernel)
make modules         # Build all obj-m modules via Kbuild
make modules_install
make clean
```

- For CoreELEC packaging see `package.mk`: `kernel_make -C ${PKG_BUILD} M=${PKG_BUILD} KERNEL_SRC=... CONFIG_AML_BT_CORE=m ... modules`; install `.ko` to the module directory, and firmware (`aml_bt.conf`, `w*_bt_fw_*.bin`, `w1_wifi_fw.bin`, `btd`, `btiw`) to `/lib/firmware/aml`. W1 WiFi also builds `aml_sdio.ko` from `wifi/w1/vmac` and `aml_w1_mac80211.ko` from `wifi/w1/mac80211`.
- Note: The top-level `Makefile`'s `MODULES` lists only `aml_bt_core.ko`; the actual build relies on the per-`obj-m` definitions in `Kbuild`.

### 6.2 Installation and Loading

```bash
# Firmware paths
/lib/firmware/aml/{aml_bt.conf,w1_bt_fw_uart.bin,w1u_bt_fw_uart.bin,w1u_bt_fw_usb.bin,w2_bt_fw_uart.bin,w2_bt_fw_usb.bin,w2l_bt_15p4_fw_uart.bin,w2l_bt_15p4_fw_usb.bin,w1_wifi_fw.bin}

# Load (choose by transport)
insmod core/aml_bt_core.ko           # and its dependency modules (hci/data/dt/pm/platform/firmware)
insmod transport/usb/aml_bt_usb.ko   # or sdio/uart/pci
```

Module load order must satisfy symbol dependencies (`depmod`/`modprobe` or `insmod` order: core, platform, firmware, hci/data/dt/pm, and finally transport).

---

## Part 7: Test Plan

- For detailed commands and expectations see [TESTING.md](./TESTING.md), and for troubleshooting see [TROUBLESHOOTING.md](./TROUBLESHOOTING.md).
- Key verification points:
  1. Build: `make modules` with 0 warnings;
  2. Enumeration: `lsmod`, `dmesg`, `hciconfig -a` (USB uses in-driver HCI + SRAM rings; SDIO and PCIe use UART HCI);
  3. Firmware download logs: `request_firmware`, firmware size/header parsing, download address/length, CPU start;
  4. USB ring debugging: `RX ring offsets: type r=... w=...` (should be 0..size-1 offsets; SDIO/PCIe HCI goes over UART and does not use SDIO/PCIe HCI rings);
  5. Functionality: `hciconfig hci0 up`, `hcitool scan`, pairing/connection, A2DP, SCO (SCO TX must be completed first), long-term stability;
  6. W1 WiFi: `iw dev`/`iw phy`, STA 2.4/5 GHz HT/VHT80, hardware CAM/WPA2-CCMP, AP/P2P, A-MPDU, SFTP sustained transfer; `w1_health=1` to check TX inflight/firmware completion counts;
  7. PM: suspend/resume, WiFi coexistence suspend handshake (8s wait), GPIO wake/key reporting.

---

## Part 8: Device Tree Example (Modern)

```dts
bluetooth: bt@0 {
    compatible = "aml,w2-bt";          /* or aml,w1-bt / aml,w1u-bt / aml,w2l-bt */
    aml,platform = "w2";               /* w1 / w1u / w2 / w2l */
    aml,firmware = "aml/w2_bt_fw_usb.bin";
    aml,clk-rate = <24000000>;

    interrupt-parent = <&gic>;
    interrupts = <0 234 IRQ_TYPE_LEVEL_HIGH>;

    clocks = <&clk CLKID_AML_BT>;
    clock-names = "core";

    reset-gpios = <&gpio GPIOX_10 GPIO_ACTIVE_LOW>;
    enable-gpios = <&gpio GPIOX_11 GPIO_ACTIVE_HIGH>;
    btwakeup-gpios = <&gpio GPIOX_12 GPIO_ACTIVE_LOW>;
    hostwake-gpios = <&gpio GPIOX_13 GPIO_ACTIVE_LOW>;

    status = "okay";
};
```

- Legacy driver DTS uses node name `aml_bt` + `btwakeup-gpios`, without `aml,platform`; for compatibility with legacy DTBs, a fallback for `"amlogic,aml-bt"`/`"amlogic, aml-bt"` can be added in the driver.
- USB/SDIO devices match by bus ID and need no DT node; `aml,firmware` can override the default firmware name per transport.

---

## Appendix: Actual File Listing

```
aml_bt_modern/
├── Makefile / Kbuild
├── README.md
├── core/
│   ├── aml_bt.h, aml_bt_core.c
│   ├── aml_bt_hci.c/.h
│   ├── aml_bt_data.c/.h
│   ├── aml_bt_pm.c/.h
│   └── aml_bt_dt.c/.h
├── transport/
│   ├── usb/aml_bt_usb.c
│   ├── sdio/aml_bt_sdio.c
│   ├── uart/aml_bt_uart.c/.h
│   └── pci/aml_bt_pcie.c
├── platform/
│   ├── aml_bt_platform.c/.h
│   ├── aml_bt_w1.c
│   ├── aml_bt_w2.c
│   └── aml_bt_w2l.c
├── firmware/
│   ├── aml_bt_firmware.c/.h
│   ├── aml_bt.conf
│   ├── w1_bt_fw_uart.bin, w1u_bt_fw_uart.bin, w1u_bt_fw_usb.bin
│   ├── w2_bt_fw_uart.bin, w2_bt_fw_usb.bin
│   ├── w2l_bt_15p4_fw_uart.bin, w2l_bt_15p4_fw_usb.bin
│   ├── w1_wifi_fw.bin
│   └── btd, btiw
├── wifi/w1/ (aml_sdio.ko + aml_w1_mac80211.ko)
├── docs/zh_CN/ (Chinese docs: core docs + LEGACY_* reference docs + WiFi/firmware analysis docs)
└── docs/en/ (English counterparts of `docs/zh_CN/`)
```

---

**Last updated**: 2026-12-20 (aligned with current lifecycle/PM/platform layer/W1 WiFi status; both W1 Bluetooth and W1 WiFi have been verified on real hardware)
