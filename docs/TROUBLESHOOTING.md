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

# 2. 加载依赖模块（core/platform/firmware/hci/data/dt/pm，最后加载传输模块；实际模块文件见 Kbuild）
sudo modprobe aml_bt_core aml_bt_platform aml_bt_firmware aml_bt_hci aml_bt_data aml_bt_dt aml_bt_pm
sudo modprobe aml_bt_usb        # 或 aml_bt_sdio / aml_bt_uart / aml_bt_pcie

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

> 注（2026-12-19）：W1 WiFi 已切换为 mac80211 驱动，旧 `vlsicomm` 及 `bt_coexist`/`wifi_radio_disable`/`wifi_init_disable` 参数已在 Stage E 移除；本节涉及这些参数的段落为历史排查记录。

**症状**: 模块探测成功但蓝牙不可用：无 hci0，或（旧实现误把 SDIO 注册为 HCI 时）`hciconfig -a` 显示 `Bus: SDIO`、BD Address 全 0、`DOWN`：

```
aml_bt: Probing SDIO device: 8888:8888
hciconfig -a
hci0:   Type: Primary  Bus: SDIO   # 仅旧实现/误注册时出现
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

**已修复**：
- 旧版本出现 `TCI/HCI opcode 0xfef2 timeout` 有两个叠加根因：
  1. Linux 5.15 `tty_set_ldisc()` 会把 `tty->receive_room` 清 0，tty core 随后把接收长度截断为 0，UART 应答永远到不了驱动。现代码在 ldisc `open` 中恢复 `receive_room = 65536` 并提供 `receive_buf2`，同时打开 tty 后 flush；
  2. H4 接收状态机在收到 packet type（`0x04` 等）后把 `rx_need` 重新置 0，导致 payload 第一个字节（event code）就满足 `rx_pos >= rx_need` 而提前结束收包，真正的 event 永远无法聚合完整。现改为以 header 长度初始化 `rx_need`，解析出 payload 长度后再延长到完整包长。
- 已按平台选择固件名并解析真实裸头（W1/W2/W2L 8 字节，W1U 12 字节 + ADD，W2L 384K ROM）；
- `0xfef3` 固件下载第一包超时的根因是 `0xa70014` 写错值：旧 `aml_hciattach` 写入字节 `00 00 00 01`（小端 `0x01000000`，置 bit24），现代代码曾误写为 `0x00000001`（bit0），boot ROM 未进入下载/RF 控制状态就忽略了 `0xfef3`。现已改为 `0x01000000`；
- 已补齐 `0xFC22` wakeup/ManfData 参数（W1 按旧流程跳过）；RF 参数使用配置中的 `BtAntenna`/`BtSink` 写 `0xf03040`；W1U 的 SDIO ADD patch 由 SDIO 驱动在启动 UART 前下载；
- A2DP 音频卡顿：旧实现把 HCI skb 直接交给 `tty->ops->write()`，tty/UART 发送环满时返回 0 或部分写入，代码会丢掉剩余包内容（甚至截断 ACL 包）导致音乐卡顿。现改为保存部分发送的 `tx_skb`，依赖 ldisc `write_wakeup` 恢复发送，不再丢包。
- A2DP 卡顿的 `btmon` 分析（Tanix-X4/W1 + QCY Melobuds ANC）：
  - 正常 A2DP 为每 43.5ms 一个 ACL（每包 15 个 SBC frame，RTP timestamp +1920），主机使用完控制器报告的 8 个 ACL buffer 后必须等待 `Number Of Completed Packets (0x13)`；
  - trace 中出现多段 104~898ms 的 completion 停顿；停顿期间主机 8 个 ACL credit 耗尽并停发，恢复后控制器以约 3.7ms/包（空口满速）连续完成 8 包，主机再突发排空积压；
  - PulseAudio 的 A2DP SBC 自适应逻辑检测到 L2CAP socket 来不及接收（`bytes_to_send > 2 * write_block_size`），会调用 `reduce_encoder_bitrate()` 将 bitpool 直接降 5 并丢弃积压音频，随后每 0.5s 升 1；trace 中可见 bitpool 2→11 爬升并在卡顿后掉回 2，这正是可闻卡顿/丢音的直接来源；
  - 与耳机、天线配置、WiFi 扫描相关的已做隔离：同一耳机在手机上不卡；`BtAntenna=1` 仍卡；停掉 `connman`/`wpa_supplicant` 后确认 `wifi_mac_start_scan` 停止但蓝牙仍卡（注意：W1 BT 与 WiFi 共用 SDIO 公共驱动，不要在运行时 `rmmod vlsicomm/aml_sdio`，会导致 panic）。
  - 当前驱动新增 `HCI completion gap` 诊断日志：
    - 若 `stall_seen=0`、`last_acl_age` 很大、`tty_buf`/`txq` 为 0，说明包早已交给主机 UART，停顿在控制器/空口侧；
    - 若 `stall_seen=1`（`zero`/`partial` 增加、`txskb`/`tty_buf` 非 0），说明主机 UART TX 被控制器流控（CTS）或串口发送阻塞；
  - 可临时用 `/storage/.config/modprobe.d/aml_bt_uart.conf` 写 `options aml_bt_uart flow_control=0` 重启，验证关闭 UART 硬件流控后的表现。
  - 实测结果（Tanix-X4/W1）：所有 108~2556ms completion gap 日志均为 `tty_buf=0 room=4095 txq=0 txskb=0 zero=0 partial=0 stall_seen=0`，最后一次 ACL 提交距今与 gap 同量级（最长 2224ms），说明包早已全部交给 UART/控制器，主机 TX 与 CTS 流控均未阻塞；停顿确定在控制器/空口侧。
  - `options aml_bt_uart max_acl_pkts=2` 实测：`outstanding` 降为 2 后仍卡，且每次 gap 仍为 `tty_buf=0 txq=0 txskb=0 stall_seen=0`，说明与占满 8 个 ACL buffer/突发补发无关，控制器在低在途包数下同样会停止 completion。
  - 若固定波特率/高 bitpool 下控制器仍周期性停顿，可在默认配置之外再测试 `options aml_bt_uart acl_pace_ms=20`，限制主机 ACL 发包节奏，验证积压后的连续突发是否触发耳机/空口侧反压。
  - 黑名单 `vlsicomm` 后 BT 无法启用，说明 W1 BT PMU/固件启动依赖 WiFi 固件加载；若要隔离 WiFi/BT coex，需保留 WiFi 模块加载但用 `options vlsicomm con_mode=2 vmac1=p2p-dev-wlan0 bt_coexist=0` 关闭共存使能。
  - `bt_coexist=0` 早期实测：`/sys/module/vlsicomm/parameters/bt_coexist=0`，`phy_set_coexist_en ... enable 0`，A2DP 仍卡；但当时只关闭了 WiFi 固件的软件共存使能，未清除硬件共存 owner/PMU 位。现 `bt_coexist=0` 会额外每秒清除 `RG_PMU_A16 bit31` 与 `RG_COEX_WF_OWNER_CTRL bit28`，可据此确认固件是否重新置位及彻底关闭硬件共存后是否仍卡。
  - 对照旧 `sdio_driver_bt/bt_hal_plateform.c` 补齐 W1 上电握手（标记 BT SDIO alive、等待 WiFi probe/insmod、`w1_host_wake_w1_req()` 唤醒 WiFi 固件、AON_A15 清理顺序），并设置 `HCI_QUIRK_RESET_ON_CLOSE` 去掉 `hci_dev_open` 阶段重复的 HCI Reset；如仍卡，还需要继续从控制器固件/空口侧定位。
  - `flow_control=0` 与 `acl_pace_ms=20` 实测均仍卡，且 gap 仍为 `outstanding=8 txq=0 txskb=0 stall_seen=0`（pacing 时可见 txq 积压），进一步排除主机 UART 流控/突发节奏。
  - 审计发现旧握手代码从未生效：Linux 5.15 `__symbol_get()` 仅允许 `GPL_ONLY` 符号，而 `aml_sdio.ko` 以 `EXPORT_SYMBOL` 导出，`symbol_get()` 全部返回 NULL（内核会打印 `failing symbol_get of non-GPLONLY symbol ...`）。现改为 `EXPORT_SYMBOL_GPL` 并增加缺失符号日志/`request_module()` 兜底；同时修正 `RG_SDIO_IF_MISC_CTRL (0x5080)` 应经 SDIO func2 访问、A12 快照读取移到 WiFi wake 之后。
  - 对照旧 `config_bt_pmu_reg()` 发现现代上电流程未清除 `RG_BT_SDIO_PMU_HOST_REQ (0x231) bit5` 保活位，现已补上。
  - 新增 `gap_probe_ms`（默认 300）停顿期探针：在 completion 停顿期间主动发送 `Read RSSI` / `Read Link Quality` / `Read Failed Contact Counter`，同时打印连接 `mode/state`，用于区分“控制器 CPU/固件停止响应”和“空口/RF/共存阻塞 ACL 发送”。下次测试请同时采集：
    ```bash
    dmesg | grep -E 'aml_bt.*(completion gap|gap probe|WiFi firmware wake|symbol_get)'
    hcitool con
    hcitool -i hci0 lq <耳机MAC>
    hcitool -i hci0 rssi <耳机MAC>
    ```
    （`hcitool con` 同时可确认连接是否处于 `lm SNIFF`。）
  - 默认配置与 `bt_coexist=0` 两份日志结论：两次都出现 `W1: WiFi firmware wake handshake complete`；`HCI gap probe` 时连接始终为 `mode=0 state=1`（ACTIVE/CONNECTED，非 sniff），成功时 RSSI 约 -51~-60 dBm，但停顿期间 `Read RSSI` 常 204ms 超时（`err=-110`），停顿结束瞬间 UART 一次收到 18 字节（8 字节 `Number Of Completed Packets` + 10 字节 Command Complete），且 `rx_gap` 与 completion gap 同量级，说明整个停顿期间控制器没有向 UART 发出任何事件；`bt_mon` 同时显示 PulseAudio 的 SBC bitpool 每次停顿后降到最低再每 ~0.5s 升 1，是卡顿/丢音的直接表现。`bt_coexist=0` 时停顿模式与默认一致，需结合新增 `aml_wifi: bt_coexist=0 active: PMU_A16=... COEX_WF_OWNER=...` 日志确认参数是否实际生效、硬件位是否被重新置位。
  - 下一步可用新增模块参数做无重建隔离（写入 `/storage/.config/modprobe.d/aml_bt_uart.conf` 后重启）：
    - `options aml_bt_uart br_only=1`：强制 BR-only（断开并重新连接耳机后生效），验证是否 EDR 长包/重传导致固件停顿；
    - `options aml_bt_uart antenna_override=1`（或 `0`）/`bt_sink_override=1`：确认 RF 天线配置实际生效并排除天线开关/PA 路径；
    - `options aml_bt_uart max_acl_mtu=512`：验证 ACL 分片大小是否有影响。
  - 旧官方驱动对照与最新结论（2026-12-17）：
    - 同一 Tanix-X4/W1 耳机下，旧官方 `aml_bt`+`w1-aml v1.8.3.3` 的 `old_btmon.txt`（8.9s、153 个 ACL）仍有 13 次 >100ms completion gap（最大 777ms，累计停顿约 5.1s）；新驱动 trace（9.8s、220 个 ACL）为 8 次 >100ms gap（最大 1.106s，累计约 4.5s）。旧驱动同样存在控制器停顿，并非现代驱动独有；A2DP 包长 272→542/572 字节的阶梯变化是 PulseAudio SBC bitpool 在卡顿后降码率再逐步回升的结果/放大因素。
    - `default.log` 中带 `Read Local Version` 的停顿探针显示两类停顿：一类 `ver=36~168ms` 成功返回（`hci=9,lmp=9,manuf=0x0c85`，随后 `rssi=-53~-59`、`lq=0`、`fcc=0`、`txp=7`、`afh=-22`），说明控制器主命令通道仍活着但 ACL/链路不完成；另一类 `ver=204ms err=-110`，包括命令通道一起无响应。`mode=0 state=1` 排除了 sniff。
    - 上游 mainline `hci_aml.c`、Aexe `W522A-Driver-Linux` 及 Amlogic 厂商仓库已核对：当前 `w1_bt_fw_uart.bin`（md5 `ddc9c33b...`，version `0x7458`/date `0x5226`）已是已知最新 W1 BT 固件；Aexe 的 W522A 方案同样默认 `SUPPORT_WIFI_BT_COEXIST=0`，未找到可用的 A2DP 固件补丁。
    - **新增运行时 WiFi 射频彻底隔离测试**（需包含本次提交的模块，且不要在 modprobe 参数里设置）：
      ```bash
      # 先让 hci0 up、连接耳机并播放音乐，再执行：
      echo 1 > /sys/module/vlsicomm/parameters/wifi_radio_disable
      dmesg | grep -E 'aml_wifi: wifi_radio_disable|aml_bt.*completion gap'
      # 观察 10~20 秒：若卡顿和 completion gap 消失，说明根因在 WiFi 固件/射频或共享 RF 共存；
      # 恢复 WiFi（可能需重连 WiFi）：
      echo 0 > /sys/module/vlsicomm/parameters/wifi_radio_disable
      ```
      说明：`wlan0 down` / 停 `connman` 只停止主机侧扫描/发包，WiFi PMU/RF 固件仍处于上电状态；`bt_coexist=0` 只是关闭共存仲裁并清硬件 owner 位，WiFi 固件仍加载运行。此前 `bt_coexist0.log` 没有出现 `aml_wifi: bt_coexist=0 active/cleared` 日志，说明该次测试的镜像/加载方式未真正执行 b40993f 的清理路径，需在最新构建中确认这两行日志后再判定。
    - 验证 `bt_coexist=0` 是否真正生效的命令与日志：
      ```bash
      cat /sys/module/vlsicomm/parameters/bt_coexist   # 应为 0
      dmesg | grep -E 'aml_wifi: bt_coexist|phy_set_coexist_en'
      # 期望看到：phy_set_coexist_en ... enable 0 和 aml_wifi: bt_coexist=0 active: PMU_A16=... COEX_WF_OWNER=...
      ```
    - 实测 `wifi_radio_disable=1` 已打印 `aml_wifi: wifi_radio_disable=1: WiFi PMU/RF powered off`，但 completion gap（128~1936ms）仍持续且 `rx_gap` 等于 gap，说明不是 WiFi PMU/RF 残留导致。
    - **下一步 BT-only 隔离测试**（完全跳过 vlsicomm 初始化，仅保留 aml_sdio.ko）：
      ```bash
      mkdir -p /storage/.config/modprobe.d
      cat >/storage/.config/modprobe.d/aml_bt_modern-wifi.conf <<'EOF'
      options vlsicomm con_mode=2 vmac1=p2p-dev-wlan0 wifi_init_disable=1
      EOF
      reboot
      ```
      启动后确认：
      ```bash
      dmesg | grep -E 'aml_wifi: wifi_init_disable|aml_bt.*(WiFi firmware wake|completion gap|HCI firmware)'
      ```
      预期 `aml_wifi: wifi_init_disable=1: skipping WiFi driver init (BT-only mode)`，BT 注册 `hci0` 时 `WiFi firmware wake handshake complete` 约延迟 5 秒。实测 BT-only 模式下仍无明显改善，可排除 vlsicomm 驱动及 WiFi 初始化对共享 RF 的影响，问题只剩 W1 BT 固件、UART 传输、控制器 PMU/空口链路、耳机或主板射频。
    - 下一轮新增诊断/测试（同一镜像可通过模组参数选择）：
      - `gap probe` 现在输出 `pmu_err=... pmu_a14=... pmu_a15=... pmu_a16=... aon_a53=...`：
        ```bash
        dmesg | grep -E 'aml_bt.*(completion gap|gap probe)'
        ```
        重点看 `pmu_a15` 低 4 位：`0x6`=ACT（控制器未睡眠），`0x8`=SLEEP；同时可确认 `pmu_a14` 是否被固件清掉、`aon_a53` 是否异常。
      - 实测 `pmu_a14=0x1f`、`pmu_a15=0x6`（ACT）始终不变，排除控制器 PMU 睡眠/掉电。`keepalive_ms=20` 会抢占 HCI command credit 导致无法连接耳机，不要使用。
      - 单天线测试长测仍卡且 RSSI 明显变差（双天线约 -55dBm → 单天线约 -78~-83dBm），已恢复默认双天线。
      - **UART 波特率/时钟方向**（当前优先测试）：控制器 TCI 假设 40MHz 时钟计算 baud 分频，而主机 ttyS1 使用 Linux meson UART 时钟；若 4M 下存在波特率偏差或 RX/TX 丢字节，会表现为 HCI event 丢失和控制器命令超时。使用当前镜像测试：
        ```bash
        cat >/storage/.config/modprobe.d/aml_bt_uart.conf <<'EOF'
        options aml_bt_uart antenna_override=2 uart_baud=2000000
        EOF
        reboot
        ```
        播放前后各采集一次：
        ```bash
        cat /proc/tty/driver/serial 2>/dev/null
        dmesg | grep -E 'UART RF override|operational baud|completion gap|gap probe'
        ```
        若 2M 仍卡，再测试 `uart_baud=1000000`。同时观察 serial 统计中的 `fe/pe/oe`（framing/parity/overrun）计数是否增长。

### 2026-12-17 最新定位与未完成状态（音箱 FC:58:FA:30:A0:47 / ECH-E9）

> 本节记录 CoreELEC `22.0-Piers_devel_20261217202604`、kernel `5.15.196` 上的最新实测结论。前面较早的“仍卡/停顿”记录大多是在未同时启用 BR-only、ACL pacing 与强制 CENTRAL 之前的配置下得到的结果。

已确认的根因链路：

1. **EDR 包导致链路超时**：EDR（2-DH/3-DH）包会触发 W1 控制器 completion 停顿，约 20s 后 `Connection Timeout (0x08)`，BlueZ 重连后重复。`br_only=1` 禁用 EDR 后不再断连。
2. **ACL pacing 消除脉冲式发包**：仅 BR-only 仍会出现 completion gap，PulseAudio 因 `bytes_to_send > 2 * write_block_size` 调用 `reduce_encoder_bitrate()` 将 bitpool 连续降到 2 并丢弃积压音频（可闻卡顿）。`acl_pace_ms=10` 限制主机 ACL 写出间隔后，在 CENTRAL 角色下可稳定持续 612 字节/14.5ms（SBC 5 frames，bitpool 53，约 337 kbps）。
3. **链路角色是关键**：`hcitool con` 显示 `lm PERIPHERAL`（音箱主动回连）时，ACL 吞吐明显受限、主机 8 个 ACL credit 很快耗尽，ACL 发送退化为每 50~60ms 一包，completion 跟不上；同一配置 `lm CENTRAL` 时可满速稳定。
   - 主机主动 `Create Connection` 得到 CENTRAL；音箱主动回连得到 PERIPHERAL。
   - 驱动已设置 `hdev->link_mode |= HCI_LM_MASTER`（`Accept Connection Request` 请求 `Role: Central`），但 W1/音箱链路仍以 PERIPHERAL 建立。
   - 建链后立即 `Switch Role -> Central` 会收到 `Role Change Not Allowed (0x21)`（此时尚未加密）；`Encryption Change: Enabled` 之后重试即可成功（`Role Change: Success`）。手动 `hcitool sr FC:58:FA:30:A0:47 0` 在加密后的空闲或 A2DP 播放中均能成功。
   - 驱动新增 `force_central=1` 与延迟角色切换 work：Connection Complete 后 300ms 尝试；Encryption Change 后 100ms 重试；Role Change 失败时以 300ms 间隔最多重试 10 次。日志形如 `requesting central role for ACL handle 0x0039 (attempt 1)`。实测音箱回连时第 1 次被拒绝，加密后第 2 次成功切回 CENTRAL。
4. **WiFi 扫描/共存仍未解决**：
   - `connmanctl disable wifi`（持久化写入 `/storage/.cache/connman/settings` 的 `[WiFi] Enable=false`）后，使用 `br_only=1 + acl_pace_ms=10 + CENTRAL` 连续 120s 播放测试：8406 个 ACL/RTP 包、bitpool 53 恒定、337.4 kbps、最大 TX 间隔 15.4ms、0 次 bitpool 下降/断连/completion gap。
   - WiFi 使能（connman 周期扫描）时仍会出现偶发 40~150ms 停顿并触发 PulseAudio 降 bitpool/丢音。用户需要保留 WiFi，因此该问题仍需继续处理（可在新参数组合下复核 `bt_coexist=0`，或定位 connman 扫描期间 SDIO/共存路径影响）。
   - 运行时写 `/sys/module/vlsicomm/parameters/wifi_radio_disable=1` 曾导致本机网络/系统失联并需要重启，后续不要直接作为常规测试手段。

当前代码与设备状态：

- `aml_bt_modern` 工作树有未提交修改（`transport/uart/aml_bt_uart.c`）：`br_only` 默认改为 `true`、`acl_pace_ms` 默认 `10`、`gap_probe_ms` 默认 `0`、新增 `force_central` 默认 `true` 及上述角色切换 work。尚未 commit/push。
- 设备通过 `/storage/.cache/kernel-overlays/btfix`（配置 `/storage/.cache/kernel-overlays/50-btfix.conf`）加载临时编译的新 `aml_bt_uart.ko`；`/storage/.config/modprobe.d/aml_bt_uart.conf` 已删除。已安装镜像仍为 `22.0-Piers_devel_20261217202604`，CoreELEC `package.mk` 仍指向 `7e78390`，尚未重新构建升级镜像。正式更新镜像前必须移除该 overlay。
- 设备当前已关闭 WiFi（`connmanctl disable wifi`，WiFi `Powered=False`），但用户仍需 WiFi；`hcitool con` 当前为 `handle 57 lm CENTRAL AUTH ENCRYPT`。
- 用户反馈：当前配置下通过 Kodi 播放音乐仍感觉卡顿（`music_ok=false`）。当前 Kodi 音频流为 `float32le 2ch 88200Hz`、音量 20%、`Buffer Latency ~310ms`、`Sink Latency ~83ms`；Kodi 日志在切换/重开 PulseAudio sink 时出现 `Sink Timer expired for more than buffer time`。已抓取 `/tmp/cap13.btsnoop`（15s Kodi 播放期间）尚未分析，下一步需结合该 trace 与 Kodi/PulseAudio 的 88.2k→44.1k 重采样、缓冲设置继续定位。
- 设备上临时测试文件：`/storage/test_tone60.wav`、`/tmp/cap*.btsnoop`、`/storage/btmon*.btsnoop` 等，待正式修复完成后清理；WiFi 用户设置也需恢复。

**已知限制/待补齐（对照旧 `aml_hciattach`）**：
- BDADDR 已支持 W1 eFuse BT MAC 读取（`BD address from eFuse: ...`），并回退到 `/etc/bluetooth/aml/bt_addr` 或 CoreELEC `/storage/.config/bt_addr`；无有效地址时生成 22:22 前缀随机地址并写入持久化文件；
- 缺少 15.4/coex 分流与 `/dev/aml_thread`、`/dev/aml_zigbee`、`/dev/bt_logctrl`；
- 系统 suspend/resume 的 AON/PMU 与 WiFi `bus_suspend_cnt` 握手尚未接入。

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
# 1. 检查射频功率（使用 btmgmt 或 hcitool 实际可用命令）
sudo btmgmt info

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

# 2. 监控中断（GPIO 唤醒中断）
watch -n 1 'cat /proc/interrupts | grep -i aml'

# 3. 检查传输层统计（USB/SDIO）
cat /sys/kernel/debug/aml_btz/stats

# 4. 启用调试日志
echo 8 > /sys/kernel/debug/aml_btz/debug_level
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
# 1. 检查安装后的固件文件（运行时路径 /lib/firmware/aml）
ls -la /lib/firmware/aml/

# 2. 核对驱动实际请求的固件名（dmesg 中 request_firmware 失败信息）
dmesg | grep -i "firmware\|request_firmware"

# 3. 检查文件权限
ls -l /lib/firmware/aml/*.bin

# 4. 检查文件是否真的是 Amlogic 固件（裸头，不是自定义 magic）
xxd -l 16 /lib/firmware/aml/w2_bt_fw_usb.bin
# W1/W2/W2L: u32[0]=iccm_total(含ROM), u32[1]=dccm_size
# W1U      : u32[0]=0x50000, u32[1]=add_size(0x3c00), u32[2]=dccm_size(0x10000)
```

