# Amlogic 旧版 BT 驱动 HCI 数据面 / PM / 调试与共存

本文档整理旧驱动中与 HCI 协议栈交互、数据包组装、RC 列表、PM 协同、调试节点和共存驱动相关的实现细节。传输层细节见对应 USB/SDIO/UART 文档。

---

## 1. HCI 设备生命周期（USB 驱动示例）

以 `w1u/w1u_usb_bt.c`（W2/W2L 结构相同）为例：

### 1.1 分配与注册

`amlbt_hci_dev_init(struct platform_device *dev)`（probe 时调用）：
```c
info = devm_kzalloc(&dev->dev, sizeof(struct aml_bt_info), GFP_KERNEL);
spin_lock_init(&info->lock);
skb_queue_head_init(&info->txq);
info->rx_state = RECV_WAIT_PACKET_TYPE(0);
info->rx_count = 0;
info->rx_skb = NULL;
info->reg_flag = 0;
info->workqueue = alloc_workqueue("bluetooth_wq", WQ_MEM_RECLAIM, 1);
INIT_DELAYED_WORK(&info->receive_work, amlbt_hci_receive);
hdev = hci_alloc_dev();
hdev->bus = 0;                    // 0 = HCI_USB? 实际旧驱动直接置 0
hci_set_drvdata(hdev, info);
SET_HCIDEV_DEV(hdev, &dev->dev);
hdev->open  = amlbt_hci_open;
hdev->close = amlbt_hci_close;
hdev->flush = amlbt_hci_flush;
hdev->send  = amlbt_hci_send_frame;
info->pdev = dev;
platform_set_drvdata(dev, info);
```

`amlbt_register_hci_dev()`：`hci_register_dev(info->hdev)`，成功置 `info->reg_flag=1`。

**注册时机差异**：
- W1U USB：`amlbt_char_close()` 中若 `!info->reg_flag` 调用 `amlbt_register_hci_dev()`（即先完成用户态固件/参数配置，关闭 `/dev/aml_btusb` 后注册 HCI）。
- 2024 `amlbt.c`：`amlbt_usb_char_close()` 中同样在 `!info->reg_flag` 时注册。
- W2/W2L USB：类似；部分路径在 `amlbt_char_close` 中注册。

### 1.2 HCI 回调

| 回调 | 函数 | 说明 |
|------|------|------|
| `hdev->open` | `amlbt_hci_open(hdev)` | 重新 `amlbt_res_init(&amlbt_dev)` + `amlbt_task_start()` + `queue_delayed_work(info->workqueue, &info->receive_work, 0)` 启动接收工作 |
| `hdev->close` | `amlbt_hci_close(hdev)` | `amlbt_hci_flush(hdev)` → `usb_irq_task_quit=1` → `wait_for_completion(&p_bt->comp)` → `amlbt_res_deinit(&amlbt_dev)` |
| `hdev->flush` | `amlbt_hci_flush(hdev)` | `skb_queue_purge(&info->txq)`；若 `receive_work` pending 则 `cancel_delayed_work_sync` |
| `hdev->send` | `amlbt_hci_send_frame(hdev, skb)` | 统计 `cmd_tx/acl_tx/sco_tx`；`skb_push(skb,1)` 写包类型；入 `info->txq`；`amlbt_hci_write_wakeup(info)` 立即发送 |

### 1.3 发送状态机 `amlbt_hci_write_wakeup()`

见 USB 文档 5.4。要点：
- 用 `info->tx_state` 位 `XMIT_SENDING(1)`、`XMIT_WAKEUP(2)`、`XMIT_WAITING(8)` 做单发送者循环；
- 每发送一个 skb，`amlbt_hci_write(skb)` 返回实际发送字节数；若 `len == skb->len` 释放 skb，否则 `skb_pull(skb, len)` 并放回头部重试（部分发送/重入保护）；
- 更新 `hdev->stat.byte_tx`。

### 1.4 接收路径 `amlbt_hci_receive()`

```c
static void amlbt_hci_receive(struct work_struct *work) {
    // 从 p_bt->bt_rx_queue (spinlock 保护) 出队 skb
    // 对每个 skb 调用 hci_recv_frame(info->hdev, skb)
    // 若队列为空，则延迟 10ms 再次调度；否则立即 0 延迟调度
}
```

