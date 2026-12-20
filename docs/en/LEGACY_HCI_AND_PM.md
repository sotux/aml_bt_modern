# Amlogic Legacy BT Driver HCI Data Plane / PM / Debugging and Coexistence

This document collects implementation details from the legacy drivers related to HCI protocol stack interaction, packet assembly, RC list, PM coordination, debug nodes, and coexistence drivers. For transport-layer details see the corresponding USB/SDIO/UART documents.

---

## 1. HCI Device Lifecycle (USB Driver Example)

Taking `w1u/w1u_usb_bt.c` as an example (W2/W2L have the same structure):

### 1.1 Allocation and Registration

`amlbt_hci_dev_init(struct platform_device *dev)` (called at probe):
```c
info = devm_kzalloc(&dev->dev, sizeof(struct aml_bt_info), GFP_KERNEL);
spin_lock_init(&info->lock);
skb_queue_head_init(&info->txq);
info->rx_state = RECV_WAIT_PACKET_TYPE(0);
info->rx_count = 0;
info->rx_skb = NULL;
info->reg_flag = 0;
info->workqueue = alloc_workqueue("bluetooth_wq", WQ_MEM_RECLAIM, 1);
INIT_DELAYED_WORK(&info->receive_work, amlbt_hci_receive);
hdev = hci_alloc_dev();
hdev->bus = 0;                    // 0 = HCI_USB? Actually the legacy driver sets 0 directly
hci_set_drvdata(hdev, info);
SET_HCIDEV_DEV(hdev, &dev->dev);
hdev->open  = amlbt_hci_open;
hdev->close = amlbt_hci_close;
hdev->flush = amlbt_hci_flush;
hdev->send  = amlbt_hci_send_frame;
info->pdev = dev;
platform_set_drvdata(dev, info);
```

`amlbt_register_hci_dev()`: calls `hci_register_dev(info->hdev)`, sets `info->reg_flag=1` on success.

**Registration timing differences**:
- W1U USB: in `amlbt_char_close()`, if `!info->reg_flag`, calls `amlbt_register_hci_dev()` (i.e. first complete userspace firmware/parameter configuration, then register HCI after closing `/dev/aml_btusb`).
- 2024 `amlbt.c`: similarly registers in `amlbt_usb_char_close()` when `!info->reg_flag`.
- W2/W2L USB: similar; some paths register in `amlbt_char_close`.

### 1.2 HCI Callbacks

| Callback | Function | Description |
|------|------|------|
| `hdev->open` | `amlbt_hci_open(hdev)` | Re-do `amlbt_res_init(&amlbt_dev)` + `amlbt_task_start()` + `queue_delayed_work(info->workqueue, &info->receive_work, 0)` to start receive work |
| `hdev->close` | `amlbt_hci_close(hdev)` | `amlbt_hci_flush(hdev)` → `usb_irq_task_quit=1` → `wait_for_completion(&p_bt->comp)` → `amlbt_res_deinit(&amlbt_dev)` |
| `hdev->flush` | `amlbt_hci_flush(hdev)` | `skb_queue_purge(&info->txq)`; if `receive_work` is pending, `cancel_delayed_work_sync` |
| `hdev->send` | `amlbt_hci_send_frame(hdev, skb)` | Count `cmd_tx/acl_tx/sco_tx`; `skb_push(skb,1)` write packet type; enqueue into `info->txq`; `amlbt_hci_write_wakeup(info)` send immediately |

### 1.3 Send State Machine `amlbt_hci_write_wakeup()`

See USB doc section 5.4. Key points:
- Uses `info->tx_state` bits `XMIT_SENDING(1)`, `XMIT_WAKEUP(2)`, `XMIT_WAITING(8)` for a single-sender loop;
- For each sent skb, `amlbt_hci_write(skb)` returns the actual number of bytes sent; if `len == skb->len` free the skb, otherwise `skb_pull(skb, len)` and put it back at the head to retry (partial-send/reentrancy protection);
- Updates `hdev->stat.byte_tx`.

### 1.4 Receive Path `amlbt_hci_receive()`

