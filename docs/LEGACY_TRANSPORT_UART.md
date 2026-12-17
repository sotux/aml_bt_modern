# Amlogic 旧版 BT 驱动 UART 传输 / 用户态工具详解

涉及文件：

- `aml_bt/aml_bt/aml_hciattach/hciattach.c`：主程序、参数解析、协议选择、串口初始化
- `aml_bt/aml_bt/aml_hciattach/hciattach_aml.c/h`：UART 芯片初始化、固件下载、RF 参数、BDADDR
- `aml_bt/aml_bt/aml_hciattach/hciattach_aml_usb.c/h`：USB 字符设备初始化（走 `/dev/aml_btusb`）
- `aml_bt/aml_bt/aml_hciattach/aml_multibt.c/h`：自动识别芯片/接口、模块加载、rfkill 电源、UART H4/H5 探测
- `aml_bt/aml_bt/aml_hciattach/aml_conf.c/h`：`aml_bt.conf` 解析
- `aml_bt/aml_bt/aml_hciattach/aml_comm.c/h`：模块表、MAC/版本读写
- `aml_bt/aml_bt/aml_hciattach/bt_fucode.h`：内置固件数组（UART 旧流程）
- `aml_bt/aml_bt/coex_driver/*`：hci_uart 自定义协议扩展（15.4/btlog）

---

## 1. 命令行与启动流程

来自 `aml_hciattach operation instruction.txt`：

```
aml_hciattach -s 115200 /dev/ttyS1 aml   # 经典 UART BT 下载/attach 命令
aml_hciattach -u 0 /dev/aml_btusb        # USB BT 下载/attach 命令
aml_hciattach -d 1                      # 打开调试日志
```

编译宏：`LINUX_PUBLIC`（默认 yocto STB/TV）、`ROKU_PROJECT`、`AUDIO_PROJECT`（影响配置路径、APCF 选择、W2L 15.4 HCI_UART_LL/H4 选择）。

`hciattach.c` 主流程：

1. 解析命令行（`getopt`）：`-s` 初始波特率、`-d` 调试、`-t` 超时、`-u` USB 模式序号、`-b` bdaddr 等；`hciattach -h` 列出支持的协议类型（`aml`、`aml_15p4`）。
2. `steps_table_poll()`（`aml_multibt.c`）依次执行：
   ```
   distinguish_bt_mod  -> set_power_type -> [mailbox_mod_name_thread] -> amlbt_drv_insmod
   ```
   - **`distinguish_bt_mod()`**：
     - 依次扫描 `/sys/bus/pci/devices`、`/sys/bus/sdio/devices`、`/sys/bus/usb/devices` 的 `uevent`，按 VID/PID 匹配出设备名（`amlbt_name`）；
     - 若都不是，则尝试 `distinguish_bt_mod_uart()`（根据 `/sys/devices/...` 或 sysfs 串口信息 + `bt_dev_uart[]` VID 表，或 H4/H5 探测）；
     - W1/W1U/W2/W2L 的 PCI/SDIO/USB 匹配表见 `LEGACY_FIRMWARE_LOADING.md` 第 4.4 节。
   - **`set_power_type()`**：读取/写入电源类型（`/sys/.../power_type` 等），默认值来自 `aml_multibt.c`。
   - **`amlbt_drv_insmod()`**：按 `aml_drv[]` 找到匹配项，先用 `glob` 定位 `WIFI_DRV_PATH=/lib/modules/*/aml` 和 `BT_DRV_PATH=/lib/modules/*/aml`（AUDIO 为 `.../kernel/amlogic/{wifi,bt}`），依次 `insmod(wifi_comm.ko, args)` 和 `insmod(bt.ko, args)`。
3. `amlbt_get_init_cfg(&u)`：
   - 按 `amlbt_name` 在 `amlbt_iface[]` 匹配：
     ```c
     {"aml_w1",    "aml"},  {"aml_w1u",  "aml"},  {"aml_w1u_s", "aml"},
     {"aml_w2_p",  "aml"},  {"aml_w2_s", "aml"},
     {"aml_w2_u",  "aml_usb"},
     {"aml_w2l_s", "aml_15p4"}, {"aml_w2l_u", "aml_usb"},
     ```
   - 若类型为 `"aml_usb"` → 设 `usb_mod_flag = true`（后续走 USB 流程）。
   - 否则选择 `uart[]` 中的初始化函数与参数：
     - `"aml"`：`HCI_UART_H4`, init_speed=115200, speed=4000000, `FLOW_CTL`, `DISABLE_PM`, dev=`UART_DEV_PORT_BT`, init=`aml`
     - `"aml_15p4"`：AUDIO 下 `HCI_UART_LL`，否则 `HCI_UART_H4`，其余同上。
