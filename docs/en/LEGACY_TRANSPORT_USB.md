# Amlogic Legacy BT Driver USB Transport Layer Detailed Explanation

Related files:

- `aml_bt/aml_bt/w1u/w1u_usb_bt.c` (4184 lines)
- `aml_bt/aml_bt/w2/w2_usb_bt.c` (4412 lines)
- `aml_bt/aml_bt/w2l/w2l_usb_bt.c` (4529 lines)
- `aml_bt/aml_bt/usb_driver_bt/amlbt.c` (5065 lines, 2024 unified driver)
- Shared helpers: `w1u/common.c` (FIFO utilities)
- WiFi-side USB common layer: `w2-aml/aml_drv/aml_bus/{usb_common.c,w2_usb.c}`

---

## 1. Architecture Model

```
BlueZ (HCI)  <--> struct hci_dev (hdev->send/open/close/flush)
                        |
                amlbt_hci_send_frame / amlbt_hci_write_wakeup
                        |  skb txq
                        v
             ┌─────────────────────────┐
             │ Protocol encap / shared │
             │ SRAM FIFO               │
             │  CMD FIFO / TX QUEUE    │
             └─────────────────────────┘
                        | amlbt_write_sram / read_sram
                        v
              CBW command packet (512B, EP1 or EP2)
                        |
             USB physical interface (owned by WiFi USB common driver)
                        |
              ┌─────────────────────────┐
              │ Shared SRAM in BT chip  │
              │  0x93xxxx / 0x0050xxxx  │
              └─────────────────────────┘
                        ^
            Poll EVENT_Q (2364 bytes) + DATA Q
                        |
                kthread aml_irq_task
                        v
        amlbt_firmware_data_process -> skb -> hci_recv_frame
```

### Key Characteristics

1. **The USB physical device is enumerated and held by the WiFi driver (`w*_comm`/`usb_common`/`w2_usb.c`)**:
   - The W1U driver directly holds `extern struct usb_device *g_udev;` and `struct mutex auc_usb_mutex`.
   - The W2/W2L drivers hold `w2_g_udev`; the 2024 `amlbt.c` accesses it via `g_auc_hif_ops` exported by WiFi (`hi_write_word_for_bt`, etc.).
2. **The BT driver creates platform/character devices** (`aml_btusb`, `/dev/aml_btusb`); during `probe` it initializes `hci_dev` (`hci_alloc_dev`/`hci_register_dev`), the input device (remote control keys), early_suspend, and the RC list sysfs.
3. **BT and the chip share fixed data structures and queues in SRAM**, accessed via USB commands (CBW) for SRAM/register read/write.
4. **RX uses main-thread polling**: the driver does not use a USB interrupt endpoint to receive data; instead it starts the kernel thread `aml_irq_task`, which periodically reads 2364 bytes starting at `HI_USB_EVENT_Q_ADDR` (containing the FIFO pointers, type/event contents, etc.); `amlbt_submit_poll_urb()` actually performs a synchronous read via `amlbt_read_sram` rather than a true asynchronous URB (the function name is a historical leftover).
5. **TX**: HCI COMMAND writes to the CMD FIFO and updates the write pointer; HCI ACL data writes to 8 fixed-size TX queues and updates the queue status triple; SCO is not handled in the legacy driver (`case HCI_SCODATA_PKT:` is empty); W2L additionally supports a 15.4 data channel.

---

## 2. USB Endpoints and CBW Command Protocol

### 2.1 CBW Structure (`struct crg_msc_cbw`, 512-byte packed)

```c
#define AML_SIG_CBW   0x43425355   /* 'USBC', USB Mass Storage CBW signature */
#define AML_XFER_TO_DEVICE 0
#define AML_XFER_TO_HOST   0x80
#define AML_USB_CONTROL_MSG_TIMEOUT 3000 /* ms */
#define WRITE_SRAM_DATA_LEN 477

struct crg_msc_cbw {
    uint32_t sig;        /* = AML_SIG_CBW */
    uint32_t tag;        /* = 0x5da729a0 */
    uint32_t data_len;
    uint8_t  flag;       /* 0=OUT, 0x80=IN */
    uint8_t  lun;
    uint8_t  len;        /* = 16 */
    uint32_t cdb[4];     /* [0]=opcode, [1]=addr, [2]=data/param, [3]=len */
    uint8_t  reserved;   /* 32-byte alignment */
    uint8_t  buf[480];   /* Inline data possible (W2 uses resv[401], etc.) */
} __attribute__((packed));
```

