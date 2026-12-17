# Amlogic 旧版 BT 驱动固件载入详解

本文档覆盖固件文件格式、RAM 布局、各传输方式（USB/SDIO/UART/PCIe）的下载协议、下载后寄存器配置、MAC/遥控器数据/厂商数据写入。来源文件：

- `aml_bt/aml_bt/w1u/{w1u_usb_bt.c,w1u_sdio_bt.c}`
- `aml_bt/aml_bt/w2/{w2_usb_bt.c,w2_sdio_bt.c,w2_pcie_bt.c}`
- `aml_bt/aml_bt/w2l/{w2l_usb_bt.c,w2l_sdio_bt.c}`
- `aml_bt/aml_bt/usb_driver_bt/amlbt.c`
- `aml_bt/aml_bt/aml_hciattach/{hciattach_aml.c,hciattach_aml_usb.c,aml_conf.c}`
- `aml_bt/aml_bt/firmware/*.bin`

---

## 1. 固件文件格式

固件文件名、目录均为 `/lib/firmware/aml/...`（驱动 `request_firmware` 名带 `aml/` 前缀；部分 SDIO 代码使用无前缀名）。

| 芯片/接口 | 固件名 | 文件大小 | 头字段（u32 LE） | 布局 |
|-----------|--------|---------|------------------|------|
| W1 / UART | `w1_bt_fw_uart.bin` | 393224 | `0x50000`, `0x10000`, `0x0cc0006f` | 8 字节头 + 0x40000 ROM + 0x10000 ICCM + 0x10000 DCCM |
| W1U / UART | `w1u_bt_fw_uart.bin` | 408588 | `0x50000`, `0x3c00`, `0x10000` | **12 字节头**(iccm/add/dccm) + 0x40000 ROM + 0x10000 ICCM + 0x3c00 add + 0x10000 DCCM |
| W1U / USB | `w1u_bt_fw_usb.bin` | 408588 | `0x50000`, `0x3c00`, `0x10000` | 同上（ICCM 内容与 UART 版不同，字节 0x40024 起有差异） |
| W2 | `w2_bt_fw_uart.bin` / `w2_bt_fw_usb.bin` | 655368 | `0x80000`, `0x20000` | 8 字节头 + 0x40000 ROM + 0x40000 ICCM + 0x20000 DCCM |
| W2L | `w2l_bt_15p4_fw_uart.bin` / `..._usb.bin` | 753672 | `0x98000`, `0x20000` | 8 字节头 + 0x60000 ROM(384KB) + 0x38000 ICCM + 0x20000 DCCM |

### 1.1 头部解析规则（旧代码）

**8 字节头（W1/W2/W2L）：**
```c
iccm_size = le32(data[0..3]);   // 含 ROM 的总大小: ROM_SIZE + ICCM大小
dccm_size = le32(data[4..7]);
iccm_buf  = &data[ICCM_ROM_SIZE + 8];
dccm_buf  = &data[iccm_size + 8];
```
- `ICCM_ROM_SIZE`：W1/W1U/W2 为 `256*1024`，W2L 为 `384*1024`。
- W1 的第三个 u32 (`0x0cc0006f`) 实际是 ROM 起始指令（`W1U_ROM_START_CODE`），不是头字段。

**12 字节头（W1U，按 `w1u_sdio_bt.c` 与 `hciattach_aml.c`）：**
```c
iccm_size = le32(data[0..3]);   // 含 ROM: 0x50000
add_size  = le32(data[4..7]);   // 0x3c00（约 15KB "additional ICCM"）
dccm_size = le32(data[8..11]);  // 0x10000
// 特殊判断：若 dccm_size == W1U_ROM_START_CODE(0x0cc0006f) 则视为 "sram code size 0"，
//           或将 add_size 当作 dccm_size（hciattach 的兼容处理）
iccm_buf = &data[ICCM_ROM_SIZE + 12];
add_buf  = &data[iccm_size + 12];
dccm_buf = &data[iccm_size + add_size + 12];
```
- `hciattach_aml.c`：对 W1U_UART 先读 4-7 作为 `add_iccm`，再读 8-11 作为 `dccm_size`；若 `dccm_size == 0xcc0006f` 则交换（`dccm_size = add_iccm; add_iccm = 0`）。下载时跳过 12 字节头、读取 ICCM 后 `lseek(add_size)` 跳过 additional ICCM，再读 DCCM。

