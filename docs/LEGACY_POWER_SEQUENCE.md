# Amlogic 旧版 BT 驱动上电时序 / 功耗管理详解

本文档描述 `aml_bt/` 旧驱动中的上电、复位、下电、休眠/唤醒与关机流程。核心源码位置：

- `aml_bt/aml_bt/sdio_driver_bt/bt_hal_plateform.c`：`config_bt_pmu_reg()`（W1/W1U SDIO 上电/下电完整时序）
- `aml_bt/aml_bt/w1u/w1u_usb_bt.c`、`w2/w2_usb_bt.c`、`w2l/w2l_usb_bt.c`：USB 上电/复位/电源状态
- `aml_bt/aml_bt/w1u/w1u_sdio_bt.c`、`w2/w2_sdio_bt.c`、`w2l/w2l_sdio_bt.c`：SDIO 功耗/唤醒
- `aml_bt/aml_bt/w2/w2_pcie_bt.c`：PCIe 功耗路径
- `w1-aml/project_w1/common/chip_bt_pmu_reg.h`、`w2-aml/common/chip_bt_pmu_reg.h`、`w2-aml/common/chip_intf_reg.h`：寄存器位域定义
- `aml_bt/aml_bt/aml_hciattach/aml_multibt.c`：用户态 rfkill/`/dev/wifi_power` 供电控制

---

## 1. 寄存器与状态机基础

### 1.1 BT PMU 寄存器（基址 `0xf03000`）

旧驱动使用的关键寄存器（字偏移与字段，源自 `chip_bt_pmu_reg.h`）：

| 宏 / 驱动常量 | 地址 | 字段与含义 |
|--------------|------|-----------|
| `RG_BT_PMU_A11` | `0xf0302c` | `rg_pmu_start_cpu_bnd[30:0]`, `rg_pmu_start_cpu_man[31]`；`pmu_fsm==PMU_ACT_MODE` 时用于触发 BND 解锁 FSM |
| `RG_BT_PMU_A12` | `0xf03030` | 字段：`rg_rtc_mode_val/man[0:1]`、`rg_osc_mode_val/man[2:3]`、`rg_gated_mode_val/man[4:5]`、`rg_bb_reset_val/man[6:7]`、`rg_iso_en_m_val/man[8:9]`、`rg_wake_int_val/man[10:11]`、`rg_start_cpu_val/man[12:13]`、`rg_ana_osc_val/man[14:15]`、`rg_ana_dpll_val/man[16:17]`、`rg_efuse_read_val/man[18:19]` |
| `RG_BT_PMU_A13` | `0xf03034` | `rg_pmu_power_en_th[15:0]`, `rg_pmu_power_en_val[30]`, `rg_pmu_power_en_man[31]` |
| `RG_BT_PMU_A14` | `0xf03038` | bit0 `rg_pmu_work_flg`（BT 工作标志/共存标志），bit1 `rg_pmu_ana_xosc_msk`，bit2 `rg_pmu_ana_dpll_msk`，bit3 `rg_pmu_power_en_msk`，bit4 `rg_pmu_aon_iso_en_msk` |
| `RG_BT_PMU_A15` | `0xf0303c` | bit[3:0] `ro_pmu_cur_obs`，即 **PMU FSM 当前状态**（只读） |
| `RG_BT_PMU_A16` | `0xf03040` | 32 位 `rg_pmu_power_cfg`：bit0/bit1 为电源控制；bit30 用于禁止 FW 进入 power down（W1/W1U/W2）；bit31 表示 BT 已上电/启用（WiFi 驱动与 BT 互检）；bit18-26 为共存状态位（见 `w2-aml/aml_drv/aml_msg_rx.h`） |
| `RG_BT_PMU_A17` | `0xf03044` | `rg_pwr_off_sw[7:0]`, `rg_pwr_off_hw[15:8]`（上电写 `0x700`、下电写 `0x707` 等） |
| `RG_BT_PMU_A18` | `0xf03048` | `rg_iso_en_sw[7:0]`, `rg_iso_en_hw[15:8]`（上电写 `0x1700`、下电写 `0x1787`） |
| `RG_BT_PMU_A19` | `0xf0304c` | `ro_pwrup_ack[7:0]` |
| `RG_BT_PMU_A20` | `0xf03050` | `rg_ram_pd_shutdown_sw`（上电写 `0x0`；`REG_RAM_PD_SHUTDWONW_SW` 同址 `0xf03050`） |
| `RG_BT_PMU_A22` | `0xf03058` | `rg_dev_reset_sw[7:0]`, `rg_dev_reset_hw[15:8]`（上电写 `0x704`、下电写 `0x707`、复位 `0x707`） |
| `REG_DEV_RESET` | `0xf03058` | **与 A22 同址**。高 16 位为 SW 写掩码、低 16 位为值；bit0=PHY、bit1=MAC、bit2=CPU（`BIT_PHY=1`, `BIT_MAC=1<<1`, `BIT_CPU=1<<2`） |
| `REG_PMU_POWER_CFG` | `0xf03040` | 与 A16 同址。bit28-29 `BT_RF_NUM`（天线数），bit25 `BT_SINK_MODE` |
| `REG_FW_MODE` | `0xf000e0` | bit[1:0] 固件模式（1=bt only, 2=15p4 only, 3=both） |
| `REG_FW_PC` | `0x200034` | FW PC 采样（右移 6 位），用于调试/确认固件启动 |

