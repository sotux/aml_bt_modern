# Amlogic Legacy BT Driver UART Transport / Userspace Tools Detailed Explanation

Related files:

- `aml_bt/aml_bt/aml_hciattach/hciattach.c`: main program, argument parsing, protocol selection, serial port initialization
- `aml_bt/aml_bt/aml_hciattach/hciattach_aml.c/h`: UART chip initialization, firmware download, RF parameters, BDADDR
- `aml_bt/aml_bt/aml_hciattach/hciattach_aml_usb.c/h`: USB character device initialization (goes through `/dev/aml_btusb`)
- `aml_bt/aml_bt/aml_hciattach/aml_multibt.c/h`: automatic chip/interface identification, module loading, rfkill power, UART H4/H5 probing
- `aml_bt/aml_bt/aml_hciattach/aml_conf.c/h`: `aml_bt.conf` parsing
- `aml_bt/aml_bt/aml_hciattach/aml_comm.c/h`: module table, MAC/version read/write
- `aml_bt/aml_bt/aml_hciattach/bt_fucode.h`: built-in firmware array (legacy UART flow)
- `aml_bt/aml_bt/coex_driver/*`: hci_uart custom protocol extensions (15.4/btlog)

---

## 1. Command Line and Startup Flow

From `aml_hciattach operation instruction.txt`:

```
aml_hciattach -s 115200 /dev/ttyS1 aml   # Classic UART BT download/attach command
aml_hciattach -u 0 /dev/aml_btusb        # USB BT download/attach command
aml_hciattach -d 1                      # Enable debug logging
```

Compile macros: `LINUX_PUBLIC` (default yocto STB/TV), `ROKU_PROJECT`, `AUDIO_PROJECT` (affect configuration paths, APCF selection, W2L 15.4 HCI_UART_LL/H4 selection).

`hciattach.c` main flow:

1. Parse the command line (`getopt`): `-s` initial baud rate, `-d` debug, `-t` timeout, `-u` USB mode index, `-b` bdaddr, etc.; `hciattach -h` lists the supported protocol types (`aml`, `aml_15p4`).
2. `steps_table_poll()` (in `aml_multibt.c`) executes in sequence:
   ```
   distinguish_bt_mod  -> set_power_type -> [mailbox_mod_name_thread] -> amlbt_drv_insmod
   ```
   - **`distinguish_bt_mod()`**:
     - Scans the `uevent` files under `/sys/bus/pci/devices`, `/sys/bus/sdio/devices`, and `/sys/bus/usb/devices` in order, matching VID/PID to determine the device name (`amlbt_name`);
     - If none match, tries `distinguish_bt_mod_uart()` (using `/sys/devices/...` or sysfs serial port information + the `bt_dev_uart[]` VID table, or H4/H5 probing);
     - The PCI/SDIO/USB matching tables for W1/W1U/W2/W2L are in `LEGACY_FIRMWARE_LOADING.md` section 4.4.
   - **`set_power_type()`**: reads/writes the power type (`/sys/.../power_type`, etc.); default values come from `aml_multibt.c`.
   - **`amlbt_drv_insmod()`**: finds a matching entry in `aml_drv[]`; first uses `glob` to locate `WIFI_DRV_PATH=/lib/modules/*/aml` and `BT_DRV_PATH=/lib/modules/*/aml` (for AUDIO, `.../kernel/amlogic/{wifi,bt}`), then runs `insmod(wifi_comm.ko, args)` and `insmod(bt.ko, args)` in order.