`auc_build_cbw(cbw, dir, len, cdb0, cdb1, cdb2, cdb3)` fills in:
- `sig=0x43425355`, `tag=0x5da729a0`, `data_len=len`, `flag=dir`, `len=16`, `lun=0`
- `cdb[0]=cdb0(opcode)`, `cdb[1]=(u32)cdb1 (addr)`, `cdb[2]=(u32)(unsigned long)cdb3`, `cdb[3]=cdb4(len)`

### 2.2 Command Opcodes (`enum auc_cmd`)

```c
enum auc_cmd {
    CMD_DOWNLOAD_WIFI = 0xC1,
    CMD_START_WIFI,
    CMD_STOP_WIFI,
    CMD_READ_REG,
    CMD_WRITE_REG,
    CMD_READ_PACKET,
    CMD_WRITE_PACKET,
    CMD_WRITE_SRAM,
    CMD_READ_SRAM,
    CMD_OTHER_CMD,
};
```

USB transfer sequence for each operation (W1U/W2/W2L USB drivers):

| Operation | CBW direction/opcode | Command phase | Data phase |
|------|----------------|----------|----------|
| `amlbt_write_word(addr,data,ep)` | OUT, `CMD_WRITE_REG`, `cdb[1]=addr`, `cdb[2]=data`, `cdb[3]=len(4)` | `usb_bulk_msg(usb_sndbulkpipe(ep), sizeof(cbw)=512, timeout 3000ms)` | None (data is placed in CBW cdb[2]) |
| `amlbt_read_word(addr,ep,&val)` | IN, `CMD_READ_REG`, len=4 | `usb_bulk_msg(sndbulkpipe, cbw, 512)` | `usb_bulk_msg(rcvbulkpipe, 4 bytes)` |
| `amlbt_write_sram(buf,addr,len,ep)` | OUT, `CMD_WRITE_SRAM`, `cdb[1]=addr`, `cdb[3]=len` | Send 512B CBW | Send another `usb_bulk_msg(sndbulkpipe, buf, len)` (kmalloc GFP_ATOMIC, ≤20KB) |
| `amlbt_read_sram(buf,addr,len,ep)` | IN, `CMD_READ_SRAM`, len | Send 512B CBW | `usb_bulk_msg(rcvbulkpipe, kmalloc, len)` |
| `auc_send_cmd(addr,len)` (W1U firmware relay) | IN?, `CMD_OTHER_CMD` (`AML_XFER_TO_HOST`), `cdb[1]=addr`, `cdb[3]=len` | Send only the 512B CBW to EP1, no data phase | FW moves RFU SRAM data to the target |

**Notes**:
- All accesses are serialized under `USB_BEGIN_LOCK()/USB_END_LOCK()` (`mutex_lock(&auc_usb_mutex)` or `w2_auc_usb_mutex`).
- Buffer `g_cmd_buf` is allocated via `kzalloc(sizeof(*g_cmd_buf), GFP_DMA | GFP_ATOMIC)`, DMA-aligned.
- `amlbt_write_word/read_word` checks `BT_DRV_STATE_SUSPEND` (returns -2 when suspended) and calls `amlbt_check_usb()` to ensure `g_udev->state == USB_CONFIGURED`; if the interface is suspended, `amlbt_wakeup_lock()` activates the wakeup source and waits for USB resume (up to 500×20ms = 10s).
- The W2 `w2_usb.c` has additional extensions:
  - `BT_INTR_TRANS_FLAG = 0xc6a780c2`, BT commands go through `USB_EP2`, and data readback can go through `usb_rcvintpipe(EP1)`;
  - Supports `CMD_DOWNLOAD_BT`;
  - CBW `resv[401]` carries RX read pointer acknowledgements (`w2_auc_cmd_rxrd_set` / `UPDATE_FLAG 0x11223344`);
  - When `w2_coex_flag && len < 477`, supports inlining SRAM write data in the CBW `resv` (`auc_build_cbw_add_data`).
  - `EP4~EP7` belong to WiFi; BT uses `USB_EP1`/`USB_EP2`; `w2_usb.c` redirects BT accesses to EP4-7 to EP1.

### 2.3 USB Endpoint Usage Differences

| Platform | Register/command endpoint | Data endpoint (RX/TX SRAM) | Notes |
|------|----------------|------------------------|------|
| W1U USB | `USB_EP1` (bulk) | `USB_EP1` (bulk, same endpoint) | `auc_send_cmd` uses fixed `usb_sndbulkpipe(USB_EP1)` |
| W2 USB | `USB_EP2` (bulk) | `USB_EP2` | `BT_EP = USB_EP2` in the W2 platform driver |
| W2L USB | `USB_EP2` | `USB_EP2` | Same as above |
| 2024 `amlbt.c` | `USB_EP2` (`bt_write_word`, etc. via `g_auc_hif_ops`, handled by `w2_usb.c`) | `USB_EP2` | Supports W1U/W2/W2L simultaneously |
| WiFi common layer | `USB_EP1`/`USB_EP4` | EP4-7 | `WIFI_READ_CMD=0`, `BT_READ_CMD=1` in `w2_usb.c` |

