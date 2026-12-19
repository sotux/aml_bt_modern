# AML Bluetooth / W1 WiFi Driver - 故障排查

> 更新日期：2026-12-20

## 常见编译问题

### 编译错误: hci_core.h not found

**症状**:
```
error: hci_core.h: 没有那个文件或目录
```

**原因**: 内核源代码或蓝牙头文件未安装。

**解决方案**:
```bash
# 1. 本地编译时安装内核头文件
sudo apt-get install linux-headers-$(uname -r)

# 2. 检查头文件位置
ls /usr/src/linux-headers-*/include/net/bluetooth/

# 3. 交叉编译时指定正确 KERNEL_SRC
make KERNEL_SRC=/path/to/linux-amlogic ARCH=arm64
```

### 编译错误: undefined reference to ...

**症状**:
```
undefined reference to `hci_recv_frame'
```

**原因**: 蓝牙内核模块未启用或构建配置错误。

**解决方案**:
```bash
# 1. 检查 Kbuild 配置
cat Kbuild

# 2. 确保 CONFIG_BLUETOOTH=m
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

**解决方案**: 使用 `__maybe_unused` 属性、移除确实无用的变量，或检查是否为遗留调试代码。

---

## 常见加载问题

### 模块加载失败: Operation not permitted

**原因**: 权限不足或安全模块阻止。

**解决方案**:
```bash
sudo insmod core/aml_bt_core.ko

# 检查 SELinux（如有）
getenforce
```

### 模块加载失败: Invalid module format

**原因**: 模块与当前运行内核版本不匹配。

**解决方案**:
```bash
uname -r
make KERNEL_SRC=/lib/modules/$(uname -r)/build modules
file core/aml_bt_core.ko
# ARM64 应为 ELF 64-bit LSB relocatable, ARM aarch64
```

### 模块加载失败: Unknown symbol in module

**原因**: 依赖模块未加载，或模块符号导出/版本不匹配。

**解决方案**:
```bash
sudo modprobe bluetooth

# 蓝牙依赖模块（实际模块列表见 Kbuild）
sudo modprobe aml_bt_core aml_bt_platform aml_bt_firmware aml_bt_hci aml_bt_data aml_bt_dt aml_bt_pm
sudo modprobe aml_bt_sdio        # 或 aml_bt_usb / aml_bt_uart / aml_bt_pcie

lsmod | grep -E 'aml_bt|aml_w1|aml_sdio|bluetooth'
```

W1 WiFi 使用共享 `aml_sdio` 模块：
```bash
sudo modprobe wifi_dummy
sudo modprobe aml_sdio
sudo modprobe aml_w1_mac80211
```

### 模块加载失败: unsupported RELA relocation: 312

**原因**: 模块中直接引用弱数据符号可能产生 5.15 arm64 模块加载器不支持的 GOT relocation。

**已验证修复**: `transport/sdio/aml_bt_sdio.c`、`transport/usb/aml_bt_usb.c`、`transport/pci/aml_bt_pcie.c` 使用 `symbol_get()`/`symbol_put()` 运行时查找 `w2_g_wifi_pm`/`g_wifi_pm`，不再直接引用弱数据符号。

---

## 常见运行时问题

### HCI 设备不显示

**排查步骤**:
```bash
# 1. 内核日志
dmesg | tail -50 | grep -iE "aml_bt|hci|bluetooth"

# 2. 模块是否加载
lsmod | grep -E 'aml_bt|aml_sdio|aml_w1'

# 3. 设备是否注册
grep . /sys/class/bluetooth/*/name 2>/dev/null

# 4. HCI 接口
hciconfig -a
```

**常见原因**:

| 症状 | 原因 | 解决方案 |
|------|------|---------|
| `probe failed` | 硬件不可用/设备树或总线未就绪 | 检查 SDIO 卡、USB 连接或 DT 节点 |
| `hci_register failed` | HCI 子系统错误 | 检查 `bluetooth` 基础模块和日志 |
| `IRQ not found` | 中断配置错误 | 检查设备树/硬件配置 |
| W1 无 hci0 | SDIO/PMU 上电或 UART 启动失败 | 检查 `aml_bt_sdio`/`aml_bt_uart` 日志，确认 `/dev/ttyS1` 可用 |

### W1 蓝牙：hci0 DOWN / BD Address 全 0 / UART HCI

**背景**: Amlogic W1（SDIO ID `0x8888:0x8888`）的蓝牙 HCI **不走 SDIO**。SDIO func1/func2/func5 只用于 BT PMU 上电、时钟/复位控制、WiFi/BT 共享 PMU 和（W1U 的）ADD patch 下载；HCI 控制与数据走主板 UART（`/dev/ttyS1`，H4，初速 115200 后升到 4M）。厂商 `aml_hciattach` 也固定打开 `/dev/ttyS1` 并设置 `N_HCI` + `HCI_UART_H4`。

