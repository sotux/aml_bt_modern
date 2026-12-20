# Amlogic Legacy BT Driver SDIO Transport Layer — Detailed Explanation

Files involved:

- W1/W1U shared SDIO bus driver: `aml_bt/aml_bt/sdio_driver_bt/{w1_sdio.c,w1_sdio.h,bt_hal_plateform.c,bt_hal_plateform.h,chip_*.h,rf_d_top_reg.h}`
- W1U SDIO BT driver: `aml_bt/aml_bt/w1u/w1u_sdio_bt.c`
- W2 SDIO BT driver: `aml_bt/aml_bt/w2/w2_sdio_bt.c`
- W2L SDIO BT driver: `aml_bt/aml_bt/w2l/w2l_sdio_bt.c`
- Userspace: `aml_hciattach/{hciattach.c,aml_multibt.c}` (the SDIO platform triggers power-up/patch via `/dev/stpbt`, HCI goes over UART)
- WiFi-side SDIO implementation (W2/W2L provide ops): `w2-aml/aml_drv/aml_bus/{w2_sdio.c,w2_sdio.h,sdio_common.c}`
- W1 WiFi-side SDIO: `w1-aml/project_w1/vmac/w1_sdio/w1_sdio.c`

---

## 1. Architecture and Role Division

```
Userspace hciattach
   │ open /dev/stpbt (or BTAML_fops)
   ▼
sdio BT platform driver (aml_bt)
   │  ┌─────────────────────────────────────────┐
   │  │ W1/W1U: w1u/w1u_sdio_bt.c                │
   │  │ W2/W2L: w2/*_sdio_bt.c / w2l/*_sdio_bt.c │
   │  └─────────────────────────────────────────┘
   │ calls g_hif_sdio_ops / w1_g_w1_hif_ops / w2_g_hif_sdio_ops
   ▼
WiFi SDIO common driver (physical bus owner, registers sdio_driver)
   │ CMD52/CMD53 + scatter-gather
   ▼
SDIO controller → shared BT/WiFi chip
```

### Important Facts

1. **The SDIO bus lifecycle is managed by the WiFi driver**:
   - W1/W1U: within `sdio_driver_bt`, `w1_sdio.c` provides `aml_w1_sdio_init()` to register the SDIO driver (`aml_sdio`); when the SDIO driver is not loaded, `bt_hal_plateform.c`'s `bt_aml_sdio_init()` actively calls `w1_aml_w1_sdio_init()` and waits for `w1_w1_sdio_after_porbe`.
   - W2/W2L: `w2_sdio_bt.c` depends on `w2_g_hif_sdio_ops` (registered and exported by `w2_sdio.c` in the `w2_comm` module); the BT driver only checks `g_sdio_driver_insmoded`/`g_sdio_wifi_bt_alive` when `/dev/stpbt` is opened, and calls `w2_aml_sdio_init()` if necessary.
2. **The legacy SDIO BT driver does not carry the HCI data plane**:
   - `w1u/w2/w2l_sdio_bt.c` only handle: power up/down, firmware/patch download, register configuration, low-power flag control, GPIO wakeup interrupt and key reporting, sysfs/character nodes.
   - HCI data goes over UART (`hciattach` attaches to `/dev/ttyS*` using the `"aml"` / `"aml_15p4"` protocol), with 15.4 demultiplexing handled by `coex_driver`'s `hci_uart_proto`.
3. **Firmware patches for W1U/W2L SDIO**: W1U downloads the 15KB additional ICCM; W2/W2L download the full ICCM/DCCM.
4. **`/dev/stpbt`**: `AML_BT_NOTE` / `BT_DEVICE_PATH`; opening it triggers power/firmware initialization in `fops_open`; `sdio_driver_bt` additionally has a `BT_sdiodev` character device used only for checking the `reg_config_complete` state.

---

## 2. SDIO Function Planning

The legacy chip SDIO interface partitions functions in a proprietary way (`common.h` comments and `w1_sdio.c`/`w2_sdio.c` implementations):

