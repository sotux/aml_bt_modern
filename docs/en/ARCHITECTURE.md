# AML Bluetooth Driver - Architecture Design (Verified Against Legacy Driver Sources)

> This document has been revised against the legacy driver sources in `aml_bt/`, `w1-aml/`, `w2-aml/` and the current implementation (2026-12-20).
> For authoritative descriptions of hardware registers, FIFO layouts, and power-on/download protocols, see:
> - [LEGACY_DRIVER_OVERVIEW.md](./LEGACY_DRIVER_OVERVIEW.md)
> - [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md)
> - [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md)
> - [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md)
> - [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md)
> - [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md)
> - [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md)
> - [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md)

## 1. Overall Architecture

```
┌──────────────────────────────────────────────────────────────┐
│                 BlueZ / Linux Bluetooth Core                 │
│                  (net/bluetooth/hci_*.c)                     │
└──────────────────────────────────────────────────────────────┘
                 ▲ hci_recv_frame()   │ hdev->send()
                 │                     ▼
┌──────────────────────────────────────────────────────────────┐
│           core/ (device & protocol common layer)            │
│  aml_bt_core.c : device alloc/register, HCI callbacks,      │
│                  debugfs, config loading                    │
│  aml_bt_hci.c  : HCI command queue (10 entries/3s timeout/  │
│                  max 3 retries)                             │
│  aml_bt_data.c : ACL/SCO channel management, MTU & stats    │
│  aml_bt_pm.c   : power state machine (OFF/SLEEP/ACTIVE)     │
│                  and stats                                  │
│  aml_bt_dt.c   : device tree parsing (platform/GPIO/IRQ/    │
│                  clock/firmware name)                       │
└──────────────────────────────────────────────────────────────┘
        │ dev->open/close/send          │ fw_name / config / PM
        ▼                               ▼
┌────────────────────────────┐   ┌────────────────────────────┐
│ transport/ Transport Layer │   │ platform/ Platform Layer   │
│  usb/aml_bt_usb.c          │   │  aml_bt_platform.c detect  │
│  sdio/aml_bt_sdio.c        │   │  aml_bt_w1.c / w2.c / w2l.c│
│  uart/aml_bt_uart.c        │   └────────────────────────────┘
│  pci/aml_bt_pcie.c         │   ┌────────────────────────────┐
└────────────────────────────┘   │ firmware/aml_bt_firmware.c │
        │                         └────────────────────────────┘
        ▼
┌──────────────────────────────────────────────────────────────┐
│          Chip hardware interfaces (Amlogic combo chips)     │
│  USB CBW / SDIO func1/2/5/7 / UART H4+TCI / PCIe BAR        │
│  BT PMU(0xf03000), AON(0xf00000), ICCM(0x00300000),         │
│  DCCM(0x00400000), shared SRAM FIFO (event/data/command/TX  │
│  queues)                                                    │
└──────────────────────────────────────────────────────────────┘
```

### 1.1 Key Hardware Model of the Legacy Driver (the Modern Implementation Must Follow)

1. **On Amlogic combo chips (W1/W1U/W2/W2L), BT and WiFi share the chip**:
   - BT control registers (BT PMU `0xf03000`, AON `0xf00000`) and BT internal RAM are not directly `ioremap`-able SoC MMIO; they are chip-internal AHB address spaces accessed through proprietary commands over SDIO/USB/PCIe/UART.
   - In the legacy driver, the WiFi driver owns the physical bus and exports access interfaces (`g_w1_hif_ops` / `w2_g_hif_sdio_ops` / `g_auc_hif_ops`); the BT driver is an upper-layer platform driver.
   - The modern driver registers its own usb/sdio/pci drivers, but the protocol semantics for accessing these registers must still be consistent with the legacy driver.
2. **All SDIO platforms (W1/W1U/W2/W2L) use UART for HCI**: The legacy `amlbt_iface[]` maps `aml_w1`/`aml_w1u_s`/`aml_w2_s` to `aml` (H4) and `aml_w2l_s` to `aml_15p4`; SDIO only handles BT PMU/AON power flags, firmware patches (W1U ADD), low-power control, GPIO wakeup, and RC list. The modern `transport/sdio/aml_bt_sdio.c` does not register an SDIO HCI ring for any of W1/W1U/W2/W2L; instead, it starts `aml_bt_uart_start()` via a delayed work item, and UART downloads the firmware and registers `hci0`.
3. **USB platforms use kernel HCI + USB CBW/SRAM rings**: W1U/W2/W2L USB devices register HCI via `transport/usb/aml_bt_usb.c`; HCI data is transferred through shared SRAM FIFO ring queues (see Section 5). USB HCI and the UART HCI of SDIO/PCIe are two independent paths.
4. **PCIe platforms (W2 only) also use UART HCI**: The legacy `w2_pcie_bt.c` and `aml_w2_p` (UART type `aml`) only handle AON/PMU, RC list, GPIO/input, and PM on PCIe BARs; firmware and HCI are carried by UART. The modern implementation has been rebuilt accordingly and no longer implements PCIe HCI rings or firmware download.
5. **W2L**'s 15.4 (Thread/Zigbee) channel (`HCI_15P4_PKT=0x10`) exists in the legacy kernel driver only in the USB dedicated RX/TX FIFOs (`0x00702000/0x00703000`), while the UART side is handled by `coex_driver`/`aml_15p4`; no 15.4 data plane implementation is seen on SDIO. The modern USB 15.4 path only takes effect for W2L.
6. **Firmware format uses a raw header** (no magic):
   - W1/W2/W2L: 8-byte header `[iccm_total (including ROM), dccm_size]`;
   - W1U: 12-byte header `[iccm_total, add_size, dccm_size]`; SDIO only downloads the 15KB ADD patch to `0x00a12800`.
   - See [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) for details.

### 1.2 WiFi Driver Stack Status (beyond Bluetooth)

