/*
 * Amlogic Bluetooth UART HCI Transport
 *
 * On Amlogic combo modules attached through SDIO the Bluetooth HCI runs
 * over the host UART using H4 framing.  The SDIO interface is only used
 * for power sequencing, firmware selection and coexistence.
 *
 * This transport opens the BT UART (ttyS1), runs the vendor TCI firmware
 * download sequence (ported from the vendor aml_hciattach userspace
 * tool) and then registers a standard H4 HCI device.
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/skbuff.h>
#include <linux/tty.h>
#include <linux/tty_ldisc.h>
#include <linux/fs.h>
#include <linux/firmware.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/bitops.h>
#include <linux/spinlock.h>
#include <linux/etherdevice.h>
#include <linux/namei.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_core.h>

#include "aml_bt_uart.h"

MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);

#define AML_BT_UART_TTY_NAME        "ttyS1"
#define AML_BT_UART_LDISC           28      /* unused ldisc slot */

/* Vendor TCI (Tiny Command Interface) opcodes used by the boot ROM */
#define TCI_READ_REG                0xfef0
#define TCI_WRITE_REG               0xfef1
#define TCI_UPDATE_UART_BAUDRATE    0xfef2
#define TCI_DOWNLOAD_BT_FW          0xfef3

#define HCI_15P4_PKT                0x10
#define HCI_15P4_HDR_SIZE           4
#define HCI_VSC_WRITE_BD_ADDR       0xfc1a
#define HCI_VSC_WAKE_WRITE_DATA     0xfc22
#define W1U_ROM_START_CODE          0x0cc0006f

#define HCI_OP_READ_LINK_QUALITY            0x1403
#define HCI_OP_READ_FAILED_CONTACT_COUNTER  0x1401
#define AML_BT_HCI_OP_READ_AFH_MAP          0x1406

/* Optional W1 SDIO PMU register snapshot used by the gap probe. */
extern int aml_bt_sdio_w1_read_pmu(struct aml_bt_dev *dev, u32 regs[4]);
extern int aml_bt_sdio_w1_read_efuse_mac(struct aml_bt_dev *dev, u8 mac[6]);

struct aml_bt_hci_rp_read_link_quality {
    u8 status;
    __le16 handle;
    u8 link_quality;
} __packed;

struct aml_bt_hci_rp_read_failed_contact_counter {
    u8 status;
    __le16 handle;
    __le16 failed_contact_counter;
} __packed;

struct aml_bt_hci_rp_read_afh_map {
    u8 status;
    __le16 handle;
    u8 mode;
    u8 map[10];
} __packed;

/* Address maps as seen by the TCI firmware download command */
#define ICCM_RAM_BASE               0x000000
#define DCCM_RAM_BASE               0xd00000
#define W1_ICCM_ROM_SIZE            (256 * 1024)
#define W2L_ICCM_ROM_SIZE           (384 * 1024)
#define RW_OPERATION_SIZE           248

#define AML_BT_UART_SYNC_TIMEOUT_MS 5000
#define AML_BT_UART_BAUD_INIT       115200
#define AML_BT_UART_BAUD_OPER       4000000

/* Maximum H4 header + payload we buffer (type byte excluded) */
#define AML_BT_UART_RX_MAX          2048
#define AML_BT_UART_CMD_MAX         260
#define AML_BT_ACL_TRACK_MAX        8
#define AML_BT_LEARNED_BR_MAX       16

struct aml_bt_acl_track {
    bool valid;
    u16 handle;
    bdaddr_t addr;
    u64 tx_pkts;
    u64 comp_pkts;
    unsigned long last_tx_jiffies;
    unsigned long last_comp_jiffies;
};

struct aml_bt_learned_br {
    bool valid;
    bdaddr_t addr;
};

struct aml_bt_auto_event {
    u16 handle;
    bdaddr_t addr;
    u64 outstanding;
    unsigned long gap_ms;
};

struct aml_bt_uart {
    struct device *dev;
    struct aml_bt_dev *bt;
    struct tty_struct *tty;
    struct hci_dev *hdev;
    u32 antenna;
    u32 bt_sink;

    /* Synchronous command/event exchange used during initialization */
    bool sync_active;
    u16 pending_opcode;
    struct completion evt_complete;
    u8 evt_buf[HCI_MAX_EVENT_SIZE];
    unsigned int evt_len;

    /* H4 receive parser */
    bool rx_active;
    u8 rx_type;
    unsigned int rx_hdr_exp;
    unsigned int rx_need;
    unsigned int rx_pos;
    bool rx_skip;
    u8 rx_buf[AML_BT_UART_RX_MAX];

    /* Diagnostics */
    u64 tx_bytes;
    u32 rx_bytes;
    u32 rx_packets;
    u64 tx_acl_done;
    u64 comp_pkts;
    unsigned long last_comp_jiffies;
    unsigned long last_acl_tx_jiffies;
    unsigned long tx_stall_jiffies;
    u32 tx_zero_writes;
    u32 tx_partial_writes;
    unsigned long acl_pace_next_jiffies;
    unsigned long last_rx_jiffies;
    unsigned long rx_gap_ms;
    u32 rx_batches;
    u32 rx_last_batch;

    /* HCI TX */
    struct sk_buff_head tx_queue;
    struct sk_buff *tx_skb;
    struct work_struct tx_work;

    /* Optional controller-responsiveness probe during ACL completion gaps */
    u16 last_acl_handle;
    bool probe_enabled;
    struct delayed_work gap_probe_work;
    struct delayed_work keepalive_work;
    struct delayed_work role_work;
    unsigned int role_retries;
    struct workqueue_struct *probe_wq;

    /* Per-ACL completion tracking for automatic BR-only downgrade */
    spinlock_t track_lock;
    struct aml_bt_acl_track acl_track[AML_BT_ACL_TRACK_MAX];
    struct aml_bt_learned_br learned_br[AML_BT_LEARNED_BR_MAX];
    struct delayed_work auto_br_work;
};

static struct aml_bt_uart *aml_bt_uart_global;

/* Disable hardware CTS flow control when set to 0. */
static bool flow_control = true;
module_param(flow_control, bool, 0644);
MODULE_PARM_DESC(flow_control, "Use UART CTS/RTS hardware flow control (default: true)");

/* Optional cap for controller-reported ACL packet credits (0 = no cap). */
static unsigned int max_acl_pkts;
module_param(max_acl_pkts, uint, 0644);
MODULE_PARM_DESC(max_acl_pkts, "Cap the controller ACL packet count reported to HCI core (0 = no cap)");

/* Minimum interval between host ACL packets. */
static unsigned int acl_pace_ms = 10;
module_param(acl_pace_ms, uint, 0644);
MODULE_PARM_DESC(acl_pace_ms, "Minimum interval between ACL packets written to UART (ms, 0 = disabled, default: 10)");

/*
 * When an ACL packet remains outstanding longer than this, probe the
 * controller with Read RSSI / Read Link Quality from a separate workqueue.
 * That distinguishes a stalled controller/firmware from a baseband/RF/coex
 * problem: a responsive controller returns the command complete while the
 * ACL completion is still pending.
 */
static unsigned int gap_probe_ms;
module_param(gap_probe_ms, uint, 0644);
MODULE_PARM_DESC(gap_probe_ms, "Probe controller after an ACL completion gap (ms, 0 = disabled, default: 0)");

/* Send a harmless HCI command periodically to keep the controller active. */
static unsigned int keepalive_ms;
module_param(keepalive_ms, uint, 0644);
MODULE_PARM_DESC(keepalive_ms, "Periodic HCI keepalive interval (ms, 0 = disabled)");

/* Diagnostic UART operational baud rate (default 4M). */
static unsigned int uart_baud = AML_BT_UART_BAUD_OPER;
module_param(uart_baud, uint, 0644);
MODULE_PARM_DESC(uart_baud, "Operational UART baud rate (default: 4000000)");

/* Optional diagnostics/overrides to isolate RF and link-layer issues. */
static int antenna_override = -1;
module_param(antenna_override, int, 0644);
MODULE_PARM_DESC(antenna_override, "Override BtAntenna (0/1/2, -1 = use firmware config)");

static int bt_sink_override = -1;
module_param(bt_sink_override, int, 0644);
MODULE_PARM_DESC(bt_sink_override, "Override BtSink (0/1, -1 = use firmware config)");

#define AML_BT_EDR_DISABLE_MASK (HCI_2DH1 | HCI_3DH1 | HCI_2DH3 | \
                                 HCI_3DH3 | HCI_2DH5 | HCI_3DH5)

static bool br_only;
module_param(br_only, bool, 0644);
MODULE_PARM_DESC(br_only, "Disable EDR packet types for all devices (default: false)");

static char *br_only_addrs;
module_param(br_only_addrs, charp, 0644);
MODULE_PARM_DESC(br_only_addrs, "Comma/space separated remote BD addresses that must use BR-only");

static bool auto_br_only = true;
module_param(auto_br_only, bool, 0644);
MODULE_PARM_DESC(auto_br_only, "Automatically downgrade ACL links to BR-only after completion stalls (default: true)");

static unsigned int auto_br_stall_ms = 500;
module_param(auto_br_stall_ms, uint, 0644);
MODULE_PARM_DESC(auto_br_stall_ms, "ACL completion stall threshold for auto BR-only downgrade (ms, 0 = disabled, default: 500)");

static unsigned int auto_br_min_outstanding = 2;
module_param(auto_br_min_outstanding, uint, 0644);
MODULE_PARM_DESC(auto_br_min_outstanding, "Minimum in-flight ACL packets for auto BR-only stall detection (default: 2)");

static bool force_central = true;
module_param(force_central, bool, 0644);
MODULE_PARM_DESC(force_central, "Force local device to be central for ACL links (default: true)");

static unsigned int max_acl_mtu;
module_param(max_acl_mtu, uint, 0644);
MODULE_PARM_DESC(max_acl_mtu, "Cap controller ACL MTU reported to HCI core (0 = no cap)");

static int aml_bt_uart_tty_write(struct aml_bt_uart *u, const u8 *buf, int len)
{
    int ret;
    int off = 0;

    if (!u->tty || !u->tty->ops || !u->tty->ops->write)
        return -ENODEV;

    while (off < len) {
        ret = u->tty->ops->write(u->tty, buf + off, len - off);
        if (ret < 0)
            return ret;
        if (ret == 0)
            return -EIO;
        off += ret;
    }
    u->tx_bytes += len;

    return 0;
}

static bool aml_bt_uart_learned_br_lookup_locked(struct aml_bt_uart *u,
                                                const bdaddr_t *addr)
{
    int i;

    for (i = 0; i < AML_BT_LEARNED_BR_MAX; i++) {
        if (u->learned_br[i].valid &&
            !memcmp(u->learned_br[i].addr.b, addr->b, sizeof(addr->b)))
            return true;
    }

    return false;
}

