# W1 WiFi Performance Optimization Plan (Aligned with mt76 mac80211 Architecture)

> Created: 2026-12-20  
> Scope: `wifi/w1/mac80211/` (`aml_w1_mac80211.ko`) and necessary shared interfaces in `wifi/w1/vmac/w1_sdio/`  
> Reference implementation: OpenWrt / Linux `mt76` mac80211 driver's TXQ, TX/RX data paths, and SDIO transport design  
> Current status: Phase 1A/1B, Phase 2 (mac80211 TXQ integration), Phase 2B (8-MPDU aggregation), Phase 3.1 (batch RX delivery), Phase 3.2 (A-MSDU, CCMP/hardware CAM, 7935 bytes + page-aware A-MPDU), RX 64 KiB A-MPDU advertisement (`d521148`), and the shared-SDIO PMU status cache (`25c3465`) are implemented and verified on hardware; firmware scan and full per-AC/station queues have only completed research/partial integration, see Section 8 for details

---

## 1. Conclusions and Priorities

W1's hardware capability is 1x1 802.11ac VHT80 (PHY up to 390 Mbps long GI, 433.3 Mbps with standard short GI), but current measured throughput is clearly below the PHY ceiling:

- Box STA 5 GHz VHT80, WPA2-CCMP, host wired:
  - Box → host: UDP about 80 Mbit/s, UDP 88.6 Mbit/s with fixed VHT-MCS4; TCP about 68–78 Mbit/s;
  - Host → box: TCP about 112–114 Mbit/s;
  - Stable SFTP about 10.6–11.5 MB/s (about 85–92 Mbit/s);
- The current W1 SDIO TX pipeline saturates at about 90 Mbit/s UDP in tests, and VHT MCS8/9 has relatively high retransmission on this AP link.

Therefore, the priority is not to change PHY/scanning first, but to proceed in the order of "closest to the data path, largest expected gain, controllable risk":

| Priority | Optimization Item | Expected Gain | Risk/Effort |
|---|---|---|---|
| **P0** | TX hot path: buffer reuse, reduce copies, SDIO batch/scatter writes | High: directly targets the current ~90 Mbit/s TX saturation point | Low–Medium |
| **P0** | TX completion/IRQ batching and correct A-MPDU status | High: reduce per-packet SDIO reads and status reporting overhead, improve minstrel feedback | Medium |
| **P1** | Introduce mac80211 TXQ (`.wake_tx_queue`) and per-AC/per-station scheduling | High: align with mt76 architecture, improve aggregation ratio, fairness, backpressure, and stability | Large |
| **P1** | Aggregation/BA/inflight parameter optimization and A-MSDU capability verification | Medium–High: improve large-packet throughput, but must guard against firmware TX hang regression | Medium–High |
| **P2** | RX batching/NAPI-style receive, reduce skb copies | Medium: mainly improves RX CPU usage and high-PPS latency | Medium |
| **P2** | Rate control, short GI/LDPC/retransmission and coexistence tuning | Medium: improve fluctuation and actual throughput on specific links | Low–Medium |
| **P2** | Firmware scan research | Low (for sustained throughput): mainly improves scan time/power | High, and requires firmware protocol confirmation |

> Important principle: **Every optimization must preserve the currently verified stability fixes**, including A-MPDU sub-descriptor SDIO block alignment, RX FIFO wrap handling, regression verification of the 6 MPDU aggregation cap, and `w1_health` diagnostic capability.

---

## 2. Pre-Optimization Baseline (See Section 8 for Subsequent Changes)

### 2.1 Current Data Path

#### TX

```text
mac80211 / network stack
  -> w1_tx()
       -> skb_queue_tail(&w1->tx_queue)
       -> queue_delayed_work(w1->tx_work)
  -> w1_tx_work()
       -> single-queue serial traversal
       -> up to 6 MPDU A-MPDU aggregation (W1_MAX_AMPDU_FRAMES)
       -> 16 inflight slots (W1_TX_MAX_INFLIGHT)
       -> kzalloc(total_bytes) + per-MPDU copy
       -> synchronous SDIO FUNC4 hi_bottom_write()
  -> w1_tx_complete_irq()
       -> reads about 1KB of tx_complete SRAM per IRQ
       -> calls ieee80211_tx_status_irqsafe() per MPDU
       -> reports A-MPDU status with ampdu_len=1 per MPDU
```

Main code locations:

- [w1_tx.c](../../wifi/w1/mac80211/w1_tx.c): `w1_tx()`, `w1_tx_work()`, `w1_tx_send_frames()`, `w1_tx_complete_irq()`;
- [w1_internal.h](../../wifi/w1/mac80211/w1_internal.h): `W1_MAX_AMPDU_FRAMES=6`, `W1_TX_MAX_INFLIGHT=16`, single `tx_queue`/`tx_work`;
- [w1_mac80211.c](../../wifi/w1/mac80211/w1_mac80211.c): registers only `.tx`, no `.wake_tx_queue`;
- [w1_sdio.c](../../wifi/w1/mac80211/w1_sdio.c): performs SDIO access through the shared `aml_sdio`'s `w1_g_w1_hif_ops`.

#### RX

```text
SDIO GPIO/threaded IRQ
  -> w1_rx_irq()
       -> synchronous read from RX FIFO into contiguous buffer
       -> dev_alloc_skb() + w1_rx_copy_frame() per frame
       -> ieee80211_rx_irqsafe() per frame
```

Main code locations:

- [w1_rx.c](../../wifi/w1/mac80211/w1_rx.c): FIFO wrap reads, per-frame skb allocation/copy, RX status filling and reporting.

