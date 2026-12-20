# AML Bluetooth Driver - API Reference (Verified Against Actual Source Code)

> This document is revised based on the public declarations and actual `EXPORT_SYMBOL_GPL` in `core/*.h`, `platform/*.h`, `firmware/*.h`, `transport/uart/*.h`, `transport/sdio/*.h`, `transport/usb/*.c`, `transport/pci/*.c` (2026-12-20).
> Transport-layer private implementations (`transport/usb`, `transport/sdio`, `transport/pci`) are all `static` functions except for the exported symbols listed in this document; each transport layer hooks into the core layer via the callback fields of `struct aml_bt_dev` or its internal startup flow (see Section 9).

---

## 1. Core Device API (`core/aml_bt.h`, `core/aml_bt_core.c`)

```c
/* Device allocation/free */
int aml_bt_alloc_dev(struct device *pdev, enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev);
void aml_bt_free_dev(struct aml_bt_dev *dev);

/* HCI registration */
int aml_bt_register_device(struct aml_bt_dev *dev);
int aml_bt_unregister_device(struct aml_bt_dev *dev);

/* HCI callbacks */
int aml_bt_open(struct hci_dev *hdev);
int aml_bt_close(struct hci_dev *hdev);
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb);
int aml_bt_setup(struct hci_dev *hdev);
int aml_bt_shutdown(struct hci_dev *hdev);
int aml_bt_flush(struct hci_dev *hdev);

/* Device reset / config / firmware */
int aml_bt_dev_reset(struct aml_bt_dev *dev);
int aml_bt_load_config(struct aml_bt_dev *dev);
int aml_bt_load_firmware(struct aml_bt_dev *dev);       /* request_firmware cache only, no HW flashing */
void aml_bt_release_firmware(struct aml_bt_dev *dev);

/* Coexistence / sysfs / wake keys */
int aml_bt_coex_init(struct aml_bt_dev *dev);
void aml_bt_coex_cleanup(struct aml_bt_dev *dev);
int aml_bt_coex_rx_15p4(struct aml_bt_dev *dev, const u8 *packet, u32 len);
int aml_bt_sysfs_register(struct aml_bt_dev *dev);

/* Interrupt */
irqreturn_t aml_bt_irq_handler(int irq, void *data);

/* Power */
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
```

Notes:
- `aml_bt_alloc_dev()` allocates `aml_bt_dev` and `hci_dev`, initializes locks/queues/workqueue/debugfs/PM/command queue and default configuration, and **does not set HCI callbacks or `hdev->bus`**; `transport` and transport callbacks are filled in by the transport layer.
- `aml_bt_register_device()` sets `hdev->bus` (USB→`HCI_USB`, SDIO→`HCI_SDIO`, UART→`HCI_UART`, PCIE→`HCI_VIRTUAL`) and the `open/close/send/setup/shutdown/flush/set_diag/set_bdaddr` callbacks; initializes input/wakeup IRQ only when `dev->read_reg` exists; then calls `hci_register_dev()`, `aml_bt_sysfs_register()`, `aml_bt_coex_init()` and adds the device to the global list.
- `aml_bt_open()` sets `AML_BT_FLAG_RUNNING`, calls `aml_bt_load_config()`, executes `dev->open()`, and then `aml_bt_dev_reset()`.
- `aml_bt_send()` only performs packet type accounting/validation (CMD/ACL/SCO/0x10/0xff) and calls `dev->send(dev, skb)`; it does not directly access hardware.
- `aml_bt_dev_reset()` clears RX/TX queues, resets statistics and optionally toggles `reset_gpio`; it **does not reload or flash firmware** (firmware download/startup is performed by the transport layer `open`/UART path).
- `aml_bt_load_firmware()` is a helper function: it caches the image in `dev->fw` via `request_firmware()` and currently has no callers in-tree; release it with `aml_bt_release_firmware()`.
- `aml_bt_load_config()` reads `aml/aml_bt.conf` (when present) and parses keys `BtChip`, `BtPowerOn`, `BtRecovery`, `BtSink`, `BtAntenna`, `FirmwareMode`, `ChangePinMux`, `BrDigitGain`, `EdrDigitGain`, `Btfwlog`, `Btfactory`, `Btsystem`, `CanSwitchSBT`, `BtIsolation`, `Manfcnt`, `APCF_config_manf_data`, `ManfData`, `W1UManfData`, etc.; if the file does not exist it returns 0 and keeps default values.
- `aml_bt_unregister_device()` only removes the device from the global list and calls `hci_unregister_dev()`; resources such as the input device, wakeup IRQ, sysfs, debug entries and workqueue are uniformly cleaned up by `aml_bt_free_dev()` (the transport layer should be stopped/unregistered first).