```c
static void amlbt_hci_receive(struct work_struct *work) {
    // dequeue skb from p_bt->bt_rx_queue (spinlock protected)
    // call hci_recv_frame(info->hdev, skb) for each skb
    // if queue empty, schedule again after 10ms; otherwise schedule immediately with 0 delay
}
```

- The transport thread (`amlbt_firmware_data_process`) constructs an skb after receiving events/ACL, pushes it into `bt_rx_queue`, then calls `queue_delayed_work(info->workqueue, &info->receive_work, is_empty ? msecs_to_jiffies(10) : 0)`.
- Therefore HCI data reporting does not call `hci_recv_frame` directly in the polling thread context, but is decoupled via an independent workqueue.
- `struct aml_bt_info` also contains `rx_state/rx_count/rx_skb` for legacy H4 state-machine parsing (in the new firmware shared-FIFO mode, `process_evt/data_to_skb` is mainly used).

### 1.5 Packet Assembly (`amlbt_process_evt_to_skb` / `amlbt_process_data_to_skb`)

- **Events**:
  - Input is raw bytes from the firmware EVT FIFO (event records stored contiguously);
  - Parse each record's event header (event code, length), validate length;
  - Construct `skb` (`alloc_skb` + `skb_reserve` + `skb_put`), fill in HCI packet type `HCI_EVENT_PKT (0x04)` and event content; set `hci_skb_pkt_type(skb)` correctly;
  - Push to `bt_rx_queue`.
- **ACL**:
  - Input is DATA FIFO data; each record contains ACL handle/length/data (4-byte aligned: `aligned_len = (len+3)&~3`);
  - Take each record, `total_pkt_len = payload_len + 2 (handle) + 2 (length) + ...`, check not exceeding `HCI_MAX_ACL_SIZE=1021`;
  - When constructing skb write the HCI ACL header (handle+flags, dlen), then payload;
  - Push into `bt_rx_queue`;
  - Parse anomalies (length 0 or >1024, etc.) return -1 to trigger recovery.
- **15.4 (W2L)**: `HCI_15P4_PKT=0x10` type records handled separately (`amlbt_send_15p4_data` sends; after receive decoding, forwarded to the 15.4 path).

### 1.6 Legacy Custom Control Commands (`amlbt_char_write` / `amlbt_hci_send_frame`)

- When userspace writes `/dev/aml_btusb` (non-FT/download mode), `amlbt_char_write()` parses:
  - First byte is the HCI packet type (1=cmd, 2=acl, 3=sco), sent via `amlbt_send_hci_cmd/data`;
  - 2024 `amlbt.c` parses the `0xf3fe/0xf1fe/0xf2fe` firmware download protocol in `download_fw` mode;
  - `amlbt_char_read()` reads firmware events/data or FT-mode responses.

---

## 2. RC List, MAC, and PM Wakeup Lock (`rc_list.c`)

Each chip directory has an independent copy `w1u/rc_list.c`, `w2/rc_list.c`, `w2l/rc_list.c` with identical interfaces:

| Function | Role |
|------|------|
| `amlbt_rc_list_init(dev, write_sram, read_sram, write_word, read_word)` | Creates sysfs attribute (`dev_attr_rc_list`, name `AML_BT_CHAR_RCLIST_NAME`), initializes `list_dev` wakeup source |
| `amlbt_write_rclist_to_firmware()` | Writes `rc_list[]` (up to `MAX_MAC_LIST` 6-byte MACs) into firmware shared memory (USB: the `RC_MANFDATA_LEN` region near `FIFO_FW_MANFDATA_ADDR`; SDIO: via passed `write_word/sram` callbacks) |
| `amlbt_clear_rclist_from_firmware()` | Clears/syncs state after resume |
| `amlbt_wakeup_lock()` / `amlbt_wakeup_unlock()` | Based on whether there are used RC entries, calls `__pm_stay_awake` / `__pm_relax` to hold/release the wakeup source (`amlbt_wakeup_source`) |
| `amlbt_rc_list_deinit(dev)` | Destroys sysfs attribute, frees wakeup source |