static bool aml_bt_uart_learn_br_locked(struct aml_bt_uart *u,
                                        const bdaddr_t *addr)
{
    int i;
    int free_slot = -1;

    for (i = 0; i < AML_BT_LEARNED_BR_MAX; i++) {
        if (u->learned_br[i].valid) {
            if (!memcmp(u->learned_br[i].addr.b, addr->b, sizeof(addr->b)))
                return false;
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }

    if (free_slot < 0)
        return false;

    u->learned_br[free_slot].valid = true;
    memcpy(u->learned_br[free_slot].addr.b, addr->b, sizeof(addr->b));
    return true;
}

static void aml_bt_uart_clear_acl_tracks(struct aml_bt_uart *u)
{
    unsigned long flags;

    spin_lock_irqsave(&u->track_lock, flags);
    memset(u->acl_track, 0, sizeof(u->acl_track));
    spin_unlock_irqrestore(&u->track_lock, flags);
}

static void aml_bt_uart_track_conn_complete(struct aml_bt_uart *u, u16 handle,
                                            const bdaddr_t *addr)
{
    unsigned long flags;
    int i;
    int slot = -1;
    unsigned long now = jiffies;

    spin_lock_irqsave(&u->track_lock, flags);
    for (i = 0; i < AML_BT_ACL_TRACK_MAX; i++) {
        if (u->acl_track[i].valid && u->acl_track[i].handle == handle) {
            slot = i;
            break;
        }
        if (!u->acl_track[i].valid && slot < 0)
            slot = i;
    }
    if (slot < 0)
        slot = 0;
    memset(&u->acl_track[slot], 0, sizeof(u->acl_track[slot]));
    u->acl_track[slot].valid = true;
    u->acl_track[slot].handle = handle;
    memcpy(u->acl_track[slot].addr.b, addr->b, sizeof(addr->b));
    u->acl_track[slot].last_tx_jiffies = now;
    u->acl_track[slot].last_comp_jiffies = now;
    spin_unlock_irqrestore(&u->track_lock, flags);
}

static void aml_bt_uart_track_disconn(struct aml_bt_uart *u, u16 handle)
{
    unsigned long flags;
    int i;

    spin_lock_irqsave(&u->track_lock, flags);
    for (i = 0; i < AML_BT_ACL_TRACK_MAX; i++) {
        if (u->acl_track[i].valid && u->acl_track[i].handle == handle) {
            u->acl_track[i].valid = false;
            break;
        }
    }
    spin_unlock_irqrestore(&u->track_lock, flags);
}

static bool aml_bt_uart_auto_learn_locked(struct aml_bt_uart *u,
                                          struct aml_bt_acl_track *e,
                                          unsigned long now,
                                          unsigned int min_outstanding,
                                          unsigned long stall_jiffies,
                                          struct aml_bt_auto_event *ev)
{
    u64 outstanding;
    unsigned long tx_age;
    unsigned long comp_age;

    if (!e->valid || e->tx_pkts <= e->comp_pkts ||
        !min_outstanding || !stall_jiffies)
        return false;

    outstanding = e->tx_pkts - e->comp_pkts;
    if (outstanding < min_outstanding)
        return false;

    if (time_before(now, e->last_tx_jiffies + stall_jiffies) ||
        time_before(now, e->last_comp_jiffies + stall_jiffies))
        return false;

    if (aml_bt_uart_learned_br_lookup_locked(u, &e->addr))
        return false;
    if (!aml_bt_uart_learn_br_locked(u, &e->addr))
        return false;

    if (ev) {
        ev->handle = e->handle;
        memcpy(ev->addr.b, e->addr.b, sizeof(ev->addr.b));
        ev->outstanding = outstanding;
        tx_age = jiffies_to_msecs(now - e->last_tx_jiffies);
        comp_age = jiffies_to_msecs(now - e->last_comp_jiffies);
        ev->gap_ms = max(tx_age, comp_age);
    }

    return true;
}

static void aml_bt_uart_auto_br_work(struct work_struct *work)
{
    struct aml_bt_uart *u = container_of(to_delayed_work(work),
                                         struct aml_bt_uart,
                                         auto_br_work);
    struct aml_bt_auto_event events[AML_BT_ACL_TRACK_MAX];
    unsigned int min_outstanding;
    unsigned long stall_jiffies;
    unsigned long next_rearm = 0;
    unsigned long flags;
    unsigned long now = jiffies;
    unsigned int event_count = 0;
    unsigned int i;

    if (!READ_ONCE(auto_br_only) || !READ_ONCE(auto_br_stall_ms) ||
        !READ_ONCE(u->probe_wq))
        return;

    min_outstanding = READ_ONCE(auto_br_min_outstanding);
    if (!min_outstanding)
        min_outstanding = 1;
    stall_jiffies = msecs_to_jiffies(READ_ONCE(auto_br_stall_ms));

    spin_lock_irqsave(&u->track_lock, flags);
    for (i = 0; i < AML_BT_ACL_TRACK_MAX; i++) {
        struct aml_bt_acl_track *e = &u->acl_track[i];
        u64 outstanding;
        unsigned long deadline;

        if (!e->valid || e->tx_pkts <= e->comp_pkts)
            continue;
        if (aml_bt_uart_learned_br_lookup_locked(u, &e->addr))
            continue;
        outstanding = e->tx_pkts - e->comp_pkts;
        if (outstanding < min_outstanding)
            continue;

        if (aml_bt_uart_auto_learn_locked(u, e, now, min_outstanding,
                                          stall_jiffies,
                                          event_count < ARRAY_SIZE(events) ?
                                          &events[event_count] : NULL)) {
            if (event_count < ARRAY_SIZE(events))
                event_count++;
            continue;
        }

        deadline = max(e->last_tx_jiffies, e->last_comp_jiffies) +
                   stall_jiffies;
        if (time_before(now, deadline) &&
            (!next_rearm || time_before(deadline, next_rearm)))
            next_rearm = deadline;
    }
    spin_unlock_irqrestore(&u->track_lock, flags);

    for (i = 0; i < event_count; i++) {
        aml_bt_warn(u->bt,
                    "auto_br: completion stall %lums outstanding=%llu on ACL handle 0x%04x (%pMR); learning BR-only (runtime; add to br_only_addrs to persist)\n",
                    events[i].gap_ms, events[i].outstanding,
                    events[i].handle, &events[i].addr);
    }
    if (event_count)
        mod_delayed_work(u->probe_wq, &u->role_work, 0);

    if (next_rearm && READ_ONCE(u->probe_wq)) {
        unsigned long delay = time_after(next_rearm, jiffies) ?
                              next_rearm - jiffies : 1;

        if (!delay)
            delay = 1;
        mod_delayed_work(u->probe_wq, &u->auto_br_work, delay);
    }
}

static void aml_bt_uart_track_tx(struct aml_bt_uart *u, u16 handle)
{
    unsigned long flags;
    unsigned int min_outstanding;
    bool arm = false;
    int i;

    if (!READ_ONCE(auto_br_only) || !READ_ONCE(auto_br_stall_ms))
        return;

    min_outstanding = READ_ONCE(auto_br_min_outstanding);
    if (!min_outstanding)
        min_outstanding = 1;

    spin_lock_irqsave(&u->track_lock, flags);
    for (i = 0; i < AML_BT_ACL_TRACK_MAX; i++) {
        struct aml_bt_acl_track *e = &u->acl_track[i];

        if (e->valid && e->handle == handle) {
            e->tx_pkts++;
            e->last_tx_jiffies = jiffies;
            if (e->tx_pkts > e->comp_pkts &&
                e->tx_pkts - e->comp_pkts >= min_outstanding)
                arm = true;
            break;
        }
    }
    spin_unlock_irqrestore(&u->track_lock, flags);

    if (arm && READ_ONCE(u->probe_wq))
        mod_delayed_work(u->probe_wq, &u->auto_br_work,
                         msecs_to_jiffies(READ_ONCE(auto_br_stall_ms)));
}

static bool aml_bt_uart_track_comp(struct aml_bt_uart *u, u16 handle,
                                   u32 pkts, unsigned long now,
                                   struct aml_bt_auto_event *ev)
{
    unsigned long flags;
    unsigned int min_outstanding;
    unsigned long stall_jiffies;
    bool learned = false;
    int i;

    min_outstanding = READ_ONCE(auto_br_min_outstanding);
    if (!min_outstanding)
        min_outstanding = 1;
    stall_jiffies = msecs_to_jiffies(READ_ONCE(auto_br_stall_ms));

    spin_lock_irqsave(&u->track_lock, flags);
    for (i = 0; i < AML_BT_ACL_TRACK_MAX; i++) {
        struct aml_bt_acl_track *e = &u->acl_track[i];

        if (!e->valid || e->handle != handle)
            continue;

        if (READ_ONCE(auto_br_only) && stall_jiffies)
            learned = aml_bt_uart_auto_learn_locked(u, e, now,
                                                     min_outstanding,
                                                     stall_jiffies, ev);
        if (pkts) {
            e->comp_pkts += pkts;
            e->last_comp_jiffies = now;
        }
        break;
    }
    spin_unlock_irqrestore(&u->track_lock, flags);

    return learned;
}

static void aml_bt_uart_rx_complete(struct aml_bt_uart *u)
{
    struct sk_buff *skb;

    if (u->rx_skip)
        return;

    u->rx_packets++;

    if (u->rx_type == HCI_15P4_PKT) {
        aml_bt_coex_rx_15p4(u->bt, u->rx_buf, u->rx_need);
        return;
    }

    if (READ_ONCE(u->sync_active)) {
        u16 opcode;

        if (u->rx_type != HCI_EVENT_PKT || u->rx_need < 6) {
            aml_bt_info(u->bt,
                        "sync: ignoring packet type=0x%02x len=%u\n",
                        u->rx_type, u->rx_need);
            return;
        }

        opcode = u->rx_buf[3] | (u->rx_buf[4] << 8);
        if (opcode != READ_ONCE(u->pending_opcode)) {
            aml_bt_info(u->bt,
                        "sync: ignoring event 0x%02x len=%u opcode=0x%04x (want 0x%04x)\n",
                        u->rx_buf[0], u->rx_need, opcode,
                        READ_ONCE(u->pending_opcode));
            return;
        }

        /* Legacy hciattach did not validate the event code and only checked
         * the opcode/status positioned after the command-complete prefix.
         */
        if (u->rx_buf[0] != HCI_EV_CMD_COMPLETE)
            aml_bt_info(u->bt,
                        "sync: accepting event 0x%02x for opcode 0x%04x\n",
                        u->rx_buf[0], opcode);

        u->evt_len = min_t(unsigned int, u->rx_need, sizeof(u->evt_buf));
        memcpy(u->evt_buf, u->rx_buf, u->evt_len);
        complete(&u->evt_complete);
        return;
    }

    if (!u->hdev)
        return;

    if (u->rx_type == HCI_EVENT_PKT) {
        if (u->rx_buf[0] == HCI_EV_CONN_COMPLETE &&
            u->rx_need >= 2 + sizeof(struct hci_ev_conn_complete) &&
            u->rx_buf[1] == sizeof(struct hci_ev_conn_complete)) {
            const struct hci_ev_conn_complete *ev =
                (const void *)(u->rx_buf + 2);

            if (!ev->status && ev->link_type == ACL_LINK)
                aml_bt_uart_track_conn_complete(u,
                                                le16_to_cpu(ev->handle) & 0x0fff,
                                                &ev->bdaddr);
        } else if (u->rx_buf[0] == HCI_EV_DISCONN_COMPLETE &&
                   u->rx_need >= 2 + sizeof(struct hci_ev_disconn_complete) &&
                   u->rx_buf[1] == sizeof(struct hci_ev_disconn_complete)) {
            const struct hci_ev_disconn_complete *ev =
                (const void *)(u->rx_buf + 2);

            aml_bt_uart_track_disconn(u, le16_to_cpu(ev->handle) & 0x0fff);
        }
    }

    if ((force_central || READ_ONCE(br_only) || READ_ONCE(br_only_addrs) ||
         READ_ONCE(auto_br_only)) &&
        READ_ONCE(u->probe_wq) && u->rx_type == HCI_EVENT_PKT) {
        if (u->rx_buf[0] == HCI_EV_CONN_COMPLETE &&
            u->rx_need >= 2 + sizeof(struct hci_ev_conn_complete) &&
            u->rx_buf[1] == sizeof(struct hci_ev_conn_complete)) {
            const struct hci_ev_conn_complete *ev =
                (const void *)(u->rx_buf + 2);

            if (!ev->status && ev->link_type == ACL_LINK) {
                WRITE_ONCE(u->role_retries, 0);
                queue_delayed_work(u->probe_wq, &u->role_work,
                                   msecs_to_jiffies(300));
            }
        } else if (u->rx_buf[0] == HCI_EV_ENCRYPT_CHANGE &&
                   u->rx_need >= 2 + sizeof(struct hci_ev_encrypt_change) &&
                   u->rx_buf[1] == sizeof(struct hci_ev_encrypt_change)) {
            const struct hci_ev_encrypt_change *ev =
                (const void *)(u->rx_buf + 2);

            if (!ev->status && ev->encrypt) {
                WRITE_ONCE(u->role_retries, 0);
                queue_delayed_work(u->probe_wq, &u->role_work,
                                   msecs_to_jiffies(100));
            }
        } else if (u->rx_buf[0] == HCI_EV_ROLE_CHANGE &&
                   u->rx_need >= 2 + sizeof(struct hci_ev_role_change) &&
                   u->rx_buf[1] == sizeof(struct hci_ev_role_change)) {
            const struct hci_ev_role_change *ev =
                (const void *)(u->rx_buf + 2);

            if (ev->status && ev->role == HCI_ROLE_SLAVE &&
                READ_ONCE(u->role_retries) < 10)
                queue_delayed_work(u->probe_wq, &u->role_work,
                                   msecs_to_jiffies(300));
        }
    }

    if (u->rx_type == HCI_EVENT_PKT && (max_acl_pkts || max_acl_mtu) &&
        u->rx_need >= 13 && u->rx_buf[0] == HCI_EV_CMD_COMPLETE &&
        u->rx_buf[5] == 0x00 &&
        (u->rx_buf[3] | (u->rx_buf[4] << 8)) == HCI_OP_READ_BUFFER_SIZE) {
        if (max_acl_pkts) {
            u16 cur = get_unaligned_le16(&u->rx_buf[9]);

            if (cur > max_acl_pkts) {
                aml_bt_info(u->bt,
                            "capping controller ACL packets %u -> %u\n",
                            cur, max_acl_pkts);
                put_unaligned_le16(max_acl_pkts, &u->rx_buf[9]);
            }
        }
        if (max_acl_mtu) {
            u16 cur = get_unaligned_le16(&u->rx_buf[6]);

            if (cur > max_acl_mtu) {
                aml_bt_info(u->bt,
                            "capping controller ACL MTU %u -> %u\n",
                            cur, max_acl_mtu);
                put_unaligned_le16(max_acl_mtu, &u->rx_buf[6]);
            }
        }
    }

    if (u->rx_type == HCI_EVENT_PKT && u->rx_need >= 3 &&
        u->rx_buf[0] == HCI_EV_NUM_COMP_PKTS) {
        unsigned long now = jiffies;
        u64 outstanding = u->tx_acl_done > u->comp_pkts ?
                          u->tx_acl_done - u->comp_pkts : 0;
        u8 num_handles = u->rx_buf[2];
        struct aml_bt_auto_event auto_events[4];
        unsigned int auto_event_count = 0;
        u32 pkts = 0;
        unsigned int i;

        for (i = 0; i < num_handles; i++) {
            unsigned int off = 3 + i * 4;
            u16 handle;
            u32 handle_pkts;

            if (off + 4 > u->rx_need)
                break;
            handle = get_unaligned_le16(&u->rx_buf[off]) & 0x0fff;
            handle_pkts = get_unaligned_le16(&u->rx_buf[off + 2]);
            pkts += handle_pkts;
            if (aml_bt_uart_track_comp(u, handle, handle_pkts, now,
                                       auto_event_count < ARRAY_SIZE(auto_events) ?
                                       &auto_events[auto_event_count] : NULL)) {
                if (auto_event_count < ARRAY_SIZE(auto_events))
                    auto_event_count++;
            }
        }

        if (u->last_comp_jiffies &&
            time_after(now, u->last_comp_jiffies + msecs_to_jiffies(100)) &&
            (outstanding ||
             time_after(u->last_acl_tx_jiffies, u->last_comp_jiffies))) {
            struct tty_struct *tty = READ_ONCE(u->tty);
            unsigned long gap_ms = jiffies_to_msecs(now - u->last_comp_jiffies);
            unsigned long acl_age = u->last_acl_tx_jiffies ?
                jiffies_to_msecs(now - u->last_acl_tx_jiffies) : 0;
            unsigned long stall_age = u->tx_stall_jiffies ?
                jiffies_to_msecs(now - u->tx_stall_jiffies) : 0;
            int stall_seen = u->tx_stall_jiffies &&
                time_after(u->tx_stall_jiffies, u->last_comp_jiffies);

            aml_bt_warn(u->bt,
                        "HCI completion gap %lums: outstanding=%llu tx_acl=%llu comp=%llu tty_buf=%d room=%d txq=%u txskb=%u last_acl_age=%lums zero=%u partial=%u stall_seen=%d stall_age=%lums rx_gap=%lums rx_batches=%u rx_batch=%u\n",
                        gap_ms, outstanding, u->tx_acl_done, u->comp_pkts,
                        tty ? tty_chars_in_buffer(tty) : -1,
                        tty ? tty_write_room(tty) : -1,
                        skb_queue_len(&u->tx_queue),
                        u->tx_skb ? u->tx_skb->len : 0,
                        acl_age, u->tx_zero_writes,
                        u->tx_partial_writes, stall_seen, stall_age,
                        u->rx_gap_ms, u->rx_batches, u->rx_last_batch);
        }

        u->comp_pkts += pkts;
        u->last_comp_jiffies = now;

        for (i = 0; i < auto_event_count; i++) {
            aml_bt_warn(u->bt,
                        "auto_br: completion stall %lums outstanding=%llu on ACL handle 0x%04x (%pMR); learning BR-only (runtime; add to br_only_addrs to persist)\n",
                        auto_events[i].gap_ms, auto_events[i].outstanding,
                        auto_events[i].handle, &auto_events[i].addr);
        }
        if (auto_event_count && READ_ONCE(u->probe_wq))
            mod_delayed_work(u->probe_wq, &u->role_work, 0);
    }

    skb = bt_skb_alloc(u->rx_need, GFP_ATOMIC);
    if (!skb)
        return;

    skb_put_data(skb, u->rx_buf, u->rx_need);
    hci_skb_pkt_type(skb) = u->rx_type;
    hci_recv_frame(u->hdev, skb);
}

static void aml_bt_uart_rx_bytes(struct aml_bt_uart *u, const u8 *data, size_t count)
{
    size_t i;
    struct hci_dev *hdev = READ_ONCE(u->hdev);

    u->rx_bytes += count;
    u->rx_batches++;
    u->rx_last_batch = count;
    u->rx_gap_ms = u->last_rx_jiffies ?
        jiffies_to_msecs(jiffies - u->last_rx_jiffies) : 0;
    u->last_rx_jiffies = jiffies;
    if (hdev)
        hdev->stat.byte_rx += count;
    for (i = 0; i < count; i++) {
        u8 c = data[i];

        if (!u->rx_active) {
            if ((c < HCI_COMMAND_PKT || c > HCI_EVENT_PKT) &&
                c != HCI_15P4_PKT)
                continue;

            u->rx_type = c;
            u->rx_hdr_exp = 0;
            u->rx_pos = 0;
            u->rx_skip = false;

            switch (c) {
            case HCI_COMMAND_PKT:
                u->rx_hdr_exp = HCI_COMMAND_HDR_SIZE;
                break;
            case HCI_ACLDATA_PKT:
                u->rx_hdr_exp = HCI_ACL_HDR_SIZE;
                break;
            case HCI_SCODATA_PKT:
                u->rx_hdr_exp = HCI_SCO_HDR_SIZE;
                break;
            case HCI_EVENT_PKT:
                u->rx_hdr_exp = HCI_EVENT_HDR_SIZE;
                break;
            case HCI_15P4_PKT:
                u->rx_hdr_exp = HCI_15P4_HDR_SIZE;
                break;
            }

            /* Wait for at least the packet header before completing. */
            u->rx_need = u->rx_hdr_exp;
            u->rx_active = true;
            continue;
        }

        if (u->rx_pos < sizeof(u->rx_buf))
            u->rx_buf[u->rx_pos] = c;
        u->rx_pos++;

        if (u->rx_pos == u->rx_hdr_exp) {
            unsigned int plen = 0;

            switch (u->rx_type) {
            case HCI_COMMAND_PKT:
                plen = u->rx_buf[2];
                break;
            case HCI_EVENT_PKT:
                plen = u->rx_buf[1];
                break;
            case HCI_ACLDATA_PKT:
                plen = get_unaligned_le16(u->rx_buf + 2);
                break;
            case HCI_SCODATA_PKT:
                plen = u->rx_buf[2];
                break;
            case HCI_15P4_PKT:
                plen = get_unaligned_le16(u->rx_buf + 2) + 2;
                break;
            default:
                plen = 0;
                break;
            }

            u->rx_need = u->rx_hdr_exp + plen;
            if (u->rx_need > sizeof(u->rx_buf))
                u->rx_skip = true;
        }

        if (u->rx_pos >= u->rx_need) {
            aml_bt_uart_rx_complete(u);
            u->rx_active = false;
        }
    }
}

static struct sk_buff *aml_bt_uart_cmd_sync(struct hci_dev *hdev, u16 opcode,
                                           const void *param, u8 plen,
                                           unsigned int timeout_ms)
{
    struct sk_buff *skb;

    if (!test_bit(HCI_UP, &hdev->flags))
        return ERR_PTR(-ENETDOWN);

    mutex_lock(&hdev->req_lock);
    if (!test_bit(HCI_UP, &hdev->flags)) {
        mutex_unlock(&hdev->req_lock);
        return ERR_PTR(-ENETDOWN);
    }

    skb = __hci_cmd_sync(hdev, opcode, plen, param,
                          msecs_to_jiffies(timeout_ms));
    mutex_unlock(&hdev->req_lock);
    return skb;
}

static struct sk_buff *aml_bt_uart_cmd_sync_ev(struct hci_dev *hdev, u16 opcode,
                                               const void *param, u8 plen,
                                               u8 event, unsigned int timeout_ms)
{
    struct sk_buff *skb;

    if (!test_bit(HCI_UP, &hdev->flags))
        return ERR_PTR(-ENETDOWN);

    mutex_lock(&hdev->req_lock);
    if (!test_bit(HCI_UP, &hdev->flags)) {
        mutex_unlock(&hdev->req_lock);
        return ERR_PTR(-ENETDOWN);
    }

    skb = __hci_cmd_sync_ev(hdev, opcode, plen, param, event,
                             msecs_to_jiffies(timeout_ms));
    mutex_unlock(&hdev->req_lock);
    return skb;
}

static void aml_bt_uart_gap_probe_work(struct work_struct *work)
{
    struct aml_bt_uart *u = container_of(to_delayed_work(work),
                                         struct aml_bt_uart,
                                         gap_probe_work);
    struct hci_dev *hdev = READ_ONCE(u->hdev);
    unsigned int interval = READ_ONCE(gap_probe_ms);
    struct hci_conn *conn;
    struct sk_buff *skb;
    unsigned long ref_jiffies, start;
    long rssi_ms = -1, lq_ms = -1, fcc_ms = -1, txp_ms = -1, afh_ms = -1;
    u64 outstanding;
    u16 handle;
    u8 mode = 0xff, state = 0xff;
    int rssi_err = 0, lq_err = 0, fcc_err = 0, txp_err = 0, afh_err = 0;
    int rssi_status = -1, lq_status = -1, fcc_status = -1;
    int txp_status = -1, afh_status = -1;
    s8 rssi = 0, tx_power = 0;
    u8 lq = 0, afh_mode = 0xff, afh_ch = 0;
    unsigned int fcc = 0;
    long ver_ms = -1;
    int ver_err = 0, ver_status = -1;
    u16 hci_ver = 0, lmp_manufacturer = 0;
    u8 lmp_ver = 0;
    u32 cmd_tx0, byte_tx0, cmd_tx_delta = 0, byte_tx_delta = 0;
    u32 pmu[4] = { 0, 0, 0, 0 };
    int cmd_cnt, pmu_err = -ENOENT;

    if (!interval || !READ_ONCE(u->probe_enabled) || !hdev ||
        !READ_ONCE(u->probe_wq) || !test_bit(HCI_UP, &hdev->flags))
        return;

    outstanding = u->tx_acl_done > u->comp_pkts ?
                  u->tx_acl_done - u->comp_pkts : 0;
    ref_jiffies = u->last_comp_jiffies ?
                  u->last_comp_jiffies : u->last_acl_tx_jiffies;
    if (!outstanding || !ref_jiffies ||
        time_before(jiffies, ref_jiffies + msecs_to_jiffies(interval)))
        goto requeue;

    handle = READ_ONCE(u->last_acl_handle);
    if (!handle)
        goto requeue;

    {
        int (*pmu_get)(struct aml_bt_dev *, u32 *) =
            symbol_get(aml_bt_sdio_w1_read_pmu);

        if (pmu_get) {
            pmu_err = pmu_get(u->bt, pmu);
            symbol_put(aml_bt_sdio_w1_read_pmu);
        }
    }

    rcu_read_lock();
    list_for_each_entry_rcu(conn, &hdev->conn_hash.list, list) {
        if (conn->handle == handle) {
            mode = conn->mode;
            state = conn->state;
            break;
        }
    }
    rcu_read_unlock();

    cmd_cnt = atomic_read(&hdev->cmd_cnt);
    if (!cmd_cnt) {
        aml_bt_warn(u->bt,
                    "HCI gap probe deferred: gap=%ums outstanding=%llu handle=%u "
                    "mode=%u state=%u cmd_cnt=0\n",
                    jiffies_to_msecs(jiffies - ref_jiffies), outstanding,
                    handle, mode, state);
        goto requeue;
    }

    cmd_tx0 = READ_ONCE(hdev->stat.cmd_tx);
    byte_tx0 = READ_ONCE(hdev->stat.byte_tx);

    {
        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_LOCAL_VERSION, NULL, 0,
                                   200);
        ver_ms = jiffies_to_msecs(jiffies - start);
        cmd_tx_delta = READ_ONCE(hdev->stat.cmd_tx) - cmd_tx0;
        byte_tx_delta = READ_ONCE(hdev->stat.byte_tx) - byte_tx0;
        if (IS_ERR(skb)) {
            ver_err = PTR_ERR(skb);
        } else {
            if (skb->len >= sizeof(struct hci_rp_read_local_version)) {
                const struct hci_rp_read_local_version *rp =
                    (void *)skb->data;

                ver_status = rp->status;
                hci_ver = le16_to_cpu(rp->hci_ver);
                lmp_ver = rp->lmp_ver;
                lmp_manufacturer = le16_to_cpu(rp->manufacturer);
            }
            kfree_skb(skb);
        }
    }

    if (ver_err)
        goto probe_log;

    {
        struct hci_cp_read_rssi cp = {
            .handle = cpu_to_le16(handle),
        };

        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_RSSI, &cp,
                                   sizeof(cp), 200);
        rssi_ms = jiffies_to_msecs(jiffies - start);
        if (IS_ERR(skb)) {
            rssi_err = PTR_ERR(skb);
        } else {
            if (skb->len >= sizeof(struct hci_rp_read_rssi)) {
                const struct hci_rp_read_rssi *rp = (void *)skb->data;

                rssi_status = rp->status;
                rssi = rp->rssi;
            }
            kfree_skb(skb);
        }
    }

    if (!rssi_err) {
        struct hci_cp_read_rssi cp = {
            .handle = cpu_to_le16(handle),
        };

        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_LINK_QUALITY, &cp,
                                   sizeof(cp), 200);
        lq_ms = jiffies_to_msecs(jiffies - start);
        if (IS_ERR(skb)) {
            lq_err = PTR_ERR(skb);
        } else {
            if (skb->len >= sizeof(struct aml_bt_hci_rp_read_link_quality)) {
                const struct aml_bt_hci_rp_read_link_quality *rp =
                    (void *)skb->data;

                lq_status = rp->status;
                lq = rp->link_quality;
            }
            kfree_skb(skb);
        }
    }

    if (!rssi_err) {
        struct hci_cp_read_tx_power cp = {
            .handle = cpu_to_le16(handle),
            .type = 0x00,
        };

        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_TX_POWER, &cp,
                                   sizeof(cp), 200);
        txp_ms = jiffies_to_msecs(jiffies - start);
        if (IS_ERR(skb)) {
            txp_err = PTR_ERR(skb);
        } else {
            if (skb->len >= sizeof(struct hci_rp_read_tx_power)) {
                const struct hci_rp_read_tx_power *rp = (void *)skb->data;

                txp_status = rp->status;
                tx_power = rp->tx_power;
            }
            kfree_skb(skb);
        }
    }

    if (!rssi_err) {
        struct {
            __le16 handle;
        } __packed cp;

        cp.handle = cpu_to_le16(handle);
        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, AML_BT_HCI_OP_READ_AFH_MAP, &cp,
                                   sizeof(cp), 200);
        afh_ms = jiffies_to_msecs(jiffies - start);
        if (IS_ERR(skb)) {
            afh_err = PTR_ERR(skb);
        } else {
            if (skb->len >= sizeof(struct aml_bt_hci_rp_read_afh_map)) {
                const struct aml_bt_hci_rp_read_afh_map *rp =
                    (void *)skb->data;
                int i;

                afh_status = rp->status;
                afh_mode = rp->mode;
                for (i = 0; i < 10; i++) {
                    u8 map = rp->map[i];

                    if (i == 9)
                        map &= 0x7f;
                    afh_ch += hweight8(map);
                }
            }
            kfree_skb(skb);
        }
    }

    if (!rssi_err && !lq_err) {
        struct hci_cp_read_rssi cp = {
            .handle = cpu_to_le16(handle),
        };

        start = jiffies;
        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_FAILED_CONTACT_COUNTER,
                                   &cp, sizeof(cp), 200);
        fcc_ms = jiffies_to_msecs(jiffies - start);
        if (IS_ERR(skb)) {
            fcc_err = PTR_ERR(skb);
        } else {
            if (skb->len >=
                sizeof(struct aml_bt_hci_rp_read_failed_contact_counter)) {
                const struct aml_bt_hci_rp_read_failed_contact_counter *rp =
                    (void *)skb->data;

                fcc_status = rp->status;
                fcc = le16_to_cpu(rp->failed_contact_counter);
            }
            kfree_skb(skb);
        }
    }

