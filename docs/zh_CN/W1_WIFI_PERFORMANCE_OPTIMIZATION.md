# W1 WiFi 性能优化方案（对齐 mt76 mac80211 架构）

> 创建日期：2026-12-20  
> 适用范围：`wifi/w1/mac80211/`（`aml_w1_mac80211.ko`）及必要的 `wifi/w1/vmac/w1_sdio/` 共享接口  
> 参考实现：OpenWrt / Linux `mt76` mac80211 驱动的 TXQ、TX/RX 数据路径和 SDIO 传输设计  
> 当前状态：Phase 1A/1B、Phase 2（mac80211 TXQ 接入）、Phase 2B（8-MPDU 聚合）、Phase 3.1（RX 批量提交）、Phase 3.2（A-MSDU，CCMP/硬件 CAM，7935 字节 + page-aware A-MPDU）、RX 64 KiB A-MPDU 通告（`d521148`）和共享 SDIO PMU 状态缓存（`25c3465`）已实现并实机验证；固件 scan 及完整 per-AC/station 队列仅完成调研/部分接入，详见第 8 节

---

## 1. 结论与优先级

W1 的硬件能力是 1x1 802.11ac VHT80（PHY 最高 390 Mbps long GI，标准短 GI 为 433.3 Mbps），但当前实测吞吐明显低于 PHY 上限：

- 盒子 STA 5 GHz VHT80、WPA2-CCMP、主机有线：
  - 盒子 → 主机：UDP 约 80 Mbit/s，固定 VHT-MCS4 时 UDP 88.6 Mbit/s；TCP 约 68–78 Mbit/s；
  - 主机 → 盒子：TCP 约 112–114 Mbit/s；
  - 稳定 SFTP 约 10.6–11.5 MB/s（约 85–92 Mbit/s）；
- 当前 W1 SDIO TX 管线在测试中约在 90 Mbit/s UDP 饱和，VHT MCS8/9 在该 AP 链路上重传偏高。

因此优先级不是先改 PHY/扫描，而是按“离数据路径最近、预期收益最大、风险可控”的顺序推进：

| 优先级 | 优化项 | 预期收益 | 风险/工作量 |
|---|---|---|---|
| **P0** | TX 热路径：缓冲区复用、减少拷贝、SDIO 批量/分散写 | 高：直接针对当前约 90 Mbit/s TX 饱和点 | 低–中 |
| **P0** | TX completion/IRQ 批处理与正确的 A-MPDU status | 高：降低每包 SDIO 读和状态上报开销，改善 minstrel 反馈 | 中 |
| **P1** | 引入 mac80211 TXQ（`.wake_tx_queue`）和 per-AC/per-station 调度 | 高：对齐 mt76 架构，提高聚合率、公平性、背压与稳定性 | 大 |
| **P1** | 聚合/BA/inflight 参数优化与 A-MSDU 能力验证 | 中–高：提高大包吞吐，但需防固件 TX 卡死回归 | 中–高 |
| **P2** | RX 批处理/NAPI 风格收包、减少 skb 拷贝 | 中：主要改善 RX CPU 占用和高 PPS 延迟 | 中 |
| **P2** | 速率控制、短 GI/LDPC/重传与共存调优 | 中：改善波动和特定链路的实际吞吐 | 低–中 |
| **P2** | 固件 scan 调研 | 低（对持续吞吐）：主要改善扫描耗时/功耗 | 高，且需固件协议确认 |

> 重要原则：**每一项优化都必须保留当前已验证的稳定性修复**，包括 A-MPDU 子描述符 SDIO block 对齐、RX FIFO 回绕处理、6 MPDU 聚合上限的回归验证以及 `w1_health` 诊断能力。

---

## 2. 优化前实现基线（后续改动见第 8 节）

### 2.1 当前数据路径

#### TX

```text
mac80211 / 网络栈
  -> w1_tx()
       -> skb_queue_tail(&w1->tx_queue)
       -> queue_delayed_work(w1->tx_work)
  -> w1_tx_work()
       -> 单队列串行遍历
       -> 最多 6 MPDU A-MPDU 聚合（W1_MAX_AMPDU_FRAMES）
       -> 16 个 inflight 槽位（W1_TX_MAX_INFLIGHT）
       -> kzalloc(total_bytes) + 逐 MPDU 拷贝
       -> 同步 SDIO FUNC4 hi_bottom_write()
  -> w1_tx_complete_irq()
       -> 每次 IRQ 读取约 1KB tx_complete SRAM
       -> 逐 MPDU 调用 ieee80211_tx_status_irqsafe()
       -> 每个 MPDU 以 ampdu_len=1 上报 A-MPDU 状态
```

主要代码位置：

- [w1_tx.c](../../wifi/w1/mac80211/w1_tx.c)：`w1_tx()`、`w1_tx_work()`、`w1_tx_send_frames()`、`w1_tx_complete_irq()`；
- [w1_internal.h](../../wifi/w1/mac80211/w1_internal.h)：`W1_MAX_AMPDU_FRAMES=6`、`W1_TX_MAX_INFLIGHT=16`、单 `tx_queue`/`tx_work`；
- [w1_mac80211.c](../../wifi/w1/mac80211/w1_mac80211.c)：只注册 `.tx`，没有 `.wake_tx_queue`；
- [w1_sdio.c](../../wifi/w1/mac80211/w1_sdio.c)：通过共享 `aml_sdio` 的 `w1_g_w1_hif_ops` 执行 SDIO 访问。

#### RX

```text
SDIO GPIO/threaded IRQ
  -> w1_rx_irq()
       -> 同步从 RX FIFO 读入连续 buffer
       -> 每帧 dev_alloc_skb() + w1_rx_copy_frame()
       -> 每帧 ieee80211_rx_irqsafe()
```

主要代码位置：

