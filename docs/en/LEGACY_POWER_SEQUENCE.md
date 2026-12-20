# Amlogic Legacy BT Driver Power-On Sequence / Power Management Details

This document describes the power-on, reset, power-off, suspend/resume, and shutdown flows in the legacy `aml_bt/` driver. Core source locations:

- `aml_bt/aml_bt/sdio_driver_bt/bt_hal_plateform.c`: `config_bt_pmu_reg()` (complete W1/W1U SDIO power-on/power-off sequence)
- `aml_bt/aml_bt/w1u/w1u_usb_bt.c`, `w2/w2_usb_bt.c`, `w2l/w2l_usb_bt.c`: USB power-on/reset/power state
- `aml_bt/aml_bt/w1u/w1u_sdio_bt.c`, `w2/w2_sdio_bt.c`, `w2l/w2l_sdio_bt.c`: SDIO power management/wakeup
- `aml_bt/aml_bt/w2/w2_pcie_bt.c`: PCIe power path
- `w1-aml/project_w1/common/chip_bt_pmu_reg.h`, `w2-aml/common/chip_bt_pmu_reg.h`, `w2-aml/common/chip_intf_reg.h`: register bit-field definitions
- `aml_bt/aml_bt/aml_hciattach/aml_multibt.c`: user-space rfkill/`/dev/wifi_power` power control

---

## 1. Registers and State Machine Basics

### 1.1 BT PMU Registers (base address `0xf03000`)

Key registers used by the legacy driver (word offsets and fields, from `chip_bt_pmu_reg.h`):

| Macro / Driver Constant | Address | Fields and Meaning |
|--------------|------|-----------|
| `RG_BT_PMU_A11` | `0xf0302c` | `rg_pmu_start_cpu_bnd[30:0]`, `rg_pmu_start_cpu_man[31]`; when `pmu_fsm==PMU_ACT_MODE`, used to trigger the BND to unlock the FSM |
| `RG_BT_PMU_A12` | `0xf03030` | Fields: `rg_rtc_mode_val/man[0:1]`, `rg_osc_mode_val/man[2:3]`, `rg_gated_mode_val/man[4:5]`, `rg_bb_reset_val/man[6:7]`, `rg_iso_en_m_val/man[8:9]`, `rg_wake_int_val/man[10:11]`, `rg_start_cpu_val/man[12:13]`, `rg_ana_osc_val/man[14:15]`, `rg_ana_dpll_val/man[16:17]`, `rg_efuse_read_val/man[18:19]` |
| `RG_BT_PMU_A13` | `0xf03034` | `rg_pmu_power_en_th[15:0]`, `rg_pmu_power_en_val[30]`, `rg_pmu_power_en_man[31]` |
| `RG_BT_PMU_A14` | `0xf03038` | bit0 `rg_pmu_work_flg` (BT work flag/coexistence flag), bit1 `rg_pmu_ana_xosc_msk`, bit2 `rg_pmu_ana_dpll_msk`, bit3 `rg_pmu_power_en_msk`, bit4 `rg_pmu_aon_iso_en_msk` |
| `RG_BT_PMU_A15` | `0xf0303c` | bit[3:0] `ro_pmu_cur_obs`, i.e. **current PMU FSM state** (read-only) |
| `RG_BT_PMU_A16` | `0xf03040` | 32-bit `rg_pmu_power_cfg`: bit0/bit1 are power control; bit30 is used to prevent FW from entering power down (W1/W1U/W2); bit31 indicates BT is powered on/enabled (mutual check between WiFi driver and BT); bit18-26 are coexistence status bits (see `w2-aml/aml_drv/aml_msg_rx.h`) |
| `RG_BT_PMU_A17` | `0xf03044` | `rg_pwr_off_sw[7:0]`, `rg_pwr_off_hw[15:8]` (write `0x700` for power-on, write `0x707` for power-off, etc.) |
| `RG_BT_PMU_A18` | `0xf03048` | `rg_iso_en_sw[7:0]`, `rg_iso_en_hw[15:8]` (write `0x1700` for power-on, write `0x1787` for power-off) |
| `RG_BT_PMU_A19` | `0xf0304c` | `ro_pwrup_ack[7:0]` |
| `RG_BT_PMU_A20` | `0xf03050` | `rg_ram_pd_shutdown_sw` (write `0x0` for power-on; `REG_RAM_PD_SHUTDWONW_SW` is at the same address `0xf03050`) |
| `RG_BT_PMU_A22` | `0xf03058` | `rg_dev_reset_sw[7:0]`, `rg_dev_reset_hw[15:8]` (write `0x704` for power-on, `0x707` for power-off, `0x707` for reset) |
| `REG_DEV_RESET` | `0xf03058` | **Same address as A22**. The high 16 bits are the SW write mask; the low 16 bits are the value; bit0=PHY, bit1=MAC, bit2=CPU (`BIT_PHY=1`, `BIT_MAC=1<<1`, `BIT_CPU=1<<2`) |
| `REG_PMU_POWER_CFG` | `0xf03040` | Same address as A16. bit28-29 `BT_RF_NUM` (number of antennas), bit25 `BT_SINK_MODE` |
| `REG_FW_MODE` | `0xf000e0` | bit[1:0] firmware mode (1=bt only, 2=15p4 only, 3=both) |
| `REG_FW_PC` | `0x200034` | FW PC sampling (shift right by 6 bits), used for debugging/confirming firmware startup |