`transport/sdio/aml_bt_sdio.c` 对 W1 只做 SDIO 侧 PMU 上电，然后调用 `aml_bt_uart_start()`；`transport/uart/aml_bt_uart.c` 负责固件下载、RF 参数、BD_ADDR 和注册标准 H4 `hci_dev`（Bus: UART）。

**症状**:
- 无 `hci0`，或 `dmesg` 出现 TCI/HCI 超时；
- 模块探测成功但 `hciconfig -a` 显示 `Bus: SDIO` 且 `DOWN`（仅旧实现/误注册时出现）。

**已修复的历史根因**（如再次出现可对照检查）:
- Linux 5.15 `tty_set_ldisc()` 会把 `tty->receive_room` 清 0，现代码在 ldisc `open` 中恢复 `receive_room = 65536` 并提供 `receive_buf2`；
- H4 接收状态机必须以 header 长度初始化 `rx_need`，解析出 payload 长度后延长到完整包长；
- `0xfef3` 固件下载首包超时的根因是 `0xa70014` 应写 `0x01000000`（不是 `0x00000001`）；
- 部分 HCI 写 UART 时必须保存未发送的 `tx_skb`，依赖 ldisc `write_wakeup` 恢复，不能丢掉部分写入内容；
- `aml_sdio.ko` 共享符号应使用 `EXPORT_SYMBOL_GPL`；Linux 5.15 `__symbol_get()` 仅允许 `GPL_ONLY` 符号；
- W2/W2L 的弱数据符号改为运行时 `symbol_get()`，避免 arm64 GOT relocation 312。

**SDIO/PMU 上电验证**:
```bash
dmesg | grep -E 'aml_bt|PMU|WiFi firmware wake|UART'
# 正常应看到 SDIO PMU 上电、等待 PMU_ACT_MODE、UART 固件下载和 hci0 注册
```

### 蓝牙设备无法扫描

```bash
# 1. 确保设备已打开
hciconfig hci0 up

# 2. 启用扫描模式
hciconfig hci0 piscan

# 3. 验证蓝牙状态
hciconfig -a
# 预期: UP RUNNING PSCAN

# 4. 查看日志
dmesg | grep -iE 'aml_bt|hci0'
```

### 频繁断连 / A2DP 卡顿（W1 蓝牙）

W1 蓝牙的断连/A2DP 卡顿诊断与隔离参数如下（均通过 `/storage/.config/modprobe.d/aml_bt_uart.conf` 配置并重启）：

```bash
options aml_bt_uart br_only_addrs=FC:58:FA:30:A0:47
```

可用模块参数（`aml_bt_uart`，默认值以源码为准）:

| 参数 | 默认值 | 作用 |
|------|--------|------|
| `flow_control` | `true` | 是否使用 UART CTS/RTS 硬件流控；`0` 用于隔离 UART 流控 |
| `max_acl_pkts` | `0` | 限制控制器报告的 ACL credits（0=不限制） |
| `acl_pace_ms` | `10` | 主机 ACL 发送最小间隔；用于消除脉冲式发包 |
| `gap_probe_ms` | `0` | completion 停顿期间发送 HCI 探针；0=关闭 |
| `keepalive_ms` | `0` | 定期 HCI 保活；可能抢占 command credit，不建议连接测试时使用 |
| `uart_baud` | `4000000` | UART 工作波特率，调试时可降为 2000000/1000000 |
| `antenna_override` | `-1` | 覆盖 BtAntenna（0/1/2，-1=使用固件配置） |
| `bt_sink_override` | `-1` | 覆盖 BtSink（0/1，-1=使用固件配置） |
| `br_only` | `false` | 对所有设备禁用 EDR（全局 BR-only） |
| `br_only_addrs` | `NULL` | 逗号/空格分隔的远端 MAC，仅对匹配设备禁用 EDR |
| `auto_br_only` | `true` | 自动检测 completion 停顿并学习该地址使用 BR-only |
| `auto_br_stall_ms` | `500` | 自动 BR-only 的 completion 停顿阈值（0=禁用） |
| `auto_br_min_outstanding` | `2` | 自动 BR-only 判定的最小在途 ACL 包数 |
| `force_central` | `true` | 建链/加密后请求将 ACL 链路切换为 CENTRAL |
| `max_acl_mtu` | `0` | 限制报告给 HCI core 的 ACL MTU（0=不限制） |

当前结论与已实现行为：