- [w1_rx.c](../../wifi/w1/mac80211/w1_rx.c)：FIFO 回绕读取、per-frame skb 分配/拷贝、RX status 填充和上报。

### 2.2 与 mt76 的关键差距

| 维度 | mt76 常见做法 | 当前 W1 实现 | 影响 |
|---|---|---|---|
| mac80211 TX 调度 | `ieee80211_txq` + `.wake_tx_queue` + per-AC/per-station 队列，`ieee80211_tx_dequeue()` | 单 `tx_queue` + `.tx` + 单个 delayed work | 聚合填充率、队列背压、多 station 公平性受限 |
| TX 队列背压 | mac80211 TXQ/AQL 调度和 station 流控 | 固定 16 inflight + 256 深度后直接失败 + 4ms fallback | 突发/拥塞时丢包或增加延迟 |
| A-MPDU 状态 | 聚合级 TX status（正确的 `ampdu_len`/`ampdu_ack_len`） | 固件逐 MPDU 回报，驱动按 `ampdu_len=1` 上报 | minstrel_ht 对聚合/重传的判断不理想 |
| SDIO TX | 队列化/Batch 提交，减少热路径分配和拷贝 | 每个聚合 `kzalloc` + 逐 MPDU memcpy + 单次同步 SDIO 写 | CPU 和 SDIO 开销占用 TX 管线 |
| TX completion | 批量处理完成记录，减少状态提交开销 | 每次 IRQ 读约 1KB SRAM，逐 MPDU 上报 | IRQ/锁/SDIO 访问频率高 |
| RX 处理 | NAPI/批量 poll，减少 per-frame 拷贝 | IRQ 线程同步读 + per-frame 分配/拷贝 | RX CPU 开销和延迟不够理想 |
| A-MSDU | 硬件/驱动按能力支持 A-MSDU | 未广告 `MAX_AMSDU`，未验证硬件能力 | 大包 TCP 效率可能未用满 |
| 聚合窗口 | 充分利用 BA 窗口和硬件队列 | 6 MPDU 上限、16 inflight，历史上更大值曾导致固件卡死 | 需要在稳定性验证下逐步探索 |

---

## 3. 目标架构（向 mt76 对齐）

目标不是复制 mt76 的寄存器/固件协议，而是采用相同的 **mac80211 队列和批处理架构**：

```text
mac80211 TXQ (per vif / AC / station)
  -> w1_wake_tx_queue()
       -> w1_txq_schedule()
            -> ieee80211_tx_dequeue()
            -> w1_tx_build_mpdu()
            -> 按 station/TID/AC/BA 聚合
            -> w1_sdio_submit_batch()  [preallocated buffer / scatter / batch]
  -> TX completion IRQ/work
       -> 批量读取 ring/tx_complete
       -> 按聚合生成 TX status
       -> ieee80211_tx_status_irqsafe() / tx_status_ext()

mac80211 RX
  <- w1_rx_poll()（批量取 FIFO 帧）
       <- preallocated skb / 减少 copy
       <- ieee80211_rx_irqsafe() 批量提交
```

核心目标：

1. **TX 路径不再由单一 FIFO 和单个 work 决定吞吐**；
2. **聚合由 TXQ/BA 状态驱动，队列背压由 mac80211 参与**；
3. **SDIO 热路径去分配、去拷贝、批量提交**；
4. **TX status 准确反映 A-MPDU 聚合结果**；
5. **RX 批量处理，降低 IRQ/调度开销**；
6. **所有改动可回退、可独立验证、可量化**。

---

## 4. 分阶段实施

### Phase 0：先建立可量化基线（必做）

在改代码前先采集并固定测试脚本：

```bash
# W1 健康与 TX 状态
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg -w | grep -E 'aml_w1.*(health|rx parse reset)'

# 连接状态和速率
iw dev wlan0 link
iw dev wlan0 station dump

# SDIO 时钟/模式（路径按实际 host 调整）
cat /sys/kernel/debug/mmc*/ios 2>/dev/null

# 吞吐测试
/storage/iperf3 -c <host> -u -b 0 -t 30
/storage/iperf3 -c <host> -t 30
```

记录：

- TCP/UDP 吞吐（盒子→主机、主机→盒子）；
- TX PPS、平均 A-MPDU 大小、实际 MPDU 聚合数；
- `w1_health` 中 `tx_inflight`、`tx_page_free`、`done/pagedone`、`fwf/fwp`；
- IRQ 频率、CPU 占用（`top`/`perf`/`ftrace`）；
- TX completion SDIO 读取次数和大小；
- SDIO host clock/模式，确认是否存在总线时钟瓶颈。

**验收目标**：同一 AP/信道/加密/方向下，优化前后用相同命令对比，避免把 AP 重传和信道波动误判为驱动收益。

---

### Phase 1：优先优化 TX 热路径（P0，最大近期收益）

#### 1.1 避免每个聚合 `kzalloc` 和整包拷贝

当前 `w1_tx_send_frames()`：

- 每次发送都 `kzalloc(total_bytes, GFP_KERNEL)`；
- 将每个 skb 的 payload 拷贝到连续 buffer；
- 构造 descriptor 后再同步写 SDIO；
- 完成后 `kfree`。

建议：

- 为 TX work 维护可复用的 2–4 个缓冲区（按最大聚合/页数上限分配），循环复用；
- 优先使用 `skb_copy_bits()` 到已映射的 DMA/SDIO buffer，或让共享层 scatter 接口直接引用 skb frags，减少中间连续拷贝；
- 将 descriptor 头部和 payload 写入分离，避免整个聚合都经过一次大的 `memcpy`；
- 如果必须保留连续 buffer，至少避免在锁内 `kzalloc`/`kfree`，并限制单次最大临时缓冲大小。

