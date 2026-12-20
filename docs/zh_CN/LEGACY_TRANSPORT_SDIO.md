# Amlogic 旧版 BT 驱动 SDIO 传输层详解

涉及文件：

- W1/W1U 共用 SDIO 总线驱动：`aml_bt/aml_bt/sdio_driver_bt/{w1_sdio.c,w1_sdio.h,bt_hal_plateform.c,bt_hal_plateform.h,chip_*.h,rf_d_top_reg.h}`
- W1U SDIO BT 驱动：`aml_bt/aml_bt/w1u/w1u_sdio_bt.c`
- W2 SDIO BT 驱动：`aml_bt/aml_bt/w2/w2_sdio_bt.c`
- W2L SDIO BT 驱动：`aml_bt/aml_bt/w2l/w2l_sdio_bt.c`
- 用户态：`aml_hciattach/{hciattach.c,aml_multibt.c}`（SDIO 平台通过 `/dev/stpbt` 触发上电/补丁，HCI 走 UART）
- WiFi 侧 SDIO 实现（W2/W2L 提供 ops）：`w2-aml/aml_drv/aml_bus/{w2_sdio.c,w2_sdio.h,sdio_common.c}`
- W1 WiFi 侧 SDIO：`w1-aml/project_w1/vmac/w1_sdio/w1_sdio.c`

---

## 1. 架构与角色分工

```
用户态 hciattach
   │ open /dev/stpbt (或 BTAML_fops)
   ▼
sdio BT 平台驱动（aml_bt）
   │  ┌─────────────────────────────────────────┐
   │  │ W1/W1U: w1u/w1u_sdio_bt.c                │
   │  │ W2/W2L: w2/*_sdio_bt.c / w2l/*_sdio_bt.c │
   │  └─────────────────────────────────────────┘
   │ 调用 g_hif_sdio_ops / w1_g_w1_hif_ops / w2_g_hif_sdio_ops
   ▼
WiFi SDIO 公共驱动（物理总线拥有者，注册 sdio_driver）
   │ CMD52/CMD53 + scatter-gather
   ▼
SDIO 控制器 → BT/WiFi 共用芯片
```

### 重要事实

1. **SDIO 总线生命周期由 WiFi 驱动管理**：
   - W1/W1U：`sdio_driver_bt` 内 `w1_sdio.c` 提供 `aml_w1_sdio_init()` 注册 SDIO 驱动（`aml_sdio`），`bt_hal_plateform.c` 的 `bt_aml_sdio_init()` 在 SDIO 驱动未加载时会主动调用 `w1_aml_w1_sdio_init()` 并等待 `w1_w1_sdio_after_porbe`。
   - W2/W2L：`w2_sdio_bt.c` 依赖 `w2_g_hif_sdio_ops`（由 `w2_comm` 模块的 `w2_sdio.c` 注册后导出）；BT 驱动只在 `/dev/stpbt` 打开时检查 `g_sdio_driver_insmoded`/`g_sdio_wifi_bt_alive`，必要时调用 `w2_aml_sdio_init()`。
2. **旧 SDIO BT 驱动不承载 HCI 数据面**：
   - `w1u/w2/w2l_sdio_bt.c` 只做：上电/下电、固件/补丁下载、寄存器配置、低功耗标志控制、GPIO 唤醒中断与按键上报、sysfs/字符节点。
   - HCI 数据走 UART（`hciattach` 以 `"aml"` / `"aml_15p4"` 协议 attach 到 `/dev/ttyS*`），由 `coex_driver` 的 `hci_uart_proto` 处理 15.4 分包。
3. **W1U/W2L SDIO 的固件补丁**：W1U 下载 15KB additional ICCM；W2/W2L 下载完整 ICCM/DCCM。
4. **`/dev/stpbt`**：`AML_BT_NOTE` / `BT_DEVICE_PATH`，打开触发 `fops_open` 中的电源/固件初始化；`sdio_driver_bt` 另有 `BT_sdiodev` 字符设备仅用于 `reg_config_complete` 状态检查。