- 传输线程（`amlbt_firmware_data_process`）收到事件/ACL 后构造 skb 推入 `bt_rx_queue`，然后 `queue_delayed_work(info->workqueue, &info->receive_work, is_empty ? msecs_to_jiffies(10) : 0)`。
- 因此 HCI 数据上报不在轮询线程上下文直接调用 `hci_recv_frame`，而是通过独立 workqueue 解耦。
- `struct aml_bt_info` 还包含 `rx_state/rx_count/rx_skb` 用于旧式 H4 状态机解析（新固件共享 FIFO 模式下主要用 `process_evt/data_to_skb`）。

### 1.5 数据包组装（`amlbt_process_evt_to_skb` / `amlbt_process_data_to_skb`）

- **事件**：
  - 输入为固件 EVT FIFO 原始字节（事件记录连续存放）；
  - 解析每个记录的事件头（event code、length），检查长度合法性；
  - 构造 `skb`（`alloc_skb` + `skb_reserve` + `skb_put`），填入 HCI 包类型 `HCI_EVENT_PKT (0x04)` 与事件内容；`hci_skb_pkt_type(skb)` 设置正确；
  - 推送 `bt_rx_queue`。
- **ACL**：
  - 输入为 DATA FIFO 数据，每条记录包含 ACL handle/长度/数据（4 字节对齐：`aligned_len = (len+3)&~3`）；
  - 逐条取出，`total_pkt_len = payload_len + 2 (handle) + 2 (length) + ...`，检查不超过 `HCI_MAX_ACL_SIZE=1021`；
  - 构造 skb 时写入 HCI ACL 头（handle+flags、dlen），随后 payload；
  - 推入 `bt_rx_queue`；
  - 解析异常（长度 0 或 >1024 等）返回 -1 触发 recovery。
- **15.4（W2L）**：`HCI_15P4_PKT=0x10` 类型记录单独处理（`amlbt_send_15p4_data` 发送；接收解码后转给 15.4 路径）。

### 1.6 旧式自定义控制命令（`amlbt_char_write` / `amlbt_hci_send_frame`）

- 用户态写 `/dev/aml_btusb`（非 FT/下载模式）时，`amlbt_char_write()` 解析：
  - 首字节为 HCI 包类型（1=cmd, 2=acl, 3=sco），按 `amlbt_send_hci_cmd/data` 发送；
  - 2024 `amlbt.c` 在 `download_fw` 模式下解析 `0xf3fe/0xf1fe/0xf2fe` 固件下载协议；
  - `amlbt_char_read()` 读取固件事件/数据或 FT 模式响应。

---

## 2. RC 列表、MAC 与 PM Wakeup Lock（`rc_list.c`）

每款芯片目录都有独立副本 `w1u/rc_list.c`、`w2/rc_list.c`、`w2l/rc_list.c`，接口一致：

| 函数 | 作用 |
|------|------|
| `amlbt_rc_list_init(dev, write_sram, read_sram, write_word, read_word)` | 创建 sysfs 属性（`dev_attr_rc_list`，名称 `AML_BT_CHAR_RCLIST_NAME`），初始化 `list_dev` wakeup source |
| `amlbt_write_rclist_to_firmware()` | 将 `rc_list[]`（最多 `MAX_MAC_LIST` 条 6 字节 MAC）写入固件共享内存（USB: `FIFO_FW_MANFDATA_ADDR` 附近的 `RC_MANFDATA_LEN` 区；SDIO: 通过传入的 `write_word/sram` 回调） |
| `amlbt_clear_rclist_from_firmware()` | resume 后清除/同步状态 |
| `amlbt_wakeup_lock()` / `amlbt_wakeup_unlock()` | 根据是否有 used RC 条目调用 `__pm_stay_awake` / `__pm_relax` 持有/释放 wakeup source（`amlbt_wakeup_source`） |
| `amlbt_rc_list_deinit(dev)` | 销毁 sysfs 属性、释放 wakeup source |

- sysfs 读写格式：输出/输入 `xx:xx:xx:xx:xx:xx;` 分号分隔的 MAC 列表（`mac_to_str`）。
- wakeup source 名及 `wake_mux` 状态记录在 `list_bt_t`。
- 2024 `amlbt.c` 额外支持统一 USB/SDIO 的 RC/厂商数据写入（`amlbt_write_rclist_to_firmware` 等）。