### 1.2 PMU FSM States (`RG_BT_PMU_A15 & 0xf`)

```c
#define PMU_PWR_OFF       0x0
#define PMU_PWR_XOSC      0x1
#define PMU_XOSC_WAIT     0x2
#define PMU_XOSC_DPLL     0x3
#define PMU_DPLL_WAIT     0x4
#define PMU_DPLL_ACT      0x5
#define PMU_ACT_MODE      0x6   /* normal operating state */
#define PMU_ACT_SLEEP     0x7
#define PMU_SLEEP_MODE    0x8   /* deep sleep */
#define PMU_SLEEP_WAKE    0x9
#define PMU_WAKE_WAIT     0xa
#define PMU_WAKE_XOSC     0xb
```

Power-on success criterion: `(A15 & 0xf) == PMU_ACT_MODE (0x6)`.

### 1.3 AON / INTF Registers (base address `0xf00000`)

| Macro | Address | How the Legacy Driver Uses It |
|----|------|---------------|
| `RG_AON_A15` | `0xf0003c` | `sdio_bt` probe clears bit30/31; `sdio_bt` suspend sets bit31; resume clears bit31 (wakeup source detection). `amlbt_sdio_remove` writes 0 |
| `RG_AON_A16` | `0xf00040` | W2L (and some W2) use bit28 as the shutdown flag; the WiFi side also uses `AON_A16 bit28` to notify WiFi shutdown |
| `RG_AON_A17` | `0xf00044` | bit29 **FW wakeup complete flag** (cleared to 0 by FW); bit5 = POWER key event, bit6 = NETFLIX key event (detected and cleared after GPIO wakeup) |
| `RG_AON_A24` | `0xf00060` | BT<->FW control register used by W2/W2L: bit24 BT open/active flag; bit25 disable FW sleep (1=disable, 0=allow); bit26 suspend flag; bit27 shutdown flag |
| `RG_AON_A52` | `0xf000d0` | Newer register layout for W1U (same function as A24): bit24 open, bit25 disable sleep, bit26 suspend, bit27 shutdown |
| `RG_AON_A53` | `0xf000d4` | Firmware configuration register: bit8-15 EDR digit gain, bit0-7 BR digit gain (W2/W2L code actually writes `edr<<8 \| br`); bit20 pin_mux, bit21 factory, bit23 system; bit14 is used in the WiFi driver for "prevent fw sleep" (`aml_platform.h`) |
| `RG_AON_A55` | `0xf000dc` | In older commented-out W1U code, bit29 is used to wait for BT wake done (not enabled) |
| `RG_AON_A59` | `0xf000ec` | bit[1:0] FW log level (`fw_log`) |

> There is a generation difference in register naming between "A52 vs A24": `w1u` code uses `RG_AON_A52`, while `w2/w2l` code uses `RG_AON_A24`; W2L's shutdown status bit uses `RG_AON_A16 bit28`. During porting, the correct register must be selected per chip platform and cannot simply be unified.

### 1.4 BT PMU Request Register in the SDIO Control Domain