---

## 2. SDIO Function 规划

旧芯片 SDIO 接口把功能区（Function）做了专有划分（`common.h` 注释与 `w1_sdio.c`/`w2_sdio.c` 实现）：

| Function | 用途（W1/W1U `common.h` 定义） | 实际访问函数 |
|----------|-------------------------------|--------------|
| Func0 | CCCR / 标准 SDIO 公共寄存器，CMD52 | `hi_self_define_domain_func0_read8/write8` |
| Func1 | 自定义寄存器域（CMD52/CMD53），`RG_BT_SDIO_PMU_HOST_REQ`、`RG_SCFG_FUNCxBADDRA`、`RG_SDIO_IF_MISC_CTRL` 等 | `hi_self_define_domain_read/write8/32` |
| Func2 | 随机 RAM 访问（W2 WiFi 的 FW/RAM 下载通道） | `hi_random_word_read/write`、`hi_random_ram_read/write`（W2 用） |
| Func3 | SRAM 访问 | `hi_sram_word_read/write`、`hi_sram_read/write` |
| Func4 | TX buffer | `hi_tx_buffer_write/read` |
| Func5 | RX desc（W1/W1U 中 **BT SRAM/寄存器访问走 Func5**） | `bt_hi_read_sram/write_sram`（W1 `w1_sdio.c` 调用 `SDIO_FUNC5`），`RG_SCFG_FUNC5_BADDR_A` |
| Func6 | RX buffer | `hi_rx_buffer_read`（scatter 支持） |
| Func7 | BT 专用（W2/W2L 中 BT SRAM/寄存器访问走 Func7） | `bt_hi_read_sram/write_sram/read_word/write_word`（W2 `w2_sdio.c` 调用 `SDIO_FUNC7`），`RG_SCFG_FUNC7_BADDR_A` |

> 注意：`common.h` 注释写 "func5 for rxdesc / func7 for bt"，而 W1/W1U 实际 `bt_hi_read_sram` 使用 `SDIO_FUNC5`，W2/W2L 使用 `SDIO_FUNC7`。现代实现必须按芯片系列区分。

### 2.1 SDIO 访问原语（`w1_sdio.c`）

- **CMD52 单字节**：`_aml_w1_sdio_request_byte(func_num, write, reg_addr, byte)`
  - `sdio_claim_host(func)` → `sdio_writeb` / `sdio_readb` → `sdio_release_host`；全程 `AML_W1_BT_WIFI_MUTEX_ON/OFF`（`wifi_bt_sdio_mutex`）。
- **CMD53 缓冲区**：`_aml_w1_sdio_request_buffer(func_num, fix_incr, write, addr, buf, nbytes)`
  - `fix_incr`：`SDIO_OPMODE_FIXED`（FIFO 模式）或 `SDIO_OPMODE_INCREMENT`（内存模式）；
  - write+increment：`sdio_memcpy_toio(func, addr, buf, align_nbytes)`（`align_nbytes=sdio_align_size(func,nbytes)`）；
  - write+fifo：`sdio_writesb`；
  - read+fifo：`sdio_readsb`；
  - read+increment：`sdio_memcpy_fromio`；
  - `len > 8 ? SDIO_OPMODE_INCREMENT : SDIO_OPMODE_FIXED`（见 `aml_w1_bt_sdio_read_sram/write_sram`）。
- **高 17 位地址窗口**：
  SDIO CMD52/CMD53 地址只有 17 位（128KB），超过时写入 `RG_SCFG_FUNCx_BADDR_A` 配置 AHB 高 15 位：
  ```c
  g_w1_hif_ops.hi_write_reg32(RG_SCFG_FUNC5_BADDR_A, addr & 0xfffe0000);
  hi_bottom_read(..., addr & 0x1ffff, ...);
  ```
  对于 W2/W2L 使用 `RG_SCFG_FUNC7_BADDR_A`，同时设置 `RG_SDIO_IF_MISC_CTRL` 的 bit25（关闭函数分段映射，使函数内 128KB 空间由单一 BaseAddr+cmdRegAddr 线性映射）；W1 用 `RG_SDIO_IF_MISC_CTRL` 的 **bit23**（`aml_w1_bt_hi_read_word/write_word`）。