> **旧驱动中的偏移不一致（重要坑点）**：
> - `w1u_usb_bt.c` / `w2/w2_usb_bt.c` / `w2l_usb_bt.c` / `w2_sdio_bt.c` / `w2l_sdio_bt.c` 均按 **8 字节头** 计算 `iccm_buf = data[ICCM_ROM_SIZE+8]`、`dccm_buf = data[iccm_size+8]`。
> - 对于 W2/W2L 这与文件格式一致；但对 W1U 文件（实际 12 字节头 + 额外 add 区），USB W1U 驱动会从 ROM 末尾前 4 字节开始取 ICCM、从 ICCM 末尾前 4 字节开始取 DCCM（固定按 `ICCM_SIZE=0x10000`、`DCCM_SIZE=0x10000` 下载），存在 4 字节偏移且忽略 add 区。`w1u_sdio_bt.c` 和 `hciattach` 则按 12 字节头正确处理。
> - 现代重构建议：**始终以头字段驱动解析**（W1U 读 3 个 u32，其它读 2 个 u32），不要依赖 `ICCM_ROM_SIZE+8` 常量偏移。

### 1.2 固件 SRAM/地址布局

| 符号 | 地址 | 说明 |
|------|------|------|
| `BT_ICCM_AHB_BASE` | `0x00300000` | ICCM 映射 AHB 基址 |
| `ICCM_ROM_SIZE` | W1/W1U/W2=0x40000；W2L=0x60000 | ROM 占用大小，ICCM 实际加载地址 = `BT_ICCM_AHB_BASE + ICCM_ROM_SIZE` |
| `BT_DCCM_AHB_BASE` | `0x00400000` | DCCM 基址 |
| `ICCM_RAM_BASE`（hciattach） | `0x000000` | UART 下载命令中 ICCM 使用的逻辑偏移基址（加 `iccm_base*1024`） |
| `DCCM_RAM_BASE`（hciattach） | `0xd00000` | UART 下载命令中 DCCM 基址 |
| `BT_ADD_BASE`（W1U SDIO） | `0x00a12800` | additional ICCM 下载目标地址 |
| 下载块大小 | USB: `USB_DOWNLOAD_LEN=4096`（`amlbt.c` 为 `20*1024`）；SDIO/PCIe：`DOWNLOAD_SIZE=4096`（W1 SDIO `4`） |
| 最大块限制 | USB SRAM 读/写单次 ≤ `1024*20`（20KB） | `auc_write_sram_by_ep/auc_read_sram_by_ep` 检查 |

---

## 2. USB 固件下载

### 2.1 W1U USB（`w1u/w1u_usb_bt.c`）

1. **读文件**：`request_firmware("aml/w1u_bt_fw_usb.bin")`（FT 模式读 `w1u_bt_fw_usb_test.bin`）。
2. **停 CPU/复位**：`amlbt_char_open()` 先 `amlbt_sw_reset()`（见上电文档）。
3. **解除 RAM 掉电**：写 `REG_RAM_PD_SHUTDWONW_SW (0xf03050) = 0`。
4. **下载流程** `amlbt_download_firmware()`：
   - 写 `REG_DEV_RESET = ((BIT_CPU|BIT_MAC|BIT_PHY) << DEV_RESET_HW)` = `0x7`（pmu up）
   - **W1U 使用 "RFU SRAM 中转 + 命令" 协议**，非直接逐字写：
     ```
     amlbt_write_firmware(src, len, target_addr):
         amlbt_write_sram(src, WF_SRAM_RFU_ADDR=0x938000, len, USB_EP1)
         读 DRIVER_FW_STATUS(0x93d7fc)，置 bit0 SRAM_FD_DOWNLOAD_W
         写回 DRIVER_FW_STATUS
         auc_send_cmd(target_addr, len)    // 发送 CBW，CDB=CMD_OTHER_CMD, addr, len
         while (read DRIVER_FW_STATUS & SRAM_FD_DOWNLOAD_W) { /* 等待 FW 清位 */ }
     ```
   - ICCM：从 `BT_ICCM_AHB_BASE + 0x40000` 开始，按 4KB 循环写入 0x10000 字节
   - DCCM：从 `BT_DCCM_AHB_BASE` 开始，按 4KB 循环写入 0x10000 字节
   - 无回读校验（W1U USB）