**注意**：SDIO 缓冲区必须满足 `GFP_DMA`/cache 对齐和 block 对齐要求；不能破坏现有 `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` 子描述符步长。

#### 1.2 SDIO 提交批量化 / 利用共享层 scatter 能力

当前 mac80211 路径直接调用 `hif_ops.hi_bottom_write(SDIO_FUNC4, ...)`，而共享 `aml_sdio.ko` 已有 scatter/DMA/预分配框架。建议：

- 在 `w1_sdio_bus_ops` 中增加明确的批量 TX 提交接口（GPL ops），而不是让 mac80211 直接依赖旧的 mutable 全局；
- 评估使用 `hi_scat_rw()`/批量 FUNC4 写入路径，将多个聚合/多个 MPDU 的 SDIO block 合并提交；
- 将 `io_lock` 覆盖范围从“整包构造+写”缩短为必要的 SDIO 互斥区；
- 避免每个聚合都发起独立 SDIO host claim/release 和 block 包装开销。

如果共享层 scatter 路径在当前硬件上不稳定，**退路**是先做缓冲区复用 + 减少 `kzalloc/memcpy`，不强行更换 SDIO 传输模式。

#### 1.3 TX completion/IRQ 批处理和 A-MPDU status 修正

当前 `w1_tx_complete_irq()` 的问题：

- 每次 IRQ 都从 SRAM 读取整个 1KB 级 `tx_complete` 区域；
- 每个 MPDU 单独 `ieee80211_tx_status_irqsafe()`；
- A-MPDU 状态标记为 `ampdu_len=1`、`ampdu_ack_len=1/0`，与真实聚合长度不符。

建议：

- 仅在确实有新完成记录时读取必要范围，或一次性处理所有待完成记录；
- 将同一 A-MPDU 的完成结果在驱动中聚合后上报，正确设置 `IEEE80211_TX_STAT_AMPDU`、`status.ampdu_len`、`status.ampdu_ack_len`；
- 批量唤醒 TX work/output，减少每个 MPDU 一次 IRQ→work 调度；
- 评估将 completion 处理移到 work/threaded 批处理路径，IRQ 只记录事件/唤醒；
- 保留 `w1_health` 的 `done/pagedone/fwf/fwp` 诊断，避免掩盖固件卡死。

**预期收益**：降低完成路径 CPU/SDIO 开销，并让 minstrel_ht 正确理解 A-MPDU 成败，减少盲目重传和速率波动。

---

### Phase 2：引入 mac80211 TXQ，对齐 mt76 核心架构（P1）

#### 2.1 将单队列 `.tx` 改为 TXQ 驱动

目标实现：

- 实现 `.wake_tx_queue = w1_wake_tx_queue`；
- 使用 `ieee80211_tx_dequeue()` 从 mac80211 TXQ 取帧；
- 按 `vif` / station / TID / AC 管理发送队列；
- 使用 mac80211 的 `ieee80211_txq_schedule_*` 或等价调度机制，避免单队列串行阻塞不同 AC/station；
- 对每个 station/AC 维护聚合窗口、BA session、队列深度和 inflight 统计；
- 使用 `ieee80211_stop_queue`/`ieee80211_wake_queue` 或 TXQ 机制实现可靠背压，替换当前“256 深度直接失败”的方式。

可参考 mt76 的职责划分：

- `mt76_txq_schedule_all()`：调度 TXQ；
- `mt76_wake_tx_queue()`：mac80211 通知有帧可发；
- `ieee80211_tx_dequeue()`：从 mac80211 TXQ 取帧；
- TXQ/station/AC 状态与 BA/聚合状态统一管理；
- 通过 station 状态和 AQL/airtime 限制过量排队，抑制 bufferbloat。

在 W1 中可以抽象为：

```text
结构体目标（草案）：
struct w1_txq {
    struct ieee80211_txq *txq;
    struct list_head entry;
    u8 ac;
    u8 tid;
    u8 sta_id;
    spinlock_t lock;
};

struct w1_sta {
    struct ieee80211_sta *sta;
    struct w1_txq txq[IEEE80211_NUM_ACS];
    ...
};
```

实现顺序建议：

1. 先保留现有 BA/TX descriptor 格式和 `w1_tx_send_frames()`，只将上层从单 `tx_queue` 换成 TXQ 取帧；
2. 为每个 AC 建队列，先验证一个 station 的 STA 模式；
3. 再支持 AP 多 station 和 BA/AMPDU 聚合；
4. 最后再加入 AQL/airtime 限制和 flush/stop 生命周期。

**风险**：TXQ 会改变 mac80211 对 `sta_state`、`ampdu_action`、队列停止/唤醒和 flush 的调用顺序，必须保留 AP/STA/P2P 全套回归。

#### 2.2 A-MPDU 聚合与 BA 窗口优化

当前上限：

- `W1_MAX_AMPDU_FRAMES = 6`；
- `W1_TX_MAX_INFLIGHT = 16`；
- 历史测试表明 32/64 inflight 或更大聚合可能触发 W1 固件 TX 卡死/重传升高。

优化方式不是直接调大，而是：

1. 用 TXQ/BA 状态统计实际聚合数、重传率、固件 completion 延迟；
2. 在稳定范围内尝试 8/12 帧，并限制单次 SDIO 缓冲大小；
3. 增加 `w1_tx` 的自适应聚合：队列不足时发小聚合，不为了凑满 6 帧而空等 4ms；
4. 保留 4ms fallback，但让 completion IRQ 快速唤醒、减少无谓等待；
5. 若固件 BA 窗口/描述符支持，验证 RX reorder 与 TX BA 窗口一致性。

验收必须包含：512 MB/2 GB SFTP、并发扫描、BT 开启、多次连接/断开，确认不再出现 `tx_inflight=16` 冻结和 `rx parse reset`。

---

### Phase 3：RX、A-MSDU、速率控制（P2）

