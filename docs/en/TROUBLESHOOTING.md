# AML Bluetooth / W1 WiFi Driver - Troubleshooting

> Updated: 2026-12-20

## Common Build Issues

### Build error: hci_core.h not found

**Symptom**:
```
error: hci_core.h: No such file or directory
```

**Cause**: Kernel source or Bluetooth headers are not installed.

**Solution**:
```bash
# 1. Install kernel headers for local builds
sudo apt-get install linux-headers-$(uname -r)

# 2. Check header location
ls /usr/src/linux-headers-*/include/net/bluetooth/

# 3. Specify the correct KERNEL_SRC when cross-compiling
make KERNEL_SRC=/path/to/linux-amlogic ARCH=arm64
```

### Build error: undefined reference to ...

**Symptom**:
```
undefined reference to `hci_recv_frame'
```

**Cause**: The Bluetooth kernel module is not enabled or the build configuration is wrong.

**Solution**:
```bash
# 1. Check Kbuild configuration
cat Kbuild

# 2. Ensure CONFIG_BLUETOOTH=m
zcat /proc/config.gz | grep BLUETOOTH

# 3. Rebuild
make clean
make modules
```

### Build warning: unused variable

**Symptom**:
```
warning: unused variable 'dev' [-Wunused-variable]
```

**Solution**: Use the `__maybe_unused` attribute, remove the truly unused variable, or check whether it is leftover debug code.

---

## Common Loading Issues

### Module loading fails: Operation not permitted

**Cause**: Insufficient permissions or blocked by a security module.

**Solution**:
```bash
sudo insmod core/aml_bt_core.ko

# Check SELinux (if present)
getenforce
```

### Module loading fails: Invalid module format

**Cause**: The module does not match the currently running kernel version.

**Solution**:
```bash
uname -r
make KERNEL_SRC=/lib/modules/$(uname -r)/build modules
file core/aml_bt_core.ko
# ARM64 should be: ELF 64-bit LSB relocatable, ARM aarch64
```

### Module loading fails: Unknown symbol in module

**Cause**: Dependency modules are not loaded, or module symbol exports/versions do not match.

**Solution**:
```bash
sudo modprobe bluetooth

# Bluetooth dependency modules (see Kbuild for the actual module list)
sudo modprobe aml_bt_core aml_bt_platform aml_bt_firmware aml_bt_hci aml_bt_data aml_bt_dt aml_bt_pm
sudo modprobe aml_bt_sdio        # or aml_bt_usb / aml_bt_uart / aml_bt_pcie

lsmod | grep -E 'aml_bt|aml_w1|aml_sdio|bluetooth'
```

W1 WiFi uses the shared `aml_sdio` module:
```bash
sudo modprobe wifi_dummy
sudo modprobe aml_sdio
sudo modprobe aml_w1_mac80211
```

### Module loading fails: unsupported RELA relocation: 312

**Cause**: Directly referencing weak data symbols in a module may generate GOT relocations that the 5.15 arm64 module loader does not support.

**Verified fix**: `transport/sdio/aml_bt_sdio.c`, `transport/usb/aml_bt_usb.c`, `transport/pci/aml_bt_pcie.c` use `symbol_get()`/`symbol_put()` to look up `w2_g_wifi_pm`/`g_wifi_pm` at runtime, and no longer reference weak data symbols directly.

---

## Common Runtime Issues

### HCI device does not appear

**Troubleshooting steps**:
```bash
# 1. Kernel log
dmesg | tail -50 | grep -iE "aml_bt|hci|bluetooth"

# 2. Are modules loaded
lsmod | grep -E 'aml_bt|aml_sdio|aml_w1'