5. **下载后配置**：
   - `REG_PMU_POWER_CFG`：清 `0xedffffff`，设置 `antenna<<28 | bt_sink<<25 | can_switch_SBT<<21`
   - `RG_AON_A53`：清 `0xff7fffff`，设置 `system<<23`
6. **释放固件缓冲**，返回。
7. **启动 CPU**：`amlbt_char_open` 在 `amlbt_res_init()` 后写 `REG_DEV_RESET = 0`，并采样 `REG_FW_PC`。

### 2.2 W2 / W2L USB（`w2/w2_usb_bt.c`、`w2l/w2l_usb_bt.c`）

- 接口：`amlbt_write_sram/read_sram` 在 `USB_EP2` 上通过 CBW 执行（每次 4KB）。
- 下载流程（`amlbt_download_firmware`）：
  ```
  写 REG_RAM_PD_SHUTDWONW_SW=0
  写 REG_DEV_RESET = ((PHY|CPU)<<16)|(PHY|CPU)   // W2 不含 MAC；W2L 含 MAC
  对 ICCM (BT_ICCM_AHB_BASE+ICCM_ROM_SIZE, 大小 ICCM_SIZE):
      每 4KB: write_sram -> read_sram 到 check_buf -> memcmp 校验，失败返回 -1
  对 DCCM (BT_DCCM_AHB_BASE, DCCM_SIZE):
      每 4KB: write_sram -> read_sram -> memcmp 校验
  ```
- 下载后配置（W2/W2L USB）：
  - `REG_DF_A194 (0xf06308)` bit0-1 = `isolation`
  - W2L 额外写 `REG_FW_MODE (0xf000e0)` bit0-1 = `fw_mode`（W2 不写？W2 USB 未设置 FW_MODE，仅 W2L）
  - `REG_PMU_POWER_CFG`：`antenna<<28 | bt_sink<<25`（掩码 `0xedffffff`）
  - `RG_AON_A53`：
    - W2：清 `0xff4f0000`；`pin_mux<<20 | factory<<21 | system<<23`；`edr_digit_gain<<8 | br_digit_gain`
    - W2L：清 `0xffcf0000`；`pin_mux<<20 | factory<<21`；digit gain（W2L USB 的 AON_A53 不含 system 位）
  - `RG_AON_A59` bit0-1 = `fw_log`（清 `0xfffffffc`）
  - W2 额外 `amlbt_write_manfdata_to_firmware()` 写 `FIFO_FW_MANFDATA_ADDR` 和 MAC
- 启动 CPU：`amlbt_char_open` 中写 `REG_DEV_RESET = 0`。

### 2.3 W1U USB 旧式字符设备下载协议（`amlbt.c` 2024 与 `hciattach_aml_usb.c`）

`hciattach_aml_usb.c` 通过写 `/dev/aml_btusb` 发送自定义 0xFE 前缀包，驱动 `amlbt_usb_char_write_fw` 解析：

| 写入包 | 驱动行为 |
|--------|---------|
| `f3 fe` + len/addr + data（`0xfef3` = 下载） | 将 data 缓存到 `BT_fwICCM`/`BT_fwDCCM`（按 addr 判断：addr==`bt_iccm_rom_size` 初始化；addr==`DCCM_RAM_BASE` 切换 DCCM；否则追加数据）；首次初始化时 `vmalloc(bt_iccm_size)`/`vmalloc(bt_dccm_size)` |
| `f1 fe` + addr + value（`0xfef1` = 写寄存器） | 若 `addr==0xa70014 && !(value & BIT(24))`：视为 "close fw load"，执行 `amlbt_usb_download_firmware()` 把缓存的 ICCM/DCCM 写入硬件；若 `addr==REG_PMU_POWER_CFG(0xf03040)` 直接写寄存器；若 `addr==REG_DEV_RESET(0xf03058)` 置 `download_end=1`，写 `REG_DEV_RESET = (CPU|MAC|PHY)<<DEV_RESET_SW(16)` 并启动读 FW 线程 |
| `f2 fe` + addr + value（`0xfef2` = 读寄存器） | 仅记录日志（当前实现空操作） |
| 其它 HCI 命令（如 `0xfc1a` set bdaddr） | 当 `download_fw==0 && bt_recovery==0` 时按 HCI 命令/ACL 发送 |