### 2.2 Key Gaps Compared with mt76

| Dimension | Common mt76 Approach | Current W1 Implementation | Impact |
|---|---|---|---|
| mac80211 TX scheduling | `ieee80211_txq` + `.wake_tx_queue` + per-AC/per-station queues, `ieee80211_tx_dequeue()` | Single `tx_queue` + `.tx` + single delayed work | Limited aggregation fill rate, queue backpressure, multi-station fairness |
| TX queue backpressure | mac80211 TXQ/AQL scheduling and station flow control | Fixed 16 inflight + direct failure after depth 256 + 4ms fallback | Packet loss or increased latency under bursts/congestion |
| A-MPDU status | Aggregate-level TX status (correct `ampdu_len`/`ampdu_ack_len`) | Firmware reports per MPDU, driver reports with `ampdu_len=1` | minstrel_ht makes poor judgments on aggregation/retransmission |
| SDIO TX | Queued/Batch submission, reduce hot-path allocations and copies | `kzalloc` per aggregate + per-MPDU memcpy + single synchronous SDIO write | CPU and SDIO overhead occupy the TX pipeline |
| TX completion | Batch process completion records, reduce status submission overhead | Reads about 1KB SRAM per IRQ, reports per MPDU | High IRQ/lock/SDIO access frequency |
| RX processing | NAPI/batch poll, reduce per-frame copies | IRQ thread synchronous read + per-frame allocation/copy | RX CPU overhead and latency not ideal |
| A-MSDU | Hardware/driver supports A-MSDU per capability | Does not advertise `MAX_AMSDU`, hardware capability unverified | Large-packet TCP efficiency may not be fully utilized |
| Aggregation window | Fully utilize BA window and hardware queues | 6 MPDU cap, 16 inflight; larger historical values caused firmware hangs | Needs gradual exploration under stability verification |

---

## 3. Target Architecture (Aligned with mt76)

The goal is not to copy mt76's register/firmware protocol, but to adopt the same **mac80211 queue and batching architecture**:

```text
mac80211 TXQ (per vif / AC / station)
  -> w1_wake_tx_queue()
       -> w1_txq_schedule()
            -> ieee80211_tx_dequeue()
            -> w1_tx_build_mpdu()
            -> aggregate by station/TID/AC/BA
            -> w1_sdio_submit_batch()  [preallocated buffer / scatter / batch]
  -> TX completion IRQ/work
       -> batch read ring/tx_complete
       -> generate TX status per aggregate
       -> ieee80211_tx_status_irqsafe() / tx_status_ext()

mac80211 RX
  <- w1_rx_poll() (batch fetch FIFO frames)
       <- preallocated skb / reduce copy
       <- ieee80211_rx_irqsafe() batch submission
```

Core goals:

1. **The TX path is no longer limited by a single FIFO and single work for throughput**;
2. **Aggregation is driven by TXQ/BA state, with mac80211 participating in queue backpressure**;
3. **Remove allocation and copies from the SDIO hot path, batch submissions**;
4. **TX status accurately reflects A-MPDU aggregation results**;
5. **Batch RX processing, reduce IRQ/scheduling overhead**;
6. **All changes are revertible, independently verifiable, and quantifiable**.

---

## 4. Phased Implementation

### Phase 0: Establish a Quantifiable Baseline First (Mandatory)

Before changing code, collect and fix the test scripts:

```bash
# W1 health and TX status
echo 1 > /sys/module/aml_w1_mac80211/parameters/w1_health
dmesg -w | grep -E 'aml_w1.*(health|rx parse reset)'

# Connection status and rate
iw dev wlan0 link
iw dev wlan0 station dump

# SDIO clock/mode (adjust path per actual host)
cat /sys/kernel/debug/mmc*/ios 2>/dev/null

# Throughput tests
/storage/iperf3 -c <host> -u -b 0 -t 30
/storage/iperf3 -c <host> -t 30
```

Record:

- TCP/UDP throughput (box→host, host→box);
- TX PPS, average A-MPDU size, actual MPDU aggregation count;
- `tx_inflight`, `tx_page_free`, `done/pagedone`, `fwf/fwp` in `w1_health`;
- IRQ frequency, CPU usage (`top`/`perf`/`ftrace`);
- TX completion SDIO read count and size;
- SDIO host clock/mode, confirming whether there is a bus clock bottleneck.

**Acceptance goal**: Under the same AP/channel/encryption/direction, compare before and after optimization using identical commands, to avoid misjudging AP retransmissions and channel fluctuations as driver gains.

---

### Phase 1: Prioritize TX Hot Path Optimization (P0, Largest Near-Term Gain)

#### 1.1 Avoid Per-Aggregate `kzalloc` and Full-Packet Copies

Current `w1_tx_send_frames()`:

- Calls `kzalloc(total_bytes, GFP_KERNEL)` on every send;
- Copies each skb's payload into a contiguous buffer;
- Builds descriptors before synchronously writing SDIO;
- Calls `kfree` after completion.

Recommendations:

- Maintain 2–4 reusable buffers for TX work (allocated according to max aggregation/page count limits), reused cyclically;
- Prefer `skb_copy_bits()` into a mapped DMA/SDIO buffer, or let the shared-layer scatter interface directly reference skb frags to reduce intermediate contiguous copies;
- Separate descriptor header and payload writes to avoid passing the entire aggregate through one large `memcpy`;
- If a contiguous buffer must be kept, at least avoid `kzalloc`/`kfree` inside locks, and limit the maximum temporary buffer size per operation.