W1U's `struct usb_device *g_udev` and `auc_usb_mutex` are exported by the WiFi `w1u_comm` module; W2/W2L similarly export `w2_g_udev` and `w2_g_auc_hif_ops`.

---

## 3. Shared SRAM Memory Map

### 3.1 W1U (`w1u/w1u_usb_bt.c`)

```
Rx Queue:     0x938000 - 0x939020  (1032*4 = 0x1020)
Tx Queue:     0x939020 - 0x93b060  (1032*8 = 0x2040)
USB mem:      0x93b060 - 0x93b260  (512 bytes)
Event/pointer area: 0x93b260 - 0x93c260  (0x1000)
Command FIFO: 0x93c260 - 0x93ca60  (2048 bytes)
DRIVER_FW_STATUS: 0x93d7fc (4 bytes)
WF_SRAM_RFU_ADDR: 0x938000 (firmware download staging area)
```

Event pointer area (relative to `HI_USB_EVENT_Q_ADDR = 0x93b260`):

> **Pointer semantics (important)**: These read/write pointers store **in-ring offsets (off_t, 0..size-1)**, not absolute BT SRAM addresses. The legacy driver `gdsl_fifo_init()` initializes `r/w` to 0; `gdsl_fifo_get_data()/copy_data()` read/write at `base_addr + offset` and write the offset back to the firmware pointer registers (masking with `& 0xff` / `& 0x1fff`, etc., before writing).

| Offset | Register | Description |
|------|--------|------|
| +0x00 | `FIFO_FW_RX_TYPE_R` | Rx Type FIFO read pointer (4 bytes, in-ring offset; updated by driver) |
| +0x04 | `FIFO_FW_EVT_R` | HCI Event FIFO read pointer (in-ring offset) |
| +0x08 | dummy | Reserved |
| +0x0c | `FIFO_FW_DATA_R` | Rx Data FIFO read pointer (in-ring offset) |
| +0x10 | `FIFO_FW_DATA_W` | Rx Data FIFO write pointer (in-ring offset, updated by FW) |
| +0x14 | sink mode status | Written by `p_bt->sink_mode` |
| +0x1c/+0x20/+0x24 | dummy / Type W / Evt W | Type FIFO write pointer = +0x20, Event write pointer = +0x24 (in-ring offset) |
| +0x3c | `FIFO_FW_RX_TYPE_ADDR` | Type FIFO data area, 256 bytes long (each entry 4 bytes: type+length, etc.) |
| +0x13c | `FIFO_FW_EVT_ADDR` | HCI Event FIFO data area, 2048 bytes long |
| +0x93c (after `2364 = POLL_TOTAL_LEN`) | `FIFO_FW_MANFDATA_ADDR` | Remote control/vendor data, 48 bytes |
| `POLL_TOTAL_LEN + 2*48` | `FIFO_FW_MAC_ADDR` | MAC address area |

- `FIFO_FW_DATA_ADDR = HI_USB_RX_Q_ADDR = 0x938000`, length `FIFO_FW_DATA_LEN = USB_RX_Q_LEN*4 = 1032*4 = 4128`.
- `TX_Q_PRIO_ADDR = HI_USB_MEM_ADDR + 0x18`; each TX queue has 16 bytes: prio, acl_handle, status, dummy, 8 groups in total.

### 3.2 W2 / W2L (`w2_usb_bt.c` / `w2l_usb_bt.c`)

```
Event FIFO / pointers: 0x00514000 (0x14000..0x141fc; POLL_TOTAL_LEN=2364)
Rx Queue:          0x00500000 (4096 bytes)
Tx Queue:          0x00508000 - 0x0050a3fc (8*1032? 9212 bytes)
Register RAM:      0x00510000 - 0x00510200 (512 bytes)
Command FIFO:      0x00518000 - 0x00519000 (4096 bytes)
DRIVER_FW_STATUS:  0x005101fc
W2L 15.4 RX/TX:    0x00702000 / 0x00703000 (0x800 each)
W2L 15.4 pointers: 0x0050053c(rx_w) / 0x00500540(rx_r) / 0x00500544(tx_w) / 0x00500548(tx_r)
```

The W2/W2L Event layout uses the same offsets as W1U (`RX_TYPE_ADDR = EVENT_Q+0x3c`, `EVT_ADDR = EVENT_Q+0x13c`, `FIFO_FW_DATA_ADDR = RX_Q=0x500000`, `FIFO_FW_CMD_ADDR = CMD_Q=0x518000`), but `DRIVER_FW_STATUS` is at `0x005101fc` and `FIFO_FW_CMD_LEN = 4096`.