W1/W1U SDIO power-on uses the SDIO Function1 byte address:

```c
#define RG_BT_SDIO_PMU_HOST_REQ   0x231   /* SDIO func1 cmd52 address */
#define RG_SDIO_PMU_STATUS        0x23c
```

- `RG_BT_SDIO_PMU_HOST_REQ`:
  - bit5: WiFi/BT keep-alive flag (set to 1 at the start of power-on, cleared to 0 at the end of the power-on/power-off flow)
  - bit0: PMU FSM request valid bit (1=write state request, 0=release)
  - bit[4:1]: requested target PMU state value (`PMU_PWR_OFF=0` / `PMU_SLEEP_MODE=8`, etc.)

---

## 2. W1/W1U SDIO Power-On Sequence (`config_bt_pmu_reg(true)`)

File: `aml_bt/aml_bt/sdio_driver_bt/bt_hal_plateform.c:36`.
Call chain: `bt_aml_insmod()` -> `bt_aml_sdio_init()` -> `config_bt_pmu_reg(BT_PWR_ON=1)`.
Prerequisite: `bt_aml_insmod()` has already been called during the `sdio_bt` platform driver probe, and bit30/31 of `RG_AON_A15` have been cleared.

```text
 1. Ensure the shared SDIO driver is registered
    - if !w1_w1_sdio_driver_insmoded:
        w1_aml_w1_sdio_init(); msleep(10);
        poll w1_w1_sdio_after_porbe, up to 500*10ms=5s
 2. Wait for WiFi insmod to complete
    - while (w1_wifi_in_insmod) msleep(10)
 3. config_bt_pmu_reg(BT_PWR_ON):
    (a) read SDIO func1 0x231, set bit5=1, write back (BT keep-alive)
    (b) if w1_host_wake_w1_req != NULL (WiFi driver loaded):
          lock w1_aml_wifi_sdio_power_lock()
          while (w1_host_wake_w1_req() == 0) { msleep(10); }
          unlock w1_aml_wifi_sdio_power_unlock()
        (wake WiFi FW first to ensure the shared crystal/DPLL is ready)
    (c) read back and back up A12/A13/A14/A15/A16/A17/A18/A20/A22 and print them
    (d) write RG_BT_PMU_A14 = 0x1f
        (enable BT work flag work_flg, clear xosc/bbpll/ao_iso/pmu mask)
    (e) clear RG_BT_SDIO_PMU_HOST_REQ bit0
        (release PMU FSM so subsequent state transitions are allowed)
        msleep(10)
    (f) write RG_BT_PMU_A17 = 0x700 (pwr_off_sw/hw config), msleep(1)
    (g) write RG_BT_PMU_A20 = 0x0 (release RAM power-down), msleep(1)
    (h) write RG_BT_PMU_A18 = 0x1700 (iso_en_sw/hw), msleep(1)
    (i) write RG_BT_PMU_A22 = 0x704 (dev_reset_sw/hw), msleep(10)
    (j) clear/set bb_reset (bit6/7) of RG_BT_PMU_A12 to generate a manual reset pulse:
          v = A12 & ~0xc0
          v|0x80; msleep(1)
          v|0xc0; msleep(1)
          v|0x80; msleep(1)
          v|0x00; msleep(1)
    (k) request PMU FSM return to PMU_PWR_OFF:
          v = read8(func1, 0x231)
          v |= (PMU_PWR_OFF<<1) | BIT(0)
          write8(func1, 0x231, v)
    (l) release PMU FSM request:
          v = read8(func1, 0x231)
          v &= ~0x1f
          write8(func1, 0x231, v)
          msleep(20)
    (m) poll (RG_BT_PMU_A15 & 0xf) until == PMU_ACT_MODE(6)
          each round msleep(5) (infinite loop wait, NO timeout!)
    (n) read back A12-A22 and print "after write"
    (o) clear RG_BT_SDIO_PMU_HOST_REQ bit5 (release keep-alive)
```

Quick reference of key register write values:

| Order | Register | Value | Purpose |
|-----|--------|----|------|
| 1 | SDIO func1 `0x231` | `\|= BIT(5)` | keep-alive |
| 2 | `RG_BT_PMU_A14` | `0x1f` | work flag + unmask |
| 3 | SDIO func1 `0x231` | `&= ~BIT(0)` | release FSM |
| 4 | `RG_BT_PMU_A17` | `0x700` | pwr_off |
| 5 | `RG_BT_PMU_A20` | `0x0` | release RAM power-down |
| 6 | `RG_BT_PMU_A18` | `0x1700` | iso_en |
| 7 | `RG_BT_PMU_A22` | `0x704` | dev reset |
| 8 | `RG_BT_PMU_A12` | manual pulse bit6/7 | bb reset |
| 9 | `0x231` | `\|=(0<<1)\|1` then `&=~0x1f` | set PWR_OFF then release |
| 10 | `RG_BT_PMU_A15` | poll until `0x6` | wait for ACT_MODE |

---

## 3. W1/W1U SDIO Power-Off Sequence (`config_bt_pmu_reg(false)`)

Trigger: `bt_aml_rmmod()` -> `config_bt_pmu_reg(BT_PWR_OFF=0)`.

```text
 1. read SDIO func1 0x231, set bit5=1 (keep-alive)
 2. if WiFi driver is loaded, lock and wait for wakeup completion via w1_host_wake_w1_req()
 3. read RG_BT_PMU_A16, set bit30=1
    (prevent BT FW from automatically entering power down)
 4. read back and back up A12/A13/A14/A15/A16/A17/A18/A20/A22/A15/AON_A15
 5. clear A16 bit0, msleep(10)
 6. clear A16 bit1, msleep(10)
 7. if A15 FSM == PMU_SLEEP_MODE(8):
      read A16, set bit1=1, write back, msleep(10) (wake up first)
 8. clear A16 bit31 (clear BT enable flag), msleep(1)
 9. wait for A15 FSM to return to PMU_ACT_MODE(6):
      poll every 10ms, up to 50 times (500ms)
      unlock handling after timeout: read current pmu_fsm = A15 & 0xf
        - if fsm == PMU_ACT_MODE, target register is RG_BT_PMU_A11
        - otherwise register = 0xf03000 + (pmu_fsm - 1)*4
        read that register, write ((val & 0x7fffffff) + 1)
        (trigger a PMU BND count to unlock the stuck FSM), msleep(50), break
10. write RG_BT_PMU_A12 = (previously read value) | 0xc0 (set bb reset), msleep(1)
11. write RG_BT_PMU_A22 = 0x707, msleep(1) (reset)
12. write RG_BT_PMU_A18 = 0x1787, msleep(1) (iso)
13. write RG_BT_PMU_A20 = 0x0, msleep(1)
14. write RG_BT_PMU_A17 = 0x707, msleep(1) (pwr off)
15. print A12-A22
16. write RG_BT_PMU_A14 = 0x0 (clear BT work flag/mask)
17. request FSM enter PMU_SLEEP_MODE:
      v = read8(func1,0x231); v |= (8<<1)|BIT(0); write8
18. clear SDIO func1 0x231 bit5 (release keep-alive)
19. reg_config_complete = 1
```

> Note: During power-off, the A16 handling order has specific details: set bit30 (prevent power down), clear bit0/bit1, set bit1 to wake up if necessary, and then clear bit31; this avoids FW refusing to power off under S3/L3.

---

## 4. W1U USB Power-On/Reset Sequence

File: `w1u/w1u_usb_bt.c`.
W1U USB does **not** have the SDIO PMU initialization sequence; the chip is in the "ROM boot / USB slave" state, and power-on is completed by software reset and firmware download.

### 4.1 Complete Sequence When Opening the Character Device (`amlbt_char_open`)