3. `amlbt_get_init_cfg(&u)`:
   - Matches `amlbt_name` in `amlbt_iface[]`:
     ```c
     {"aml_w1",    "aml"},  {"aml_w1u",  "aml"},  {"aml_w1u_s", "aml"},
     {"aml_w2_p",  "aml"},  {"aml_w2_s", "aml"},
     {"aml_w2_u",  "aml_usb"},
     {"aml_w2l_s", "aml_15p4"}, {"aml_w2l_u", "aml_usb"},
     ```
   - If the type is `"aml_usb"` → sets `usb_mod_flag = true` (subsequent flow goes through USB).
   - Otherwise selects the initialization function and parameters from `uart[]`:
     - `"aml"`: `HCI_UART_H4`, init_speed=115200, speed=4000000, `FLOW_CTL`, `DISABLE_PM`, dev=`UART_DEV_PORT_BT`, init=`aml`
     - `"aml_15p4"`: `HCI_UART_LL` under AUDIO, otherwise `HCI_UART_H4`, other settings the same as above.
4. **USB branch**: forces `dev="/dev/aml_btusb"`, opens it with `get_usb_fd()` (with retries), and calls `aml_usb_init(g_usb_fd)` (see section 4).
5. **UART branch**:
   - Sets the `SIGALRM` timeout (default 10s) and calls `init_uart(u->dev, u, send_break, raw)`:
     - `open(O_RDWR|O_NOCTTY)` → `tcflush` → `cfmakeraw` → `CLOCAL` + flow control setup (`CRTSCTS`) → initial baud rate → optional `tcsendbreak`
     - Calls `u->init()` = `aml_init(fd, u->bdaddr)` (see section 3)
     - After completion, sets the final serial speed, sets `HCI_UART_RAW_DEVICE`, etc., and calls `ioctl(fd, TIOCSETD)`/`HCIUARTSETPROTO` or performs a subsequent BlueZ attach (registers the HCI device through `hci_uart`)
6. The program enters an event loop (forwarding signals, stopping on SIGUSR1, waiting, etc.).

### H4 / H5 Probing

`aml_multibt.c`:
- `uart_cfg_h4` (8N1, 115200), `uart_cfg_h5` (8E1, 115200).
- `distinguish_bt_mod_uart_h5()` sends `vendor_sync = c0 00 2f 00 d0 01 7e c0` and waits for the sync response `0xc0 0x00 0x2f 0x00 0xd0 0x02 0x7d 0xc0`;
- `distinguish_bt_mod_uart_h4()` sends `vendor_info` (`01 01 10 00`) or `vendor_reset` (`01 03 0c 00`), etc., and parses the response.
- For an `aml_bt` device, the actual hciattach protocol usually uses H4 directly (`uart[]` in `hciattach.c`).

---

## 2. HCI UART Data Plane Protocol

- The standard BlueZ `hci_uart` (H4 or LL protocol) provides the HCI device from the kernel; `coex_driver/hci_aml.c` registers a custom `hci_uart_proto`:
  - `.id = HCI_UART_LL`, `.name = "AML"`
  - Receive packet table `aml_coex_recv_pkts[]`:
    ```c
    { H4_RECV_ACL,   .recv = hci_recv_frame },
    { H4_RECV_SCO,   .recv = hci_recv_frame },
    { H4_RECV_EVENT, .recv = hci_recv_frame },
    { H4_RECV_ISO,   .recv = hci_recv_frame },  // kernel >= 6.4
    { H4_RECV_15P4,  .recv = aml_coex_recv_frame },
    ```
  - `aml_coex_recv_frame()`: if `hci_skb_pkt_type == HCI_15P4_PKT (0x10)`:
    - `skb->data[0] == HCI_AML_THREAD_TYPE` → `aml_thread_recv_frame()` (character device `/dev/aml_thread`)
    - `skb->data[0] == HCI_AML_ZIGBEE_TYPE` → `aml_zigbee_recv_frame()` (`/dev/aml_zigbee`)
  - Transmit `.enqueue` pushes `hci_skb_pkt_type` to the skb head and queues it; `.dequeue` dequeues; `.flush` flushes all queues.
