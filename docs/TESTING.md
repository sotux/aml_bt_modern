# AML Bluetooth Driver - 测试指南

## 测试环境设置

### 硬件要求

```
1. ARM64开发板 (Amlogic W1/W1U/W2/W2L 组合芯片)
   - 推荐: CoreELEC
   - 或: Android电视盒
   - 蓝牙模块: USB / SDIO / PCIe；W1/W1U SDIO 的 HCI 走 UART(ttyS1)

2. 主机开发机
   - 操作系统: Linux (Debian/Ubuntu)
   - 交叉编译工具链
   - BlueZ工具集
```

### 软件依赖

```bash
# 安装构建工具
sudo apt-get install build-essential linux-headers-$(uname -r)

# 安装蓝牙工具
sudo apt-get install bluez bluez-utils

# 安装测试工具
sudo apt-get install python3-dbus dbus

# 交叉编译工具 (ARM64)
sudo apt-get install gcc-aarch64-linux-gnu
```

---

## 基础功能测试

### 1. 编译测试

```bash
# 进入项目目录
cd aml_bt_modern

# 显示编译选项
make help

# 编译 (本地测试)
make modules

# 交叉编译 (Amlogic)
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules

# 检查编译结果（Kbuild 为每个 .c 生成独立 .ko）
ls -lh core/*.ko transport/*/*.ko platform/*.ko firmware/*.ko
```

**验证标准**:
- ✅ 编译通过，0 警告
- ✅ 生成 `core/aml_bt_{core,hci,data,dt,pm}.ko`、`transport/{usb,sdio,uart,pci}/*.ko`、`platform/*.ko`、`firmware/aml_bt_firmware.ko`

### 2. 模块加载测试

```bash
# 检查依赖模块
lsmod | grep bluetooth

# 加载依赖模块（core/hci/data/dt/pm/platform/firmware，注意依赖顺序）
sudo insmod core/aml_bt_core.ko
sudo insmod platform/aml_bt_platform.ko
sudo insmod firmware/aml_bt_firmware.ko
sudo insmod core/aml_bt_hci.ko
sudo insmod core/aml_bt_data.ko
sudo insmod core/aml_bt_dt.ko
sudo insmod core/aml_bt_pm.ko

# 验证加载
lsmod | grep aml_bt

# 加载传输层（按硬件选择其一）
sudo insmod transport/usb/aml_bt_usb.ko     # 或 sdio/uart/pci

dmesg | tail -50
hciconfig -a                                # 检查 HCI 设备
```

**验证标准**:
- ✅ 模块正确加载
- ✅ dmesg显示初始化信息
- ✅ hciconfig列出新的HCI设备

### 3. 设备检测测试

```bash
# 显示所有HCI设备
hciconfig

# 预期输出示例:
# hci0:   Type: Primary  Bus: USB     （W1/W1U SDIO 组合应为 Bus: UART）
#         BD Address: XX:XX:XX:XX:XX:XX  ACL MTU: 1021:4  SCO MTU: 96:6
#         UP RUNNING PSCAN ISCAN
#         RX bytes:12345 acl:0 sco:0 evt:245 ERR:0 DRP:0 TX bytes:4567 acl:0 cmd:245 ERR:0
#
# 同时检查日志中的固件与传输调试信息：
#   dmesg | grep -iE "firmware|RX ring offsets|BT PMU"
# 注意：USB ring 调试（RX ring offsets）只适用于 USB；W1 SDIO 的 HCI 走 UART。
# W1 WiFi 健康日志可另开：
#   echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health

# 获取详细信息
hciconfig hci0 version

# 预期输出示例:
# hci0:   Type: Primary  Bus: USB
#         BD Address: XX:XX:XX:XX:XX:XX
#         HCI Version: 5.0 (0x809)  HCI Revision: 0x2000
#         LMP Version: 5.0 (0x809)  LMP Subversion: 0x2000
#         Manufacturer: Amlogic
```

### 4. 电源管理测试

```bash
# 检查设备状态
hciconfig hci0

# 关闭设备
sudo hciconfig hci0 down

# 验证关闭
hciconfig hci0
# 预期: DOWN状态

# 打开设备
sudo hciconfig hci0 up

# 验证打开
hciconfig hci0
# 预期: UP状态
```

---

## 蓝牙功能测试

### 1. 扫描测试

```bash
# 启用扫描模式
sudo hciconfig hci0 piscan

# 扫描周围蓝牙设备
hcitool scan

# 预期输出示例:
# Scanning ...
#     XX:XX:XX:XX:XX:XX  Device Name 1
#     YY:YY:YY:YY:YY:YY  Device Name 2

# 获取设备信息
hcitool info XX:XX:XX:XX:XX:XX
```