- `wifi/w1/`: W1 WiFi Stages A–I are complete and verified on real hardware (including HT/VHT80, hardware CAM, A-MPDU/PS/WoWLAN, AP/P2P GO/monitor, TX throughput and continuous transfer/SFTP stability fixes); `w1/vmac` only retains the shared SDIO/PMU driver `aml_sdio.ko` and HAL headers/TX descriptor reuse files, and the WiFi protocol stack is provided by `aml_w1_mac80211.ko` in `w1/mac80211`; the legacy `vlsicomm` stack has been removed. The W1 WiFi firmware is `firmware/w1_wifi_fw.bin`.
- `wifi/w2/`: **Not yet ported**. The legacy W2 WiFi lives in `w2-aml/aml_drv` (fullmac + `aml_bus`, supporting SDIO/USB/PCIe, building `w2.ko`/`w2_comm.ko`), with an architecture different from W1 vmac; W2 WiFi is currently explicitly deferred from porting.
- Therefore, the interfaces in the Bluetooth driver that involve "WiFi common driver coordination" (`bus_suspend_cnt`, WiFi alive/ops, etc.) are currently reserved per the legacy driver protocol and have not yet been integrated with the W2 WiFi driver.
- For the complete status and follow-up porting list, see [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md).

## 2. Core Modules

### 2.1 Core Driver `core/aml_bt_core.c`

**Responsibilities**:
- `aml_bt_alloc_dev(dev, platform, &out)`: allocates `struct aml_bt_dev` and `hci_alloc_dev`, initializes queues/locks/workqueue/debugfs/PM/command queue and default configuration; does not set HCI callbacks or `hdev->bus`.
- `aml_bt_register_device()`: sets `hdev->bus` (USB/SDIO/UART/PCIE) and HCI callbacks according to `dev->transport`; initializes input/wakeup IRQ only when `dev->read_reg` is present; calls `hci_register_dev()`, `aml_bt_sysfs_register()`, `aml_bt_coex_init()` and adds to the global list.
- HCI callbacks: `aml_bt_open/close/send/setup/shutdown/flush`, plus `set_bdaddr` (`HCI_VSC_WRITE_BD_ADDR 0xfc1a`) and `set_diag`.
- `aml_bt_load_config()`: reads configuration via `request_firmware("aml/aml_bt.conf")` (`BtChip/BtPowerOn/BtSink/BtAntenna/FirmwareMode/ChangePinMux/BrDigitGain/EdrDigitGain/Btfwlog/Btfactory/Btsystem/CanSwitchSBT/BtIsolation/ManfData/W1UManfData/APCF_config_manf_data`, etc.).
- debugfs: `/sys/kernel/debug/aml_btz/{stats,config,debug_level}`; under `/sys/class/bluetooth/...` provides `aml_rclist`/`bt_logctrl` sysfs attributes; the coexistence/15.4 character devices are `/dev/aml_thread` and `/dev/aml_zigbee`.
- `aml_bt_dev_reset()`: clears queues and statistics, optional GPIO reset; does not reload or flash firmware (firmware download/boot is done by the transport layer `open`/UART path).
- `aml_bt_load_firmware()`: helper that caches an image into `dev->fw` via `request_firmware()`; there are currently no callers in the tree.

**State machine**:
```
[Uninitialized] --alloc--> [Allocated] --register--> [Registered]
     --hci open (aml_bt_open)--> [RUNNING] (dev->open(dev) starts transport, then dev_reset)
     --hci close (aml_bt_close)--> [Stopped] --unregister--> [Released]
```
Notes:
- USB firmware flashing happens on HCI `open` → `aml_bt_usb_open()` → `aml_bt_usb_load_firmware()`; SDIO/PCIe firmware and HCI both use UART: the delayed work item after probe calls `aml_bt_uart_start()`, and UART sequentially completes the TCI baud rate, the transport-layer pre-firmware callback (W1U SDIO ADD patch), TCI firmware download, and HCI registration.
- The legacy driver does not load/start BT during probe; instead, it proceeds in stages via character-device open (triggers download)/SDIO trigger and UART attach; the modern SDIO/PCIe is triggered uniformly by a delayed work item, and USB is triggered by HCI open.

### 2.2 HCI Command Handling `core/aml_bt_hci.c`

- `struct aml_bt_cmd_queue`: `pending` / `active` lists, `timeout_timer`, `max_commands=AML_BT_MAX_COMMANDS(10)`, statistics counters.
- `aml_bt_cmd_send(dev, skb, flags)`:
  - Extracts `opcode`; initially at most 1 in-flight command (`active` empty and `num_pending < max` → send immediately), others queued;
  - Sends to the transport layer via `hdev->send`;
  - Timeout `AML_BT_CMD_TIMEOUT_MS=3000`, default `max_retries=3` (`AML_BT_CMD_FLAG_NO_RETRY` can disable retries).
- `aml_bt_cmd_process_event()`: only handles `HCI_EV_CMD_COMPLETE (0x0e)`; after matching `opcode`, removes it from `active`, clears pending, and completes the synchronous wait.
- `aml_bt_cmd_send_sync()`: waits for completion of an `AML_BT_CMD_FLAG_SYNC` command using `dev->cmd_complete`.
- Note: BlueZ itself also manages HCI command timeouts; this queue is an additional software tracking layer, and duplicate retries with the transport layer should be avoided when using it.

### 2.3 Packet Handling `core/aml_bt_data.c`

- `aml_bt_data_chan_add/remove`: MTU and statistics list management for ACL handles.
- `aml_bt_data_send_acl/recv_acl`: encapsulates/forwards ACL skbs and updates statistics (the current implementation is a channel statistics and forwarding abstraction; actual fragmentation/reassembly is still done by the BlueZ HCI core and transport-layer queues).
- `aml_bt_data_send_sco/recv_sco`: SCO frame statistics/forwarding; SCO TX was not implemented in the legacy USB/SDIO drivers (`case HCI_SCODATA_PKT` is empty), and the new driver needs to complete it per the protocol.
- `aml_bt_data_cleanup()`: cleans up the channel list.

### 2.4 Power Management `core/aml_bt_pm.c`