4. **USB 分支**：强制 `dev="/dev/aml_btusb"`，`get_usb_fd()` 打开（带重试），调用 `aml_usb_init(g_usb_fd)`（见第 4 节）。
5. **UART 分支**：
   - 设置 `SIGALRM` 超时（默认 10s），调用 `init_uart(u->dev, u, send_break, raw)`：
     - `open(O_RDWR|O_NOCTTY)` → `tcflush` → `cfmakeraw` → `CLOCAL` + 流控设置（`CRTSCTS`）→ 初始波特率 → 可选 `tcsendbreak`
     - 调用 `u->init()` = `aml_init(fd, u->bdaddr)`（见第 3 节）
     - 完成后把串口设置最终速度、设置 `HCI_UART_RAW_DEVICE` 等，调用 `ioctl(fd, TIOCSETD)`/`HCIUARTSETPROTO` 或后续 BlueZ attach（通过 `hci_uart` 注册 HCI 设备）
6. 程序进入事件循环（转发信号、SIGUSR1 停止、等）。

### H4 / H5 探测

`aml_multibt.c`：
- `uart_cfg_h4`（8N1，115200）、`uart_cfg_h5`（8E1，115200）。
- `distinguish_bt_mod_uart_h5()` 发送 `vendor_sync = c0 00 2f 00 d0 01 7e c0` 并等待同步应答 `0xc0 0x00 0x2f 0x00 0xd0 0x02 0x7d 0xc0`；
- `distinguish_bt_mod_uart_h4()` 发送 `vendor_info`（`01 01 10 00`）或 `vendor_reset`（`01 03 0c 00`）等并解析返回。
- 若设备为 `aml_bt`，实际 hciattach 协议通常直接使用 H4（`hciattach.c` `uart[]`）。

---

## 2. HCI UART 数据面协议

- 标准 BlueZ `hci_uart`（H4 或 LL 协议）由内核提供 HCI 设备；`coex_driver/hci_aml.c` 注册自定义 `hci_uart_proto`：
  - `.id = HCI_UART_LL`，`.name = "AML"`
  - 接收包表 `aml_coex_recv_pkts[]`：
    ```c
    { H4_RECV_ACL,   .recv = hci_recv_frame },
    { H4_RECV_SCO,   .recv = hci_recv_frame },
    { H4_RECV_EVENT, .recv = hci_recv_frame },
    { H4_RECV_ISO,   .recv = hci_recv_frame },  // kernel >= 6.4
    { H4_RECV_15P4,  .recv = aml_coex_recv_frame },
    ```
  - `aml_coex_recv_frame()`：若 `hci_skb_pkt_type == HCI_15P4_PKT (0x10)`：
    - `skb->data[0] == HCI_AML_THREAD_TYPE` → `aml_thread_recv_frame()`（字符设备 `/dev/aml_thread`）
    - `skb->data[0] == HCI_AML_ZIGBEE_TYPE` → `aml_zigbee_recv_frame()`（`/dev/aml_zigbee`）
  - 发送 `.enqueue` 将 `hci_skb_pkt_type` push 到 skb 头并队列化；`.dequeue` 出队；`.flush` 清空所有队列。
- `hci_aml.c` 管理 `struct aml_coex_struct`：`txq`、`rxq`、`thread_rxq`、`zigbee_rxq`、`txq_mutex`、`rx_skb`。
- `hci_aml.c` 的 debugfs：`/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl`；`aml_h4_recv_buf()` 是旧版 H4 分帧函数（已大部分由内核 h4_recv 取代）。
- 15.4 相关常量：`HCI_15P4_PKT=0x10`、`HCI_AML_THREAD_TYPE`、`HCI_AML_ZIGBEE_TYPE`；`hci_aml_thread/zigbee` 各自提供字符设备读写与线程/协议转发。
- `hci_aml_btlog.c`：`bt_logctrl` 字符设备，读写 `RG_AON_A59 bit0-1` 控制 FW 日志级别。

---

## 3. UART 芯片初始化（`hciattach_aml.c`）

### 3.1 `aml_init(fd, bdaddr)` 顺序

