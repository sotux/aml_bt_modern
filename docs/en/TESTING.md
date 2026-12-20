# AML Bluetooth Driver - Testing Guide

## Test Environment Setup

### Hardware Requirements

```
1. ARM64 development board (Amlogic W1/W1U/W2/W2L combo chip)
   - Recommended: CoreELEC
   - Or: Android TV box
   - Bluetooth module: USB / SDIO / PCIe; W1/W1U SDIO HCI goes over UART (ttyS1)

2. Host development machine
   - OS: Linux (Debian/Ubuntu)
   - Cross-compilation toolchain
   - BlueZ toolset
```

### Software Dependencies

```bash
# Install build tools
sudo apt-get install build-essential linux-headers-$(uname -r)

# Install Bluetooth tools
sudo apt-get install bluez bluez-utils

# Install test tools
sudo apt-get install python3-dbus dbus

# Cross-compilation toolchain (ARM64)
sudo apt-get install gcc-aarch64-linux-gnu
```

---

## Basic Functionality Testing

### 1. Build Test

```bash
# Enter the project directory
cd aml_bt_modern

# Show build options
make help

# Build (local test)
make modules

# Cross-compile (Amlogic)
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules

# Check build output (Kbuild generates a separate .ko for each .c)
ls -lh core/*.ko transport/*/*.ko platform/*.ko firmware/*.ko
```

**Verification criteria**:
- ✅ Build passes with 0 warnings
- ✅ Generates `core/aml_bt_{core,hci,data,dt,pm}.ko`, `transport/{usb,sdio,uart,pci}/*.ko`, `platform/*.ko`, `firmware/aml_bt_firmware.ko`

### 2. Module Loading Test

```bash
# Check dependency modules
lsmod | grep bluetooth

# Load dependency modules (core/hci/data/dt/pm/platform/firmware; mind the dependency order)
sudo insmod core/aml_bt_core.ko
sudo insmod platform/aml_bt_platform.ko
sudo insmod firmware/aml_bt_firmware.ko
sudo insmod core/aml_bt_hci.ko
sudo insmod core/aml_bt_data.ko
sudo insmod core/aml_bt_dt.ko
sudo insmod core/aml_bt_pm.ko

# Verify loading
lsmod | grep aml_bt

# Load the transport layer (choose one according to hardware)
sudo insmod transport/usb/aml_bt_usb.ko     # or sdio/uart/pci

dmesg | tail -50
hciconfig -a                                # Check the HCI device
```

**Verification criteria**:
- ✅ Modules load correctly
- ✅ dmesg shows initialization messages
- ✅ hciconfig lists the new HCI device

### 3. Device Detection Test

```bash
# Show all HCI devices
hciconfig

# Example expected output:
# hci0:   Type: Primary  Bus: USB     (W1/W1U SDIO combo should be Bus: UART)
#         BD Address: XX:XX:XX:XX:XX:XX  ACL MTU: 1021:4  SCO MTU: 96:6
#         UP RUNNING PSCAN ISCAN
#         RX bytes:12345 acl:0 sco:0 evt:245 ERR:0 DRP:0 TX bytes:4567 acl:0 cmd:245 ERR:0
#
# Also check firmware and transport debug messages in the log:
#   dmesg | grep -iE "firmware|RX ring offsets|BT PMU"
# Note: USB ring debug ("RX ring offsets") applies to USB only; W1 SDIO HCI goes over UART.
# W1 WiFi health logging can be enabled separately:
#   echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health

# Get detailed information
hciconfig hci0 version

# Example expected output:
# hci0:   Type: Primary  Bus: USB
#         BD Address: XX:XX:XX:XX:XX:XX
#         HCI Version: 5.0 (0x809)  HCI Revision: 0x2000
#         LMP Version: 5.0 (0x809)  LMP Subversion: 0x2000
#         Manufacturer: Amlogic
```

### 4. Power Management Test

```bash
# Check device status
hciconfig hci0

# Bring device down
sudo hciconfig hci0 down

# Verify down
hciconfig hci0
# Expected: DOWN state

# Bring device up
sudo hciconfig hci0 up

# Verify up
hciconfig hci0
# Expected: UP state
```

---

## Bluetooth Functionality Testing

### 1. Scanning Test

```bash
# Enable scan mode
sudo hciconfig hci0 piscan

# Scan for nearby Bluetooth devices
hcitool scan

# Example expected output:
# Scanning ...
#     XX:XX:XX:XX:XX:XX  Device Name 1
#     YY:YY:YY:YY:YY:YY  Device Name 2

# Get device information
hcitool info XX:XX:XX:XX:XX:XX
```