**W2L 15.4 frame structure:**
- `HCI_15P4_PKT = 0x10`;
- The receive event Q additionally contains `15.4 rx data fifo r/w` (+0x08/+0x1c) and `15.4 data tx fifo r/w` (+0x28/+0x2c);
- Send/receive functions: `amlbt_send_15p4_data()`, and `amlbt_process_data_to_skb()` handles type 0x10.

**2024 `amlbt.c` memory map (selected at runtime by chip):**

| Chip | ICCM size | DCCM size | RX_TYPE_ADDR | EVT_ADDR | CMD FIFO | TX_Q | FW_STATUS |
|------|-----------|-----------|--------------|----------|----------|------|-----------|
| W1U | 0x10000 | 0x10000 | — (early table) | — | 0x93c000/len 2048, rd 0x93c800, wr 0x93c804 | 0x938000, prio 0x93c814 | 0x93d7fc |
| W2 | 0x40000 | 0x20000 | 0x50003c | 0x50013c | 0x518000 len 4096, rd/wr 0x510000/0x510004 | 0x508000, prio 0x510018 | 0x5101fc |
| W2L | 0x38000 | 0x20000 | 0x50003c | 0x50013c | 0x518000 len 4096 | 0x508000, prio 0x510018 | 0x5101fc |

(Note: the `amlbt.c` W1U table has offset differences from the legacy `w1u_usb_bt.c`, e.g. CMD queue 0x93c000 vs 0x93c260; the legacy driver/chip verification should be authoritative when implementing.)

---

## 4. RX Flow

### 4.1 Polling Main Loop `amlbt_irq_task()`

```c
while (1) {
    ret = amlbt_drv_state_process(p_bt);   // Handle SUSPEND/RESUME/RECOVERY/QUIT
    if (ret == BT_DRV_NONE && suspend_value != SUSPEND) {
        down_interruptible(&p_bt->usb_irq_sem);   // Wait for amlbt_submit_poll_urb to complete
        if (p_bt->usb_rx_len == POLL_TOTAL_LEN) {
            err = amlbt_firmware_data_process(p_bt);
            if (err == -1) { set RECOVERY, complete(comp), wake_up, break; }
            if (err == -2) continue;
            amlbt_polling_time_check(p_bt); // sink_mode? polling_time=1000 : 8000 (us)
        }
        usleep_range(polling_time, polling_time);
        p_bt->usb_rx_len = 0;
        amlbt_submit_poll_urb(p_bt);   // Read 2364 bytes -> set usb_rx_len -> up(sem)
    } else if (ret == BT_DRV_CLOSED) break;
    else if (ret == BT_DRV_SUSPEND || RESUME) usleep_range(polling_time, polling_time);
}
```

`amlbt_submit_poll_urb()`:
```c
ret = amlbt_read_sram(p_bt->usb_rx_buf, HI_USB_EVENT_Q_ADDR, POLL_TOTAL_LEN=2364, USB_EP1/EP2);
if (ret) { usb_rx_len=0; up(&usb_irq_sem); return ret; }
usb_rx_len = 2364;
up(&usb_irq_sem);
```

`amlbt_polling_time_check()`: `sink_mode != 0` → `polling_time = 1000` (1ms); otherwise `8000` (8ms, can be overridden by module parameter).

### 4.2 `amlbt_firmware_data_process()`

1. **Key detection (optional)**: if `p_bt->input_key`, reads `RG_AON_A17` via USB, takes `(val >> 5) & 0x3`, and when non-zero calls `get_btwakeup_work(key_value)` to report POWER/NETFLIX keys.
2. **Parse pointers from the poll block** (W1U example; read/write pointers are all in-ring offsets and must be modulo with `r`/`size`, not treated as absolute addresses):
   ```c
   fw_type_fifo->w = le32(p_buf[32..35]);  // EVENT_Q+0x20
   if (w == r) return 0;                    // No new data
   fw_evt_fifo->w  = le32(p_buf[36..39]);  // +0x24
   fw_data_fifo->w = le32(p_buf[16..19]);  // +0x10
   sink_mode       = le32(p_buf[20..23]);  // +0x14
   ```
3. **Type FIFO**:
   - `read_fifo.base_addr = &p_buf[0x3c]`, `r/w/size=256`
   - `gdsl_fifo_get_data()` extracts `type_buff` (4-byte granularity)
   - Verifies that `type_buff[0]` is `HCI_ACLDATA_PKT(0x02)` or `HCI_EVENT_PKT(0x04)`; otherwise reports an error and returns -1 (enters recovery)
   - Updates `fw_type_fifo->r`