| Function | Purpose (defined in W1/W1U `common.h`) | Actual access functions |
|----------|-------------------------------|--------------|
| Func0 | CCCR / standard SDIO common registers, CMD52 | `hi_self_define_domain_func0_read8/write8` |
| Func1 | Custom register domain (CMD52/CMD53), `RG_BT_SDIO_PMU_HOST_REQ`, `RG_SCFG_FUNCxBADDRA`, `RG_SDIO_IF_MISC_CTRL`, etc. | `hi_self_define_domain_read/write8/32` |
| Func2 | Random RAM access (W2 WiFi FW/RAM download channel) | `hi_random_word_read/write`, `hi_random_ram_read/write` (used by W2) |
| Func3 | SRAM access | `hi_sram_word_read/write`, `hi_sram_read/write` |
| Func4 | TX buffer | `hi_tx_buffer_write/read` |
| Func5 | RX desc (in W1/W1U, **BT SRAM/register access uses Func5**) | `bt_hi_read_sram/write_sram` (W1 `w1_sdio.c` calls `SDIO_FUNC5`), `RG_SCFG_FUNC5_BADDR_A` |
| Func6 | RX buffer | `hi_rx_buffer_read` (with scatter support) |
| Func7 | BT dedicated (in W2/W2L, BT SRAM/register access uses Func7) | `bt_hi_read_sram/write_sram/read_word/write_word` (W2 `w2_sdio.c` calls `SDIO_FUNC7`), `RG_SCFG_FUNC7_BADDR_A` |

> Note: `common.h` comments say "func5 for rxdesc / func7 for bt", while W1/W1U's actual `bt_hi_read_sram` uses `SDIO_FUNC5` and W2/W2L uses `SDIO_FUNC7`. Modern implementations must distinguish by chip family.

### 2.1 SDIO Access Primitives (`w1_sdio.c`)

- **CMD52 single byte**: `_aml_w1_sdio_request_byte(func_num, write, reg_addr, byte)`
  - `sdio_claim_host(func)` → `sdio_writeb` / `sdio_readb` → `sdio_release_host`; entire sequence guarded by `AML_W1_BT_WIFI_MUTEX_ON/OFF` (`wifi_bt_sdio_mutex`).
- **CMD53 buffer**: `_aml_w1_sdio_request_buffer(func_num, fix_incr, write, addr, buf, nbytes)`
  - `fix_incr`: `SDIO_OPMODE_FIXED` (FIFO mode) or `SDIO_OPMODE_INCREMENT` (memory mode);
  - write+increment: `sdio_memcpy_toio(func, addr, buf, align_nbytes)` (`align_nbytes=sdio_align_size(func,nbytes)`);
  - write+fifo: `sdio_writesb`;
  - read+fifo: `sdio_readsb`;
  - read+increment: `sdio_memcpy_fromio`;
  - `len > 8 ? SDIO_OPMODE_INCREMENT : SDIO_OPMODE_FIXED` (see `aml_w1_bt_sdio_read_sram/write_sram`).
- **High 17-bit address window**:
  SDIO CMD52/CMD53 addresses are only 17 bits (128KB); to exceed that, write `RG_SCFG_FUNCx_BADDR_A` to configure the upper 15 AHB bits:
  ```c
  g_w1_hif_ops.hi_write_reg32(RG_SCFG_FUNC5_BADDR_A, addr & 0xfffe0000);
  hi_bottom_read(..., addr & 0x1ffff, ...);
  ```
  For W2/W2L use `RG_SCFG_FUNC7_BADDR_A`, and also set bit25 of `RG_SDIO_IF_MISC_CTRL` (disables per-function segmented mapping so the 128KB space within the function is linearly mapped by a single BaseAddr+cmdRegAddr); W1 uses **bit23** of `RG_SDIO_IF_MISC_CTRL` (`aml_w1_bt_hi_read_word/write_word`).
- **BT register read/write (common wrapper for W1/W2)**:
  ```c
  aml_w1_bt_hi_read_word(addr):
      read RG_SDIO_IF_MISC_CTRL, if !(val & BIT(23)) set bit
      write RG_SCFG_FUNC5_BADDR_A = addr & 0xfffe0000
      bt_hi_read_sram(&regdata, addr & 0x1ffff, 4)
  ```
  The W2 version uses `RG_SCFG_FUNC7_BADDR_A` and `RG_SDIO_IF_MISC_CTRL` bit25.
