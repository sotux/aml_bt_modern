# Amlogic Legacy BT Driver Source Overview

This document is compiled from the following legacy driver sources for reference during the `aml_bt_modern` refactoring:

- `aml_bt/`: BT kernel driver, userspace `aml_hciattach`, coexistence driver `coex_driver`
- `w1-aml/`: WiFi driver and PMU/interface register definitions for the W1-series WiFi/BT combo chip
- `w2-aml/`: WiFi driver and PMU/interface register definitions for the W2/W2L-series WiFi/BT combo chips

> Core design characteristic of the legacy driver: **the WiFi driver owns the physical bus (USB/SDIO/PCIe) and the chip power/PMU, while the BT driver acts as an upper-layer platform driver reusing the bus operations exported by the WiFi driver**. This differs significantly from the `aml_bt_modern` design, where the platform/transport layers are independent, and is a key point to note during porting.

---

## 1. Chip and Transport Matrix

| Chip Family | Transport | Kernel Driver Entry | Firmware File | Notes |
|-------------|-----------|---------------------|---------------|-------|
| W1 | UART | `aml_hciattach` + `coex_driver` | `w1_bt_fw_uart.bin` | Early chip; HCI and download both use UART H4/H5 |
| W1 | SDIO | `sdio_driver_bt` (`sdio_bt`) | `w1_bt_fw_uart.bin` (SDIO only handles power-on/patch/wakeup) | Shares SDIO with WiFi; HCI uses UART |
| W1U | UART | `aml_hciattach` | `w1u_bt_fw_uart.bin` | Has 15KB additional ICCM |
| W1U | SDIO | `w1u/w1u_sdio_bt.c` (+`sdio_driver_bt`) | `w1u_bt_fw_uart.bin` | SDIO handles power-on/patch download/wakeup; HCI uses UART |
| W1U | USB | `w1u/w1u_usb_bt.c` | `w1u_bt_fw_usb.bin` | Character device `/dev/aml_btusb`; registers HCI itself |
| W2 | UART | `aml_hciattach` | `w2_bt_fw_uart.bin` | 432KB ICCM + 128KB DCCM |
| W2 | SDIO | `w2/w2_sdio_bt.c` | `w2_bt_fw_uart.bin` | Character device `/dev/stpbt`; power-on/firmware use SDIO |
| W2 | USB | `w2/w2_usb_bt.c` | `w2_bt_fw_usb.bin` | Character device `/dev/aml_btusb` |
| W2 | PCIe | `w2/w2_pcie_bt.c` (`amlbt_w2p_init` is commented out by default in `w2_bt_entry.c`) | `w2_bt_fw_uart.bin` | Accesses BT via PCIe in the AON domain |
| W2L | UART | `aml_hciattach` + `coex_driver` | `w2l_bt_15p4_fw_uart.bin` | Supports BT + 15.4 (zigbee/thread); 384KB ROM |
| W2L | SDIO | `w2l/w2l_sdio_bt.c` | `w2l_bt_15p4_fw_uart.bin` | `/dev/stpbt` |
| W2L | USB | `w2l/w2l_usb_bt.c` | `w2l_bt_15p4_fw_usb.bin` | `/dev/aml_btusb`; includes a dedicated 15.4 FIFO |
| 2024 unified driver | USB/SDIO adaptive | `usb_driver_bt/amlbt.c` | Same as W1U/W2/W2L | A single module handles both character-device download and HCI |

### Interface Type Encoding (`amlbt_if_type`)

From `aml_bt/aml_bt/w1u/common.h` and `w2l/common.h`:

```c
#define AMLBT_PD_ID_INTF        0x7        /* bit[2:0] interface type */
#define AMLBT_PD_ID_FAMILY      (0x1f<<9)  /* family encoding */
#define AMLBT_INTF_SDIO         0x0
#define AMLBT_INTF_USB          0x01
#define AMLBT_INTF_PCIE         0x02
#define AMLBT_FAMILY_W1         (0x01<<9)
#define AMLBT_FAMILY_W1U        (0x02<<9)
#define AMLBT_FAMILY_W2         (0x03<<9)
#define AMLBT_FAMILY_W2L        (0x04<<9)
```