- Software state machine: `AML_BT_POWER_OFF / SLEEP / ACTIVE`, `aml_bt_enter_sleep()` / `aml_bt_exit_sleep()` / `aml_bt_set_power_state()` / `aml_bt_get_power_state()`.
- `AML_BT_PM_SLEEP_TIMEOUT=180000ms` and `AML_BT_PM_WAKEUP_TIME=50ms` are retained only as constants; there is currently no automatic sleep timer (the timer handler is empty, so it will not automatically enter sleep after 180s).
- `dev_pm_ops`: `aml_bt_suspend/resume`, runtime PM, statistics `aml_bt_pm_get_stats()`.
- `enter_sleep()` calls `hci_suspend_dev()`, `dev->transport_suspend()`, and turns off `enable_gpio` and clocks; `exit_sleep()` restores clocks/GPIO, calls `dev->transport_resume()`, `hci_resume_dev()` and `aml_bt_handle_wake_keys()`. The real AON/PMU/shared SDIO power sequencing is performed by the transport layer (e.g., shared ops in `aml_sdio`).

### 2.5 Device Tree Support `core/aml_bt_dt.c`

- `compatible`: `aml,w1-bt`, `aml,w1u-bt`, `aml,w2-bt`, `aml,w2l-bt` (`aml_bt_of_match_table`).
- Properties: `aml,platform` (w1/w1u/w2/w2l), `aml,firmware`, `aml,clk-rate`, `aml,power-domain`, `reset-gpios`, `enable-gpios`/`bt_en-gpios`, `btwakeup-gpios`, `hostwake-gpios`, `interrupts`, `clocks` (`core`/`peripheral`).
- `aml_bt_parse_dt()`: parses the above properties; `btwakeup` GPIO falling-edge interrupt → `aml_bt_wakeup_isr()` → `aml_bt_wake_work()` and registers a `wakeup_source`.
- Compatible with the legacy driver's `of_find_node_by_name(NULL, "aml_bt")` + `btwakeup-gpios` (also supports `devm_gpiod_get_optional("btwakeup")`); registers `input_btrcu`, and after wakeup reads `RG_AON_A17(0xf00044)` bit5/6, clears the bits and reports `KEY_POWER`/`KEY_NETFLIX(468)`.

## 3. Platform Layer `platform/`

- `aml_bt_platform.c`: `aml_bt_platform_detect_type()` (prefers `aml,platform`, otherwise `aml,hw-rev`: ≥0x30 W2L, ≥0x20 W2, ≥0x10 W1, default W2), `aml_bt_platform_get_config()` (reads IRQ, features, fw_version; the MMIO resource only records the physical address, sets `reg_base=NULL` with a warning, and does not ioremap), `aml_bt_platform_name()`.
- `aml_bt_w1.c` / `aml_bt_w2.c` / `aml_bt_w2l.c`: independent platform drivers that only record platform identification/configuration information; in the modern code `dev->base` is always NULL, and they no longer ioremap or read/write fictional `AML_W*_REG_*`/`0xc1000000` MMIO models (residual hardware acceleration/DMA/cache code never executes and is dead code in the platform abstraction layer; it must not be treated as real hardware capability).
- `aml_bt_platform_type` has `AML_BT_PLATFORM_W1U=4` added, with `aml_bt_platform_name()` updated accordingly.
- **Important constraint**: real BT control/status is in the chip AHB domain (`0xf03000` PMU, `0xf00000` AON, `0x00300000` ICCM, `0x00400000` DCCM) and can only be accessed through transport-layer commands (provided by the `read_reg/write_reg/read_mem/write_mem` callbacks of `struct aml_bt_dev`):
  - USB: CBW `CMD_READ_REG/CMD_WRITE_REG/CMD_READ_SRAM/CMD_WRITE_SRAM`;
  - SDIO: func5 (W1/W1U) or func7 (W2/W2L) register/SRAM window (`RG_SCFG_FUNCx_BADDR_A` configures the upper 15 address bits);
  - PCIe: BAR-mapped AON/CPU domain;
  - UART: TCI `0xfef0/0xfef1` vendor commands.
  - Therefore, the ioremap-based PMU/IRQ register implementations in the platform drivers apply only to legacy SoC-integrated BT, not combo chips; the real W1 SDIO power-on sequence has been ported in `transport/sdio/aml_bt_sdio.c: aml_bt_sdio_w1_power_on()`.

## 4. Transport Layer `transport/`

### 4.1 USB (`transport/usb/aml_bt_usb.c`)

**Protocol**: Amlogic proprietary **USB CBW** commands (512 bytes, `sig=0x43425355`, `tag=0x5da729a0`, `flag=0 OUT / 0x80 IN`, `cdb[0]=opcode`, `cdb[1]=addr`, `cdb[2]=data/len`):
- Opcodes: `CMD_READ_REG=0xC4`, `CMD_WRITE_REG=0xC5`, `CMD_READ_SRAM=0xC8`, `CMD_WRITE_SRAM=0xC9`, `CMD_OTHER_CMD=0xCA`, `CMD_DOWNLOAD_BT=0xC1`, etc. (see `enum auc_cmd` in the legacy driver).
- Endpoints: W1/W1U use EP1 (`usb_data->ep=1`); W2/W2L use EP2 (`usb_data->ep=2`). The command phase uses bulk OUT (command + CBW); register reads/SRAM reads then use bulk IN; SRAM writes send the CBW first and then bulk OUT data.
- Legacy driver register write data is placed directly in CBW `cdb[2]`; W2 (`w2_usb.c`) additionally supports carrying an RX read pointer acknowledgment in CBW `resv[401]` (`UPDATE_FLAG 0x11223344`) and inline SRAM data inside the CBW when the length is <477 (`auc_build_cbw_add_data`); W2's `BT_INTR_TRANS_FLAG=0xc6a780c2` is the BT read command flag.

**Shared SRAM Layout (legacy driver/hardware semantics)**:

| Region | W1U | W2 / W2L |
|--------|-----|----------|
| Rx Queue (DATA) | `0x938000` len 4128 | `0x500000` len 4128 |
| Tx Queue (8×1032) | `0x939020` | `0x508000` |
| Register RAM | `0x93b060` (512B) | `0x510000` (512B) |
| Event/pointer region | `0x93b260` len 2364 (+RC/MAC) | `0x514000` len 2364 |
| Command FIFO | `0x93c260` len 2048 | `0x518000` len 4096 |
| DRIVER_FW_STATUS | `0x93d7fc` | `0x5101fc` |
| 15.4 FIFO (W2L) | - | RX `0x702000`/TX `0x703000` (0x800 each) |

Event/pointer region offsets: `+0x00` type r, `+0x04` event r, `+0x0c` data r, `+0x10` data w, `+0x14` sink_mode, `+0x20` type w, `+0x24` event w, `+0x3c` type ring (256B), `+0x13c` event ring (2048B), `+0x20` etc.

**Key correction — ring pointer semantics**:
- The read/write pointers stored in firmware ring buffers are **in-ring offsets** (0..size-1), not absolute SRAM addresses.
- Legacy `gdsl_fifo_init()` initializes `r/w` to 0; `gdsl_fifo_get_data()/copy_data()` access by `base_addr + offset` and write the offset back to the firmware pointer registers (masked with `& 0xff` or `& 0x1fff`).
- Both modern SDIO and USB use in-ring offsets and reset the read/write pointers to 0 during open/init_rings; the second read pointer (meta+8) for W2L 15.4 is also updated together when the read pointer is written back.

**Modern USB implementation flow (verified item by item against legacy `w*_usb_bt.c`)**:
- `aml_bt_usb_probe()`: identifies the platform by VID/PID (W1U/W2/W2L), sets the firmware name, saves `udev`, and registers HCI.
- `aml_bt_usb_open()`:
  - Initializes the TX work queue and poll delayed work; sets the SRAM base/size/EP per platform (EP1 or EP2);
  - W2/W2L first run `aml_bt_usb_powersave_clear()`: W2 sets `AON_A24 bit24=1` and clears bit27/bit26; W2L sets bit24=1, clears `AON_A16 bit28`, and clears `AON_A24 bit26`; if `PMU_A15&0xf` is in sleep state (7/8), write `PMU_A16` to clear bit0/set bit1 to wake, and poll `AON_A17 bit29` until cleared (50×20ms); W1U does not run this step (commented out in the legacy code).
  - Order follows the legacy driver: W1U `sw_reset(7/4) → load_firmware(RAM_PD=0, DEV_RESET=7, download ICCM/DCCM, PMU/A53 config) → init_rings → DEV_RESET=0`; W2 `powersave_clear → sw_reset(5/4) → init_rings → load_firmware(includes writing 48-byte ManfData to 0x514970) → AON_A52 bit0=1 → DEV_RESET=0`; W2L `powersave_clear → init_rings → sw_reset(7/4) → load_firmware → DEV_RESET=0`.
  - Firmware header/image: W1U uses a 12-byte header (`iccm_total/add_size/dccm_size`), downloads the ICCM patch and DCCM (skips the ADD region; the special `dccm==0x0cc0006f` takes the 8-byte compatibility path); W1U download uses RFU SRAM `0x938000` + `CMD_OTHER_CMD` polling `DRIVER_FW_STATUS bit0`; W2/W2L write SRAM directly and read back to verify.
  - `init_rings()`: sets `DRIVER_FW_STATUS bit1(INIT_FLAG)`, resets the type/event/data/cmd pointers, writes 8 TX queue descriptors; W2L additionally clears the 15.4 RX/TX pointers (meta +0x08/+0x1c/+0x28/+0x2c), and clears INIT_FLAG after all of this is complete.
  - Starts poll delayed work (normally 8ms; 1ms when `sink_mode` at `meta+20` is non-zero; `poll_ms` can override).
- `aml_bt_usb_poll_work()`: parses type ring → event/data ring → `deliver_*` → `aml_bt_cmd_process_event()` + `hci_recv_frame()`; 15.4 parses the independent RX FIFO (`0x702000`, r/w at meta+8/+28) only when `platform == AML_BT_W2L`, and demuxes via `aml_bt_coex_rx_15p4()`; writes back the type/event/15.4/data read pointers to `rx_event_base+0/4/8/12`.
- `aml_bt_usb_tx_work()`: CMD writes to the CMD FIFO ring and updates the write pointer; ACL/SCO scans the 8 TX slot descriptors (`info_base + i*16`: prio@+0, handle@+4, status@+8) and writes data into the slots; the `0x10/0xff` 15.4 branch is allowed only on W2L (EP2), and W2 no longer mistakenly writes `0x703000`.
- PM: `aml_bt_usb_suspend/resume` connects to the core PM. W1U maintains `AON_A52 bit26`; W2 handshakes through the weak reference `w2_g_wifi_pm.bus_suspend_cnt`; W2L legacy USB does not depend on `w2_g_wifi_pm` (its `g_wifi_pm` is only used for the SDIO path), and modern W2L USB no longer waits on the W2 WiFi PM symbol. Suspend writes rclist + `AON_A24 bit26=1/bit25=0`; resume wakes according to PMU state and waits for `A17 bit29` to clear.

### 4.2 SDIO (`transport/sdio/aml_bt_sdio.c`)

**SDIO function partitioning (legacy driver hardware facts)**:
- func1: proprietary register domain (CMD52/53), containing `RG_BT_SDIO_PMU_HOST_REQ=0x231`, `RG_SCFG_FUNCx_BADDR_A`, `RG_SDIO_IF_MISC_CTRL` (W1 at `WIFI_SDIO_IF+0x80`, bit23; W2/W2L same address, bit25).
- func2: random RAM access (the W2/W2L FW download channel `hi_random_ram_read/write`).
- func5: BT register/SRAM window for W1/W1U (the upper 17 address bits are written to `RG_SCFG_FUNC5_BADDR_A` as `addr & 0xfffe0000`).
- func7: BT register/SRAM window for W2/W2L (`RG_SCFG_FUNC7_BADDR_A`).
- The modern code selects by platform: W1/W1U `bt_func=5, map_func=1, sram_func=2, bt_base_reg=0x8150, misc_disable_bit=23`; W2/W2L `bt_func=7, map_func=1, bt_base_reg=0x8170, misc_disable_bit=25`.