- **BT 寄存器读写（W1/W2 通用封装）**：
  ```c
  aml_w1_bt_hi_read_word(addr):
      读 RG_SDIO_IF_MISC_CTRL，若 !(val & BIT(23)) 置位
      写 RG_SCFG_FUNC5_BADDR_A = addr & 0xfffe0000
      bt_hi_read_sram(&regdata, addr & 0x1ffff, 4)
  ```
  W2 版本使用 `RG_SCFG_FUNC7_BADDR_A` 和 `RG_SDIO_IF_MISC_CTRL` bit25。
- **Scatter-gather**：`struct amlw_hif_scatter_req`、`aml_w1_sdio_scatter_req_get/enable_scatter/scat_rw/scat_complete/cleanup_scatter` 支持多页 TX/RX 聚合；`SG_PAGE_MAX=80`，`MAXSG_SIZE=160`，`SG_NUM_MAX=16`，`hi_send_frame` 完成一次 scatter 请求。
- **功耗/错误检查（W2 `w2_sdio.c`）**：
  - `bt_hi_*` 操作前若 `w2_bus_state_detect.bus_err` 为真直接报错返回；
  - 若 `atomic_read(&w2_g_wifi_pm.bus_suspend_cnt) != 0` 也拒绝访问（直接 `ERROR_DEBUG_OUT` 返回），防止 suspend 期间访问 SDIO。
- **SDIO suspend 支持**：`g_hif_sdio_ops.hif_suspend`（W1 `aml_w1_sdio_suspend(suspend_enable)`）。
- **现代并发访问实现**：W1 `aml_sdio.ko` 通过 `hi_bus_claim()/hi_bus_release()` 建立总线属主作用域，把 `aml_w1_bt_hi_read_word/write_word` 的 MISC_CTRL 检查、`RG_SCFG_FUNC5_BADDR_A` 写入和 func5 读取合并到一次 `sdio_claim_host()`；`w1_dpd_memory_download()` 与 `w1_sdio_calibration()` 同样在属主作用域内执行。BT 侧 `transport/sdio/aml_bt_sdio.c` 的 `map_and_read/write`、`mem_read/write`、`setup_map`、`download_block` 使用 `*_locked` 传输 helper 在单次 `sdio_claim_host()` 内完成基址设置与目标函数访问，从而与 WiFi 侧共享窗口操作原子化。

---

## 3. 顶层 SDIO BT 平台驱动（`sdio_driver_bt/bt_hal_plateform.c`）

模块名 `sdio_bt`（W1/W1U 使用）。职责：

1. **module_init `amlbt_sdio_init()`**：注册平台设备 `sdio_bt` 与平台驱动。
2. **probe `amlbt_sdio_probe()`**：
   - 调用 `bt_aml_insmod()`：
     - `reg_config_complete = 0`
     - `w1_set_wifi_bt_sdio_driver_bit(REGISTER_BT_SDIO=1, BT_BIT=0)`（在 WiFi 的 alive 位图中标记 BT 驱动已加载，防止 WiFi rmmod 时误卸载 SDIO 公共驱动）
     - `bt_aml_sdio_init()` → 注册/等待 SDIO 公共驱动 → `config_bt_pmu_reg(BT_PWR_ON)` 上电（详见上电文档）
     - `BTAML_init()` 创建字符设备类 `BT_sdiodev`、节点 `stpbt`（`BT_NODE`）
   - 读 `RG_AON_A15`，清 bit31 和 bit30 后写回（清除 WiFi/debug 状态）
