# Amlogic 旧版 BT 驱动 USB 传输层详解

涉及文件：

- `aml_bt/aml_bt/w1u/w1u_usb_bt.c`（4184 行）
- `aml_bt/aml_bt/w2/w2_usb_bt.c`（4412 行）
- `aml_bt/aml_bt/w2l/w2l_usb_bt.c`（4529 行）
- `aml_bt/aml_bt/usb_driver_bt/amlbt.c`（5065 行，2024 统一驱动）
- 公共辅助：`w1u/common.c`（FIFO 工具）
- WiFi 侧 USB 公共层：`w2-aml/aml_drv/aml_bus/{usb_common.c,w2_usb.c}`

---

## 1. 架构模型

```
BlueZ (HCI)  <--> struct hci_dev (hdev->send/open/close/flush)
                        |
                amlbt_hci_send_frame / amlbt_hci_write_wakeup
                        |  skb txq
                        v
             ┌─────────────────────────┐
             │ 协议封装/共享 SRAM FIFO │
             │  CMD FIFO / TX QUEUE    │
             └─────────────────────────┘
                        | amlbt_write_sram / read_sram
                        v
              CBW 命令包（512B, EP1 或 EP2）
                        |
             USB 物理接口（由 WiFi USB 公共驱动拥有）
                        |
              ┌─────────────────────────┐
              │  bt chip 内共享 SRAM    │
              │  0x93xxxx / 0x0050xxxx  │
              └─────────────────────────┘
                        ^
            轮询读取 EVENT_Q (2364字节) + DATA Q
                        |
                kthread aml_irq_task
                        v
        amlbt_firmware_data_process -> skb -> hci_recv_frame
```

### 关键特点

1. **USB 物理设备由 WiFi 驱动（`w*_comm`/`usb_common`/`w2_usb.c`）枚举并持有**：
   - W1U 驱动直接持有 `extern struct usb_device *g_udev;` 和 `struct mutex auc_usb_mutex`。
   - W2/W2L 驱动持有 `w2_g_udev`，2024 版 `amlbt.c` 通过 WiFi 导出的 `g_auc_hif_ops`（`hi_write_word_for_bt` 等）访问。
2. **BT 驱动创建平台设备/字符设备**（`aml_btusb`，`/dev/aml_btusb`），`probe` 时初始化 `hci_dev`（`hci_alloc_dev`/`hci_register_dev`）、input 设备（遥控按键）、early_suspend，以及 RC list sysfs。
3. **BT 与芯片共享 SRAM 中的固定数据结构和队列**，通过 USB 命令（CBW）读写 SRAM/寄存器。
4. **RX 采用主线程轮询**：驱动没有使用 USB 中断端点接收数据，而是启动内核线程 `aml_irq_task`，周期性读取 `HI_USB_EVENT_Q_ADDR` 起始的 2364 字节（含各 FIFO 指针、type/event 内容）；`amlbt_submit_poll_urb()` 实际调用 `amlbt_read_sram` 同步读取，并非真正的异步 URB（函数名历史遗留）。
5. **TX**：HCI COMMAND 写入 CMD FIFO 并更新写指针；HCI ACL 数据写入 8 个固定大小 TX 队列并更新队列状态三元组；SCO 在旧驱动中未处理（`case HCI_SCODATA_PKT:` 为空）；W2L 额外支持 15.4 数据通道。

---

## 2. USB 端点与 CBW 命令协议

### 2.1 CBW 结构（`struct crg_msc_cbw`，512 字节 packed）

```c
#define AML_SIG_CBW   0x43425355   /* 'USBC'，USB Mass Storage CBW 签名 */
#define AML_XFER_TO_DEVICE 0
#define AML_XFER_TO_HOST   0x80
#define AML_USB_CONTROL_MSG_TIMEOUT 3000 /* ms */
#define WRITE_SRAM_DATA_LEN 477

struct crg_msc_cbw {
    uint32_t sig;        /* = AML_SIG_CBW */
    uint32_t tag;        /* = 0x5da729a0 */
    uint32_t data_len;
    uint8_t  flag;       /* 0=OUT, 0x80=IN */
    uint8_t  lun;
    uint8_t  len;        /* = 16 */
    uint32_t cdb[4];     /* [0]=opcode, [1]=addr, [2]=data/param, [3]=len */
    uint8_t  reserved;   /* 32 字节对齐 */
    uint8_t  buf[480];   /* 可内联数据（W2 使用 resv[401] 等） */
} __attribute__((packed));
```

`auc_build_cbw(cbw, dir, len, cdb0, cdb1, cdb2, cdb3)` 填充：
- `sig=0x43425355`, `tag=0x5da729a0`, `data_len=len`, `flag=dir`, `len=16`, `lun=0`
- `cdb[0]=cdb0(opcode)`, `cdb[1]=(u32)cdb1 (addr)`, `cdb[2]=(u32)(unsigned long)cdb3`, `cdb[3]=cdb4(len)`