**Access primitives**:
- CMD52 single byte (`sdio_readb/sdio_writeb`) for func1 registers (such as host_req);
- CMD53 (`sdio_memcpy_fromio/toio` or `sdio_readsb/writesb`) for SRAM/FIFO; the address is `addr & 0x1ffff`, with the upper 15 bits written to the BASE register;
- In the legacy driver all accesses are serialized by `wifi_bt_sdio_mutex` and check `bus_suspend_cnt`/`bus_err` (accesses are rejected while suspended or resuming).

**W1/W1U power-on sequence (`config_bt_pmu_reg(BT_PWR_ON)`, already ported to `aml_bt_sdio_w1_power_on`)**:
1. Ensure the SDIO common driver has probed (the legacy driver waits for `w1_sdio_after_porbe`), and wait for WiFi insmod to complete;
2. SDIO func1 `0x231 |= BIT(5)` keep-alive; if the WiFi driver is present, first call `w1_host_wake_w1_req()` to wake the WiFi FW;
3. `RG_BT_PMU_A14=0x1f` (work flag + unmask);
4. `0x231 &= ~BIT(0)` releases the PMU FSM, msleep(10);
5. `A17=0x700` (pwr_off), `A20=0x0` (RAM stays powered), `A18=0x1700` (iso), `A22=0x704` (reset), 1ms/10ms per step;
6. `A12` manual bb reset pulse: `&=0xffffff3f`, then write `|0x80` / `|0xc0` / `|0x80` / `|0x00` in sequence, 1ms each;
7. Write `0x231 |= (PMU_PWR_OFF<<1)|BIT(0)` → then `&=~0x1f` to release; msleep(20);
8. Poll `(RG_BT_PMU_A15 & 0xf) == PMU_ACT_MODE(0x6)` (every 5ms).
9. At the end, clear `0x231 bit5` keep-alive.
- The power-off sequence (`config_bt_pmu_reg(BT_PWR_OFF)`) is implemented in `aml_bt_sdio_w1_power_off()`; see Section 3 of the legacy document.

**Modern SDIO implementation (verified against legacy `w1u/w2/w2l_*_sdio_bt.c` and fictitious SDIO HCI ring removed)**:
- **Function number selection**: W1/W1U use func5 (`bt_func=5`, `map_func=1`, `sram_func=2`, `bt_base_reg=0x8150`, `misc_ctrl_func2=true`, MISC_CTRL bit23 accessed via func2); W2/W2L use func7 (`bt_func=7`, `map_func=1`, `sram_func=2`, `bt_base_reg=0x8170`, `sram_base_reg=0x8040`, `misc_disable_bit=25`, MISC_CTRL accessed via func1). Legacy W2/W2L cards also have func5 (WiFi rxdesc); modern probe filters function numbers by chip family, so W2/W2L no longer skip func7 because func5 exists.
- **Access routing**: register/AON accesses go through `bt_func` (W1 func5 / W2 func7) and `bt_base_reg`; W2/W2L SRAM/RC list accesses go through `sram_func` (func2) and `RG_SCFG_FUNC2_BADDR_A=0x8040`; W1U ADD exposure goes through func5 and func2 MISC_CTRL.
- **W1 path**: `probe_w1()`'s delayed work item performs PMU power-on (including func1 `0x231` host_req, WiFi wake weak callback, A14/A17/A20/A18/A22/A12, FSM wait, and clearing AON_A15 bit30/31), then `aml_bt_uart_start()` downloads firmware via UART and registers HCI; `transport_suspend/resume` maintains `AON_A15(f0003c) bit31` (legacy sdio_driver_bt platform callback semantics).
- **W1U path**: does not register SDIO HCI and does not call the SDIO firmware loader; the delayed work item enables func1/func5 and starts `aml_bt_uart_start()`. After the TCI baud rate update and before TCI firmware download, UART calls back `dev->uart_prepare = aml_bt_sdio_w1u_uart_prepare()`, which clears `AON_A52 bit26` → `setup_map` → downloads the 15KB ADD patch to `0x00a12800` → reads/writes back the `AON_A53` system bit, strictly matching the legacy `hciattach` order "baud → /dev/stpbt ADD patch → UART firmware". The W1U SDIO RC list address is the legacy `FIFO_FW_SDIO_RC_LIST_ADDR=0xa163c0` (USB remains `0x93bba0`).
- **W2/W2L path**: does not register SDIO HCI and no longer downloads firmware/HCI rings repeatedly through SDIO; the delayed work item enables func1/func7 and `setup_map()`, clears low-power flags per platform (W2: sets `AON_A24` bit24, clears bit27/26; W2L: sets `AON_A24` bit24, clears bit26, and also clears `AON_A16(f00040) bit28`), then calls `aml_bt_uart_start()`; UART is responsible for the actual firmware download (`w2_bt_fw_uart.bin` / `w2l_bt_15p4_fw_uart.bin`) and HCI registration.
- **PM**: attaches `aml_bt_pm_ops`; W1U maintains `AON_A52 bit26`; W2 weakly references `w2_g_wifi_pm.bus_suspend_cnt`, W2L weakly references legacy `g_wifi_pm` (`drv_suspend_cnt`) — the two symbol names differ, so each is checked/skipped separately; suspend writes rclist + `AON_A24 bit26=1/bit25=0`; resume checks the corresponding suspend count, sets bit25, wakes FW according to `PMU_A15` sleep state, waits for `A17 bit29` to clear, and W2/W2L clear the rclist.
- **RC list**: W1U SDIO 0xa163c0, W1U USB 0x93bba0, W2/W2L 0x514940 (via their respective SRAM channels rather than the register window).

### 4.3 UART (`transport/uart/aml_bt_uart.c`)