- `hci_aml.c` manages `struct aml_coex_struct`: `txq`, `rxq`, `thread_rxq`, `zigbee_rxq`, `txq_mutex`, `rx_skb`.
- `hci_aml.c` debugfs: `/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl`; `aml_h4_recv_buf()` is the legacy H4 framing function (mostly superseded by kernel h4_recv).
- 15.4-related constants: `HCI_15P4_PKT=0x10`, `HCI_AML_THREAD_TYPE`, `HCI_AML_ZIGBEE_TYPE`; `hci_aml_thread/zigbee` each provide character device read/write and thread/protocol forwarding.
- `hci_aml_btlog.c`: `bt_logctrl` character device, reading/writing `RG_AON_A59 bit0-1` to control FW log level.

---

## 3. UART Chip Initialization (`hciattach_aml.c`)

### 3.1 `aml_init(fd, bdaddr)` Sequence

```text
1. amlbt_get_mod()       // Select aml_module[] based on probe result (W1_UART/W1U_UART/W2_UART/W2L_UART)
2. amlbt_load_conf()     // Read /etc/bluetooth/aml/aml_bt.conf
3. aml_update_baudrate(fd, aml_tci_write_reg, aml_tci_read_reg)
4. If aml_mod_idx == W1U_UART: open /dev/stpbt to trigger SDIO patch download, then close it
5. aml_download_fw_file(fd, aml_disable_event)
6. hw_config_set_rf_params(fd)      // Read antenna_number/load_efuse from aml_bt_rf.txt
7. aml_start_cpu_before_cmd(fd)     // Write 0xa7000c, then write 0xf03058=0x700 to start CPU, callback aml_set_bdaddr
8. aml_set_wakeup_para(fd)          // Write wakeup/APCF vendor data
9. aml_hci_reset(fd)                // HCI_RESET (0x0c03)
```

### 3.2 Baud Rate Switching

`aml_update_baudrate()`:
- Constructs an HCI command: `cmd[0]=0x01`, `opcode=TCI_UPDATE_UART_BAUDRATE (0xfef2)`, `plen=8`, parameters:
  `[0x28,0x01,0xa3,0x00,0x09,0x70,0x00,0x00]`
  i.e., register address `0x00a30128`, value `0x00007009` (BT UART clock/baud rate configuration).
- Sends it and waits for Command Complete, verifying `rsp[4]==0xf2, rsp[5]==0xfe, rsp[6]==0`.
- **Disables flow control** `aml_flow_control(fd, MSM_DISABLE_FLOW_CTRL)`;
- Switches the local serial port to 4M (`aml_userial_vendor_set_baud(USERIAL_BAUD_4M)`, internally `cfsetospeed/cfsetispeed`);
- **Re-enables flow control** `aml_flow_control(fd, MSM_ENABLE_FLOW_CTRL)`;
- Executes `aml_tci_write_reg(fd)` / `aml_tci_read_reg(fd)` (vendor register read/write test/switching confirmation).

### 3.3 Firmware Download (TCI Protocol)

- Firmware file constants come from `aml_multibt.h`/`aml_comm.c`:
  - `AML_W1_BT_FW_UART_FILE`, `AML_W1U_BT_FW_UART_FILE`, `AML_W2_BT_FW_UART_FILE`, `AML_W2L_BT_FW_UART_FILE`
- `aml_download_fw_file()`:
  1. `hw_config_get_iccm_size(file)` reads the first 4 bytes and limits it to ≤ `ICCM_DCCM_MAX`;
  2. `hw_config_get_dccm_size(file)`:
     - Reads offset 4;
     - If `W1U_UART`, reads another 4 bytes as `add_iccm`, then another 4 bytes as `dccm_size`; if `dccm_size == W1U_ROM_START_CODE`, swaps `dccm_size = add_iccm; add_iccm = 0`;
  3. `get_iccmbuf_dccmbuf()`:
     - When `add_iccm != 0`, skips the 12-byte header, reads `iccmlen` bytes of ICCM, skips `add_iccm`, and reads `dccmlen` bytes of DCCM;
     - Otherwise skips the 8-byte header, reads ICCM, then reads DCCM;
  4. `aml_send()` downloads ICCM/DCCM separately:
     - Each packet has `data_len = min(remain, RW_OPERATION_SIZE=248)`;
     - Packet format is an HCI command: `[0x01][f3 fe][plen=data_len+4][addr u32 LE][data...]`
       - ICCM address: `ICCM_RAM_BASE(0x000000)+offset` (note that `iccm_base*1024` is actually added via `fwICCM_size/offset` calculation)
       - DCCM address: `DCCM_RAM_BASE(0xd00000)+offset`
     - After each packet write, calls `read_hci_event()`, verifying the Command Complete `rsp[4:6]` and status;
  5. Optional `CHECK_FW`: `check_download_fwiccm()`/`check_download_dccmfw()` read back and compare 8/4 bytes at a time using `TCI_READ_REG (0xfef0)`;
  6. After completion, invokes callback `func` (the download phase passes `aml_disable_event`, followed later by `aml_set_bdaddr` or `aml_hci_reset`).