Actual module parameter values (see `aml_drv[]` in `aml_hciattach/aml_multibt.c`):

| Module | `amlbt_if_type` | Meaning |
|--------|-----------------|---------|
| `aml_w1u_s` | 1280 (`0x500`) | W1U + SDIO |
| `aml_w1u` | 1281 (`0x501`) | W1U + USB |
| `aml_w2_s` | 1536 (`0x600`) | W2 + SDIO |
| `aml_w2_u` | 1537 (`0x601`) | W2 + USB |
| `aml_w2_p` | 1538 (`0x602`) | W2 + PCIe |
| `aml_w2l_s` | 2048 (`0x800`) | W2L + SDIO |
| `aml_w2l_u` | 2049 (`0x801`) | W2L + USB |

Besides the low 3 interface bits there is also `FAMILY_VER` (bits 6-8); for example, the 0x100 part of 0x500 is the version bits.

---

## 2. Source Directory Structure

### 2.1 `aml_bt/aml_bt/` (Main BT Driver)

```
aml_bt/aml_bt/
├── w1u/                       # W1U series (USB + SDIO)
│   ├── w1u_bt_entry.c         # module_init: dispatch SDIO/USB by amlbt_if_type
│   ├── w1u_usb_bt.c           # W1U USB driver (char device + HCI, 4184 lines)
│   ├── w1u_sdio_bt.c          # W1U SDIO driver (power-on/patch/wakeup)
│   ├── common.c/h             # FIFO helpers, HCI constants, IOCTL definitions
│   ├── rc_list.c/h            # Remote controller list sysfs, firmware write, PM wakeup lock
│   ├── debug_dev.c/h          # debugfs/sysfs debug nodes
│   └── Makefile
├── w2/                        # W2 series (USB + SDIO + PCIe)
│   ├── w2_bt_entry.c
│   ├── w2_usb_bt.c
│   ├── w2_sdio_bt.c
│   ├── w2_pcie_bt.c
│   ├── common.c/h, rc_list.c/h, debug_dev.c/h
├── w2l/                       # W2L series (USB + SDIO, with 15.4 FIFO)
│   ├── w2l_bt_entry.c
│   ├── w2l_usb_bt.c
│   ├── w2l_sdio_bt.c
│   ├── common.c/h, rc_list.c/h, debug_dev.c/h
├── sdio_driver_bt/            # Shared SDIO bus and PMU control for W1/W1U
│   ├── w1_sdio.c/h            # Low-level SDIO read/write (CMD52/CMD53) + exported hif ops
│   ├── bt_hal_plateform.c/h   # BT SDIO platform driver, BT power-on/off sequence config_bt_pmu_reg
│   ├── chip_pmu_reg.h         # Common PMU registers
│   ├── chip_intf_reg.h        # AON/INTF registers
│   ├── rf_d_top_reg.h, wifi_*_addr.h and other register definitions
├── usb_driver_bt/             # 2024 unified driver
│   ├── amlbt.c                # USB/SDIO adaptive, includes firmware download protocol and HCI
│   ├── amlbt.h
├── aml_hciattach/             # Userspace tool (UART/USB firmware download + HCI attach)
│   ├── hciattach.c            # Main flow/argument parsing/device detection
│   ├── hciattach_aml.c        # UART HCI initialization and firmware download (TCI commands)
│   ├── hciattach_aml_usb.c    # USB char device initialization and firmware/register commands
│   ├── aml_multibt.c          # Auto-detect chip/interface, insmod/modprobe, rfkill power
│   ├── aml_conf.c/h           # aml_bt.conf parsing
│   ├── aml_comm.c/h           # Module table, MAC/version read/write helpers
│   ├── bt_fucode.h            # Built-in UART firmware arrays (W1/W1U/W2/W2L)
│   ├── aml_bt.conf            # Example configuration file
│   ├── aml_bt_rf.txt, a2dp_mode_cfg.txt
├── coex_driver/               # HCI UART protocol extensions (AML protocol, 15.4 demux, btlog)
│   ├── hci_aml.c/h            # hci_uart_proto registration
│   ├── hci_aml_thread.c/h     # Thread protocol char device /dev/aml_thread
│   ├── hci_aml_zigbee.c/h     # Zigbee char device /dev/aml_zigbee
│   ├── hci_aml_btlog.c/h      # btlog control device
└── firmware/                  # Prebuilt firmware and tool files
    ├── btd, btiw, *.bin
```