### 1.2 PMU FSM 状态（`RG_BT_PMU_A15 & 0xf`）

```c
#define PMU_PWR_OFF       0x0
#define PMU_PWR_XOSC      0x1
#define PMU_XOSC_WAIT     0x2
#define PMU_XOSC_DPLL     0x3
#define PMU_DPLL_WAIT     0x4
#define PMU_DPLL_ACT      0x5
#define PMU_ACT_MODE      0x6   /* 正常工作态 */
#define PMU_ACT_SLEEP     0x7
#define PMU_SLEEP_MODE    0x8   /* 深度睡眠 */
#define PMU_SLEEP_WAKE    0x9
#define PMU_WAKE_WAIT     0xa
#define PMU_WAKE_XOSC     0xb
```

上电成功的判据：`(A15 & 0xf) == PMU_ACT_MODE (0x6)`。

### 1.3 AON / INTF 寄存器（基址 `0xf00000`）

| 宏 | 地址 | 旧驱动使用方式 |
|----|------|---------------|
| `RG_AON_A15` | `0xf0003c` | `sdio_bt` probe 清除 bit30/31；`sdio_bt` suspend 置 bit31；resume 清除 bit31（唤醒源判断）。`amlbt_sdio_remove` 写 0 |
| `RG_AON_A16` | `0xf00040` | W2L（及部分 W2）用作 shutdown 标志 bit28；WiFi 侧也用 `AON_A16 bit28` 通知 WiFi shutdown |
| `RG_AON_A17` | `0xf00044` | bit29 **FW 唤醒完成标志**（FW 清 0）；bit5 = POWER 键事件，bit6 = NETFLIX 键事件（GPIO 唤醒后检测并清位） |
| `RG_AON_A24` | `0xf00060` | W2/W2L 使用的 BT<->FW 控制寄存器：bit24 BT open/active 标志；bit25 禁止 FW 睡眠（1=禁止，0=允许）；bit26 suspend 标志；bit27 shutdown 标志 |
| `RG_AON_A52` | `0xf000d0` | W1U 的新版寄存器布局（作用和 A24 相同）：bit24 open、bit25 禁止睡眠、bit26 suspend、bit27 shutdown |
| `RG_AON_A53` | `0xf000d4` | 固件配置寄存器：bit8-15 EDR digit gain，bit0-7 BR digit gain（W2/W2L 代码实际写 `edr<<8 | br`）；bit20 pin_mux，bit21 factory，bit23 system；bit14 在 WiFi 驱动中用于 "prevent fw sleep"（`aml_platform.h`） |
| `RG_AON_A55` | `0xf000dc` | W1U 旧注释代码中 bit29 用于等待 BT wake done（未启用） |
| `RG_AON_A59` | `0xf000ec` | bit[1:0] FW log 级别（`fw_log`） |

> 寄存器命名存在 "A52 vs A24" 的代际差异：`w1u` 代码用 `RG_AON_A52`，`w2/w2l` 代码用 `RG_AON_A24`，W2L 的 shutdown 状态位使用 `RG_AON_A16 bit28`。移植时必须按芯片平台选择正确寄存器，不能简单统一。

### 1.4 SDIO 控制域的 BT PMU 请求寄存器

W1/W1U SDIO 上电使用 SDIO Function1 的字节地址：

```c
#define RG_BT_SDIO_PMU_HOST_REQ   0x231   /* SDIO func1 cmd52 地址 */
#define RG_SDIO_PMU_STATUS        0x23c
```