### 2.2 命令 opcode（`enum auc_cmd`）

```c
enum auc_cmd {
    CMD_DOWNLOAD_WIFI = 0xC1,
    CMD_START_WIFI,
    CMD_STOP_WIFI,
    CMD_READ_REG,
    CMD_WRITE_REG,
    CMD_READ_PACKET,
    CMD_WRITE_PACKET,
    CMD_WRITE_SRAM,
    CMD_READ_SRAM,
    CMD_OTHER_CMD,
};
```

各操作对应的 USB 传输序列（W1U/W2/W2L USB 驱动）：

| 操作 | CBW 方向/opcode | 命令阶段 | 数据阶段 |
|------|----------------|----------|----------|
| `amlbt_write_word(addr,data,ep)` | OUT, `CMD_WRITE_REG`, `cdb[1]=addr`, `cdb[2]=data`, `cdb[3]=len(4)` | `usb_bulk_msg(usb_sndbulkpipe(ep), sizeof(cbw)=512, timeout 3000ms)` | 无（数据放在 CBW 的 cdb[2]） |
| `amlbt_read_word(addr,ep,&val)` | IN, `CMD_READ_REG`, len=4 | `usb_bulk_msg(sndbulkpipe, cbw, 512)` | `usb_bulk_msg(rcvbulkpipe, 4 字节)` |
| `amlbt_write_sram(buf,addr,len,ep)` | OUT, `CMD_WRITE_SRAM`, `cdb[1]=addr`, `cdb[3]=len` | 发 512B CBW | 另发 `usb_bulk_msg(sndbulkpipe, buf, len)`（kmalloc GFP_ATOMIC，≤20KB） |
| `amlbt_read_sram(buf,addr,len,ep)` | IN, `CMD_READ_SRAM`, len | 发 512B CBW | `usb_bulk_msg(rcvbulkpipe, kmalloc, len)` |
| `auc_send_cmd(addr,len)`（W1U 固件中转） | IN?, `CMD_OTHER_CMD`（`AML_XFER_TO_HOST`），`cdb[1]=addr`, `cdb[3]=len` | 仅发 512B CBW 到 EP1，无数据阶段 | 由 FW 将 RFU SRAM 数据搬运到目标 |

**注意**：
- 所有访问都在 `USB_BEGIN_LOCK()/USB_END_LOCK()`（`mutex_lock(&auc_usb_mutex)` 或 `w2_auc_usb_mutex`）下串行化。
- 缓冲 `g_cmd_buf` 通过 `kzalloc(sizeof(*g_cmd_buf), GFP_DMA | GFP_ATOMIC)` 分配，DMA 对齐。
- `amlbt_write_word/read_word` 会检查 `BT_DRV_STATE_SUSPEND`（处于 suspend 时返回 -2），并调用 `amlbt_check_usb()` 确保 `g_udev->state == USB_CONFIGURED`；若接口处于 suspend `amlbt_wakeup_lock()` 会激活 wakeup source 并等待 USB 恢复（最长 500×20ms = 10s）。
- W2 的 `w2_usb.c` 还有专属扩展：
  - `BT_INTR_TRANS_FLAG = 0xc6a780c2`，BT 命令走 `USB_EP2`，数据回读可走 `usb_rcvintpipe(EP1)`；
  - 支持 `CMD_DOWNLOAD_BT`；
  - CBW 的 `resv[401]` 用于携带 RX read pointer 确认（`w2_auc_cmd_rxrd_set` / `UPDATE_FLAG 0x11223344`）；
  - 当 `w2_coex_flag && len < 477` 时支持把 SRAM 写数据内联在 CBW 的 `resv` 中（`auc_build_cbw_add_data`）。
  - `EP4~EP7` 属于 WiFi，BT 使用 `USB_EP1`/`USB_EP2`；`w2_usb.c` 中把对 EP4-7 的 BT 访问重定向到 EP1。

### 2.3 USB 端点使用差异

| 平台 | 寄存器/命令端点 | 数据端点（RX/TX SRAM） | 备注 |
|------|----------------|------------------------|------|
| W1U USB | `USB_EP1`（bulk） | `USB_EP1`（bulk，同一端点） | `auc_send_cmd` 固定 `usb_sndbulkpipe(USB_EP1)` |
| W2 USB | `USB_EP2`（bulk） | `USB_EP2` | W2 平台驱动中 `BT_EP = USB_EP2` |
| W2L USB | `USB_EP2` | `USB_EP2` | 同上 |
| 2024 `amlbt.c` | `USB_EP2`（`bt_write_word` 等通过 `g_auc_hif_ops`，由 `w2_usb.c` 处理） | `USB_EP2` | 同时支持 W1U/W2/W2L |
| WiFi 公共层 | `USB_EP1`/`USB_EP4` | EP4-7 | `w2_usb.c` 的 `WIFI_READ_CMD=0`, `BT_READ_CMD=1` |

