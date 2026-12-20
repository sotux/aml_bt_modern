# W1 SDIO Multi-Protocol Bus and Concurrency/Throughput Optimization Plan

> Reference design: [Silicon Labs linux-sdio-driver](https://github.com/SiliconLabs/linux-sdio-driver) (the Linux SDIO driver for RS9116 Wi-Fi/Bluetooth/15.4 combo devices)  
> Scope: `wifi/w1/vmac/w1_sdio/` (`aml_sdio.ko`), `wifi/w1/mac80211/` (`aml_w1_mac80211.ko`), and `transport/sdio/aml_bt_sdio.c`  
> Goal: reduce W1 SDIO hot-path transaction and locking overhead while making the shared SDIO bus and FUNC5 address-window arbitration between Wi-Fi and BT explicit, without changing hardware register semantics or existing stability fixes.

## 1. Key Design Points from the Reference Driver

The Silicon Labs `linux-sdio-driver` has several design patterns worth adopting (design patterns only; its MSLA-licensed code is not copied):

1. **Separate bus abstraction, common control layer, and OS glue**: `sli_hal_mcu_sdio.c`/`sli_sdio.h` provide the SDIO HAL and host-interface ops; `sli_net_device.c`/`sli_linux_data.c` hold the common NIC/queues; `sli_linux*.c` wrap Linux threads, events, locks and netdevice.
2. **IRQ bottom half only schedules; the worker drains in a loop**: the SDIO IRQ callback just records context and calls `queue_work()`; `sli_interrupt_handler()` on a single-threaded workqueue loops over interrupt status, handling `DATA_PENDING`, `BUFFER_FULL`, and `BUFFER_FREE` until no pending interrupt remains.
3. **Hold the host claim across multiple SDIO transactions**: `claim_device()`/`release_device()` acquire `sdio_claim_host()` once; `irq_registered == current` acts as an owner sentinel so nested register/data accesses by the same owner skip repeated claim/release while other threads still block on the host claim.
4. **Common command serialization and flow control**: `int_check_sem` serializes TX thread, interrupt worker and netlink control commands on the bus; TX checks device buffer state before writing, and RX reads only the pending block count reported by the device instead of always reading a full status buffer.
5. **Decouple TX/RX processing from the protocol stack**: TX runs in a dedicated thread/workqueue that dequeues and writes packets; hard-IRQ/softirq context does not run heavy stack processing.

## 2. Current aml_bt_modern State and Gaps

Existing strengths:

- W1 Bluetooth HCI runs over UART; SDIO function5 is only used for sideband/PMU/AON access.
- W1 Wi-Fi already has mac80211 TXQ, A-MPDU/A-MSDU, RX `page_pool` + `build_skb`, batch RX delivery, 64 KiB A-MPDU advertisement, and the shared-layer PMU status cache.
- The BT side already has `struct aml_bt_dev` transport callbacks and independent SDIO/UART/USB transport modules.

Remaining optimization/hardening opportunities:

1. **Repeated claim/locks on the W1 Wi-Fi IRQ hot path**: the IRQ thread currently calls status read, RX FUNC6 read, and interrupt-clear write separately; every call goes through the shared-layer `power_lock`, `wifi_bt_sdio_mutex`, and `sdio_claim_host()`. With 64 KiB A-MPDU there are still about 1.27k IRQ/s; similarly, each TX-completion IRQ reads the entire 1 KiB `tx_complete_status` instead of only newly completed entries.
2. **IRQ drain policy**: each wakeup currently handles one status snapshot. Under load, the Silicon Labs looping-drain model can be adopted with a bounded budget to merge subsequently arrived RX batches and reduce wakeups/interrupt toggling.
3. **No cross-driver atomicity for the shared FUNC5 address window**: Wi-Fi `aml_sdio`'s `bt_hi_read_word/write_word` sets `RG_SDIO_IF_MISC_CTRL` and `RG_SCFG_FUNC5_BADDR_A` in multiple separate SDIO transactions, while BT `aml_bt_sdio`'s `map_and_read/write` also programs this window. Each side has its own lock/claim, but the “set base + access func5” sequence is not atomic, and the BT side pays two host claims per access; under concurrent PMU/AON access there is a theoretical window-corruption race.
4. **Shared-layer lock granularity**: every bottom transfer reacquires the power lock, BT/Wi-Fi mutex, and host claim; adjacent register/data accesses can be grouped into one bus-owner scope without placing protocol-stack processing inside the critical section.

## 3. Implementation Plan and Acceptance Criteria

Each step is committed and pushed only after an on-box stability regression (bidirectional iperf3 TCP/UDP, ping, `w1_health`, no parse reset/oops/panic in dmesg).

| Step | Content | Acceptance / Expected Result |
|---|---|---|
| Step 1 | **W1 shared SDIO bus-owner scope + batched IRQ transaction**: add `hi_bus_claim()/hi_bus_release()` in the shared layer with a `current` owner sentinel so nested accesses by the same task skip repeated locks/claims; split RX “copy ring to host FIFO” from “parse and deliver to stack”, and split TX-completion “read status” from “report completion”; the IRQ thread performs status read + RX copy + TX status read + interrupt clear inside one bus scope, then parses/reports after release. | Shared-layer host claims per RX IRQ drop from 3+ to 1; 30 s host→box and box→host TCP stay stable or improve, IRQ/CPU overhead drops, no new warnings. |
| Step 2 | **Selective W1 TX-completion read**: read the 8-byte header (`txdoneframecounter`/`txpagecounter`) first, then read only newly completed `tx_status[]` entries (handling ring wrap) instead of the full 1 KiB every time. | SDIO read volume per TX-completion IRQ drops significantly; box→host TCP/UDP and concurrent bidirectional traffic stay stable; `w1_health` shows no stuck `infl` or missed completions. |
| Step 3 | **Bounded W1 IRQ drain loop**: add a bounded loop in the IRQ thread (e.g., budget of 4 batches) to re-check status and process newly arrived RX batches in the same wakeup without monopolizing the RT thread indefinitely. | Interrupt count/wakeups drop or throughput improves under load; no continuous polling when idle; configurable/reversible. |
| Step 4 | **Wi-Fi/BT shared FUNC5 window arbitration**: in `aml_sdio`, merge the MISC_CTRL check, BADDR_A write, and func5 access in `bt_hi_read/write_word` into one `sdio_claim_host()` + shared-lock scope; in `aml_bt_sdio`, perform base-register setup and func5/register access under one host claim in `map_and_read/write`, `mem_read/write`, and `setup_map` using assumed-claimed transfer helpers. | Eliminates cross-driver interleaving of the FUNC5 base window; repeated probe/PMU access concurrent with Wi-Fi iperf causes no errors; Wi-Fi and BT functions remain normal. |
| Step 5 | Sync Chinese/English API/implementation/performance docs, update CoreELEC `package.mk` version/SHA, build the new image and update the box, clean test files. | After flashing, module version/iperf3 results match expectations, and the fix survives reboot. |

## 4. Risks and Rollback

- The owner sentinel lets only the **current task** skip repeated claims; other tasks still take the full locks and `sdio_claim_host()` to serialize bus access.
- All batch operations have a finite budget; no protocol-stack parsing or unbounded loops run in the interrupt thread.
- Every step keeps the previous commit as a rollback point; if throughput regresses or stability issues appear, revert that step while keeping earlier verified state.

## 5. Implementation Log

| Step | Status | Measured Result |
|---|---|---|
| Step 1 | Done | Box associates normally; 20 s host→box TCP 199 Mbits/s, 8 s box→host TCP 224 Mbits/s; 15 s concurrent bidirectional 157/94 Mbits/s, 120 pings with no loss; during 20 s host→box, `aml_w1` IRQ ~1.22k/s and GIC SDIO IRQ dropped from ~11.2k/s baseline to ~5.06k/s; shared-layer host claims per RX IRQ reduced from 3+ to 1; no new dmesg warnings/parse reset/oops. |
| Step 2 | Done | `w1_tx_complete_fetch()` first reads the 8-byte status header and then reads only the newly completed `tx_status[]` entries based on the `txdoneframecounter` delta (splitting the read on ring wrap, at most 128 entries); `w1_tx_resume_sync()` now also reads only the header. A single-completion IRQ reads 8+4=12 bytes instead of the previous 520 bytes. 15 s box→host TCP 213–216 Mbits/s (Step 1 same-condition 217–219 Mbits/s, within run-to-run variance), 20 s host→box TCP 197–199 Mbits/s, 12 s concurrent bidirectional 155/92 Mbits/s; `w1_health` shows `infl` returning to zero with no stuck/missed completions, and no parse reset/oops/panic in dmesg. |
| Step 3 | Not adopted (reverted) | Testing confirmed that `RG_WIFI_IF_FW2HST_CLR` must be written after every `RG_WIFI_IF_HOST_IRQ_ST` read to re-enable the host IRQ; skipping the clear on an empty status caused beacon loss / interrupt stall. After fixing that, 15–20 s Wi-Fi TCP comparisons showed that at the same 155–156 Mbits/s throughput, `aml_w1` IRQs dropped from ~1.5k/s to ~1.1k/s, but underlying GIC SDIO IRQs rose from ~7.0k/s to ~8.0k/s, with total IRQs and `irq/39`+`irq/68` CPU ticks about 2% higher and no stable throughput gain. The step was reverted per plan, keeping Step 2. |
| Step 4 | Done | Wi-Fi-side `aml_w1_bt_hi_read_word/write_word`, `w1_dpd_memory_download()`, and the SDIO calibration sweep are now wrapped in one bus-owner scope. On the BT side, `map_and_read/write`, `mem_read/write`, `setup_map`, and `download_block` now program the base register and perform the func5/target access under one `sdio_claim_host()`, using locked helpers internally; the card-wide `sdio_claim_host()` serializes the two drivers. Concurrency validation: 4347–5555 BT `bt_logctrl` window read/write loops concurrent with Wi-Fi iperf with 0 errors; 15 s host→box 200 Mbits/s and 8 s box→host 225 Mbits/s; 3618 BT window loops during a Wi-Fi disconnect/reconnect that triggered DPD FUNC5 download with 0 errors and successful reconnect; BT HCI `hci0` healthy, no new parse reset/oops/panic in dmesg. |
| Step 5 | Done | Chinese/English `API.md`, `LEGACY_TRANSPORT_SDIO.md`, `IMPLEMENTATION.md`, and `CAPABILITY_MATRIX.md` are synchronized with the source. The `aml_bt_modern` revision is `eca4a82d42b2aed64025e160a84a750484ae4675`; CoreELEC `package.mk` now uses that `PKG_VERSION` and `PKG_SHA256=26f0ebd90174946a807e670c0c7772d3f21fa702619182d6b2afe46fc6acf4a5` (CoreELEC commit `2b275256bd`). Built image/update `20261220183706` and updated the Tanix X4 via the update tar; after reboot the version, Wi-Fi association, and BT HCI are normal. Post-update Wi-Fi: 10 s host→box 201 Mbits/s, 6 s box→host 220 Mbits/s, with 3065 concurrent BT FUNC5 window loops and 0 errors. The box keeps only `/storage/iperf3`; test files were cleaned. |