### 1.1 Enumerations and Core Structures

```c
enum aml_bt_platform {
    AML_BT_W1 = 0x01,
    AML_BT_W1U = 0x02,
    AML_BT_W2 = 0x03,
    AML_BT_W2L = 0x04,
};

enum aml_bt_transport {
    AML_BT_USB = 0,
    AML_BT_SDIO = 1,
    AML_BT_UART = 2,
    AML_BT_PCIE = 3,
};
```

Actual members of `struct aml_bt_dev` (excerpt):

```c
struct aml_bt_dev {
    struct hci_dev *hdev;
    struct device *dev;
    struct list_head list;
    enum aml_bt_platform platform;
    enum aml_bt_transport transport;

    /* Resources */
    void __iomem *base;
    int irq;
    struct resource *mem_res;
    struct clk *clk_core, *clk_peri;
    struct reset_control *reset;
    struct regulator *vddio;
    struct gpio_desc *reset_gpio, *enable_gpio, *btwakeup_gpio, *hostwake_gpio;
    int wake_irq;
    bool wake_irq_requested;
    bool wake_work_initialized;
    struct input_dev *input_dev;
    bool input_registered;
    struct wakeup_source *wakeup_source;
    struct work_struct wake_work;

    /* State/queues */
    unsigned long flags;                 /* AML_BT_FLAG_RUNNING/RESET/TX_FLOW/RX_FLOW */
    spinlock_t lock;
    struct workqueue_struct *workqueue;
    struct work_struct rx_work, tx_work;
    struct delayed_work fw_load_work;
    struct sk_buff_head rx_queue, tx_queue;
    struct list_head acl_channels;
    spinlock_t acl_channels_lock;
    struct { u32 tx_pkts, rx_pkts, tx_errors, rx_errors, interrupts; } stats;

    /* Configuration/firmware/debug */
    struct aml_bt_config config;
    const struct firmware *fw;
    char fw_name[256];
    struct dentry *debugfs_dir;
    int debug_level;

    /* HCI command queue and PM */
    struct aml_bt_cmd_queue *cmd_queue;
    struct completion cmd_complete;
    int cmd_result;
    void *pm_data;

    /* Transport private data and callbacks */
    void *priv;
    void *coex;
    int (*open)(struct aml_bt_dev *dev);
    int (*close)(struct aml_bt_dev *dev);
    int (*send)(struct aml_bt_dev *dev, struct sk_buff *skb);
    int (*read_reg)(struct aml_bt_dev *dev, u32 addr, u32 *val);
    int (*write_reg)(struct aml_bt_dev *dev, u32 addr, u32 val);
    int (*read_mem)(struct aml_bt_dev *dev, u32 addr, u8 *buf, u32 len);
    int (*write_mem)(struct aml_bt_dev *dev, u32 addr, const u8 *buf, u32 len);
    int (*transport_suspend)(struct aml_bt_dev *dev);
    int (*transport_resume)(struct aml_bt_dev *dev);
    int (*send_15p4)(struct aml_bt_dev *dev, struct sk_buff *skb);
    int (*uart_prepare)(struct aml_bt_dev *dev);
};
```