W1U 的 `struct usb_device *g_udev`、`auc_usb_mutex` 由 WiFi 的 `w1u_comm` 模块导出；W2/W2L 类似导出 `w2_g_udev`、`w2_g_auc_hif_ops`。

---

## 3. 共享 SRAM 内存映射

### 3.1 W1U（`w1u/w1u_usb_bt.c`）

```
Rx Queue:     0x938000 - 0x939020  (1032*4 = 0x1020)
Tx Queue:     0x939020 - 0x93b060  (1032*8 = 0x2040)
USB mem:      0x93b060 - 0x93b260  (512 bytes)
Event/指针区: 0x93b260 - 0x93c260  (0x1000)
Command FIFO: 0x93c260 - 0x93ca60  (2048 bytes)
DRIVER_FW_STATUS: 0x93d7fc (4 bytes)
WF_SRAM_RFU_ADDR: 0x938000 (固件下载中转区)
```

Event 指针区（相对 `HI_USB_EVENT_Q_ADDR = 0x93b260`）：

> **指针语义（重要）**：这些读写指针保存的是**环内偏移（off_t，0..size-1）**，不是 BT SRAM 绝对地址。旧驱动 `gdsl_fifo_init()` 将 `r/w` 初始化为 0，`gdsl_fifo_get_data()/copy_data()` 以 `base_addr + offset` 读写，并把偏移写回固件指针寄存器（写入前做 `& 0xff` / `& 0x1fff` 等掩码）。

| 偏移 | 寄存器 | 说明 |
|------|--------|------|
| +0x00 | `FIFO_FW_RX_TYPE_R` | Rx Type FIFO 读指针（4 字节，环内偏移；驱动更新） |
| +0x04 | `FIFO_FW_EVT_R` | HCI Event FIFO 读指针（环内偏移） |
| +0x08 | dummy | 保留 |
| +0x0c | `FIFO_FW_DATA_R` | Rx Data FIFO 读指针（环内偏移） |
| +0x10 | `FIFO_FW_DATA_W` | Rx Data FIFO 写指针（环内偏移，FW 更新） |
| +0x14 | sink mode status | `p_bt->sink_mode` 写入 |
| +0x1c/+0x20/+0x24 | dummy / Type W / Evt W | Type FIFO 写指针 = +0x20，Event 写指针 = +0x24（环内偏移） |
| +0x3c | `FIFO_FW_RX_TYPE_ADDR` | Type FIFO 数据区，长 256 字节（每项 4 字节：类型+长度等） |
| +0x13c | `FIFO_FW_EVT_ADDR` | HCI Event FIFO 数据区，长 2048 字节 |
| +0x93c（`2364 = POLL_TOTAL_LEN` 之后） | `FIFO_FW_MANFDATA_ADDR` | 遥控器/厂商数据 48 字节 |
| `POLL_TOTAL_LEN + 2*48` | `FIFO_FW_MAC_ADDR` | MAC 地址区 |

- `FIFO_FW_DATA_ADDR = HI_USB_RX_Q_ADDR = 0x938000`，长度 `FIFO_FW_DATA_LEN = USB_RX_Q_LEN*4 = 1032*4 = 4128`。
- `TX_Q_PRIO_ADDR = HI_USB_MEM_ADDR + 0x18`，每个 TX 队列 16 字节：prio、acl_handle、status、dummy，共 8 组。

### 3.2 W2 / W2L（`w2_usb_bt.c` / `w2l_usb_bt.c`）

```
Event FIFO / 指针: 0x00514000 (0x14000..0x141fc; POLL_TOTAL_LEN=2364)
Rx Queue:          0x00500000 (4096 bytes)
Tx Queue:          0x00508000 - 0x0050a3fc (8*1032? 9212 bytes)
Register RAM:      0x00510000 - 0x00510200 (512 bytes)
Command FIFO:      0x00518000 - 0x00519000 (4096 bytes)
DRIVER_FW_STATUS:  0x005101fc
W2L 15.4 RX/TX:    0x00702000 / 0x00703000 (各 0x800)
W2L 15.4 指针:     0x0050053c(rx_w) / 0x00500540(rx_r) / 0x00500544(tx_w) / 0x00500548(tx_r)
```

W2/W2L 的 Event 布局与 W1U 相同偏移（`RX_TYPE_ADDR = EVENT_Q+0x3c`，`EVT_ADDR = EVENT_Q+0x13c`，`FIFO_FW_DATA_ADDR = RX_Q=0x500000`，`FIFO_FW_CMD_ADDR = CMD_Q=0x518000`），但 `DRIVER_FW_STATUS` 位于 `0x005101fc`，`FIFO_FW_CMD_LEN = 4096`。