- `RG_BT_SDIO_PMU_HOST_REQ`：
  - bit5：WiFi/BT 保活标志（上电开始置 1，上电/下电流程结束时清 0）
  - bit0：PMU FSM 请求有效位（1=写入状态请求，0=释放）
  - bit[4:1]：请求进入的 PMU 状态值（`PMU_PWR_OFF=0` / `PMU_SLEEP_MODE=8` 等）

---

## 2. W1/W1U SDIO 上电时序（`config_bt_pmu_reg(true)`）

文件：`aml_bt/aml_bt/sdio_driver_bt/bt_hal_plateform.c:36`。
调用链：`bt_aml_insmod()` → `bt_aml_sdio_init()` → `config_bt_pmu_reg(BT_PWR_ON=1)`。
前提：`sdio_bt` 平台驱动 probe 中已调用 `bt_aml_insmod()`，并清除 `RG_AON_A15` 的 bit30/31。

```text
 1. 确保 SDIO 公共驱动已注册
    - 若 !w1_w1_sdio_driver_insmoded:
        w1_aml_w1_sdio_init(); msleep(10);
        轮询 w1_w1_sdio_after_porbe，最长 500*10ms=5s
 2. 等待 WiFi insmod 完成
    - while (w1_wifi_in_insmod) msleep(10)
 3. config_bt_pmu_reg(BT_PWR_ON):
    (a) 读 SDIO func1 0x231，置 bit5=1，写回（BT 保活）
    (b) 若 w1_host_wake_w1_req != NULL（WiFi 驱动已加载）:
          加锁 w1_aml_wifi_sdio_power_lock()
          while (w1_host_wake_w1_req() == 0) { msleep(10); }
          解锁 w1_aml_wifi_sdio_power_unlock()
        （先唤醒 WiFi FW，保证共用晶振/DPLL 就绪）
    (c) 读回 A12/A13/A14/A15/A16/A17/A18/A20/A22 备份并打印
    (d) 写 RG_BT_PMU_A14 = 0x1f
        （使能 BT 工作标志 work_flg，解除 xosc/bbpll/ao_iso/pmu mask 屏蔽）
    (e) 清 RG_BT_SDIO_PMU_HOST_REQ bit0
        （释放 PMU FSM，允许后续状态切换）
        msleep(10)
    (f) 写 RG_BT_PMU_A17 = 0x700（pwr_off_sw/hw 配置），msleep(1)
    (g) 写 RG_BT_PMU_A20 = 0x0（解除 RAM 断电），msleep(1)
    (h) 写 RG_BT_PMU_A18 = 0x1700（iso_en_sw/hw），msleep(1)
    (i) 写 RG_BT_PMU_A22 = 0x704（dev_reset_sw/hw），msleep(10)
    (j) 清除/设置 RG_BT_PMU_A12 的 bb_reset（bit6/7）做手动复位脉冲：
          v = A12 & ~0xc0
          v|0x80; msleep(1)
          v|0xc0; msleep(1)
          v|0x80; msleep(1)
          v|0x00; msleep(1)
    (k) 请求 PMU FSM 回到 PMU_PWR_OFF：
          v = read8(func1, 0x231)
          v |= (PMU_PWR_OFF<<1) | BIT(0)
          write8(func1, 0x231, v)
    (l) 释放 PMU FSM 请求：
          v = read8(func1, 0x231)
          v &= ~0x1f
          write8(func1, 0x231, v)
          msleep(20)
    (m) 轮询 (RG_BT_PMU_A15 & 0xf) 直到 == PMU_ACT_MODE(6)
          每轮 msleep(5)（死循环等待，无超时！）
    (n) 读回 A12-A22 打印 "after write"
    (o) 清 RG_BT_SDIO_PMU_HOST_REQ bit5（释放保活）
```

关键寄存器写入值速查：

| 顺序 | 寄存器 | 值 | 作用 |
|-----|--------|----|------|
| 1 | SDIO func1 `0x231` | `|= BIT(5)` | 保活 |
| 2 | `RG_BT_PMU_A14` | `0x1f` | 工作标志+解除 mask |
| 3 | SDIO func1 `0x231` | `&= ~BIT(0)` | 释放 FSM |
| 4 | `RG_BT_PMU_A17` | `0x700` | pwr_off |
| 5 | `RG_BT_PMU_A20` | `0x0` | 解除 RAM 掉电 |
| 6 | `RG_BT_PMU_A18` | `0x1700` | iso_en |
| 7 | `RG_BT_PMU_A22` | `0x704` | dev reset |
| 8 | `RG_BT_PMU_A12` | 手动脉冲 bit6/7 | bb reset |
| 9 | `0x231` | `|=(0<<1)|1` 然后 `&=~0x1f` | 置 PWR_OFF 再释放 |
| 10 | `RG_BT_PMU_A15` | 轮询到 `0x6` | 等待 ACT_MODE |