`aml_disable_event()`: sends `TCI_WRITE_REG (0xfef1)` with parameters `addr=0x00a70014, value=0`, clearing bit24 and ending the download enable/event.

### 3.4 Starting the CPU and BDADDR

`aml_start_cpu_before_cmd()`:
1. Sends `TCI_WRITE_REG`:
   `addr = 0x00a7000c`, `value = 0x08000000` (configuration before starting the CPU)
2. Calls `aml_start_cpu_uart(fd, aml_set_bdaddr)`:
   - Sends the `TCI_UPDATE_UART_BAUDRATE` command with parameters constructed directly as:
     `addr = 0xf03058 (REG_DEV_RESET)`, `value = 0x700` (writes `cmd[4..11]` as `58 30 f0 00 00 07 00 00`)
   - Waits for Command Complete, then calls `aml_set_bdaddr(fd)` after `msleep(MAC_DELAY)`.

`aml_set_bdaddr(fd)`:
- Checks the BDADDR in efuse (`aml_check_efuse_bdaddr`);
- Reads/generates the MAC (`amlbt_read_addr` reads from `/etc/bluetooth/aml/bt_addr`, otherwise `amlbt_get_random_addr` generates it from `/dev/urandom`);
- Sends `HCI_VSC_WRITE_BD_ADDR (0xfc1a)` to write it to the controller;
- Records the MAC to a file (for BlueZ/later use).

### 3.5 Wakeup Parameters and APCF

- `aml_set_wakeup_para(fd)` → `aml_set_wake_manf_data(fd)` / `aml_set_wake_manf_data_w1u(fd)`:
  - Writes vendor data via `HCI_VSC_WAKE_WRITE_DATA (0xfc22)`;
  - `ManfData` is parsed as one entry per 6 bytes (`data_length=6`), with `Manfcnt` specifying the entry count; W1U uses `W1UManfData` (multiple 6-byte entries) plus `APCF_config_manf_data`;
  - Selects Default/Google/... vendor data based on configuration such as `Btfactory`/`Btsystem`.
- `aml_set_apcf_config_default()`: configures the default APCF rules (distinguished by ROKU/LINUX_PUBLIC/AUDIO macros).
- `amlbt_set_woble_cfg()`: sets the WoBLE (Wake on BLE) configuration.

### 3.6 RF Parameters

`hw_config_set_rf_params(fd)`:
- Reads `aml_bt_rf.txt` (`antenna_number`, `load_efuse`) and `a2dp_mode_cfg.txt` (a2dp_sink);
- Writes RF/antenna/EFUSE/A2DP and other configurations via private HCI commands.
- The legacy implementation has two `#if` versions (`hw_config_set_rf_params` appears twice in `hciattach_aml.c`, corresponding to different compile conditions).

---

## 4. USB Mode Userspace Initialization (`hciattach_aml_usb.c`)

When `hciattach` detects `aml_w2_u`/`aml_w2l_u`/`aml_w1u`, it enters the USB branch:

1. `get_usb_fd("/dev/aml_btusb")`: opens the character device (with retries, see `get_usb_fd_with_retry`).
2. `aml_usb_init(fd)`:
   ```
   ms_delay(MAC_DELAY);                  // Wait for FW CPU to start
   amlbt_get_mod();                      // Select chip module
   amlbt_load_conf();                    // Read configuration
   aml_set_bdaddr(fd);                   // Set MAC (HCI_VSC_WRITE_BD_ADDR)
   aml_set_wakeup_param_roku/public/w1u  // Write wakeup/APCF vendor data
   close(fd);
   ```
   Note that the `#if 0` block contains an `aml_download_firmware()` call (USB firmware download was once performed by userspace in the legacy flow).
3. `aml_download_firmware()` (in the `#if 0` branch):
   - Reads the first 8 bytes of the bin file header (iccm_size, dccm_size), and `malloc`s the buffer;
   - `aml_usb_download_fw_img()` writes in `RW_OPERATION_SIZE=248` chunks through `aml_tci_load_bt_fw_cmd(TCI_DOWNLOAD_BT_FW=0xfef3, ...)` to the character device (`read_event` after each write);
   - Before downloading, `aml_tci_write_reg()` first writes `TCI_WRITE_REG(0xa70014)` with bytes `00 00 00 01`, i.e. `value=0x01000000` (bit24 set, entering download/RF control state); after download completes, `aml_disable_event` writes `0xa70014=0` to clear bit24;
   - Writes `REG_PMU_POWER_CFG (0xf03040) = aml_get_config_params()`;
   - Writes `REG_DEV_RESET (0xf03058) = 0` to start the CPU.
4. On the character device side, `amlbt_usb_char_write_fw()` in `usb_driver_bt/amlbt.c` parses custom packets such as `0xfef3/0xfef1/0xfef2` (see section 7 of the USB document for details).

### USB-Related HCI Command Definitions (`hciattach_aml_usb.h`)

```c
#define TCI_WRITE_REG          0xfef1
#define TCI_READ_REG           0xfef0
#define TCI_UPDATE_UART_BAUDRATE 0xfef2
#define TCI_DOWNLOAD_BT_FW     0xfef3
#define HCI_VSC_WRITE_BD_ADDR  0xfc1a
#define HCI_VSC_WAKE_WRITE_DATA 0xfc22
#define HCI_READ_BD_ADDR       0x1009
#define RW_OPERATION_SIZE      248
#define ICCM_RAM_BASE          0x000000
#define DCCM_RAM_BASE          0xd00000
```

---

## 5. Configuration Parsing (`aml_conf.c`)

- Configuration file path: `AML_BT_CFG_FILE` (usually `/etc/bluetooth/aml/aml_bt.conf`).
- Supported options: `BtPowerOn`, `BtChip`, `BtRecovery`, `BtSink`, `BtAntenna`, `FirmwareMode`, `ChangePinMux`, `BrDigitGain`, `EdrDigitGain`, `Btfwlog`, `ManfData`, `W1UManfData`, `Btfactory`, `Btsystem`, `Manfcnt`, etc.
- `ManfData`: space-separated hexadecimal string, one entry per 6 bytes, parsed into `APCF_config_manf_data[]`; `amlbt_manf_cnt` must be a multiple of 6, otherwise it is cleared to 0.
- `W1UManfData`: space-separated multiple 6-byte entries, stored in `w1u_manf_data[MANF_ROW][MANF_COLUMN]`.
- Other uints use `strtol(...,0)`, supporting decimal/hexadecimal.

---

## 6. Module Loading, Power Control, and rfkill (`aml_multibt.c`)

- After a device is identified, `amlbt_name` is e.g. `aml_w2_s`; `amlbt_drv_insmod()` loads two modules according to `aml_drv[]`, passing module parameter `amlbt_if_type` to the BT module (see the overview document table).
- Also supports `amlbt_drv_modprobe()` (via `system("modprobe ...")`) and `amlbt_drv_rmmod()`.
- `clr_bt_power_bit(power_type)`:
  - When not PCIe, not `aml_w2_s`, and `power_type == POWER_EVENT_RESET`:
    opens `/dev/wifi_power`, `ioctl(fd, CLR_BT_POWER_BIT)` clears the WiFi driver's BT power bit.