```text
1. amlbt_get_mod()       //根据探测结果选 aml_module[]（W1_UART/W1U_UART/W2_UART/W2L_UART）
2. amlbt_load_conf()     //读 /etc/bluetooth/aml/aml_bt.conf
3. aml_update_baudrate(fd, aml_tci_write_reg, aml_tci_read_reg)
4. 若 aml_mod_idx == W1U_UART: 打开 /dev/stpbt 触发 SDIO 补丁下载并关闭
5. aml_download_fw_file(fd, aml_disable_event)
6. hw_config_set_rf_params(fd)      //读取 aml_bt_rf.txt 的 antenna_number/load_efuse
7. aml_start_cpu_before_cmd(fd)     //写 0xa7000c，再写 0xf03058=0x700 启动 CPU，回调 aml_set_bdaddr
8. aml_set_wakeup_para(fd)          //写唤醒/APCF 厂商数据
9. aml_hci_reset(fd)                //HCI_RESET (0x0c03)
```

### 3.2 波特率切换

`aml_update_baudrate()`：
- 构造 HCI 命令：`cmd[0]=0x01`，`opcode=TCI_UPDATE_UART_BAUDRATE (0xfef2)`，`plen=8`，参数：
  `[0x28,0x01,0xa3,0x00,0x09,0x70,0x00,0x00]`
  即寄存器地址 `0x00a30128`，值 `0x00007009`（BT UART 时钟/波特率配置）。
- 发送并等待 Command Complete，校验 `rsp[4]==0xf2, rsp[5]==0xfe, rsp[6]==0`。
- **关闭流控** `aml_flow_control(fd, MSM_DISABLE_FLOW_CTRL)`；
- 本地串口切到 4M（`aml_userial_vendor_set_baud(USERIAL_BAUD_4M)`，内部 `cfsetospeed/cfsetispeed`）；
- **重新打开流控** `aml_flow_control(fd, MSM_ENABLE_FLOW_CTRL)`；
- 执行 `aml_tci_write_reg(fd)` / `aml_tci_read_reg(fd)`（厂商寄存器读写测试/切换确认）。

### 3.3 固件下载（TCI 协议）

- 固件文件常量来自 `aml_multibt.h`/`aml_comm.c`：
  - `AML_W1_BT_FW_UART_FILE`、`AML_W1U_BT_FW_UART_FILE`、`AML_W2_BT_FW_UART_FILE`、`AML_W2L_BT_FW_UART_FILE`
- `aml_download_fw_file()`：
  1. `hw_config_get_iccm_size(file)` 读头 4 字节并限制 ≤ `ICCM_DCCM_MAX`；
  2. `hw_config_get_dccm_size(file)`：
     - 读偏移 4；
     - 若 `W1U_UART`，再读 4 字节作为 `add_iccm`，再读 4 字节 `dccm_size`；若 `dccm_size == W1U_ROM_START_CODE` 则交换 `dccm_size = add_iccm; add_iccm = 0`；
  3. `get_iccmbuf_dccmbuf()`：
     - `add_iccm != 0` 时跳过 12 字节头，读 `iccmlen` 字节 ICCM，再跳过 `add_iccm`，读 `dccmlen` 字节 DCCM；
     - 否则跳过 8 字节头，读 ICCM、读 DCCM；
  4. `aml_send()` 分别下载 ICCM/DCCM：
     - 每包 `data_len = min(remain, RW_OPERATION_SIZE=248)`；
     - 包格式 HCI command：`[0x01][f3 fe][plen=data_len+4][addr u32 LE][data...]`
       - ICCM 地址：`ICCM_RAM_BASE(0x000000)+offset`（注意实际再加 `iccm_base*1024` 由 `fwICCM_size/offset` 计算）
       - DCCM 地址：`DCCM_RAM_BASE(0xd00000)+offset`
     - 每包写后 `read_hci_event()`，校验 Command Complete `rsp[4:6]` 与 status；
  5. 可选 `CHECK_FW`：`check_download_fwiccm()`/`check_download_dccmfw()` 用 `TCI_READ_REG (0xfef0)` 逐 8/4 字节回读比对；
  6. 完成后执行回调 `func`（下载阶段为 `aml_disable_event`，之后再 `aml_set_bdaddr` 或 `aml_hci_reset`）。

`aml_disable_event()`：发送 `TCI_WRITE_REG (0xfef1)`，参数 `addr=0x00a70014, value=0`，清除 bit24，结束下载使能/事件。

### 3.4 启动 CPU 与 BDADDR

`aml_start_cpu_before_cmd()`：
1. 发送 `TCI_WRITE_REG`：
   `addr = 0x00a7000c`, `value = 0x08000000`（启动 CPU 前配置）
