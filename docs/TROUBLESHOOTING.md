# AML Bluetooth Driver - 故障排查

## 常见编译问题

### 编译错误: hci_core.h not found

**症状**:
```
error: hci_core.h: 没有那个文件或目录
```

**原因**: 内核源代码或蓝牙头文件未安装

**解决方案**:
```bash
# 1. 安装内核头文件 (本地编译)
sudo apt-get install linux-headers-$(uname -r)

# 2. 检查头文件位置
ls /usr/src/linux-headers-*/include/net/bluetooth/

# 3. 交叉编译时，使用正确的KERNEL_SRC
make KERNEL_SRC=/path/to/linux-amlogic ARCH=arm64
```

### 编译错误: undefined reference to ...

**症状**:
```
undefined reference to `hci_recv_frame'
```

**原因**: 蓝牙模块未正确链接

**解决方案**:
```bash
# 1. 检查Kbuild配置
cat Kbuild

# 2. 确保CONFIG_BLUETOOTH=m
zcat /proc/config.gz | grep BLUETOOTH

# 3. 重新编译
make clean
make modules
```

### 编译警告: 变量未使用

**症状**:
```
warning: unused variable 'dev' [-Wunused-variable]
```

**原因**: 代码中有未使用的变量

**解决方案**:
```bash
# 方法1: 使用__maybe_unused属性
int var __maybe_unused;

# 方法2: 移除变量 (如果确实不需要)

# 方法3: 检查是否为调试代码
#ifdef DEBUG_MODE
    int debug_var;
#endif
```

---

## 常见加载问题

### 模块加载失败: Operation not permitted

**症状**:
```
insmod: ERROR: could not insert module: Operation not permitted
```

**原因**: 权限不足或安全模块阻止

**解决方案**:
```bash
# 1. 使用sudo
sudo insmod core/aml_bt_core.ko

# 2. 禁用Secure Boot (如需要)
# BIOS中禁用Secure Boot

# 3. 检查SELinux状态
getenforce

# 如果为Enforcing，改为Permissive
sudo setenforce 0
```

### 模块加载失败: Invalid module format

**症状**:
```
insmod: ERROR: could not insert module: Invalid module format
```

**原因**: 模块与内核版本不匹配

**解决方案**:
```bash
# 1. 检查内核版本
uname -r

# 2. 重新编译
make KERNEL_SRC=/lib/modules/$(uname -r)/build modules

# 3. 对于交叉编译，检查架构
file core/aml_bt_core.ko

# 预期输出应为 ELF 64-bit (对于ARM64)
```

### 模块加载失败: Unknown symbol in module

**症状**:
```
insmod: ERROR: unknown symbol in module, or unknown parameter
```

**原因**: 依赖模块未加载

**解决方案**:
```bash
# 1. 加载蓝牙基础模块
sudo modprobe bluetooth

# 2. 加载USB支持 (如果使用USB传输)
sudo modprobe usbcore usb_common

# 3. 检查已加载模块
lsmod | grep bluetooth
```

---

## 常见运行时问题

### HCI设备不显示

**症状**: 加载模块后，`hciconfig`无新设备

**排查步骤**:

```bash
# 1. 检查内核日志
dmesg | tail -50 | grep -i "aml_bt\|hci\|bluetooth"

# 2. 验证模块已加载
lsmod | grep aml_bt