**W2L 15.4 帧结构：**
- `HCI_15P4_PKT = 0x10`；
- 接收事件 Q 中额外有 `15.4 rx data fifo r/w`（+0x08/+0x1c）和 `15.4 data tx fifo r/w`（+0x28/+0x2c）；
- 发送/接收函数：`amlbt_send_15p4_data()`、`amlbt_process_data_to_skb()` 中处理类型 0x10。

**2024 `amlbt.c` 内存映射（按芯片运行时选择）：**

| 芯片 | ICCM 大小 | DCCM 大小 | RX_TYPE_ADDR | EVT_ADDR | CMD FIFO | TX_Q | FW_STATUS |
|------|-----------|-----------|--------------|----------|----------|------|-----------|
| W1U | 0x10000 | 0x10000 | —（早期表） | — | 0x93c000/len 2048, rd 0x93c800, wr 0x93c804 | 0x938000, prio 0x93c814 | 0x93d7fc |
| W2 | 0x40000 | 0x20000 | 0x50003c | 0x50013c | 0x518000 len 4096, rd/wr 0x510000/0x510004 | 0x508000, prio 0x510018 | 0x5101fc |
| W2L | 0x38000 | 0x20000 | 0x50003c | 0x50013c | 0x518000 len 4096 | 0x508000, prio 0x510018 | 0x5101fc |

（注：`amlbt.c` 的 W1U 表与旧 `w1u_usb_bt.c` 有偏移差异，如 CMD queue 0x93c000 vs 0x93c260；实际实现时应以旧驱动/芯片验证为准。）

---

## 4. RX 流程

### 4.1 轮询主循环 `amlbt_irq_task()`

```c
while (1) {
    ret = amlbt_drv_state_process(p_bt);   // 处理 SUSPEND/RESUME/RECOVERY/QUIT
    if (ret == BT_DRV_NONE && suspend_value != SUSPEND) {
        down_interruptible(&p_bt->usb_irq_sem);   // 等待 amlbt_submit_poll_urb 完成
        if (p_bt->usb_rx_len == POLL_TOTAL_LEN) {
            err = amlbt_firmware_data_process(p_bt);
            if (err == -1) { 设置 RECOVERY, complete(comp), wake_up, break; }
            if (err == -2) continue;
            amlbt_polling_time_check(p_bt); // sink_mode? polling_time=1000 : 8000 (us)
        }
        usleep_range(polling_time, polling_time);
        p_bt->usb_rx_len = 0;
        amlbt_submit_poll_urb(p_bt);   // 读 2364 字节 -> 置 usb_rx_len -> up(sem)
    } else if (ret == BT_DRV_CLOSED) break;
    else if (ret == BT_DRV_SUSPEND || RESUME) usleep_range(polling_time, polling_time);
}
```

`amlbt_submit_poll_urb()`：
```c
ret = amlbt_read_sram(p_bt->usb_rx_buf, HI_USB_EVENT_Q_ADDR, POLL_TOTAL_LEN=2364, USB_EP1/EP2);
if (ret) { usb_rx_len=0; up(&usb_irq_sem); return ret; }
usb_rx_len = 2364;
up(&usb_irq_sem);
```

`amlbt_polling_time_check()`：`sink_mode != 0` → `polling_time = 1000`（1ms）；否则 `8000`（8ms，模块参数可覆盖）。

### 4.2 `amlbt_firmware_data_process()`

1. **按键检测（可选）**：若 `p_bt->input_key`，通过 USB 读 `RG_AON_A17`，取 `(val >> 5) & 0x3`，非 0 时调用 `get_btwakeup_work(key_value)` 上报 POWER/NETFLIX 键。
2. **解析轮询块中的指针**（W1U 示例；读/写指针均为环内偏移，需与 `r`/`size` 做取模运算，不能当作绝对地址）：
   ```c
   fw_type_fifo->w = le32(p_buf[32..35]);  // EVENT_Q+0x20
   if (w == r) return 0;                    // 无新数据
   fw_evt_fifo->w  = le32(p_buf[36..39]);  // +0x24
   fw_data_fifo->w = le32(p_buf[16..19]);  // +0x10
   sink_mode       = le32(p_buf[20..23]);  // +0x14
   ```
3. **Type FIFO**：
   - `read_fifo.base_addr = &p_buf[0x3c]`，`r/w/size=256`
   - `gdsl_fifo_get_data()` 取出 `type_buff`（4 字节粒度）
   - 校验 `type_buff[0]` 必须为 `HCI_ACLDATA_PKT(0x02)` 或 `HCI_EVENT_PKT(0x04)`；否则报错返回 -1（进入 recovery）
   - 更新 `fw_type_fifo->r`