- sysfs read/write format: output/input MAC list separated by semicolons `xx:xx:xx:xx:xx:xx;` (`mac_to_str`).
- The wakeup source name and `wake_mux` state are recorded in `list_bt_t`.
- 2024 `amlbt.c` additionally supports unified USB/SDIO RC/vendor data writes (`amlbt_write_rclist_to_firmware`, etc.).

### 2.1 Device Tree / Nodes

Legacy drivers often hardcode node lookup:
- `of_find_node_by_name(NULL, "aml_bt")` reads `btwakeup-gpios` (SDIO driver).
- Modern drivers use `of_parse_phandle`/`devm_gpiod_get` + an explicit `compatible`.

---

## 3. Power Management (PM) Implementation Comparison

### 3.1 Power State Flags (W1U USB Example)

```c
#define BT_DRV_STATE_SUSPEND_ENTRY BIT(0)
#define BT_DRV_STATE_SUSPEND       BIT(1)
#define BT_DRV_STATE_RESUME        BIT(2)
#define BT_DRV_STATE_RECOVERY      BIT(3)
```
The main thread `amlbt_irq_task()` calls `amlbt_drv_state_process()` every iteration:
- `RECOVERY`: set quit, wake_up, etc., complete → `BT_DRV_CLOSED`
- `SUSPEND_ENTRY`: calls `amlbt_suspend_fw(p_bt)`:
  - `amlbt_write_rclist_to_firmware()`
  - Set `RG_AON_A52 bit26`
  - On success clear `SUSPEND_ENTRY`, set `SUSPEND`, return `BT_DRV_SUSPEND`; on failure set `RECOVERY`
  - `up(&p_bt->sr_sem)`
- `SUSPEND`: return `BT_DRV_SUSPEND` (main loop sleeps and polls)
- `RESUME`: if `amlbt_resume_fw()` succeeds clear RESUME, `up(sr_sem)`, `msleep(1000)` (legacy code has a 1s sleep).

### 3.2 W1U USB `amlbt_suspend` / `amlbt_resume` (platform_driver)

```c
static int amlbt_suspend(struct platform_device *dev, pm_message_t state)
{
    // if firmware_start and not recovery:
    //   while (dr_state & BT_DRV_RESUME) ... wait for resume
    //   read RG_AON_A52 clear bit26 (write back)
}
static int amlbt_resume(...) { ... }
```
(Note the actual suspend implementation in W1U USB source differs slightly from the 5.1 description: the legacy code clears A52 bit26 directly in platform suspend, while the state machine is left for other paths/future versions.)

### 3.3 early_suspend / lateresume

- Registration level `EARLY_SUSPEND_LEVEL_DISABLE_FB`; W1U USB's `amlbt_earlysuspend` is empty, `amlbt_lateresume` waits for `dr_state & BT_DRV_RESUME` (up to 100×10ms) then clears `RG_AON_A52 bit26` and clears `input_key`.
- SDIO W1U: `bt_earlysuspend` empty, `bt_lateresume` clears `RG_AON_A52 bit26`, `irq_handle=0`.

### 3.4 In-Kernel Built-in PM (W2/W2L)

See [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) section 5:
- suspend: wait for `bus_suspend_cnt==0` → write rclist → set AON_A24 bit26 → clear bit25.
- resume: set bit25 → `amlbt_wake_fw` (A16 bit0=0, bit1=1) → wait for `AON_A17 bit29 == 0` → clear rclist.
- Some platforms use the `resume_wq` workqueue for asynchronous resume.
- `amlbt_check_usb()` / `amlbt_wakeup_lock()` block/spin-wait for bus recovery during USB suspend (`g_udev->state == USB_CONFIGURED`, 500×20ms timeout).

### 3.5 `g_wifi_pm` and WiFi/BT Coordination

`struct aml_pm_type { atomic_t bus_suspend_cnt; atomic_t drv_suspend_cnt; atomic_t is_suht_down; atomic_t wifi_enable; }`
(Defined in `common.h`; each chip has global instances such as `g_wifi_pm`/`w2_g_wifi_pm`/`w2l_g_wifi_pm`)