**验证标准**:
- ✅ 能扫描到周围设备
- ✅ 显示设备名称和地址
- ✅ 获取设备详细信息

### 2. 配对测试

```bash
# 准备配对 (需要另一个设备)
# 假设要配对的设备地址为 AA:BB:CC:DD:EE:FF

# 方法1: 使用hcitool
sudo hcitool cc AA:BB:CC:DD:EE:FF   # 创建连接
sleep 1
sudo hcitool auth AA:BB:CC:DD:EE:FF # 认证

# 方法2: 使用bluetoothctl (现代方式)
bluetoothctl
  > scan on
  > pair AA:BB:CC:DD:EE:FF
  > connect AA:BB:CC:DD:EE:FF
  > exit

# 检查配对列表
hcitool con
```

**验证标准**:
- ✅ 配对成功
- ✅ 连接建立
- ✅ ACL连接显示

### 3. 数据传输测试

```bash
# 安装rfcomm (RFCOMM虚拟串口)
sudo apt-get install rfcomm

# 连接RFCOMM设备
sudo rfcomm bind /dev/rfcomm0 AA:BB:CC:DD:EE:FF

# 验证连接
ls -l /dev/rfcomm0

# 测试数据传输
echo "Hello BT" > /dev/rfcomm0

# 断开连接
sudo rfcomm release /dev/rfcomm0
```

---

## 高级调试

### 1. 内核日志

```bash
# 实时查看内核日志
sudo dmesg -w

# 过滤蓝牙驱动日志
sudo dmesg -w | grep -i aml_bt

# 或者后查询
dmesg | grep -i aml_bt | tail -50

# 清空内核日志
sudo dmesg -c
```

### 2. 调整日志级别

```bash
# 设置内核日志级别 (8 = DEBUG)
sudo su -
echo 8 > /proc/sys/kernel/printk

# 只显示错误 (3 = ERROR)
echo 3 > /proc/sys/kernel/printk

# 恢复默认
echo 4 > /proc/sys/kernel/printk
```

### 3. HCI监视

```bash
# 实时监控HCI事件
sudo hcitool cmd 0x03 0x0001 0x00 0x00 0x00

# 或使用hcidump (已弃用，但某些系统仍可用)
# 现在推荐使用 btmon

sudo btmon -t &  # 后台监视

# 在另一终端执行蓝牙操作
hcitool scan

# 查看监视输出
kill %1
```

### 4. 统计信息

```bash
# 查看驱动统计/配置/调试级别
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/config
cat /sys/kernel/debug/aml_btz/debug_level

# 预期输出示例:
# TX packets: 1234
# RX packets: 5678
# TX errors:  0
# RX errors:  0

# 设置调试级别
echo 2 > /sys/kernel/debug/aml_btz/debug_level
```

---

## W1 WiFi 测试

```bash
# 加载模块（CoreELEC 中由 modules-load.d/modprobe.d 自动完成）
sudo modprobe aml_sdio
sudo modprobe aml_w1_mac80211
iw dev
iw phy

# STA 2.4/5 GHz、HT/VHT80、WPA2-CCMP 连接
sudo wpa_supplicant -i wlan0 -c wpa.conf -B
iw dev wlan0 link
ping -I wlan0 -c 10 <gateway>

# AP / P2P / monitor（需对应 wpa_supplicant/iw 支持）
sudo iw dev wlan0 interface add ap0 type __ap
# 硬件 CAM 验证：WPA2/WPA3、WEP40/WEP104、TKIP、PMF
# 持续传输稳定性：SFTP 512 MB/2 GB + 并发扫描，链路不应出现 BEACON-LOSS
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg | grep -E 'aml_w1.*(health|rx parse reset)'
```

**验证标准**:
- ✅ `iw dev` 出现 `wlan0`，2.4/5 GHz 扫描正常；
- ✅ STA/AP/P2P/monitor 可建立连接，ping 0% 丢包；
- ✅ 硬件 CAM 安装/清除日志正常，`keymiss/mic/icv` 错误计数为 0；
- ✅ 大文件持续传输不卡死，`w1_health` 中 TX inflight 与固件完成计数持续推进。

---

## 性能测试

### 1. 吞吐量测试

```bash
# 使用iperf via蓝牙 (需要支持)
# 或使用自定义脚本测试

# 简单测试: 发送大量数据
timeout 10 dd if=/dev/zero | xxd > /tmp/test_data.bin
wc -c /tmp/test_data.bin  # 记录大小

# 计算吞吐量 = 大小 / 时间
```

### 2. 延迟测试

```bash
# 使用hcitool测试往返时间
time hcitool cc AA:BB:CC:DD:EE:FF

# 多次测试求平均值
for i in {1..10}; do
    echo "Test $i:"
    time hcitool cc AA:BB:CC:DD:EE:FF
    sleep 1
done
```