4. **Event FIFO**：若 `evt w != r`，从 `&p_buf[0x13c]` 拷贝至 `fw_read_buff`（最多 2048），更新读指针，调用 `amlbt_process_evt_to_skb(p_bt, fw_read_buff, evt_size)`。
5. **Data FIFO**：若 `data w != r`，先调用 `amlbt_read_sram(fw_data_buff, FIFO_FW_DATA_ADDR, FIFO_FW_DATA_LEN, EP)` 读取整个 4128 字节数据区，再从 `fw_data_buff` 按 FIFO r/w 解析出真实数据（`gdsl_fifo_get_data`），更新 `fw_data_fifo->r`，调用 `amlbt_process_data_to_skb()`。
6. **回写 16 字节读指针到固件**：
   `read_reg[0:4]=type_r`, `read_reg[4:8]=evt_r`, `read_reg[12:16]=data_r`（低 13 位 `&0x1fff`），一次 `amlbt_write_sram(&read_reg[0], FIFO_FW_RX_TYPE_R, 16, EP)` 写回（覆盖 `+0x00` 到 `+0x0f`，中间 `+0x08` 写 0）。
7. 若任何读写返回 -2（suspend）：恢复所有 FIFO 指针快照并返回 -2，主循环 continue（不进入 recovery）。

### 4.3 skb 组装

- **Event** (`amlbt_process_evt_to_skb`)：每个 event 记录包含 type/len/数据；构造 `skb` 加 HCI event 头，交给 `hci_recv_frame(info->hdev, skb)`；随后 `queue_delayed_work(info->workqueue, &info->receive_work, ...)` 唤醒 BlueZ 接收工作。
  - 对 `HCI_EVENT_PKT` 特殊解析可能包含 vendor event（如 `0xff`）与 15.4 类型。
- **ACL** (`amlbt_process_data_to_skb`)：数据区记录格式为 `[handle u16][len u16?][data...]` + 4 字节对齐；逐条解析，`aligned_len = (len + 3) & ~3`，分配 skb 并 `skb_put`，加 HCI ACL 头后 `hci_recv_frame()`；若 FIFO 满/长度异常返回 -1 触发 recovery。
- `bt_rx_queue`（skb 队列）与延迟工作 `receive_work` 配合：`amlbt_hci_receive()` 将队列中的 skb 提交给 `hci_recv_frame`，队列非空时立即再次调度，空时延迟 10ms。

### 4.4 W2/W2L 差异

- W2/W2L 的 RX 类型/事件/数据解析流程与 W1U 相同，但：
  - 增加了 **Rx index FIFO**（`HI_USB_EVENT_Q_ADDR+0x28` 数据区 20 字节；`+0x08` 读指针、`+0x1c` 写指针），用于指示数据区中每条记录的长度/偏移；
  - W2L 有 15.4 RX/TX FIFO 及独立指针（`0x0050053c..0x00500548`）；
  - `amlbt_process_data_to_skb` 区分 `HCI_15P4_PKT` 类型。

---

## 5. TX 流程

### 5.1 HCI 命令发送 `amlbt_send_hci_cmd()`

```c
length = len + 1;                      // 先 +1? 实际返回长度加 1
len = (len + 3) & 0xfffffffc;          // 4 字节对齐
// step1: 从固件读 Command FIFO 读指针
amlbt_read_word(FIFO_FW_CMD_R, EP, &val);
tx_cmd_fifo->r = (unsigned char*)val;
// step2: 将命令写入 CMD FIFO (gdsl_write_data_by_ep -> 通过 SRAM 写入)
gdsl_write_data_by_ep(tx_cmd_fifo, data, len, EP);
// step3: 写回写指针（地址 FIFO_FW_CMD_W，值 w & 0xfff）
amlbt_write_word(FIFO_FW_CMD_W, (unsigned long)w & 0xfff, EP);
```

- Command FIFO：W1U `HI_USB_CMD_Q_ADDR=0x93c260`，长 2048；W2/W2L `0x518000`，长 4096。
- 读/写指针地址：W1U `HI_USB_MEM_ADDR=0x93b060` 和 +0x04；W2/W2L `0x510000/+0x04`。
- 字节流：

### 5.2 HCI ACL 数据发送 `amlbt_send_hci_data()`

1. 取 `acl_handle = ((data[1]<<8)|data[0]) & 0xfff`。
2. 读取 8 个 TX 队列的状态区（`TX_Q_PRIO_ADDR` 起 8×4 个字 = `tx_buff`），解析每队列 `prio / dev_index(acl_handle) / status`。
3. 扫描 `status == GDSL_TX_Q_COMPLETE(2)` 的队列，重置为 `UNUSED(0)`、`prio=TX_Q_MAX_PRIO(0xffffffff)`、`index=0`。
4. 找第一个 `status == UNUSED(0)` 的队列；若无返回 -1（打印队列状态）。
5. 计算优先级 `amlbt_get_tx_prio(tx_q, acl_handle)`：在 8 个队列中找 `dev_index == acl_handle` 的队列，取最大 `prio`；找不到取 `TX_Q_MAX_PRIO`。
6. 占用该队列：
   - `prio = (++prio) & TX_Q_MAX_PRIO`
   - `dev_index = acl_handle`
   - `status = GDSL_TX_Q_USED(1)`