`struct aml_bt_config` fields: `chip_type`, `power_on`, `recovery`, `bt_sink`, `antenna`, `firmware_mode`, `pin_mux`, `br_digit_gain`, `edr_digit_gain`, `fwlog`, `factory`, `system`, `can_switch_sbt`, `isolation`, `manf_cnt` (legacy config `Manfcnt` mask), `w1u_manf_rows`, `apcf_manf_len`, `manf_data_len`, `mac[6]`, `rc_list[8][6]`, `rc_count`, `coex_state`, `apcf_manf_data[256]`, `manf_data[48]`, `w1u_manf_data[16][16]`.

Default HCI buffer limits:
```c
#define AML_BT_MAX_HCI_CMD   260
#define AML_BT_MAX_HCI_EVENT 260
#define AML_BT_MAX_ACL_RX    1021
#define AML_BT_MAX_ACL_TX    1021
#define AML_BT_MAX_SCO_RX    64
#define AML_BT_MAX_SCO_TX    64
```

---

## 2. HCI Command Queue API (`core/aml_bt_hci.h`, `core/aml_bt_hci.c`)

```c
int aml_bt_cmd_queue_init(struct aml_bt_dev *dev);
void aml_bt_cmd_queue_cleanup(struct aml_bt_dev *dev);

int aml_bt_cmd_send(struct aml_bt_dev *dev, struct sk_buff *skb, u8 flags);
int aml_bt_cmd_send_sync(struct aml_bt_dev *dev, struct sk_buff *skb,
                         unsigned int timeout_ms);
int aml_bt_cmd_process_event(struct aml_bt_dev *dev, u8 event_code,
                             struct sk_buff *skb);
int aml_bt_cmd_get_status(struct aml_bt_dev *dev, u16 *pending, u16 *active);
int aml_bt_cmd_timeout_check(struct aml_bt_dev *dev);
int aml_bt_cmd_cancel(struct aml_bt_dev *dev, u16 opcode);
void aml_bt_cmd_cancel_all(struct aml_bt_dev *dev);
int aml_bt_cmd_get_stats(struct aml_bt_dev *dev, u32 *sent,
                         u32 *completed, u32 *errors);
```

- `struct aml_bt_cmd_queue`: `lock`, `pending`/`active` lists, `timeout_timer`, `max_commands`, `num_pending`, `total_sent/total_completed/total_errors`.
- `struct aml_bt_cmd_entry`: `list`, `hdr`, `skb`, `opcode`, `flags`, `deadline`, `retries`, `max_retries`.
- `flags`: `AML_BT_CMD_FLAG_URGENT (BIT0)`, `AML_BT_CMD_FLAG_NO_RETRY (BIT1)`, `AML_BT_CMD_FLAG_SYNC (BIT2)`.
- Timeout: `AML_BT_CMD_TIMEOUT_MS = 3000`, `AML_BT_CMD_TIMEOUT_JIFFIES = msecs_to_jiffies(AML_BT_CMD_TIMEOUT_MS)`; maximum concurrency `AML_BT_MAX_COMMANDS = 10`; default retry limit `3` (`0` when `NO_RETRY`).
- `aml_bt_cmd_process_event()` only recognizes `HCI_EV_CMD_COMPLETE (0x0e)` and matches `active` commands by `opcode`; other events return `-ENOTSUPP`, and unmatched commands return `-ENOENT`. `aml_bt_cmd_send()` queues into `pending` when there is already an active command; `aml_bt_cmd_timeout_check()` can manually trigger timeout handling.

---

## 3. Data Channel API (`core/aml_bt_data.h`, `core/aml_bt_data.c`)

```c
int aml_bt_data_chan_add(struct aml_bt_dev *dev, u16 handle,
                         u16 tx_mtu, u16 rx_mtu);
int aml_bt_data_chan_remove(struct aml_bt_dev *dev, u16 handle);

int aml_bt_data_send_acl(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_recv_acl(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_send_sco(struct aml_bt_dev *dev, struct sk_buff *skb);
int aml_bt_data_recv_sco(struct aml_bt_dev *dev, struct sk_buff *skb);

int aml_bt_data_get_chan_stats(struct aml_bt_dev *dev, u16 handle,
                               u32 *tx_pkts, u32 *rx_pkts,
                               u32 *tx_bytes, u32 *rx_bytes);
int aml_bt_data_clear_stats(struct aml_bt_dev *dev, u16 handle);
void aml_bt_data_cleanup(struct aml_bt_dev *dev);
```