---

## 3. W1/W1U SDIO 下电时序（`config_bt_pmu_reg(false)`）

触发：`bt_aml_rmmod()` → `config_bt_pmu_reg(BT_PWR_OFF=0)`。

```text
 1. 读 SDIO func1 0x231，置 bit5=1（保活）
 2. 若 WiFi 驱动已加载则锁定并 w1_host_wake_w1_req() 等待唤醒完成
 3. 读 RG_BT_PMU_A16，置 bit30=1
    （禁止 BT FW 自动进入 power down）
 4. 读回 A12/A13/A14/A15/A16/A17/A18/A20/A22/A15/AON_A15 备份
 5. 清 A16 bit0，msleep(10)
 6. 清 A16 bit1，msleep(10)
 7. 若 A15 FSM == PMU_SLEEP_MODE(8)：
      读 A16，置 bit1=1，写回，msleep(10)（先唤醒）
 8. 清 A16 bit31（清除 BT 启用标志），msleep(1)
 9. 等待 A15 FSM 回到 PMU_ACT_MODE(6)：
      每 10ms 轮询，最多 50 次（500ms）
      超时后的 unlock 处理：读取当前 pmu_fsm = A15 & 0xf
        - 若 fsm == PMU_ACT_MODE，目标寄存器为 RG_BT_PMU_A11
        - 否则寄存器 = 0xf03000 + (pmu_fsm - 1)*4
        读该寄存器，写入 ((val & 0x7fffffff) + 1)
        （触发 PMU BND 计数以解锁卡住的 FSM），msleep(50)，break
10. 写 RG_BT_PMU_A12 =（之前读到的值）| 0xc0（bb reset 置位），msleep(1)
11. 写 RG_BT_PMU_A22 = 0x707，msleep(1)（reset）
12. 写 RG_BT_PMU_A18 = 0x1787，msleep(1)（iso）
13. 写 RG_BT_PMU_A20 = 0x0，msleep(1)
14. 写 RG_BT_PMU_A17 = 0x707，msleep(1)（pwr off）
15. 打印 A12-A22
16. 写 RG_BT_PMU_A14 = 0x0（清除 BT work flag/mask）
17. 请求 FSM 进入 PMU_SLEEP_MODE：
      v = read8(func1,0x231); v |= (8<<1)|BIT(0); write8
18. 清 SDIO func1 0x231 bit5（释放保活）
19. reg_config_complete = 1
```

> 注意：下电时 A16 处理顺序存在 bit30 置位（禁止掉电）、清 bit0/bit1、必要时置 bit1 唤醒、再清 bit31 的细节；这是为了避免 S3/L3 下 FW 拒绝关机。

---

## 4. W1U USB 上电/复位时序

文件：`w1u/w1u_usb_bt.c`。
W1U USB **没有** SDIO 的 PMU 初始化序列，芯片处于 "ROM boot / USB 从机" 状态，由软件复位和固件下载完成上电。

### 4.1 打开字符设备时的完整时序（`amlbt_char_open`）