7. 将数据（4 字节对齐）写入 `tx_q[i].tx_q_addr = HI_USB_TX_Q_ADDR + i*1032`。
8. 分别写三个寄存器更新队列：
   - `tx_q[i].tx_q_prio_addr` = prio
   - `tx_q[i].tx_q_dev_index_addr` = acl_handle
   - `tx_q[i].tx_q_status_addr` = USED
   （注意三个字是分 3 次 `amlbt_write_word` 写入；若失败则恢复全部 8 个队列快照）
9. 返回 0。

**队列状态常量：** `GDSL_TX_Q_UNUSED=0`、`GDSL_TX_Q_USED=1`、`GDSL_TX_Q_COMPLETE=2`、`GDSL_TX_Q_MAX=8`。
**TX 队列长度：** 每队列 `USB_TX_Q_LEN=1032`（可容纳 1021 字节 ACL + 4 字节对齐/头）。

### 5.3 W2L 15.4 数据发送 `amlbt_send_15p4_data()`

- 15.4 TX FIFO 地址 `0x00703000`（长度 0x800），写指针在 `0x00500544`，读指针 `0x00500548`；
- RX FIFO `0x00702000`，指针 `0x0050053c/0x00500540`；
- 帧类型 `HCI_15P4_PKT=0x10`，`amlbt_hci_write()` 的 `switch` 增加 `0x10` 分支转发到 `amlbt_send_15p4_data`（W2L）。

### 5.4 发送状态机（`amlbt_hci_write_wakeup`）

```c
if (test_and_set_bit(XMIT_SENDING, &info->tx_state)) {
    set_bit(XMIT_WAKEUP, &info->tx_state);
    return;                              // 已有发送者，稍后由它处理
}
do {
    clear_bit(XMIT_WAKEUP, &info->tx_state);
    skb = skb_dequeue(&info->txq);
    if (!skb) { clear_bit(XMIT_SENDING,...); break; }
    len = amlbt_hci_write(skb);          // 去掉首字节 pkt_type 后分发 cmd/acl/sco
    if (len == skb->len) kfree_skb(skb);
    else { skb_pull(skb, len); skb_queue_head(&info->txq, skb); }
    info->hdev->stat.byte_tx += len;
    set_bit(XMIT_WAKEUP, &info->tx_state);
} while (test_bit(XMIT_WAKEUP, &info->tx_state));
clear_bit(XMIT_SENDING, &info->tx_state);
```

- `hdev->send = amlbt_hci_send_frame`：先统计 `hdev->stat`，然后 `memcpy(skb_push(skb,1), &hci_skb_pkt_type(skb), 1)` 把包类型压到 skb 头，`skb_queue_tail(&info->txq, skb)`，调用 `amlbt_hci_write_wakeup(info)`。
- `amlbt_hci_write()`：`g_bluez_buf` 拷贝 `&skb->data[1]`（去掉包类型 byte），按类型调用 `amlbt_send_hci_cmd`（`HCI_COMMAND_PKT=1`）/ `amlbt_send_hci_data`（`HCI_ACLDATA_PKT=2`）/ SCO（空实现）。
- `amlbt_hci_flush()`：`skb_queue_purge(&txq)`，必要时 `cancel_delayed_work_sync(&receive_work)`。
- `hdev->open` (`amlbt_hci_open`)：重新 `res_init` + `task_start` + 调度 `receive_work`。
- `hdev->close` (`amlbt_hci_close`)：flush、置 `usb_irq_task_quit=1`、等待 `comp`、`res_deinit`。

---

## 6. 资源初始化与生命周期

### 6.1 `amlbt_res_init()`（W1U 为例）

1. 设置默认配置（antenna=2, fw_mode=1, br=66, edr=98 等）。
2. **DRIVER_FW_STATUS bit1（`SRAM_FD_INIT_FLAG`）置 1**，初始化结束后清 0（告知固件驱动 FIFO 未就绪）。
3. 分配：
   - `p_bt->usb_rx_buf = kzalloc(POLL_TOTAL_LEN=2364, GFP_DMA|GFP_ATOMIC)`
   - `g_bluez_buf = kzalloc(HCI_MAX_FRAME_SIZE, GFP_DMA|GFP_ATOMIC)`（HCI 最大帧 ~1028）
   - `p_bt->bt_urb = usb_alloc_urb(0, GFP_ATOMIC)`（主要给旧异步路径，W1U 未实际用于 poll）