```text
amlbt_check_usb()  // confirm g_udev->state == USB_CONFIGURED
-> amlbt_read_word(REG_PMU_POWER_CFG)
-> amlbt_sw_reset():
     write REG_DEV_RESET(0xf03058) = ((PHY|MAC|CPU)<<16) | (PHY|MAC|CPU)   // 0x00070007
     usleep(1000)
     write REG_DEV_RESET = (CPU<<16) | CPU                                   // 0x00040004
-> amlbt_load_conf()          // read aml_bt.conf
-> amlbt_load_firmware():
     1. request_firmware("aml/w1u_bt_fw_usb.bin")
     2. parse header: iccm_size = u32[0], dccm_size = u32[1]
        (see the offset caveat in the FIRMWARE document)
     3. write REG_RAM_PD_SHUTDWONW_SW(0xf03050) = 0 (release RAM power-down)
     4. amlbt_download_firmware():
          write REG_DEV_RESET = ((CPU|MAC|PHY) << DEV_RESET_HW(0)) // 0x00000007
          write ICCM in 4KB chunks to 0x00300000 + 0x40000 (BT_ICCM_AHB_BASE + ICCM_ROM_SIZE)
          write DCCM in 4KB chunks to 0x00400000 (BT_DCCM_AHB_BASE)
     5. read REG_PMU_POWER_CFG, clear 0xedffffff then set:
          (antenna << 28) | (bt_sink << 25) | (can_switch_SBT << 21)
     6. read RG_AON_A53, clear 0xff7fffff then set (system << 23)
-> amlbt_res_init(): initialize FIFO pointers, TX queues, DRIVER_FW_STATUS bit1(INIT_FLAG)
-> write REG_DEV_RESET = 0  // start BT CPU
-> amlbt_show_fw_debug_info(): read PMU config and sample FW PC 3 times in a row (0x200034 >> 6)
-> firmware_start = 1
-> amlbt_task_start() starts kthread aml_irq_task polling
```

`DRIVER_FW_STATUS` (`0x93d7fc` for W1U USB):
- bit0 `SRAM_FD_DOWNLOAD_W`: set by the driver after writing a firmware block, waiting for FW to clear it to 0
- bit1 `SRAM_FD_INIT_FLAG`: set while the driver is initializing FIFOs (to prevent FW from accessing unready FIFOs)

### 4.2 Startup Sequences for W2 / W2L USB / SDIO / PCIe

- **W2 USB**: `amlbt_sw_reset()` writes `((PHY|CPU)<<16)|(PHY|CPU)` (**without MAC**), after msleep/usleep 1ms writes `(CPU<<16)|CPU`; then `load_firmware` -> `download_firmware` -> configure registers -> write `REG_DEV_RESET = 0` to start CPU.
- **W2L USB**: `amlbt_sw_reset()` writes `((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)`, after 1ms writes `(CPU<<16)|CPU`.
- **W2 SDIO**: In `fops_open`, `res_init` -> `powersave_clear` (clear A24 bit26, bit27, set bit24) -> `load_conf` -> `load_firmware`:
  - download ICCM/DCCM (read-back verify while writing, 4KB chunks)
  - write `REG_DF_A194` bit0-1 isolation
  - write `REG_PMU_POWER_CFG` bit28-29 antenna / bit25 sink
  - write `RG_AON_A53` (pin_mux bit20, factory bit21, system bit23, BR/EDR digit gain bit0-15)
  - write `RG_AON_A59` bit0-1 fw_log
  - write `REG_DEV_RESET = 0` to start CPU
  - **Note**: W2/W2L SDIO chip power-on is performed by the WiFi driver/`config_bt_pmu_reg` or external power supply; the BT SDIO driver only does reset + fw download + status bit control.
- **W2L SDIO**: Before `load_firmware`, perform reset hold:
  ```
  write REG_DEV_RESET = ((PHY|MAC|CPU)<<16)|(PHY|MAC|CPU)
  usleep(1000)
  write REG_DEV_RESET = (CPU<<16)|CPU
  -> download -> configure REG_DF_A194 / REG_FW_MODE / REG_PMU_POWER_CFG / RG_AON_A53 / RG_AON_A59
  -> write REG_DEV_RESET = 0 to start CPU -> read 0x200034 to sample PC
  ```
- **W2 PCIe**: `amlbt_pcie_fops_open` -> `powersave_clear` -> `load_firmware`:
  - perform the same reset hold via `w2_aml_pci_write_for_bt(..., AML_ADDR_AON, REG_DEV_RESET)` (`0x70007` -> 1ms -> `0x40004`)
  - write ICCM/DCCM word by word (4 bytes) through the `AML_ADDR_CPU` domain, and read back and compare word by word
  - configure isolation/fw_mode/PMU_POWER_CFG/AON_A53/AON_A59
  - write `REG_DEV_RESET = 0` to start CPU, sample PC 3 times with delays