```text
amlbt_check_usb()  // 确认 g_udev->state == USB_CONFIGURED
→ amlbt_read_word(REG_PMU_POWER_CFG)
→ amlbt_sw_reset():
     写 REG_DEV_RESET(0xf03058) = ((PHY|MAC|CPU)<<16) | (PHY|MAC|CPU)   // 0x00070007
     usleep(1000)
     写 REG_DEV_RESET = (CPU<<16) | CPU                                   // 0x00040004
→ amlbt_load_conf()          // 读取 aml_bt.conf
→ amlbt_load_firmware():
     1. request_firmware("aml/w1u_bt_fw_usb.bin")
     2. 解析头：iccm_size = u32[0], dccm_size = u32[1]
        （见 FIRMWARE 文档的偏移注意事项）
     3. 写 REG_RAM_PD_SHUTDWONW_SW(0xf03050) = 0（解除 RAM 掉电）
     4. amlbt_download_firmware():
          写 REG_DEV_RESET = ((CPU|MAC|PHY) << DEV_RESET_HW(0)) // 0x00000007
          以 4KB 块写 ICCM 到 0x00300000 + 0x40000 (BT_ICCM_AHB_BASE + ICCM_ROM_SIZE)
          以 4KB 块写 DCCM 到 0x00400000 (BT_DCCM_AHB_BASE)
     5. 读 REG_PMU_POWER_CFG，清 0xedffffff 后设置：
          (antenna << 28) | (bt_sink << 25) | (can_switch_SBT << 21)
     6. 读 RG_AON_A53，清 0xff7fffff 后设置 (system << 23)
→ amlbt_res_init(): 初始化 FIFO 指针、TX 队列、DRIVER_FW_STATUS bit1(INIT_FLAG)
→ 写 REG_DEV_RESET = 0  // 启动 BT CPU
→ amlbt_show_fw_debug_info(): 读 PMU 配置并连采 3 次 FW PC（0x200034 >> 6）
→ firmware_start = 1
→ amlbt_task_start() 启动 kthread aml_irq_task 轮询
```

`DRIVER_FW_STATUS`（W1U USB 为 `0x93d7fc`）：
- bit0 `SRAM_FD_DOWNLOAD_W`：驱动写入固件块后置位，等待 FW 清 0
- bit1 `SRAM_FD_INIT_FLAG`：驱动 FIFO 初始化期间置位（防止 FW 访问未就绪 FIFO）

### 4.2 W2 / W2L USB / SDIO / PCIe 的启动时序

- **W2 USB**：`amlbt_sw_reset()` 写 `((PHY|CPU)<<16)|(PHY|CPU)`（**不含 MAC**），msleep/usleep 1ms 后写 `(CPU<<16)|CPU`；随后 `load_firmware` → `download_firmware` → 配置寄存器 → 写 `REG_DEV_RESET = 0` 启动 CPU。
- **W2L USB**：`amlbt_sw_reset()` 写 `((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)`，1ms 后 `(CPU<<16)|CPU`。
- **W2 SDIO**：`fops_open` 中 `res_init` → `powersave_clear`（清 A24 bit26、bit27，置 bit24）→ `load_conf` → `load_firmware`：
  - 下载 ICCM/DCCM（边写边回读校验，4KB 块）
  - 写 `REG_DF_A194` bit0-1 isolation
  - 写 `REG_PMU_POWER_CFG` bit28-29 antenna / bit25 sink
  - 写 `RG_AON_A53`（pin_mux bit20、factory bit21、system bit23、BR/EDR digit gain bit0-15）
  - 写 `RG_AON_A59` bit0-1 fw_log
  - 写 `REG_DEV_RESET = 0` 启动 CPU
  - **注**：W2/W2L SDIO 芯片上电由 WiFi 驱动/`config_bt_pmu_reg` 或外部供电完成，BT SDIO 驱动仅做 reset + fw download + 状态位控制。
- **W2L SDIO**：在 `load_firmware` 前执行 reset 保持：
  ```
  write REG_DEV_RESET = ((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)
  usleep(1000)
  write REG_DEV_RESET = (CPU<<16)|CPU
  → 下载 → 配置 REG_DF_A194 / REG_FW_MODE / REG_PMU_POWER_CFG / RG_AON_A53 / RG_AON_A59
  → write REG_DEV_RESET = 0 启动 CPU → 读 0x200034 采样 PC
  ```
- **W2 PCIe**：`amlbt_pcie_fops_open` → `powersave_clear` → `load_firmware`：
  - 通过 `w2_aml_pci_write_for_bt(..., AML_ADDR_AON, REG_DEV_RESET)` 执行相同 reset 保持（`0x70007` → 1ms → `0x40004`）
  - 通过 `AML_ADDR_CPU` 域逐字（4 字节）写入 ICCM/DCCM，并逐字回读比对
  - 配置 isolation/fw_mode/PMU_POWER_CFG/AON_A53/AON_A59
  - 写 `REG_DEV_RESET = 0` 启动 CPU，延时采 PC 3 次

---

## 5. 低功耗与休眠/唤醒

### 5.1 AON 控制位语义汇总