# 3. 检查设备是否注册
grep . /sys/class/bluetooth/*/name 2>/dev/null

# 4. 检查HCI接口
ls -la /dev/rfcomm*
```

**常见原因和解决方案**:

| 症状 | 原因 | 解决方案 |
|------|------|---------|
| `probe failed` | 硬件不可用 | 检查USB连接/SDIO卡 |
| `hci_register failed` | HCI子系统错误 | 重新加载蓝牙模块 |
| `IRQ not found` | 中断配置错误 | 检查设备树或硬件配置 |

### HCI收到乱码事件 (unknown link type / unexpected HCI Event 00000000)

**症状**: dmesg 持续输出如下内容，蓝牙不可用：

```
Bluetooth: unknown link type 252
Bluetooth: hci0: Received unexpected HCI Event 00000000
```

**原因**: SDIO 传输层对固件环形缓冲区 (type/event/data ring) 的指针语义理解错误。
Amlogic 固件在环形缓冲区指针寄存器中存放的是**环内偏移量** (0..size-1)，
而不是 BT SRAM 绝对地址。旧实现把绝对地址 (如 0x93b29c) 当作读指针，
导致 ring_diff 下溢、类型环解析错位，把 SRAM 中的垃圾数据当成 HCI 包送进协议栈。

**修复**: (已在 transport/sdio/aml_bt_sdio.c 中修正)

- `rx_type_r / rx_event_r / rx_data_r` 全部使用环内偏移，初始为 0
- 固件启动后按厂商流程把所有 ring 指针寄存器复位为 0，并初始化 TX 队列描述符
- 命令 FIFO 写入位置与写指针同样按偏移量计算 (`cmd_fifo_base + off`)
- poll 工作缓冲区改为堆分配，避免 ~8.8KB 内核栈占用

**验证方法**: 驱动 open 时会打印一次 ring 指针偏移量：

```
aml_bt: RX ring offsets: type r=0 w=..., event r=0 w=..., data r=0 w=...
```

若 `w` 值为很小的偏移量 (0..size-1)，说明固件指针语义正确。

### W1 模块 hci0 DOWN / BD Address 00:00:00:00:00:00 (HCI 实际走 UART)

**症状**: 模块探测成功但蓝牙不可用：

```
aml_bt: Probing SDIO device: 8888:8888
hciconfig -a
hci0:   Type: Primary  Bus: SDIO
        BD Address: 00:00:00:00:00:00  ACL MTU: 0:0  SCO MTU: 0:0
        DOWN
```

**原因**: Amlogic W1 (SDIO ID `0x8888:0x8888`) 组合模块的蓝牙 HCI
**不走 SDIO**。SDIO 接口（func1/func2/cmd52 + func5 寄存器窗口）只用于
BT PMU 上电、时钟/复位控制和固件下载，HCI 数据与控制走的是主板 UART
(`/dev/ttyS1`，H4 帧格式，初速 115200 后升到 4M)。
厂商 `aml_hciattach` 也印证了这一点：`aml_init()` 里忽略命令行设备名，
固定打开 `/dev/ttyS1` 并设置 `N_HCI` + `HCI_UART_H4`。

**修复**: 新增 `transport/uart/aml_bt_uart.c` (内核态 UART HCI 传输)，
`transport/sdio/aml_bt_sdio.c` 对 W1 只做 SDIO 侧的 PMU 上电，随后调用
`aml_bt_uart_start()`：

1. SDIO 侧 (func5 驱动)：移植厂商 `config_bt_pmu_reg(BT_PWR_ON)` 序列
   (RG_BT_PMU_A12/A14/A15/A17/A18/A20/A22 + func1 cmd52 `0x231` host_req)，
   等待 PMU FSM 进入 `PMU_ACT_MODE (0x6)`，失败时以 1s 间隔重试
   (WiFi 固件未唤醒时 PMU 无响应)。
2. UART 侧：`tty_kopen_exclusive("ttyS1")` + 自定义 line discipline (num 28)，
   按厂商 TCI 协议下载 `aml/w1_bt_fw_uart.bin` (ICCM/DCCM)，配置 RF 参数、
   启动 BT CPU、写入 BD_ADDR (`0xFC1A`)，之后注册标准 H4 `hci_dev`
   (Bus: UART)。

**验证方法**: dmesg 应依次出现

```
aml_bt: W1: BT PMU active (A15=0x...)
aml_bt: UART firmware aml/w1_bt_fw_uart.bin: iccm=... dccm=... size=...
aml_bt: W1: UART ttyS1 opened for HCI
aml_bt: W1: UART HCI firmware initialized
aml_bt: W1: Registered UART HCI device: hci0
```

随后 `hciconfig hci0` 应显示 `Bus: UART`、非零 BD Address，且可以 `hciconfig hci0 up`。

**注意**: 不能再让用户态 `hciattach`/`btattach` 占用 `/dev/ttyS1`，
否则 `tty_kopen_exclusive()` 会返回 `-EBUSY`。

### 蓝牙设备无法扫描

**症状**: hciconfig正常，但hcitool scan返回空

**排查步骤**:

```bash
# 1. 确保设备已打开
sudo hciconfig hci0 up

# 2. 启用扫描模式
sudo hciconfig hci0 piscan

# 3. 验证蓝牙是否工作
hciconfig hci0
# 预期: UP RUNNING 状态

# 4. 查看详细日志
dmesg | tail -30 | grep -i "scan\|state"

# 5. 尝试指定超时
hcitool scan --flush --length=10
```

**如果仍无结果**:

```bash
# 1. 检查射频功率
sudo hcitool hci0 tx_power

# 2. 重置设备
sudo hciconfig hci0 down
sleep 2
sudo hciconfig hci0 up

# 3. 更新固件 (如需要)
# 见固件管理部分
```

### 频繁断连

**症状**: 连接建立后不久自动断开

**排查步骤**:

```bash
# 1. 检查错误计数
dmesg | tail -50 | grep -i "error\|disconnect"

# 2. 监控中断
watch -n 1 'cat /proc/interrupts | grep aml'

# 3. 检查URB状态 (USB)
dmesg | grep -i "urb.*error"

# 4. 启用调试日志
echo 3 > /sys/kernel/debug/aml_btz/debug_level
dmesg -w | grep -i aml_bt
```

**常见原因**:

| 原因 | 症状 | 解决方案 |
|------|------|---------|
| 信号干扰 | 间歇性断连 | 远离干扰源 |
| 中断配置错误 | 频繁中断丢失 | 检查IRQ配置 |
| 功耗管理问题 | 睡眠中断连 | 禁用睡眠或检查PM配置 |
| 固件问题 | 特定操作时断连 | 更新固件版本 |
| 缓冲区溢出 | 高速率下断连 | 增加缓冲区或优化流量控制 |

### 内存泄漏

**症状**: RSS内存持续增长

**排查步骤**:

```bash
# 1. 启用内核内存泄漏检测
echo "scan" > /proc/sys/kernel/debug/kmemleak

# 等待一段时间 (> 1小时)

# 2. 读取结果
cat /proc/sys/kernel/debug/kmemleak

# 预期: 无泄漏则输出为空

# 3. 如有泄漏，查看详细信息
echo "dump" > /proc/sys/kernel/debug/kmemleak
```

**常见泄漏来源**:

```
1. URB分配未释放
   修复: 检查取消URB逻辑

2. 命令缓冲区
   修复: 确保所有错误路径释放skb

3. 平台资源
   修复: 使用devm_* API
```

---

## 固件问题

### 固件加载失败

**症状**:
```
aml_bt: Failed to load firmware
```

**排查步骤**:

```bash
# 1. 检查固件文件
ls -la firmware/

# 2. 验证固件路径配置
cat core/aml_bt_core.c | grep -i "firmware"

# 3. 检查文件权限
ls -l firmware/*.bin

# 4. 查看内核日志
dmesg | grep -i "firmware"
```

**常见原因和解决方案**:

| 原因 | 症状 | 解决方案 |
|------|------|---------|
| 文件不存在 | `no such file` | 检查固件文件位置 |
| 权限不足 | `permission denied` | `chmod 644 fw.bin` |
| 路径错误 | `file not found` | 检查REQUEST_FIRMWARE路径 |
| 文件损坏 | `crc error` | 重新下载固件 |

### 固件版本不匹配

**症状**:
```
Firmware version mismatch: expected 0x1234, got 0x5678
```

**解决方案**:

```bash
# 1. 检查当前固件版本
hcitool cmd 0x04 0x0001
# 返回版本信息

# 2. 确认预期版本
grep -r "0x1234" core/

# 3. 更新固件
# 下载正确版本到 firmware/ 目录
cp /path/to/correct_fw.bin firmware/

# 4. 重新加载驱动
sudo rmmod aml_bt_*
sleep 1
sudo insmod core/aml_bt_core.ko
```

---

## 性能问题

### 低吞吐量

**症状**: 数据传输速度远低于预期

**排查步骤**:

```bash
# 1. 测试吞吐量
# 使用iperf或自定义脚本

# 2. 监控CPU占用
top -b -n 1 | grep aml

# 3. 检查中断频率
watch -n 1 'cat /proc/interrupts | grep aml'

# 4. 检查缓冲区使用
cat /sys/kernel/debug/aml_btz/stats | grep buffer
```

**优化建议**:

```
1. 增加URB池大小
   编辑: transport/usb/aml_bt_usb.c
   改变: #define URB_POOL_SIZE 4 → 8

2. 调整缓冲区大小
   编辑: core/aml_bt_core.c
   改变: #define RX_BUF_SIZE 4096 → 8192

3. 禁用功耗管理 (测试用)
   加载: insmod core/aml_bt_core.ko disable_pm=1
```

### 高延迟

**症状**: 命令响应延迟 > 100ms

**排查步骤**:

```bash
# 1. 测试延迟
time hcitool cc <ADDR>  # 重复10次

# 2. 检查命令队列
cat /sys/kernel/debug/aml_btz/cmd_queue

# 3. 监控中断处理时间
dmesg | grep "irq_time:"

# 4. 检查是否有优先级反转
ps aux | grep -E "irq|kthread"
```

**优化建议**:

```
1. 使用实时优先级
   修改: 中断处理线程为实时优先级

2. 减少中断禁用时间
   检查: 中断处理函数执行时间

3. 使用优先级队列
   检查: 命令队列是否为FIFO
```

---

## 高级调试技巧

### 使用ftrace追踪

```bash
# 启用函数追踪
echo 'aml_bt*' > /sys/kernel/debug/tracing/set_ftrace_filter
echo 1 > /sys/kernel/debug/tracing/tracing_on

# 执行操作
hciconfig hci0 up

# 查看追踪结果
cat /sys/kernel/debug/tracing/trace | tail -100

# 关闭追踪
echo 0 > /sys/kernel/debug/tracing/tracing_on
```

### 使用kprobes动态追踪

```bash
# 在函数入口添加probe
echo 'p:aml_bt_send aml_bt_send' > /sys/kernel/debug/tracing/kprobe_events

# 启用
echo 1 > /sys/kernel/debug/tracing/events/kprobes/aml_bt_send/enable

# 查看事件
cat /sys/kernel/debug/tracing/trace_pipe
```

### 使用printk添加调试

```c
// 在源代码中添加
pr_debug("aml_bt: Entering function %s\n", __func__);
pr_info("aml_bt: Device state: %d\n", dev->state);
pr_err("aml_bt: Error occurred: %d\n", err);

// 启用调试输出
echo 'module aml_bt +p' > /proc/dynamic_debug/control

// 查看输出
dmesg | grep aml_bt
```

---

## 获取帮助

### 信息收集命令

```bash
#!/bin/bash
# 收集诊断信息

echo "=== System Info ===" > diagnostic.log
uname -a >> diagnostic.log

echo -e "\n=== Kernel Logs ===" >> diagnostic.log
dmesg >> diagnostic.log

echo -e "\n=== Loaded Modules ===" >> diagnostic.log
lsmod >> diagnostic.log

echo -e "\n=== HCI Devices ===" >> diagnostic.log
hciconfig -a >> diagnostic.log

echo -e "\n=== Interrupts ===" >> diagnostic.log
cat /proc/interrupts >> diagnostic.log

echo -e "\n=== Bluetooth Config ===" >> diagnostic.log
zcat /proc/config.gz | grep BLUETOOTH >> diagnostic.log

echo "Diagnostic info saved to diagnostic.log"
```

### 报告问题时包含的信息

```
1. 系统信息
   - Linux内核版本
   - CPU架构
   - 发行版本

2. 硬件信息
   - 蓝牙设备型号
   - 连接方式 (USB/SDIO)
   - 固件版本

3. 错误信息
   - 完整错误消息
   - dmesg输出 (最后100行)
   - 步骤重现错误

4. 诊断数据
   - diagnostic.log
   - hciconfig输出
   - 中断列表
```

---

**最后更新**: 2026-12-11