probe_log:
    aml_bt_warn(u->bt,
                "HCI gap probe: gap=%ums outstanding=%llu handle=%u mode=%u state=%u "
                "cmd_tx=%u byte_tx=%u cmd_cnt=%d "
                "ver=%ldms(err=%d,status=%d,hci=%u,lmp=%u,manuf=0x%04x) "
                "rssi=%ldms(err=%d,status=%d,val=%d) lq=%ldms(err=%d,status=%d,val=%u) "
                "fcc=%ldms(err=%d,status=%d,val=%u) "
                "txp=%ldms(err=%d,status=%d,val=%d) "
                "afh=%ldms(err=%d,status=%d,mode=%u,ch=%u) "
                "pmu_err=%d pmu_a14=0x%08x pmu_a15=0x%08x pmu_a16=0x%08x aon_a53=0x%08x\n",
                jiffies_to_msecs(jiffies - ref_jiffies), outstanding,
                handle, mode, state, cmd_tx_delta, byte_tx_delta, cmd_cnt,
                ver_ms, ver_err, ver_status, hci_ver, lmp_ver,
                lmp_manufacturer,
                rssi_ms, rssi_err, rssi_status, rssi,
                lq_ms, lq_err, lq_status, lq,
                fcc_ms, fcc_err, fcc_status, fcc,
                txp_ms, txp_err, txp_status, tx_power,
                afh_ms, afh_err, afh_status, afh_mode, afh_ch,
                pmu_err, pmu[0], pmu[1], pmu[2], pmu[3]);