#### 3.1 RX 批处理/减少拷贝

当前 RX：

- IRQ 线程同步读 FIFO；
- 每帧 `dev_alloc_skb()` + `w1_rx_copy_frame()`；
- 每帧调用 `ieee80211_rx_irqsafe()`。

可优化：

- 一次 IRQ 读取多个 FIFO 记录后再提交；
- 预分配 skb 池或复用 buffer，减少 `dev_alloc_skb()`；
- 在 FIFO 允许时直接按 payload 构造 skb，减少二次拷贝；
- 用批量提交通知 mac80211，降低调度和 CPU 开销；
- 保持 RX FIFO wrap 对齐和 `rx parse reset` 保护不变。

#### 3.2 A-MSDU 能力调研

当前未广告 MAX_AMSDU。需要确认：

- W1 固件/TX descriptor 是否支持 A-MSDU 聚合或拆包；
- RX descriptor 是否可提供 A-MSDU 子帧长度信息；
- mac80211 的 A-MSDU TX/RX 与 W1 CAM/PN 扩展长度是否兼容；
- 若硬件不支持，应明确记录限制，不要仅靠软件聚合掩盖硬件瓶颈。

#### 3.3 速率控制与 RF 调优

- 检查短 GI、LDPC、`max_rate_tries`、RTS/CTS 和 AC 参数实际映射；
- 用准确的 A-MPDU status 改善 minstrel_ht 速率反馈；
- 在 MCS8/9 高重传的 AP 上验证默认 rate control 是否能稳定回退到 MCS4–6；
- 检查 TX power/天线配置和 BT 共存期间的速率影响；
- 不把“固定 MCS4 更快”当作最终修复，最终目标是 minstrel 能自动选择稳定高吞吐速率。

#### 3.4 固件 scan（低优先级）

固件 scan 主要改善扫描阶段的耗时/CPU/功耗，不会提高连接后的持续数据吞吐；当前 SW scan 稳定且已验证。除非后续明确需要降低扫描延迟或改进后台扫描与连接/AP 的兼容，否则不优先投入。

---

## 5. 代码位置与改动边界

预计涉及文件：

| 文件 | 可能改动 |
|---|---|
| `wifi/w1/mac80211/w1_tx.c` | TXQ 取帧、聚合、缓冲区复用、批量 SDIO 提交、completion 批处理 |
| `wifi/w1/mac80211/w1_mac80211.c` | `.wake_tx_queue`、station/TXQ 生命周期、queue stop/wake、flush |
| `wifi/w1/mac80211/w1_internal.h` | TXQ/station 队列结构、统计字段、inflight/BA 状态 |
| `wifi/w1/mac80211/w1_hal.c` | BA 参数、可能的 A-MSDU/聚合命令或队列配置 |
| `wifi/w1/mac80211/w1_rx.c` | RX 批量处理、skb 复用、减少 copy |
| `wifi/w1/mac80211/w1_sdio.c` | 使用共享层批量/DMA/SDIO ops，IRQ 到 work/批处理路径 |
| `wifi/w1/vmac/w1_sdio/` | 如需新增批量/分散 TX GPL ops，先扩展 `w1_sdio_bus_ops`，不破坏 BT 使用的导出符号 |
| `wifi/w1/common/w1_sdio_bus_ops.h` | 新 ops 接口声明 |

约束：

1. 不在 mac80211 驱动里直接访问 `aml_sdio` 的可变全局状态；跨模块接口使用 `w1_sdio_bus_ops` 和 `EXPORT_SYMBOL_GPL`。
2. W1 BT 依赖共享 SDIO/PMU 层，不能因 WiFi 优化破坏 BT PMU 握手、EFUSE、唤醒和断连恢复。
3. 保持 W1 私有描述符格式和现有 firmware 命令兼容，先优化 host 调度/传输，再考虑固件协议扩展。
4. 维持 5.15 内核兼容；mac80211 TXQ API 以 CoreELEC 5.15 头文件为准，必要时用 `ieee80211_txq_*` 的 5.15 等价接口。

---

## 6. 测试与验收矩阵

### 6.1 性能指标

- iperf3：
  - 盒子 → 主机：UDP/TCP 30s、默认 minstrel、固定 MCS4；
  - 主机 → 盒子：TCP/UDP；
  - 多 stream（若有 AP 多 station 环境）；
- SFTP：
  - 512 MB/2 GB 上传到 `/dev/null` 和 `/storage`；
  - 并发 `iw dev wlan0 scan`；
- 延迟/丢包：`ping -I wlan0 -c 100 -s 1400`；
- CPU/IRQ：`top`、`/proc/interrupts`、`perf`、`w1_health`。

### 6.2 功能回归

- STA 2.4/5 GHz HT20/HT40/VHT80；
- AP 2.4 GHz HT20、AP 5 GHz VHT80（需 `CONFIG_IEEE80211AC` 的 wpa_supplicant）；
- P2P GO/client、monitor/Action 注入；
- WEP40/WEP104/TKIP/CCMP 硬件 CAM、MFP/PMF 软件回退；
- A-MPDU/Block Ack、PS、WoWLAN/ARP agent；
- W1 BT `hci0` 在 WiFi 活跃、扫描、AP 和大流量期间保持工作；
- 模块卸载/重新加载、AP/STA 切换、断连/重连。

### 6.3 稳定性红线

任何优化必须连续通过：

- 512 MB 和 2 GB SFTP 无掉速卡死；
- `w1_health` 无 `tx_inflight` 永久发满、无固件 `fwf/fwp` 冻结；
- 无 `rx parse reset`、`BEACON-LOSS`、认证超时；
- BT 开启 + WiFi 持续传输 + 并发扫描不崩溃；
- 通过 30 分钟以上连续 iperf3/SFTP 压力测试。

---

## 7. 推荐实施顺序（路线图）