- Scenarios: the HCI channel for all SDIO platforms (W1/W1U/W2/W2L) and W2 PCIe; the kernel equivalent of the legacy userspace `aml_hciattach`.
- Flow (`aml_bt_uart_start` / `aml_bt_uart_fw_init`):
  1. Open `ttyS1` (`tty_kopen_exclusive`) and attach the custom line discipline (H4 receive parsing);
  2. Raw termios (115200 8N1, flow control);
  3. `TCI_UPDATE_UART_BAUDRATE (0xfef2)`, write the baud divider to `0x00a30128`, disable flow control, switch the host to 4M, then re-enable flow control; then TCI write `0xa70014=0x01000000` (set bit24), `0xf03050=0` and read back to verify;
  4. If the transport layer provides `dev->uart_prepare` (W1U SDIO), call it at this point; otherwise W1U keeps the `/dev/stpbt` fallback; the execution order matches the legacy `hciattach` "baud → W1U SDIO ADD patch → UART firmware";
  5. `TCI_DOWNLOAD_BT_FW (0xfef3)` downloads ICCM to `ROM_BASE` and DCCM to `0xd00000` in 248-byte packets; the firmware name is selected per platform (W1 `w1_bt_fw_uart.bin`, W1U `w1u_bt_fw_uart.bin`, W2 `w2_bt_fw_uart.bin`, W2L `w2l_bt_15p4_fw_uart.bin`); header parsing supports the W1U 12-byte header + ADD skip and `0x0cc0006f` compatibility, and the W2L 384K ROM;
  6. Write `0xa70014=0` (disable_event), write `0xf03040` (RF parameters: antenna<<28 / sink<<25), write `0xa7000c=0x08000000`, write `0xf03058=0x700` via `0xfef2` to start the CPU, msleep(600);
  7. `HCI_VSC_WRITE_BD_ADDR (0xfc1a)` writes BDADDR (priority: `aml_bt.conf` MAC → W1 eFuse BT MAC → `/etc/bluetooth/aml/bt_addr` / CoreELEC `/storage/.config/bt_addr` → random 22:22 prefix and persist);
  8. `0xFC22` wakeup parameter: W1 does not send it; W1U sends the default APCF payload `{19 ff 01 0a 0b}` when `Manfcnt==0`, otherwise concatenates `W1UManfData` groups according to the `Manfcnt` bitmap (returns `-EINVAL` if no valid group); W2/W2L always send the default APCF payload hard-coded in the legacy code (does not use configured `ManfData`/`APCF_config_manf_data`);
  9. `HCI_OP_RESET`; registers the H4 `hci_dev` (Bus=UART), TX goes through tty write, RX goes through ldisc parsing then `hci_recv_frame()`.
- **Modern implementation**: configuration parsing has been split into `ManfData` (separate `manf_data[48]`, used by W2 USB to write `0x514970`) and `APCF_config_manf_data`; W1U/W2/W2L firmware names and header parsing are fully supported per platform; H4 parsing and the coex character devices `/dev/aml_thread` and `/dev/aml_zigbee` are implemented, and `aml_rclist`/`bt_logctrl` are device sysfs attributes.

### 4.4 PCIe (`transport/pci/aml_bt_pcie.c`, W2 only)

- Legacy `w2_pcie_bt.c` only supports W2 (VID `0x1F35`, PIDs `0x0602/0x0642/0x0682` all handled by `w2_bt` with `AMLBT_IF_TYPE=1538`); the corresponding `aml_hciattach` entry `aml_w2_p` uses UART `"aml"`, so **PCIe only handles sideband functions on AON/PMU/RC list/GPIO/PM, while HCI and firmware download use UART**; there is no PCIe HCI ring and no W2L PCIe variant. The firmware loading function in legacy `w2_pcie_bt.c` is never triggered by the `hciattach` path.
- The modern code has been rebuilt accordingly:
  - All PCIe IDs (0602/0642/0682) allocate `AML_BT_W2`, with firmware name `aml/w2_bt_fw_uart.bin`, and do not register PCIe HCI (releases `hdev`); it no longer fictionalizes W2L PCIe/384K ROM/PCIe ring.
  - BAR mapping follows the legacy `aml_w2_pci.c` `w2_pcie_ep_addr_range` table exactly: BAR2 entries (CPU `0x00000000`, `0x00200000`, DCCM `0x00d00000`, `0x00400000`, MAC `0x00a00000`/`0x00a10000`) and BAR4 entries (SYSTEM `0x60000000`, CPU `0x00300000`, `0x60800000`, `0x60400000`, `0x60b00000`, `0x60c00000`, AON `0x00f00000`, CPU `0x00500000`).
  - The delayed work item loads configuration → clears W2 powersave flags (`AON_A24` sets bit24, clears bit27/26) → calls `aml_bt_uart_start()` to download firmware/register HCI via UART.
  - PM: weakly references `w2_g_wifi_pm.bus_suspend_cnt` to check WiFi suspend; suspend writes rclist + `AON_A24 bit26=1/bit25=0`; resume sets bit25, wakes by writing `PMU_A16` according to `PMU_A15` sleep state, and polls `AON_A17 bit29` (4 retries×6×10ms).
- Real W2 PCIe hardware verification of BAR mapping and coordination with the legacy W2 WiFi module is still required; W2 WiFi is not yet ported (see Section 1.2).

## 5. HCI Data Flow (Corrected)