- `amlbt_usb_char_write` 在正常模式下把用户态 HCI 自定义命令转成 `amlbt_usb_send_hci_cmd/data`。
- `hciattach_aml_usb.c` 的 `aml_download_firmware()` 流程：
  1. 读取 bin 的头 8 字节（`iccm_size`, `dccm_size`），分配 ICCM/DCCM 缓冲；
  2. 以 `RW_OPERATION_SIZE=248` 字节为单位发送 `TCI_DOWNLOAD_BT_FW (0xfef3)` 命令（带地址 `ICCM_RAM_BASE+offset` / `DCCM_RAM_BASE+offset`）；
  3. 写 `0xa70014 = 0`（关闭下载/触发刷写）；
  4. 写 `REG_PMU_POWER_CFG = aml_get_config_params()`；
  5. 写 `REG_DEV_RESET = 0`；
  6. 后续 `aml_usb_init()` 依次设置 BDADDR、wakeup/APCF 参数（`HCI_VSC_WAKE_WRITE_DATA 0xFC22` 等）。
- `hciattach` 注释中的命令顺序总结：
  ```
  1. download fw files
  2. 0xa70014 set rf calibration
  3. 0xf03040 set config params REG_PMU_POWER_CFG
  4. 0xf03058 cpu start REG_DEV_RESET
  5. 0xfc1a set bdaddr HCI_VSC_WRITE_BD_ADDR
  6. 0xfc22 set wake up param HCI_VSC_WAKE_WRITE_DATA
  ```

---

## 3. SDIO 固件下载

### 3.1 W1U SDIO（`w1u/w1u_sdio_bt.c`）

W1U ROM 中已有主固件，主机只需把 **additional 15KB 补丁**（`add_size`）下载到 `0x00a12800`：

```text
amlbt_load_firmware():
  request_firmware("aml/w1u_bt_fw_uart.bin");
  解析 12 字节头: iccm_size, add_size, dccm_size;
  若 dccm_size == W1U_ROM_START_CODE(0x0cc0006f):
      "w1u sram code size 0"，不下载，直接 firmware_start=1
  否则:
      iccm_buf = data[ICCM_ROM_SIZE+12]
      add_buf  = data[iccm_size+12]
      dccm_buf = data[iccm_size+add_size+12]
      amlbt_sdio_download_firmware(p_bt, add_size):
          hi_self_define_domain_write32(0x8150, add_base & 0xfffe0000) // 配置高 15 位地址窗口
          bt_hi_write_sram(add_buf, add_base & 0x1ffff, add_size)
          kzalloc(add_size) 后 bt_hi_read_sram 回读并用 memcmp 校验
      配置 RG_AON_A53: system<<23 (清 0xff7fffff)
      firmware_start = 1
```

- W1U SDIO 中 ICCM/DCCM 的下载循环被 `#if 0` 关闭（仅作为保留参考，见 `w1u_sdio_bt.c:820-880`），说明 W1U SDIO 依赖 ROM + add patch。旧的寄存器逐字写入循环使用 `amlbt_sdio_write_word(iccm_base_addr, write_buf)` 并立即回读校验（`DOWNLOAD_SIZE=4`）。

### 3.2 W2 SDIO（`w2/w2_sdio_bt.c`）

- `amlbt_load_firmware()` 用 8 字节头：
  - `iccm_buf = data[ICCM_ROM_SIZE(0x40000)+8]`
  - `dccm_buf = data[iccm_size+8]`