1. **Phase 0**：测量基线、SDIO clock、IRQ/completion 开销、实际 A-MPDU 大小；
2. **Phase 1A**：TX buffer 复用 + 减少拷贝（低风险，先验证 5–15% 改善空间）；
3. **Phase 1B**：completion/IRQ 批处理 + 正确 A-MPDU TX status；
4. **Phase 1C**：共享层 SDIO 批量/scatter 写入接入（若 Phase 1A 确认 SDIO 是瓶颈）；
5. **Phase 2**：mac80211 TXQ/per-AC 队列改造（对齐 mt76 架构）；
6. **Phase 2B**：A-MPDU/BA/inflight 参数优化；
7. **Phase 3**：RX 批处理、A-MSDU 调研、速率控制与共存调优。

每一步单独提交、单独回归；若某一步导致固件不稳定，保留前一阶段已通过测试的代码作为回退点。

---

## 8. 实施记录与实测结果

以下改动均已在 W1 机顶盒（CoreELEC 5.15.196、W1 WiFi + BT `hci0`）上加载验证并 push 到 `aml_bt_modern` master；每一步都先做 iperf3/512 MB 传输稳定性回归，再提交：

| 提交 | 内容 | 关键实测 |
|---|---|---|
| `9f5938c` | `wifi: reuse TX aggregate buffer`：`struct w1_dev` 维护 grow-only TX 聚合缓冲，去掉每聚合 `kzalloc/kfree` | 固定 VHT-MCS4：UDP ~86.6 Mbit/s、TCP ~67.7 Mbit/s |
| `97a8c7f` | `wifi: avoid bounce copy for large W1 SDIO TX aggregates`：共享 `aml_w1_sdio_bottom_write()` 对 FUNC4 FIFO 大聚合直接 `sdio_writesb()`，跳过 `GFP_DMA` bounce buffer + memcpy；同时修复 `aml_deinit_wlan_mem()` 的 `kfree/kvfree` 释放类型错误 | 固定 VHT-MCS4：UDP ~92.2 Mbit/s（0% loss）、TCP ~73.8 Mbit/s；512 MB 上传 60 s，无断连/beacon loss |
| `c210906` | `wifi: wake TX work immediately on completion`：`w1_tx_complete_irq()` 唤醒队列前清零 `tx_wait_since`，避免完成 IRQ 后仍等待 4 ms fallback | 固定 VHT-MCS4 30 s TCP ~72.2 Mbit/s；512 MB 上传 61 s |
| `67a58e4` | `wifi: report aggregate A-MPDU TX status`：按 A-MPDU 聚合组等待所有 MPDU 完成后上报一次聚合级 `TX_STAT_AMPDU`（`ampdu_len`/`ampdu_ack_len`），非 leader MPDU 保留 `TX_CTL_AMPDU` 但不重复喂给 minstrel | 512 MB 上传 65 s；`w1_health` 无 `infl` 卡死；无 incomplete aggregate 警告 |
| `d9dea33` | `wifi: allow 8 MPDU A-MPDU aggregation`：将稳定上限从 6 提升到 8（12 实测吞吐下降，已回退） | 固定 VHT-MCS4：TCP ~80.3 Mbit/s、UDP ~103 Mbit/s；30 s TCP ~75.6 Mbit/s；512 MB 上传 62 s；自动速率 15 s TCP ~76.6 Mbit/s、UDP ~100 Mbit/s |
| `287c24b` | `wifi: use mac80211 TXQ scheduling`：注册 `.wake_tx_queue`，`w1_tx_work()` 通过 `ieee80211_txq_schedule_start/next_txq/tx_dequeue/return_txq` 从 mac80211 per-TID/AC TXQ 取帧；在 RCU 临界区内缓存 `hw_key` 元数据到 `w1_tx_meta[]`，解决 TXQ 帧延迟解析时 key 指针生命周期问题；保留 `.tx` 给管理/控制帧 | 固定 VHT-MCS4：TCP ~78.3 Mbit/s、UDP ~100 Mbit/s；自动速率 15 s TCP ~78.8 Mbit/s、UDP ~104 Mbit/s；512 MB 上传 55 s；`w1_health` 正常 |
| `fd100f1` | `wifi: batch RX delivery with ieee80211_rx_list`：RX IRQ 线程在 `local_bh_disable()+rcu_read_lock()` 下用 `ieee80211_rx_list()` 处理一批 FIFO 帧，再用 `netif_receive_skb_list()` 批量送入网络栈 | 固定 VHT-MCS4：盒子→主机 TCP ~76.6 Mbit/s、UDP ~102 Mbit/s；主机→盒子 TCP ~115 Mbit/s；主机→盒子 512 MB 54 s；`w1_health` 正常 |
| `11cbada` | `wifi: keep BH disabled during RX list processing`：把 `netif_receive_skb_list()` 保持在 `local_bh_disable()+rcu_read_lock()` 内调用，修复高负载 TX 时 RX IRQ 线程中协议栈/定时器软中断竞争导致的 soft lockup/panic | 固定 VHT-MCS4：512 MB 盒子→主机 53 s、主机→盒子 30 s；无 soft lockup/panic，`w1_health` 正常 |
| `5c01a14` | `wifi: fold shared SDIO status check into large FUNC4 write`：共享层对 FUNC4 FIFO 大聚合把 PMU 状态 CMD52 检查合并进同一次 `sdio_claim_host()`/BT-WiFi mutex 临界区，去掉每聚合额外一次 mutex + host claim/release | 固定 VHT-MCS4：TCP ~80.6 Mbit/s、UDP ~107 Mbit/s；上述双向 512 MB 回归通过，无 SDIO/fw_st 错误 |
| `0ea3d22` | `wifi: enable W1 A-MSDU transmission and reception`：广告 `HT_CAP_MAX_AMSDU`、`TX_AMSDU`、`SUPPORT_FAST_XMIT`、`SUPPORTS_AMSDU_IN_AMPDU`，STA 动态 PS 标志满足 fast-xmit 条件；`sta_state` 将 A-MSDU 上限限制到 legacy W1 已验证的 3212 字节；TX/RX 帧长上限放宽到 4096；硬件 CAM 按 A-MSDU MPDU 使用单个 PN/描述符 | 固定 VHT-MCS4：TCP ~94.1 Mbit/s、UDP ~121 Mbit/s；自动速率 30 s TCP ~91.8 Mbit/s、UDP ~125 Mbit/s；512 MB 盒子→主机 45 s、主机→盒子 43 s；WPA2-CCMP 下 TX `len=3072 enc=4`、RX `len=3072 decrypt=4 mic=0 keymiss=0` |
| `3655e06` | `wifi: extend W1 A-MSDU to 7935 bytes`：将 `W1_MAX_AMSDU_LEN` 从 3212 提升到 legacy BW80 的 7935 字节（VHT `MAX_MPDU_LENGTH_7991` 内），`W1_MAX_TX_FRAME_LEN` 4096 → 8192；A-MPDU 聚合按 TX page pool 半池（`txpagenum/2`，224/2=112 页）限制 MPDU 数，避免 7935 字节 A-MSDU 的 8-MPDU 聚合（约 125–136 页）只留下一个在途聚合而串行化 TX；增加 `aggr_page_num`/`AGGR_len` 越界保护 | 主机 AX210 VHT80 直连（独立网段 10.10.10.0/24，主机 AP 通告 `MAX-MPDU-7991`）：TX 调试 `len=7644 enc=4`、`n=7 total_pages=112`；30 s 盒子→主机 TCP ~235 Mbit/s、20 s UDP ~284 Mbit/s（0% loss）；512 MB 19 s（~226 Mbit/s），主机→盒子 512 MB 49 s；`w1_health` infl=0/free=224，无 parse reset/panic/聚合越界。对比上一版 3212 字节直连 TCP ~169–171 Mbit/s、UDP ~199 Mbit/s |
| `b7a861b` | `wifi: add page_pool-backed RX skb buffers`：RX 路径新增 `page_pool`（`PP_FLAG_PAGE_FRAG`、order-2 16 KiB 页、`pool_size=256`），每帧用 `page_pool_alloc_frag()` + `build_skb()` 构造 skb 并 `skb_mark_for_recycle()` 回收；池不可用或分配失败回退 `dev_alloc_skb()`；`w1_rx_init()/w1_rx_deinit()` 在 probe/remove 初始化/销毁池，`w1_health` 增加 `pool=hits/fallback` 统计 | 主机 AX210 VHT80 直连（主机→盒子 RX）：512 MB TCP 49.0 s / 87.6 Mbit/s（0 retrans）、20 s UDP 132.2 Mbit/s（0 loss）；`w1_health` `pool=596165/0`（全部走池、0 回退）、`infl=0/free=224`；并发双向 TCP 52.1/166.6 Mbit/s；无 `rx parse reset`/`page_pool`/`refcnt` 告警；MemFree 前后 2119764→2118252 kB；单轮 UDP RX 4 核总 busy CPU 约 28.7%→23.1%（旧 `dev_alloc_skb` vs 新池） |
| `25c3465` | `perf: cache W1 SDIO PMU alive check`：共享 `aml_w1_sdio_bottom_read/write()` 将每次传输前的 CMD52 PMU 状态读取改为 500 ms 缓存检查（仍保持掉电芯片快速失败） | SOTUX-AP 5 GHz 主机→盒子 UDP 洪泛时 `fe088000.sdio` host IRQ 约 20.2k/s→10.1k/s（吞吐保持约 144 Mbit/s，未变）；与 64 KiB A-MPDU 组合后 `w1_health` 无 SDIO/PMU 错误 |
| `d521148` | `fix: advertise 64K A-MPDU to restore W1 downlink throughput`：将 2.4/5 GHz 的 HT `ampdu_factor` 从 8K 提升到 64K，并在 VHT cap 设置 max-A-MPDU exponent 3（64 KiB）；适配 112 KiB RX ring，128 KiB 实测因 RX ring 压力回退（113 Mbit/s，已回退到 64 KiB） | OpenWrt `mt7915e` SOTUX-AP、VHT80 MCS9、WPA2-CCMP、主机有线 + 盒子 `wlan0` 策略路由：路由器 `ht_capa` `ampdu factor/density: 3/0`、`vht_capa` `MPDU-LENGTH-EXPONENT: 0x3`；主机→盒子 30 s TCP 86.7–89→187 Mbit/s（20 s 178 Mbit/s），盒子→主机 8 s TCP 217–225 Mbit/s；RX IRQ 约 3.37k/s→1.27k/s；`w1_health` `pool=hits/fallback` fallback=0，无 `rx parse reset`/warn/error，ping 0% loss |
| `9833207` | `wifi: report mean per-MPDU retry count in A-MPDU TX status`：实测确认 W1 completion 的 `txretrynum`/`txsretrynum` 是每个 MPDU 独立的 4-bit retry 计数（同一 A-MPDU 内不同 MPDU 取值不同，`txsretrynum` 在数据帧为 0）；原实现将聚合内最大 retry 作为 leader 的 `rates[0].count`，minstrel 再乘以 `ampdu_len` 会高估 attempts。改为聚合内累计 `total_retry` 后向 leader 上报平均每 MPDU attempts（`DIV_ROUND_UP(total_retry, total)`） | 主机有线（`192.168.12.210`）+ SOTUX-AP 5 GHz VHT80：修复前自动速率盒子→主机 15 s 111–127 Mbit/s（Retr 119–544）、30 s 127 Mbit/s 且有 89 Mbit/s 低谷；修复后自动速率 15 s 137–154 Mbit/s（Retr 20–88）、60 s 134–153 Mbit/s（均值 144，Retr 170）；主机→盒子回归 193 Mbit/s（Retr 5）；固定 VHT-MCS7 对照 15–30 s 167–182 Mbit/s（Retr 0–5）；`w1_health` 无 `rx parse reset`、pool fallback=0 |