Data structures: `struct aml_bt_acl_chan` (list, handle, tx_mtu, rx_mtu, lock, stats), `struct aml_bt_sco_chan` (handle, air_coding, frame_size, lock, stats); packet types `enum aml_bt_data_type` (`AML_BT_DATA_ACL/SCO/LE`); audio coding `AML_BT_AUDIO_ULAW/ALAW/LINEAR`.

- `aml_bt_data_chan_add()`: when `tx_mtu`/`rx_mtu` is 0, uses `AML_BT_MAX_ACL_TX` (1021)/`AML_BT_MAX_ACL_RX` (1021) respectively.
- `aml_bt_data_send_acl()`/`send_sco()` validate the HCI header and then call `dev->send()`; when there is no transport callback, frees the skb and returns `-ENODEV`.
- `aml_bt_data_recv_acl()`/`recv_sco()` update ACL channel statistics (ACL only) and then pass the frame up to the HCI core via `hci_recv_frame()`, with no extra reassembly; `get_chan_stats()` returns `-ENOENT` when the channel is not found; `clear_stats()` clears all channels when handle=0; `cleanup()` removes all channels from the list (objects are devm-managed).

---

## 4. Device Tree / Wake Key / Input API (`core/aml_bt_dt.h`, `core/aml_bt_dt.c`, `core/aml_bt.h`)

```c
int aml_bt_parse_dt(struct device_node *node, struct aml_bt_dev *dev);
int aml_bt_get_platform_type(struct device_node *node);
int aml_bt_get_firmware_name(struct device_node *node, char *name, size_t size);
unsigned long aml_bt_get_clk_rate(struct device_node *node);
int aml_bt_get_irq(struct device_node *node, struct aml_bt_dev *dev);
struct gpio_desc *aml_bt_get_gpio(struct device *dev, const char *name);
struct clk *aml_bt_get_clk(struct device *dev, const char *name);
int aml_bt_init_wakeup_irq(struct aml_bt_dev *dev);
void aml_bt_cleanup_wakeup_irq(struct aml_bt_dev *dev);
int aml_bt_input_init(struct aml_bt_dev *dev);
void aml_bt_input_cleanup(struct aml_bt_dev *dev);
int aml_bt_sync_rc_list(struct aml_bt_dev *dev, bool clear);

extern const struct of_device_id aml_bt_of_match_table[];
```

- compatible: `aml,w1-bt` / `aml,w1u-bt` / `aml,w2-bt` / `aml,w2l-bt`, plus legacy strings `amlogic,aml-bt` / `amlogic, aml-bt` (mapped to W1).
- Property constants: `aml,platform`, `aml,firmware`, `aml,clk-rate`, `aml,power-domain`, `aml,features`, `aml,fw-version`; `aml,platform` supports `w1`/`w1u`/`w2`/`w2l`, unknown strings return `-EINVAL`; when absent, falls back to compatible, and if no match returns `-ENODEV`. `aml_bt_get_clk_rate()` returns 24 MHz by default.
- `aml_bt_parse_dt()` parses platform, IRQ (warns and uses 0 on failure), `core`/`peripheral` clocks, clock rate, `reset`/`enable`/`bt_en`/`btwakeup`/`hostwake` GPIOs and the DT firmware name; calls `aml_bt_init_wakeup_irq()` to initialize the `btwakeup` wakeup IRQ (`btwakeup` GPIO or legacy `aml_bt` node `btwakeup-gpios`, falling-edge triggered, work item executes `aml_bt_handle_wake_keys()` → `aml_bt_wakeup_irq()`) and `wakeup_source`.
- `aml_bt_input_init()` registers an input device named `input_btrcu`, reporting `KEY_POWER` and the Netflix key (468); `aml_bt_input_cleanup()` unregisters and frees the input device if registered.
- `aml_bt_sync_rc_list()` syncs `config.rc_list` (up to 8 entries, 6 bytes each) to transport-layer shared memory: W1 returns 0 directly, W1U SDIO uses `0xa163c0`, W1U USB uses `0x93bba0`, W2/W2L use `0x514940` (`AML_BT_RC_LIST_ADDR`); when `clear=true` it writes an all-zero list. It is also called after writing via the `aml_rclist` sysfs node.
- Both `core/aml_bt_dt.h` and `firmware/aml_bt_firmware.h` declare different interfaces named `aml_bt_get_firmware_name()`: the former reads the name from the DT `aml,firmware` property, while the latter returns the default firmware name based on `enum aml_bt_platform_type`; include the corresponding header for the module you are calling from.