- **Scatter-gather**: `struct amlw_hif_scatter_req`, `aml_w1_sdio_scatter_req_get/enable_scatter/scat_rw/scat_complete/cleanup_scatter` support multi-page TX/RX aggregation; `SG_PAGE_MAX=80`, `MAXSG_SIZE=160`, `SG_NUM_MAX=16`; `hi_send_frame` completes one scatter request.
- **Power/error checking (W2 `w2_sdio.c`)**:
  - Before `bt_hi_*` operations, if `w2_bus_state_detect.bus_err` is true, report error and return immediately;
  - If `atomic_read(&w2_g_wifi_pm.bus_suspend_cnt) != 0`, also refuse access (immediately `ERROR_DEBUG_OUT` and return), preventing SDIO access during suspend.
- **SDIO suspend support**: `g_hif_sdio_ops.hif_suspend` (W1 `aml_w1_sdio_suspend(suspend_enable)`).
- **Modern concurrent-access implementation**: W1 `aml_sdio.ko` provides `hi_bus_claim()/hi_bus_release()` bus-owner scopes so `aml_w1_bt_hi_read_word/write_word` performs the MISC_CTRL check, `RG_SCFG_FUNC5_BADDR_A` write, and func5 access under one `sdio_claim_host()`; `w1_dpd_memory_download()` and `w1_sdio_calibration()` also run inside an owner scope. On the BT side, `map_and_read/write`, `mem_read/write`, `setup_map`, and `download_block` in `transport/sdio/aml_bt_sdio.c` use `*_locked` transfer helpers to program the base window and access the target function within one `sdio_claim_host()`, making shared-window operations atomic with the WiFi side.

---

## 3. Top-Level SDIO BT Platform Driver (`sdio_driver_bt/bt_hal_plateform.c`)

Module name `sdio_bt` (used by W1/W1U). Responsibilities:

1. **module_init `amlbt_sdio_init()`**: register platform device `sdio_bt` and platform driver.
2. **probe `amlbt_sdio_probe()`**:
   - Calls `bt_aml_insmod()`:
     - `reg_config_complete = 0`
     - `w1_set_wifi_bt_sdio_driver_bit(REGISTER_BT_SDIO=1, BT_BIT=0)` (marks the BT driver as loaded in the WiFi alive bitmap, preventing accidental unload of the SDIO common driver when WiFi rmmods)
     - `bt_aml_sdio_init()` → register/wait for SDIO common driver → `config_bt_pmu_reg(BT_PWR_ON)` power on (see power-sequence doc)
     - `BTAML_init()` creates character device class `BT_sdiodev` and node `stpbt` (`BT_NODE`)
   - Reads `RG_AON_A15`, clears bit31 and bit30, writes back (clears WiFi/debug status)
3. **File operations `BTAML_fops`**: only `open`; `btaml_fops_open()` requires `reg_config_complete == 1`, otherwise `-EFAULT`.
4. **PM/shutdown**:
   - `.suspend`: set `RG_AON_A15 bit31` (indicates suspended; partially used by WiFi side to determine)
   - `.resume`: if `get_resume_method()` is not `3/7`, clear `RG_AON_A15 bit31`
   - `.shutdown`: empty
5. **remove `amlbt_sdio_remove()`** → `bt_aml_rmmod()`:
   - Wait for WiFi insmod to finish → `config_bt_pmu_reg(BT_PWR_OFF)` power off
   - Clear BT bit in `g_sdio_wifi_bt_alive`; if WiFi is not alive, `aml_sdio_exit()`
   - `BTAML_exit()` destroys the character device
6. Global `reg_config_complete` flag ensures the node can only be opened by userspace after power-on configuration completes.
7. **Exported/dependent interfaces**:
   - Read `w1_g_w1_hif_ops.hi_bottom_read8/write8` (SDIO func1 single byte)
   - Call `w1_host_wake_w1_req()` to ensure WiFi FW wakes first (protected by `w1_aml_wifi_sdio_power_lock/unlock`)
   - `w1_set_wifi_bt_sdio_driver_bit()` coordinates WiFi/BT load state

### Module Exports of W1/W1U `w1_sdio.c`

```c
EXPORT_SYMBOL(aml_w1_sdio_init);       // register SDIO driver
EXPORT_SYMBOL(w1_sdio_driver_insmoded); // whether already registered
EXPORT_SYMBOL(w1_sdio_after_porbe);     // whether SDIO probe completed
EXPORT_SYMBOL(wifi_in_insmod/wifi_in_rmmod);
EXPORT_SYMBOL(host_wake_w1_req/host_suspend_req/host_resume_req);
EXPORT_SYMBOL(wifi_sdio_access);
EXPORT_SYMBOL(aml_wifi_sdio_power_lock/unlock);
EXPORT_SYMBOL(g_w1_hif_ops);
```