**Verification criteria**:
- ✅ Can scan nearby devices
- ✅ Displays device names and addresses
- ✅ Retrieves detailed device information

### 2. Pairing Test

```bash
# Prepare pairing (requires another device)
# Assume the device to pair with has address AA:BB:CC:DD:EE:FF

# Method 1: using hcitool
sudo hcitool cc AA:BB:CC:DD:EE:FF   # Create connection
sleep 1
sudo hcitool auth AA:BB:CC:DD:EE:FF # Authenticate

# Method 2: using bluetoothctl (modern approach)
bluetoothctl
  > scan on
  > pair AA:BB:CC:DD:EE:FF
  > connect AA:BB:CC:DD:EE:FF
  > exit

# Check pairing list
hcitool con
```

**Verification criteria**:
- ✅ Pairing succeeds
- ✅ Connection established
- ✅ ACL connection shown

### 3. Data Transfer Test

```bash
# Install rfcomm (RFCOMM virtual serial port)
sudo apt-get install rfcomm

# Bind the RFCOMM device
sudo rfcomm bind /dev/rfcomm0 AA:BB:CC:DD:EE:FF

# Verify the connection
ls -l /dev/rfcomm0

# Test data transfer
echo "Hello BT" > /dev/rfcomm0

# Disconnect
sudo rfcomm release /dev/rfcomm0
```

---

## Advanced Debugging

### 1. Kernel Log

```bash
# View kernel log in real time
sudo dmesg -w

# Filter Bluetooth driver logs
sudo dmesg -w | grep -i aml_bt

# Or query afterwards
dmesg | grep -i aml_bt | tail -50

# Clear the kernel log
sudo dmesg -c
```

### 2. Adjusting Log Level

```bash
# Set kernel log level (8 = DEBUG)
sudo su -
echo 8 > /proc/sys/kernel/printk

# Show errors only (3 = ERROR)
echo 3 > /proc/sys/kernel/printk

# Restore default
echo 4 > /proc/sys/kernel/printk
```

### 3. HCI Monitoring

```bash
# Monitor HCI events in real time
sudo hcitool cmd 0x03 0x0001 0x00 0x00 0x00

# Or use hcidump (deprecated, but still available on some systems)
# btmon is recommended now

sudo btmon -t &  # Monitor in background

# Run Bluetooth operations in another terminal
hcitool scan

# View monitoring output
kill %1
```

### 4. Statistics

```bash
# View driver statistics/configuration/debug level
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/config
cat /sys/kernel/debug/aml_btz/debug_level

# Example expected output:
# TX packets: 1234
# RX packets: 5678
# TX errors:  0
# RX errors:  0

# Set debug level
echo 2 > /sys/kernel/debug/aml_btz/debug_level
```

---

## W1 WiFi Testing

```bash
# Load modules (done automatically by modules-load.d/modprobe.d in CoreELEC)
sudo modprobe aml_sdio
sudo modprobe aml_w1_mac80211
iw dev
iw phy

# STA 2.4/5 GHz, HT/VHT80, WPA2-CCMP connection
sudo wpa_supplicant -i wlan0 -c wpa.conf -B
iw dev wlan0 link
ping -I wlan0 -c 10 <gateway>

# AP / P2P / monitor (requires corresponding wpa_supplicant/iw support)
sudo iw dev wlan0 interface add ap0 type __ap
# Hardware CAM verification: WPA2/WPA3, WEP40/WEP104, TKIP, PMF
# Sustained transfer stability: SFTP 512 MB/2 GB + concurrent scanning; the link should not show BEACON-LOSS
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg | grep -E 'aml_w1.*(health|rx parse reset)'
```

**Verification criteria**:
- ✅ `iw dev` shows `wlan0`, and 2.4/5 GHz scanning works;
- ✅ STA/AP/P2P/monitor can establish connections with 0% ping loss;
- ✅ Hardware CAM install/clear logs are normal, and `keymiss/mic/icv` error counters are 0;
- ✅ Large-file sustained transfers do not stall, and TX inflight and firmware completion counters in `w1_health` keep advancing.

---

## Performance Testing

### 1. Throughput Test

```bash
# Use iperf over Bluetooth (if supported)
# Or use a custom test script

# Simple test: send a large amount of data
timeout 10 dd if=/dev/zero | xxd > /tmp/test_data.bin
wc -c /tmp/test_data.bin  # Record the size

# Compute throughput = size / time
```

### 2. Latency Test

```bash
# Use hcitool to measure round-trip time
time hcitool cc AA:BB:CC:DD:EE:FF

# Repeat multiple times and average
for i in {1..10}; do
    echo "Test $i:"
    time hcitool cc AA:BB:CC:DD:EE:FF
    sleep 1
done
```