测试约束与注意事项（复现时请保持）：

- 直连主机 WiFi 测试时（主机 `wlp2s0` 做 AP、盒子 `wlan0` 做 STA），主机和盒子都保留有线连接用于 SSH/控制，但把 WiFi 数据放到独立网段 `10.10.10.0/24`：主机 `10.10.10.1/24`，盒子 `10.10.10.2/24`；确认两端 `ip route get` 分别走 `wlp2s0`/`wlan0`，iperf3 客户端用 `-B 10.10.10.1`，盒子 server 用 `-B 10.10.10.2`，即可避免 `192.168.12.0/24` 双链路 ARP/路由歧义和 `eth0` 100 Mbps 假上限。若使用同一网段测 `SOTUX-AP`，则按下面策略路由强制走 `wlan0`：
  ```bash
  ip rule del from 192.168.12.11 table 100 2>/dev/null || true
  ip route flush table 100 2>/dev/null || true
  ip rule add from 192.168.12.11 table 100
  ip route add 192.168.12.0/24 dev wlan0 src 192.168.12.11 table 100
  ip route get <host-wired-ip> from 192.168.12.11   # 必须显示 dev wlan0
  ```
- `rmmod/insmod`、`connmanctl connect` 后要重新添加 table 100；仅修改 mac80211 模块时用 `rmmod aml_w1_mac80211`，不要使用会递归卸载 `aml_sdio/mac80211/cfg80211` 的 `modprobe -r`。
- 同时启用 `eth0` 和 `wlan0` 时，需要按源地址分别为 `192.168.12.141`/`192.168.12.11` 配置策略路由（不同 table），并确认 `ip route get <host-ip> from 192.168.12.11` 走 `wlan0`；UDP 测试的 iperf3 server 需加 `-B 192.168.12.11`，否则它会按去主机的路由把 UDP socket 绑定到 `eth0`（`.141`），导致主机→盒子 UDP 收到 0 字节。
- 该 AP/链路上自动 minstrel 仍可能探测到 MCS7-9 并产生较多重传（自动速率 TCP 会随链路波动，实测约 56–79 Mbit/s；固定 VHT-MCS4 约 73–80 Mbit/s、UDP 约 100–103 Mbit/s）。聚合级 A-MPDU status 已提供正确反馈，但 minstrel 的探测策略和 AP 重传特性不属于驱动强制限速范围；没有把“固定 MCS4”固化为默认行为。
- 2026-12-24 有线主机 5 GHz 复测：`SOTUX-AP` 上主机→盒子（盒子 RX）TCP 189–201 Mbit/s（Retr 2–4），盒子→主机（盒子 TX）自动速率 120 s 平均 127 Mbit/s（Retr 1141）且速率在 VHT-MCS7/8/9 间振荡；固定 VHT-MCS7 稳定 167–182 Mbit/s。说明 RX/64K A-MPDU 正常，瓶颈在盒子 TX 速率控制/链路裕量（AP 侧信号约 -60 dBm，早期靠近路由器为 -22 dBm）；平均重试反馈修复将自动速率提升到约 134–154 Mbit/s（60 s 均值 144），但仍低于固定 MCS7。
- 8-MPDU 聚合、16 inflight 是当前稳定上限；12-MPDU 和历史上的 32/64 inflight 均出现吞吐下降或固件风险，未保留。大 A-MSDU 场景下按 TX page pool 半池限制单聚合 MPDU 数，以保持 2 个聚合在途。