4. **Event FIFO**: if `evt w != r`, copies from `&p_buf[0x13c]` to `fw_read_buff` (up to 2048), updates the read pointer, and calls `amlbt_process_evt_to_skb(p_bt, fw_read_buff, evt_size)`.
5. **Data FIFO**: if `data w != r`, first calls `amlbt_read_sram(fw_data_buff, FIFO_FW_DATA_ADDR, FIFO_FW_DATA_LEN, EP)` to read the entire 4128-byte data area, then parses the actual data from `fw_data_buff` according to the FIFO r/w (`gdsl_fifo_get_data`), updates `fw_data_fifo->r`, and calls `amlbt_process_data_to_skb()`.
6. **Write 16 bytes of read pointers back to firmware**:
   `read_reg[0:4]=type_r`, `read_reg[4:8]=evt_r`, `read_reg[12:16]=data_r` (low 13 bits `&0x1fff`), written back with one `amlbt_write_sram(&read_reg[0], FIFO_FW_RX_TYPE_R, 16, EP)` (covering `+0x00` to `+0x0f`, with `+0x08` written as 0).
7. If any read/write returns -2 (suspend): restores all FIFO pointer snapshots and returns -2; the main loop continues (without entering recovery).

### 4.3 skb Assembly

- **Event** (`amlbt_process_evt_to_skb`): each event record contains type/len/data; constructs an `skb` with an HCI event header and hands it to `hci_recv_frame(info->hdev, skb)`; then `queue_delayed_work(info->workqueue, &info->receive_work, ...)` wakes the BlueZ receive work.
  - Special parsing of `HCI_EVENT_PKT` may include vendor events (e.g. `0xff`) and the 15.4 type.
- **ACL** (`amlbt_process_data_to_skb`): the data area record format is `[handle u16][len u16?][data...]` + 4-byte alignment; parsed entry by entry, `aligned_len = (len + 3) & ~3`, allocates an skb and `skb_put`s, adds the HCI ACL header, then `hci_recv_frame()`; if the FIFO is full or the length is abnormal, returns -1 to trigger recovery.
- `bt_rx_queue` (skb queue) works with the delayed work `receive_work`: `amlbt_hci_receive()` submits queued skbs to `hci_recv_frame`; reschedules immediately if the queue is non-empty, or delays 10ms when empty.

### 4.4 W2/W2L Differences

- The RX type/event/data parsing flow for W2/W2L is the same as W1U, but:
  - Adds an **Rx index FIFO** (`HI_USB_EVENT_Q_ADDR+0x28` data area 20 bytes; `+0x08` read pointer, `+0x1c` write pointer), used to indicate the length/offset of each record in the data area;
  - W2L has 15.4 RX/TX FIFOs and independent pointers (`0x0050053c..0x00500548`);
  - `amlbt_process_data_to_skb` distinguishes the `HCI_15P4_PKT` type.

---

## 5. TX Flow

### 5.1 HCI Command Send `amlbt_send_hci_cmd()`

```c
length = len + 1;                      // +1 first? Actual returned length plus 1
len = (len + 3) & 0xfffffffc;          // 4-byte alignment
// step1: read Command FIFO read pointer from firmware
amlbt_read_word(FIFO_FW_CMD_R, EP, &val);
tx_cmd_fifo->r = (unsigned char*)val;
// step2: write the command into the CMD FIFO (gdsl_write_data_by_ep -> write via SRAM)
gdsl_write_data_by_ep(tx_cmd_fifo, data, len, EP);
// step3: write back the write pointer (address FIFO_FW_CMD_W, value w & 0xfff)
amlbt_write_word(FIFO_FW_CMD_W, (unsigned long)w & 0xfff, EP);
```

- Command FIFO: W1U `HI_USB_CMD_Q_ADDR=0x93c260`, length 2048; W2/W2L `0x518000`, length 4096.
- Read/write pointer addresses: W1U `HI_USB_MEM_ADDR=0x93b060` and +0x04; W2/W2L `0x510000/+0x04`.
- Byte stream:

### 5.2 HCI ACL Data Send `amlbt_send_hci_data()`

1. Extract `acl_handle = ((data[1]<<8)|data[0]) & 0xfff`.
2. Read the status area of the 8 TX queues (`TX_Q_PRIO_ADDR` onward, 8×4 words = `tx_buff`), parsing each queue's `prio / dev_index(acl_handle) / status`.
3. Scan queues with `status == GDSL_TX_Q_COMPLETE(2)`, resetting them to `UNUSED(0)`, `prio=TX_Q_MAX_PRIO(0xffffffff)`, `index=0`.
4. Find the first queue with `status == UNUSED(0)`; if none, return -1 (printing the queue status).
5. Compute priority `amlbt_get_tx_prio(tx_q, acl_handle)`: among the 8 queues, find the queue with `dev_index == acl_handle` and take the maximum `prio`; if none is found, use `TX_Q_MAX_PRIO`.
6. Occupy that queue:
   - `prio = (++prio) & TX_Q_MAX_PRIO`
   - `dev_index = acl_handle`
   - `status = GDSL_TX_Q_USED(1)`