4. 初始化固件侧 FIFO 指针并写入 SRAM：
   - Type FIFO: base `0x93b29c`, len 256, R/W 指针地址 `+0x00/+0x20`
   - Event FIFO: base `0x93b39c`, len 2048, R/W `+0x04/+0x24`
   - Data FIFO: base `0x938000`, len 4128, R/W `+0x0c/+0x10`
   - Cmd FIFO: base `0x93c260`, len 2048, R/W `0x93b060/0x93b064`
   - 通过 `gdsl_fifo_init(len, base_addr)` 创建本地 `gdsl_fifo_t`：`r=0, w=0`（偏移量），`base_addr` 单独保存；随后 `amlbt_fifo_init()` 把 r/w 偏移 0 写入固件对应指针寄存器。
5. 初始化本地 FIFO：`dr_type_fifo`、`dr_evt_fifo`、`dr_data_fifo`（结构体内嵌 buffer）。
6. 初始化 8 个 TX 队列结构：
   - `tx_q[i].tx_q_addr = HI_USB_TX_Q_ADDR + i*1032`
   - `tx_q_prio_addr = TX_Q_PRIO_ADDR + i*16`
   - `tx_q_dev_index_addr = prio_addr + 4`
   - `tx_q_status_addr = prio_addr + 8`
   - 初始状态：prio=`TX_Q_MAX_PRIO`、index=0、status=UNUSED
   - 打包 8×4 字用一次 `amlbt_write_sram(tx_info, TX_Q_PRIO_ADDR, 8*16=128, EP)` 写入固件
7. 清 `SRAM_FD_INIT_FLAG`。
8. 初始化 mutual exclusion、completion、semaphore、waitqueue、skb 队列、spinlock。

### 6.2 `amlbt_res_deinit()`

- 销毁互斥锁、释放 `g_bluez_buf`/`usb_rx_buf`
- 若不在 recovery：
  - `DRIVER_FW_STATUS` 置 `SRAM_FD_INIT_FLAG`
  - 把所有 FW FIFO 读/写指针写 0（`amlbt_fifo_deinit` 写 `r_point_addr`/`w_point_addr` = 0）
  - 释放本地 FIFO、清 `DRIVER_FW_STATUS` INIT_FLAG
- 释放 `bt_urb`，purge skb 队列，清零 `firmware_start`/`dr_state`
- 注意 `amlbt_fifo_deinit` 写指针 0 仅在非 recovery 时；recovery 下跳过避免总线访问异常

### 6.3 字符设备与平台设备

- 平台设备名 `aml_btusb`（W1U/W2/W2L USB），`probe` 中：
  - 注册 `g_bt_shutdown_func`（供 WiFi USB shutdown 调用）
  - `amlbt_create_device()`：`alloc_chrdev_region` + `cdev_add` + `class_create("aml_btusb")` + `device_create` → `/dev/aml_btusb`
  - `amlbt_rc_list_init(dev_device, amlbt_write_sram, amlbt_read_sram, ...)` 创建 sysfs 属性
  - `amlbt_register_early_suspend(dev)`
  - `amlbt_cmd_buf_init()`（DMA 缓冲）
  - `amlbt_hci_dev_init(dev)`：分配 `struct aml_bt_info`、`workqueue "bluetooth_wq"`、`hci_alloc_dev()`（`hdev->bus=0`，设置 open/close/flush/send）
  - `amlbt_input_device_init(dev)`：注册 input 设备 `input_btdrv`（KEY_POWER/KEY_NETFLIX）
- 文件操作 `amlbt_fops`：open/release/write/read（固件下载模式由 `amlbt_ft_mode` 控制），部分平台增加 `.poll`/`.unlocked_ioctl`。
- `amlbt_char_open()`：
  1. 若 `download_fw`（2024 版）：复位并启动读固件线程/下载模式；否则正常 `res_init` + load conf + load firmware + `task_start`。
  2. 成功后 `file->private_data = p_bt`。
  - W1U 的 `amlbt_char_open` 在非 FT 模式下完成 firmware download + res_init + 启动 CPU + task_start + device link（`device_link_add` PM runtime）。
- `amlbt_char_close()`：停止 irq task、`amlbt_res_deinit`；W1U 在 `info->reg_flag == 0` 时注册 HCI 设备。

### 6.4 FT 模式

`amlbt_ft_mode && firmware_start` 时，`amlbt_char_open` 直接返回 `nonseekable_open`，不重新下载固件；用于工厂测试。

---

## 7. 2024 统一驱动 `usb_driver_bt/amlbt.c` 的补充