- `amlbt_sdio_download_firmware()`：
  - 通过 `w2_g_hif_sdio_ops.hi_random_ram_write/read` 进行 4KB 分块下载（`amlbt_sdio_write_sram/read_sram` 封装了 W2 WiFi 驱动的 func2 随机 RAM 访问）；
  - 每块写后回读 `memcmp`，失败返回 -1；
  - ICCM 目标地址 `BT_ICCM_AHB_BASE + 0x40000`，大小 `ICCM_SIZE=0x40000`；DCCM 目标 `0x00400000`，大小 `0x20000`。
- 下载后配置：
  ```
  REG_DF_A194 bit0-1 = isolation
  REG_PMU_POWER_CFG = (antenna<<28)|(bt_sink<<25)  (清 0xedffffff)
  RG_AON_A53 = (pin_mux<<20)|(factory<<21)|(system<<23)|(edr<<8)|br (清 0xff4f0000)
  RG_AON_A59 bit0-1 = fw_log (清 0xfffffffc)
  写 REG_DEV_RESET = 0 启动 CPU
  ```
- 另有 `#if 0` 的文本固件加载变体 `amlbt_load_txt()`：读取 `w2_bt_fw_uart.txt`（十六进制文本），解析为二进制并与 `.bin` 逐 8 字节比较，仅用于校验。
- SDIO 固件文件名为 `w2_bt_fw_uart.bin`（配置为 `AML_BT_FIRMWARE_NAME`），配置 `aml_bt.conf`（无 `aml/` 前缀）。

### 3.3 W2L SDIO（`w2l/w2l_sdio_bt.c`）

- 固件 `w2l_bt_15p4_fw_uart.bin`，`ICCM_SIZE=0x38000`, `ICCM_ROM_SIZE=384*1024`, `DCCM_SIZE=0x20000`。
- 下载前执行 reset 保持（同 PCIe/W2L USB）：
  ```
  write REG_DEV_RESET = ((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)
  usleep(1000)
  write REG_DEV_RESET = (CPU<<16)|CPU
  ```
- 通过 `g_hif_sdio_ops.hi_random_ram_write/read` 分块下载并回读校验。
- 下载后配置：
  ```
  REG_DF_A194 bit0-1 = isolation
  REG_FW_MODE bit0-1 = fw_mode
  REG_PMU_POWER_CFG = antenna<<28 | bt_sink<<25 (清 0xedffffff)
  RG_AON_A53 = pin_mux<<20 | factory<<21 | edr<<8 | br (清 0xffcf0000)
  RG_AON_A59 bit0-1 = fw_log
  write REG_DEV_RESET = 0
  usleep(50ms) 后读 0x200034（PC）三次
  ```
- 宏 `W2L_DF_REG_A188 (0x00f062f0)` 与 `W2L_RG_PMU_A16 (0x00f02040)` 定义保留，当前代码主要调试用。

### 3.4 PCIe（`w2/w2_pcie_bt.c`）

- `/dev/stpbt` 打开后 `amlbt_pcie_fops_open` → `load_conf` → `res_init` → `powersave_clear` → `load_firmware`：
  - reset 保持同 W2L（`0x70007` → 1ms → `0x40004`）
  - 逐字（4 字节）通过 `w2_aml_pci_write_for_bt(val, AML_ADDR_CPU, addr)` 写 ICCM/DCCM，并立即 `w2_aml_pci_read_for_bt(AML_ADDR_CPU, addr)` 比对
  - 配置 `REG_DF_A194`、`REG_FW_MODE`、`REG_PMU_POWER_CFG`、`RG_AON_A53`、`RG_AON_A59`
  - 写 `REG_DEV_RESET = 0`，等待 50ms 后采 PC 三次

---

## 4. UART 固件下载（`aml_hciattach`）

用户态工具 `aml_hciattach` 通过串口发送 HCI 厂商命令完成下载，`hciattach_aml.c` 实现。

### 4.1 主要厂商命令 opcode