requeue:
    if (READ_ONCE(u->probe_enabled) && READ_ONCE(u->probe_wq))
        queue_delayed_work(u->probe_wq, &u->gap_probe_work,
                           msecs_to_jiffies(1000));
}

/* ldisc callbacks */
static int aml_bt_uart_ldisc_open(struct tty_struct *tty)
{
    if (!aml_bt_uart_global)
        return -ENODEV;

    tty->disc_data = aml_bt_uart_global;
    /*
     * tty_set_termios_ldisc() resets receive_room to 0 before calling
     * ldisc open.  Without restoring it the tty core clamps every
     * receive_buf() call to 0 bytes and no boot-ROM reply is ever seen.
     */
    tty->receive_room = 65536;
    tty_driver_flush_buffer(tty);
    return 0;
}

static void aml_bt_uart_ldisc_close(struct tty_struct *tty)
{
    tty->disc_data = NULL;
}

static void aml_bt_uart_ldisc_recv_buf(struct tty_struct *tty,
                                       const unsigned char *cp,
                                       const char *fp, int count)
{
    struct aml_bt_uart *u = tty->disc_data;

    if (!u)
        return;

    aml_bt_uart_rx_bytes(u, cp, count);
    tty_unthrottle(tty);
}

static void aml_bt_uart_ldisc_write_wakeup(struct tty_struct *tty)
{
    struct aml_bt_uart *u = tty->disc_data;

    if (!u || READ_ONCE(u->tty) != tty)
        return;

    clear_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);
    schedule_work(&u->tx_work);
}