---

## 5. Power Management API (`core/aml_bt_pm.h`, `core/aml_bt_pm.c`)

```c
enum aml_bt_power_state {
    AML_BT_POWER_OFF = 0,
    AML_BT_POWER_SLEEP = 1,
    AML_BT_POWER_ACTIVE = 2,
};

int aml_bt_pm_init(struct aml_bt_dev *dev);
void aml_bt_pm_cleanup(struct aml_bt_dev *dev);
int aml_bt_enter_sleep(struct aml_bt_dev *dev);
int aml_bt_exit_sleep(struct aml_bt_dev *dev);
int aml_bt_set_power_state(struct aml_bt_dev *dev,
                           enum aml_bt_power_state state);
enum aml_bt_power_state aml_bt_get_power_state(struct aml_bt_dev *dev);
int aml_bt_wakeup_irq(struct aml_bt_dev *dev);
int aml_bt_handle_wake_keys(struct aml_bt_dev *dev);
int aml_bt_suspend(struct device *dev);
int aml_bt_resume(struct device *dev);
int aml_bt_runtime_suspend(struct device *dev);
int aml_bt_runtime_resume(struct device *dev);
int aml_bt_pm_get_stats(struct aml_bt_dev *dev, u64 *sleep_ms,
                        u64 *active_ms, u32 *sleep_count);
extern const struct dev_pm_ops aml_bt_pm_ops;
```

- Constants: `AML_BT_PM_SLEEP_TIMEOUT=180000` (ms), `AML_BT_PM_WAKEUP_TIME=50` (ms); currently there is no automatic sleep timer (the timer handler is empty, and these two constants are not used for automatic transitions).
- The state machine transitions among `AML_BT_POWER_OFF/SLEEP/ACTIVE`: `aml_bt_enter_sleep()` calls `hci_suspend_dev()`, `dev->transport_suspend()`, and disables `enable_gpio` and clocks; entering sleep again returns `-EALREADY`. `aml_bt_exit_sleep()` restores clocks/GPIO, calls `dev->transport_resume()`, `hci_resume_dev()` and `aml_bt_handle_wake_keys()`; calling it in a non-sleep state returns `-EALREADY`.
- `aml_bt_handle_wake_keys()` reads bit5/bit6 of `0xf00044` (AON A17) via `dev->read_reg/write_reg`, clears the corresponding bits, and reports `KEY_POWER` / the Netflix key (468) through the input device; it returns safely when there is no register callback or no input device.
- `aml_bt_wakeup_irq()` calls `aml_bt_exit_sleep()` when in the sleep state, and otherwise returns 0.
- Real AON/PMU register access and the shared WiFi/BT power sequencing are performed by the transport layer (e.g. SDIO/shared `aml_sdio` ops); the PM layer itself only keeps state/statistics and orchestrates the callbacks above.

---

## 6. Platform Abstraction API (`platform/aml_bt_platform.h`, `platform/aml_bt_platform.c`)

```c
enum aml_bt_platform_type {
    AML_BT_PLATFORM_W1 = 1,
    AML_BT_PLATFORM_W2 = 2,
    AML_BT_PLATFORM_W2L = 3,
    AML_BT_PLATFORM_W1U = 4,
};

struct aml_bt_platform_config {
    enum aml_bt_platform_type type;
    void __iomem *reg_base;
    phys_addr_t reg_phys;
    unsigned int irq;
    u32 features;
    u32 fw_version;
};

int aml_bt_platform_detect_type(struct platform_device *pdev);
int aml_bt_platform_get_config(struct platform_device *pdev,
                               struct aml_bt_platform_config *cfg);
const char *aml_bt_platform_name(enum aml_bt_platform_type type);
```