**Note**: SDIO buffers must satisfy `GFP_DMA`/cache alignment and block alignment requirements; must not break the existing `ALIGN(frame_len + HI_TXDESC_DATAOFFSET, PAGE_LEN)` sub-descriptor stride.

#### 1.2 Batch SDIO Submissions / Utilize Shared-Layer Scatter Capabilities

The current mac80211 path directly calls `hif_ops.hi_bottom_write(SDIO_FUNC4, ...)`, while the shared `aml_sdio.ko` already has a scatter/DMA/preallocation framework. Recommendations:

- Add an explicit batch TX submission interface (GPL ops) to `w1_sdio_bus_ops`, instead of letting mac80211 directly depend on legacy mutable globals;
- Evaluate using `hi_scat_rw()`/batch FUNC4 write paths to combine SDIO blocks of multiple aggregates/multiple MPDUs into one submission;
- Shorten the `io_lock` coverage from "entire packet construction+write" to the necessary SDIO mutual exclusion region;
- Avoid per-aggregate independent SDIO host claim/release and block wrapper overhead.

If the shared-layer scatter path is unstable on current hardware, the **fallback** is to first do buffer reuse + reduce `kzalloc/memcpy`, without forcibly changing the SDIO transfer mode.

#### 1.3 TX Completion/IRQ Batching and A-MPDU Status Fixes

Current `w1_tx_complete_irq()` issues:

- Every IRQ reads the entire 1KB-level `tx_complete` area from SRAM;
- Each MPDU individually calls `ieee80211_tx_status_irqsafe()`;
- A-MPDU status is marked `ampdu_len=1`, `ampdu_ack_len=1/0`, which does not match the real aggregation length.

Recommendations:

- Read only the necessary range when there are truly new completion records, or process all pending completion records at once;
- Aggregate completion results for the same A-MPDU in the driver before reporting, correctly setting `IEEE80211_TX_STAT_AMPDU`, `status.ampdu_len`, `status.ampdu_ack_len`;
- Batch-wake TX work/output to reduce one IRQ→work scheduling per MPDU;
- Evaluate moving completion processing to a work/threaded batch path, with IRQ only recording events/waking;
- Retain `w1_health`'s `done/pagedone/fwf/fwp` diagnostics to avoid masking firmware hangs.

**Expected benefit**: Reduce completion path CPU/SDIO overhead, and let minstrel_ht correctly understand A-MPDU success/failure, reducing blind retransmissions and rate fluctuations.

---

### Phase 2: Introduce mac80211 TXQ, Align with mt76 Core Architecture (P1)

#### 2.1 Convert Single-Queue `.tx` to a TXQ Driver

Target implementation:

- Implement `.wake_tx_queue = w1_wake_tx_queue`;
- Use `ieee80211_tx_dequeue()` to fetch frames from mac80211 TXQ;
- Manage transmit queues per `vif` / station / TID / AC;
- Use mac80211's `ieee80211_txq_schedule_*` or equivalent scheduling mechanism to avoid single-queue serial blocking of different AC/station;
- Maintain aggregation window, BA session, queue depth, and inflight statistics per station/AC;
- Use `ieee80211_stop_queue`/`ieee80211_wake_queue` or TXQ mechanisms to implement reliable backpressure, replacing the current "direct failure after depth 256" approach.

Reference mt76 responsibility split:

- `mt76_txq_schedule_all()`: schedule TXQs;
- `mt76_wake_tx_queue()`: mac80211 notifies that frames are ready to send;
- `ieee80211_tx_dequeue()`: fetch frames from mac80211 TXQ;
- Unified management of TXQ/station/AC state with BA/aggregation state;
- Limit excessive queuing via station state and AQL/airtime to suppress bufferbloat.

In W1, this can be abstracted as:

```text
Struct targets (draft):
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

Suggested implementation order:

1. First keep the existing BA/TX descriptor format and `w1_tx_send_frames()`, only replacing the upper layer from a single `tx_queue` to TXQ frame fetching;
2. Build a queue per AC, first verifying STA mode with one station;
3. Then support AP multi-station and BA/AMPDU aggregation;
4. Finally add AQL/airtime limits and flush/stop lifecycle.

**Risk**: TXQ changes mac80211's call ordering for `sta_state`, `ampdu_action`, queue stop/wake, and flush; the full AP/STA/P2P regression suite must be retained.

#### 2.2 A-MPDU Aggregation and BA Window Optimization

Current limits:

- `W1_MAX_AMPDU_FRAMES = 6`;
- `W1_TX_MAX_INFLIGHT = 16`;
- Historical tests show 32/64 inflight or larger aggregates may trigger W1 firmware TX hangs/higher retransmission.

The optimization approach is not to increase directly, but:

1. Use TXQ/BA state to count actual aggregation count, retransmission rate, and firmware completion latency;
2. Try 8/12 frames within stable limits, and limit single SDIO buffer size;
3. Add adaptive aggregation in `w1_tx`: send small aggregates when the queue is insufficient, rather than idling 4ms to fill 6 frames;
4. Keep the 4ms fallback, but let the completion IRQ wake quickly to reduce needless waiting;
5. If firmware BA window/descriptors support it, verify RX reorder consistency with TX BA window.

Acceptance must include: 512 MB/2 GB SFTP, concurrent scanning, BT enabled, multiple connect/disconnect, confirming no recurrence of `tx_inflight=16` freeze and `rx parse reset`.

---

### Phase 3: RX, A-MSDU, Rate Control (P2)

#### 3.1 RX Batching/Copy Reduction

Current RX:

- IRQ thread synchronously reads FIFO;
- `dev_alloc_skb()` + `w1_rx_copy_frame()` per frame;
- Calls `ieee80211_rx_irqsafe()` per frame.

Possible optimizations:

- Read multiple FIFO records per IRQ before submitting;
- Preallocate an skb pool or reuse buffers to reduce `dev_alloc_skb()`;
- When the FIFO allows, construct skb directly from payload to reduce secondary copies;
- Notify mac80211 with batch submission to reduce scheduling and CPU overhead;
- Keep RX FIFO wrap alignment and `rx parse reset` protection unchanged.

#### 3.2 A-MSDU Capability Research

MAX_AMSDU is currently not advertised. Need to confirm:

- Whether W1 firmware/TX descriptor supports A-MSDU aggregation or defragmentation;
- Whether RX descriptor can provide A-MSDU subframe length information;
- Whether mac80211 A-MSDU TX/RX is compatible with W1 CAM/PN extension length;
- If hardware does not support it, explicitly document the limitation rather than masking hardware bottlenecks with software aggregation.

#### 3.3 Rate Control and RF Tuning

- Check actual mapping of short GI, LDPC, `max_rate_tries`, RTS/CTS, and AC parameters;
- Improve minstrel_ht rate feedback with accurate A-MPDU status;
- Verify on APs with high MCS8/9 retransmission whether default rate control can reliably fall back to MCS4–6;
- Check TX power/antenna configuration and rate impact during BT coexistence;
- Do not treat "fixed MCS4 is faster" as the final fix; the final goal is for minstrel to automatically select stable high-throughput rates.

#### 3.4 Firmware Scan (Low Priority)

Firmware scan mainly improves scan-phase time/CPU/power and does not increase sustained data throughput after connection; the current SW scan is stable and verified. Unless there is a clear subsequent need to reduce scan latency or improve background scan compatibility with connection/AP, it is not prioritized.

---

## 5. Code Locations and Change Boundaries

Expected files involved:

| File | Possible Changes |
|---|---|
| `wifi/w1/mac80211/w1_tx.c` | TXQ frame fetch, aggregation, buffer reuse, batch SDIO submission, completion batching |
| `wifi/w1/mac80211/w1_mac80211.c` | `.wake_tx_queue`, station/TXQ lifecycle, queue stop/wake, flush |
| `wifi/w1/mac80211/w1_internal.h` | TXQ/station queue structures, statistics fields, inflight/BA state |
| `wifi/w1/mac80211/w1_hal.c` | BA parameters, possible A-MSDU/aggregation commands or queue configuration |
| `wifi/w1/mac80211/w1_rx.c` | RX batch processing, skb reuse, copy reduction |
| `wifi/w1/mac80211/w1_sdio.c` | Use shared-layer batch/DMA/SDIO ops, IRQ to work/batch path |
| `wifi/w1/vmac/w1_sdio/` | If new batch/scatter TX GPL ops are needed, extend `w1_sdio_bus_ops` first without breaking exported symbols used by BT |
| `wifi/w1/common/w1_sdio_bus_ops.h` | New ops interface declarations |

Constraints:

1. Do not directly access `aml_sdio`'s mutable global state inside the mac80211 driver; use `w1_sdio_bus_ops` and `EXPORT_SYMBOL_GPL` for cross-module interfaces.
2. W1 BT relies on the shared SDIO/PMU layer; WiFi optimization must not break BT PMU handshake, EFUSE, wakeup, and disconnect recovery.
3. Keep W1 proprietary descriptor formats and existing firmware command compatibility; optimize host scheduling/transport first, then consider firmware protocol extensions.
4. Maintain 5.15 kernel compatibility; mac80211 TXQ API follows CoreELEC 5.15 headers, using 5.15-equivalent `ieee80211_txq_*` interfaces when necessary.

---

## 6. Test and Acceptance Matrix

### 6.1 Performance Metrics

- iperf3:
  - Box → host: UDP/TCP 30s, default minstrel, fixed MCS4;
  - Host → box: TCP/UDP;
  - Multiple streams (if an AP multi-station environment is available);
- SFTP:
  - 512 MB/2 GB upload to `/dev/null` and `/storage`;
  - Concurrent `iw dev wlan0 scan`;
- Latency/packet loss: `ping -I wlan0 -c 100 -s 1400`;
- CPU/IRQ: `top`, `/proc/interrupts`, `perf`, `w1_health`.

### 6.2 Functional Regression

- STA 2.4/5 GHz HT20/HT40/VHT80;
- AP 2.4 GHz HT20, AP 5 GHz VHT80 (requires wpa_supplicant with `CONFIG_IEEE80211AC`);
- P2P GO/client, monitor/Action injection;
- WEP40/WEP104/TKIP/CCMP hardware CAM, MFP/PMF software fallback;
- A-MPDU/Block Ack, PS, WoWLAN/ARP agent;
- W1 BT `hci0` remains working during WiFi activity, scanning, AP, and heavy traffic;
- Module unload/reload, AP/STA switching, disconnect/reconnect.

### 6.3 Stability Red Lines

Any optimization must continuously pass:

- 512 MB and 2 GB SFTP without speed drops or hangs;
- `w1_health` shows no permanently full `tx_inflight` and no firmware `fwf/fwp` freeze;
- No `rx parse reset`, `BEACON-LOSS`, or authentication timeout;
- BT enabled + sustained WiFi transfer + concurrent scanning without crashes;
- Pass 30+ minutes of continuous iperf3/SFTP stress testing.

---

## 7. Recommended Implementation Order (Roadmap)

1. **Phase 0**: Measure baseline, SDIO clock, IRQ/completion overhead, actual A-MPDU size;
2. **Phase 1A**: TX buffer reuse + copy reduction (low risk, first verify 5–15% improvement headroom);
3. **Phase 1B**: completion/IRQ batching + correct A-MPDU TX status;
4. **Phase 1C**: shared-layer SDIO batch/scatter write integration (if Phase 1A confirms SDIO is the bottleneck);
5. **Phase 2**: mac80211 TXQ/per-AC queue refactoring (align with mt76 architecture);
6. **Phase 2B**: A-MPDU/BA/inflight parameter optimization;
7. **Phase 3**: RX batching, A-MSDU research, rate control and coexistence tuning.

Each step is committed and regressed separately; if a step causes firmware instability, keep the previous stage's tested code as a rollback point.

---

## 8. Implementation Record and Measured Results

All of the following changes have been loaded and verified on the W1 set-top box (CoreELEC 5.15.196, W1 WiFi + BT `hci0`) and pushed to `aml_bt_modern` master; each step first underwent iperf3/512 MB transfer stability regression before commit:

| Commit | Content | Key Measurements |
|---|---|---|
| `9f5938c` | `wifi: reuse TX aggregate buffer`: `struct w1_dev` maintains a grow-only TX aggregate buffer, removing per-aggregate `kzalloc/kfree` | Fixed VHT-MCS4: UDP ~86.6 Mbit/s, TCP ~67.7 Mbit/s |
| `97a8c7f` | `wifi: avoid bounce copy for large W1 SDIO TX aggregates`: shared `aml_w1_sdio_bottom_write()` uses `sdio_writesb()` directly for large FUNC4 FIFO aggregates, skipping `GFP_DMA` bounce buffer + memcpy; also fixes the `kfree/kvfree` free-type bug in `aml_deinit_wlan_mem()` | Fixed VHT-MCS4: UDP ~92.2 Mbit/s (0% loss), TCP ~73.8 Mbit/s; 512 MB upload 60 s, no disconnect/beacon loss |
| `c210906` | `wifi: wake TX work immediately on completion`: `w1_tx_complete_irq()` clears `tx_wait_since` before waking the queue, avoiding waiting for the 4 ms fallback after completion IRQ | Fixed VHT-MCS4 30 s TCP ~72.2 Mbit/s; 512 MB upload 61 s |
| `67a58e4` | `wifi: report aggregate A-MPDU TX status`: waits for all MPDUs in an A-MPDU aggregation group to complete, then reports one aggregate-level `TX_STAT_AMPDU` (`ampdu_len`/`ampdu_ack_len`); non-leader MPDUs retain `TX_CTL_AMPDU` but are not fed to minstrel again | 512 MB upload 65 s; `w1_health` no `infl` freeze; no incomplete aggregate warnings |
| `d9dea33` | `wifi: allow 8 MPDU A-MPDU aggregation`: raises the stable cap from 6 to 8 (12 showed throughput drop in testing, reverted) | Fixed VHT-MCS4: TCP ~80.3 Mbit/s, UDP ~103 Mbit/s; 30 s TCP ~75.6 Mbit/s; 512 MB upload 62 s; auto rate 15 s TCP ~76.6 Mbit/s, UDP ~100 Mbit/s |
| `287c24b` | `wifi: use mac80211 TXQ scheduling`: registers `.wake_tx_queue`; `w1_tx_work()` fetches frames from mac80211 per-TID/AC TXQ via `ieee80211_txq_schedule_start/next_txq/tx_dequeue/return_txq`; caches `hw_key` metadata into `w1_tx_meta[]` inside the RCU critical section, resolving key pointer lifetime issues with deferred TXQ frame parsing; keeps `.tx` for management/control frames | Fixed VHT-MCS4: TCP ~78.3 Mbit/s, UDP ~100 Mbit/s; auto rate 15 s TCP ~78.8 Mbit/s, UDP ~104 Mbit/s; 512 MB upload 55 s; `w1_health` normal |
| `fd100f1` | `wifi: batch RX delivery with ieee80211_rx_list`: RX IRQ thread processes a batch of FIFO frames with `ieee80211_rx_list()` under `local_bh_disable()+rcu_read_lock()`, then feeds them to the network stack in batch via `netif_receive_skb_list()` | Fixed VHT-MCS4: box→host TCP ~76.6 Mbit/s, UDP ~102 Mbit/s; host→box TCP ~115 Mbit/s; host→box 512 MB 54 s; `w1_health` normal |
| `11cbada` | `wifi: keep BH disabled during RX list processing`: keeps `netif_receive_skb_list()` inside `local_bh_disable()+rcu_read_lock()`, fixing soft lockup/panic from protocol stack/timer softirq contention in the RX IRQ thread under high TX load | Fixed VHT-MCS4: 512 MB box→host 53 s, host→box 30 s; no soft lockup/panic, `w1_health` normal |
| `5c01a14` | `wifi: fold shared SDIO status check into large FUNC4 write`: shared layer folds the PMU status CMD52 check into the same `sdio_claim_host()`/BT-WiFi mutex critical section for large FUNC4 FIFO aggregates, removing an extra per-aggregate mutex + host claim/release | Fixed VHT-MCS4: TCP ~80.6 Mbit/s, UDP ~107 Mbit/s; the above bidirectional 512 MB regression passed, no SDIO/fw_st errors |
| `0ea3d22` | `wifi: enable W1 A-MSDU transmission and reception`: advertises `HT_CAP_MAX_AMSDU`, `TX_AMSDU`, `SUPPORT_FAST_XMIT`, `SUPPORTS_AMSDU_IN_AMPDU`, STA dynamic PS flag satisfies fast-xmit conditions; `sta_state` limits A-MSDU size to legacy W1's verified 3212 bytes; TX/RX max frame length relaxed to 4096; hardware CAM uses a single PN/descriptor per A-MSDU MPDU | Fixed VHT-MCS4: TCP ~94.1 Mbit/s, UDP ~121 Mbit/s; auto rate 30 s TCP ~91.8 Mbit/s, UDP ~125 Mbit/s; 512 MB box→host 45 s, host→box 43 s; under WPA2-CCMP TX `len=3072 enc=4`, RX `len=3072 decrypt=4 mic=0 keymiss=0` |
| `3655e06` | `wifi: extend W1 A-MSDU to 7935 bytes`: raises `W1_MAX_AMSDU_LEN` from 3212 to legacy BW80's 7935 bytes (within VHT `MAX_MPDU_LENGTH_7991`), `W1_MAX_TX_FRAME_LEN` 4096 → 8192; A-MPDU aggregation limits MPDU count to half the TX page pool (`txpagenum/2`, 224/2=112 pages), avoiding an 8-MPDU aggregation of 7935-byte A-MSDUs (about 125–136 pages) leaving only one inflight aggregate and serializing TX; adds `aggr_page_num`/`AGGR_len` bounds protection | Host AX210 VHT80 direct connection (isolated subnet 10.10.10.0/24, host AP advertises `MAX-MPDU-7991`): TX debug `len=7644 enc=4`, `n=7 total_pages=112`; 30 s box→host TCP ~235 Mbit/s, 20 s UDP ~284 Mbit/s (0% loss); 512 MB 19 s (~226 Mbit/s), host→box 512 MB 49 s; `w1_health` infl=0/free=224, no parse reset/panic/aggregation out-of-bounds. Compared with the previous 3212-byte version direct link TCP ~169–171 Mbit/s, UDP ~199 Mbit/s |
| `b7a861b` | `wifi: add page_pool-backed RX skb buffers`: RX path adds `page_pool` (`PP_FLAG_PAGE_FRAG`, order-2 16 KiB pages, `pool_size=256`); each frame constructs an skb with `page_pool_alloc_frag()` + `build_skb()` and recycles via `skb_mark_for_recycle()`; falls back to `dev_alloc_skb()` if pool unavailable or allocation fails; `w1_rx_init()/w1_rx_deinit()` initialize/destroy the pool at probe/remove; `w1_health` adds `pool=hits/fallback` statistics | Host AX210 VHT80 direct connection (host→box RX): 512 MB TCP 49.0 s / 87.6 Mbit/s (0 retrans), 20 s UDP 132.2 Mbit/s (0 loss); `w1_health` `pool=596165/0` (all through pool, 0 fallback), `infl=0/free=224`; concurrent bidirectional TCP 52.1/166.6 Mbit/s; no `rx parse reset`/`page_pool`/`refcnt` warnings; MemFree before/after 2119764→2118252 kB; single-round UDP RX total busy CPU across 4 cores about 28.7%→23.1% (old `dev_alloc_skb` vs new pool) |
| `25c3465` | `perf: cache W1 SDIO PMU alive check`: shared `aml_w1_sdio_bottom_read/write()` replaces the per-transfer CMD52 PMU status read with a 500 ms cached check (still failing fast on a powered-off chip) | During SOTUX-AP 5 GHz host→box UDP flooding, `fe088000.sdio` host IRQ dropped from ~20.2k/s to ~10.1k/s (throughput stayed ~144 Mbit/s); combined with 64 KiB A-MPDU, `w1_health` showed no SDIO/PMU errors |
| `d521148` | `fix: advertise 64K A-MPDU to restore W1 downlink throughput`: raises 2.4/5 GHz HT `ampdu_factor` from 8K to 64K and sets VHT max-A-MPDU exponent 3 (64 KiB); fits the 112 KiB RX ring, while 128 KiB regressed in testing due to ring pressure (113 Mbit/s) and was reverted to 64 KiB | OpenWrt `mt7915e` SOTUX-AP, VHT80 MCS9, WPA2-CCMP, wired host + box `wlan0` policy routing: router `ht_capa` `ampdu factor/density: 3/0`, `vht_capa` `MPDU-LENGTH-EXPONENT: 0x3`; host→box 30 s TCP improved from 86.7–89 to 187 Mbit/s (20 s: 178 Mbit/s), box→host 8 s TCP 217–225 Mbit/s; RX IRQ ~3.37k/s→1.27k/s; `w1_health` `pool=hits/fallback` fallback=0, no `rx parse reset`/warnings/errors, ping 0% loss |
| `9833207` | `wifi: report mean per-MPDU retry count in A-MPDU TX status`: confirmed W1 completion `txretrynum`/`txsretrynum` are per-MPDU 4-bit retry counters (different MPDUs in one A-MPDU report different values; `txsretrynum` is 0 for data frames). The old code reported the aggregate's max retry as leader `rates[0].count`, and minstrel multiplies it by `ampdu_len`, overstating attempts. Now accumulate `total_retry` and report mean per-MPDU attempts on the leader (`DIV_ROUND_UP(total_retry, total)`) | Wired host (`192.168.12.210`) + SOTUX-AP 5 GHz VHT80: before fix auto box→host 15 s 111–127 Mbit/s (Retr 119–544), 30 s 127 Mbit/s with an 89 Mbit/s dip; after fix auto 15 s 137–154 Mbit/s (Retr 20–88), 60 s 134–153 Mbit/s (mean 144, Retr 170); host→box regression 193 Mbit/s (Retr 5); fixed VHT-MCS7 control 167–182 Mbit/s (Retr 0–5); `w1_health` no `rx parse reset`, pool fallback=0 |

Test constraints and notes (preserve when reproducing):

- When testing host WiFi direct connection (host `wlp2s0` as AP, box `wlan0` as STA), keep wired connections on both host and box for SSH/control, but put WiFi data on an isolated subnet `10.10.10.0/24`: host `10.10.10.1/24`, box `10.10.10.2/24`; confirm `ip route get` on both ends goes via `wlp2s0`/`wlan0` respectively, use `-B 10.10.10.1` for the iperf3 client and `-B 10.10.10.2` for the box server, which avoids ARP/routing ambiguity from dual links on `192.168.12.0/24` and the false `eth0` 100 Mbps ceiling. If measuring `SOTUX-AP` on the same subnet, use the following policy routing to force traffic via `wlan0`:
  ```bash
  ip rule del from 192.168.12.11 table 100 2>/dev/null || true
  ip route flush table 100 2>/dev/null || true
  ip rule add from 192.168.12.11 table 100
  ip route add 192.168.12.0/24 dev wlan0 src 192.168.12.11 table 100
  ip route get <host-wired-ip> from 192.168.12.11   # must show dev wlan0
  ```
- After `rmmod/insmod` or `connmanctl connect`, re-add table 100; when modifying only the mac80211 module use `rmmod aml_w1_mac80211`, and do not use `modprobe -r` which recursively unloads `aml_sdio/mac80211/cfg80211`.
- With both `eth0` and `wlan0` active, configure source-based policy routing for `192.168.12.141`/`192.168.12.11` in separate tables and verify `ip route get <host-ip> from 192.168.12.11` uses `wlan0`; the UDP iperf3 server must use `-B 192.168.12.11`, otherwise it binds its UDP socket to `eth0` (`.141`) based on the route to the host and host→box UDP receives 0 bytes.
- On this AP/link, auto minstrel may still probe MCS7-9 and produce many retransmissions (auto-rate TCP fluctuates with the link, measured about 56–79 Mbit/s; fixed VHT-MCS4 about 73–80 Mbit/s, UDP about 100–103 Mbit/s). Aggregate-level A-MPDU status now provides correct feedback, but minstrel's probing strategy and AP retransmission characteristics are outside the driver's force-rate-limiting scope; "fixed MCS4" has not been made the default behavior.
- 2026-12-24 wired-host 5 GHz retest on `SOTUX-AP`: host→box (box RX) TCP 189–201 Mbit/s (Retr 2–4); box→host (box TX) auto rate averaged 127 Mbit/s over 120 s (Retr 1141) with rates oscillating between VHT-MCS7/8/9; fixed VHT-MCS7 was stable at 167–182 Mbit/s. This shows RX/64K A-MPDU is healthy and the bottleneck is box TX rate control/link margin (AP-side signal about -60 dBm vs -22 dBm near the router earlier); the mean-retry feedback fix raised auto throughput to about 134–154 Mbit/s (60 s mean 144), still below fixed MCS7.
- 8-MPDU aggregation and 16 inflight are the current stable caps; 12-MPDU and historical 32/64 inflight both showed throughput drops or firmware risks and were not retained. In large A-MSDU scenarios, the per-aggregation MPDU count is limited by half the TX page pool to keep 2 aggregates inflight.

### 8.1 Items Still Requiring Follow-up Confirmation/Not Implemented

> Basis for A-MSDU support confirmation (checked before implementation): in legacy `w1-aml/project_w1/vmac`, `DEFAULT_TXAMSDU_EN=1`, `WIFINET_BA_AMSDU_SUPPORTED=1`; `wifi_mac_amsdu.c` builds A-MSDU subframes on the host, `wifi_mac_xmit.c` sets the QoS A-MSDU bit, and RX `wifi_mac_amsdu_input()` splits after hardware decryption; legacy `assign_tx_desc_pn()` in `hal_txdesc.c` allocates one PN per TX descriptor/MPDU, and `wifi_mac_recv.c`/CAM do not allocate PN per A-MSDU subframe. W1 hardware CAM encrypts/decrypts an A-MSDU as one MPDU; existing CCMP testing shows TX `enc=4`, RX `decrypt=4` with 0 errors, confirming firmware/hardware and CAM PN paths support this usage.

- **Full per-AC/per-station internal TX queues**: mac80211 TXQ scheduling and backpressure are now integrated (no longer dropping frames directly in the `.tx` single queue); internally the shared aggregation FIFO is still reused to fetch frames in mac80211 scheduling order; multi-station fairness/AQL/airtime fine-grained control can evolve further.
- **A-MSDU follow-up extensions (7935-byte TX extension completed)**: A-MSDU cap raised from 3212 bytes to legacy W1 BW80's 7935 bytes; hardware CAM still encrypts/decrypts the entire A-MSDU MPDU as one MPDU, and the driver's `assign_tx_desc_pn()` allocates only one PN per A-MSDU MPDU (consistent with legacy `assign_tx_desc_pn`). A 7935-byte A-MSDU with 8-MPDU aggregation produces an aggregate of about 125–136 pages, exceeding half of the 224-page TX pool, allowing only 1 inflight aggregate and lowering throughput; therefore `w1_tx_work()` limits each A-MPDU to `txpagenum/2` pages (keeping 2 aggregates inflight), and bounds-checks `aggr_page_num`/`AGGR_len`. Measured on host AX210 VHT80 direct connection (hostapd must advertise `MAX-MPDU-7991` in `vht_capab` and configure `[MAX-AMSDU-7935]` in `ht_capab`, otherwise AP default VHT 3895 limits STA A-MSDU to about 3072 bytes): TX `len=7644 enc=4`, `n=7 total_pages=112`; 30 s TCP 235 Mbit/s, 20 s UDP 284 Mbit/s, 512 MB reverse 19 s (226 Mbit/s), `w1_health` normal, no parse reset/panic.
  - **WEP/TKIP + A-MSDU unsupported (re-checked with a temporary router hotspot)**: mac80211 `ieee80211_rx_h_amsdu()` explicitly returns `RX_DROP_UNUSABLE` for WEP40/WEP104/TKIP. On OpenWrt 25.12.6 / RAX3000M-L (`mt7915e`), a temporary SSID `W1TEST` was created (existing `SOTUX-AP`/`SOTUX-IoT` were not modified; restored and deleted after testing):
    - WPA2-TKIP (`psk2+tkip`): hostapd 2.12-devel log `HT/VHT/HE (IEEE 802.11n/ac/ax) with WPA/WPA2 requires CCMP/GCMP to be enabled, disabling ... capabilities`; W1 associates at legacy 54 Mbit/s, W1 debug `enc=2`, `decrypt=2`, `mic=0/keymiss=0/icv=0`, iperf3 TCP about 16–27 Mbit/s; no HT/VHT, hence no A-MSDU.
    - WEP (`wep-open`): hostapd likewise disables HT/VHT; CoreELEC's wpa_supplicant 2.12.2 was not compiled with `CONFIG_WEP` and rejects `wep_key0`/`wep_tx_keyidx` (`unknown network field`/`unsupported WEP parameter`), so W1 WEP STA association could not be executed in this environment; A-MSDU support conclusion is the same.
    - mac80211 was not modified in this round; the W1 driver enables A-MSDU only on the CCMP hardware CAM path; WEP/TKIP retain the non-A-MSDU path.
  - **RX 7935 remaining verification items**: The host `iwlwifi` AP does not send A-MSDU (W1 RX debug max 1534-byte normal MPDU); after switching to an OpenWrt `mt7915e` temporary VHT80 CCMP hotspot, W1 RX actually received A-MSDU frames such as `len=3072/3149/3228/3456` (multiple frames **>3212**), `decrypt=4`, `mic=0/keymiss=0/icv=0`, `agg=1`, with no `rx parse reset`/`mic`/`icv` errors, confirming W1 RX can receive and hardware-decrypt >3212-byte A-MSDU. However, `mt7915e`/mac80211 default `max_rc_amsdu_len` is about 4095 bytes (the router's hardware rate-control path was not opened up to 7935), so in practice only about 3.4 KB is delivered; the W1 RX driver has no 3212-byte hard limit, the RX descriptor uses `rxd.RxLength`, and hardware HT/VHT advertises a 7991 limit; 7935-byte RX long frames still require follow-up testing with a peer that supports larger TX A-MSDU.
- **Firmware scan**: Current SW scan is stable; `MAC_SCAN_CMD` is not enabled; firmware scan only benefits scan time/power and has no direct benefit for sustained throughput after connection, so it remains low priority.
- **Shared-layer scatter/batch**: Large FUNC4 aggregates currently use direct streaming writes; the shared-layer `hi_scat_rw()` multi-aggregate submission has not been substituted (W1 firmware TX descriptors require strict page/sub-descriptor alignment, so direct rewriting is high risk); if implemented later, firmware/hardware-level regression must be added first.
- **RX skb pool/zero-copy (completed in `b7a861b`)**: Implements an RX skb data buffer pool and recycling using `page_pool` (order-2 page fragments) + `build_skb()`, falling back to `dev_alloc_skb()` if the pool is unavailable/allocation fails; `w1_health`'s `pool=hits/fallback` confirms pool hit rate. Measured on host AX210 VHT80 direct connection host→box RX: 512 MB TCP 49.0 s (87.6 Mbit/s, 0 retrans), 20 s UDP 132.2 Mbit/s (0 loss), `pool=596165/0`, `infl=0/free=224`, concurrent bidirectional TCP 52.1/166.6 Mbit/s, no parse/page_pool/refcnt warnings, no memory leak; throughput is consistent with the old path (RX direction is limited by host AP transmit capability), single-round UDP RX total busy CPU across 4 cores about 28.7%→23.1%. "Construct skb directly from host RX FIFO" is still not implemented: the host FIFO is circularly reused and overwrites consumed regions, while `build_skb()` requires putting `skb_shared_info` at the end of the frame, so wrapping directly would corrupt adjacent frames; changing to per-frame independent SDIO reads or slots would significantly increase SDIO transaction overhead and amplify wrap handling complexity. Therefore, one copy from FIFO to pooled skb is retained; zero-copy is only achieved by directly reusing `page_pool` page fragments when building the skb (no secondary page→skb copy). Order-2 fragments (about 8.4 KiB < 16 KiB) already cover 7935-byte A-MSDU; end-to-end 7935 RX is still constrained by the peer's TX A-MSDU limit (see the item above). Note: the earlier direct host AX210 AP host→box result of 87.6 Mbit/s was also constrained by W1 advertising only 8 KiB A-MPDU; after `d521148` raised it to 64 KiB, SOTUX-AP downlink host→box TCP reached ~187 Mbit/s (see the Section 8 table); the direct host AP was not re-measured after this change.