| 宏 | 值 | 用途 |
|----|----|------|
| `TCI_WRITE_REG` | `0xfef1` | 写芯片寄存器（参数：u32 addr + u32 value） |
| `TCI_READ_REG` | `0xfef0` | 读寄存器（返回 8 字节值） |
| `TCI_UPDATE_UART_BAUDRATE` | `0xfef2` | 切换串口波特率（参数含寄存器地址与值） |
| `TCI_DOWNLOAD_BT_FW` | `0xfef3` | 下载固件块（u32 addr + data，单包最大 248 字节数据） |
| `HCI_VSC_WRITE_BD_ADDR` | `0xfc1a` | 写 BDADDR |
| `HCI_VSC_WAKE_WRITE_DATA` | `0xfc22` | 写唤醒/APCF 参数 |
| `HCI_RESET` | `0x0c03` | HCI 复位 |

### 4.2 `aml_init()` 完整流程

```text
1. amlbt_get_mod();          // 根据探测到的芯片选择 aml_module 项（W1_UART/W1U_UART/W2_UART/W2L_UART）
2. amlbt_load_conf();        // 读 AML_BT_CFG_FILE（通常 /etc/bluetooth/aml/aml_bt.conf）
3. aml_update_baudrate(fd, aml_tci_write_reg, aml_tci_read_reg):
     - 发送 TCI_UPDATE_UART_BAUDRATE (0xfef2)，参数 [0x28,0x01,0xa3,0x00,0x09,0x70,0x00,0x00]
       即写地址 0x00a30128 = 0x00007009（BT UART 波特率配置）
     - 关流控 -> 本地串口切到 4M (USERIAL_BAUD_4M) -> 开流控
     - 执行 aml_tci_write_reg / aml_tci_read_reg 验证寄存器读写
4. 若芯片为 W1U_UART：打开 /dev/stpbt 触发 SDIO 侧 additional patch 下载后关闭
5. aml_download_fw_file(fd, aml_disable_event):
     - 解析固件头，计算 fwICCM_size = iccm_size - iccm_base*1024，fwICCM_offset = iccm_base*1024
     - 若是 W1U：跳过 12 字节头与 add_size 区
     - 下 ICCM 到 ICCM_RAM_BASE+offset，每包 ≤248B：
         writepkt: [0x01][0xf3 0xfe][plen=len+4][addr u32 LE][data...]
         等待 Command Complete 事件，校验 event[4:7] == opcode && status==0
     - 下 DCCM 到 DCCM_RAM_BASE(0xd00000)+offset，同理
     - 可选 CHECK_FW 模式下逐字节 TCI_READ_REG 校验
     - 之后回调 aml_disable_event()：
         TCI_WRITE_REG(0x00a70014, 0)  // 关闭/结束下载（disable event）
6. hw_config_set_rf_params(fd):
     发送 HCI 厂商命令配置 RF 参数（从 aml_bt_rf.txt 读取 antenna_number/load_efuse）
7. aml_start_cpu_before_cmd(fd):
     - TCI_WRITE_REG(0x00a7000c, 0x08000000)   // 启动 CPU 前准备（内存/时钟配置）
     - aml_start_cpu_uart(fd, aml_set_bdaddr):
         TCI_UPDATE_UART_BAUDRATE 写 0xf03058 = 0x00000700
         // 实际发送参数: addr=0xf03058, val=0x700（设置 dev reset 寄存器）
         等待 Command Complete；msleep(MAC_DELAY)
         回调 aml_set_bdaddr(fd)：写 BDADDR（考虑 efuse/随机 MAC）
8. aml_set_wakeup_para(fd):
     - 发送唤醒/APCF 数据：W1U 使用 aml_set_wake_manf_data_w1u（ManfData 多条 6 字节），
       其他使用 aml_set_wake_manf_data（ManfData，APCF_config_manf_data）
9. aml_hci_reset(fd): 发送 HCI_RESET 并等待完成
```

### 4.3 波特率切换细节

`aml_update_baudrate()` 中：
- 发送 `TCI_UPDATE_UART_BAUDRATE` 后先 `ioctl(TIOCMGET)` 关硬件流控（`MSM_DISABLE_FLOW_CTRL`）；
- 本地 termios 切到 4M 波特率（`cfsetospeed/cfsetispeed`）；
- 重新打开流控，再执行 `tci_write/read` 验证通信。

`aml_flow_control()` 使用 `ioctl(fd, TIOCMGET/TIOCMSET)`（注意代码写法）。