### 3. 内存使用

```bash
# 查看驱动内存占用
ps aux | grep aml_bt

# 或使用/proc查询
cat /proc/meminfo

# 加载前后对比
```

---

## 压力测试

### 1. 长时间运行测试

```bash
#!/bin/bash
# 脚本: stress_test.sh

echo "Starting 24-hour stress test..."
start_time=$(date +%s)

for i in {1..1440}; do  # 1440 minutes = 24 hours
    echo "[$i/1440] Testing..."
    
    # 扫描
    hcitool scan --flush > /dev/null
    
    # 检查设备状态
    hciconfig hci0 > /dev/null
    
    # 记录统计
    echo "$(date): Status OK" >> stress_test.log
    
    sleep 60  # 每分钟测试一次
done

end_time=$(date +%s)
duration=$((end_time - start_time))
echo "Test completed in $duration seconds"
```

### 2. 连接/断开循环测试

```bash
#!/bin/bash
# 脚本: connect_test.sh

TARGET_ADDR="AA:BB:CC:DD:EE:FF"
NUM_CYCLES=100

for i in $(seq 1 $NUM_CYCLES); do
    echo "[$i/$NUM_CYCLES] Connect/Disconnect cycle"
    
    # 创建连接
    hcitool cc $TARGET_ADDR
    sleep 2
    
    # 断开连接
    hcitool dc $(hcitool con | grep $TARGET_ADDR | awk '{print $3}')
    sleep 1
done
```

### 3. 中断恢复测试

```bash
# 模拟中断异常
# (需要硬件支持或修改驱动代码)

# 验证恢复
# 1. 触发异常
# 2. 观察驱动行为
# 3. 检查设备是否恢复
# 4. 验证数据连接

dmesg | grep -i "error\|recover"
```

---

## 自动化测试脚本

### test_basic.sh

```bash
#!/bin/bash
set -e

echo "=== AML Bluetooth Driver - Basic Test ==="

# 检查编译
echo "1. Checking compilation..."
make modules > /dev/null 2>&1
echo "   ✓ Compiled"

# 检查模块大小
size=$(ls -lh core/aml_bt_core.ko | awk '{print $5}')
echo "   ✓ Module size: $size"

# 加载模块
echo "2. Loading modules..."
sudo insmod core/aml_bt_core.ko
sudo insmod transport/usb/aml_bt_usb.ko
sleep 1
echo "   ✓ Loaded"

# 检查设备
echo "3. Checking devices..."
hciconfig -a | head -5
echo "   ✓ Device detected"

# 卸载模块
echo "4. Unloading modules..."
sudo rmmod aml_bt_usb
sudo rmmod aml_bt_core
sleep 1
echo "   ✓ Unloaded"

echo "=== All tests passed ==="
```

---

## 常见测试问题

### Q: 模块加载失败

**症状**: `insmod: ERROR: could not insert module`

**解决方案**:
```bash
# 1. 检查依赖
lsmod | grep bluetooth

# 2. 查看错误信息
dmesg | tail -20

# 3. 重新编译
make clean modules
```

### Q: 设备不显示在hciconfig中

**症状**: 加载后hciconfig无新设备

**解决方案**:
```bash
# 1. 检查内核日志
dmesg | grep -i "hci\|aml"

# 2. 验证HCI注册
cat /sys/kernel/debug/

# 3. 重新加载驱动
sudo rmmod aml_bt*
sleep 1
sudo insmod core/aml_bt_core.ko
```

### Q: 频繁断连

**症状**: 蓝牙设备经常断开

**解决方案**:
```bash
# 1. 检查中断
cat /proc/interrupts | grep aml

# 2. 检查错误计数
dmesg | grep -i error

# 3. 启用调试
echo 2 > /sys/kernel/debug/aml_btz/debug_level

# 4. 查看详细日志
sudo dmesg -w | grep -i aml
```

---

## 测试检查清单

```
基础功能:
  ☐ 编译通过 (0 warnings)
  ☐ 模块加载成功
  ☐ hciconfig显示设备
  ☐ 设备上/下电正常
  
蓝牙功能:
  ☐ 能扫描到设备
  ☐ 能配对设备
  ☐ 能建立连接
  ☐ 能传输数据
  
稳定性:
  ☐ 72小时无间断运行
  ☐ 1000+次连接/断开
  ☐ 冷/热重启恢复
  ☐ 睡眠/唤醒循环
  
性能:
  ☐ 吞吐量 >= 10Mbps
  ☐ 延迟 < 1ms
  ☐ 内存占用 < 5MB
  ☐ CPU占用 < 2% (idle)
```

---

**最后更新**: 2026-12-20