2. 调用 `aml_start_cpu_uart(fd, aml_set_bdaddr)`：
   - 发送 `TCI_UPDATE_UART_BAUDRATE` 命令，参数直接构造：
     `addr = 0xf03058 (REG_DEV_RESET)`, `value = 0x700`（写 `cmd[4..11]` 为 `58 30 f0 00 00 07 00 00`）
   - 等待 Command Complete，`msleep(MAC_DELAY)` 后调用 `aml_set_bdaddr(fd)`。

`aml_set_bdaddr(fd)`：
- 检查 efuse 中的 BDADDR（`aml_check_efuse_bdaddr`）；
- 读取/生成 MAC（`amlbt_read_addr` 从 `/etc/bluetooth/aml/bt_addr`，否则 `amlbt_get_random_addr` 从 `/dev/urandom` 生成）；
- 发送 `HCI_VSC_WRITE_BD_ADDR (0xfc1a)` 写入控制器；
- 记录 MAC 到文件（供 BlueZ/后续使用）。

### 3.5 唤醒参数与 APCF

- `aml_set_wakeup_para(fd)` → `aml_set_wake_manf_data(fd)` / `aml_set_wake_manf_data_w1u(fd)`：
  - 通过 `HCI_VSC_WAKE_WRITE_DATA (0xfc22)` 写厂商数据；
  - `ManfData` 解析为每 6 字节一条（`data_length=6`），`Manfcnt` 指定条数；W1U 使用 `W1UManfData`（多条 6 字节）以及 `APCF_config_manf_data`；
  - 根据 `Btfactory`/`Btsystem` 等配置决定选用 Default/Google/... 厂商数据。
- `aml_set_apcf_config_default()`：配置 APCF 默认规则（ROKU/LINUX_PUBLIC/AUDIO 宏区分）。
- `amlbt_set_woble_cfg()`：设置 WoBLE（Wake on BLE）配置。

### 3.6 RF 参数

`hw_config_set_rf_params(fd)`：
- 读取 `aml_bt_rf.txt`（`antenna_number`, `load_efuse`）与 `a2dp_mode_cfg.txt`（a2dp_sink）；
- 通过私有 HCI 命令写入 RF/天线/EFUSE/A2DP 等配置。
- 旧实现有两套 `#if` 版本（`hw_config_set_rf_params` 在 `hciattach_aml.c` 中出现两次，分别对应不同编译条件）。

---

## 4. USB 模式用户态初始化（`hciattach_aml_usb.c`）

`hciattach` 检测到 `aml_w2_u`/`aml_w2l_u`/`aml_w1u` 时走 USB 分支：

1. `get_usb_fd("/dev/aml_btusb")`：打开字符设备（带重试，见 `get_usb_fd_with_retry`）。
2. `aml_usb_init(fd)`：
   ```
   ms_delay(MAC_DELAY);                  // 等待 FW CPU 启动
   amlbt_get_mod();                      // 选择芯片模块
   amlbt_load_conf();                    // 读配置
   aml_set_bdaddr(fd);                   // 设置 MAC（HCI_VSC_WRITE_BD_ADDR）
   aml_set_wakeup_param_roku/public/w1u  // 写唤醒/APCF 厂商数据
   close(fd);
   ```
   注意 `#if 0` 中包含了 `aml_download_firmware()` 调用（USB 固件下载在旧流程中曾由用户态完成）。
3. `aml_download_firmware()`（在 `#if 0` 分支）：
   - 读 bin 文件头 8 字节（iccm_size, dccm_size），`malloc` 缓冲区；
   - `aml_usb_download_fw_img()` 以 `RW_OPERATION_SIZE=248` 通过 `aml_tci_load_bt_fw_cmd(TCI_DOWNLOAD_BT_FW=0xfef3, ...)` 写入字符设备（每次写后 `read_event`）；
   - 下载前 `aml_tci_write_reg()` 先写 `TCI_WRITE_REG(0xa70014)`，字节 `00 00 00 01` 即 `value=0x01000000`（bit24 置位，进入下载/RF 控制状态）；下载完成后 `aml_disable_event` 写 `0xa70014=0` 清除 bit24；
   - 写 `REG_PMU_POWER_CFG (0xf03040) = aml_get_config_params()`；
   - 写 `REG_DEV_RESET (0xf03058) = 0` 启动 CPU。
4. 字符设备侧由 `usb_driver_bt/amlbt.c` 的 `amlbt_usb_char_write_fw()` 解析 `0xfef3/0xfef1/0xfef2` 等自定义包（详见 USB 文档第 7 节）。

### USB 相关 HCI 命令定义（`hciattach_aml_usb.h`）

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

## 5. 配置解析（`aml_conf.c`）