`w1_g_w1_hif_ops` provides:
`hi_bottom_write8/read8/read/write`, `hi_read8_func0/write8_func0`, `hi_read_reg8/write_reg8/read_reg32/write_reg32`, `hi_write_cmd`, `hi_write_sram/read_sram`, `hi_write_word/read_word`, `hi_rcv_frame`, the scatter series, and BT-specific `bt_hi_write_sram/read_sram/write_word/read_word`, `hif_get_sts`, `hif_pt_rx_start/stop`, `hif_suspend`.

---

## 4. W1U SDIO BT Driver (`w1u/w1u_sdio_bt.c`)

### 4.1 Initialization Entry

- `amlbt_w1us_init()`:
  - Registers platform driver `amlbt_sdio_driver` (name `sdio_bt`) + platform device `amlbt_sdio_device`
  - `amlbt_sdio_create_device(&sdio_bt)`: creates character device `AML_BT_NOTE="stpbt"` (class/device same name)
  - `amlbt_register_early_suspend(p_device)`: registers early_suspend (`bt_earlysuspend` empty, `bt_lateresume` clears `A52 bit26`, `irq_handle=0`)
  - `amlbt_input_device_init(p_device)`: input device `input_btdrv` (KEY_POWER/KEY_NETFLIX)
  - `amlbt_bind_bus()`: `device_link_add(&amlbt_sdio_device.dev, &sdio_dev, DL_FLAG_PM_RUNTIME|STATELESS)` (establishes power dependency with the SDIO parent device)
  - `amlbt_rc_list_init(sdio_bt.dev_device, NULL, NULL, amlbt_sdio_write_word, amlbt_sdio_read_word)`
- `amlbt_sdio_remove()`: show debug info → unregister GPIO interrupt → `sdio_res_deinit` → write `RG_AON_A15=0` → `amlbt_sdio_unregister()` (shuts down SDIO common driver, avoids duplicate unload while WiFi is alive)

### 4.2 File Operations (`/dev/stpbt`)

- `amlbt_sdio_fops_open()`:
  ```text
  file->private_data = &sdio_bt;
  amlbt_sdio_register();                  // if WiFi not alive and SDIO driver not loaded: aml_sdio_init(); usleep(150ms)
  amlbt_aon_addr_bit_clr(RG_AON_A52, 26); // clear suspend bit
  amlbt_sdio_res_init(&sdio_bt);          // initialize workqueue (for resume work), default config
  amlbt_load_conf(&sdio_bt);              // read aml/aml_bt.conf
  amlbt_load_firmware(&sdio_bt);          // 12-byte header, download add_size (=0x3c00) to BT_ADD_BASE=0x00a12800
  amlbt_bind_bus();
  amlbt_register_interrupt_gpio(&sdio_bt); // btwakeup-gpios of DT "aml_bt", falling-edge interrupt
  ```
  - If firmware loading fails: `sdio_res_deinit`.
- `amlbt_sdio_fops_close()`: empty implementation (commented-out cleanup code retained).
- `char_read/char_write`: placeholder implementations returning 0/count (actual HCI goes over UART).

### 4.3 SDIO Register Access Wrappers

```c
amlbt_sdio_write_word(addr,data):
    g_hif_sdio_ops.bt_hi_write_word(addr, data);
amlbt_sdio_read_word(addr):
    return g_hif_sdio_ops.bt_hi_read_word(addr);
```

- `amlbt_sdio_download_firmware(p_sdio, add_size)`:
  - Sets the address window via `g_hif_sdio_ops.hi_self_define_domain_write32(0x8150, add_base & 0xfffe0000)`
  - `bt_hi_write_sram(p_add_buf, add_base & 0x1ffff, add_size)`
  - `bt_hi_read_sram` reads back into `kzalloc(add_size)`, verified with `memcmp`
  - W1U only downloads the add region (the ICCM/DCCM download loop is kept under `#if 0`: 4-byte word-by-word write with read-back)
  - If firmware header `dccm_size == W1U_ROM_START_CODE`, treat as "sram code size 0" and skip download
- After download, `amlbt_load_firmware()` configures `RG_AON_A53` bit23 = `system`.