# 3. Is the device registered
grep . /sys/class/bluetooth/*/name 2>/dev/null

# 4. HCI interfaces
hciconfig -a
```

**Common causes**:

| Symptom | Cause | Solution |
|------|------|---------|
| `probe failed` | Hardware unavailable / device tree or bus not ready | Check the SDIO card, USB connection or DT node |
| `hci_register failed` | HCI subsystem error | Check the base `bluetooth` module and logs |
| `IRQ not found` | Interrupt configuration error | Check the device tree/hardware configuration |
| W1 has no hci0 | SDIO/PMU power-up or UART startup failed | Check `aml_bt_sdio`/`aml_bt_uart` logs and confirm `/dev/ttyS1` is available |

### W1 Bluetooth: hci0 DOWN / all-zero BD Address / UART HCI

**Background**: Amlogic W1 (SDIO ID `0x8888:0x8888`) Bluetooth HCI **does not go over SDIO**. SDIO func1/func2/func5 are only used for BT PMU power-up, clock/reset control, WiFi/BT shared PMU and (for W1U) ADD patch download; HCI control and data go over the mainboard UART (`/dev/ttyS1`, H4, initially 115200 then raised to 4M). The vendor `aml_hciattach` also opens `/dev/ttyS1` and sets `N_HCI` + `HCI_UART_H4`.

`transport/sdio/aml_bt_sdio.c` for W1 only does the SDIO-side PMU power-up and then calls `aml_bt_uart_start()`; `transport/uart/aml_bt_uart.c` handles firmware download, RF parameters, BD_ADDR and registering the standard H4 `hci_dev` (Bus: UART).

**Symptom**:
- No `hci0`, or TCI/HCI timeouts in `dmesg`;
- Module probe succeeds but `hciconfig -a` shows `Bus: SDIO` and `DOWN` (only in legacy implementations/mis-registration).

**Historical root causes already fixed** (check against these if they reappear):
- Linux 5.15 `tty_set_ldisc()` clears `tty->receive_room` to 0; the modern code restores `receive_room = 65536` in the ldisc `open` and provides `receive_buf2`;
- The H4 receive state machine must initialize `rx_need` to the header length, then extend it to the full packet length after parsing the payload length;
- The root cause of the `0xfef3` firmware download first-packet timeout was that `0xa70014` should be written with `0x01000000` (not `0x00000001`);
- When HCI writes to UART partially, it must save the unsent `tx_skb` and rely on ldisc `write_wakeup` to resume; partially written content must not be dropped;
- Shared symbols of `aml_sdio.ko` should use `EXPORT_SYMBOL_GPL`; Linux 5.15 `__symbol_get()` only allows `GPL_ONLY` symbols;
- Weak data symbols for W2/W2L were changed to runtime `symbol_get()` to avoid arm64 GOT relocation 312.

**SDIO/PMU power-up verification**:
```bash
dmesg | grep -E 'aml_bt|PMU|WiFi firmware wake|UART'
# Normally you should see SDIO PMU power-up, waiting for PMU_ACT_MODE, UART firmware download and hci0 registration
```

### Bluetooth device cannot scan

```bash
# 1. Ensure the device is up
hciconfig hci0 up

# 2. Enable scan mode
hciconfig hci0 piscan

# 3. Verify Bluetooth status
hciconfig -a
# Expected: UP RUNNING PSCAN

# 4. Check logs
dmesg | grep -iE 'aml_bt|hci0'
```

### Frequent disconnects / A2DP stutter (W1 Bluetooth)

W1 Bluetooth disconnect/A2DP stutter diagnostics and isolation parameters are as follows (all configured via `/storage/.config/modprobe.d/aml_bt_uart.conf` followed by a reboot):

```bash
options aml_bt_uart br_only_addrs=FC:58:FA:30:A0:47
```

Available module parameters (`aml_bt_uart`, defaults per source code):

| Parameter | Default | Effect |
|------|--------|------|
| `flow_control` | `true` | Whether to use UART CTS/RTS hardware flow control; `0` is for isolating UART flow control |
| `max_acl_pkts` | `0` | Limits ACL credits reported by the controller (0=unlimited) |
| `acl_pace_ms` | `10` | Minimum host ACL send interval; used to eliminate bursty packet transmission |
| `gap_probe_ms` | `0` | Sends an HCI probe during completion stalls; 0=disabled |
| `keepalive_ms` | `0` | Periodic HCI keepalive; may preempt command credits, not recommended during connection tests |
| `uart_baud` | `4000000` | UART operating baud rate; can be lowered to 2000000/1000000 for debugging |
| `antenna_override` | `-1` | Overrides BtAntenna (0/1/2, -1=use firmware configuration) |
| `bt_sink_override` | `-1` | Overrides BtSink (0/1, -1=use firmware configuration) |
| `br_only` | `false` | Disables EDR for all devices (global BR-only) |
| `br_only_addrs` | `NULL` | Comma/space-separated remote MACs; disables EDR only for matching devices |
| `auto_br_only` | `true` | Automatically detects completion stalls and learns to use BR-only for that address |
| `auto_br_stall_ms` | `500` | Completion stall threshold for automatic BR-only (0=disabled) |
| `auto_br_min_outstanding` | `2` | Minimum in-flight ACL packets for automatic BR-only determination |
| `force_central` | `true` | Requests switching the ACL link to CENTRAL after connection/encryption |
| `max_acl_mtu` | `0` | Limits ACL MTU reported to the HCI core (0=unlimited) |

Current conclusions and implemented behavior:

- Some speakers (e.g. `FC:58:FA:30:A0:47`) show 500~1300ms HCI completion stalls under EDR and eventually `Connection Timeout (0x08)`; they are stable after disabling EDR (BR-only), `acl_pace_ms=10`, and the CENTRAL role.
- Different devices have opposite requirements: headsets such as QCY/Redmi need EDR for normal throughput. `br_only` is disabled by default; it can be statically specified via `br_only_addrs`, or `auto_br_only=1` can learn the address at runtime after detecting a real completion stall (runtime only, cleared on reboot).
- Automatic determination requires `tx_pkts > comp_pkts`, `outstanding >= auto_br_min_outstanding`, and both the last TX and the last completion exceeding `auto_br_stall_ms`; log keywords: `auto_br: completion stall ... learning BR-only`, `br_only: <addr> uses BR-only`, `br_only: restricting ACL handle ...`.
- `force_central=1` attempts `Switch Role -> Central` about 300ms after Connection Complete, retrying 100ms after encryption; on failure it retries up to 10 times at 300ms intervals. Log: `requesting central role for ACL handle ...`. `hcitool con` can confirm `lm CENTRAL AUTH ENCRYPT`.
- For A2DP stall investigation, first enable `gap_probe_ms=50` (or larger), and collect:
  ```bash
  dmesg | grep -E 'aml_bt.*(completion gap|gap probe)|aml_bt_uart'
  hcitool con
  ```
  `err=0` in `gap probe` indicates the controller command channel still responds but ACL completion is delayed; `err=-110` indicates the command channel is also unresponsive. `pmu_a14/a15/a16/aon_a53` can help determine whether the controller is sleeping/powered down (measured on W1 in ACT: `pmu_a15=0x6`, which should generally remain unchanged).
- UART flow control/baud rate isolation:
  ```bash
  # Disable CTS/RTS flow control
  options aml_bt_uart flow_control=0
  # Or lower the baud rate
  options aml_bt_uart uart_baud=2000000
  cat /proc/tty/driver/serial 2>/dev/null   # Observe whether fe/pe/oe increase
  ```
- Wi-Fi/BT coexistence: W1 BT PMU/firmware startup depends on the `aml_sdio` and WiFi/shared PMU handshake; do not unload the shared `aml_sdio` at runtime (may cause anomalies in other modules). In coexistence testing of the current mac80211 W1 WiFi driver with BT, `hci0` remains `UP RUNNING`.

### W1 WiFi: sustained transfer stalls / SFTP throughput drop and stall

**Symptom**: In STA mode, large-file SFTP/long transfers drop from normal speed to very low and stall, followed by `CTRL-EVENT-BEACON-LOSS` or authentication timeouts.

**Troubleshooting**:

```bash
# Enable periodic health logging
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg -w | grep -E 'aml_w1.*(health|rx parse reset)'
```

- `tx_inflight=16`, host `txdone/pagedone` no longer increasing, and firmware `fwf/fwp` also frozen indicates the TX descriptor/A-MPDU path is stuck;
- A `rx parse reset` warning indicates RX FIFO wrap/alignment anomaly.

**Root causes already fixed** (already included in current code; check these paths first if regressions appear):
1. The A-MPDU sub-descriptor buffer offset in `w1_tx_send_frames()` must use `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)`, not `page_num * PAGE_LEN` (a few frame lengths add an extra page, corrupting subsequent sub-descriptors);
2. When `w1_rx_irq()` reads FUNC6 and reaches `FDN`, it must handle wrap according to legacy logic: read only `host_remain`, copy the `FDB + FDN` block wrapper to `FDB`, advance `FDT`/`rx_host_offset` by the SDIO-aligned length, and publish `FDH/FDT` after the loop ends.

**Diagnostic parameters**:
```bash
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_debug
```
- `w1_health=1` prints every 2 seconds the IRQ status, FW RX pointers, RX FIFO head/tail, TX inflight/free pages, TX queue, completion counters and firmware counters (`fwf/fwp`);
- Remember to disable diagnostic parameters and remove temporary modprobe configuration after testing.

### Memory leak

```bash
echo 1 > /sys/kernel/debug/kmemleak
sleep 3600
cat /sys/kernel/debug/kmemleak
echo scan > /sys/kernel/debug/kmemleak
echo clear > /sys/kernel/debug/kmemleak
```

---

## Firmware Issues

### Firmware loading fails

```bash
ls -la /lib/firmware/aml/
dmesg | grep -iE "firmware|request_firmware"
```

| Cause | Symptom | Solution |
|------|------|---------|
| File does not exist | `no such file` | Check `/lib/firmware/aml/` and the `request_firmware("aml/...")` name |
| Insufficient permissions | `permission denied` | `chmod 644` |
| Platform firmware name mismatch | `file not found` | W1: `w1_bt_fw_uart.bin`, W1U: `w1u_bt_fw_uart.bin`, W2: `w2_bt_fw_uart.bin`, W2L: `w2l_bt_15p4_fw_uart.bin` |
| W1 WiFi firmware missing | `aml/w1_wifi_fw.bin` request fails | Confirm `firmware/w1_wifi_fw.bin` is installed in `/lib/firmware/aml/` |
| Header format mismatch | size/truncated/wrong download address | Check the raw header format (see below) |
| File corrupted | Verification fails after download | Reinstall the original firmware |

### Firmware version/format mismatch

W1/W2/W2L (8-byte raw header):
- `u32[0] = iccm_total` (including ROM), `u32[1] = dccm_size`;
- ICCM is at `data[ICCM_ROM_SIZE+8]`, DCCM is at `data[iccm_total+8]`;
- W1/W2 firmware ROM is 256 KiB, W2L ROM is 384 KiB.

W1U (12-byte raw header):
- `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]`;
- SDIO only downloads ADD to `0x00a12800`; ICCM/DCCM are at `data[0x4000c]`, `data[0x5000c+add_size]`;
- `dccm_size == 0x0cc0006f` means no SRAM code; download is skipped.

W1 WiFi firmware:
- `firmware/w1_wifi_fw.bin` is a 208 KiB raw layout (160K ICCM + 48K DCCM), loaded by `aml_w1_mac80211` via `request_firmware("aml/w1_wifi_fw.bin")`, downloaded using the generic SDIO SRAM chunked-write path.

`firmware/aml_bt_firmware.c` now validates against the real raw header (the legacy custom magic/segment format is no longer used).

---

## Performance Issues

### Low throughput

```bash
# 1. Test throughput (iperf3 can be cross-compiled to the box at /storage/iperf3)
/storage/iperf3 -c <host> -t 10

# 2. Driver statistics/configuration (debugfs)
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/config
cat /sys/kernel/debug/aml_btz/debug_level

# 3. Interrupt frequency
watch -n 1 'cat /proc/interrupts | grep -iE "aml|sdio"'
```

Investigation directions:
1. **USB transport polling**: USB polls the shared SRAM rings dynamically at 8ms / 1ms in sink mode (`poll_ms` can override); SDIO HCI rings/firmware download have been removed, and W1 WiFi uses the shared SDIO layer;
2. **W1 WiFi TX**: confirm A-MPDU aggregation, TX inflight slots (16), and firmware completion counters are normal; `w1_health=1` shows whether it is stuck at 16 in-flight;
3. **W1 WiFi rate**: on 5 GHz VHT80 over this AP link, when MCS8/9 retransmissions are high, minstrel probing high MCS causes TCP fluctuations; test with a fixed MCS;
4. **W1 Bluetooth**: check `Amlogic TX queue full` / `Amlogic command FIFO full`, ACL completion gaps and A2DP bitpool.

### High latency

```bash
# 1. Test connection/command response
time hcitool cc <ADDR>

# 2. HCI command queue/timeout logs
dmesg | grep -iE "Command timeout|Queued HCI cmd"

# 3. Interrupts and SDIO status
cat /proc/interrupts | grep -iE "aml|sdio"

# 4. USB ring debug (USB only)
dmesg | grep -i "RX ring offsets"
```

**Optimization suggestions**:
- Avoid long interrupt-disabled periods; check whether threaded IRQ / workqueue is blocked;
- In USB scenarios, check `poll_ms` and whether ring pointers are in-ring offsets (0..size-1);
- In W1 scenarios, check `acl_pace_ms`, BR-only/EDR policy and the CENTRAL role.

---

## Advanced Debugging Techniques

### ftrace

```bash
echo 'aml_bt*' > /sys/kernel/debug/tracing/set_ftrace_filter
echo 1 > /sys/kernel/debug/tracing/tracing_on
hciconfig hci0 up
cat /sys/kernel/debug/tracing/trace | tail -100
echo 0 > /sys/kernel/debug/tracing/tracing_on
```

### kprobes

```bash
echo 'p:aml_bt_send aml_bt_send' > /sys/kernel/debug/tracing/kprobe_events
echo 1 > /sys/kernel/debug/tracing/events/kprobes/aml_bt_send/enable
cat /sys/kernel/debug/tracing/trace_pipe
```

### Dynamic Debug

```c
pr_debug("aml_bt: Entering function %s\n", __func__);
```

```bash
echo 'module aml_bt +p' > /proc/dynamic_debug/control
dmesg | grep aml_bt
```

W1 WiFi supports the module parameters `w1_debug=1` and `w1_health=1` without recompiling.

---

## Getting Help

### Information Collection Commands

```bash
#!/bin/bash
{
  echo "=== System Info ==="; uname -a
  echo "=== Kernel Logs ==="; dmesg
  echo "=== Loaded Modules ==="; lsmod
  echo "=== HCI Devices ==="; hciconfig -a
  echo "=== Interrupts ==="; cat /proc/interrupts
  echo "=== Bluetooth Config ==="; zcat /proc/config.gz 2>/dev/null | grep BLUETOOTH
  echo "=== Module Params ==="; cat /sys/module/aml_bt_uart/parameters/* 2>/dev/null
  echo "=== W1 WiFi Params ==="; cat /sys/module/aml_w1_mac80211/parameters/* 2>/dev/null
} > diagnostic.log
```

### What to Include When Reporting Issues

1. System information (kernel version, architecture, CoreELEC version/image name);
2. Hardware information (W1/W2, connection type, firmware files);
3. Error information (complete logs, last 100 lines of dmesg, reproduction steps);
4. Configuration (`/storage/.config/modprobe.d/`, module parameters, `hciconfig -a`, `iw dev`/`iw phy`).

---

**Last updated**: 2026-12-20