- 配置文件路径：`AML_BT_CFG_FILE`（一般 `/etc/bluetooth/aml/aml_bt.conf`）。
- 支持项：`BtPowerOn`, `BtChip`, `BtRecovery`, `BtSink`, `BtAntenna`, `FirmwareMode`, `ChangePinMux`, `BrDigitGain`, `EdrDigitGain`, `Btfwlog`, `ManfData`, `W1UManfData`, `Btfactory`, `Btsystem`, `Manfcnt` 等。
- `ManfData`：以空格分隔的十六进制串，每 6 字节一条，解析到 `APCF_config_manf_data[]`，`amlbt_manf_cnt` 必须为 6 的倍数否则清 0。
- `W1UManfData`：空格分隔的多条 6 字节数据，存入 `w1u_manf_data[MANF_ROW][MANF_COLUMN]`。
- 其它 uint 使用 `strtol(...,0)` 支持十进制/十六进制。

---

## 6. 模块加载、电源控制与 rfkill（`aml_multibt.c`）

- 识别到设备后 `amlbt_name` 如 `aml_w2_s`，`amlbt_drv_insmod()` 按 `aml_drv[]` 加载两个模块，模块参数 `amlbt_if_type` 传给 BT 模块（见总览文档表）。
- 也支持 `amlbt_drv_modprobe()`（走 `system("modprobe ...")`）与 `amlbt_drv_rmmod()`。
- `clr_bt_power_bit(power_type)`：
  - 非 PCIe、非 `aml_w2_s`、且 `power_type == POWER_EVENT_RESET` 时：
    打开 `/dev/wifi_power`，`ioctl(fd, CLR_BT_POWER_BIT)` 清除 WiFi 驱动的 BT 电源位。
- `upio_set_bluetooth_power(on)`：
  - 在 `/sys/class/rfkill/rfkill*/name` 中找名为 `bt-dev` 的节点，向对应 `state` 写 `1` 或 `0` 控制蓝牙供电。
  - `init_rfkill_aml_bt()` 使用 glob 匹配 rfkill 路径。
- `set_power_type()` 读写电源类型（`POWER_EVENT_DEF '0'`, `POWER_EVENT_RESET '1'`, `POWER_EVENT_EN '2'`）。
- 可选 `MAILBOX_MOD_NAME`：通过 `/dev/ree2aocpu` 向 AOCPU 发送 `CMD_SET_MID 0xFC` 设置模块名。

---

## 7. 其它工具函数（`aml_comm.c`）

- `amlbt_get_mod()`：从识别出的 `get_bt_name()`（如 `aml_w2_s`）在 `aml_module[]` 中查找 `mod_type`：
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
- `amlbt_get_fw_ver(fpath, fw_data)`：从固件数据 `+7` 偏移解析版本日期/编号，写 `/etc/bluetooth/aml/bt_fw_version`（ROKU 为 `/tmp/bt_fw_version`）。
- `amlbt_read_addr()` / `amlbt_write_file()` / `amlbt_get_random_addr()`：MAC 读写与随机生成。
- `mkdir_p()` 自动创建路径。

---

## 8. UART 驱动侧（内核 hci_uart）与现代重构要点

- 旧架构中 UART 是最完整的 HCI 数据通路（标准 H4/H5 + `coex_driver` 的 AML LL 扩展），现代驱动 `transport/uart/aml_bt_uart.c` 若基于内核 `hci_uart` 实现，需要覆盖：
  1. 波特率协商（115200 → 4M）与流控时序（先关流控再切波特率）；
  2. 厂商命令 TCI 读写寄存器、固件下载（0xfef3）、结束下载（0xa70014=0）、启动 CPU（0xf03058=0x700）；
  3. 固件格式解析（W1U 12 字节头 + add 区，其它 8 字节头）；
  4. 配置寄存器设置（PMU/AON/EFUSE/A2DP/RF 参数）；
  5. BDADDR/APCF/唤醒厂商数据下发；
  6. W2L 的 15.4（HCI_15P4_PKT）包分流与 Thread/Zigbee 字符设备接口；
  7. 与 SDIO 侧联动（W1U 需先打开 `/dev/stpbt` 触发补丁下载）。
- 旧 `hciattach` 在 UART 模式下会阻塞在 `read_hci_event()`（读取事件循环直到 0x04），注意超时与错误处理较弱（`read()` 返回 <=0 直接失败）。现代驱动应增加超时/重试/状态校验。
- `aml_flow_control()` 里使用 `ioctl(TIOCMGET/TIOCMSET)` 与 `termios` 混用的旧写法（`struct termios c_opt` 传给 TIOCMGET），仅在旧工具中可编译通过，现代实现应使用正确类型。