### 2.2 `w1-aml/` and `w2-aml/` (WiFi Driver and Register Definitions)

- Physical bus drivers: `w1-aml/project_w1/vmac/w1_sdio/w1_sdio.c`, `w2-aml/aml_drv/aml_bus/{w2_sdio.c,w2_usb.c,aml_w2_pci.c}`.
- Register definitions: `*/common/chip_bt_pmu_reg.h` (BT PMU A0-A22 bit fields), `chip_intf_reg.h` (AON register bit fields), `chip_pmu_reg.h`, `wifi_*_addr.h`.
- WiFi/BT power/coexistence handshake: the WiFi driver reads and writes registers such as `RG_BT_PMU_A16`, `RG_AON_A24/A53/A54`; for example, `w2-aml/aml_drv/aml_bus/usb_common.c` waits during USB suspend for the BT driver to clear `AON_A24 bit25`, waiting up to 8 seconds.
- `w2-aml/aml_drv/aml_bus/w2_sdio.c` exports `bt_hi_read_sram/write_sram/read_word/write_word`, which the W2/W2L SDIO BT driver calls via `w2_g_hif_sdio_ops`.
- `w2_usb.c` for W2/W2L USB exports `hi_write_word_for_bt / hi_read_word_for_bt / hi_write_sram_for_bt / hi_read_sram_for_bt`, which the 2024 `amlbt.c` calls via `g_auc_hif_ops`.

---

## 3. Module Loading and Device Nodes

### 3.1 Userspace Loading Chain

`aml_drv[]` in `aml_hciattach/aml_multibt.c` defines the two modules to load for each platform:

```c
{"aml_w1",    {{"aml_sdio",   ""},              {"sdio_bt", ""}}},
{"aml_w1u",   {{"w1u_comm",   "bus_type=usb"},  {"w1u_bt",  "amlbt_if_type=1281"}}},
{"aml_w1u_s", {{"w1u_comm",   "bus_type=sdio"}, {"w1u_bt",  "amlbt_if_type=1280"}}},
{"aml_w2_s",  {{"w2_comm",    "bus_type=sdio"}, {"w2_bt",   "amlbt_if_type=1536"}}},
{"aml_w2_p",  {{"w2_comm",    "bus_type=pci"},  {"w2_bt",   "amlbt_if_type=1538"}}},
{"aml_w2_u",  {{"w2_comm",    "bus_type=usb"},  {"w2_bt",   "amlbt_if_type=1537"}}},
{"aml_w2l_s", {{"w2l_comm",   "bus_type=sdio"}, {"w2l_bt",  "amlbt_if_type=2048"}}},
{"aml_w2l_u", {{"w2l_comm",   "bus_type=usb"},  {"w2l_bt",  "amlbt_if_type=2049"}}},
```

- Load the WiFi/common bus driver (`*_comm` / `aml_sdio`) first, then the BT driver (`*_bt` / `sdio_bt`).
- Detection: `aml_multibt.c` scans `/sys/bus/{pci,sdio,usb}/devices/*/uevent`, matches the VID/PID table to obtain `amlbt_name` (such as `aml_w2_u`), then `insmod`/`modprobe` the corresponding modules.
- Power type: `POWER_EVENT_EN/RESET/DEF` determines whether power is controlled via `CLR_BT_POWER_BIT` on `/dev/wifi_power` or via rfkill `bt-dev`.

### 3.2 Character Device Nodes

