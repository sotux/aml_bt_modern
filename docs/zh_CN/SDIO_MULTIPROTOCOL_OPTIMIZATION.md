# W1 SDIO 多协议总线与并发/吞吐优化方案

> 参考设计：[Silicon Labs linux-sdio-driver](https://github.com/SiliconLabs/linux-sdio-driver)（RS9116 等 Wi-Fi/蓝牙/15.4 组合芯片的 Linux SDIO 驱动）  
> 适用范围：`wifi/w1/vmac/w1_sdio/`（`aml_sdio.ko`）、`wifi/w1/mac80211/`（`aml_w1_mac80211.ko`）、`transport/sdio/aml_bt_sdio.c`  
> 目标：在不改变硬件寄存器语义和既有稳定性修复的前提下，降低 W1 SDIO 热路径事务/锁开销，并明确 Wi-Fi 与 BT 共用同一 SDIO 总线时的映射窗口/仲裁边界。

## 1. 参考驱动设计要点

Silicon Labs `linux-sdio-driver` 的分层和总线处理有以下可借鉴点（只借鉴设计模式，不复制其受 MSLA 约束的代码）：

1. **总线抽象、公共控制层与 OS 胶水分离**：`sli_hal_mcu_sdio.c`/`sli_sdio.h` 提供 SDIO HAL 与 host interface ops；`sli_net_device.c`/`sli_linux_data.c` 负责公共 NIC/队列；`sli_linux*.c` 封装 Linux 线程、事件、锁和 netdevice。
2. **中断底部只做调度，工作队列循环排空**：SDIO IRQ 回调只设置上下文并 `queue_work()`；单线程 workqueue 中的 `sli_interrupt_handler()` 循环读取中断状态，处理 `DATA_PENDING`/`BUFFER_FULL`/`BUFFER_FREE` 等，直到无待处理中断再返回。
3. **持锁跨多个 SDIO 事务**：`claim_device()`/`release_device()` 一次性持有 `sdio_claim_host()`；`irq_registered == current` 作为属主哨兵，使同一持有者在嵌套的寄存器/数据访问中不再重复 claim/release，而其他线程仍会阻塞在 host claim 上。
4. **公共命令互斥与流控**：`int_check_sem` 串行化发送线程、中断 worker 和 netlink 控制命令对总线的使用；TX 前检查设备 buffer 状态，RX 按设备返回的待处理块数读取，而不是每次读取整个状态缓冲。
5. **TX/RX 处理与协议栈解耦**：TX 由独立线程/工作队列从队列取包并写入设备，硬中断/软中断侧不做重协议栈处理。

## 2. aml_bt_modern 现状与本方案差距

已具备的良好基础：

- W1 蓝牙 HCI 走 UART，SDIO function5 只做侧带/PMU/AON；
- W1 Wi-Fi 已有 mac80211 TXQ、A-MPDU/A-MSDU、RX `page_pool`+`build_skb`、RX 批量提交、64 KiB A-MPDU 通告、共享层 PMU 状态缓存；
- BT 侧已有 `struct aml_bt_dev` 传输回调和独立 SDIO/UART/USB 传输模块。

仍可优化/需要加固的点：

1. **W1 Wi-Fi IRQ 热路径重复 claim/lock**：每个 IRQ 线程目前分别调用状态读、RX FUNC6 读、清中断写；每次调用都重新经过共享层 `power_lock`、`wifi_bt_sdio_mutex` 和 `sdio_claim_host()`。在 64 KiB A-MPDU 下仍有约 1.27k IRQ/s；同样，TX completion IRQ 每次读取完整 1 KiB `tx_complete_status`，而非仅读取新增完成项。
2. **IRQ 排空策略**：当前每次线程唤醒只处理一次状态快照；高负载下可参考 Silicon Labs 的循环排空思路，在有限预算内合并后续到达的 RX 批次，减少线程唤醒和中断翻转。
3. **Wi-Fi 与 BT 共用 FUNC5 地址窗口缺少跨驱动原子性**：Wi-Fi `aml_sdio` 的 `bt_hi_read_word/write_word` 每次分多次 SDIO 事务设置 `RG_SDIO_IF_MISC_CTRL` 和 `RG_SCFG_FUNC5_BADDR_A`，BT `aml_bt_sdio` 的 `map_and_read/write` 也单独设置该窗口。两边各自持锁/claim，但“设置基址 + 访问 func5”不是原子序列，且 BT 侧每次还要两次 host claim；理论上高并发 PMU/AON 访问时存在窗口串扰风险。
4. **共享层锁粒度**：共享层每次底层传输都重新获取电源锁、BT/Wi-Fi 互斥锁和 host claim；多个相邻寄存器/数据访问可合并为一次总线属主作用域（不把协议栈处理放进临界区）。

## 3. 实施计划与验收标准

每一步独立提交前都在 W1 机顶盒上做稳定性回归（iperf3 双向 TCP/UDP、ping、`w1_health`、dmesg 无 parse reset/oops/panic），通过后 commit+push。

| 步骤 | 内容 | 验收/预期 |
|---|---|---|
| Step 1 | **W1 共享 SDIO 总线属主作用域 + IRQ 批量事务**：在共享层增加 `hi_bus_claim()/hi_bus_release()`，用 `current` 属主哨兵允许同任务嵌套访问跳过重复锁/claim；拆分 RX“拷贝到 host FIFO”与“协议栈解析交付”、拆分 TX completion“读取状态”与“完成上报”；IRQ 线程在同一个总线作用域内完成状态读 + RX 拷贝 + TX status 读取 + 清中断，释放后再做解析/上报。 | 每个 RX IRQ 的共享层 host claim 从 3 次以上降为 1 次；主机→盒子/盒子→主机 30 s TCP 稳定不退化，IRQ/CPU 开销下降；无新告警。 |
| Step 2 | **W1 TX completion 选择性读取**：先读 8 字节头（`txdoneframecounter`/`txpagecounter`），按待完成数量只读 `tx_status[]` 中新增加项（处理环形回绕），替代每次 1 KiB 全量读取。 | TX 完成 IRQ 的 SDIO 读数据量显著降低；盒子→主机 TCP/UDP 与并发双向稳定；`w1_health` 无 infl 卡死/漏报。 |
| Step 3 | **W1 IRQ 有限预算排空**：在 IRQ 线程中增加有界循环（例如预算 4 批），在一次唤醒内复查状态并继续处理新到达的 RX 批次，避免无限占用 RT 线程。 | 高负载下 IRQ 次数/唤醒下降或吞吐提升；空闲时无额外持续轮询；可配置/可回退。 |
| Step 4 | **Wi-Fi/BT 共享 FUNC5 窗口仲裁**：`aml_sdio` 的 `bt_hi_read/write_word` 将 MISC_CTRL 检查、BADDR_A 写入和 func5 访问合并到一次 `sdio_claim_host()` + 共享锁作用域；`aml_bt_sdio` 的 `map_and_read/write`、`mem_read/write`、`setup_map` 同样在单次 host claim 内完成基址设置与 func5/寄存器访问（内部使用已 claim 的无锁传输 helper）。 | 消除 FUNC5 基址窗口跨驱动穿插；BT Wi-Fi 共存下反复 probe/PMU 访问与 WiFi iperf 并发无错；Wi-Fi/BT 功能正常。 |
| Step 5 | 文档同步（中英文 API/实现/性能记录）、更新 CoreELEC `package.mk` 的版本/SHA、构建新镜像并更新机顶盒，清理测试文件。 | 镜像刷入后 `uname`/模块版本/iperf3 结果符合预期，重启后修复仍然生效。 |

## 4. 风险与回退

- 属主哨兵只允许**当前任务**跳过重复 claim；其他任务仍必须经过完整锁和 `sdio_claim_host()`，避免并发访问总线。
- 任何批量操作都设置有限预算，不在中断线程内做协议栈解析或长循环。
- 每个步骤保留前一提交作为回退点；若吞吐退化/出现稳定性问题，回退该步骤并保留已验证的中间状态。

## 5. 实施记录

| 步骤 | 状态 | 实测结果 |
|---|---|---|
| Step 1 | 已完成 | 机顶盒 Associate 正常；20 s 主机→盒子 TCP 199 Mbits/s，8 s 盒子→主机 TCP 224 Mbits/s；15 s 并发双向 157/94 Mbits/s、ping 120 包无丢失；20 s 主机→盒子期间 `aml_w1` IRQ 约 1.22k/s，GIC SDIO IRQ 从基线约 11.2k/s 降至约 5.06k/s，RX IRQ 共享层 host claim 由 3 次以上合并为 1 次；dmesg 无新增告警/parse reset/oops。 |
| Step 2 | 已完成 | `w1_tx_complete_fetch()` 先读 8 字节状态头，再按 `txdoneframecounter` 增量只读取新增 `tx_status[]` 项（含环形回绕拆分读取，最多 128 项），`w1_tx_resume_sync()` 也改为只读头；单完成项 IRQ 的读取量由旧版 520 字节降为 8+4=12 字节。15 s 盒子→主机 TCP 213~216 Mbits/s（Step 1 同条件 217~219 Mbits/s，处于波动范围内），20 s 主机→盒子 TCP 197~199 Mbits/s，12 s 并发双向 155/92 Mbits/s；`w1_health` 显示 `infl` 正常回零、无卡死/漏报，dmesg 无 parse reset/oops/panic。 |
| Step 3 | 未采用（已回退） | 实测确认 `RG_WIFI_IF_FW2HST_CLR` 必须在每次 `RG_WIFI_IF_HOST_IRQ_ST` 读取后写入以重新使能 host IRQ；跳过空状态的 clear 会导致 beacon loss / 中断停摆。修正后对比 15~20 s WiFi TCP：相同吞吐 155~156 Mbits/s 时 `aml_w1` IRQ 从约 1.5k/s 降至约 1.1k/s，但底层 GIC SDIO IRQ 从约 7.0k/s 增至约 8.0k/s，总 IRQ 与 `irq/39`+`irq/68` CPU tick 约增 2%，无稳定吞吐收益；按计划回退该步，保留 Step 2 状态。 |
| Step 4 | 已完成 | Wi-Fi 侧 `aml_w1_bt_hi_read_word/write_word`、`w1_dpd_memory_download()` 及 SDIO 校准扫描均纳入一次总线属主作用域；BT 侧 `map_and_read/write`、`mem_read/write`、`setup_map`、`download_block` 改为在单次 `sdio_claim_host()` 内完成基址寄存器写入与 func5/目标函数访问，内部使用无锁 helper，跨驱动由卡级 `sdio_claim_host()` 串行化。并发验证：Wi-Fi iperf 期间 BT `bt_logctrl` 窗口读写循环 4347~5555 次，0 次错误；Wi-Fi 15 s 主机→盒子 200 Mbits/s、8 s 盒子→主机 225 Mbits/s；BT 窗口压力下 Wi-Fi 断开重连触发 DPD FUNC5 下载 3618 次循环 0 错误，重连成功；BT HCI `hci0` 正常，dmesg 无新增 parse reset/oops/panic。 |
| Step 5 | 已完成 | 中英文 `API.md`/`LEGACY_TRANSPORT_SDIO.md`/`IMPLEMENTATION.md`/`CAPABILITY_MATRIX.md` 已与源码同步；`aml_bt_modern` 版本提交 `eca4a82d42b2aed64025e160a84a750484ae4675`，CoreELEC `package.mk` 更新该 `PKG_VERSION` 与对应 `PKG_SHA256=26f0ebd90174946a807e670c0c7772d3f21fa702619182d6b2afe46fc6acf4a5`（CoreELEC 提交 `2b275256bd`）；构建新镜像/更新包 `20261220183706` 并通过 tar 更新 Tanix X4 机顶盒，重启后版本、WiFi 关联、BT HCI 均正常；更新后 WiFi 10 s 主机→盒子 201 Mbits/s、6 s 盒子→主机 220 Mbits/s，并发 BT FUNC5 窗口循环 3065 次 0 错误；机顶盒仅保留 `/storage/iperf3`，测试文件已清理。 |