---

## 5. Low Power and Suspend/Resume

### 5.1 Summary of AON Control Bit Semantics

| Bit | Meaning | Where Set/Cleared |
|----|------|--------------|
| `AON_A24/A52 bit24` | BT open/active flag | set by `powersave_clear`; cleared by W2 SDIO close |
| `AON_A24/A52 bit25` | Disable FW sleep (set to 1 on wakeup, cleared to 0 when sleep allowed) | set on resume; cleared on suspend; also present in older W1U `powersave_clear` (`#if 0`) |
| `AON_A24/A52 bit26` | suspend flag | set on suspend; cleared on resume/lateresume/close |
| `AON_A24/A52 bit27` | shutdown flag | set on shutdown; cleared by powersave_clear (W2L uses `AON_A16 bit28` instead) |
| `AON_A17 bit29` | FW wakeup complete (cleared to 0 by FW) | on resume, loop-read until 0, timeout 50ms x retries |
| `AON_A17 bit5/6` | POWER/NETFLIX keys as wakeup sources | GPIO IRQ triggers `amlbt_wake_func` to read and clear the bits |
| `RG_BT_PMU_A16 bit0/bit1` | Wake FW control | `amlbt_wake_fw()`: clear bit0, set bit1 |
| `RG_BT_PMU_A16 bit31` | BT power/enable state (WiFi mutual check) | clear bit31 on power-off; set/check when loading configuration |
| `RG_BT_PMU_A16 bit30` | Prevent FW from entering power down (power-off protection) | set to 1 at the start of power-off, cleared at the end of power-off |

### 5.2 `amlbt_wake_fw()` Logic (W1U/W2/W2L USB)

```c
read RG_BT_PMU_A16
v &= ~BIT(0);
v |=  BIT(1);
write RG_BT_PMU_A16, v;
read back to confirm;
```

`amlbt_fw_pmu_sleep_get()` criterion: when `(RG_BT_PMU_A15 & 0xf)` is `PMU_SLEEP_MODE(8)` or `PMU_ACT_SLEEP(7)`, it is considered "sleeping".

### 5.3 `powersave_clear()` (Clear Low-Power Flags When Opening the Device)

| Platform | Operation |
|------|------|
| W1U USB | The call to `amlbt_powersave_clear()` in `amlbt_char_open()` has been commented out (the old complete version is under `#if 0`: set `RG_AON_A52` bit24, clear bit27/bit26, wake FW, wait for `AON_A55` bit29); the actual clearing of `AON_A52 bit26` is done in `amlbt_lateresume()` |
| W1U SDIO | `fops_open()` clears `RG_AON_A52 bit26` |
| W2 USB / SDIO / PCIe | `AON_A24`: set bit24, clear bit27, clear bit26; if PMU is sleeping, call `wake_fw()`; wait for `AON_A17 bit29 == 0` (up to 50x20ms) |
| W2L USB/SDIO | `AON_A24`: set bit24, clear **`AON_A16 bit28`**, clear bit26; if PMU is sleeping, call `wake_fw()`; wait for `AON_A17 bit29 == 0` |

### 5.4 Kernel Suspend/Resume Flow (Taking W2/W2L SDIO as an Example)

**suspend** (`platform_driver.suspend`):
```text
if (g_wifi_pm.bus_suspend_cnt == 0) {
    amlbt_write_rclist_to_firmware();      // write RC list/MAC etc. to FW shared memory
    amlbt_aon_addr_bit_set(RG_AON_A24, 26); // suspend flag
    amlbt_aon_addr_bit_clr(RG_AON_A24, 25); // allow FW sleep
}
irq_handle = 0;
```

**resume**:
```text
if (g_wifi_pm.bus_suspend_cnt != 0) {
    // defer to resume_wq (in some versions queue_work is commented out; W2L checks drv_suspend_cnt)
} else {
    amlbt_aon_addr_bit_set(RG_AON_A24, 25); // disable FW sleep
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
    if (get_resume_method() is not BT_WAKEUP/REMOTE_WAKEUP/REMOTE_CUS_WAKEUP)
        irq_handle = 1;                  // allow GPIO wakeup event reporting
}
```