**常见原因和解决方案**:

| 原因 | 症状 | 解决方案 |
|------|------|---------|
| 文件不存在 | `no such file` | 检查 `/lib/firmware/aml/` 与 `request_firmware("aml/...")` 名称 |
| 权限不足 | `permission denied` | `chmod 644` |
| 路径错误 | `file not found` | 核对该平台/传输应使用的文件名（W1U 用 `w1u_bt_fw_{uart,usb}.bin`，W2L 用 `w2l_bt_15p4_fw_*.bin`） |
| 头部格式不符 | `firmware ... too small/truncated` 或下载地址错乱 | W1U 是 12 字节头（iccm/add/dccm），W2L ROM 为 384KB；见 LEGACY_FIRMWARE_LOADING.md |
| 文件损坏 | 下载后回读 `memcmp` 失败 | 重新安装原始固件 |

### 固件版本/格式不匹配

**症状**: 固件加载成功但 CPU 未启动（`REG_FW_PC 0x200034` 不变）、下载后校验失败，或 dmesg 出现 size/truncated 错误。

**原因与解决**:
- 核对固件名与平台/接口匹配（见上表）；
- 确认固件头：
  - W1/W2/W2L：8 字节裸头 `[iccm_total, dccm_size]`，ICCM 位于 `data[ICCM_ROM_SIZE+8]`，DCCM 位于 `data[iccm_total+8]`；
  - W1U：12 字节裸头 `[iccm_total=0x50000, add_size=0x3c00, dccm_size=0x10000]`；SDIO 只下载 ADD 到 `0x00a12800`，ICCM/DCCM 在 `data[0x4000c]`、`data[0x5000c+add_size]`；
  - W1U 特殊值：`dccm_size == 0x0cc0006f` 表示无 SRAM 代码，跳过下载；