static int aml_bt_uart_ldisc_recv_buf2(struct tty_struct *tty,
                                       const unsigned char *cp,
                                       const char *fp, int count)
{
    aml_bt_uart_ldisc_recv_buf(tty, cp, fp, count);
    return count;
}

static struct tty_ldisc_ops aml_bt_uart_ldisc_ops = {
    .owner = THIS_MODULE,
    .name = "aml_bt_uart",
    .num = AML_BT_UART_LDISC,
    .open = aml_bt_uart_ldisc_open,
    .close = aml_bt_uart_ldisc_close,
    .receive_buf = aml_bt_uart_ldisc_recv_buf,
    .receive_buf2 = aml_bt_uart_ldisc_recv_buf2,
    .write_wakeup = aml_bt_uart_ldisc_write_wakeup,
};

static void aml_bt_uart_tx_pkt_complete(struct aml_bt_uart *u, int pkt_type)
{
    struct hci_dev *hdev = READ_ONCE(u->hdev);

    if (!hdev)
        return;

    switch (pkt_type) {
    case HCI_COMMAND_PKT:
        hdev->stat.cmd_tx++;
        break;
    case HCI_ACLDATA_PKT:
        hdev->stat.acl_tx++;
        break;
    case HCI_SCODATA_PKT:
        hdev->stat.sco_tx++;
        break;
    }
}

/*
 * Model the write side on hci_ldisc.c: a full tty transmit ring must not
 * make us drop the rest of an HCI packet.  Keep the partially written skb
 * and resume from the TTY write-wakeup callback.
 */
static void aml_bt_uart_tx_work(struct work_struct *work)
{
    struct aml_bt_uart *u =
        container_of(work, struct aml_bt_uart, tx_work);
    struct tty_struct *tty = READ_ONCE(u->tty);
    struct hci_dev *hdev;

    if (!tty || !tty->ops || !tty->ops->write)
        return;

    for (;;) {
        struct sk_buff *skb = u->tx_skb;
        bool new_skb = false;
        int ret;

        if (!skb) {
            skb = skb_dequeue(&u->tx_queue);
            if (!skb)
                break;
            u->tx_skb = skb;
            new_skb = true;
        }

        if (new_skb && READ_ONCE(acl_pace_ms) &&
            hci_skb_pkt_type(skb) == HCI_ACLDATA_PKT) {
            unsigned long next = READ_ONCE(u->acl_pace_next_jiffies);

            while (time_before(jiffies, next)) {
                unsigned long remain = next - jiffies;

                msleep(jiffies_to_msecs(remain) + 1);
                if (READ_ONCE(u->tty) != tty)
                    return;
                next = READ_ONCE(u->acl_pace_next_jiffies);
            }
        }

        set_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);
        ret = tty->ops->write(tty, skb->data, skb->len);
        if (ret < 0) {
            u->tx_skb = NULL;
            kfree_skb(skb);
            continue;
        }

        if (ret == 0) {
            u->tx_zero_writes++;
            u->tx_stall_jiffies = jiffies;
        } else {
            hdev = READ_ONCE(u->hdev);
            if (hdev)
                hdev->stat.byte_tx += ret;
            skb_pull(skb, ret);
            if (skb->len) {
                u->tx_partial_writes++;
                u->tx_stall_jiffies = jiffies;
            }
        }

        if (skb->len)
            break;

        if (hci_skb_pkt_type(skb) == HCI_ACLDATA_PKT) {
            u->tx_acl_done++;
            u->last_acl_tx_jiffies = jiffies;
            if (READ_ONCE(acl_pace_ms))
                WRITE_ONCE(u->acl_pace_next_jiffies,
                           jiffies + msecs_to_jiffies(READ_ONCE(acl_pace_ms)));
        }
        aml_bt_uart_tx_pkt_complete(u, hci_skb_pkt_type(skb));
        u->tx_skb = NULL;
        kfree_skb(skb);
    }
}

static void aml_bt_uart_keepalive_work(struct work_struct *work)
{
    struct aml_bt_uart *u = container_of(to_delayed_work(work),
                                         struct aml_bt_uart,
                                         keepalive_work);
    struct hci_dev *hdev = READ_ONCE(u->hdev);
    unsigned int interval = READ_ONCE(keepalive_ms);

    if (!interval || !READ_ONCE(u->probe_enabled) || !hdev ||
        !test_bit(HCI_UP, &hdev->flags))
        return;

    if (atomic_read(&hdev->cmd_cnt) > 0) {
        struct sk_buff *skb;

        skb = aml_bt_uart_cmd_sync(hdev, HCI_OP_READ_LOCAL_VERSION, NULL, 0,
                                   50);
        if (!IS_ERR(skb))
            kfree_skb(skb);
    }

    if (READ_ONCE(u->probe_enabled) && READ_ONCE(u->probe_wq) &&
        READ_ONCE(keepalive_ms))
        queue_delayed_work(u->probe_wq, &u->keepalive_work,
                           msecs_to_jiffies(READ_ONCE(keepalive_ms)));
}

static int aml_bt_uart_hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool aml_bt_uart_mac_token_match(const char *s, size_t len,
                                        const bdaddr_t *addr)
{
    u8 mac[6];
    int i;

    if (len != 17)
        return false;

    for (i = 0; i < 6; i++) {
        int hi = aml_bt_uart_hexval(s[i * 3]);
        int lo = aml_bt_uart_hexval(s[i * 3 + 1]);

        if (hi < 0 || lo < 0)
            return false;
        if (i < 5 && s[i * 3 + 2] != ':' && s[i * 3 + 2] != '-')
            return false;
        mac[i] = (hi << 4) | lo;
    }

    for (i = 0; i < 6; i++) {
        if (addr->b[i] != mac[5 - i])
            return false;
    }

    return true;
}

static bool aml_bt_uart_static_addr_br_only(const bdaddr_t *addr)
{
    const char *list = READ_ONCE(br_only_addrs);
    const char *p;

    if (!list || !*list)
        return false;

    p = list;
    while (*p) {
        const char *start;

        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n')
            p++;
        start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '\n')
            p++;
        if (p > start &&
            aml_bt_uart_mac_token_match(start, p - start, addr))
            return true;
    }

    return false;
}

static bool aml_bt_uart_addr_br_only(struct aml_bt_uart *u,
                                     const bdaddr_t *addr)
{
    unsigned long flags;
    bool found;

    if (aml_bt_uart_static_addr_br_only(addr))
        return true;
    if (!u)
        return false;

    spin_lock_irqsave(&u->track_lock, flags);
    found = aml_bt_uart_learned_br_lookup_locked(u, addr);
    spin_unlock_irqrestore(&u->track_lock, flags);
    return found;
}

static void aml_bt_uart_fixup_create_conn(struct aml_bt_uart *u,
                                          struct hci_dev *hdev,
                                          struct sk_buff *skb)
{
    struct hci_cp_create_conn *cp;
    u16 pkt_type;

    if (hci_skb_pkt_type(skb) != HCI_COMMAND_PKT ||
        skb->len < HCI_COMMAND_HDR_SIZE + sizeof(*cp))
        return;

    if (get_unaligned_le16(skb->data) != HCI_OP_CREATE_CONN)
        return;

    cp = (struct hci_cp_create_conn *)(skb->data + HCI_COMMAND_HDR_SIZE);
    if (!aml_bt_uart_addr_br_only(u, &cp->bdaddr))
        return;

    pkt_type = (hdev->pkt_type | AML_BT_EDR_DISABLE_MASK) & ACL_PTYPE_MASK;
    cp->pkt_type = cpu_to_le16(pkt_type);
    aml_bt_info(u->bt, "br_only: %pMR uses BR-only (pkt_type=0x%04x)\n",
                &cp->bdaddr, pkt_type);
}

static void aml_bt_uart_role_work(struct work_struct *work)
{
    struct aml_bt_uart *u = container_of(to_delayed_work(work),
                                         struct aml_bt_uart, role_work);
    struct hci_dev *hdev = READ_ONCE(u->hdev);
    struct hci_conn *conn;
    u16 ptype_handles[4];
    unsigned int ptype_count = 0;
    unsigned int i;

    if ((!force_central && !READ_ONCE(br_only) &&
         !READ_ONCE(br_only_addrs) && !READ_ONCE(auto_br_only)) ||
        !hdev || !test_bit(HCI_UP, &hdev->flags))
        return;

    hci_dev_lock(hdev);
    list_for_each_entry(conn, &hdev->conn_hash.list, list) {
        bool conn_br_only;

        if (conn->type != ACL_LINK || !conn->handle)
            continue;

        conn_br_only = READ_ONCE(br_only) ||
                       aml_bt_uart_addr_br_only(u, &conn->dst);
        if (conn_br_only && ptype_count < ARRAY_SIZE(ptype_handles))
            ptype_handles[ptype_count++] = conn->handle;

        if (!force_central || conn->role != HCI_ROLE_SLAVE ||
            test_bit(HCI_CONN_RSWITCH_PEND, &conn->flags) ||
            READ_ONCE(u->role_retries) >= 10)
            continue;

        WRITE_ONCE(u->role_retries, READ_ONCE(u->role_retries) + 1);
        aml_bt_info(u->bt,
                    "requesting central role for ACL handle 0x%04x (attempt %u)\n",
                    conn->handle, READ_ONCE(u->role_retries));
        hci_conn_switch_role(conn, HCI_ROLE_MASTER);
    }
    hci_dev_unlock(hdev);

    for (i = 0; i < ptype_count; i++) {
        struct hci_cp_change_conn_ptype cp = {
            .handle = cpu_to_le16(ptype_handles[i]),
            .pkt_type = cpu_to_le16((hdev->pkt_type |
                                     AML_BT_EDR_DISABLE_MASK) &
                                    ACL_PTYPE_MASK),
        };
        struct sk_buff *skb;

        aml_bt_info(u->bt,
                    "br_only: restricting ACL handle 0x%04x (pkt_type=0x%04x)\n",
                    ptype_handles[i], le16_to_cpu(cp.pkt_type));
        skb = aml_bt_uart_cmd_sync_ev(hdev, HCI_OP_CHANGE_CONN_PTYPE,
                                      &cp, sizeof(cp), HCI_EV_CMD_STATUS,
                                      2000);
        if (IS_ERR(skb))
            aml_bt_warn(u->bt,
                        "br_only: Change Conn Pkt Type failed for handle 0x%04x: %ld\n",
                        ptype_handles[i], PTR_ERR(skb));
        else
            kfree_skb(skb);
    }
}