```
Send (userspace → controller):
  BlueZ hci_send_frame()
    → hdev->send = aml_bt_send()
        ├─ stats cmd_tx/acl_tx/sco_tx
        ├─ dispatch: dev->send(dev, skb)   (transport layer)
        └─ transport layer:
            USB : tx_queue → tx_work → CBW writes CMD FIFO or TX slot (W2L also has 15.4 FIFO)
            UART: tx_queue → tx_work (H4 frames, ACL pacing/partial-write continuation; shared by W1/W1U/W2/W2L SDIO and W2 PCIe)
            SDIO/PCIe: carries no HCI; sideband only for power/AON/RC list/GPIO/PM

Receive (controller → userspace):
  USB: firmware writes shared SRAM rings (type/event/data, in-ring offset pointers)
    → aml_bt_usb_poll_work (dynamic 8ms/1ms)
        ├─ parse type ring → event ring → data ring (W2L only also parses 15.4 FIFO)
        └─ deliver_event() → aml_bt_cmd_process_event() + hci_recv_frame()
           deliver_acl/sco() → hci_recv_frame()
           deliver_15p4() → aml_bt_coex_rx_15p4() → /dev/aml_thread or /dev/aml_zigbee
  UART: tty input → custom line discipline H4 parsing (supports 0x10 15.4)
        → hci_recv_frame() or aml_bt_coex_rx_15p4()
```
Notes:
- USB uses the "firmware writes shared SRAM rings → host polls" model; HCI on SDIO/PCIe goes over UART and does not read SDIO/PCIe HCI rings.
- Event record format: each type ring entry is 4 bytes; event ring records are `[type?][event_code][plen][params...]` aligned to 4 bytes; data ring record header is 8 bytes (handle@+4, dlen@+6, data@+8, 4-byte aligned).
- The legacy SDIO/USB `CMD FIFO` read-clear-pointer/TX queue prio/handle/status triple semantics are used only by modern USB; the legacy SDIO HCI ring code was not a real path in the legacy driver and has been removed in the modern code.

## 6. Interrupt Handling and Wakeup

- The main interrupt in the legacy driver is the **BT wakeup GPIO** (falling edge on `btwakeup-gpios` of the DT node `aml_bt`): the IRQ handler only calls `schedule_work(&wake_work)`, and the work reads `RG_AON_A17`:
  - bit5 = POWER key, bit6 = NETFLIX key; after clearing the bits, report `KEY_POWER`/`KEY_NETFLIX` through the input device `input_btdrv`;
  - `irq_handle` controls whether to handle it (toggled during suspend/resume).
- The modern `aml_bt_dt.c` registers `input_btrcu`; `aml_bt_wakeup_isr` → `aml_bt_wake_work` activates the `wakeup_source`, reads and clears `RG_AON_A17` bit5/6, reports the keys, then calls `aml_bt_wakeup_irq()` to exit sleep.
- Platform/transport IRQs (`aml_bt_irq_handler`, `aml_bt_w1/w2/w2l_irq_handler`) exist, but the data path does not depend on them; for combo chips, real interrupt status should be queried via AON registers.

## 7. Power and Sleep Sequencing (Real Hardware)

See [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) for details. Key points:

| Platform/Register | Operation |
|-------------------|-----------|
| W1U / W2 / W2L | `RG_AON_A52` (W1U) or `RG_AON_A24` (W2/W2L): bit24 open/active, bit25 forbids FW sleep (1=forbid), bit26 suspend, bit27 shutdown; W2L shutdown uses `RG_AON_A16 bit28` |
| All platforms | `RG_AON_A17 bit29` = FW wakeup complete (cleared to 0 by FW); wait for this bit to clear, timeout 50ms×max 3 retries |
| All platforms | `RG_BT_PMU_A15 & 0xf` = PMU FSM state (0=PWR_OFF … 6=ACT_MODE, 8=SLEEP_MODE); `RG_BT_PMU_A16 bit0/1` control waking the FW (clear bit0, set bit1); bit30 forbids FW power-down; bit31 indicates BT is powered on (used by the WiFi side for coexistence/suspend handshake) |
| W1/W1U SDIO | SDIO func1 `0x231` host_req (bit5 keep-alive, bit0 request valid, bit[4:1] target PMU state); see Section 4.2 for the full power-on sequence |
| suspend flow (W2/W2L) | `if (bus_suspend_cnt==0)`: write rclist to FW → set AON_A24 bit26 → clear bit25 (allow FW sleep); otherwise error; `irq_handle=0` |
| resume flow | if `bus_suspend_cnt!=0`: queue/delay resume (W2L checks `drv_suspend_cnt`); otherwise set bit25 (forbid FW sleep) → if PMU is in sleep state (A15&0xf is 7/8) call `wake_fw()` → poll A17 bit29 until cleared (50ms×3) → clear rclist → set `irq_handle` according to `get_resume_method()` |
| WiFi/BT coordination | WiFi USB suspend waits for BT to clear `AON_A24 bit25` (up to 8s), then waits for WiFi `drv_suspend_cnt` (12s); BT reads `bus_suspend_cnt` to decide whether to wait |
| shutdown | write rclist → set AON_A24 bit27 (W2L additionally AON_A16 bit28); the WiFi side calls `g_bt_shutdown_func` then writes AON_A16 bit28 |

**Current modern PM state**: `core/aml_bt_pm.c` calls the transport layer's `transport_suspend/transport_resume` during suspend/resume; real AON/PMU operations are performed by the SDIO/USB/PCIe transport layers through their respective register/shared-memory callbacks; `platform/aml_bt_w1/w2/w2l.c` only retains platform identification information with `dev->base=NULL` and does not access fictional MMIO registers.

## 8. Error Recovery

- Accumulated transport-layer poll read failures (modern threshold >10) → `aml_bt_dev_reset(dev)`.
- `aml_bt_dev_reset()`: clears RX/TX queues and statistics, optional GPIO reset; does not reload/flash firmware; recovery usually requires reopening/restarting the corresponding transport or device (the legacy driver marked `BT_DRV_STATE_RECOVERY` and reopened the character device to complete it).
- Legacy USB driver states: `BT_DRV_STATE_SUSPEND_ENTRY/SUSPEND/RESUME/RECOVERY`; on RECOVERY it sets `usb_irq_task_quit=1`, completes `comp`, and wakes the wait queue; `res_deinit` skips writing FIFO pointers in recovery.
- The legacy driver uses `USB_END_LOCK`/`USB_BEGIN_LOCK` to serialize all CBWs; the 2024 version waits for `0xa10004==0x1b8e` on `bus_err`/`bus_reset_ongoing` and sets `bt_recovery=1`.
- The legacy SDIO driver rejects register/SRAM accesses when `bus_suspend_cnt!=0`, `bus_err`, or `is_recy_ongoing`.