| 位 | 含义 | 置位/清零位置 |
|----|------|--------------|
| `AON_A24/A52 bit24` | BT open/active 标志 | `powersave_clear` 置位；W2 SDIO close 清位 |
| `AON_A24/A52 bit25` | 禁止 FW 睡眠（唤醒时置 1，允许睡眠时清 0） | resume 置 1；suspend 清 0；W1U 旧 `powersave_clear`（#if 0）也有 |
| `AON_A24/A52 bit26` | suspend 标志 | suspend 置 1；resume/lateresume/close 清 0 |
| `AON_A24/A52 bit27` | shutdown 标志 | shutdown 置 1；powersave_clear 清 0（W2L 改用 `AON_A16 bit28`） |
| `AON_A17 bit29` | FW 唤醒完成（FW 清 0） | resume 时循环读取直到 0，超时 50ms×重试 |
| `AON_A17 bit5/6` | 唤醒源的 POWER/NETFLIX 键 | GPIO IRQ 触发 `amlbt_wake_func` 读取并清位 |
| `RG_BT_PMU_A16 bit0/bit1` | 唤醒 FW 的控制 | `amlbt_wake_fw()`：清 bit0、置 bit1 |
| `RG_BT_PMU_A16 bit31` | BT power/enable 状态（WiFi 互检） | 下电清 bit31；加载配置时设置/检查 |
| `RG_BT_PMU_A16 bit30` | 禁止 FW 进入 power down（下电保护） | 下电开始时置 1，下电最后清位 |

### 5.2 `amlbt_wake_fw()` 逻辑（W1U/W2/W2L USB）

```c
read RG_BT_PMU_A16
v &= ~BIT(0);
v |=  BIT(1);
write RG_BT_PMU_A16, v;
read 回读确认;
```

`amlbt_fw_pmu_sleep_get()` 判定：`(RG_BT_PMU_A15 & 0xf)` 为 `PMU_SLEEP_MODE(8)` 或 `PMU_ACT_SLEEP(7)` 时为 "在睡眠"。

### 5.3 `powersave_clear()`（打开设备时清除低功耗标志）

| 平台 | 操作 |
|------|------|
| W1U USB | `amlbt_char_open()` 中调用 `amlbt_powersave_clear()` 的代码已被注释（旧完整版位于 `#if 0`：置 `RG_AON_A52` bit24、清 bit27/bit26、唤醒 FW、等待 `AON_A55` bit29）；实际清 `AON_A52 bit26` 在 `amlbt_lateresume()` 中完成 |
| W1U SDIO | `fops_open()` 清 `RG_AON_A52 bit26` |
| W2 USB / SDIO / PCIe | `AON_A24`：置 bit24，清 bit27，清 bit26；若 PMU 在睡眠则 `wake_fw()`；等待 `AON_A17 bit29 == 0`（最多 50×20ms） |
| W2L USB/SDIO | `AON_A24`：置 bit24，清 **`AON_A16 bit28`**，清 bit26；若 PMU 睡眠则 `wake_fw()`；等待 `AON_A17 bit29 == 0` |

### 5.4 内核挂起/恢复流程（以 W2/W2L SDIO 为例）

**suspend**（`platform_driver.suspend`）：
```text
if (g_wifi_pm.bus_suspend_cnt == 0) {
    amlbt_write_rclist_to_firmware();      // 将 RC 列表/MAC 等写入 FW 共享内存
    amlbt_aon_addr_bit_set(RG_AON_A24, 26); // suspend 标志
    amlbt_aon_addr_bit_clr(RG_AON_A24, 25); // 允许 FW 睡眠
}
irq_handle = 0;
```

**resume**：
```text
if (g_wifi_pm.bus_suspend_cnt != 0) {
    // 推迟到 resume_wq（部分版本注释掉 queue_work；W2L 检查 drv_suspend_cnt）
} else {
    amlbt_aon_addr_bit_set(RG_AON_A24, 25); // 禁止 FW 睡眠
    usleep(1000);
wake_retry:
    if (amlbt_fw_pmu_sleep_get()) { usleep(1000); amlbt_wake_fw(); }
    wait_cnt=0;
    do {
        reg = get(AON_A17, 29);
        usleep(10000);
        if (wait_cnt++ > 5) {            // 50ms
            if (retry_cnt++ < 3) goto wake_retry;
            break;
        }
    } while (reg);
    amlbt_clear_rclist_from_firmware();
    if (get_resume_method() 不是 BT_WAKEUP/REMOTE_WAKEUP/REMOTE_CUS_WAKEUP)
        irq_handle = 1;                  // 允许 GPIO 唤醒事件上报
}
```