| Node | Owning Driver | Purpose |
|------|---------------|---------|
| `/dev/aml_btusb` (`AML_BT_CHAR_DEVICE_NAME`) | W1U/W2/W2L USB, 2024 `amlbt.c` | Triggers firmware download/initialization, configures BDADDR/vendor parameters; HCI dev is registered inside the driver |
| `/dev/stpbt` (`AML_BT_NOTE`) | W1U/W2/W2L SDIO BT, `sdio_driver_bt` | Opening triggers SDIO-side power-on/patch download; firmware control; `BT_DEVICE_PATH` in `aml_hciattach` |
| `/dev/BT_sdiodev` / class node `stpbt` | `sdio_driver_bt/bt_hal_plateform.c` | BT SDIO power driver state check (open requires `reg_config_complete`) |
| `/dev/aml_thread` | `coex_driver/hci_aml_thread.c` | 15.4 Thread data channel |
| `/dev/aml_zigbee` | `coex_driver/hci_aml_zigbee.c` | 15.4 Zigbee data channel |
| `/dev/bt_logctrl` | `coex_driver/hci_aml_btlog.c` | Firmware log control (`RG_AON_A59` bit0-1) |

### 3.3 HCI Device Registration

- **USB (W1U/W2/W2L)**: Inside the driver, `amlbt_hci_dev_init()` allocates `hci_dev` and sets `open/close/flush/send`; opening the character device completes firmware download, and on close (`amlbt_char_close`) `amlbt_register_hci_dev()` is called to register with BlueZ.
- **SDIO (W1U/W2/W2L)**: The legacy `w1u/w2/w2l_sdio_bt.c` only handles power-on, firmware/patch, power consumption and GPIO wakeup, **and does not contain an HCI data path**; HCI usually uses UART (`aml_hciattach` attaches to `hci_uart` with type `aml`/`aml_15p4`).
- **UART**: After `aml_hciattach` finishes firmware download, `hci_uart` provides the HCI device, and `coex_driver` registers the "AML" extension of the `HCI_UART_LL` protocol (supporting 15P4 frames).
- **2024 `amlbt.c`**: A single module contains both the USB/SDIO character-device firmware download and HCI registration logic.

---

## 4. Key Common Structures

### 4.1 Driver State Machine

In `w1u_usb_bt.c`:

```c
#define BT_DRV_STATE_SUSPEND_ENTRY BIT(0)
#define BT_DRV_STATE_SUSPEND       BIT(1)
#define BT_DRV_STATE_RESUME        BIT(2)
#define BT_DRV_STATE_RECOVERY      BIT(3)

enum bt_drv_state { BT_DRV_NONE, BT_DRV_CLOSED, BT_DRV_SUSPEND_ENTRY,
                    BT_DRV_SUSPEND, BT_DRV_RESUME_ENTRY, BT_DRV_RESUME };
```

The main loop `amlbt_irq_task()` periodically calls `amlbt_drv_state_process()` to handle suspend/resume/close/error recovery, then processes the data received in one polling iteration.

### 4.2 Log Levels

`w1u/common.h` defines `g_dbg_level` and the `BTA/BTD/BTI/BTP/BTW/BTE/BTF` macros; the default level is passed in via a module parameter (the W2 driver has no `g_dbg_level` module parameter).

### 4.3 Configuration and Module Parameters

Common module parameters: `amlbt_if_type` (chip + interface), `g_dbg_level` (W1U), `polling_time`, `amlbt_ft_mode` (FT test mode).

Configuration file path (driver `request_firmware`): `aml/aml_bt.conf`; some code in SDIO W2/W2L uses `aml_bt.conf` (note the path difference).

---

## 5. Related Documents

- [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) — Power-on/power-off/sleep-wakeup sequencing
- [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) — Firmware format and download flow
- [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md) — USB transport layer
- [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md) — SDIO transport layer
- [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md) — UART/hciattach flow
- [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md) — HCI data plane, power management, coexistence and debugging
- [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md) — Mapping from the legacy implementation to `aml_bt_modern` and list of differences/pitfalls