3. **文件操作 `BTAML_fops`**：只有 `open`；`btaml_fops_open()` 要求 `reg_config_complete == 1`，否则 `-EFAULT`。
4. **PM/shutdown**：
   - `.suspend`：置 `RG_AON_A15 bit31`（表示已挂起；部分 WiFi 侧用于判断）
   - `.resume`：若 `get_resume_method()` 不是 `3/7`，清 `RG_AON_A15 bit31`
   - `.shutdown`：空
5. **remove `amlbt_sdio_remove()`** → `bt_aml_rmmod()`：
   - 等 WiFi insmod 结束 → `config_bt_pmu_reg(BT_PWR_OFF)` 下电
   - 清 `g_sdio_wifi_bt_alive` 中 BT 位；若 WiFi 未 alive 则 `aml_sdio_exit()`
   - `BTAML_exit()` 销毁字符设备
6. 全局 `reg_config_complete` 标志用于保证上电配置完成后才允许用户态打开节点。
7. **导出/依赖接口**：
   - 读 `w1_g_w1_hif_ops.hi_bottom_read8/write8`（SDIO func1 单字节）
   - 调用 `w1_host_wake_w1_req()` 确保 WiFi FW 先醒（`w1_aml_wifi_sdio_power_lock/unlock` 保护）
   - `w1_set_wifi_bt_sdio_driver_bit()` 协调 WiFi/BT 加载状态

### W1/W1U `w1_sdio.c` 的模块导出

```c
EXPORT_SYMBOL(aml_w1_sdio_init);       // 注册 SDIO 驱动
EXPORT_SYMBOL(w1_sdio_driver_insmoded); // 是否已注册
EXPORT_SYMBOL(w1_sdio_after_porbe);     // SDIO probe 是否完成
EXPORT_SYMBOL(wifi_in_insmod/wifi_in_rmmod);
EXPORT_SYMBOL(host_wake_w1_req/host_suspend_req/host_resume_req);
EXPORT_SYMBOL(wifi_sdio_access);
EXPORT_SYMBOL(aml_wifi_sdio_power_lock/unlock);
EXPORT_SYMBOL(g_w1_hif_ops);
```

`w1_g_w1_hif_ops` 提供：
`hi_bottom_write8/read8/read/write`、`hi_read8_func0/write8_func0`、`hi_read_reg8/write_reg8/read_reg32/write_reg32`、`hi_write_cmd`、`hi_write_sram/read_sram`、`hi_write_word/read_word`、`hi_rcv_frame`、scatter 系列、以及 BT 专用 `bt_hi_write_sram/read_sram/write_word/read_word`、`hif_get_sts`、`hif_pt_rx_start/stop`、`hif_suspend`。

---

## 4. W1U SDIO BT 驱动（`w1u/w1u_sdio_bt.c`）

### 4.1 初始化入口

- `amlbt_w1us_init()`：
  - 注册平台驱动 `amlbt_sdio_driver`（name `sdio_bt`）+ 平台设备 `amlbt_sdio_device`
  - `amlbt_sdio_create_device(&sdio_bt)`：创建字符设备 `AML_BT_NOTE="stpbt"`（class/device 同名）
  - `amlbt_register_early_suspend(p_device)`：注册 early_suspend（bt_earlysuspend 空，bt_lateresume 清 `A52 bit26`、`irq_handle=0`）
  - `amlbt_input_device_init(p_device)`：input 设备 `input_btdrv`（KEY_POWER/KEY_NETFLIX）
  - `amlbt_bind_bus()`：`device_link_add(&amlbt_sdio_device.dev, &sdio_dev, DL_FLAG_PM_RUNTIME|STATELESS)`（建立与 SDIO 父设备的电源依赖）
  - `amlbt_rc_list_init(sdio_bt.dev_device, NULL, NULL, amlbt_sdio_write_word, amlbt_sdio_read_word)`
- `amlbt_sdio_remove()`：显示调试信息 → 注销 GPIO 中断 → `sdio_res_deinit` → 写 `RG_AON_A15=0` → `amlbt_sdio_unregister()`（关闭 SDIO 公共驱动，不重复在 WiFi alive 时卸载）

### 4.2 文件操作（`/dev/stpbt`）