- 部分音箱（如 `FC:58:FA:30:A0:47`）在 EDR 下出现 500~1300ms 级 HCI completion 停顿并最终 `Connection Timeout (0x08)`；禁用 EDR（BR-only）、`acl_pace_ms=10` 和 CENTRAL 角色后稳定。
- 不同设备需求相反：QCY/Redmi 等耳机需要 EDR 才有正常吞吐。`br_only` 默认关闭，可通过 `br_only_addrs` 静态指定，或由 `auto_br_only=1` 在运行期检测真实 completion 停顿后学习该地址（仅运行期有效，重启清空）。
- 自动判定要求 `tx_pkts > comp_pkts`、`outstanding >= auto_br_min_outstanding`，且最后 TX 与最后 completion 都超过 `auto_br_stall_ms`；日志关键字：`auto_br: completion stall ... learning BR-only`、`br_only: <addr> uses BR-only`、`br_only: restricting ACL handle ...`。
- `force_central=1` 在 Connection Complete 后约 300ms 尝试 `Switch Role -> Central`，加密后 100ms 重试；失败按 300ms 最多重试 10 次。日志：`requesting central role for ACL handle ...`。`hcitool con` 可确认 `lm CENTRAL AUTH ENCRYPT`。
- A2DP 停顿排查时先启用 `gap_probe_ms=50`（或更大值），采集：
  ```bash
  dmesg | grep -E 'aml_bt.*(completion gap|gap probe)|aml_bt_uart'
  hcitool con
  ```
  `gap probe` 中 `err=0` 说明控制器命令通道仍响应但 ACL completion 延迟；`err=-110` 说明命令通道也无响应。`pmu_a14/a15/a16/aon_a53` 可辅助判断控制器是否睡眠/掉电（W1 实测 ACT 时 `pmu_a15=0x6`，一般应保持不变）。
- UART 流控/波特率隔离：
  ```bash
  # 关闭 CTS/RTS 流控
  options aml_bt_uart flow_control=0
  # 或降低波特率
  options aml_bt_uart uart_baud=2000000
  cat /proc/tty/driver/serial 2>/dev/null   # 观察 fe/pe/oe 是否增长
  ```
- Wi-Fi/BT 共存：W1 BT 的 PMU/固件启动依赖 `aml_sdio` 与 WiFi/共享 PMU 握手；不要在运行时直接卸载共享 `aml_sdio`（可能导致其他模块异常）。当前 mac80211 W1 WiFi 驱动与 BT 共存测试中 `hci0` 保持 `UP RUNNING`。

### W1 WiFi：持续传输卡死 / SFTP 掉速停顿

**症状**: STA 模式下大文件 SFTP/长时间传输从正常速度掉到极低并停顿，随后出现 `CTRL-EVENT-BEACON-LOSS` 或认证超时。

**排查**:

```bash
# 启用周期健康日志
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg -w | grep -E 'aml_w1.*(health|rx parse reset)'
```

- `tx_inflight=16`、host `txdone/pagedone` 不再增长、同时固件 `fwf/fwp` 也冻结，说明 TX 描述符/A-MPDU 路径卡死；
- `rx parse reset` 警告说明 RX FIFO 回绕/对齐异常。

**已修复根因**（当前代码已包含，若回归优先核对这些路径）:
1. `w1_tx_send_frames()` 的 A-MPDU 子描述符缓冲偏移必须用 `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)`，不能用 `page_num * PAGE_LEN`（少数帧长会多一页，破坏后续子描述符）；
2. `w1_rx_irq()` 在读 FUNC6 到达 `FDN` 时必须按 legacy 逻辑处理回绕：只读 `host_remain`，复制 `FDB + FDN` 的 block wrapper 到 `FDB`，按 SDIO 对齐长度推进 `FDT`/`rx_host_offset`，循环结束后发布 `FDH/FDT`。

**诊断参数**:
```bash
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_debug
```
- `w1_health=1` 每 2 秒输出 IRQ 状态、FW RX 指针、RX FIFO 头尾、TX inflight/free pages、TX 队列、完成计数和固件计数（`fwf/fwp`）；
- 测试结束后记得关闭诊断参数并删除临时 modprobe 配置。

### 内存泄漏

```bash
echo 1 > /sys/kernel/debug/kmemleak
sleep 3600
cat /sys/kernel/debug/kmemleak
echo scan > /sys/kernel/debug/kmemleak
echo clear > /sys/kernel/debug/kmemleak
```

---

## 固件问题

### 固件加载失败

```bash
ls -la /lib/firmware/aml/
dmesg | grep -iE "firmware|request_firmware"
```