static int aml_bt_uart_hdev_open(struct hci_dev *hdev)
{
    struct aml_bt_uart *u = hci_get_drvdata(hdev);

    if (u)
        aml_bt_uart_clear_acl_tracks(u);

    if (br_only) {
        hdev->pkt_type |= AML_BT_EDR_DISABLE_MASK;
        if (u)
            aml_bt_info(u->bt,
                        "br_only: EDR disabled (pkt_type=0x%04x)\n",
                        hdev->pkt_type);
    }

    if (u && (READ_ONCE(gap_probe_ms) || READ_ONCE(keepalive_ms)) &&
        READ_ONCE(u->probe_wq)) {
        WRITE_ONCE(u->probe_enabled, true);
        if (READ_ONCE(gap_probe_ms))
            queue_delayed_work(u->probe_wq, &u->gap_probe_work,
                               msecs_to_jiffies(1000));
        if (READ_ONCE(keepalive_ms))
            queue_delayed_work(u->probe_wq, &u->keepalive_work,
                               msecs_to_jiffies(READ_ONCE(keepalive_ms)));
    }

    return 0;
}

static void aml_bt_uart_tx_reset(struct aml_bt_uart *u)
{
    struct tty_struct *tty = READ_ONCE(u->tty);

    if (tty)
        clear_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);

    cancel_work_sync(&u->tx_work);
    WRITE_ONCE(u->acl_pace_next_jiffies, 0);

    if (u->tx_skb) {
        kfree_skb(u->tx_skb);
        u->tx_skb = NULL;
    }
    skb_queue_purge(&u->tx_queue);
}

static int aml_bt_uart_hdev_close(struct hci_dev *hdev)
{
    struct aml_bt_uart *u = hci_get_drvdata(hdev);

    if (u) {
        /*
         * Do not flush gap_probe_work here: hci_dev_do_close() holds
         * hdev->req_lock while calling this callback, and the probe work
         * may be waiting for that lock.  Disable it and let the owner
         * (stop/unregister) cancel and destroy it after close returns.
         */
        WRITE_ONCE(u->probe_enabled, false);
        aml_bt_uart_clear_acl_tracks(u);
        aml_bt_uart_tx_reset(u);
    }

    return 0;
}

static int aml_bt_uart_hdev_flush(struct hci_dev *hdev)
{
    struct aml_bt_uart *u = hci_get_drvdata(hdev);

    if (u) {
        struct tty_struct *tty = READ_ONCE(u->tty);

        aml_bt_uart_tx_reset(u);
        if (tty)
            tty_driver_flush_buffer(tty);
    }

    return 0;
}

static int aml_bt_uart_queue_skb(struct aml_bt_uart *u, struct sk_buff *skb)
{
    u8 pkt_type = hci_skb_pkt_type(skb);

    if (pkt_type == HCI_ACLDATA_PKT && skb->len >= 2) {
        u16 handle = get_unaligned_le16(skb->data) & 0x0fff;

        WRITE_ONCE(u->last_acl_handle, handle);
        aml_bt_uart_track_tx(u, handle);
    }
    skb_push(skb, 1);
    skb->data[0] = pkt_type;

    skb_queue_tail(&u->tx_queue, skb);
    schedule_work(&u->tx_work);
    return 0;
}

static int aml_bt_uart_hdev_send(struct hci_dev *hdev, struct sk_buff *skb)
{
    struct aml_bt_uart *u = hci_get_drvdata(hdev);

    if (!u || !READ_ONCE(u->tty)) {
        kfree_skb(skb);
        return -ENODEV;
    }

    aml_bt_uart_fixup_create_conn(u, hdev, skb);
    return aml_bt_uart_queue_skb(u, skb);
}

static int aml_bt_uart_dev_send_15p4(struct aml_bt_dev *dev,
                                     struct sk_buff *skb)
{
    struct aml_bt_uart *u = aml_bt_uart_global;

    if (!u || u->bt != dev || !READ_ONCE(u->tty)) {
        kfree_skb(skb);
        return -ENODEV;
    }
    return aml_bt_uart_queue_skb(u, skb);
}

static void aml_bt_uart_set_termios(struct aml_bt_uart *u, unsigned int baud,
                                    bool flow)
{
    struct ktermios ktermios;

    if (!u->tty)
        return;

    down_read(&u->tty->termios_rwsem);
    ktermios = u->tty->termios;
    up_read(&u->tty->termios_rwsem);

    if (flow)
        ktermios.c_cflag |= CRTSCTS;
    else
        ktermios.c_cflag &= ~CRTSCTS;
    ktermios.c_cflag &= ~CBAUD;
    tty_termios_encode_baud_rate(&ktermios, baud, baud);
    tty_set_termios(u->tty, &ktermios);
}

static void aml_bt_uart_raw_termios(struct aml_bt_uart *u)
{
    struct ktermios ktermios;

    down_read(&u->tty->termios_rwsem);
    ktermios = u->tty->termios;
    up_read(&u->tty->termios_rwsem);

    ktermios.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
                          INLCR | IGNCR | ICRNL | IXON);
    ktermios.c_oflag &= ~OPOST;
    ktermios.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    ktermios.c_cflag &= ~(CSIZE | PARENB);
    ktermios.c_cflag |= CS8 | CLOCAL | CREAD;
    if (flow_control)
        ktermios.c_cflag |= CRTSCTS;
    else
        ktermios.c_cflag &= ~CRTSCTS;
    ktermios.c_cflag &= ~CBAUD;
    tty_termios_encode_baud_rate(&ktermios, AML_BT_UART_BAUD_INIT,
                                 AML_BT_UART_BAUD_INIT);
    tty_set_termios(u->tty, &ktermios);
}

/*
 * Synchronous HCI vendor command exchange used during boot ROM setup.
 * Returns 0 only when a Command Complete event for @opcode with status
 * 0x00 is received.
 */
static int aml_bt_uart_sync_xchg(struct aml_bt_uart *u, u16 opcode,
                                 const void *param, u8 plen)
{
    u8 frame[AML_BT_UART_CMD_MAX];
    unsigned long timeout;
    int ret;

    if (4 + plen > sizeof(frame))
        return -EINVAL;

    u->evt_len = 0;
    memset(u->evt_buf, 0, sizeof(u->evt_buf));
    reinit_completion(&u->evt_complete);
    WRITE_ONCE(u->pending_opcode, opcode);
    WRITE_ONCE(u->sync_active, true);

    frame[0] = HCI_COMMAND_PKT;
    frame[1] = opcode & 0xff;
    frame[2] = opcode >> 8;
    frame[3] = plen;
    if (plen && param)
        memcpy(frame + 4, param, plen);

    ret = aml_bt_uart_tty_write(u, frame, 4 + plen);
    if (ret)
        goto done;

    timeout = wait_for_completion_timeout(&u->evt_complete,
                                          msecs_to_jiffies(AML_BT_UART_SYNC_TIMEOUT_MS));
    if (!timeout) {
        aml_bt_warn(u->bt,
                    "TCI/HCI opcode 0x%04x timeout (tx=%llu rx=%u pkts=%u active=%d type=0x%02x need=%u pos=%u buf=%u)\n",
                    opcode, u->tx_bytes, u->rx_bytes, u->rx_packets,
                    u->rx_active, u->rx_type, u->rx_need, u->rx_pos,
                    u->tty ? tty_chars_in_buffer(u->tty) : 0);
        ret = -ETIMEDOUT;
        goto done;
    }

    if (u->evt_len < 6 || u->evt_buf[0] != HCI_EV_CMD_COMPLETE) {
        aml_bt_warn(u->bt, "opcode 0x%04x: unexpected event 0x%02x len %u\n",
                    opcode, u->evt_buf[0], u->evt_len);
        ret = -EIO;
        goto done;
    }

    if ((u->evt_buf[3] | (u->evt_buf[4] << 8)) != opcode) {
        aml_bt_warn(u->bt,
                    "opcode 0x%04x: command complete mismatch 0x%02x%02x\n",
                    opcode, u->evt_buf[4], u->evt_buf[3]);
        ret = -EIO;
        goto done;
    }

    if (u->evt_buf[5] != 0x00) {
        aml_bt_warn(u->bt, "opcode 0x%04x failed: status 0x%02x\n",
                    opcode, u->evt_buf[5]);
        ret = -EIO;
        goto done;
    }

    ret = 0;

done:
    WRITE_ONCE(u->sync_active, false);
    return ret;
}

static int aml_bt_uart_tci_write_reg(struct aml_bt_uart *u, u32 addr, u32 val)
{
    u8 params[8];

    put_unaligned_le32(addr, params);
    put_unaligned_le32(val, params + 4);
    return aml_bt_uart_sync_xchg(u, TCI_WRITE_REG, params, sizeof(params));
}

static int aml_bt_uart_tci_read_reg(struct aml_bt_uart *u, u32 addr)
{
    u8 params[4];

    put_unaligned_le32(addr, params);
    return aml_bt_uart_sync_xchg(u, TCI_READ_REG, params, sizeof(params));
}

static int aml_bt_uart_download_block(struct aml_bt_uart *u, u32 addr,
                                      const u8 *data, u32 len)
{
    u8 params[4 + RW_OPERATION_SIZE];
    int ret;

    while (len) {
        u32 chunk = min_t(u32, len, RW_OPERATION_SIZE);

        put_unaligned_le32(addr, params);
        memcpy(params + 4, data, chunk);

        ret = aml_bt_uart_sync_xchg(u, TCI_DOWNLOAD_BT_FW, params,
                                    4 + chunk);
        if (ret)
            return ret;

        addr += chunk;
        data += chunk;
        len -= chunk;
    }

    return 0;
}

static const char *aml_bt_uart_fw_name(enum aml_bt_platform platform)
{
    switch (platform) {
    case AML_BT_W1U:
        return "aml/w1u_bt_fw_uart.bin";
    case AML_BT_W2:
        return "aml/w2_bt_fw_uart.bin";
    case AML_BT_W2L:
        return "aml/w2l_bt_15p4_fw_uart.bin";
    case AML_BT_W1:
    default:
        return "aml/w1_bt_fw_uart.bin";
    }
}

static u32 aml_bt_uart_rom_size(enum aml_bt_platform platform)
{
    return platform == AML_BT_W2L ? W2L_ICCM_ROM_SIZE : W1_ICCM_ROM_SIZE;
}