- `aml_bt_platform_detect_type()`: returns `-ENODEV` if there is no `of_node`; first reads `aml,platform` (`w1`/`w1u`/`w2`/`w2l`); otherwise determines by `aml,hw-rev` (≥0x30 W2L, ≥0x20 W2, ≥0x10 W1), defaulting to W2.
- `aml_bt_platform_get_config()`: detects the platform type, reads the physical address of `IORESOURCE_MEM` but **does not ioremap** (`reg_base=NULL`; if an MMIO resource exists it prints a warning suggesting transport-layer register access), reads IRQ (warns and sets 0 when missing), `aml,features`, `aml,fw-version`.
- The header additionally declares `struct aml_bt_platform_ops`, `struct aml_bt_platform_device`, and the `AML_BT_FEAT_*`, `AML_BT_POWER_*`, `AML_BT_FLAG_*` constants; the active probe/transport paths only use the configuration helpers above, and the legacy MMIO model in the platform-private files is not involved in real hardware access.
- Note: the MMIO register model such as 0xc1000000 defined in the platform drivers `platform/aml_bt_w1/w2/w2l.c` is not the real BT PMU/AON address of the combo chip; real registers must be accessed via transport-layer commands; see Sections 3/5 of [ARCHITECTURE.md](./ARCHITECTURE.md).

---

## 7. Firmware Image API (`firmware/aml_bt_firmware.h`, `firmware/aml_bt_firmware.c`)

```c
const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type);
int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data, size_t size);
int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name);
```

- The current implementation validates against the real Amlogic raw header: W1/W2/W2L use an 8-byte header `[iccm_total, dccm_size]`; W1U uses a 12-byte header `[iccm_total, add_size, dccm_size]` (when `dccm_size == 0x0cc0006f` it is handled compatibly as an 8-byte header, with `dccm_size=add_size`, `add_size=0`); `iccm_total` includes ROM (W1/W1U/W2 `0x40000`, W2L `0x60000`). Validation requires `rom_size <= iccm_total <= rom_size + 1 MiB`, `dccm_size <= 1 MiB`, `add_size <= 256 KiB`, and `hdr_size + iccm_total + add_size + dccm_size <= size`. `aml_bt_load_firmware_image()` calls `request_firmware()`, validates, and releases it, without hardware download.
- `aml_bt_get_firmware_name()` returns `aml/w1_bt_fw_uart.bin`, `aml/w1u_bt_fw_uart.bin`, `aml/w2_bt_fw_uart.bin`, `aml/w2l_bt_15p4_fw_uart.bin`, and returns `NULL` for an unknown type; USB/PCIe/SDIO transport probes set the firmware name used by the corresponding transport (e.g. `w1u_bt_fw_usb.bin`, `w2_bt_fw_usb.bin`, `w2l_bt_15p4_fw_usb.bin`).
- The W1 WiFi firmware `firmware/w1_wifi_fw.bin` is loaded directly by `aml_w1_mac80211` via `request_firmware("aml/w1_wifi_fw.bin")` and is not part of this Bluetooth firmware validation API. See [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) for the detailed layout.

---

## 8. UART Transport Public API and SDIO Diagnostic Exports (`transport/uart/aml_bt_uart.h`, `transport/sdio/aml_bt_sdio.c`)

```c
int aml_bt_uart_start(struct aml_bt_dev *dev);
void aml_bt_uart_stop(void);
bool aml_bt_uart_ready(void);

int aml_bt_sdio_w1_read_efuse_mac(struct aml_bt_dev *dev, u8 mac[6]);
int aml_bt_sdio_w1_read_pmu(struct aml_bt_dev *dev, u32 regs[4]);
```