- `amlbt_sdio_fops_open()`：
  ```text
  file->private_data = &sdio_bt;
  amlbt_sdio_register();                  // 若 WiFi 未 alive 且 SDIO 驱动未加载: aml_sdio_init(); usleep(150ms)
  amlbt_aon_addr_bit_clr(RG_AON_A52, 26); // 清 suspend 位
  amlbt_sdio_res_init(&sdio_bt);          // 初始化 workqueue（用于 resume work）、默认 config
  amlbt_load_conf(&sdio_bt);              // 读 aml/aml_bt.conf
  amlbt_load_firmware(&sdio_bt);          // 12 字节头，下载 add_size (=0x3c00) 到 BT_ADD_BASE=0x00a12800
  amlbt_bind_bus();
  amlbt_register_interrupt_gpio(&sdio_bt); // DT "aml_bt" 的 btwakeup-gpios，下降沿中断
  ```
  - 若固件加载失败：`sdio_res_deinit`。
- `amlbt_sdio_fops_close()`：空实现（注释掉的清理代码保留）。
- `char_read/char_write`：返回 0/count 的占位实现（真正 HCI 走 UART）。

### 4.3 SDIO 寄存器访问封装

```c
amlbt_sdio_write_word(addr,data):
    g_hif_sdio_ops.bt_hi_write_word(addr, data);
amlbt_sdio_read_word(addr):
    return g_hif_sdio_ops.bt_hi_read_word(addr);
```

- `amlbt_sdio_download_firmware(p_sdio, add_size)`：
  - 通过 `g_hif_sdio_ops.hi_self_define_domain_write32(0x8150, add_base & 0xfffe0000)` 设置地址窗口
  - `bt_hi_write_sram(p_add_buf, add_base & 0x1ffff, add_size)`
  - `bt_hi_read_sram` 回读 `kzalloc(add_size)`，`memcmp` 校验
  - W1U 只下载 add 区（ICCM/DCCM 下载循环 `#if 0` 保留旧实现：4 字节逐字写并回读）
  - 若固件头 `dccm_size == W1U_ROM_START_CODE` 则视为 "sram code size 0"，跳过下载
- `amlbt_load_firmware()` 下载后配置 `RG_AON_A53` bit23 = `system`。

### 4.4 唤醒与电源

- `gpio_irq_handler()`：仅当 `sdio_bt.irq_handle` 非 0 时 `schedule_work(&sdio_bt.wake_work)`。
- `amlbt_wake_func()`：读 `RG_AON_A17`，bit5 → KEY_POWER，bit6 → KEY_NETFLIX，清对应 bit 并写回，清 `irq_handle=0`。
- PM callback：`bt_earlysuspend` 空；`bt_lateresume` 清 `RG_AON_A52 bit26`、`irq_handle=0`。
- `.suspend`：`irq_handle=0`；`amlbt_write_rclist_to_firmware()`；置 `RG_AON_A52 bit26`。
- `.resume`：`#ifdef CONFIG_AMLOGIC_GX_SUSPEND` 若 `get_resume_method() != BT_WAKEUP` 则 `irq_handle=1`。
- `.shutdown`：`amlbt_write_rclist_to_firmware()`。
- 另有 `amlbt_sdio_suspend` 之外的 `early_suspend` 与 platform suspend 两套机制并存。

### 4.5 W1U SDIO ioctl

`amlbt_ioctl()` / `amlbt_compat_ioctl()` 实现位于文件后半段（`BTUSB_IOC_MAGIC` 系列），供工厂工具读写寄存器/获取状态。

---

## 5. W2/W2L SDIO BT 驱动

### 5.1 W2 SDIO（`w2/w2_sdio_bt.c`）