static int aml_bt_uart_download_fw(struct aml_bt_uart *u)
{
    const struct firmware *fw;
    const char *name = aml_bt_uart_fw_name(u->bt->platform);
    const u8 *iccm, *dccm;
    u32 rom_size = aml_bt_uart_rom_size(u->bt->platform);
    u32 hdr_size = (u->bt->platform == AML_BT_W1U) ? 12 : 8;
    u32 iccm_total, dccm_size, add_size = 0, iccm_len, need;
    int ret;

    ret = request_firmware(&fw, name, u->dev);
    if (ret) {
        aml_bt_err(u->bt, "request_firmware(%s) failed: %d\n", name, ret);
        return ret;
    }

    if (fw->size < 8) {
        aml_bt_err(u->bt, "firmware %s too small: %zu\n", name, fw->size);
        ret = -EINVAL;
        goto out;
    }

    iccm_total = get_unaligned_le32(fw->data);
    if (u->bt->platform == AML_BT_W1U) {
        if (fw->size < 12) {
            aml_bt_err(u->bt, "firmware %s too small: %zu\n",
                       name, fw->size);
            ret = -EINVAL;
            goto out;
        }
        add_size = get_unaligned_le32(fw->data + 4);
        dccm_size = get_unaligned_le32(fw->data + 8);
        /*
         * Compatibility with firmware files whose third word is the ROM
         * start instruction instead of a DCCM size: treat the file as an
         * 8-byte header with the second word as DCCM size.
         */
        if (dccm_size == W1U_ROM_START_CODE) {
            dccm_size = add_size;
            add_size = 0;
            hdr_size = 8;
        }
    } else {
        dccm_size = get_unaligned_le32(fw->data + 4);
    }

    iccm_len = iccm_total > rom_size ? iccm_total - rom_size : 0;
    need = hdr_size + iccm_total + add_size + dccm_size;
    if (fw->size < need) {
        aml_bt_err(u->bt, "firmware %s truncated: %zu < %u\n",
                   name, fw->size, need);
        ret = -EINVAL;
        goto out;
    }

    aml_bt_info(u->bt,
                "UART firmware %s: iccm=%#x add=%#x dccm=%#x size=%zu\n",
                name, iccm_len, add_size, dccm_size, fw->size);

    iccm = fw->data + hdr_size + rom_size;
    dccm = fw->data + hdr_size + iccm_total + add_size;

    ret = aml_bt_uart_download_block(u, ICCM_RAM_BASE + rom_size,
                                     iccm, iccm_len);
    if (ret) {
        aml_bt_err(u->bt, "ICCM download failed: %d\n", ret);
        goto out;
    }

    ret = aml_bt_uart_download_block(u, DCCM_RAM_BASE, dccm, dccm_size);
    if (ret)
        aml_bt_err(u->bt, "DCCM download failed: %d\n", ret);

out:
    release_firmware(fw);
    return ret;
}

static int aml_bt_uart_update_baudrate(struct aml_bt_uart *u)
{
    unsigned int baud = READ_ONCE(uart_baud);
    u8 params[8];
    int ret;

    if (baud < 1000000 || baud > 4000000)
        baud = AML_BT_UART_BAUD_OPER;

    put_unaligned_le32(0x00a30128, params);
    put_unaligned_le32((((40000000U / baud) - 1) & 0x0fffU) |
                       BIT(12) | BIT(13) | BIT(14), params + 4);

    ret = aml_bt_uart_sync_xchg(u, TCI_UPDATE_UART_BAUDRATE,
                                params, sizeof(params));
    if (ret)
        return ret;

    /* Match vendor flow: disable flow, switch baud, re-enable flow */
    aml_bt_uart_set_termios(u, AML_BT_UART_BAUD_INIT, false);
    aml_bt_uart_set_termios(u, baud, false);
    aml_bt_uart_set_termios(u, baud, flow_control);
    if (baud != AML_BT_UART_BAUD_OPER)
        aml_bt_info(u->bt, "UART operational baud rate override: %u\n", baud);

    /*
     * Legacy hciattach sends 00 00 00 01 for this register, i.e. bit24
     * (0x01000000), not bit0.  The boot ROM needs this RF/download-control
     * bit set before it accepts TCI_DOWNLOAD_BT_FW (0xfef3) blocks.
     */
    ret = aml_bt_uart_tci_write_reg(u, 0x00a70014, 0x01000000);
    if (ret)
        return ret;

    ret = aml_bt_uart_tci_write_reg(u, 0x00f03050, 0x00);
    if (ret)
        return ret;

    return aml_bt_uart_tci_read_reg(u, 0x00f03050);
}

static int aml_bt_uart_set_rf_params(struct aml_bt_uart *u)
{
    u32 reg = 0;

    if (u->antenna == 1)
        reg = 0x10000000;
    else if (u->antenna == 2)
        reg = 0x20000000;

    if (u->bt_sink == 1)
        reg |= BIT(25);

    return aml_bt_uart_tci_write_reg(u, 0x00f03040, reg);
}

static int aml_bt_uart_start_cpu(struct aml_bt_uart *u)
{
    u8 params[8];
    int ret;

    ret = aml_bt_uart_tci_write_reg(u, 0x00a7000c, 0x08000000);
    if (ret)
        return ret;

    put_unaligned_le32(0x00f03058, params);
    put_unaligned_le32(0x00000700, params + 4);
    ret = aml_bt_uart_sync_xchg(u, TCI_UPDATE_UART_BAUDRATE,
                                params, sizeof(params));
    if (ret)
        return ret;

    msleep(600);
    return 0;
}

static int aml_bt_uart_disable_event(struct aml_bt_uart *u)
{
    return aml_bt_uart_tci_write_reg(u, 0x00a70014, 0x00);
}

static int aml_bt_uart_send_default_wakeup(struct aml_bt_uart *u)
{
    static const u8 data[] = { 0x19, 0xff, 0x01, 0x0a, 0x0b };

    return aml_bt_uart_sync_xchg(u, HCI_VSC_WAKE_WRITE_DATA,
                                 data, sizeof(data));
}

static int aml_bt_uart_set_wakeup_params(struct aml_bt_uart *u)
{
    u8 params[255];
    u32 mask;
    u32 total = 0;
    u8 cnt = 0;
    int row;

    /* W1 has no 0xFC22 wakeup/APCF parameter block in the vendor flow. */
    if (u->bt->platform == AML_BT_W1)
        return 0;

    /*
     * Legacy hciattach: W1U uses Manfcnt + W1UManfData groups when Manfcnt is
     * non-zero, otherwise the default APCF payload.  W2/W2L always send the
     * hardcoded APCF payload; the config ManfData field is not used here.
     */
    if (u->bt->platform == AML_BT_W1U) {
        if (!u->bt->config.manf_cnt)
            return aml_bt_uart_send_default_wakeup(u);

        mask = u->bt->config.manf_cnt;
        for (row = 0; row < 16; row++) {
            const u8 *row_data = u->bt->config.w1u_manf_data[row];
            u32 group_len;

            if (!(mask & BIT(row)))
                continue;
            group_len = (u32)row_data[0] + 1;
            if (group_len > 16 || total + group_len + 1 > sizeof(params))
                break;
            memcpy(params + 1 + total, row_data, group_len);
            total += group_len;
            cnt++;
        }
        if (!cnt)
            return -EINVAL;
        params[0] = cnt;
        return aml_bt_uart_sync_xchg(u, HCI_VSC_WAKE_WRITE_DATA,
                                     params, 1 + total);
    }

    return aml_bt_uart_send_default_wakeup(u);
}

#define AML_BT_ADDR_DIR             "/etc/bluetooth/aml"
#define AML_BT_ADDR_PATH            "/etc/bluetooth/aml/bt_addr"
#define AML_BT_STORAGE_DIR          "/storage/.config"
#define AML_BT_ADDR_PATH_STORAGE    "/storage/.config/bt_addr"

static bool aml_bt_uart_valid_mac(const u8 addr[6])
{
    return !is_zero_ether_addr(addr) && !is_broadcast_ether_addr(addr) &&
           !is_multicast_ether_addr(addr);
}

static int aml_bt_uart_read_mac_file(const char *path, u8 addr[6])
{
    struct file *fp;
    char buf[32];
    loff_t pos = 0;
    ssize_t n;

    fp = filp_open(path, O_RDONLY, 0);
    if (IS_ERR(fp))
        return PTR_ERR(fp);

    n = kernel_read(fp, buf, sizeof(buf) - 1, &pos);
    filp_close(fp, NULL);
    if (n <= 0)
        return n < 0 ? (int)n : -EIO;

    buf[n] = '\0';
    if (sscanf(buf, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
               &addr[0], &addr[1], &addr[2],
               &addr[3], &addr[4], &addr[5]) != 6 ||
        !aml_bt_uart_valid_mac(addr))
        return -EINVAL;

    return 0;
}

static int aml_bt_uart_store_mac_file(const char *path, const u8 addr[6])
{
    struct file *fp;
    char buf[20];
    loff_t pos = 0;
    int len;
    ssize_t n;

    len = snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x\n",
                   addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    fp = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (IS_ERR(fp))
        return PTR_ERR(fp);

    n = kernel_write(fp, buf, len, &pos);
    filp_close(fp, NULL);
    if (n != len)
        return n < 0 ? (int)n : -EIO;

    return 0;
}

static bool aml_bt_uart_dir_exists(const char *path)
{
    struct path p;

    if (kern_path(path, LOOKUP_DIRECTORY, &p))
        return false;
    path_put(&p);
    return true;
}

static int aml_bt_uart_read_persisted_mac(u8 addr[6])
{
    if (!aml_bt_uart_read_mac_file(AML_BT_ADDR_PATH, addr))
        return 0;
    return aml_bt_uart_read_mac_file(AML_BT_ADDR_PATH_STORAGE, addr);
}

static int aml_bt_uart_persist_mac(const u8 addr[6])
{
    int ret = -ENOENT;

    if (aml_bt_uart_dir_exists(AML_BT_ADDR_DIR)) {
        ret = aml_bt_uart_store_mac_file(AML_BT_ADDR_PATH, addr);
        if (!ret)
            return 0;
    }
    if (aml_bt_uart_dir_exists(AML_BT_STORAGE_DIR)) {
        ret = aml_bt_uart_store_mac_file(AML_BT_ADDR_PATH_STORAGE, addr);
        if (!ret)
            return 0;
    }
    return ret;
}

static int aml_bt_uart_read_efuse_mac(struct aml_bt_uart *u, u8 addr[6])
{
    int (*efuse_get)(struct aml_bt_dev *, u8 *) =
        symbol_get(aml_bt_sdio_w1_read_efuse_mac);
    int ret;

    if (!efuse_get)
        return -ENODEV;

    ret = efuse_get(u->bt, addr);
    symbol_put(aml_bt_sdio_w1_read_efuse_mac);
    return ret;
}

static int aml_bt_uart_set_bdaddr(struct aml_bt_uart *u)
{
    u8 addr[6];
    u8 params[6];
    int ret;

    if (u->bt->config.mac[0] || u->bt->config.mac[1] ||
        u->bt->config.mac[2] || u->bt->config.mac[3] ||
        u->bt->config.mac[4] || u->bt->config.mac[5]) {
        memcpy(addr, u->bt->config.mac, sizeof(addr));
        aml_bt_info(u->bt, "BD address from config: %pM\n", addr);
    } else if (!aml_bt_uart_read_efuse_mac(u, addr)) {
        aml_bt_info(u->bt, "BD address from eFuse: %pM\n", addr);
    } else if (!aml_bt_uart_read_persisted_mac(addr)) {
        aml_bt_info(u->bt, "BD address from persistent file: %pM\n", addr);
    } else {
        get_random_bytes(addr, sizeof(addr));
        addr[0] = 0x22;
        addr[1] = 0x22;
        addr[0] &= 0xfe;
        addr[0] |= 0x02;
        ret = aml_bt_uart_persist_mac(addr);
        if (ret)
            aml_bt_warn(u->bt,
                        "Generated BD address %pM but persist failed: %d\n",
                        addr, ret);
        else
            aml_bt_info(u->bt, "Generated and persisted BD address: %pM\n",
                        addr);
    }

    params[0] = addr[5];
    params[1] = addr[4];
    params[2] = addr[3];
    params[3] = addr[2];
    params[4] = addr[1];
    params[5] = addr[0];

    return aml_bt_uart_sync_xchg(u, HCI_VSC_WRITE_BD_ADDR, params,
                                 sizeof(params));
}