### 8.1 尚需后续确认/未实施项

> A-MSDU 支持确认依据（实现前核对）：legacy `w1-aml/project_w1/vmac` 中 `DEFAULT_TXAMSDU_EN=1`、`WIFINET_BA_AMSDU_SUPPORTED=1`，`wifi_mac_amsdu.c` 在 host 构建 A-MSDU 子帧，`wifi_mac_xmit.c` 设置 QoS A-MSDU 位，RX `wifi_mac_amsdu_input()` 在硬件解密后拆分；legacy `assign_tx_desc_pn()` 在 `hal_txdesc.c` 按 TX descriptor/MPDU 分配一次 PN，`wifi_mac_recv.c`/CAM 不按 A-MSDU 子帧分配 PN。W1 硬件 CAM 将 A-MSDU 作为一个 MPDU 加密/解密，现有 CCMP 实测 TX `enc=4`、RX `decrypt=4` 且 0 错误，确认固件/硬件和 CAM PN 路径支持该用法。

- **完整 per-AC/per-station 内部 TX 队列**：当前已接入 mac80211 TXQ 调度和背压（不再由 `.tx` 单队列直接丢帧），内部仍复用共享聚合 FIFO 按 mac80211 调度顺序取帧；多 station 公平性/AQL/airtime 细粒度控制可继续演进。
- **A-MSDU 后续扩展（已完成 7935 字节 TX 扩展）**：A-MSDU 上限由 3212 字节提升到 legacy W1 BW80 的 7935 字节；硬件 CAM 仍把整个 A-MSDU MPDU 作为一个 MPDU 加密/解密，驱动 `assign_tx_desc_pn()` 对每个 A-MSDU MPDU 只分配一个 PN（与 legacy `assign_tx_desc_pn` 一致）。7935 字节 A-MSDU 与 8-MPDU 聚合会产生约 125–136 页的聚合，超过 224-page TX 池的一半，只能有 1 个在途聚合而拉低吞吐；因此 `w1_tx_work()` 将每个 A-MPDU 限制在 `txpagenum/2` 页内（保持 2 个聚合在途），并对 `aggr_page_num`/`AGGR_len` 做边界检查。主机 AX210 VHT80 直连实测（hostapd 需在 `vht_capab` 通告 `MAX-MPDU-7991`，并配置 `ht_capab` 的 `[MAX-AMSDU-7935]`，否则 AP 默认 VHT 3895 会把 STA 的 A-MSDU 限制在约 3072 字节）：TX `len=7644 enc=4`、`n=7 total_pages=112`；30 s TCP 235 Mbit/s、20 s UDP 284 Mbit/s、512 MB 反向 19 s（226 Mbit/s），`w1_health` 正常、无 parse reset/panic。
  - **WEP/TKIP + A-MSDU 不支持（已用路由器临时热点复核）**：mac80211 `ieee80211_rx_h_amsdu()` 对 WEP40/WEP104/TKIP 明确返回 `RX_DROP_UNUSABLE`。在 OpenWrt 25.12.6 / RAX3000M-L（`mt7915e`）上新建临时 SSID `W1TEST`（未改动现有 `SOTUX-AP`/`SOTUX-IoT`，测试后已恢复并删除）：
    - WPA2-TKIP（`psk2+tkip`）：hostapd 2.12-devel 日志 `HT/VHT/HE (IEEE 802.11n/ac/ax) with WPA/WPA2 requires CCMP/GCMP to be enabled, disabling ... capabilities`；W1 以 legacy 54 Mbit/s 关联，W1 调试 `enc=2`、`decrypt=2`、`mic=0/keymiss=0/icv=0`，iperf3 TCP 约 16–27 Mbit/s；没有 HT/VHT，也就没有 A-MSDU。
    - WEP（`wep-open`）：hostapd 同样禁用 HT/VHT；CoreELEC 的 wpa_supplicant 2.12.2 未编译 `CONFIG_WEP`，拒绝 `wep_key0`/`wep_tx_keyidx`（`unknown network field`/`unsupported WEP parameter`），因此 W1 WEP STA 关联未能在此环境执行；A-MSDU 支持结论相同。
    - 本轮未修改 mac80211，W1 驱动只在 CCMP 硬件 CAM 路径启用 A-MSDU；WEP/TKIP 维持非 A-MSDU 路径。
  - **RX 7935 残余验证项**：主机 `iwlwifi` AP 不发送 A-MSDU（W1 RX 调试最大 1534 字节普通 MPDU）；改用 OpenWrt `mt7915e` 临时 VHT80 CCMP 热点后，W1 RX 实测收到 `len=3072/3149/3228/3456` 等 A-MSDU（其中多帧 **>3212**），`decrypt=4`、`mic=0/keymiss=0/icv=0`、`agg=1`，无 `rx parse reset`/`mic`/`icv` 错误，确认 W1 RX 能接收并硬件解密 >3212 字节 A-MSDU。但 `mt7915e`/mac80211 的默认 `max_rc_amsdu_len` 约 4095 字节（路由器的硬件 rate-control 路径未放开到 7935），实际只能送到约 3.4 KB；W1 RX 驱动没有 3212 字节硬限制，RX descriptor 使用 `rxd.RxLength`，硬件 HT/VHT 通告上限为 7991，7935 字节 RX 长帧仍需支持更大 TX A-MSDU 的对端补测。