- `aml_bt_uart_start()` opens `ttyS1`, performs TCI firmware download, and registers the `HCI_UART` HCI device; if a transport is already running it returns `-EBUSY`. `aml_bt_uart_stop()` can be safely called when not started and is responsible for unregistering HCI, cancelling delayed work, closing the tty and releasing state. `aml_bt_uart_ready()` is true when the UART transport has been started.
- On the SDIO/PCIe side, the path starts UART from a delayed work item: W1 SDIO is `aml_bt_sdio_probe_w1` → `aml_bt_sdio_w1_start_work` (calls `aml_bt_uart_start()` after PMU power-up); W1U SDIO is `aml_bt_sdio_w1u_start_work` (downloads the ADD patch via `dev->uart_prepare` after updating the baud rate and before UART firmware download); W2/W2L SDIO is `aml_bt_sdio_uart_start_work`; W2 PCIe is `aml_bt_pcie_start_work`. The USB transport uses its own CBW/SRAM rings and does not go through the UART HCI startup.
- The current implementation defaults to device `ttyS1`, H4 protocol, TCI `0xfef0`-`0xfef3`, 115200 at startup then raises to 4M; selects `aml/w{1,1u,2,2l...}_bt_fw_uart.bin` by platform and parses the real raw header, supporting 0xFC22 wakeup/ManfData parameters. When `force_central=true` (default), it sets `hdev->link_mode |= HCI_LM_MASTER` and skips the extra `HCI_QUIRK_RESET_ON_CLOSE` reset.
- UART module parameters (`transport/uart/aml_bt_uart.c`):
  - `flow_control` (bool, default true): enables UART CTS/RTS hardware flow control.
  - `max_acl_pkts` (uint, default 0): limits the number of controller ACL packets reported to the HCI core; 0 means unlimited.
  - `acl_pace_ms` (uint, default 10): minimum interval of ACL packets written to UART; 0 disables.
  - `gap_probe_ms` (uint, default 0): probes the controller with a diagnostic HCI command when the ACL completion gap exceeds the threshold; 0 disables.
  - `keepalive_ms` (uint, default 0): periodic HCI keepalive interval; 0 disables.
  - `uart_baud` (uint, default 4000000): runtime baud rate.
  - `antenna_override` (int, default -1): overrides `BtAntenna` (0/1/2, -1 uses firmware configuration).
  - `bt_sink_override` (int, default -1): overrides `BtSink` (0/1, -1 uses firmware configuration).
  - `br_only` (bool, default false): disables EDR packet types for all devices.
  - `br_only_addrs` (charp, default NULL): comma/space-separated list of remote BD addresses to force to BR-only.
  - `auto_br_only` (bool, default true): automatically downgrades the ACL link to BR-only after an ACL completion stall.
  - `auto_br_stall_ms` (uint, default 500): automatic BR-only stall threshold; 0 disables.
  - `auto_br_min_outstanding` (uint, default 2): minimum in-flight ACL packets required for automatic BR-only detection.
  - `force_central` (bool, default true): forces the local device to be the central of the ACL link.
  - `max_acl_mtu` (uint, default 0): limits the controller ACL MTU reported to the HCI core; 0 means unlimited.
- SDIO exported W1 diagnostic helpers: `aml_bt_sdio_w1_read_efuse_mac(dev, mac)` reads and validates the BT MAC from W1 eFuse (words 0x2/0x3) (W1 only; invalid/all-zero returns failure); `aml_bt_sdio_w1_read_pmu(dev, regs[4])` reads the W1 BT PMU/AON registers (`regs[0..2]` are `0xf03038/0xf0303c/0xf03040`, `regs[3]` is `0xf000d4`); non-W1 platforms return `-EOPNOTSUPP`.
- SDIO window access contract: `map_and_read/write`, `mem_read/write`, `setup_map`, and `download_block` in `transport/sdio/aml_bt_sdio.c` now program the `RG_SDIO_IF_MISC_CTRL`/`bt_base_reg`/`sram_base_reg` base window and access func5/func7 within one `sdio_claim_host()` scope using internal `*_locked` helpers; these accesses serialize with W1 shared-layer `aml_sdio.ko` FUNC5 window accesses through the card-wide host claim. The W1 `aml_sdio` `struct amlw_hif_ops` also provides optional `hi_bus_claim()/hi_bus_release()` owner scopes (the owner task may nest accesses without re-claiming), used by the WiFi IRQ, BT word accesses, DPD download, and SDIO calibration; no exported symbol signatures changed.