7. Write the data (4-byte aligned) to `tx_q[i].tx_q_addr = HI_USB_TX_Q_ADDR + i*1032`.
8. Write three registers separately to update the queue:
   - `tx_q[i].tx_q_prio_addr` = prio
   - `tx_q[i].tx_q_dev_index_addr` = acl_handle
   - `tx_q[i].tx_q_status_addr` = USED
   (Note that the three words are written in 3 separate `amlbt_write_word` calls; on failure, all 8 queue snapshots are restored.)
9. Return 0.

**Queue status constants:** `GDSL_TX_Q_UNUSED=0`, `GDSL_TX_Q_USED=1`, `GDSL_TX_Q_COMPLETE=2`, `GDSL_TX_Q_MAX=8`.
**TX queue length:** each queue is `USB_TX_Q_LEN=1032` (can hold 1021 bytes of ACL + 4-byte alignment/header).

### 5.3 W2L 15.4 Data Send `amlbt_send_15p4_data()`

- 15.4 TX FIFO address `0x00703000` (length 0x800), write pointer at `0x00500544`, read pointer `0x00500548`;
- RX FIFO `0x00702000`, pointers `0x0050053c/0x00500540`;
- Frame type `HCI_15P4_PKT=0x10`; the `switch` in `amlbt_hci_write()` adds a `0x10` branch forwarding to `amlbt_send_15p4_data` (W2L).

### 5.4 Transmit State Machine (`amlbt_hci_write_wakeup`)

```c
if (test_and_set_bit(XMIT_SENDING, &info->tx_state)) {
    set_bit(XMIT_WAKEUP, &info->tx_state);
    return;                              // Another sender exists; it will handle this later
}
do {
    clear_bit(XMIT_WAKEUP, &info->tx_state);
    skb = skb_dequeue(&info->txq);
    if (!skb) { clear_bit(XMIT_SENDING,...); break; }
    len = amlbt_hci_write(skb);          // Strip leading pkt_type byte, then dispatch cmd/acl/sco
    if (len == skb->len) kfree_skb(skb);
    else { skb_pull(skb, len); skb_queue_head(&info->txq, skb); }
    info->hdev->stat.byte_tx += len;
    set_bit(XMIT_WAKEUP, &info->tx_state);
} while (test_bit(XMIT_WAKEUP, &info->tx_state));
clear_bit(XMIT_SENDING, &info->tx_state);
```

- `hdev->send = amlbt_hci_send_frame`: first updates `hdev->stat`, then `memcpy(skb_push(skb,1), &hci_skb_pkt_type(skb), 1)` pushes the packet type to the skb head, `skb_queue_tail(&info->txq, skb)`, and calls `amlbt_hci_write_wakeup(info)`.
- `amlbt_hci_write()`: `g_bluez_buf` copies `&skb->data[1]` (stripping the packet type byte), then dispatches by type to `amlbt_send_hci_cmd` (`HCI_COMMAND_PKT=1`) / `amlbt_send_hci_data` (`HCI_ACLDATA_PKT=2`) / SCO (empty implementation).
- `amlbt_hci_flush()`: `skb_queue_purge(&txq)`, and when necessary `cancel_delayed_work_sync(&receive_work)`.
- `hdev->open` (`amlbt_hci_open`): re-runs `res_init` + `task_start` + schedules `receive_work`.
- `hdev->close` (`amlbt_hci_close`): flush, set `usb_irq_task_quit=1`, wait for `comp`, `res_deinit`.

---

## 6. Resource Initialization and Lifecycle

### 6.1 `amlbt_res_init()` (W1U Example)

1. Sets default configuration (antenna=2, fw_mode=1, br=66, edr=98, etc.).
2. **Sets `DRIVER_FW_STATUS` bit1 (`SRAM_FD_INIT_FLAG`) to 1**, and clears it to 0 after initialization completes (telling firmware the driver FIFO is not ready).
3. Allocates:
   - `p_bt->usb_rx_buf = kzalloc(POLL_TOTAL_LEN=2364, GFP_DMA|GFP_ATOMIC)`
   - `g_bluez_buf = kzalloc(HCI_MAX_FRAME_SIZE, GFP_DMA|GFP_ATOMIC)` (HCI max frame ~1028)
   - `p_bt->bt_urb = usb_alloc_urb(0, GFP_ATOMIC)` (mainly for the legacy asynchronous path; not actually used for poll on W1U)