### 2.1 设备树 / 节点

旧驱动常常硬编码查找节点：
- `of_find_node_by_name(NULL, "aml_bt")` 读取 `btwakeup-gpios`（SDIO 驱动）。
- 现代驱动使用 `of_parse_phandle`/`devm_gpiod_get` + 明确的 `compatible`。

---

## 3. 功耗管理（PM）实现对比

### 3.1 电源状态标志（W1U USB 为例）

```c
#define BT_DRV_STATE_SUSPEND_ENTRY BIT(0)
#define BT_DRV_STATE_SUSPEND       BIT(1)
#define BT_DRV_STATE_RESUME        BIT(2)
#define BT_DRV_STATE_RECOVERY      BIT(3)
```
主线程 `amlbt_irq_task()` 每轮调用 `amlbt_drv_state_process()`：
- `RECOVERY`：置 quit、wake_up 等、complete → `BT_DRV_CLOSED`
- `SUSPEND_ENTRY`：调用 `amlbt_suspend_fw(p_bt)`：
  - `amlbt_write_rclist_to_firmware()`
  - 置 `RG_AON_A52 bit26`
  - 成功则清 `SUSPEND_ENTRY`、置 `SUSPEND`，返回 `BT_DRV_SUSPEND`；失败置 `RECOVERY`
  - `up(&p_bt->sr_sem)`
- `SUSPEND`：返回 `BT_DRV_SUSPEND`（主循环 sleep 轮询）
- `RESUME`：`amlbt_resume_fw()` 成功则清 RESUME，`up(sr_sem)`，`msleep(1000)`（旧代码存在 1s sleep）。

### 3.2 W1U USB 的 `amlbt_suspend` / `amlbt_resume`（platform_driver）

```c
static int amlbt_suspend(struct platform_device *dev, pm_message_t state)
{
    // 若 firmware_start 且非 recovery:
    //   while (dr_state & BT_DRV_RESUME) ... 等待 resume
    //   读 RG_AON_A52 清 bit26（写回）
}
static int amlbt_resume(...) { ... }
```
（注意 W1U USB 源码中 suspend 的实际实现与 5.1 描述略有不同：旧代码在 platform suspend 里直接清 A52 bit26，而 state 状态机留给其他路径/未来版本。）

### 3.3 early_suspend / lateresume

- 注册级别 `EARLY_SUSPEND_LEVEL_DISABLE_FB`；W1U USB 的 `amlbt_earlysuspend` 为空，`amlbt_lateresume` 等待 `dr_state & BT_DRV_RESUME`（最多 100×10ms）后清 `RG_AON_A52 bit26` 并清 `input_key`。
- SDIO W1U：`bt_earlysuspend` 空，`bt_lateresume` 清 `RG_AON_A52 bit26`、`irq_handle=0`。

### 3.4 内核内建 PM（W2/W2L）

详见 [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) 第 5 节：
- suspend：等 `bus_suspend_cnt==0` → 写 rclist → 置 AON_A24 bit26 → 清 bit25。
- resume：置 bit25 → `amlbt_wake_fw`（A16 bit0=0, bit1=1）→ 等 `AON_A17 bit29 == 0` → 清 rclist。
- 部分平台使用 `resume_wq` 工作队列异步 resume。
- `amlbt_check_usb()` / `amlbt_wakeup_lock()` 在 USB 挂起期间阻塞/自旋等待 bus 恢复（`g_udev->state == USB_CONFIGURED`，500×20ms 超时）。

### 3.5 `g_wifi_pm` 与 WiFi/BT 协同

`struct aml_pm_type { atomic_t bus_suspend_cnt; atomic_t drv_suspend_cnt; atomic_t is_suht_down; atomic_t wifi_enable; }`
（定义见 `common.h`，各芯片有 `g_wifi_pm`/`w2_g_wifi_pm`/`w2l_g_wifi_pm` 等全局实例）

