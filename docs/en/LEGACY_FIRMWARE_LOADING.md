# Amlogic Legacy BT Driver Firmware Loading — Detailed Explanation

This document covers the firmware file format, RAM layout, download protocols for each transport (USB/SDIO/UART/PCIe), post-download register configuration, and MAC/remote-controller data/vendor data writes. Source files:

- `aml_bt/aml_bt/w1u/{w1u_usb_bt.c,w1u_sdio_bt.c}`
- `aml_bt/aml_bt/w2/{w2_usb_bt.c,w2_sdio_bt.c,w2_pcie_bt.c}`
- `aml_bt/aml_bt/w2l/{w2l_usb_bt.c,w2l_sdio_bt.c}`
- `aml_bt/aml_bt/usb_driver_bt/amlbt.c`
- `aml_bt/aml_bt/aml_hciattach/{hciattach_aml.c,hciattach_aml_usb.c,aml_conf.c}`
- `aml_bt/aml_bt/firmware/*.bin`

---

## 1. Firmware File Format

Firmware file names and directory are `/lib/firmware/aml/...` (the driver's `request_firmware` name carries the `aml/` prefix; some SDIO code uses the name without a prefix).

| Chip/Interface | Firmware name | File size | Header fields (u32 LE) | Layout |
|-----------|--------|---------|------------------|------|
| W1 / UART | `w1_bt_fw_uart.bin` | 393224 | `0x50000`, `0x10000`, `0x0cc0006f` | 8-byte header + 0x40000 ROM + 0x10000 ICCM + 0x10000 DCCM |
| W1U / UART | `w1u_bt_fw_uart.bin` | 408588 | `0x50000`, `0x3c00`, `0x10000` | **12-byte header** (iccm/add/dccm) + 0x40000 ROM + 0x10000 ICCM + 0x3c00 add + 0x10000 DCCM |
| W1U / USB | `w1u_bt_fw_usb.bin` | 408588 | `0x50000`, `0x3c00`, `0x10000` | Same as above (ICCM content differs from the UART version, differing from byte 0x40024 onward) |
| W2 | `w2_bt_fw_uart.bin` / `w2_bt_fw_usb.bin` | 655368 | `0x80000`, `0x20000` | 8-byte header + 0x40000 ROM + 0x40000 ICCM + 0x20000 DCCM |
| W2L | `w2l_bt_15p4_fw_uart.bin` / `..._usb.bin` | 753672 | `0x98000`, `0x20000` | 8-byte header + 0x60000 ROM(384KB) + 0x38000 ICCM + 0x20000 DCCM |

### 1.1 Header Parsing Rules (Legacy Code)

**8-byte header (W1/W2/W2L):**
```c
iccm_size = le32(data[0..3]);   // total size including ROM: ROM_SIZE + ICCM size
dccm_size = le32(data[4..7]);
iccm_buf  = &data[ICCM_ROM_SIZE + 8];
dccm_buf  = &data[iccm_size + 8];
```
- `ICCM_ROM_SIZE`: `256*1024` for W1/W1U/W2, `384*1024` for W2L.
- The third u32 of W1 (`0x0cc0006f`) is actually the ROM start instruction (`W1U_ROM_START_CODE`), not a header field.

**12-byte header (W1U, per `w1u_sdio_bt.c` and `hciattach_aml.c`):**
```c
iccm_size = le32(data[0..3]);   // including ROM: 0x50000
add_size  = le32(data[4..7]);   // 0x3c00 (about 15KB "additional ICCM")
dccm_size = le32(data[8..11]);  // 0x10000
// Special check: if dccm_size == W1U_ROM_START_CODE(0x0cc0006f), treat as "sram code size 0",
//                or treat add_size as dccm_size (compatibility handling in hciattach)
iccm_buf = &data[ICCM_ROM_SIZE + 12];
add_buf  = &data[iccm_size + 12];
dccm_buf = &data[iccm_size + add_size + 12];
```
- `hciattach_aml.c`: for W1U_UART it first reads 4-7 as `add_iccm`, then reads 8-11 as `dccm_size`; if `dccm_size == 0xcc0006f` they are swapped (`dccm_size = add_iccm; add_iccm = 0`). During download it skips the 12-byte header, reads ICCM, then `lseek(add_size)` to skip the additional ICCM, then reads DCCM.

> **Offset inconsistency in legacy drivers (important pitfall)**:
> - `w1u_usb_bt.c` / `w2/w2_usb_bt.c` / `w2l_usb_bt.c` / `w2_sdio_bt.c` / `w2l_sdio_bt.c` all compute `iccm_buf = data[ICCM_ROM_SIZE+8]`, `dccm_buf = data[iccm_size+8]` using the **8-byte header**.
> - For W2/W2L this matches the file format; but for W1U files (actually a 12-byte header + additional add region), the USB W1U driver starts ICCM 4 bytes before the end of ROM and starts DCCM 4 bytes before the end of ICCM (downloading with fixed `ICCM_SIZE=0x10000`, `DCCM_SIZE=0x10000`), giving a 4-byte offset and ignoring the add region. `w1u_sdio_bt.c` and `hciattach` handle the 12-byte header correctly.
> - Recommendation for modern refactoring: **always parse driven by the header fields** (read 3 u32s for W1U, 2 u32s for others) instead of relying on the constant `ICCM_ROM_SIZE+8` offset.

### 1.2 Firmware SRAM/Address Layout

| Symbol | Address | Description |
|------|------|------|
| `BT_ICCM_AHB_BASE` | `0x00300000` | ICCM AHB mapping base address |
| `ICCM_ROM_SIZE` | W1/W1U/W2=0x40000; W2L=0x60000 | ROM occupied size; actual ICCM load address = `BT_ICCM_AHB_BASE + ICCM_ROM_SIZE` |
| `BT_DCCM_AHB_BASE` | `0x00400000` | DCCM base address |
| `ICCM_RAM_BASE` (hciattach) | `0x000000` | Logical offset base for ICCM in UART download commands (adds `iccm_base*1024`) |
| `DCCM_RAM_BASE` (hciattach) | `0xd00000` | DCCM base address in UART download commands |
| `BT_ADD_BASE` (W1U SDIO) | `0x00a12800` | Destination address for additional ICCM download |
| Download block size | USB: `USB_DOWNLOAD_LEN=4096` (`amlbt.c` is `20*1024`); SDIO/PCIe: `DOWNLOAD_SIZE=4096` (W1 SDIO `4`) |
| Max block limit | USB SRAM single read/write ≤ `1024*20` (20KB) | Checked by `auc_write_sram_by_ep/auc_read_sram_by_ep` |

---

## 2. USB Firmware Download

### 2.1 W1U USB (`w1u/w1u_usb_bt.c`)

1. **Read file**: `request_firmware("aml/w1u_bt_fw_usb.bin")` (FT mode reads `w1u_bt_fw_usb_test.bin`).
2. **Stop CPU/reset**: `amlbt_char_open()` first calls `amlbt_sw_reset()` (see power-sequence doc).
3. **Release RAM power-down**: write `REG_RAM_PD_SHUTDWONW_SW (0xf03050) = 0`.
4. **Download flow** `amlbt_download_firmware()`:
   - Write `REG_DEV_RESET = ((BIT_CPU|BIT_MAC|BIT_PHY) << DEV_RESET_HW)` = `0x7` (pmu up)
   - **W1U uses an "RFU SRAM relay + command" protocol**, not direct word-by-word writes:
     ```
     amlbt_write_firmware(src, len, target_addr):
         amlbt_write_sram(src, WF_SRAM_RFU_ADDR=0x938000, len, USB_EP1)
         read DRIVER_FW_STATUS(0x93d7fc), set bit0 SRAM_FD_DOWNLOAD_W
         write back DRIVER_FW_STATUS
         auc_send_cmd(target_addr, len)    // send CBW, CDB=CMD_OTHER_CMD, addr, len
         while (read DRIVER_FW_STATUS & SRAM_FD_DOWNLOAD_W) { /* wait for FW to clear bit */ }
     ```
   - ICCM: starting at `BT_ICCM_AHB_BASE + 0x40000`, write 0x10000 bytes in a 4KB loop
   - DCCM: starting at `BT_DCCM_AHB_BASE`, write 0x10000 bytes in a 4KB loop
   - No read-back verification (W1U USB)
5. **Post-download configuration**:
   - `REG_PMU_POWER_CFG`: clear `0xedffffff`, set `antenna<<28 | bt_sink<<25 | can_switch_SBT<<21`
   - `RG_AON_A53`: clear `0xff7fffff`, set `system<<23`
6. **Free firmware buffer**, return.
7. **Start CPU**: after `amlbt_res_init()`, `amlbt_char_open` writes `REG_DEV_RESET = 0` and samples `REG_FW_PC`.

### 2.2 W2 / W2L USB (`w2/w2_usb_bt.c`, `w2l/w2l_usb_bt.c`)

- Interface: `amlbt_write_sram/read_sram` execute via CBW over `USB_EP2` (4KB per operation).
- Download flow (`amlbt_download_firmware`):
  ```
  write REG_RAM_PD_SHUTDWONW_SW=0
  write REG_DEV_RESET = ((PHY|CPU)<<16)|(PHY|CPU)   // W2 has no MAC; W2L includes MAC
  for ICCM (BT_ICCM_AHB_BASE+ICCM_ROM_SIZE, size ICCM_SIZE):
      every 4KB: write_sram -> read_sram into check_buf -> memcmp verify, fail returns -1
  for DCCM (BT_DCCM_AHB_BASE, DCCM_SIZE):
      every 4KB: write_sram -> read_sram -> memcmp verify
  ```
- Post-download configuration (W2/W2L USB):
  - `REG_DF_A194 (0xf06308)` bit0-1 = `isolation`
  - W2L additionally writes `REG_FW_MODE (0xf000e0)` bit0-1 = `fw_mode` (W2 doesn't? W2 USB does not set FW_MODE, only W2L)
  - `REG_PMU_POWER_CFG`: `antenna<<28 | bt_sink<<25` (mask `0xedffffff`)
  - `RG_AON_A53`:
    - W2: clear `0xff4f0000`; `pin_mux<<20 | factory<<21 | system<<23`; `edr_digit_gain<<8 | br_digit_gain`
    - W2L: clear `0xffcf0000`; `pin_mux<<20 | factory<<21`; digit gain (W2L USB's AON_A53 does not contain the system bit)
  - `RG_AON_A59` bit0-1 = `fw_log` (clear `0xfffffffc`)
  - W2 additionally calls `amlbt_write_manfdata_to_firmware()` to write `FIFO_FW_MANFDATA_ADDR` and MAC
- Start CPU: write `REG_DEV_RESET = 0` in `amlbt_char_open`.

### 2.3 W1U USB Legacy Character-Device Download Protocol (`amlbt.c` 2024 and `hciattach_aml_usb.c`)

`hciattach_aml_usb.c` sends custom 0xFE-prefixed packets by writing to `/dev/aml_btusb`, which the driver's `amlbt_usb_char_write_fw` parses:

| Written packet | Driver behavior |
|--------|---------|
| `f3 fe` + len/addr + data (`0xfef3` = download) | Cache data into `BT_fwICCM`/`BT_fwDCCM` (judge by addr: addr==`bt_iccm_rom_size` initializes; addr==`DCCM_RAM_BASE` switches to DCCM; otherwise appends data); on first initialization `vmalloc(bt_iccm_size)`/`vmalloc(bt_dccm_size)` |
| `f1 fe` + addr + value (`0xfef1` = write register) | If `addr==0xa70014 && !(value & BIT(24))`: treat as "close fw load", execute `amlbt_usb_download_firmware()` to write cached ICCM/DCCM to hardware; if `addr==REG_PMU_POWER_CFG(0xf03040)` write register directly; if `addr==REG_DEV_RESET(0xf03058)` set `download_end=1`, write `REG_DEV_RESET = (CPU|MAC|PHY)<<DEV_RESET_SW(16)` and start the FW-read thread |
| `f2 fe` + addr + value (`0xfef2` = read register) | Log only (no-op in current implementation) |
| Other HCI commands (e.g. `0xfc1a` set bdaddr) | When `download_fw==0 && bt_recovery==0`, send as HCI command/ACL |

- In normal mode, `amlbt_usb_char_write` converts userspace HCI custom commands into `amlbt_usb_send_hci_cmd/data`.
- `hciattach_aml_usb.c`'s `aml_download_firmware()` flow:
  1. Read the first 8 bytes of the bin (`iccm_size`, `dccm_size`), allocate ICCM/DCCM buffers;
  2. Send `TCI_DOWNLOAD_BT_FW (0xfef3)` commands in units of `RW_OPERATION_SIZE=248` bytes (with address `ICCM_RAM_BASE+offset` / `DCCM_RAM_BASE+offset`);
  3. Write `0xa70014 = 0` (close download / trigger flush);
  4. Write `REG_PMU_POWER_CFG = aml_get_config_params()`;
  5. Write `REG_DEV_RESET = 0`;
  6. Subsequent `aml_usb_init()` sets BDADDR, wakeup/APCF parameters in order (`HCI_VSC_WAKE_WRITE_DATA 0xFC22`, etc.).
- Command order summarized in the `hciattach` comment:
  ```
  1. download fw files
  2. 0xa70014 set rf calibration
  3. 0xf03040 set config params REG_PMU_POWER_CFG
  4. 0xf03058 cpu start REG_DEV_RESET
  5. 0xfc1a set bdaddr HCI_VSC_WRITE_BD_ADDR
  6. 0xfc22 set wake up param HCI_VSC_WAKE_WRITE_DATA
  ```

---

## 3. SDIO Firmware Download

### 3.1 W1U SDIO (`w1u/w1u_sdio_bt.c`)

The W1U ROM already contains the main firmware; the host only needs to download the **additional 15KB patch** (`add_size`) to `0x00a12800`:

```text
amlbt_load_firmware():
  request_firmware("aml/w1u_bt_fw_uart.bin");
  parse 12-byte header: iccm_size, add_size, dccm_size;
  if dccm_size == W1U_ROM_START_CODE(0x0cc0006f):
      "w1u sram code size 0", no download, directly firmware_start=1
  else:
      iccm_buf = data[ICCM_ROM_SIZE+12]
      add_buf  = data[iccm_size+12]
      dccm_buf = data[iccm_size+add_size+12]
      amlbt_sdio_download_firmware(p_bt, add_size):
          hi_self_define_domain_write32(0x8150, add_base & 0xfffe0000) // configure high 15-bit address window
          bt_hi_write_sram(add_buf, add_base & 0x1ffff, add_size)
          kzalloc(add_size) then bt_hi_read_sram read-back and memcmp verify
      configure RG_AON_A53: system<<23 (clear 0xff7fffff)
      firmware_start = 1
```

- The ICCM/DCCM download loop in W1U SDIO is disabled by `#if 0` (kept only as reference, see `w1u_sdio_bt.c:820-880`), indicating W1U SDIO relies on ROM + add patch. The old word-by-word register write loop uses `amlbt_sdio_write_word(iccm_base_addr, write_buf)` and immediately verifies by read-back (`DOWNLOAD_SIZE=4`).

### 3.2 W2 SDIO (`w2/w2_sdio_bt.c`)

- `amlbt_load_firmware()` uses the 8-byte header:
  - `iccm_buf = data[ICCM_ROM_SIZE(0x40000)+8]`
  - `dccm_buf = data[iccm_size+8]`
- `amlbt_sdio_download_firmware()`:
  - Downloads in 4KB blocks via `w2_g_hif_sdio_ops.hi_random_ram_write/read` (`amlbt_sdio_write_sram/read_sram` wraps the W2 WiFi driver's func2 random RAM access);
  - After each block write, reads back with `memcmp`, returns -1 on failure;
  - ICCM target address `BT_ICCM_AHB_BASE + 0x40000`, size `ICCM_SIZE=0x40000`; DCCM target `0x00400000`, size `0x20000`.
- Post-download configuration:
  ```
  REG_DF_A194 bit0-1 = isolation
  REG_PMU_POWER_CFG = (antenna<<28)|(bt_sink<<25)  (clear 0xedffffff)
  RG_AON_A53 = (pin_mux<<20)|(factory<<21)|(system<<23)|(edr<<8)|br (clear 0xff4f0000)
  RG_AON_A59 bit0-1 = fw_log (clear 0xfffffffc)
  write REG_DEV_RESET = 0 to start CPU
  ```
- There is also a `#if 0` text firmware loading variant `amlbt_load_txt()`: reads `w2_bt_fw_uart.txt` (hex text), parses to binary and compares 8 bytes at a time against the `.bin`, used only for verification.
- SDIO firmware file name is `w2_bt_fw_uart.bin` (configured as `AML_BT_FIRMWARE_NAME`), configured in `aml_bt.conf` (without the `aml/` prefix).

### 3.3 W2L SDIO (`w2l/w2l_sdio_bt.c`)

- Firmware `w2l_bt_15p4_fw_uart.bin`, `ICCM_SIZE=0x38000`, `ICCM_ROM_SIZE=384*1024`, `DCCM_SIZE=0x20000`.
- Before download, perform reset hold (same as PCIe/W2L USB):
  ```
  write REG_DEV_RESET = ((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)
  usleep(1000)
  write REG_DEV_RESET = (CPU<<16)|CPU
  ```
- Downloads in blocks via `g_hif_sdio_ops.hi_random_ram_write/read` with read-back verification.
- Post-download configuration:
  ```
  REG_DF_A194 bit0-1 = isolation
  REG_FW_MODE bit0-1 = fw_mode
  REG_PMU_POWER_CFG = antenna<<28 | bt_sink<<25 (clear 0xedffffff)
  RG_AON_A53 = pin_mux<<20 | factory<<21 | edr<<8 | br (clear 0xffcf0000)
  RG_AON_A59 bit0-1 = fw_log
  write REG_DEV_RESET = 0
  after usleep(50ms) read 0x200034 (PC) three times
  ```
- Macros `W2L_DF_REG_A188 (0x00f062f0)` and `W2L_RG_PMU_A16 (0x00f02040)` definitions are retained; currently mainly used for debugging.

### 3.4 PCIe (`w2/w2_pcie_bt.c`)

- After `/dev/stpbt` is opened: `amlbt_pcie_fops_open` → `load_conf` → `res_init` → `powersave_clear` → `load_firmware`:
  - Reset hold same as W2L (`0x70007` → 1ms → `0x40004`)
  - Word-by-word (4-byte) write of ICCM/DCCM via `w2_aml_pci_write_for_bt(val, AML_ADDR_CPU, addr)`, immediately compared with `w2_aml_pci_read_for_bt(AML_ADDR_CPU, addr)`
  - Configure `REG_DF_A194`, `REG_FW_MODE`, `REG_PMU_POWER_CFG`, `RG_AON_A53`, `RG_AON_A59`
  - Write `REG_DEV_RESET = 0`, wait 50ms then sample PC three times

---

## 4. UART Firmware Download (`aml_hciattach`)

The userspace tool `aml_hciattach` performs the download by sending HCI vendor commands over the serial port, implemented in `hciattach_aml.c`.

### 4.1 Main Vendor Command Opcodes

| Macro | Value | Purpose |
|----|----|------|
| `TCI_WRITE_REG` | `0xfef1` | Write chip register (params: u32 addr + u32 value) |
| `TCI_READ_REG` | `0xfef0` | Read register (returns 8-byte value) |
| `TCI_UPDATE_UART_BAUDRATE` | `0xfef2` | Switch serial port baud rate (params include register address and value) |
| `TCI_DOWNLOAD_BT_FW` | `0xfef3` | Download firmware block (u32 addr + data, max 248 bytes of data per packet) |
| `HCI_VSC_WRITE_BD_ADDR` | `0xfc1a` | Write BDADDR |
| `HCI_VSC_WAKE_WRITE_DATA` | `0xfc22` | Write wakeup/APCF parameters |
| `HCI_RESET` | `0x0c03` | HCI reset |

### 4.2 `aml_init()` Complete Flow

```text
1. amlbt_get_mod();          // select aml_module entry based on probed chip (W1_UART/W1U_UART/W2_UART/W2L_UART)
2. amlbt_load_conf();        // read AML_BT_CFG_FILE (usually /etc/bluetooth/aml/aml_bt.conf)
3. aml_update_baudrate(fd, aml_tci_write_reg, aml_tci_read_reg):
     - send TCI_UPDATE_UART_BAUDRATE (0xfef2), params [0x28,0x01,0xa3,0x00,0x09,0x70,0x00,0x00]
       i.e. write address 0x00a30128 = 0x00007009 (BT UART baud rate config)
     - turn off flow control -> switch local serial port to 4M (USERIAL_BAUD_4M) -> turn on flow control
     - execute aml_tci_write_reg / aml_tci_read_reg to verify register read/write
4. If chip is W1U_UART: open /dev/stpbt to trigger SDIO-side additional patch download, then close
5. aml_download_fw_file(fd, aml_disable_event):
     - parse firmware header, compute fwICCM_size = iccm_size - iccm_base*1024, fwICCM_offset = iccm_base*1024
     - if W1U: skip 12-byte header and add_size region
     - download ICCM to ICCM_RAM_BASE+offset, each packet ≤248B:
         writepkt: [0x01][0xf3 0xfe][plen=len+4][addr u32 LE][data...]
         wait for Command Complete event, verify event[4:7] == opcode && status==0
     - download DCCM to DCCM_RAM_BASE(0xd00000)+offset, same way
     - optional byte-by-byte TCI_READ_REG verification in CHECK_FW mode
     - then callback aml_disable_event():
         TCI_WRITE_REG(0x00a70014, 0)  // close/finish download (disable event)
6. hw_config_set_rf_params(fd):
     send HCI vendor command to configure RF params (read antenna_number/load_efuse from aml_bt_rf.txt)
7. aml_start_cpu_before_cmd(fd):
     - TCI_WRITE_REG(0x00a7000c, 0x08000000)   // preparation before starting CPU (memory/clock config)
     - aml_start_cpu_uart(fd, aml_set_bdaddr):
         TCI_UPDATE_UART_BAUDRATE write 0xf03058 = 0x00000700
         // actual sent params: addr=0xf03058, val=0x700 (set dev reset register)
         wait for Command Complete; msleep(MAC_DELAY)
         callback aml_set_bdaddr(fd): write BDADDR (considering efuse/random MAC)
8. aml_set_wakeup_para(fd):
     - send wakeup/APCF data: W1U uses aml_set_wake_manf_data_w1u (multiple 6-byte ManfData entries),
       others use aml_set_wake_manf_data (ManfData, APCF_config_manf_data)
9. aml_hci_reset(fd): send HCI_RESET and wait for completion
```

### 4.3 Baud Rate Switching Details

In `aml_update_baudrate()`:
- After sending `TCI_UPDATE_UART_BAUDRATE`, first `ioctl(TIOCMGET)` to turn off hardware flow control (`MSM_DISABLE_FLOW_CTRL`);
- Switch local termios to 4M baud rate (`cfsetospeed/cfsetispeed`);
- Re-enable flow control, then perform `tci_write/read` to verify communication.

`aml_flow_control()` uses `ioctl(fd, TIOCMGET/TIOCMSET)` (note the code style).

### 4.4 Multi-Chip/Multi-Interface Detection (`aml_multibt.c`)

- Scans `/sys/bus/pci/devices/*/uevent` (`PCI_ID=`), `/sys/bus/sdio/devices/*/uevent` (`SDIO_ID=`), `/sys/bus/usb/devices/*/uevent` (`PRODUCT=`) against the match table:
  - PCI: `1F35:0602/0642` → `aml_w2_p`
  - SDIO: `8888:8888` → `aml_w1`; `1B8E:0500/0540` → `aml_w1u_s`; `1B8E:0600/0640` → `aml_w2_s`; `1B8E:0800/0810/0808/0840/0848/0850` → `aml_w2l_s`
  - USB: `1B8E:4C55/0541` → `aml_w1u`; `1B8E:0601/0641` → `aml_w2_u`; `1B8E:0801/0809/0811/0841/0849/0851` → `aml_w2l_u`
- Writes the power_type file (e.g. `/sys/.../power_type`), and `insmod`/`modprobe`s two modules as needed.
- The UART module also supports using the H5 sync flow via `distinguish_bt_mod_uart_h4/h5` (`vendor_sync` = `c0 00 2f 00 d0 01 7e c0`).

---

## 5. Configuration File `aml_bt.conf`

The driver and userspace each parse a config with the same name/format (the driver uses a simplified `parse_int_value`, userspace uses the `conf_table` in `aml_conf.c`).

Typical contents (`aml_bt/aml_bt/aml_hciattach/aml_bt.conf`):

```ini
BtChip=2              # 1=w1, 2=w1u
BtPowerOn=2           # 1=BT_EN, 2=SDIO_EN
RomCheck=0
BtRecovery=0
BtSink=0
BtAntenna=2
FirmwareMode=1        # 1=bt only, 2=15p4 only, 3=bt&15p4
ChangePinMux=0
BrDigitGain=66        # 0x42
EdrDigitGain=98       # 0x62
Btfwlog=0
ManfData=0519ff010a0b 051316010406 0525fe000001
Manfcnt=15
W1UManfData=0919ff000a0b0100fe05 ... (multiple 6-byte entries)
Btfactory=0
Btsystem=0            # linux=0, android=1
CanSwitchSBT=0
BtIsolation=0         # 0-3
APCF_config_manf_data=0122FC0514FF010903
ManfData_Default=0519ff010a0b
ManfData_Google=051316010406
```

### Driver-Side Configuration Fields and Defaults

`w1u/w1u_usb_bt.c:amlbt_res_init()` (similar on other platforms):

| Field | Default | Config key | Purpose register/location |
|------|------|--------|----------------|
| `antenna` | 2 | `BtAntenna` | `REG_PMU_POWER_CFG` bit28-29 |
| `fw_mode` | 1 | `FirmwareMode` | `REG_FW_MODE` bit0-1 (W2L/PCIe) |
| `bt_sink` | 0 | `BtSink` | `REG_PMU_POWER_CFG` bit25 |
| `pin_mux` | 0 | `ChangePinMux` | `RG_AON_A53` bit20 |
| `br_digit_gain` | 66 | `BrDigitGain` | `RG_AON_A53` bit0-7 |
| `edr_digit_gain` | 98 | `EdrDigitGain` | `RG_AON_A53` bit8-15 |
| `fw_log` | 0 | `Btfwlog` | `RG_AON_A59` bit0-1 |
| `driver_log` | 3 | `Btlog` | Driver log level (partially unused) |
| `factory` | 0 | `Btfactory` | `RG_AON_A53` bit21 |
| `system` | 0/1 (W2 SDIO default 1) | `Btsystem` | `RG_AON_A53` bit23 |
| `can_switch_SBT` | 0 | `CanSwitchSBT` | W1U `REG_PMU_POWER_CFG` old bit bit21 (with `BIT_SWITCH_STB=21` definition) |
| `isolation` | 0 | `BtIsolation` | `REG_DF_A194` bit0-1 (W2/W2L/PCIe) |

> Note the config bit overlap/differences in legacy drivers: e.g. `can_switch_SBT << 21` versus pin_mux/factory bits of `RG_AON_A53` on some chips, and the `system<<23` masks `0xff7fffff` vs `0xff4f0000`/`0xffcf0000`; `W2L USB`'s `AON_A53` mask clears the system bit but does not write system. Modern implementations must verify item by item against the actual chip manual/new driver configuration.

---

## 6. MAC Address, Remote Controller List, and Vendor Data

### 6.1 Fixed Data Regions in Firmware Shared Memory

USB transport (`w1u/w2/w2l_usb_bt.c`):

| Macro | W1U/W2 address | Meaning |
|----|-------------|------|
| `FIFO_FW_MANFDATA_ADDR` | `HI_USB_EVENT_Q_ADDR + POLL_TOTAL_LEN + RC_MANFDATA_LEN + 4` (W2/W2L `0x514970`; W1U `HI_USB_EVENT_Q_ADDR + 2364 + 48 = 0x93bb7c`) | Remote controller/vendor data 48 bytes (`RC_MANFDATA_LEN = 6*8`) |
| `FIFO_FW_MAC_ADDR` | Above + `RC_MANFDATA_LEN` (W2/W2L `0x5149a0`) | BDADDR 6 bytes (W2/W2L has 4-byte alignment offset) |

- `rc_list.c`'s `amlbt_write_rclist_to_firmware()`: before suspend/shutdown, writes the sysfs-configured remote controller MAC list (at most `MAX_MAC_LIST` entries, 6 bytes each) to `FIFO_FW_MANFDATA_ADDR`.
- `amlbt_clear_rclist_from_firmware()`: reads/clears state from firmware after resume.
- `rc_list.c` also provides wakeup source management (`__pm_stay_awake` / `__pm_relax`) and sysfs node (`dev_attr_rc_list`).
- In W2/W2L USB's `amlbt_load_firmware`, `amlbt_write_manfdata_to_firmware()` and `amlbt_write_macaddr_to_firmware()` (some under `#if 0`) write these regions.

### 6.2 Vendor Parameters Set from Userspace

`hciattach_aml_usb.c`:

- `aml_set_wakeup_param_public/roku/w1u`: write `ManfData`, `APCF_config_manf_data`, `W1UManfData`, etc. into firmware via `HCI_VSC_WAKE_WRITE_DATA (0xFC22)`.
- `aml_set_apcf_config_default()`: configure APCF (Android Packet Filter) default vendor data.
- `aml_set_bdaddr()`: first check efuse BDADDR (`aml_check_efuse_bdaddr`), otherwise read from `/etc/bluetooth/aml/bt_addr`, then write via `HCI_VSC_WRITE_BD_ADDR (0xFC1A)`; if no valid address is available, generate from `/dev/urandom` (fixed prefix `22:22` or fully random, ensuring the local-admin bit).
- `amlbt_get_fw_ver()`: firmware version is at `str + 7`, format `date:%02x.%02x, number:0x%02x%02x` (read from firmware image data and written to `/etc/bluetooth/aml/bt_fw_version`).

### 6.3 HCI 15.4 / coex Extensions

- `coex_driver/hci_aml.c` registers `hci_uart_proto`: `id=HCI_UART_LL`, `name="AML"`.
- The receive packet table includes `H4_RECV_ACL/SCO/EVENT/ISO` and custom `H4_RECV_15P4` (packet type `HCI_15P4_PKT=0x10`).
- 15.4 first-byte discrimination:
  - `HCI_AML_THREAD_TYPE` → `aml_thread_recv_frame()` → `/dev/aml_thread`
  - `HCI_AML_ZIGBEE_TYPE` → `aml_zigbee_recv_frame()` → `/dev/aml_zigbee`
- `hci_aml_recv_frame()` demultiplexes 15.4; on the send side `aml_coex_enqueue()` pushes the frame type first then enqueues.
- debugfs: `/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl` controls the log level.
- `hci_aml_btlog.c` controls FW log via `RG_AON_A59` bit0-1 (device `/dev/bt_logctrl`).