| 原因 | 症状 | 解决方案 |
|------|------|---------|
| 文件不存在 | `no such file` | 检查 `/lib/firmware/aml/` 与 `request_firmware("aml/...")` 名称 |
| 权限不足 | `permission denied` | `chmod 644` |
| 平台固件名不匹配 | `file not found` | W1: `w1_bt_fw_uart.bin`，W1U: `w1u_bt_fw_uart.bin`，W2: `w2_bt_fw_uart.bin`，W2L: `w2l_bt_15p4_fw_uart.bin` |
| W1 WiFi 固件缺失 | `aml/w1_wifi_fw.bin` 请求失败 | 确认 `firmware/w1_wifi_fw.bin` 已安装到 `/lib/firmware/aml/` |
| 头部格式不符 | size/truncated/下载地址错乱 | 检查裸头格式（见下） |
| 文件损坏 | 下载后校验失败 | 重新安装原始固件 |

### 固件版本/格式不匹配

W1/W2/W2L（8 字节裸头）:
- `u32[0] = iccm_total`（含 ROM），`u32[1] = dccm_size`；
- ICCM 位于 `data[ICCM_ROM_SIZE+8]`，DCCM 位于 `data[iccm_total+8]`；
- W1/W2 固件 ROM 256 KiB，W2L ROM 384 KiB。

W1U（12 字节裸头）:
- `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]`；
- SDIO 只下载 ADD 到 `0x00a12800`，ICCM/DCCM 在 `data[0x4000c]`、`data[0x5000c+add_size]`；
- `dccm_size == 0x0cc0006f` 表示无 SRAM 代码，跳过下载。

W1 WiFi 固件：
- `firmware/w1_wifi_fw.bin` 为 208 KiB 原始布局（160K ICCM + 48K DCCM），由 `aml_w1_mac80211` 通过 `request_firmware("aml/w1_wifi_fw.bin")` 加载，使用通用 SDIO SRAM 分块写入路径下载。

`firmware/aml_bt_firmware.c` 已按真实裸头校验（不再使用旧自定义 magic/segment 格式）。

---

## 性能问题

### 低吞吐量

```bash
# 1. 测试吞吐量（iperf3 可交叉编译到盒子 /storage/iperf3）
/storage/iperf3 -c <host> -t 10

# 2. 驱动统计/配置（debugfs）
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/config
cat /sys/kernel/debug/aml_btz/debug_level

# 3. 中断频率
watch -n 1 'cat /proc/interrupts | grep -iE "aml|sdio"'
```

排查方向：
1. **USB 传输轮询**：USB 使用动态 8ms / sink 模式 1ms 轮询共享 SRAM rings（`poll_ms` 可覆盖）；SDIO HCI rings/固件下载已移除，W1 WiFi 走共享 SDIO 层；
2. **W1 WiFi TX**：确认 A-MPDU 聚合、TX inflight 槽位（16）、固件完成计数是否正常；`w1_health=1` 可观察是否卡在 16 个 inflight；
3. **W1 WiFi 速率**：5 GHz VHT80 在该 AP 链路上 MCS8/9 重传偏高时，minstrel 探测高 MCS 会导致 TCP 波动，可固定 MCS 测试；
4. **W1 蓝牙**：检查 `Amlogic TX queue full` / `Amlogic command FIFO full`、ACL completion gap 与 A2DP bitpool。

### 高延迟

```bash
# 1. 测试连接/命令响应
time hcitool cc <ADDR>

# 2. HCI 命令队列/超时日志
dmesg | grep -iE "Command timeout|Queued HCI cmd"

# 3. 中断与 SDIO 状态
cat /proc/interrupts | grep -iE "aml|sdio"

# 4. USB ring 调试（仅 USB）
dmesg | grep -i "RX ring offsets"
```

**优化建议**:
- 避免长时间关中断；检查 threaded IRQ / workqueue 是否被阻塞；
- USB 场景检查 `poll_ms` 和 ring 指针是否为环内偏移（0..size-1）；
- W1 场景检查 `acl_pace_ms`、BR-only/EDR 策略与 CENTRAL 角色。

---

## 高级调试技巧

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

### 动态调试

```c
pr_debug("aml_bt: Entering function %s\n", __func__);
```

```bash
echo 'module aml_bt +p' > /proc/dynamic_debug/control
dmesg | grep aml_bt
```

W1 WiFi 可用模块参数 `w1_debug=1`、`w1_health=1`，无需重新编译。

---

## 获取帮助

### 信息收集命令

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

### 报告问题时应包含

1. 系统信息（内核版本、架构、CoreELEC 版本/镜像名）；
2. 硬件信息（W1/W2、连接方式、固件文件）；
3. 错误信息（完整日志、dmesg 最后 100 行、复现步骤）；
4. 配置（`/storage/.config/modprobe.d/`、模块参数、`hciconfig -a`、`iw dev`/`iw phy`）。

---

**最后更新**: 2026-12-20