- 入口 `amlbt_init()` 按 `amlbt_if_type` 初始化内部 RAM 映射（`amlbt_usb_ram_init()`：W1U/W2/W2L 的队列表），并注册平台设备 `amlbt_usb` / 字符设备。
- 通过 `g_auc_hif_ops` 访问硬件（由 WiFi USB 公共驱动提供）：
  - `amlbt_usb_write_word/read_word` 等检查 `bus_state_detect.bus_err`，必要时等待 `0xa10004 == 0x1b8e` 并设置 `bt_recovery=1`。
- 固件下载支持两个阶段：
  - **下载模式**：`download_fw=1` 时打开字符设备，用户态 `hciattach` 以 `0xfef3` 包把固件块写入，驱动用 `vmalloc` 缓存；`0xfef1` 写 `0xa70014` 触发 `amlbt_usb_download_firmware()` 从缓冲刷入芯片；`0xfef1` 写 `REG_DEV_RESET` 启动 CPU 并起读线程。
  - **正常模式**：`download_fw=0` 时打开字符设备初始化 HCI/FIFO；关闭时调用 `amlbt_register_hci_dev()`。
- 下载协议包格式（用户态写 `/dev/aml_btusb`）：
  - `[0]=0xf3, [1]=0xfe`：`count-7` 字节数据，`addr=le32(buf[3..6])`，数据从 `buf[7]` 开始；
    - `addr == bt_iccm_rom_size` 时初始化缓冲（若已分配则忽略）并切到 ICCM 状态
    - `addr == DCCM_RAM_BASE(0xd00000)` 时切到 DCCM 状态
  - `[0]=0xf1, [1]=0xfe`：`addr=le32(buf[3..6])`，`reg_value=le32(buf[7..10])`；处理 0xa70014 / REG_PMU_POWER_CFG / REG_DEV_RESET
  - `[0]=0xf2, [1]=0xfe`：读寄存器请求（暂未实现）
- 支持 15.4：`aml_15p4_buff_init()/deinit()`，W2L 的 15.4 RX/TX 队列地址与指针常量化。
- 统一 HCI 路径与 `w1u/w2/w2l` USB 基本一致（`amlbt_hci_open/close/flush/send_frame`、`amlbt_write_wakeup`、`amlbt_receive` 工作队列）。

---

## 8. IOCTL 与用户态交互（`w1u/common.h`）

```c
#define BTUSB_IOC_MAGIC 'x'
#define IOCTL_GET_BT_RECOVERY  _IOR('x', 0, int)
#define IOCTL_GET_DEVICE_PID   _IOR('x', 1, int)
#define IOCTL_GET_BT_REG       _IOR('x', 2, int)
#define IOCTL_SET_BT_REG       _IOW('x', 3, int)
#define IOCTL_SET_HCI_CMD      _IOW('x', 4, int)
#define IOCTL_GET_BT_BUF       _IOR('x', 5, int)
#define IOCTL_GET_BT_VERSION   _IOR('x', 6, int)
#define IOCTL_SET_BT_SHUTDOWN  _IOW('x', 7, int)
```

- 部分实现位于 `w1u/w2/w2l` 的 `amlbt_ioctl` 或 2024 `amlbt.c` 的 `btuartchr_ioctl`/`btusbchr_ioctl`，用于工厂测试/读寄存器/发送 HCI 命令/查询版本与缓冲。
- `hciattach_aml_usb.c` 通过 `write`/`read` 与 ioctl 组合完成 USB 固件下载和参数设置。

---

## 9. 已知问题与重构注意点

1. **轮询 vs 中断**：旧实现用 8ms（正常）/1ms（sink）轮询 SRAM，延迟和 CPU 开销高；现代驱动应评估使用 USB 中断/批量端点或保留轮询但优化。
2. **缓冲区大小与对齐**：`g_bluez_buf` 使用 `HCI_MAX_FRAME_SIZE`，`POLL_TOTAL_LEN=2364` 是固定的 `EVENT_Q+0x13c+2048`（W1U 为 0x93b260+2364=0x93bb9c）；读取数据区 `FIFO_FW_DATA_LEN=1032*4=4128` 超过 `POLL_TOTAL_LEN` 说明数据区通过额外 SRAM 读获取，不能只依赖 poll buf。
3. **W1U 固件偏移**：见 FIRMWARE 文档（12 字节头 + add 区 vs 驱动 +8 偏移）。
4. **W2L 15.4**：现代驱动若支持 W2L 15.4 需要实现 `HCI_15P4_PKT` 的收/发和独立 FIFO。
5. **并发与恢复**：所有寄存器/SRAM 访问需要互斥，恢复期间要避免访问 bus（`BT_DRV_STATE_RECOVERY` 时 deinit 不写指针）。
6. **W2 USB 的地址映射和 CBW 内联数据**：`w2_usb.c` 的 `BT_INTR_TRANS_FLAG`、`w2_auc_cmd_rxrd_set`、`UPDATE_FLAG` 及 CBW resv 内联数据是现代实现容易忽略的协议细节。