4. Initializes the firmware-side FIFO pointers and writes them to SRAM:
   - Type FIFO: base `0x93b29c`, len 256, R/W pointer addresses `+0x00/+0x20`
   - Event FIFO: base `0x93b39c`, len 2048, R/W `+0x04/+0x24`
   - Data FIFO: base `0x938000`, len 4128, R/W `+0x0c/+0x10`
   - Cmd FIFO: base `0x93c260`, len 2048, R/W `0x93b060/0x93b064`
   - Creates the local `gdsl_fifo_t` via `gdsl_fifo_init(len, base_addr)`: `r=0, w=0` (offsets), `base_addr` stored separately; then `amlbt_fifo_init()` writes the r/w offset 0 into the corresponding firmware pointer registers.
5. Initializes local FIFOs: `dr_type_fifo`, `dr_evt_fifo`, `dr_data_fifo` (buffers embedded in the structures).
6. Initializes the 8 TX queue structures:
   - `tx_q[i].tx_q_addr = HI_USB_TX_Q_ADDR + i*1032`
   - `tx_q_prio_addr = TX_Q_PRIO_ADDR + i*16`
   - `tx_q_dev_index_addr = prio_addr + 4`
   - `tx_q_status_addr = prio_addr + 8`
   - Initial state: prio=`TX_Q_MAX_PRIO`, index=0, status=UNUSED
   - Packs 8×4 words and writes them to firmware with one `amlbt_write_sram(tx_info, TX_Q_PRIO_ADDR, 8*16=128, EP)`
7. Clears `SRAM_FD_INIT_FLAG`.
8. Initializes mutual exclusion, completion, semaphore, waitqueue, skb queues, spinlock.

### 6.2 `amlbt_res_deinit()`

- Destroys mutexes, frees `g_bluez_buf`/`usb_rx_buf`
- If not in recovery:
  - Sets `DRIVER_FW_STATUS` to `SRAM_FD_INIT_FLAG`
  - Writes 0 to all FW FIFO read/write pointers (`amlbt_fifo_deinit` writes `r_point_addr`/`w_point_addr` = 0)
  - Frees local FIFOs, clears `DRIVER_FW_STATUS` INIT_FLAG
- Frees `bt_urb`, purges skb queues, zeroes `firmware_start`/`dr_state`
- Note that `amlbt_fifo_deinit` writing pointer 0 only happens when not in recovery; it is skipped in recovery to avoid bus access errors.

### 6.3 Character Device and Platform Device

- Platform device name `aml_btusb` (W1U/W2/W2L USB); in `probe`:
  - Registers `g_bt_shutdown_func` (called by WiFi USB shutdown)
  - `amlbt_create_device()`: `alloc_chrdev_region` + `cdev_add` + `class_create("aml_btusb")` + `device_create` → `/dev/aml_btusb`
  - `amlbt_rc_list_init(dev_device, amlbt_write_sram, amlbt_read_sram, ...)` creates sysfs attributes
  - `amlbt_register_early_suspend(dev)`
  - `amlbt_cmd_buf_init()` (DMA buffer)
  - `amlbt_hci_dev_init(dev)`: allocates `struct aml_bt_info`, `workqueue "bluetooth_wq"`, `hci_alloc_dev()` (`hdev->bus=0`, sets open/close/flush/send)
  - `amlbt_input_device_init(dev)`: registers input device `input_btdrv` (KEY_POWER/KEY_NETFLIX)
- File operations `amlbt_fops`: open/release/write/read (firmware download mode controlled by `amlbt_ft_mode`); some platforms add `.poll`/`.unlocked_ioctl`.
- `amlbt_char_open()`:
  1. If `download_fw` (2024 version): resets and starts the firmware-reading thread/download mode; otherwise normal `res_init` + load conf + load firmware + `task_start`.
  2. On success, `file->private_data = p_bt`.
  - W1U's `amlbt_char_open` in non-FT mode completes firmware download + res_init + start CPU + task_start + device link (`device_link_add` PM runtime).
- `amlbt_char_close()`: stops the irq task, `amlbt_res_deinit`; W1U registers the HCI device when `info->reg_flag == 0`.

### 6.4 FT Mode

When `amlbt_ft_mode && firmware_start`, `amlbt_char_open` directly returns `nonseekable_open` without re-downloading firmware; used for factory testing.

---

## 7. Supplements for the 2024 Unified Driver `usb_driver_bt/amlbt.c`