## 9. Memory and Concurrency

Key members of the actual `struct aml_bt_dev` (`core/aml_bt.h`):
- Identity: `hdev`, `dev`, `platform`, `transport`, `flags`, `lock(spinlock_t)`;
- Resources: `base`, `irq`, `mem_res`, `clk_core/clk_peri`, `reset`, `vddio`, `reset_gpio/enable_gpio/btwakeup_gpio/hostwake_gpio`, `wake_irq`, `wakeup_source`, `wake_work`;
- Queues/work: `workqueue`, `rx_work/tx_work`, `fw_load_work`, `rx_queue/tx_queue`, `acl_channels` + `acl_channels_lock`;
- Command/PM: `cmd_queue`, `cmd_complete/cmd_result`, `pm_data`;
- Transport callbacks: `open/close/send`.

Concurrency notes:
- The HCI command queue uses `cmd_queue->lock(spinlock_t)`; `hci_core`'s `hdev->send` may be called in atomic context, so transport-layer `send` must only enqueue + `queue_work` and must not sleep.
- Transport-layer SRAM accesses require mutual exclusion (legacy driver `auc_usb_mutex`, SDIO `wifi_bt_sdio_mutex`/`sdio_lock`).
- USB `poll_work`/`tx_work` and HCI close need synchronized cancellation (`cancel_delayed_work_sync`/`cancel_work_sync`) to avoid UAF.

## 10. Fixed Items and Remaining Gaps (vs. Legacy Driver)

Fourth review corrections (2026-12-18):
1. Transport architecture correction: in the legacy driver, SDIO on W1/W1U/W2/W2L and W2 PCIe do not carry HCI; both HCI and firmware download use UART; only USB uses kernel HCI + SRAM rings. The modern implementation has removed the fictitious SDIO/PCIe HCI ring/firmware download and starts `aml_bt_uart_start()` via a delayed work item after SDIO/PCIe probe.
2. SDIO:
   - Function numbers are differentiated by platform: W1/W1U func5, W2/W2L func7; W2/W2L no longer skip func7 because func5 (WiFi rxdesc) exists.
   - Access routing: register/AON goes through `bt_func` + `bt_base_reg` (W1 0x8150 / W2 0x8170); W2/W2L SRAM/RC list goes through func2 + `0x8040`; MISC_CTRL goes through func2 on W1/W1U and func1 on W2/W2L.
   - W1U ADD patch is triggered by UART `dev->uart_prepare` "after updating the baud rate and before downloading UART firmware" (`setup_map → clear AON_A52 bit26 → download_add`), keeping the `/dev/stpbt` fallback; the W1U SDIO RC list address is corrected to `0xa163c0` (USB remains `0x93bba0`).
   - W2/W2L clear low-power flags on startup per the legacy SDIO path (W2: A24 set 24 clear 27/26; W2L: A24 set 24 clear 26, A16 clear 28).
   - PM: W2 weakly references `w2_g_wifi_pm.bus_suspend_cnt`, W2L weakly references `g_wifi_pm.drv_suspend_cnt`; W1 suspend/resume maintains AON_A15 bit31.
3. USB:
   - W1U 12-byte header/ADD offset corrected; W2/W2L gained `powersave_clear`, reset and initialization order, post-download register configuration and read-back verification.
   - `ManfData` and `APCF_config_manf_data` configuration parsing separated; W2 writes 48-byte `ManfData` to `0x514970` after download, W2L does not.
   - W2L 15.4 FIFO pointer reset and send path are W2L-only (EP2); W2 no longer mistakenly uses 15.4; PM symbols are differentiated by platform, and W2L USB does not wait for `w2_g_wifi_pm`.
4. UART:
   - Firmware names and header parsing cover W1U/W2/W2L; `0xFC22` wakeup parameter strictly follows the legacy `hciattach`: W1 does not send it; W1U sends default APCF when `Manfcnt==0`, otherwise only uses `W1UManfData` groups; W2/W2L always send the legacy hard-coded default APCF and do not use configured ManfData/APCF.
   - TCI order changed to `update_baudrate → uart_prepare → download_fw`.
5. PCIe: rewritten as a W2-only UART HCI sideband driver, no longer fictionalizing W2L/PCIe ring/firmware download; BAR2/BAR4 mapping follows the legacy `w2_pcie_ep_addr_range` table; implements A24 powersave/suspend/resume, PMU wakeup, A17 bit29 waiting, and RC list synchronization.

Still requiring hardware verification / kept differences:
1. **Hardware verification status**: W1 SDIO+UART Bluetooth and W1 SDIO mac80211 WiFi have been verified on real hardware; W1U/W2/W2L UART/USB/SDIO and W2 PCIe have only completed source comparison and build verification, not hardware verification.
2. USB: W2 `BT_INTR_TRANS_FLAG`/`w2_auc_cmd_rxrd_set` are part of the CBW carry protocol between the WiFi common driver and firmware; the current BT transport does not force them on (`cbw_inline` is off by default and can be enabled after confirming in testing); the USB data plane is fixed to CBW/SRAM polling (unused URB pool dead code removed).
3. SDIO/USB/PCIe weakly reference `w2_g_wifi_pm` for the W2 WiFi suspend handshake; W2L SDIO uses `g_wifi_pm`; if the corresponding WiFi driver is not loaded, the handshake is skipped with a warning.
4. The W2L 15.4 USB FIFO frame format/ring pointer offsets follow legacy `w2l_usb_bt.c` and still require W2L hardware verification.
5. RF parameters still follow `BtAntenna`/`BtSink` from `aml_bt.conf`; the legacy `#if 0` `aml_bt_rf.txt`/`a2dp_mode_cfg.txt` parsing is not enabled.
6. `platform/aml_bt_w*.c` still contains unexecuted AI-generated HW acceleration/DMA/cache dead code; `dev->base` is NULL and MMIO is never accessed, and it can be cleaned up later.

---

**Last Updated**: 2026-12-20 (aligned with current lifecycle, PM, platform layer, W1 WiFi status, and W1 hardware verification scope)