- 依赖 WiFi 导出 `w2_g_hif_sdio_ops`：
  - 字寄存器：`w2_g_hif_sdio_ops.bt_hi_read_word/write_word`（W2 `w2_sdio.c` 里以 func7 + `RG_SDIO_IF_MISC_CTRL` bit25 + `RG_SCFG_FUNC7_BADDR_A` 实现）
  - SRAM 读写：`w2_g_hif_sdio_ops.hi_random_ram_read/write`（func2 随机 RAM）用于固件下载与 RC 列表；
    检查 `bus_state_detect.bus_err`，否则报错返回；收发封装为 `amlbt_sdio_read_sram/write_sram`。
- 初始化（`amlbt_w2s_init()`）：
  - 注册平台设备/驱动 `amlbt_sdio_driver`（name `sdio_bt`）
  - 创建字符设备 `stpbt`（`/dev/stpbt`）
  - `amlbt_sdio_res_init`: 默认 `system=1`、`antenna=2` 等，创建 `resume_wq`（singlethread workqueue "resume_wq"）+ `INIT_WORK(resume_work, amlbt_w2s_resume_work)`
  - `amlbt_register_early_suspend`、`amlbt_input_device_init`、`amlbt_bind_bus`、`amlbt_rc_list_init(dev_device, NULL, NULL, write_word, read_word)`
  - `amlbt_sdio_register()`：若 `g_sdio_wifi_bt_alive & BIT(1)` 判别 WiFi 是否 alive，否则在 `!g_sdio_driver_insmoded` 时调用 `w2_aml_sdio_init()` 并 `usleep(150ms)`。
- `/dev/stpbt` open：
  ```text
  file->private_data = &sdio_bt
  amlbt_sdio_register()
  amlbt_sdio_res_init(&sdio_bt)
  amlbt_powersave_clear()          // AON_A24: set bit24, clr bit27, clr bit26
  amlbt_load_conf(&sdio_bt)
  amlbt_load_firmware(&sdio_bt)    // 8 字节头，4KB 写+读回 memcmp 校验
  amlbt_show_fw_debug_info()       // PMU_POWER_CFG + FW PC 采样
  amlbt_bind_bus()
  ```
- `/dev/stpbt` close：显示调试信息、`sdio_res_deinit`、清 `AON_A24 bit24`、写 `RG_AON_A15=0`、`amlbt_sdio_unregister()`（WiFi 未 alive 时注销 SDIO 公共驱动）。
- PM：
  - `.suspend`：若 `w2_g_wifi_pm.bus_suspend_cnt == 0`：写 rclist 到 FW，置 `AON_A24 bit26`，清 bit25（允许 FW 睡眠）；否则打印错误；`irq_handle=0`
  - `.resume`：若 `bus_suspend_cnt != 0` 则（注释掉的）排队 resume work；否则置 bit25、按需 `wake_fw()`、等待 `AON_A17 bit29` 清 0（最多 50ms×retry 3 次）、`amlbt_clear_rclist_from_firmware()`、按 `get_resume_method()` 设置 `irq_handle`
  - `.shutdown`：写 rclist，置 `AON_A24 bit27`
  - `amlbt_w2s_resume_work()`：等待 `bus_suspend_cnt == 0`（最多 1s）；置 bit25；唤醒 FW；等 bit29；清 rclist；设置 `irq_handle`（与 `.resume` 逻辑重复）
- GPIO 唤醒：DT `aml_bt` `btwakeup-gpios`，下降沿中断，`amlbt_wake_func()` 读 `AON_A17` bit5/6。
- W2 SDIO 固件下载 `amlbt_sdio_download_firmware()`：
  - 分配 `check_buf = kzalloc(DOWNLOAD_SIZE=4096, GFP_DMA|GFP_ATOMIC)`
  - ICCM：`BT_ICCM_AHB_BASE+0x40000`，按 remaining<4096 尾块，否则 4KB 块，写后读回 memcmp
  - DCCM：`BT_DCCM_AHB_BASE`，同样处理
  - 失败跳转 error 并释放 check_buf
- 支持 `amlbt_load_txt()`（十六进制文本固件与 bin 逐 8 字节比对校验，仅在 `#if 0` 分支）。
- 下载后配置顺序：`REG_DF_A194`(isolation) → `REG_PMU_POWER_CFG`(antenna/sink) → `RG_AON_A53`(pin_mux/factory/system/gain) → `RG_AON_A59`(fw_log) → `REG_DEV_RESET=0`。