- WiFi USB `auc_suspend` 等待 BT `AON_A24 bit25` 清零（最长 8s），再等 `drv_suspend_cnt`（12s），最后置 `bus_suspend_cnt=1`。
- BT 驱动在 `amlbt_resume_fw()` 中检查 `bus_suspend_cnt == 0`（且 WiFi 已配置 USB）才执行唤醒；`amlbt_check_usb()` 等待 `g_udev->state == USB_CONFIGURED`。
- shutdown 时 WiFi `auc_shutdown` 调用 `g_bt_shutdown_func`（BT 驱动注册的 `amlbt_shutdown_func`：写 rclist + 置 shutdown 位），再调用 WiFi `lp_shutdown_func`，最后写 `RG_AON_A16 bit28`。
- 设备链接 `device_link_add(&amlbt_device.dev, &g_udev->dev, DL_FLAG_PM_RUNTIME|DL_FLAG_STATELESS)` 保证 USB 设备 runtime PM 顺序；`amlbt_unbind_bus()` 解除。

---

## 4. 调试接口

### 4.1 debug_dev.c

- 各芯片目录 `debug_dev.c/h`：提供字符/调试接口（132 行左右），用于读写 BT 寄存器/状态，导出信息类似：
  - 创建类/设备节点（请使用旧代码 `amlbt_debug_*`，具体名称因文件而异）；
  - 通过回调 `write_word/read_word` 读写寄存器（如 `RG_BT_PMU_*`、`RG_AON_*`、`RG_TX_AGAIN`、`RG_TX_DGAIN`）。
- `coex_driver/hci_aml.c` 的 debugfs：
  - `/sys/kernel/debug/aml_btz/aml_btz_dbg_lvl`：读/写日志级别。
- `hci_aml_btlog.c`：`/dev/bt_logctrl` 控制 `RG_AON_A59 bit0-1` FW 日志。

### 4.2 固件 PC 采样

`amlbt_show_fw_debug_info()`：
- W1U USB：读 `REG_PMU_POWER_CFG (0xf03040)`，每 10ms 读 `REG_FW_PC (0x200034) >> 6` 三次；
- W1U/W2 SDIO 与 W2L SDIO/PCIe 相同；
- 用于判断固件是否正常运行（PC 在变化/合理范围）。

### 4.3 驱动日志级别

`g_dbg_level`（W1U 模块参数，默认取决于 `w1u_bt_entry.c` 导出参数；W2 可能无导出），等级 0-6：`FATAL/ERROR/WARN/INFO/POINT/DEBUG/ALL`。

### 4.4 版本与模块信息

- `w1u_bt_entry.c`：`MODULE_DESCRIPTION(AML_W1US_VERSION)` 等；
- 各驱动头部版本宏：
  - W1U USB `AML_W1UU_VERSION`
  - W1U SDIO `AML_W1US_VERSION`
  - W2 USB/SDIO/PCIe `AML_W2U_VERSION/AML_W2S_VERSION/AML_W2P_VERSION`
  - W2L `AML_W2LU_VERSION/AML_W2LS_VERSION`
  - 2024 `amlbt.c` `AML_BT_VERSION 0x20240904`

---

## 5. 共存（`coex_driver`）

文件：`coex_driver/hci_aml.c/h`、`hci_aml_thread.c/h`、`hci_aml_zigbee.c/h`、`hci_aml_btlog.c/h`。

- 模块初始化 `aml_init()`：
  - `aml_thread_init()`：创建 `/dev/aml_thread` 字符设备与接收队列处理；
  - `aml_zigbee_init()`：创建 `/dev/aml_zigbee`；
  - `aml_coex_debugfs_init()`；
  - `hci_uart_register_proto(&aml_coex_proto)` 注册协议 `"AML"`（id `HCI_UART_LL`）。
- 协议回调：
  - `.open`：分配 `struct aml_coex_struct`，初始化 `txq/rxq/thread_rxq/zigbee_rxq` 和 `txq_mutex`，`hu->priv = aml_coex`，保存 `amlhci = hu`。
  - `.close`：清空队列、销毁 mutex、释放 rx_skb、`kfree(aml_coex)`、`amlhci=NULL`。
  - `.recv`：检查 `hu->hdev` 与 `HCI_UART_REGISTERED`，调用 `aml_h4_recv_buf()` 用 `aml_coex_recv_pkts[]` 分帧（含 15P4）。
  - `.enqueue`：push 包类型，`skb_queue_tail(&txq)`（mutex 保护）。
  - `.dequeue`：从 txq 出队。
  - `.flush`：清空所有队列。