**close** (SDIO W2):
```text
amlbt_show_fw_debug_info();
amlbt_sdio_res_deinit();
amlbt_aon_addr_bit_clr(RG_AON_A24, 24);  // clear BT open flag
amlbt_sdio_write_word(RG_AON_A15, 0);    // clear debug/coex status
amlbt_sdio_unregister();
```
W2L SDIO close only clears `AON_A24 bit26`.

**shutdown**:
```c
amlbt_write_rclist_to_firmware();
amlbt_aon_addr_bit_set(RG_AON_A24, 27);   // W2 SDIO
// extra for W2L USB: amlbt_aon_addr_bit_set(RG_AON_A16, 28)
```

**W1U SDIO suspend/resume** (older and simpler):
- suspend: `irq_handle=0; amlbt_write_rclist_to_firmware(); A52 bit26=1`
- resume: `irq_handle` is set according to `get_resume_method()`; in `early_suspend/lateresume`, `lateresume` clears `A52 bit26` and sets `irq_handle=0`
- shutdown: write rclist to FW; do not set the shutdown bit (commented out)

**W1U/W2/W2L USB suspend/resume**:
- W1U USB platform driver `.suspend`:
  ```text
  down_interruptible(&sr_sem)
  suspend_value = 1
  set BT_DRV_STATE_SUSPEND_ENTRY
  ```
  The main loop `amlbt_drv_state_process()` handles:
  - `SUSPEND_ENTRY`: `amlbt_suspend_fw()` (write rclist -> set `AON_A52 bit26`; W2/W2L versions also clear bit25 to allow FW sleep) -> clear `SUSPEND_ENTRY`, set `SUSPEND`, `ret=BT_DRV_SUSPEND`; on failure set `RECOVERY`; finally `up(&sr_sem)`
  - `SUSPEND`: return `BT_DRV_SUSPEND`, main loop sleeps according to `polling_time`
  - `RESUME`: `amlbt_resume_fw()` (W2/W2L versions wait for WiFi `bus_suspend_cnt == 0` and USB configured; set `AON_A24 bit25` to disable sleep; call `wake_fw()` as needed; wait for `AON_A17 bit29` to clear to 0; clear rclist); on success clear RESUME, `up(&sr_sem)`, `msleep(1000)`
  - `RECOVERY`: set `usb_irq_task_quit=1`, wake the wait queue and complete `comp`, return `BT_DRV_CLOSED`
- W1U USB platform `.resume`: `down_interruptible(&sr_sem)` -> `suspend_value=0` -> set `BT_DRV_STATE_RESUME`, clear `SUSPEND`; under `#ifdef CONFIG_AMLOGIC_GX_SUSPEND`, if `get_resume_method()` is neither `REMOTE_WAKEUP` nor `BT_WAKEUP/REMOTE_CUS_WAKEUP`, set `input_key=1` (after wakeup, read AON_A17 via USB to report keys)
- W1U USB's `early_suspend` callback `amlbt_earlysuspend` is empty; `amlbt_lateresume`, when `firmware_start && !RECOVERY`, waits for `BT_DRV_RESUME` (up to 100x10ms), then clears `RG_AON_A52 bit26` and sets `input_key=0`.

### 5.5 WiFi and BT Power/Suspend Handshake