### 4.4 Wakeup and Power

- `gpio_irq_handler()`: only when `sdio_bt.irq_handle` is non-zero, `schedule_work(&sdio_bt.wake_work)`.
- `amlbt_wake_func()`: reads `RG_AON_A17`, bit5 → KEY_POWER, bit6 → KEY_NETFLIX, clears the corresponding bit and writes back, clears `irq_handle=0`.
- PM callbacks: `bt_earlysuspend` empty; `bt_lateresume` clears `RG_AON_A52 bit26`, `irq_handle=0`.
- `.suspend`: `irq_handle=0`; `amlbt_write_rclist_to_firmware()`; set `RG_AON_A52 bit26`.
- `.resume`: under `#ifdef CONFIG_AMLOGIC_GX_SUSPEND`, if `get_resume_method() != BT_WAKEUP`, set `irq_handle=1`.
- `.shutdown`: `amlbt_write_rclist_to_firmware()`.
- Two mechanisms coexist: `amlbt_sdio_suspend` plus `early_suspend` and platform suspend.

### 4.5 W1U SDIO ioctl

`amlbt_ioctl()` / `amlbt_compat_ioctl()` are implemented in the latter part of the file (`BTUSB_IOC_MAGIC` family), used by factory tools to read/write registers and retrieve status.

---

## 5. W2/W2L SDIO BT Drivers

### 5.1 W2 SDIO (`w2/w2_sdio_bt.c`)

- Depends on ops exported by WiFi `w2_g_hif_sdio_ops`:
  - Word registers: `w2_g_hif_sdio_ops.bt_hi_read_word/write_word` (implemented in W2 `w2_sdio.c` with func7 + `RG_SDIO_IF_MISC_CTRL` bit25 + `RG_SCFG_FUNC7_BADDR_A`)
  - SRAM read/write: `w2_g_hif_sdio_ops.hi_random_ram_read/write` (func2 random RAM) used for firmware download and RC list;
    checks `bus_state_detect.bus_err`, otherwise reports error and returns; send/receive wrapped as `amlbt_sdio_read_sram/write_sram`.
- Initialization (`amlbt_w2s_init()`):
  - Registers platform device/driver `amlbt_sdio_driver` (name `sdio_bt`)
  - Creates character device `stpbt` (`/dev/stpbt`)
  - `amlbt_sdio_res_init`: defaults `system=1`, `antenna=2`, etc., creates `resume_wq` (singlethread workqueue "resume_wq") + `INIT_WORK(resume_work, amlbt_w2s_resume_work)`
  - `amlbt_register_early_suspend`, `amlbt_input_device_init`, `amlbt_bind_bus`, `amlbt_rc_list_init(dev_device, NULL, NULL, write_word, read_word)`
  - `amlbt_sdio_register()`: uses `g_sdio_wifi_bt_alive & BIT(1)` to determine whether WiFi is alive; otherwise, when `!g_sdio_driver_insmoded`, calls `w2_aml_sdio_init()` and `usleep(150ms)`.
- `/dev/stpbt` open:
  ```text
  file->private_data = &sdio_bt
  amlbt_sdio_register()
  amlbt_sdio_res_init(&sdio_bt)
  amlbt_powersave_clear()          // AON_A24: set bit24, clr bit27, clr bit26
  amlbt_load_conf(&sdio_bt)
  amlbt_load_firmware(&sdio_bt)    // 8-byte header, 4KB write + read-back memcmp verify
  amlbt_show_fw_debug_info()       // PMU_POWER_CFG + FW PC sampling
  amlbt_bind_bus()
  ```
- `/dev/stpbt` close: show debug info, `sdio_res_deinit`, clear `AON_A24 bit24`, write `RG_AON_A15=0`, `amlbt_sdio_unregister()` (unregister SDIO common driver when WiFi is not alive).
- PM:
  - `.suspend`: if `w2_g_wifi_pm.bus_suspend_cnt == 0`: write rclist to FW, set `AON_A24 bit26`, clear bit25 (allow FW to sleep); otherwise print error; `irq_handle=0`
  - `.resume`: if `bus_suspend_cnt != 0` then (commented-out) queue resume work; otherwise set bit25, `wake_fw()` as needed, wait for `AON_A17 bit29` to clear to 0 (max 50ms×retry 3 times), `amlbt_clear_rclist_from_firmware()`, set `irq_handle` according to `get_resume_method()`
  - `.shutdown`: write rclist, set `AON_A24 bit27`
  - `amlbt_w2s_resume_work()`: wait for `bus_suspend_cnt == 0` (max 1s); set bit25; wake FW; wait for bit29; clear rclist; set `irq_handle` (duplicates `.resume` logic)