- Entry `amlbt_init()` initialized the internal RAM map according to `amlbt_if_type` (`amlbt_usb_ram_init()`: queue tables for W1U/W2/W2L), and registers the platform device `amlbt_usb` / character device.
- Accesses hardware through `g_auc_hif_ops` (provided by the WiFi USB common driver):
  - `amlbt_usb_write_word/read_word`, etc., check `bus_state_detect.bus_err`; when necessary they wait for `0xa10004 == 0x1b8e` and set `bt_recovery=1`.
- Firmware download supports two phases:
  - **Download mode**: when `download_fw=1`, opening the character device lets userspace `hciattach` write firmware blocks in `0xfef3` packets; the driver caches them with `vmalloc`; writing `0xa70014` via `0xfef1` triggers `amlbt_usb_download_firmware()` to flush the buffer into the chip; writing `REG_DEV_RESET` via `0xfef1` starts the CPU and the read thread.
  - **Normal mode**: when `download_fw=0`, opening the character device initializes HCI/FIFO; on close it calls `amlbt_register_hci_dev()`.
- Download protocol packet format (userspace writes `/dev/aml_btusb`):
  - `[0]=0xf3, [1]=0xfe`: `count-7` bytes of data, `addr=le32(buf[3..6])`, data starts at `buf[7]`;
    - When `addr == bt_iccm_rom_size`, initializes the buffer (ignored if already allocated) and switches to ICCM state
    - When `addr == DCCM_RAM_BASE(0xd00000)`, switches to DCCM state
  - `[0]=0xf1, [1]=0xfe`: `addr=le32(buf[3..6])`, `reg_value=le32(buf[7..10])`; handles 0xa70014 / REG_PMU_POWER_CFG / REG_DEV_RESET
  - `[0]=0xf2, [1]=0xfe`: register read request (not yet implemented)
- Supports 15.4: `aml_15p4_buff_init()/deinit()`, with the W2L 15.4 RX/TX queue addresses and pointers made constants.
- The unified HCI path is essentially the same as `w1u/w2/w2l` USB (`amlbt_hci_open/close/flush/send_frame`, `amlbt_write_wakeup`, `amlbt_receive` workqueue).

---

## 8. IOCTL and Userspace Interaction (`w1u/common.h`)

```c
#define BTUSB_IOC_MAGIC 'x'
#define IOCTL_GET_BT_RECOVERY  _IOR('x', 0, int)
#define IOCTL_GET_DEVICE_PID   _IOR('x', 1, int)
#define IOCTL_GET_BT_REG       _IOR('x', 2, int)
#define IOCTL_SET_BT_REG       _IOW('x', 3, int)
#define IOCTL_SET_HCI_CMD      _IOW('x', 4, int)
#define IOCTL_GET_BT_BUF       _IOR('x', 5, int)
#define IOCTL_GET_BT_VERSION   _IOR('x', 6, int)
#define IOCTL_SET_BT_SHUTDOWN  _IOW('x', 7, int)
```

- Some implementations are in `amlbt_ioctl` of `w1u/w2/w2l` or `btuartchr_ioctl`/`btusbchr_ioctl` of the 2024 `amlbt.c`, used for factory testing/register reads/sending HCI commands/querying version and buffers.
- `hciattach_aml_usb.c` combines `write`/`read` and ioctl to complete USB firmware download and parameter setup.

---

## 9. Known Issues and Refactoring Notes

1. **Polling vs interrupts**: the legacy implementation polls SRAM every 8ms (normal)/1ms (sink), causing high latency and CPU overhead; the modern driver should evaluate using USB interrupt/bulk endpoints or keep polling with optimizations.
2. **Buffer size and alignment**: `g_bluez_buf` uses `HCI_MAX_FRAME_SIZE`; `POLL_TOTAL_LEN=2364` is the fixed `EVENT_Q+0x13c+2048` (for W1U, 0x93b260+2364=0x93bb9c); the data area read `FIFO_FW_DATA_LEN=1032*4=4128` exceeds `POLL_TOTAL_LEN`, meaning the data area is obtained through an additional SRAM read and cannot rely on the poll buf alone.
3. **W1U firmware offset**: see the FIRMWARE document (12-byte header + add region vs driver +8 offset).
4. **W2L 15.4**: if the modern driver supports W2L 15.4, it needs to implement `HCI_15P4_PKT` receive/send and the independent FIFO.
5. **Concurrency and recovery**: all register/SRAM accesses need mutual exclusion; during recovery, avoid bus access (`BT_DRV_STATE_RECOVERY` skips writing pointers in deinit).
6. **W2 USB address mapping and CBW inline data**: `w2_usb.c`'s `BT_INTR_TRANS_FLAG`, `w2_auc_cmd_rxrd_set`, `UPDATE_FLAG`, and CBW resv inline data are protocol details easily overlooked in a modern implementation.