- `upio_set_bluetooth_power(on)`:
  - Finds the node named `bt-dev` in `/sys/class/rfkill/rfkill*/name`, writes `1` or `0` to the corresponding `state` to control Bluetooth power.
  - `init_rfkill_aml_bt()` uses glob to match the rfkill paths.
- `set_power_type()` reads/writes the power type (`POWER_EVENT_DEF '0'`, `POWER_EVENT_RESET '1'`, `POWER_EVENT_EN '2'`).
- Optional `MAILBOX_MOD_NAME`: sends `CMD_SET_MID 0xFC` to AOCPU via `/dev/ree2aocpu` to set the module name.

---

## 7. Other Utility Functions (`aml_comm.c`)

- `amlbt_get_mod()`: looks up `mod_type` in `aml_module[]` from the identified `get_bt_name()` (e.g. `aml_w2_s`):
  ```c
  {W1_UART, 256, "W1_UART", "aml_w1", AML_W1_BT_FW_UART_FILE},
  {W1U_UART,256, "W1U_UART","aml_w1u_s", AML_W1U_BT_FW_UART_FILE},
  {W1U_USB, 256, "W1U_USB", "aml_w1u", AML_W1U_BT_FW_USB_FILE},
  {W2_UART, 256, "W2_UART", "aml_w2_s", AML_W2_BT_FW_UART_FILE},
  {W2_UART, 256, "W2_UART", "aml_w2_p", AML_W2_BT_FW_UART_FILE},
  {W2_USB,  256, "W2_USB",  "aml_w2_u", AML_W2_BT_FW_USB_FILE},
  {W2L_UART,384, "W2L_UART","aml_w2l_s",AML_W2L_BT_FW_UART_FILE},
  {W2L_USB, 384, "W2L_USB", "aml_w2l_u",AML_W2L_BT_FW_USB_FILE},
  ```
- `amlbt_get_fw_ver(fpath, fw_data)`: parses the version date/number from firmware data at offset `+7`, writes `/etc/bluetooth/aml/bt_fw_version` (for ROKU, `/tmp/bt_fw_version`).
- `amlbt_read_addr()` / `amlbt_write_file()` / `amlbt_get_random_addr()`: MAC read/write and random generation.
- `mkdir_p()` automatically creates paths.

---

## 8. UART Driver Side (Kernel hci_uart) and Modern Refactoring Points

- In the legacy architecture, UART is the most complete HCI data path (standard H4/H5 + `coex_driver`'s AML LL extension). If the modern driver `transport/uart/aml_bt_uart.c` is implemented on top of kernel `hci_uart`, it needs to cover:
  1. Baud rate negotiation (115200 → 4M) and flow control timing (disable flow control before switching baud rate);
  2. Vendor commands: TCI register read/write, firmware download (0xfef3), download end (0xa70014=0), CPU start (0xf03058=0x700);
  3. Firmware format parsing (W1U 12-byte header + add region, others 8-byte header);
  4. Configuration register setup (PMU/AON/EFUSE/A2DP/RF parameters);
  5. BDADDR/APCF/wakeup vendor data delivery;
  6. W2L 15.4 (HCI_15P4_PKT) packet demultiplexing and the Thread/Zigbee character device interfaces;
  7. Coordination with the SDIO side (W1U must first open `/dev/stpbt` to trigger patch download).
- The legacy `hciattach` in UART mode blocks in `read_hci_event()` (reads the event loop until 0x04); note that timeout and error handling are weak (`read()` returning <=0 fails immediately). The modern driver should add timeout/retry/status validation.
- `aml_flow_control()` uses the legacy mix of `ioctl(TIOCMGET/TIOCMSET)` and `termios` (passing `struct termios c_opt` to TIOCMGET), which only compiles in the legacy tool; modern implementations should use the correct types.