- GPIO wakeup: DT `aml_bt` `btwakeup-gpios`, falling-edge interrupt; `amlbt_wake_func()` reads `AON_A17` bit5/6.
- W2 SDIO firmware download `amlbt_sdio_download_firmware()`:
  - Allocates `check_buf = kzalloc(DOWNLOAD_SIZE=4096, GFP_DMA|GFP_ATOMIC)`
  - ICCM: `BT_ICCM_AHB_BASE+0x40000`, tail block if remaining<4096 otherwise 4KB block, write then read-back memcmp
  - DCCM: `BT_DCCM_AHB_BASE`, same handling
  - On failure jumps to error and frees check_buf
- Supports `amlbt_load_txt()` (hex text firmware compared 8 bytes at a time against bin, only in `#if 0` branch).
- Post-download configuration order: `REG_DF_A194`(isolation) → `REG_PMU_POWER_CFG`(antenna/sink) → `RG_AON_A53`(pin_mux/factory/system/gain) → `RG_AON_A59`(fw_log) → `REG_DEV_RESET=0`.

### 5.2 W2L SDIO (`w2l/w2l_sdio_bt.c`)

Same structure as W2 SDIO, differences:
- Firmware `w2l_bt_15p4_fw_uart.bin`, `ICCM_SIZE=0x38000`, `ICCM_ROM_SIZE=384*1024`, `DCCM_SIZE=0x20000`;
- Before `load_firmware`, explicitly performs reset hold (`REG_DEV_RESET=0x70007` → 1ms → `0x40004`), after writing config sets `REG_DEV_RESET=0`, and after usleep(50ms) samples `0x200034` PC three times;
- Configuration additionally includes `REG_FW_MODE` bit0-1 = `fw_mode`, `RG_AON_A53` clears `0xffcf0000` (does not contain system bit write);
- shutdown uses `RG_AON_A16 bit28` (`amlbt_aon_addr_bit_set(RG_AON_A16, 28)`) + `AON_A24 bit27`; close only clears A24 bit26;
- Register constants include `W2L_DF_REG_A188 (0x00f062f0)`, `W2L_RG_PMU_A16 (0x00f02040)` (currently debugging only);
- resume checks `g_wifi_pm.drv_suspend_cnt` rather than `bus_suspend_cnt`;
- `amlbt_sdio_fops_open` is only `nonseekable_open` (no initialization? note this file's actual initialization is in the platform/other paths).
- Uses `g_hif_sdio_ops` (ops exported by the W2L WiFi driver).

### 5.3 SDIO Firmware Download Channel Notes

- The W2/W2L SDIO driver accesses RAM via `hi_random_ram_read/write` (func2); target addresses are directly the BT ICCM/DCCM AHB addresses (starting `0x00340000` / `0x00400000`), with the address window mapping configured internally by the WiFi driver through the func2 BASE register.
- W1U SDIO accesses the `0x00a12800` address via `bt_hi_write_sram` (func5), configuring the high address bits via `hi_self_define_domain_write32(0x8150, ...)`.
- After every write, read-back verification is performed (except abnormal paths such as W1U SDIO `add_buf` allocation failure); failure returns `-1` and aborts startup.
- **Bus busy/suspend protection**: W2 `w2_sdio.c` refuses all BT register/SRAM accesses when `bus_suspend_cnt != 0` or `bus_err` is set; the W2L SDIO BT driver also checks `bus_state_detect.bus_err || is_recy_ongoing` in `amlbt_sdio_read/write_sram`.

---

## 6. SDIO Error Recovery and State Detection

- W1/W1U `sdio_driver_bt` relies on the `g_sdio_wifi_bt_alive` bitmap in `w1_sdio.c`:
  - bit0 = BT driver registered (`REGISTER_BT_SDIO`)
  - bit1 = WiFi alive
  - `w1_set_wifi_bt_sdio_driver_bit(is_register, shift)` maintains the bitmap; whichever side rmmods only truly unregisters the SDIO driver when the other side is not alive.
- W2/W2L use `w2_g_sdio_driver_insmoded`, `w2_g_sdio_wifi_bt_alive`, `w2_bus_state_detect`; WiFi-side `sdio_common.c`'s `w2_aml_sdio_reset()` reacts to a bus error by `w2_aml_wifi_power_on(0)` → unregister SDIO → power cycle → register SDIO → check `bus_err`.
- If the BT driver fails to access SDIO during GPIO wakeup/power switching (e.g. returns -2 suspend), it must retain the original state and wait for retry (refer to the USB driver's snapshot/rollback logic).
- Locks for SDIO register access: `w1_sdio.c` uses `wifi_bt_sdio_mutex` to serialize all CMD52/CMD53; `wifi_sdio_power_mutex` protects power request/command issuance and host sleep requests.

---

## 7. Combined SDIO + UART Startup Sequence (Userspace View)

What `aml_hciattach` actually does for SDIO platforms (`aml_w1u_s`/`aml_w2_s`/`aml_w2l_s`):

1. `aml_multibt.c` scans SDIO uevent (VID/PID see `LEGACY_FIRMWARE_LOADING.md`) → sets `amlbt_name`.
2. `amlbt_drv_insmod()`: first insmods the WiFi/SDIO common module (`w1u_comm`/`w2_comm`/`w2l_comm`, etc.), then insmods the BT module (`w1u_bt`/`w2_bt`/`w2l_bt`, with `amlbt_if_type=1280/1536/2048`).
3. `hciattach` selects the matching type in `amlbt_iface[]`:
   - `aml_w1u_s`/`aml_w2_s` → UART type `"aml"` (HCI_UART_H4, 115200 initial, 4000000 target)
   - `aml_w2l_s` → `"aml_15p4"` (AUDIO projects use HCI_UART_LL, otherwise H4)
4. `init_uart()` opens the UART and calls `aml_init()`:
   - For `W1U_UART` and similar scenarios, it first opens `/dev/stpbt` (`BT_DEVICE_PATH`) to trigger SDIO-side `fops_open` → `config_bt_pmu_reg(ON)` + firmware patch download, then closes it;
   - Afterwards it performs UART firmware download/HDLC configuration/baud rate switching/HCI parameter setup (UART itself is the HCI data path).
5. If the platform is USB type (`aml_w2_u`/`aml_w2l_u`/`aml_w1u`), `hciattach` goes through `aml_usb_init()` and completes parameter initialization via `/dev/aml_btusb` (HCI is provided by the kernel driver's internal `hci_dev`).

---

## 8. Notes for Modern Refactoring

1. **Physical bus ownership**: if the modern driver manages SDIO on its own, it needs to replace the legacy WiFi driver's `bt_hi_*`/Power/AON operation interface; if it continues to depend on the WiFi driver, it must keep `amlbt_if_type`/interface callback semantics compatible.
2. **Chip generation differences**: W1/W1U use Func5 + `MISC_CTRL bit23` + `AON_A52`; W2/W2L use Func7 + `MISC_CTRL bit25` + `AON_A24` (W2L shutdown uses `AON_A16 bit28`).
3. **17-bit window**: all BT register/SRAM reads/writes must correctly set `RG_SCFG_FUNCx_BADDR_A` and mask with `addr & 0x1ffff`.
4. **W1U SDIO firmware patch**: only downloads the 15KB add region; do not mistakenly implement the full ICCM/DCCM download flow; pay attention to the special `0x0cc0006f` (ROM start code) check.
5. **bus_suspend/err protection**: the modern driver should check WiFi bus suspend/error state before accessing SDIO, otherwise it may cause SDIO controller anomalies or kernel crashes.
6. **GPIO wakeup**: DT property `btwakeup-gpios`, falling-edge triggered, keys are read from `RG_AON_A17` bit5/6 and reported as input events; requires `of_find_node_by_name(NULL, "aml_bt")` (modern recommendation is normalized DT compatible matching).
7. **Workqueue races**: legacy W2/W2L `resume_work` duplicates logic with platform `.resume`, and `queue_work` is commented out; modern implementations should unify into a single resume path and synchronize `bus_suspend_cnt`/`drv_suspend_cnt`.
8. **SDIO character device**: legacy `/dev/stpbt` triggers download on open and hardly releases on close; modern implementations should provide a complete lifecycle and error rollback.