**close**（SDIO W2）：
```text
amlbt_show_fw_debug_info();
amlbt_sdio_res_deinit();
amlbt_aon_addr_bit_clr(RG_AON_A24, 24);  // 关闭 BT open 标志
amlbt_sdio_write_word(RG_AON_A15, 0);    // 清 debug/coex 状态
amlbt_sdio_unregister();
```
W2L SDIO close 只清 `AON_A24 bit26`。

**shutdown**：
```c
amlbt_write_rclist_to_firmware();
amlbt_aon_addr_bit_set(RG_AON_A24, 27);   // W2 SDIO
// W2L USB 额外：amlbt_aon_addr_bit_set(RG_AON_A16, 28)
```

**W1U SDIO suspend/resume**（较早且更简单）：
- suspend：`irq_handle=0; amlbt_write_rclist_to_firmware(); A52 bit26=1`
- resume：`irq_handle` 根据 `get_resume_method()` 设置；`early_suspend/lateresume` 中 `lateresume` 清 `A52 bit26`、`irq_handle=0`
- shutdown：写 rclist 到 FW；不置 shutdown 位（注释掉）

**W1U/W2/W2L USB 的 suspend/resume**：
- W1U USB 平台驱动 `.suspend`：
  ```text
  down_interruptible(&sr_sem)
  suspend_value = 1
  set BT_DRV_STATE_SUSPEND_ENTRY
  ```
  主循环 `amlbt_drv_state_process()` 处理：
  - `SUSPEND_ENTRY`：`amlbt_suspend_fw()`（写 rclist → 置 `AON_A52 bit26`，W2/W2L 版本还会清 bit25 允许 FW 睡眠）→ 清 `SUSPEND_ENTRY`、置 `SUSPEND`、`ret=BT_DRV_SUSPEND`；失败置 `RECOVERY`；最后 `up(&sr_sem)`
  - `SUSPEND`：返回 `BT_DRV_SUSPEND`，主循环按 `polling_time` 休眠
  - `RESUME`：`amlbt_resume_fw()`（W2/W2L 版本等待 WiFi `bus_suspend_cnt == 0` 且 USB 已配置；置 `AON_A24 bit25` 禁止睡眠；按需 `wake_fw()`；等待 `AON_A17 bit29` 清零；清 rclist）；成功清 RESUME、`up(&sr_sem)`、`msleep(1000)`
  - `RECOVERY`：设置 `usb_irq_task_quit=1`，唤醒等待队列并完成 `comp`，返回 `BT_DRV_CLOSED`
- W1U USB 平台 `.resume`：`down_interruptible(&sr_sem)` → `suspend_value=0` → 置 `BT_DRV_STATE_RESUME`、清 `SUSPEND`；`#ifdef CONFIG_AMLOGIC_GX_SUSPEND` 下若 `get_resume_method()` 既非 `REMOTE_WAKEUP` 也非 `BT_WAKEUP/REMOTE_CUS_WAKEUP`，置 `input_key=1`（唤醒后通过 USB 读取 AON_A17 上报按键）
- W1U USB 的 `early_suspend` 回调 `amlbt_earlysuspend` 为空；`amlbt_lateresume` 在 `firmware_start && !RECOVERY` 时等待 `BT_DRV_RESUME`（最多 100×10ms）后清 `RG_AON_A52 bit26`，并设置 `input_key=0`。

### 5.5 WiFi 与 BT 的电源/挂起握手

WiFi 驱动（`w2-aml/aml_drv/aml_bus/usb_common.c` 的 `auc_suspend`）：
- 若 `RG_BT_PMU_A16 bit31 == 1`（BT 已打开），等待 BT 驱动把 `RG_AON_A24 bit25` 清零，最多等待 **8 秒**；
- 若超时或发生 bus_err/is_recy_ongoing 则提前返回；
- 然后再等待 WiFi 自身 `drv_suspend_cnt`（最多 12 秒）；
- 最终置 `bus_suspend_cnt = 1`。

因此 BT 驱动在 USB suspend 中 `amlbt_suspend_fw()` 清 `AON_A24 bit25` 是 WiFi 进入 suspend 的前置条件；反之 BT resume 时若 `bus_suspend_cnt != 0` 会等待（或使用 resume 工作队列）。

`usb_common.c` 的 `auc_shutdown` 会依次调用 `g_bt_shutdown_func`（BT 驱动注册的 `amlbt_shutdown_func`：写 rclist + 置 shutdown 位）与 WiFi 的 `lp_shutdown_func`，再写 `RG_AON_A16 bit28` 通知 FW WiFi 将 shutdown。