- 固件版本信息（旧工具 `amlbt_get_fw_ver`）位于固件数据偏移 +7，格式 `date:%02x.%02x, number:0x%02x%02x`，写入 `/etc/bluetooth/aml/bt_fw_version`。
- 注：`firmware/aml_bt_firmware.c` 当前的 magic/segment 校验并非真实 Amlogic 固件格式，若经过该路径会报 Invalid firmware magic。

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

# 4. 检查驱动统计/配置（实际 debugfs 节点）
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/config
cat /sys/kernel/debug/aml_btz/debug_level
```

**排查与优化方向**（基于旧驱动事实）:

1. USB/SDIO 的 RX 采用 20ms 轮询共享 SRAM rings（现代代码），旧驱动为正常 8ms / sink 1ms（根据 `sink_mode` meta+20）。降低 `poll_work` 周期或实现更高效的唤醒机制可降低延迟，但需注意 SDIO/USB 访问互斥；
2. USB 的 `poll_len=2364`（事件 meta）、type ring 256B、event ring 2048B、data ring 4128B；W1U data ring 为 4128B，W2/W2L 为 4128B；
3. 检查 ring 指针应为环内偏移（0..size-1）；偏移错乱会造成丢包/乱码；
4. 检查 TX 队列/CMD FIFO 是否被固件流控阻塞（`Amlogic TX queue full` / `Amlogic command FIFO full` 日志）。

### 高延迟

**症状**: 命令响应延迟 > 100ms

**排查步骤**:

```bash
# 1. 测试延迟
time hcitool cc <ADDR>  # 重复10次