### 5.2 W2L SDIO（`w2l/w2l_sdio_bt.c`）

与 W2 SDIO 结构相同，差异：
- 固件 `w2l_bt_15p4_fw_uart.bin`，`ICCM_SIZE=0x38000`，`ICCM_ROM_SIZE=384*1024`，`DCCM_SIZE=0x20000`；
- `load_firmware` 前显式进行 reset 保持（`REG_DEV_RESET=0x70007` → 1ms → `0x40004`），写完配置后 `REG_DEV_RESET=0`，usleep(50ms) 后采 `0x200034` PC 三次；
- 配置额外包含 `REG_FW_MODE` bit0-1 = `fw_mode`，`RG_AON_A53` 清 `0xffcf0000`（不含 system 位写入）；
- shutdown 使用 `RG_AON_A16 bit28`（`amlbt_aon_addr_bit_set(RG_AON_A16, 28)`）+ `AON_A24 bit27`；close 仅清 A24 bit26；
- 寄存器常量包含 `W2L_DF_REG_A188 (0x00f062f0)`、`W2L_RG_PMU_A16 (0x00f02040)`（当前仅调试用途）；
- resume 检查 `g_wifi_pm.drv_suspend_cnt` 而非 `bus_suspend_cnt`；
- `amlbt_sdio_fops_open` 仅为 `nonseekable_open`（无初始化？注意该文件实际初始化在平台/其他路径）。
- 使用 `g_hif_sdio_ops`（W2L WiFi 驱动导出的 ops）。

### 5.3 SDIO 固件下载通道注意事项

- W2/W2L SDIO 驱动通过 `hi_random_ram_read/write`（func2）访问 RAM，目标地址直接是 BT ICCM/DCCM AHB 地址（`0x00340000` 起 / `0x00400000`），由 WiFi 驱动内部配置 func2 的 BASE 寄存器完成地址窗口映射。
- W1U SDIO 通过 `bt_hi_write_sram`（func5）访问 `0x00a12800` 地址，通过 `hi_self_define_domain_write32(0x8150, ...)` 配置高地址位。
- 每次写后都进行回读校验（除 W1U SDIO 的 `add_buf` 分配失败等异常路径），失败返回 `-1` 并中止启动。
- **总线忙/挂起保护**：W2 `w2_sdio.c` 在 `bus_suspend_cnt != 0` 或 `bus_err` 时拒绝所有 BT 寄存器/SRAM 访问；W2L SDIO BT 驱动在 `amlbt_sdio_read/write_sram` 中也检查 `bus_state_detect.bus_err || is_recy_ongoing`。

---

## 6. SDIO 错误恢复与状态检测

- W1/W1U `sdio_driver_bt` 依赖 `w1_sdio.c` 的 `g_sdio_wifi_bt_alive` 位图：
  - bit0 = BT 驱动已注册（`REGISTER_BT_SDIO`）
  - bit1 = WiFi alive
  - `w1_set_wifi_bt_sdio_driver_bit(is_register, shift)` 维护位图；任一方 rmmod 只在另一方不 alive 时真正注销 SDIO 驱动。
- W2/W2L 使用 `w2_g_sdio_driver_insmoded`、`w2_g_sdio_wifi_bt_alive`、`w2_bus_state_detect`，WiFi 侧 `sdio_common.c` 的 `w2_aml_sdio_reset()` 会在总线错误时 `w2_aml_wifi_power_on(0)` → 注销 SDIO → 重新上电 → 注册 SDIO → 检查 `bus_err`。
- BT 驱动在 GPIO 唤醒/功耗切换时若访问 SDIO 失败（例如返回 -2 suspend）需保留原状态并等待重试（参考 USB 驱动的 snapshot/rollback 逻辑）。
- SDIO 寄存器访问的锁：`w1_sdio.c` 使用 `wifi_bt_sdio_mutex` 串行化所有 CMD52/CMD53；`wifi_sdio_power_mutex` 用于保护电源请求/命令发送与 host sleep 请求。