### 4.4 多芯片/多接口识别（`aml_multibt.c`）

- 扫描 `/sys/bus/pci/devices/*/uevent`（`PCI_ID=`）、`/sys/bus/sdio/devices/*/uevent`（`SDIO_ID=`）、`/sys/bus/usb/devices/*/uevent`（`PRODUCT=`）匹配表：
  - PCI：`1F35:0602/0642` → `aml_w2_p`
  - SDIO：`8888:8888` → `aml_w1`；`1B8E:0500/0540` → `aml_w1u_s`；`1B8E:0600/0640` → `aml_w2_s`；`1B8E:0800/0810/0808/0840/0848/0850` → `aml_w2l_s`
  - USB：`1B8E:4C55/0541` → `aml_w1u`；`1B8E:0601/0641` → `aml_w2_u`；`1B8E:0801/0809/0811/0841/0849/0851` → `aml_w2l_u`
- 写入 power_type 文件（如 `/sys/.../power_type`），按需 `insmod`/`modprobe` 两个模块。
- UART 模块也支持通过 `distinguish_bt_mod_uart_h4/h5` 使用 H5 同步流程（`vendor_sync` = `c0 00 2f 00 d0 01 7e c0`）。

---

## 5. 配置文件 `aml_bt.conf`

驱动与用户态各自解析同名/同格式配置（驱动用简化 `parse_int_value`，用户态用 `aml_conf.c` 的 `conf_table`）。

典型内容（`aml_bt/aml_bt/aml_hciattach/aml_bt.conf`）：

```ini
BtChip=2              # 1=w1, 2=w1u
BtPowerOn=2           # 1=BT_EN, 2=SDIO_EN
RomCheck=0
BtRecovery=0
BtSink=0
BtAntenna=2
FirmwareMode=1        # 1=bt only, 2=15p4 only, 3=bt&15p4
ChangePinMux=0
BrDigitGain=66        # 0x42
EdrDigitGain=98       # 0x62
Btfwlog=0
ManfData=0519ff010a0b 051316010406 0525fe000001
Manfcnt=15
W1UManfData=0919ff000a0b0100fe05 ... (多条 6 字节)
Btfactory=0
Btsystem=0            # linux=0, android=1
CanSwitchSBT=0
BtIsolation=0         # 0-3
APCF_config_manf_data=0122FC0514FF010903
ManfData_Default=0519ff010a0b
ManfData_Google=051316010406
```

### 驱动侧配置字段与默认值

`w1u/w1u_usb_bt.c:amlbt_res_init()`（也在其他平台类似）：

| 字段 | 默认 | 配置键 | 用途寄存器/位置 |
|------|------|--------|----------------|
| `antenna` | 2 | `BtAntenna` | `REG_PMU_POWER_CFG` bit28-29 |
| `fw_mode` | 1 | `FirmwareMode` | `REG_FW_MODE` bit0-1 (W2L/PCIe) |
| `bt_sink` | 0 | `BtSink` | `REG_PMU_POWER_CFG` bit25 |
| `pin_mux` | 0 | `ChangePinMux` | `RG_AON_A53` bit20 |
| `br_digit_gain` | 66 | `BrDigitGain` | `RG_AON_A53` bit0-7 |
| `edr_digit_gain` | 98 | `EdrDigitGain` | `RG_AON_A53` bit8-15 |
| `fw_log` | 0 | `Btfwlog` | `RG_AON_A59` bit0-1 |
| `driver_log` | 3 | `Btlog` | 驱动日志级别（部分未使用） |
| `factory` | 0 | `Btfactory` | `RG_AON_A53` bit21 |
| `system` | 0/1（W2 SDIO 默认 1） | `Btsystem` | `RG_AON_A53` bit23 |
| `can_switch_SBT` | 0 | `CanSwitchSBT` | W1U `REG_PMU_POWER_CFG` 旧位 bit21（与 `BIT_SWITCH_STB=21` 定义） |
| `isolation` | 0 | `BtIsolation` | `REG_DF_A194` bit0-1（W2/W2L/PCIe） |