---

## 9. Transport Layer Callback Contract

The transport layer interacts with the core by setting fields of `struct aml_bt_dev` (the callback types are defined directly in `core/aml_bt.h`; `struct aml_bt_transport_ops` is only an unused declaration in the header and is not used by the current implementation):

```c
dev->transport = AML_BT_USB | AML_BT_SDIO | AML_BT_UART | AML_BT_PCIE;
dev->priv      = transport_private;
dev->fw_name   = "aml/<firmware>.bin";

/* USB (HCI is set by the core during registration) */
dev->open      = int (*)(struct aml_bt_dev *dev);
dev->close     = int (*)(struct aml_bt_dev *dev);
dev->send      = int (*)(struct aml_bt_dev *dev, struct sk_buff *skb);

/* Shared by SDIO / PCIe / USB: register/shared memory access and PM */
dev->read_reg  = int (*)(struct aml_bt_dev *dev, u32 addr, u32 *val);
dev->write_reg = int (*)(struct aml_bt_dev *dev, u32 addr, u32 val);
dev->read_mem  = int (*)(struct aml_bt_dev *dev, u32 addr, u8 *buf, u32 len);
dev->write_mem = int (*)(struct aml_bt_dev *dev, u32 addr, const u8 *buf, u32 len);
dev->transport_suspend = int (*)(struct aml_bt_dev *dev);
dev->transport_resume  = int (*)(struct aml_bt_dev *dev);

/* UART / W1U SDIO */
dev->send_15p4 = int (*)(struct aml_bt_dev *dev, struct sk_buff *skb);
dev->uart_prepare = int (*)(struct aml_bt_dev *dev);
```

- The UART HCI path (SDIO W1/W1U/W2/W2L, PCIe W2 and the direct UART path) registers the `HCI_UART` device itself from `transport/uart/aml_bt_uart.c`; these SDIO/PCIe drivers do not set `dev->open/close/send`, but instead set register/memory/PM callbacks and a delayed start work item, or call `aml_bt_uart_start()`. `dev->send_15p4` is set at UART startup for coex 15.4 data transmission.
- The USB driver sets `dev->open/close/send`, `read_reg/write_reg/read_mem/write_mem`, and `transport_suspend/resume`, called by the core's `aml_bt_open()/aml_bt_send()`; the USB module parameters `poll_ms` (uint, default 0, auto 8ms/1ms sink mode), `cbw_inline` (bool, default false, uses CBW reserved inline data for short W2 SRAM writes) are defined in `transport/usb/aml_bt_usb.c`.
- `dev->open()`: starts the transport (download/boot firmware, initialize rings, start poll work, etc.);
- `dev->send()`: receives the skb from `aml_bt_send()` (`bt_cb(skb)->pkt_type` distinguishes CMD/ACL/SCO/0x10/0xff) and should only enqueue or submit asynchronous work;
- `dev->close()`: stops work, clears queues, releases IRQ/resources;
- `dev->read_reg/write_reg` is used for AON/PMU, wake keys and sysfs `bt_logctrl`; `write_mem`/`read_mem` are used for shared memory such as the RC list; when missing, the related helper features return `-EOPNOTSUPP` or are skipped.

---

## 10. Return Value Conventions

- Success: 0 or a positive value; failure: negative errno.
- Common error codes: `-EINVAL` (invalid argument), `-ENOMEM`, `-ENODEV` (device/transport unavailable), `-EBUSY` (transport already running or HCI already opened), `-ETIMEDOUT` (HCI command timeout), `-ENOTSUPP` (unsupported operation such as an HCI event that is not CMD_COMPLETE), `-EOPNOTSUPP` (missing register callback or unsupported platform), `-ENOENT` (channel/command/DT firmware name not found), `-EALREADY` (repeated enter/exit sleep), `-ENAMETOOLONG` (DT firmware name too long).

---

**Last updated**: 2026-12-20