- WiFi USB `auc_suspend` waits for BT `AON_A24 bit25` to clear (up to 8s), then waits for `drv_suspend_cnt` (12s), finally sets `bus_suspend_cnt=1`.
- The BT driver in `amlbt_resume_fw()` checks `bus_suspend_cnt == 0` (and WiFi has USB configured) before performing wake; `amlbt_check_usb()` waits for `g_udev->state == USB_CONFIGURED`.
- On shutdown, WiFi `auc_shutdown` calls `g_bt_shutdown_func` (BT driver's registered `amlbt_shutdown_func`: write rclist + set shutdown bit), then calls WiFi `lp_shutdown_func`, finally writes `RG_AON_A16 bit28`.
- Device link `device_link_add(&amlbt_device.dev, &g_udev->dev, DL_FLAG_PM_RUNTIME|DL_FLAG_STATELESS)` ensures USB device runtime PM ordering; `amlbt_unbind_bus()` removes it.

---

## 4. Debug Interfaces

### 4.1 debug_dev.c

- Per-chip `debug_dev.c/h`: provides character/debug interfaces (about 132 lines) for reading/writing BT registers/state, exporting information such as:
  - Creates class/device nodes (refer to legacy `amlbt_debug_*` code; exact names vary by file);
  - Reads/writes registers via `write_word/read_word` callbacks (e.g. `RG_BT_PMU_*`, `RG_AON_*`, `RG_TX_AGAIN`, `RG_TX_DGAIN`).
- debugfs in `coex_driver/hci_aml.c`:
  - `/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl`: read/write log level.
- `hci_aml_btlog.c`: `/dev/bt_logctrl` controls `RG_AON_A59 bit0-1` FW log.

### 4.2 Firmware PC Sampling

`amlbt_show_fw_debug_info()`:
- W1U USB: read `REG_PMU_POWER_CFG (0xf03040)`, read `REG_FW_PC (0x200034) >> 6` three times every 10ms;
- Same for W1U/W2 SDIO and W2L SDIO/PCIe;
- Used to determine whether the firmware is running normally (PC changing / within reasonable range).

### 4.3 Driver Log Level

`g_dbg_level` (W1U module parameter, default depends on the exported parameter in `w1u_bt_entry.c`; W2 may not export), levels 0-6: `FATAL/ERROR/WARN/INFO/POINT/DEBUG/ALL`.

### 4.4 Version and Module Info

- `w1u_bt_entry.c`: `MODULE_DESCRIPTION(AML_W1US_VERSION)` etc.;
- Version macros at the top of each driver:
  - W1U USB `AML_W1UU_VERSION`
  - W1U SDIO `AML_W1US_VERSION`
  - W2 USB/SDIO/PCIe `AML_W2U_VERSION/AML_W2S_VERSION/AML_W2P_VERSION`
  - W2L `AML_W2LU_VERSION/AML_W2LS_VERSION`
  - 2024 `amlbt.c` `AML_BT_VERSION 0x20240904`

---

## 5. Coexistence (`coex_driver`)

Files: `coex_driver/hci_aml.c/h`, `hci_aml_thread.c/h`, `hci_aml_zigbee.c/h`, `hci_aml_btlog.c/h`.

- Module init `aml_init()`:
  - `aml_thread_init()`: creates `/dev/aml_thread` character device and receive queue handling;
  - `aml_zigbee_init()`: creates `/dev/aml_zigbee`;
  - `aml_coex_debugfs_init()`;
  - `hci_uart_register_proto(&aml_coex_proto)` registers protocol `"AML"` (id `HCI_UART_LL`).
- Protocol callbacks:
  - `.open`: allocates `struct aml_coex_struct`, initializes `txq/rxq/thread_rxq/zigbee_rxq` and `txq_mutex`, `hu->priv = aml_coex`, saves `amlhci = hu`.
  - `.close`: drains queues, destroys mutex, frees rx_skb, `kfree(aml_coex)`, `amlhci=NULL`.
  - `.recv`: checks `hu->hdev` and `HCI_UART_REGISTERED`, calls `aml_h4_recv_buf()` to deframe using `aml_coex_recv_pkts[]` (including 15P4).
  - `.enqueue`: push packet type, `skb_queue_tail(&txq)` (mutex protected).
  - `.dequeue`: dequeue from txq.
  - `.flush`: drain all queues.
- `aml_coex_recv_frame()`: only handles `HCI_15P4_PKT`, discriminates thread/zigbee type by the first byte and dispatches.
- `hci_aml_thread/zigbee` provide character devices for userspace Thread/Zigbee protocol stacks to read/write frames (max `THREAD_MAX_FRAME_SIZE=1024`/`ZIGBEE_MAX_FRAME_SIZE=1024`).
- HCI data plane for W1/W1U/W2 goes over UART H4 (protocol `"aml"`), W2L supports 15.4 (protocol `"aml_15p4"`, `HCI_UART_LL` under AUDIO).
- W2L chips' 15.4 data also exists in USB/SDIO dedicated FIFOs (see each transport doc); the legacy kernel driver only implemented `amlbt_send_15p4_data` and RX parsing for USB, with no SDIO 15.4 data-plane implementation seen (handled by UART/coex).

---

## 6. Error Handling and Recovery Mechanisms Summary

| Mechanism | Location | Behavior |
|------|------|------|
| `BT_DRV_STATE_RECOVERY` | USB driver | Once set, main thread exits, completes `comp`, `char_close`/`hci_close` cleanup; reopening the character device triggers re-initialization/download |
| `amlbt_check_usb()` | USB driver | Checks `g_udev->state == USB_CONFIGURED`; on failure sets `RESTORE`/recovery |
| `usb_state_detect.bus_err` / `bus_reset_ongoing` / `is_recy_ongoing` | 2024 `amlbt.c`, WiFi driver | Checked before read/write; waits for `0xa10004 == 0x1b8e` if necessary and sets `bt_recovery=1` |
| `bus_suspend_cnt` | Shared by WiFi/BT | When non-zero, SDIO bt_hi_* refuses access directly; USB driver checks `g_wifi_pm.bus_suspend_cnt` |
| `usb_irq_task_quit` | USB driver | Set to 1 in char_close/hci_close, waits for `comp` completion to ensure kthread stops |
| `sr_sem` / `usb_irq_sem` / `rd_wait_queue` | USB driver | Synchronizes suspend/resume, poll completion, character read waiting |
| `fwdead_value` / `download_end` / `download_flag` | 2024 `amlbt.c` | Download-phase state and recovery re-download |
| SDIO `bus_err`/`is_recy_ongoing` | W2L SDIO | `amlbt_sdio_read/write_sram` returns directly without access during error/recovery |
| `amlbt_ioctl` / `btusbchr_ioctl` | Character device | Query recovery/PID/register/version, set register/HCI command/shutdown, etc. |

---

## 7. Known Legacy Issues (Relevant to Refactoring)

1. **SCO not implemented**: the `HCI_SCODATA_PKT` branch of `amlbt_hci_write()` is empty; HCI SCO traffic is dropped on the USB/SDIO paths.
2. **Polling latency**: USB RX polls SRAM (8ms/1ms), not interrupt-driven; `amlbt_submit_poll_urb` name does not match the actual implementation.
3. **Firmware header offset inconsistency**: W1U 12-byte header vs driver `+8` offset (see FIRMWARE doc).
4. **Hardcoded DT node name**: `of_find_node_by_name(NULL, "aml_bt")`.
5. **early_suspend and platform suspend coexist on dual tracks**, states easily conflict (USB driver has both `early_suspend/lateresume` and `platform_driver.suspend/resume`).
6. **Potential macro/mask differences**: `RG_AON_A53`'s `system<<23`, `can_switch_SBT<<21` have inconsistent masks across platforms.
7. **Infinite-loop waits**: `config_bt_pmu_reg(ON)` waits for `PMU_ACT_MODE` with no timeout.
8. **W2L shutdown bit** uses `AON_A16 bit28` while W2 uses `AON_A24 bit27`, must distinguish by platform.
9. **Heavy cross-module extern dependencies** (`g_wifi_pm`, `g_udev`, `g_hif_sdio_ops`, etc.); modern drivers should abstract into a platform bus interface and resolve initialization-order races.