> 注意旧驱动中存在配置位重叠/差异：例如 `can_switch_SBT << 21` 与某些芯片 `RG_AON_A53` 的 pin_mux/factory 位，及 `system<<23` 掩码 `0xff7fffff` vs `0xff4f0000`/`0xffcf0000`；`W2L USB` 的 `AON_A53` 掩码会清掉 system 位但未写入 system。现代实现需以实际芯片手册/新驱动配置为准逐项核对。

---

## 6. MAC 地址、遥控器列表与厂商数据

### 6.1 固件共享内存中的固定数据区

USB 传输（`w1u/w2/w2l_usb_bt.c`）：

| 宏 | W1U/W2 地址 | 含义 |
|----|-------------|------|
| `FIFO_FW_MANFDATA_ADDR` | `HI_USB_EVENT_Q_ADDR + POLL_TOTAL_LEN + RC_MANFDATA_LEN + 4`（W2/W2L `0x514970`；W1U `HI_USB_EVENT_Q_ADDR + 2364 + 48 = 0x93bb7c`） | 遥控器/厂商数据 48 字节（`RC_MANFDATA_LEN = 6*8`） |
| `FIFO_FW_MAC_ADDR` | 上述 + `RC_MANFDATA_LEN`（W2/W2L `0x5149a0`） | BDADDR 6 字节（W2/W2L 有 4 字节对齐偏移） |

- `rc_list.c` 的 `amlbt_write_rclist_to_firmware()`：suspend/shutdown 前把 sysfs 配置的遥控器 MAC 列表（最多 `MAX_MAC_LIST` 条，每条 6 字节）写入 `FIFO_FW_MANFDATA_ADDR`。
- `amlbt_clear_rclist_from_firmware()`：resume 后从固件读取/清理状态。
- `rc_list.c` 还提供 wakeup source 管理（`__pm_stay_awake` / `__pm_relax`）以及 sysfs 节点（`dev_attr_rc_list`）。
- W2/W2L USB 的 `amlbt_load_firmware` 中 `amlbt_write_manfdata_to_firmware()`、`amlbt_write_macaddr_to_firmware()`（部分在 `#if 0` 下）负责写这些区域。

### 6.2 用户态设置的厂商参数

`hciattach_aml_usb.c`：

- `aml_set_wakeup_param_public/roku/w1u`：把 `ManfData`、`APCF_config_manf_data`、`W1UManfData` 等通过 `HCI_VSC_WAKE_WRITE_DATA (0xFC22)` 写入固件。
- `aml_set_apcf_config_default()`：配置 APCF（Android Packet Filter）默认厂商数据。
- `aml_set_bdaddr()`：先检查 efuse BDADDR（`aml_check_efuse_bdaddr`），否则从 `/etc/bluetooth/aml/bt_addr` 读取，再通过 `HCI_VSC_WRITE_BD_ADDR (0xFC1A)` 写入；若无有效地址则从 `/dev/urandom` 生成（固定前缀 `22:22` 或全随机，保证本地管理位）。
- `amlbt_get_fw_ver()`：固件版本位于 `str + 7`，格式 `date:%02x.%02x, number:0x%02x%02x`（从固件镜像数据读取后写入 `/etc/bluetooth/aml/bt_fw_version`）。

### 6.3 HCI 15.4 / coex 扩展

- `coex_driver/hci_aml.c` 注册 `hci_uart_proto`：`id=HCI_UART_LL`, `name="AML"`。
- 接收包表包含 `H4_RECV_ACL/SCO/EVENT/ISO` 以及自定义 `H4_RECV_15P4`（包类型 `HCI_15P4_PKT=0x10`）。
- 15.4 帧首字节区分：
  - `HCI_AML_THREAD_TYPE` → `aml_thread_recv_frame()` → `/dev/aml_thread`
  - `HCI_AML_ZIGBEE_TYPE` → `aml_zigbee_recv_frame()` → `/dev/aml_zigbee`
- `hci_aml_recv_frame()` 对 15.4 进行分流；发送侧 `aml_coex_enqueue()` 先 push 帧类型再入队列。
- debugfs：`/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl` 控制日志级别。
- `hci_aml_btlog.c` 通过 `RG_AON_A59` bit0-1 控制 FW 日志（设备 `/dev/bt_logctrl`）。