# 2. 查看 HCI 命令队列水位（通过内核接口/后续导出的 debugfs 节点；当前仅有 stats/config/debug_level）
#    暂时可查看驱动日志中的 "Command timeout"/"Queued HCI cmd" 信息

# 3. 监控中断与轮询
cat /proc/interrupts | grep -i aml

# 4. 查看 ring 指针调试日志
dmesg | grep -i "RX ring offsets"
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

**最后更新**: 2026-12-17



### 2026-12-18 更新：模块加载回归修复与按设备 EDR 策略（ECH-E9 / QCY Melobuds ANC）

> 设备镜像 `CoreELEC-Amlogic-no.aarch64-22.0-Piers_devel_20261218200353`、kernel `5.15.196`，`aml_bt_modern` 基线 `25275ff`。

1. **模块加载失败 `unsupported RELA relocation: 312`**：
   - 现象：干净镜像启动后 `modprobe aml_bt_sdio` 失败，dmesg 报 `module aml_bt_sdio: unsupported RELA relocation: 312`，BT/WiFi 均不可用。
   - 根因：`transport/sdio/aml_bt_sdio.c`、`transport/usb/aml_bt_usb.c`、`transport/pci/aml_bt_pcie.c` 直接引用弱数据符号 `w2_g_wifi_pm`/`g_wifi_pm`，clang 生成 `R_AARCH64_ADR_GOT_PAGE` / `R_AARCH64_LD64_GOT_LO12_NC`（GOT 重定位）；当前 5.15 arm64 模块加载器未实现 GOT relocation（type 311/312）。
   - 修复：三处改为 `symbol_get(w2_g_wifi_pm)` / `symbol_get(g_wifi_pm)` 运行时查找，获取计数后查询结束 `symbol_put()`；不再产生弱数据符号直接引用。修复后 `aml_bt_sdio` 正常加载，W1 BT（eFuse MAC `40:9C:A7:EF:EB:C7`）与 WiFi（`p2p-dev-wlan0`，可 ping 网关）均正常。