WiFi driver (`w2-aml/aml_drv/aml_bus/usb_common.c`'s `auc_suspend`):
- If `RG_BT_PMU_A16 bit31 == 1` (BT is on), wait for the BT driver to clear `RG_AON_A24 bit25`, up to **8 seconds**;
- If it times out or bus_err/is_recy_ongoing occurs, return early;
- Then wait for WiFi's own `drv_suspend_cnt` (up to 12 seconds);
- Finally set `bus_suspend_cnt = 1`.

Therefore, the BT driver clearing `AON_A24 bit25` in `amlbt_suspend_fw()` during USB suspend is a prerequisite for WiFi to enter suspend; conversely, when BT resumes, if `bus_suspend_cnt != 0`, it waits (or uses the resume work queue).

`usb_common.c`'s `auc_shutdown` calls `g_bt_shutdown_func` in sequence (the `amlbt_shutdown_func` registered by the BT driver: write rclist + set shutdown bit) and WiFi's `lp_shutdown_func`, then writes `RG_AON_A16 bit28` to notify FW that WiFi is shutting down.

### 5.6 Wakeup Sources and Key Reporting

- The DT node `aml_bt`'s `btwakeup-gpios` (`of_get_named_gpio`) registers a falling-edge interrupt `IRQF_TRIGGER_FALLING`.
- The IRQ handler only does `schedule_work(&wake_work)` to avoid SDIO access in interrupt context.
- In the work handler, read `RG_AON_A17` (W2/W2L/W1U SDIO) or read `RG_AON_A17` via USB EP:
  - bit5 = POWER key: clear bit5 -> `input_event(KEY_POWER)` press/release
  - bit6 = NETFLIX key: clear bit6 -> `input_event(KEY_NETFLIX)`
  - also clear `irq_handle`
- Input device name `input_btdrv`, bus type `BUS_ISA`.
- The 2024 `amlbt.c`'s `amlbt_usb_read_word` waits for `0xa10004 == 0x1b8e` during bus errors, and sets `bt_recovery=1` during recovery (see `amlbt_usb_write_word` etc.).

---

## 6. Reset and Error Recovery

### 6.1 `REG_DEV_RESET` Bit Encoding

```c
#define BIT_PHY   1        /* bit0 */
#define BIT_MAC   (1 << 1) /* bit1 */
#define BIT_CPU   (1 << 2) /* bit2 */
#define DEV_RESET_HW 0
#define DEV_RESET_SW 16
```

- The high 16 bits (bit16-18) are write enables, and the low 16 bits (bit0-2) are reset values.
- `((BIT_PHY|BIT_MAC|BIT_CPU)<<16) | (BIT_PHY|BIT_MAC|BIT_CPU)` = `0x00070007`: reset PHY/MAC/CPU simultaneously.
- `((BIT_CPU)<<16) | BIT_CPU` = `0x00040004`: hold only the CPU in reset (used during download).
- Writing `0`: release all resets and start the CPU.
- Writing `(BIT_CPU|BIT_MAC|BIT_PHY) << DEV_RESET_HW` = `0x7`: hardware reset (written before CPU start during W1U download).

### 6.2 USB Bus Error/Recovery State

- `struct aml_bus_state_detect { bus_err; is_drv_load_finished; bus_reset_ongoing; is_load_by_timer; is_recy_ongoing; timer; detect_work; insmod_drv; }`
- `amlbt_check_usb()`: wait for `g_udev->state == USB_CONFIGURED`; on timeout/failure set `BT_DRV_STATE_RECOVERY`.
- When `amlbt_irq_task()` encounters a USR/data length anomaly or polling failure, it sets `BT_DRV_STATE_RECOVERY`, completes `comp`, and exits the thread; `amlbt_drv_state_process()` quits after detecting RECOVERY.
- 2024 `amlbt.c`: before reading/writing registers, check `bus_state_detect.bus_err || bus_reset_ongoing`; during recovery, wait for `0xa10004 == 0x1b8e` and set `bt_recovery=1`; user-space hciattach closing and reopening the character device can trigger a re-download.

---

## 7. Power-Related Debug Information

`amlbt_show_fw_debug_info()` is commonly present:
- read and print `REG_PMU_POWER_CFG (0xf03040)`
- read `REG_FW_PC (0x200034)` 3 times at 10ms intervals, take `>> 6`, and print PC1/PC2/PC3
- W2L SDIO/PCIe also reads `0xf02078` / `RG_PMU_A16` for auxiliary diagnosis

WiFi-side coexistence auxiliary check (`w1-aml/project_w1/vmac/wifi_drv_main.c`'s `drv_intr_bt_info_change`):
Read bit31 of `RG_BT_PMU_A16` and `RG_PMU_A16` to determine whether coexistence is working and adjust the A-MPDU aggregation count.

`hciattach`/`aml_multibt` user space:
- `amlbt_get_random_addr()` generates a MAC from `/dev/urandom`;
- control Bluetooth power by writing `1`/`0` to rfkill `bt-dev/state`;
- clear WiFi's BT power bit via the `CLR_BT_POWER_BIT` ioctl on `/dev/wifi_power` (when non-w2_s, non-PCIe, and `POWER_EVENT_RESET`).