- `aml_coex_recv_frame()`：仅处理 `HCI_15P4_PKT`，首字节区分 thread/zigbee 类型并分发。
- `hci_aml_thread/zigbee` 提供字符设备，供用户态 Thread/Zigbee 协议栈读写帧（最大 `THREAD_MAX_FRAME_SIZE=1024`/`ZIGBEE_MAX_FRAME_SIZE=1024`）。
- W1/W1U/W2 的 HCI 数据面走 UART H4（协议 `"aml"`），W2L 支持 15.4（协议 `"aml_15p4"`，AUDIO 下 `HCI_UART_LL`）。
- W2L 芯片的 15.4 数据也存在于 USB/SDIO 专用 FIFO（见各传输文档），旧内核驱动只对 USB 做了 `amlbt_send_15p4_data` 和 RX 解析，SDIO 未见 15.4 数据面实现（由 UART/coex 负责）。

---

## 6. 错误处理与恢复机制汇总

| 机制 | 位置 | 行为 |
|------|------|------|
| `BT_DRV_STATE_RECOVERY` | USB 驱动 | 置位后主线程退出、complete `comp`、`char_close`/`hci_close` 清理；重新打开字符设备触发重新初始化/下载 |
| `amlbt_check_usb()` | USB 驱动 | 检查 `g_udev->state == USB_CONFIGURED`；失败时置 `RESTORE`/recovery |
| `usb_state_detect.bus_err` / `bus_reset_ongoing` / `is_recy_ongoing` | 2024 `amlbt.c`、WiFi 驱动 | 读写前检查；必要时等待 `0xa10004 == 0x1b8e` 并设置 `bt_recovery=1` |
| `bus_suspend_cnt` | WiFi/BT 共享 | 非 0 时 SDIO bt_hi_* 直接拒绝访问；USB 驱动检查 `g_wifi_pm.bus_suspend_cnt` |
| `usb_irq_task_quit` | USB 驱动 | char_close/hci_close 时置 1，等待 `comp` 完成，确保 kthread 停止 |
| `sr_sem` / `usb_irq_sem` / `rd_wait_queue` | USB 驱动 | 同步 suspend/resume、poll 完成、字符读等待 |
| `fwdead_value` / `download_end` / `download_flag` | 2024 `amlbt.c` | 下载阶段状态与恢复重下 |
| SDIO `bus_err`/`is_recy_ongoing` | W2L SDIO | `amlbt_sdio_read/write_sram` 在错误/恢复期间直接返回不访问 |
| `amlbt_ioctl` / `btusbchr_ioctl` | 字符设备 | 查询 recovery/PID/寄存器/版本，设置寄存器/HCI 命令/shutdown 等 |

---

## 7. 已知遗留问题（重构需关注）

1. **SCO 未实现**：`amlbt_hci_write()` 的 `HCI_SCODATA_PKT` 分支为空；HCI SCO 流量在 USB/SDIO 路径被丢弃。
2. **轮询延迟**：USB RX 通过轮询 SRAM（8ms/1ms），不是中断驱动；`amlbt_submit_poll_urb` 名称与实际实现不符。
3. **固件头偏移不一致**：W1U 12 字节头 vs 驱动 `+8` 偏移（见 FIRMWARE 文档）。
4. **硬编码 DT 节点名**：`of_find_node_by_name(NULL, "aml_bt")`。
5. **early_suspend 与 platform suspend 双轨并存**，状态易冲突（USB 驱动同时存在 `early_suspend/lateresume` 与 `platform_driver.suspend/resume`）。
6. **潜在宏/掩码差异**：`RG_AON_A53` 的 `system<<23`、`can_switch_SBT<<21` 在不同平台掩码不一致。
7. **死循环等待**：`config_bt_pmu_reg(ON)` 等待 `PMU_ACT_MODE` 无超时。
8. **W2L shutdown 位** 使用 `AON_A16 bit28` 而 W2 使用 `AON_A24 bit27`，需按平台区分。
9. **大量跨模块 extern 依赖**（`g_wifi_pm`、`g_udev`、`g_hif_sdio_ops` 等），现代驱动应抽象为平台总线接口并解决初始化顺序竞态。