2. **不同设备对 EDR 需求相反**：
   - ECH-E9 音箱 `FC:58:FA:30:A0:47`：EDR 开启时出现 500~1300ms 级 HCI completion 停顿并最终断开；禁用 EDR（BR-only）+ `acl_pace_ms=10` + CENTRAL 时稳定在 bitpool 53 / 337.5 kbps，无 completion gap。
   - QCY Melobuds ANC 耳机 `1C:52:16:78:C1:D6`：BR-only 下吞吐仅约 88 kbps、bitpool 降到 2~17 并出现严重 completion 停顿；启用 EDR 后 bitpool 稳定升至 52，约 337 kbps，无 completion gap。
   - 仅禁用 3Mbps EDR、保留 2Mbps：音箱仍停顿；仅允许 1-slot EDR：音箱短时稳定但耳机吞吐仅约 285 kbps 且 bitpool 周期下降；禁用 2Mbps 保留 3Mbps：音箱短时稳定但耳机仍低吞吐。因此需要按远端地址决定是否禁用 EDR。
3. **按地址 BR-only 实现（`aml_bt_uart` 模块参数 `br_only_addrs`）**：
   - `br_only` 默认改为 `false`（全局 EDR 正常）；`br_only_addrs` 为空或逗号/空格分隔的 MAC 列表，仅对列表内设备禁用 EDR。
   - 主动连接：`hdev_send` 拦截 `HCI_OP_CREATE_CONN`，改写命令中的 `pkt_type = (hdev->pkt_type | 0x3306) & ACL_PTYPE_MASK`（0x3306 为 2-DH*/3-DH* 反掩码位；内核 `hdev->pkt_type` 默认只有 BR 位，EDR 反掩码位为 0 表示允许），warn/info 日志 `br_only: <addr> uses BR-only (pkt_type=0xff1e)`。
   - 被动/回连：角色切换 work 在 Connection Complete / Encryption Change 后对有匹配地址的 ACL 连接发送 `HCI_OP_CHANGE_CONN_PTYPE`（handle + 同一 pkt_type），日志 `br_only: restricting ACL handle ... (pkt_type=0xff1e)`。`br_only_addrs` 与 `force_central` 相互独立，两者任一启用都会安排该 work。
   - 设备配置：`/storage/.config/modprobe.d/aml_bt_uart.conf` 写入 `options aml_bt_uart br_only_addrs=FC:58:FA:30:A0:47`。