### 5.6 唤醒源与按键上报

- DT 节点 `aml_bt` 的 `btwakeup-gpios`（`of_get_named_gpio`）注册下降沿中断 `IRQF_TRIGGER_FALLING`。
- IRQ 处理只做 `schedule_work(&wake_work)`，避免在中断上下文做 SDIO 访问。
- work 中读取 `RG_AON_A17`（W2/W2L/W1U SDIO）或通过 USB EP 读取 `RG_AON_A17`：
  - bit5 = POWER 键：清 bit5 → `input_event(KEY_POWER)` 按下/抬起
  - bit6 = NETFLIX 键：清 bit6 → `input_event(KEY_NETFLIX)`
  - 同时清 `irq_handle`
- 输入设备名 `input_btdrv`，总线类型 `BUS_ISA`。
- 2024 `amlbt.c` 的 `amlbt_usb_read_word` 在总线错误期间会等待 `0xa10004 == 0x1b8e`，并在恢复时置 `bt_recovery=1`（见 `amlbt_usb_write_word` 等）。

---

## 6. 复位与错误恢复

### 6.1 `REG_DEV_RESET` 位编码

```c
#define BIT_PHY   1        /* bit0 */
#define BIT_MAC   (1 << 1) /* bit1 */
#define BIT_CPU   (1 << 2) /* bit2 */
#define DEV_RESET_HW 0
#define DEV_RESET_SW 16
```

- 高 16 位（bit16-18）是写使能，低 16 位（bit0-2）是复位值。
- `((BIT_PHY|BIT_MAC|BIT_CPU)<<16) | (BIT_PHY|BIT_MAC|BIT_CPU)` = `0x00070007`：同时复位 PHY/MAC/CPU。
- `((BIT_CPU)<<16) | BIT_CPU` = `0x00040004`：仅保持 CPU 复位（下载时使用）。
- 写 `0`：释放全部复位，启动 CPU。
- 写 `(BIT_CPU|BIT_MAC|BIT_PHY) << DEV_RESET_HW` = `0x7`：硬件复位（W1U 下载时在 CPU 启动前写入）。

### 6.2 USB 总线错误/恢复状态

- `struct aml_bus_state_detect { bus_err; is_drv_load_finished; bus_reset_ongoing; is_load_by_timer; is_recy_ongoing; timer; detect_work; insmod_drv; }`
- `amlbt_check_usb()`：等待 `g_udev->state == USB_CONFIGURED`；超时/失败时置 `BT_DRV_STATE_RECOVERY`。
- `amlbt_irq_task()` 遇到 USR/数据长度异常或轮询失败置 `BT_DRV_STATE_RECOVERY`，完成 `comp`，退出线程；`amlbt_drv_state_process()` 检测 RECOVERY 后 quit。
- 2024 `amlbt.c`：读写寄存器前检查 `bus_state_detect.bus_err || bus_reset_ongoing`，恢复时等待 `0xa10004 == 0x1b8e` 并设置 `bt_recovery=1`；用户态 hciattach 关闭再打开字符设备可触发重新下载。

---

## 7. 电源相关调试信息

`amlbt_show_fw_debug_info()` 普遍存在：
- 读 `REG_PMU_POWER_CFG (0xf03040)` 打印
- 间隔 10ms 连读 3 次 `REG_FW_PC (0x200034)`，取值 `>> 6` 打印 PC1/PC2/PC3
- W2L SDIO/PCIe 还会读 `0xf02078` / `RG_PMU_A16` 辅助诊断

WiFi 侧共存辅助检查（`w1-aml/project_w1/vmac/wifi_drv_main.c` 的 `drv_intr_bt_info_change`）：
读取 `RG_BT_PMU_A16` 和 `RG_PMU_A16` 的 bit31，判断 coex 是否工作并调整 A-MPDU 聚合数。

`hciattach`/`aml_multibt` 用户态：
- `amlbt_get_random_addr()` 从 `/dev/urandom` 生成 MAC；
- 通过 rfkill `bt-dev/state` 写 `1`/`0` 控制蓝牙电源；
- 通过 `/dev/wifi_power` 的 `CLR_BT_POWER_BIT` ioctl 清除 WiFi 的 BT 电源位（非 w2_s、非 PCIe 且 `POWER_EVENT_RESET` 时）。