static void aml_bt_uart_trigger_w1u_stpbt(void)
{
    struct file *f;

    f = filp_open("/dev/stpbt", O_RDWR, 0);
    if (IS_ERR(f))
        return;
    filp_close(f, NULL);
}

static int aml_bt_uart_fw_init(struct aml_bt_uart *u)
{
    int ret;

    ret = aml_bt_uart_update_baudrate(u);
    if (ret) {
        aml_bt_err(u->bt, "UART baudrate update failed: %d\n", ret);
        return ret;
    }

    /*
     * Legacy hciattach updates the baud rate before opening /dev/stpbt to
     * download the W1U SDIO ADD patch, and only then downloads the UART
     * firmware.  Transports with an SDIO ADD patch install uart_prepare.
     */
    if (u->bt->uart_prepare) {
        ret = u->bt->uart_prepare(u->bt);
        if (ret) {
            aml_bt_err(u->bt, "UART pre-firmware prepare failed: %d\n",
                       ret);
            return ret;
        }
    } else if (u->bt->platform == AML_BT_W1U) {
        aml_bt_uart_trigger_w1u_stpbt();
    }

    ret = aml_bt_uart_download_fw(u);
    if (ret)
        return ret;

    ret = aml_bt_uart_disable_event(u);
    if (ret) {
        aml_bt_err(u->bt, "disable_event failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_uart_set_rf_params(u);
    if (ret) {
        aml_bt_err(u->bt, "set_rf_params failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_uart_start_cpu(u);
    if (ret) {
        aml_bt_err(u->bt, "start_cpu failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_uart_set_bdaddr(u);
    if (ret) {
        aml_bt_err(u->bt, "set_bdaddr failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_uart_set_wakeup_params(u);
    if (ret) {
        aml_bt_err(u->bt, "set_wakeup_params failed: %d\n", ret);
        return ret;
    }

    ret = aml_bt_uart_sync_xchg(u, HCI_OP_RESET, NULL, 0);
    if (ret) {
        aml_bt_err(u->bt, "HCI reset failed: %d\n", ret);
        return ret;
    }

    aml_bt_info(u->bt, "UART HCI firmware initialized\n");
    return 0;
}

static int aml_bt_uart_open_tty(struct aml_bt_uart *u)
{
    struct tty_struct *tty;
    dev_t devt;
    int ret;

    ret = tty_dev_name_to_number(AML_BT_UART_TTY_NAME, &devt);
    if (ret) {
        aml_bt_err(u->bt, "tty %s not found: %d\n",
                   AML_BT_UART_TTY_NAME, ret);
        return ret;
    }

    tty = tty_kopen_exclusive(devt);
    if (IS_ERR(tty))
        return PTR_ERR(tty);

    if (tty->ops->open) {
        ret = tty->ops->open(tty, NULL);
        if (ret) {
            tty_unlock(tty);
            tty_kclose(tty);
            return ret;
        }
    }

    clear_bit(TTY_HUPPED, &tty->flags);
    tty_unlock(tty);

    u->tty = tty;
    aml_bt_uart_raw_termios(u);

    ret = tty_set_ldisc(tty, AML_BT_UART_LDISC);
    if (ret) {
        aml_bt_err(u->bt, "failed to set UART ldisc: %d\n", ret);
        tty_lock(tty);
        if (tty->ops->close)
            tty->ops->close(tty, NULL);
        tty_unlock(tty);
        tty_kclose(tty);
        u->tty = NULL;
        return ret;
    }

    tty_driver_flush_buffer(tty);
    tty_ldisc_flush(tty);

    aml_bt_info(u->bt, "UART %s opened for HCI\n", AML_BT_UART_TTY_NAME);
    return 0;
}

static void aml_bt_uart_close_tty(struct aml_bt_uart *u)
{
    if (!u->tty)
        return;

    tty_set_ldisc(u->tty, N_TTY);

    tty_lock(u->tty);
    if (u->tty->ops->close)
        u->tty->ops->close(u->tty, NULL);
    tty_unlock(u->tty);

    tty_kclose(u->tty);
    u->tty = NULL;
}

static int aml_bt_uart_register_hdev(struct aml_bt_uart *u)
{
    struct hci_dev *hdev;
    int ret;

    hdev = hci_alloc_dev();
    if (!hdev)
        return -ENOMEM;

    hdev->bus = HCI_UART;
    hdev->dev_type = HCI_PRIMARY;
    hci_set_drvdata(hdev, u);
    /*
     * hci_uart sets HCI_QUIRK_RESET_ON_CLOSE by default when userspace
     * (hciattach) has already reset the controller.  We also reset the
     * controller at the end of aml_bt_uart_fw_init(), so skip the extra
     * HCI Reset during hci_dev_open() to match the legacy init sequence.
     */
    set_bit(HCI_QUIRK_RESET_ON_CLOSE, &hdev->quirks);
    hdev->open = aml_bt_uart_hdev_open;
    hdev->close = aml_bt_uart_hdev_close;
    hdev->flush = aml_bt_uart_hdev_flush;
    hdev->send = aml_bt_uart_hdev_send;
    if (force_central)
        hdev->link_mode |= HCI_LM_MASTER;
    SET_HCIDEV_DEV(hdev, u->dev);

    ret = hci_register_dev(hdev);
    if (ret) {
        aml_bt_err(u->bt, "failed to register UART HCI device: %d\n", ret);
        hci_free_dev(hdev);
        return ret;
    }

    u->hdev = hdev;
    aml_bt_info(u->bt, "Registered UART HCI device: %s\n", hdev->name);
    return 0;
}

bool aml_bt_uart_ready(void)
{
    return aml_bt_uart_global != NULL;
}
EXPORT_SYMBOL_GPL(aml_bt_uart_ready);

int aml_bt_uart_start(struct aml_bt_dev *dev)
{
    struct aml_bt_uart *u;
    int ret;

    if (!dev)
        return -EINVAL;

    if (aml_bt_uart_global)
        return -EBUSY;

    u = kzalloc(sizeof(*u), GFP_KERNEL);
    if (!u)
        return -ENOMEM;

    u->dev = dev->dev;
    u->bt = dev;
    u->antenna = antenna_override >= 0 ? antenna_override : dev->config.antenna;
    u->bt_sink = bt_sink_override >= 0 ? bt_sink_override : dev->config.bt_sink;
    if (antenna_override >= 0 || bt_sink_override >= 0)
        aml_bt_info(u->bt, "UART RF override: antenna=%u bt_sink=%u\n",
                    u->antenna, u->bt_sink);
    init_completion(&u->evt_complete);
    spin_lock_init(&u->track_lock);
    skb_queue_head_init(&u->tx_queue);
    INIT_WORK(&u->tx_work, aml_bt_uart_tx_work);
    INIT_DELAYED_WORK(&u->gap_probe_work, aml_bt_uart_gap_probe_work);
    INIT_DELAYED_WORK(&u->keepalive_work, aml_bt_uart_keepalive_work);
    INIT_DELAYED_WORK(&u->role_work, aml_bt_uart_role_work);
    INIT_DELAYED_WORK(&u->auto_br_work, aml_bt_uart_auto_br_work);
    u->probe_wq = alloc_ordered_workqueue("aml_bt_uart_probe", 0);
    if (!u->probe_wq) {
        kfree(u);
        return -ENOMEM;
    }

    aml_bt_uart_global = u;
    dev->send_15p4 = aml_bt_uart_dev_send_15p4;
    aml_bt_coex_init(dev);

    ret = aml_bt_uart_open_tty(u);
    if (ret)
        goto err;

    ret = aml_bt_uart_fw_init(u);
    if (ret)
        goto err_tty;

    ret = aml_bt_uart_register_hdev(u);
    if (ret)
        goto err_tty;

    return 0;

err_tty:
    aml_bt_uart_close_tty(u);
err:
    aml_bt_uart_global = NULL;
    if (dev->send_15p4 == aml_bt_uart_dev_send_15p4)
        dev->send_15p4 = NULL;
    WRITE_ONCE(u->probe_enabled, false);
    cancel_delayed_work_sync(&u->gap_probe_work);
    cancel_delayed_work_sync(&u->keepalive_work);
    cancel_delayed_work_sync(&u->role_work);
    cancel_delayed_work_sync(&u->auto_br_work);
    destroy_workqueue(u->probe_wq);
    WRITE_ONCE(u->probe_wq, NULL);
    kfree(u);
    return ret;
}
EXPORT_SYMBOL_GPL(aml_bt_uart_start);

void aml_bt_uart_stop(void)
{
    struct aml_bt_uart *u = aml_bt_uart_global;

    if (!u)
        return;

    aml_bt_uart_global = NULL;
    if (u->bt && u->bt->send_15p4 == aml_bt_uart_dev_send_15p4)
        u->bt->send_15p4 = NULL;

    aml_bt_uart_tx_reset(u);

    WRITE_ONCE(u->probe_enabled, false);

    if (u->hdev) {
        hci_unregister_dev(u->hdev);
        cancel_delayed_work_sync(&u->gap_probe_work);
        cancel_delayed_work_sync(&u->keepalive_work);
        cancel_delayed_work_sync(&u->role_work);
        cancel_delayed_work_sync(&u->auto_br_work);
        if (u->probe_wq) {
            destroy_workqueue(u->probe_wq);
            WRITE_ONCE(u->probe_wq, NULL);
        }
        hci_free_dev(u->hdev);
        u->hdev = NULL;
    } else if (u->probe_wq) {
        cancel_delayed_work_sync(&u->gap_probe_work);
        cancel_delayed_work_sync(&u->keepalive_work);
        cancel_delayed_work_sync(&u->role_work);
        cancel_delayed_work_sync(&u->auto_br_work);
        destroy_workqueue(u->probe_wq);
        WRITE_ONCE(u->probe_wq, NULL);
    }

    aml_bt_uart_close_tty(u);

    kfree(u);
}
EXPORT_SYMBOL_GPL(aml_bt_uart_stop);

static int __init aml_bt_uart_init(void)
{
    int ret;

    ret = tty_register_ldisc(&aml_bt_uart_ldisc_ops);
    if (ret) {
        pr_err("aml_bt_uart: failed to register ldisc %d: %d\n",
               AML_BT_UART_LDISC, ret);
        return ret;
    }

    return 0;
}

static void __exit aml_bt_uart_exit(void)
{
    aml_bt_uart_stop();
    tty_unregister_ldisc(&aml_bt_uart_ldisc_ops);
}

module_init(aml_bt_uart_init);
module_exit(aml_bt_uart_exit);

MODULE_FIRMWARE("aml/w1_bt_fw_uart.bin");
MODULE_FIRMWARE("aml/w1u_bt_fw_uart.bin");
MODULE_FIRMWARE("aml/w2_bt_fw_uart.bin");
MODULE_FIRMWARE("aml/w2l_bt_15p4_fw_uart.bin");
MODULE_DESCRIPTION("Amlogic Bluetooth UART HCI Transport");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);