4. **实测验证**：
   - 重启加载新驱动：`/sys/module/aml_bt_uart/parameters/br_only=N`，`br_only_addrs=FC:58:FA:30:A0:47`。
   - ECH-E9 回连：日志出现 `br_only: fc:58:fa:30:a0:47 uses BR-only (pkt_type=0xff1e)`、`requesting central role ...`、`br_only: restricting ACL handle ...`；`hcitool con` 为 `lm CENTRAL AUTH ENCRYPT`；Kodi 播放 FLAC 60s 无 completion gap、无断连。
   - QCY 同时保留 EDR：`hcitool con` 为 `lm CENTRAL AUTH ENCRYPT`；Kodi 播放 FLAC 60s 无 completion gap、无断连。
   - 结论：单个驱动/镜像即可同时服务两种设备，无需全局切换 `br_only`。


### 2026-12-18 自动检测并降级 BR-only

- 目标：不依赖 `/storage/.config/modprobe.d/aml_bt_uart.conf` 静态列表，未知设备默认启用 EDR；当某远端 ACL 链路出现真实 completion 停顿时自动学习该地址并切换为 BR-only。
- 判定逻辑：
  - `HCI_EV_CONN_COMPLETE` 建立 handle→`bdaddr` 跟踪项；TX 路径按 ACL handle 统计提交包数与最后 TX 时间；`HCI_EV_NUM_COMP_PKTS` 按 handle 统计完成包数与最后 completion 时间。
  - delayed work `auto_br_work` 在 outstanding 达到 `auto_br_min_outstanding`（默认 2）时于最后 TX 后 `auto_br_stall_ms`（默认 500ms）检查；Num Comp 路径也会在 completion 回来时检查。
  - 只有 `tx_pkts > comp_pkts`、outstanding ≥ 下限，且最后 TX 与最后 completion 都超过阈值才判定为真实停顿。这样排除空闲后首次发包产生的“大 gap”（实测 Redmi Buds 出现 `gap 512ms` 但 `last_acl_age=12ms`，未触发降级）。
  - 判定成功后记录运行期 `learned_br` 地址并调度 `role_work`；`role_work` 对匹配连接发送 `HCI_OP_CHANGE_CONN_PTYPE`（pkt_type `0xff1e`，等待 Command Status 超时 2s），日志 `auto_br: completion stall ... learning BR-only` 与 `br_only: restricting ACL handle ...`。
  - 后续同地址连接：主动 `HCI_OP_CREATE_CONN` 在 `hdev_send` 直接使用 BR-only pkt_type（日志 `br_only: <addr> uses BR-only`），入连接由 `role_work` 发送 Change Conn Pkt Type；无需再等待停顿。
- 实测结果：
  - 干净启动、无静态 `br_only_addrs`：ECH-E9 连接后出现 `auto_br: completion stall 504ms outstanding=8 on ACL handle 0x0039 (fc:58:fa:30:a0:47)`，随后 `br_only: restricting ACL handle 0x0039 (pkt_type=0xff1e)` 成功（2000ms 超时下无报错）；播放 FLAC 25s 无 completion gap、无断连。
  - 断开重连 ECH-E9：直接打印 `br_only: fc:58:fa:30:a0:47 uses BR-only (pkt_type=0xff1e)`，无 `auto_br` 触发。
  - QCY Melobuds ANC 与 Redmi Buds 4 Pro 在默认 EDR 下播放 20s+ 均未触发 `auto_br`，保持 EDR。
- 说明：自动学习仅运行期有效（模块重载/重启清空），如需跨重启保留或避免首次连接的短暂停顿，把地址写入 `br_only_addrs`；`auto_br_only=0` 可关闭自动逻辑，`auto_br_stall_ms=0` 同样禁用阈值判断。