- **固件 scan**：当前 SW scan 稳定；`MAC_SCAN_CMD` 未启用，固件 scan 仅对扫描耗时/功耗有价值，对连接后持续吞吐无直接收益，保持低优先级。
- **共享层 scatter/batch**：当前 FUNC4 大聚合已直接流式写入；共享层 `hi_scat_rw()` 的多聚合提交未替换（W1 固件 TX 描述符需要严格的页/子描述符对齐，直接改写风险高），后续如实现需先补固件/硬件级回归。
- **RX skb 池/零拷贝（已完成 `b7a861b`）**：实现 `page_pool`（order-2 页片段）+ `build_skb()` 的 RX skb 数据缓冲池和回收，池不可用/分配失败回退 `dev_alloc_skb()`；`w1_health` 的 `pool=hits/fallback` 用于确认池命中率。实测主机 AX210 VHT80 直连主机→盒子 RX：512 MB TCP 49.0 s（87.6 Mbit/s，0 retrans）、20 s UDP 132.2 Mbit/s（0 loss），`pool=596165/0`、`infl=0/free=224`，并发双向 TCP 52.1/166.6 Mbit/s，无 parse/page_pool/refcnt 告警、无内存泄漏；吞吐与旧路径一致（RX 方向受主机 AP 发送能力限制），单轮 UDP RX 4 核总 busy CPU 约 28.7%→23.1%。仍未实现“直接从 host RX FIFO 构造 skb”：host FIFO 是循环复用且会覆盖已消费区域，而 `build_skb()` 需要把 `skb_shared_info` 放在帧尾，直接包装会破坏相邻帧；改成每帧独立 SDIO 读取或 slot 会显著增加 SDIO 事务开销并放大回绕处理复杂度。因此保留从 FIFO 到池化 skb 的一次拷贝，零拷贝只体现在构建 skb 时直接复用 `page_pool` 页片段（不做 page→skb 二次拷贝）。order-2 片段（约 8.4 KiB < 16 KiB）已覆盖 7935 字节 A-MSDU；端到端 7935 RX 仍受对端 TX A-MSDU 上限约束（见上条）。 注：此前直连主机 AX210 AP 的主机→盒子 87.6 Mbit/s 同时受 W1 仅通告 8 KiB A-MPDU 限制；`d521148` 改为 64 KiB 后，SOTUX-AP 下行主机→盒子 TCP 已达约 187 Mbit/s（见第 8 节表格）；直连主机 AP 在该改动后未重新测量。