### 3. Memory Usage

```bash
# Check driver memory usage
ps aux | grep aml_bt

# Or query via /proc
cat /proc/meminfo

# Compare before and after loading
```

---

## Stress Testing

### 1. Long-Running Test

```bash
#!/bin/bash
# Script: stress_test.sh

echo "Starting 24-hour stress test..."
start_time=$(date +%s)

for i in {1..1440}; do  # 1440 minutes = 24 hours
    echo "[$i/1440] Testing..."
    
    # Scan
    hcitool scan --flush > /dev/null
    
    # Check device status
    hciconfig hci0 > /dev/null
    
    # Log statistics
    echo "$(date): Status OK" >> stress_test.log
    
    sleep 60  # Test once per minute
done

end_time=$(date +%s)
duration=$((end_time - start_time))
echo "Test completed in $duration seconds"
```

### 2. Connect/Disconnect Loop Test

```bash
#!/bin/bash
# Script: connect_test.sh

TARGET_ADDR="AA:BB:CC:DD:EE:FF"
NUM_CYCLES=100

for i in $(seq 1 $NUM_CYCLES); do
    echo "[$i/$NUM_CYCLES] Connect/Disconnect cycle"
    
    # Create connection
    hcitool cc $TARGET_ADDR
    sleep 2
    
    # Disconnect
    hcitool dc $(hcitool con | grep $TARGET_ADDR | awk '{print $3}')
    sleep 1
done
```

### 3. Interrupt Recovery Test

```bash
# Simulate an interrupt anomaly
# (requires hardware support or driver code modification)

# Verify recovery
# 1. Trigger the anomaly
# 2. Observe driver behavior
# 3. Check whether the device recovers
# 4. Verify data connections

dmesg | grep -i "error\|recover"
```

---

## Automated Test Scripts

### test_basic.sh

```bash
#!/bin/bash
set -e

echo "=== AML Bluetooth Driver - Basic Test ==="

# Check compilation
echo "1. Checking compilation..."
make modules > /dev/null 2>&1
echo "   ✓ Compiled"

# Check module size
size=$(ls -lh core/aml_bt_core.ko | awk '{print $5}')
echo "   ✓ Module size: $size"

# Load modules
echo "2. Loading modules..."
sudo insmod core/aml_bt_core.ko
sudo insmod transport/usb/aml_bt_usb.ko
sleep 1
echo "   ✓ Loaded"

# Check devices
echo "3. Checking devices..."
hciconfig -a | head -5
echo "   ✓ Device detected"

# Unload modules
echo "4. Unloading modules..."
sudo rmmod aml_bt_usb
sudo rmmod aml_bt_core
sleep 1
echo "   ✓ Unloaded"

echo "=== All tests passed ==="
```

---

## Common Test Issues

### Q: Module loading fails

**Symptom**: `insmod: ERROR: could not insert module`

**Solution**:
```bash
# 1. Check dependencies
lsmod | grep bluetooth

# 2. View error messages
dmesg | tail -20

# 3. Rebuild
make clean modules
```

### Q: Device does not appear in hciconfig

**Symptom**: No new device in hciconfig after loading

**Solution**:
```bash
# 1. Check kernel log
dmesg | grep -i "hci\|aml"

# 2. Verify HCI registration
cat /sys/kernel/debug/

# 3. Reload the driver
sudo rmmod aml_bt*
sleep 1
sudo insmod core/aml_bt_core.ko
```

### Q: Frequent disconnects

**Symptom**: Bluetooth device frequently disconnects

**Solution**:
```bash
# 1. Check interrupts
cat /proc/interrupts | grep aml

# 2. Check error counters
dmesg | grep -i error

# 3. Enable debugging
echo 2 > /sys/kernel/debug/aml_btz/debug_level

# 4. View detailed logs
sudo dmesg -w | grep -i aml
```

---

## Test Checklist

```
Basic functionality:
  ☐ Build passes (0 warnings)
  ☐ Modules load successfully
  ☐ hciconfig shows the device
  ☐ Device up/down works normally
  
Bluetooth functionality:
  ☐ Can scan devices
  ☐ Can pair devices
  ☐ Can establish connections
  ☐ Can transfer data
  
Stability:
  ☐ 72-hour uninterrupted operation
  ☐ 1000+ connect/disconnect cycles
  ☐ Cold/warm reboot recovery
  ☐ Sleep/wakeup cycles
  
Performance:
  ☐ Throughput >= 10Mbps
  ☐ Latency < 1ms
  ☐ Memory usage < 5MB
  ☐ CPU usage < 2% (idle)
```

---

**Last updated**: 2026-12-20