---

## 7. SDIO 与 UART 的组合启动顺序（用户态视角）

`aml_hciattach` 针对 SDIO 平台（`aml_w1u_s`/`aml_w2_s`/`aml_w2l_s`）实际执行的顺序：

1. `aml_multibt.c` 扫描 SDIO uevent（VID/PID 见 `LEGACY_FIRMWARE_LOADING.md`）→ 设置 `amlbt_name`。
2. `amlbt_drv_insmod()`：先 insmod WiFi/SDIO 公共模块（`w1u_comm`/`w2_comm`/`w2l_comm` 等），再 insmod BT 模块（`w1u_bt`/`w2_bt`/`w2l_bt`，带 `amlbt_if_type=1280/1536/2048`）。
3. `hciattach` 选择 `amlbt_iface[]` 中对应类型：
   - `aml_w1u_s`/`aml_w2_s` → UART 类型 `"aml"`（HCI_UART_H4，115200 初始，4000000 目标）
   - `aml_w2l_s` → `"aml_15p4"`（AUDIO 项目用 HCI_UART_LL，否则 H4）
4. `init_uart()` 打开 UART，调用 `aml_init()`：
   - 对于 `W1U_UART` 等场景会先打开 `/dev/stpbt`（`BT_DEVICE_PATH`）触发 SDIO 侧 `fops_open` → `config_bt_pmu_reg(ON)` + 固件补丁下载，再关闭；
   - 之后执行 UART 固件下载/HDLC 配置/波特率切换/HCI 参数设置（UART 本身就是 HCI 数据通路）。
5. 若平台是 USB 类型（`aml_w2_u`/`aml_w2l_u`/`aml_w1u`），`hciattach` 则走 `aml_usb_init()`，通过 `/dev/aml_btusb` 完成参数初始化（HCI 由 kernel 驱动内部的 `hci_dev` 提供）。

---

## 8. 现代重构注意点

1. **物理总线归属**：现代驱动若自行管理 SDIO，需要取代旧 WiFi 驱动的 `bt_hi_*`/Power/AON 操作接口；若继续依赖 WiFi 驱动，要保持 `amlbt_if_type`/接口回调语义兼容。
2. **芯片代际差异**：W1/W1U 用 Func5 + `MISC_CTRL bit23` + `AON_A52`；W2/W2L 用 Func7 + `MISC_CTRL bit25` + `AON_A24`（W2L shutdown 用 `AON_A16 bit28`）。
3. **17 位窗口**：所有 BT 寄存器/SRAM 读写都必须正确设置 `RG_SCFG_FUNCx_BADDR_A` 并掩码 `addr & 0x1ffff`。
4. **W1U SDIO 固件补丁**：仅下载 15KB add 区，不要误按完整 ICCM/DCCM 下载流程实现；注意 `0x0cc0006f`（ROM start code）特殊判断。
5. **bus_suspend/err 保护**：现代驱动访问 SDIO 前应检查 WiFi 总线挂起/错误状态，否则可能导致 SDIO 控制器异常或内核崩溃。
6. **GPIO 唤醒**：DT 属性 `btwakeup-gpios`，下降沿触发，按键从 `RG_AON_A17` bit5/6 读取并上报 input 事件；需 `of_find_node_by_name(NULL, "aml_bt")`（现代推荐规范化 DT compatible 匹配）。
7. **工作队列竞态**：旧 W2/W2L 的 `resume_work` 与 platform `.resume` 存在重复逻辑，且 `queue_work` 被注释；现代实现应统一到单一 resume 路径并处理 `bus_suspend_cnt`/`drv_suspend_cnt` 同步。
8. **SDIO 字符设备**：旧 `/dev/stpbt` 打开即触发下载，关闭几乎不释放；现代应实现完整生命周期和错误回滚。
