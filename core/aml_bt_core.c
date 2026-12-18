/*
 * Amlogic Bluetooth Core Driver
 * Linux 5.15+ compatible implementation
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/regulator/consumer.h>
#include <linux/gpio/consumer.h>
#include <linux/firmware.h>
#include <linux/ctype.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "aml_bt.h"
#include "aml_bt_hci.h"
#include "aml_bt_pm.h"
#include "aml_bt_data.h"
#include "aml_bt_dt.h"

MODULE_DESCRIPTION("Amlogic Bluetooth Driver (Modern Implementation)");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(AML_BT_VERSION);

/* Global device list (for sysfs enumeration) */
static DEFINE_MUTEX(aml_bt_devices_lock);
static LIST_HEAD(aml_bt_devices_list);

static int aml_bt_stats_show(struct seq_file *s, void *unused)
{
	struct aml_bt_dev *dev = s->private;

	seq_printf(s, "tx_pkts=%u\nrx_pkts=%u\ntx_errors=%u\nrx_errors=%u\ninterrupts=%u\n",
		   dev->stats.tx_pkts, dev->stats.rx_pkts,
		   dev->stats.tx_errors, dev->stats.rx_errors,
		   dev->stats.interrupts);
	return 0;
}

static int aml_bt_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, aml_bt_stats_show, inode->i_private);
}

static int aml_bt_config_show(struct seq_file *s, void *unused)
{
	struct aml_bt_dev *dev = s->private;

	seq_printf(s,
		   "chip=%u\npower_on=%u\nrecovery=%u\nbt_sink=%u\nantenna=%u\nfirmware_mode=%u\npin_mux=%u\nbr_gain=%u\nedr_gain=%u\nfwlog=%u\nfactory=%u\nsystem=%u\nisolation=%u\nrc_count=%u\ncoex_state=%u\n",
		   dev->config.chip_type, dev->config.power_on,
		   dev->config.recovery, dev->config.bt_sink,
		   dev->config.antenna, dev->config.firmware_mode,
		   dev->config.pin_mux, dev->config.br_digit_gain,
		   dev->config.edr_digit_gain, dev->config.fwlog,
		   dev->config.factory, dev->config.system,
		   dev->config.isolation, dev->config.rc_count,
		   dev->config.coex_state);
	return 0;
}

static int aml_bt_config_open(struct inode *inode, struct file *file)
{
	return single_open(file, aml_bt_config_show, inode->i_private);
}

static const struct file_operations aml_bt_config_fops = {
	.owner = THIS_MODULE,
	.open = aml_bt_config_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct file_operations aml_bt_stats_fops = {
	.owner = THIS_MODULE,
	.open = aml_bt_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void aml_bt_debugfs_init(struct aml_bt_dev *dev)
{
	dev->debugfs_dir = debugfs_create_dir("aml_btz", NULL);
	if (IS_ERR_OR_NULL(dev->debugfs_dir))
		return;
	debugfs_create_file("stats", 0444, dev->debugfs_dir,
			    dev, &aml_bt_stats_fops);
	debugfs_create_file("config", 0444, dev->debugfs_dir,
			    dev, &aml_bt_config_fops);
	debugfs_create_u32("debug_level", 0644, dev->debugfs_dir,
			   &dev->debug_level);
}

#define AML_BT_HCI_15P4_PKT		0x10
#define AML_BT_HCI_THREAD_TYPE		0xFA
#define AML_BT_HCI_ZIGBEE_TYPE		0xF5
#define AML_BT_AON_A59_REG		0xf000ec

struct aml_bt_coex {
	struct aml_bt_dev *dev;
	struct sk_buff_head thread_rxq;
	struct sk_buff_head zigbee_rxq;
	struct sk_buff *thread_cur;
	struct sk_buff *zigbee_cur;
	u32 thread_off;
	u32 zigbee_off;
	struct mutex lock;
	wait_queue_head_t thread_wq;
	wait_queue_head_t zigbee_wq;
	struct miscdevice thread_misc;
	struct miscdevice zigbee_misc;
	bool registered;
};

static struct aml_bt_coex *aml_bt_coex_global;

static int aml_bt_coex_open(struct inode *inode, struct file *file)
{
	if (!aml_bt_coex_global)
		return -ENODEV;
	file->private_data = aml_bt_coex_global;
	return nonseekable_open(inode, file);
}

static bool aml_bt_coex_has_data(struct aml_bt_coex *c, bool thread)
{
	struct sk_buff *cur = thread ? c->thread_cur : c->zigbee_cur;
	struct sk_buff_head *q = thread ? &c->thread_rxq : &c->zigbee_rxq;
	u32 off = thread ? c->thread_off : c->zigbee_off;

	if (cur && off < cur->len)
		return true;
	return !skb_queue_empty(q);
}

static ssize_t aml_bt_coex_read(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	struct aml_bt_coex *c = file->private_data;
	bool thread;
	struct sk_buff **cur;
	u32 *off;
	struct sk_buff_head *q;
	wait_queue_head_t *wq;
	int ret;

	if (!c)
		return -ENODEV;

	/* The two devices differ only by minor: thread has a lower minor. */
	thread = file->f_inode && c->thread_misc.this_device &&
		 file->f_inode->i_rdev == (dev_t)MKDEV(MISC_MAJOR,
						      c->thread_misc.minor);
	cur = thread ? &c->thread_cur : &c->zigbee_cur;
	off = thread ? &c->thread_off : &c->zigbee_off;
	q = thread ? &c->thread_rxq : &c->zigbee_rxq;
	wq = thread ? &c->thread_wq : &c->zigbee_wq;

	for (;;) {
		mutex_lock(&c->lock);
		if (!*cur || *off >= (*cur)->len) {
			if (*cur) {
				kfree_skb(*cur);
				*cur = NULL;
				*off = 0;
			}
			*cur = skb_dequeue(q);
			if (*cur)
				*off = 0;
		}
		if (*cur && *off < (*cur)->len) {
			u32 avail = (*cur)->len - *off;
			u32 n = min_t(u32, count, avail);

			mutex_unlock(&c->lock);
			if (copy_to_user(buf, (*cur)->data + *off, n)) {
				ret = -EFAULT;
				return ret;
			}
			mutex_lock(&c->lock);
			*off += n;
			if (*off >= (*cur)->len) {
				kfree_skb(*cur);
				*cur = NULL;
				*off = 0;
			}
			mutex_unlock(&c->lock);
			return n;
		}
		mutex_unlock(&c->lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (signal_pending(current))
			return -ERESTARTSYS;
		if (wait_event_interruptible(*wq,
					     aml_bt_coex_has_data(c, thread)))
			return -ERESTARTSYS;
	}
}

static ssize_t aml_bt_coex_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	struct aml_bt_coex *c = file->private_data;
	struct sk_buff *skb;
	u8 type, *payload;
	int ret;

	if (!c || !c->dev)
		return -ENODEV;
	if (!count || count > 2048)
		return -EINVAL;
	payload = memdup_user(buf, count);
	if (IS_ERR(payload))
		return PTR_ERR(payload);

	type = payload[0];
	skb = bt_skb_alloc(count - 1, GFP_KERNEL);
	if (!skb) {
		kfree(payload);
		return -ENOMEM;
	}
	if (count > 1)
		skb_put_data(skb, payload + 1, count - 1);
	kfree(payload);
	hci_skb_pkt_type(skb) = type;

	if (c->dev->send_15p4)
		ret = c->dev->send_15p4(c->dev, skb);
	else if (c->dev->send)
		ret = c->dev->send(c->dev, skb);
	else {
		kfree_skb(skb);
		ret = -ENODEV;
	}
	return ret ? ret : count;
}

static __poll_t aml_bt_coex_poll(struct file *file, poll_table *wait)
{
	struct aml_bt_coex *c = file->private_data;
	bool thread;
	__poll_t mask = 0;

	if (!c)
		return POLLERR;
	thread = file->f_inode && c->thread_misc.this_device &&
		 file->f_inode->i_rdev == (dev_t)MKDEV(MISC_MAJOR,
						      c->thread_misc.minor);
	poll_wait(file, thread ? &c->thread_wq : &c->zigbee_wq, wait);
	mutex_lock(&c->lock);
	if (aml_bt_coex_has_data(c, thread))
		mask |= EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&c->lock);
	mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static const struct file_operations aml_bt_coex_fops = {
	.owner = THIS_MODULE,
	.open = aml_bt_coex_open,
	.read = aml_bt_coex_read,
	.write = aml_bt_coex_write,
	.poll = aml_bt_coex_poll,
	.llseek = no_llseek,
};

int aml_bt_coex_init(struct aml_bt_dev *dev)
{
	struct aml_bt_coex *c;
	int ret;

	if (!dev)
		return -EINVAL;
	if (dev->coex)
		return 0;
	if (aml_bt_coex_global)
		return 0;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;
	skb_queue_head_init(&c->thread_rxq);
	skb_queue_head_init(&c->zigbee_rxq);
	mutex_init(&c->lock);
	init_waitqueue_head(&c->thread_wq);
	init_waitqueue_head(&c->zigbee_wq);

	c->thread_misc.minor = MISC_DYNAMIC_MINOR;
	c->thread_misc.name = "aml_thread";
	c->thread_misc.fops = &aml_bt_coex_fops;
	c->thread_misc.mode = 0666;
	c->thread_misc.parent = dev->dev;
	c->zigbee_misc.minor = MISC_DYNAMIC_MINOR;
	c->zigbee_misc.name = "aml_zigbee";
	c->zigbee_misc.fops = &aml_bt_coex_fops;
	c->zigbee_misc.mode = 0666;
	c->zigbee_misc.parent = dev->dev;

	aml_bt_coex_global = c;
	ret = misc_register(&c->thread_misc);
	if (ret)
		goto err;
	ret = misc_register(&c->zigbee_misc);
	if (ret)
		goto err_thread;
	c->registered = true;
	dev->coex = c;
	return 0;

err_thread:
	misc_deregister(&c->thread_misc);
err:
	aml_bt_coex_global = NULL;
	kfree(c);
	aml_bt_warn(dev, "failed to register 15.4 coex devices: %d\n", ret);
	return ret;
}
EXPORT_SYMBOL(aml_bt_coex_init);

void aml_bt_coex_cleanup(struct aml_bt_dev *dev)
{
	struct aml_bt_coex *c;

	if (!dev || !dev->coex)
		return;
	c = dev->coex;
	if (c->registered) {
		misc_deregister(&c->zigbee_misc);
		misc_deregister(&c->thread_misc);
	}
	skb_queue_purge(&c->thread_rxq);
	skb_queue_purge(&c->zigbee_rxq);
	kfree_skb(c->thread_cur);
	kfree_skb(c->zigbee_cur);
	if (aml_bt_coex_global == c)
		aml_bt_coex_global = NULL;
	dev->coex = NULL;
	kfree(c);
}
EXPORT_SYMBOL(aml_bt_coex_cleanup);

int aml_bt_coex_rx_15p4(struct aml_bt_dev *dev, const u8 *packet, u32 len)
{
	struct aml_bt_coex *c = dev ? dev->coex : NULL;
	struct sk_buff *skb;
	bool thread;

	if (!c || !packet || len < 4)
		return -ENODEV;
	if (packet[0] == AML_BT_HCI_THREAD_TYPE)
		thread = true;
	else if (packet[0] == AML_BT_HCI_ZIGBEE_TYPE)
		thread = false;
	else
		return -EINVAL;

	skb = bt_skb_alloc(len + 1, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_u8(skb, AML_BT_HCI_15P4_PKT);
	skb_put_data(skb, packet, len);
	skb_queue_tail(thread ? &c->thread_rxq : &c->zigbee_rxq, skb);
	wake_up_interruptible(thread ? &c->thread_wq : &c->zigbee_wq);
	return 0;
}
EXPORT_SYMBOL(aml_bt_coex_rx_15p4);

static ssize_t bt_logctrl_show(struct device *d,
			       struct device_attribute *attr, char *buf)
{
	struct aml_bt_dev *dev = dev_get_drvdata(d);
	u32 val;
	int ret;

	if (!dev || !dev->read_reg)
		return -EOPNOTSUPP;
	ret = dev->read_reg(dev, AML_BT_AON_A59_REG, &val);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", (val & 0x3) ? 1 : 0);
}

static ssize_t bt_logctrl_store(struct device *d,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct aml_bt_dev *dev = dev_get_drvdata(d);
	unsigned long val;
	u32 reg;
	int ret;

	if (!dev || !dev->read_reg || !dev->write_reg)
		return -EOPNOTSUPP;
	if (kstrtoul(buf, 0, &val) || val > 3)
		return -EINVAL;
	ret = dev->read_reg(dev, AML_BT_AON_A59_REG, &reg);
	if (ret)
		return ret;
	reg &= ~0x3U;
	reg |= val & 0x3;
	ret = dev->write_reg(dev, AML_BT_AON_A59_REG, reg);
	return ret ? ret : count;
}

static DEVICE_ATTR(bt_logctrl, 0664, bt_logctrl_show, bt_logctrl_store);


static ssize_t aml_rclist_show(struct device *d,
			       struct device_attribute *attr, char *buf)
{
	struct aml_bt_dev *dev = dev_get_drvdata(d);
	int i, len = 0;

	if (!dev)
		return -ENODEV;
	for (i = 0; i < min_t(u32, dev->config.rc_count,
			      ARRAY_SIZE(dev->config.rc_list)); i++) {
		const u8 *m = dev->config.rc_list[i];

		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "%02x:%02x:%02x:%02x:%02x:%02x\n",
				 m[0], m[1], m[2], m[3], m[4], m[5]);
	}
	return len;
}

static ssize_t aml_rclist_store(struct device *d,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct aml_bt_dev *dev = dev_get_drvdata(d);
	char *copy, *p, *token;
	u32 orig_count;
	int i, ret = 0;

	if (!dev)
		return -ENODEV;
	copy = kstrndup(buf, count, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	orig_count = dev->config.rc_count;
	dev->config.rc_count = 0;
	memset(dev->config.rc_list, 0, sizeof(dev->config.rc_list));

	p = copy;
	while ((token = strsep(&p, "\n;,")) != NULL) {
		unsigned int b[6];
		u32 idx = dev->config.rc_count;

		if (!*token || idx >= ARRAY_SIZE(dev->config.rc_list))
			continue;
		if (sscanf(token, "%x:%x:%x:%x:%x:%x",
			   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
			continue;
		for (i = 0; i < 6; i++)
			dev->config.rc_list[idx][i] = b[i] & 0xff;
		dev->config.rc_count++;
	}
	kfree(copy);

	if (dev->write_mem)
		ret = aml_bt_sync_rc_list(dev, false);
	if (ret) {
		dev->config.rc_count = orig_count;
		return ret;
	}
	aml_bt_info(dev, "RC list updated (%u entries)\n",
		    dev->config.rc_count);
	return count;
}

static DEVICE_ATTR(aml_rclist, 0664, aml_rclist_show, aml_rclist_store);

int aml_bt_sysfs_register(struct aml_bt_dev *dev)
{
	if (!dev || !dev->dev)
		return -EINVAL;
	device_create_file(dev->dev, &dev_attr_aml_rclist);
	device_create_file(dev->dev, &dev_attr_bt_logctrl);
	return 0;
}
EXPORT_SYMBOL(aml_bt_sysfs_register);


/**
 * aml_bt_alloc_dev - Allocate and initialize a new Bluetooth device
 * @pdev: Platform device (or NULL for USB/SDIO)
 * @platform: Platform type (W1/W2/W2L)
 * @out_dev: Output device pointer
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_alloc_dev(struct device *pdev, enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev)
{
    struct aml_bt_dev *dev;
    struct hci_dev *hdev;

    if (!out_dev)
        return -EINVAL;

    *out_dev = NULL;

    /* Allocate device structure */
    dev = devm_kzalloc(pdev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->dev = pdev;
    dev->platform = platform;
    dev->wake_irq = -1;

    /* Allocate HCI device */
    hdev = hci_alloc_dev();
    if (!hdev) {
        devm_kfree(pdev, dev);
        return -ENOMEM;
    }

    dev->hdev = hdev;
    hci_set_drvdata(hdev, dev);

    /* Initialize spinlock */
    spin_lock_init(&dev->lock);

    /* Initialize packet queues */
    skb_queue_head_init(&dev->rx_queue);
    skb_queue_head_init(&dev->tx_queue);
    INIT_LIST_HEAD(&dev->acl_channels);
    spin_lock_init(&dev->acl_channels_lock);

    /* Create workqueue for async operations */
    dev->workqueue = create_singlethread_workqueue("aml_bt_work");
    if (!dev->workqueue) {
        hci_free_dev(hdev);
        devm_kfree(pdev, dev);
        return -ENOMEM;
    }

    INIT_WORK(&dev->rx_work, NULL);  /* Will be set by transport layer */
    INIT_WORK(&dev->tx_work, NULL);
    INIT_DELAYED_WORK(&dev->fw_load_work, NULL);

    /* Debug level default */
    dev->debug_level = 2;  /* INFO */

    dev->config.chip_type = AML_BT_W1U;
    dev->config.power_on = 2;
    dev->config.antenna = 2;
    dev->config.firmware_mode = 1;
    dev->config.br_digit_gain = 66;
    dev->config.edr_digit_gain = 98;
    dev->config.system = 0;

    aml_bt_debugfs_init(dev);

    if (aml_bt_pm_init(dev) || aml_bt_cmd_queue_init(dev)) {
        hci_free_dev(hdev);
        devm_kfree(pdev, dev);
        return -ENOMEM;
    }

    *out_dev = dev;
    return 0;
}
EXPORT_SYMBOL(aml_bt_alloc_dev);

static int aml_bt_hex_byte(const char *p)
{
    char c0 = p[0], c1 = p[1];
    int h0, h1;

    if (c0 >= '0' && c0 <= '9') h0 = c0 - '0';
    else if (c0 >= 'a' && c0 <= 'f') h0 = c0 - 'a' + 10;
    else if (c0 >= 'A' && c0 <= 'F') h0 = c0 - 'A' + 10;
    else return -1;
    if (c1 >= '0' && c1 <= '9') h1 = c1 - '0';
    else if (c1 >= 'a' && c1 <= 'f') h1 = c1 - 'a' + 10;
    else if (c1 >= 'A' && c1 <= 'F') h1 = c1 - 'A' + 10;
    else return -1;
    return (h0 << 4) | h1;
}

static u32 aml_bt_parse_manf(const char *text, u8 *out, u32 max)
{
    u32 count = 0;

    while (*text && count < max) {
        if (*text == ' ' || *text == '\t' || *text == '\r' ||
            *text == '\n') {
            text++;
            continue;
        }
        if (!isxdigit(text[0]) || !isxdigit(text[1]))
            break;
        if (text[0] && text[1]) {
            int v = aml_bt_hex_byte(text);
            if (v < 0)
                break;
            out[count++] = (u8)v;
            text += 2;
        }
    }
    return count;
}

static void aml_bt_parse_config_line(struct aml_bt_dev *dev, char *line)
{
    char *eq, *value;

    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line || *line == '#')
        return;
    eq = strchr(line, '=');
    if (!eq)
        return;
    *eq = '\0';
    value = eq + 1;
    while (*value == ' ' || *value == '\t')
        value++;
    strim(line);
    strim(value);

    if (!strcmp(line, "BtChip"))
        dev->config.chip_type = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BtPowerOn"))
        dev->config.power_on = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BtRecovery"))
        dev->config.recovery = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BtSink"))
        dev->config.bt_sink = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BtAntenna"))
        dev->config.antenna = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "FirmwareMode"))
        dev->config.firmware_mode = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "ChangePinMux"))
        dev->config.pin_mux = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BrDigitGain"))
        dev->config.br_digit_gain = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "EdrDigitGain"))
        dev->config.edr_digit_gain = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "Btfwlog"))
        dev->config.fwlog = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "Btfactory"))
        dev->config.factory = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "Btsystem"))
        dev->config.system = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "CanSwitchSBT"))
        dev->config.can_switch_sbt = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "BtIsolation"))
        dev->config.isolation = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "Manfcnt"))
        dev->config.manf_cnt = simple_strtoul(value, NULL, 0);
    else if (!strcmp(line, "APCF_config_manf_data"))
        dev->config.apcf_manf_len =
            aml_bt_parse_manf(value, dev->config.apcf_manf_data,
                              sizeof(dev->config.apcf_manf_data));
    else if (!strcmp(line, "ManfData"))
        dev->config.apcf_manf_len =
            aml_bt_parse_manf(value, dev->config.apcf_manf_data,
                              sizeof(dev->config.apcf_manf_data));
    else if (!strcmp(line, "W1UManfData")) {
        u32 row = 0;
        char *text = value;

        memset(dev->config.w1u_manf_data, 0,
               sizeof(dev->config.w1u_manf_data));
        while (*text && row < 16) {
            u32 col = 0;

            while (*text == ' ' || *text == '\t')
                text++;
            if (!*text)
                break;
            while (*text && *text != ' ' && *text != '\t' &&
                   col < 16) {
                if (isxdigit(text[0]) && isxdigit(text[1])) {
                    int v = aml_bt_hex_byte(text);
                    if (v >= 0)
                        dev->config.w1u_manf_data[row][col++] = (u8)v;
                    text += 2;
                } else {
                    text++;
                }
            }
            row++;
        }
        dev->config.w1u_manf_rows = row;
    }
}

int aml_bt_load_config(struct aml_bt_dev *dev)
{
    const struct firmware *fw;
    char *copy, *line, *p;
    int ret;

    if (!dev)
        return -EINVAL;

    ret = request_firmware(&fw, "aml/aml_bt.conf", dev->dev);
    if (ret) {
        aml_bt_dbg(dev, "No aml_bt.conf found, using defaults\n");
        return 0;
    }

    copy = kmalloc(fw->size + 1, GFP_KERNEL);
    if (!copy) {
        release_firmware(fw);
        return -ENOMEM;
    }
    memcpy(copy, fw->data, fw->size);
    copy[fw->size] = '\0';

    p = copy;
    while ((line = strsep(&p, "\n")) != NULL)
        aml_bt_parse_config_line(dev, line);

    kfree(copy);
    release_firmware(fw);
    aml_bt_info(dev,
                "Bluetooth config: chip=%u antenna=%u fw_mode=%u gain=%u/%u system=%u\n",
                dev->config.chip_type, dev->config.antenna,
                dev->config.firmware_mode,
                dev->config.br_digit_gain,
                dev->config.edr_digit_gain,
                dev->config.system);
    return 0;
}
EXPORT_SYMBOL(aml_bt_load_config);

/**
 * aml_bt_free_dev - Free and cleanup a Bluetooth device
 * @dev: Device to free
 */
void aml_bt_free_dev(struct aml_bt_dev *dev)
{
    if (!dev)
        return;

    debugfs_remove_recursive(dev->debugfs_dir);
    if (dev->dev) {
        device_remove_file(dev->dev, &dev_attr_aml_rclist);
        device_remove_file(dev->dev, &dev_attr_bt_logctrl);
    }
    aml_bt_coex_cleanup(dev);
    aml_bt_cleanup_wakeup_irq(dev);
    aml_bt_input_cleanup(dev);
    aml_bt_cmd_queue_cleanup(dev);
    aml_bt_pm_cleanup(dev);
    aml_bt_data_cleanup(dev);

    /* Clean up workqueue */
    if (dev->workqueue) {
        flush_workqueue(dev->workqueue);
        destroy_workqueue(dev->workqueue);
    }

    /* Clean up packet queues */
    skb_queue_purge(&dev->rx_queue);
    skb_queue_purge(&dev->tx_queue);

    /* Release firmware if loaded */
    aml_bt_release_firmware(dev);

    /* Free HCI device */
    if (dev->hdev) {
        hci_free_dev(dev->hdev);
    }
}
EXPORT_SYMBOL(aml_bt_free_dev);

/**
 * aml_bt_open - HCI device open callback
 * @hdev: HCI device
 *
 * Called when userspace opens /dev/rfcomm* or similar
 */
int aml_bt_open(struct hci_dev *hdev)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);
    int ret = 0;

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Opening HCI device\n");

    spin_lock_irq(&dev->lock);

    if (test_and_set_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        spin_unlock_irq(&dev->lock);
        return -EBUSY;
    }

    spin_unlock_irq(&dev->lock);

    aml_bt_load_config(dev);

    if (dev->open) {
        ret = dev->open(dev);
        if (ret) {
            clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);
            return ret;
        }
    }

    /* Reset device at startup */
    ret = aml_bt_dev_reset(dev);
    if (ret) {
        aml_bt_err(dev, "Failed to reset device: %d\n", ret);
        clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);
        return ret;
    }

    return 0;
}
EXPORT_SYMBOL(aml_bt_open);

/**
 * aml_bt_close - HCI device close callback
 * @hdev: HCI device
 */
int aml_bt_close(struct hci_dev *hdev)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);

    if (!dev)
        return -ENODEV;

    aml_bt_dbg(dev, "Closing HCI device\n");

    clear_bit(AML_BT_FLAG_RUNNING, &dev->flags);

    if (dev->close)
        dev->close(dev);

    /* Flush any pending work */
    flush_workqueue(dev->workqueue);

    return 0;
}
EXPORT_SYMBOL(aml_bt_close);

int aml_bt_setup(struct hci_dev *hdev)
{
	struct aml_bt_dev *dev = hci_get_drvdata(hdev);

	if (!dev)
		return -ENODEV;
	return aml_bt_dev_reset(dev);
}
EXPORT_SYMBOL(aml_bt_setup);

int aml_bt_shutdown(struct hci_dev *hdev)
{
	return aml_bt_close(hdev);
}
EXPORT_SYMBOL(aml_bt_shutdown);

int aml_bt_flush(struct hci_dev *hdev)
{
	struct aml_bt_dev *dev = hci_get_drvdata(hdev);

	if (!dev)
		return -ENODEV;
	skb_queue_purge(&dev->rx_queue);
	skb_queue_purge(&dev->tx_queue);
	return 0;
}
EXPORT_SYMBOL(aml_bt_flush);

static int aml_bt_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *bdaddr)
{
	struct aml_bt_dev *dev = hci_get_drvdata(hdev);
	struct sk_buff *skb;
	struct hci_command_hdr *hdr;

	if (!dev || !bdaddr)
		return -EINVAL;
	memcpy(dev->config.mac, bdaddr->b, 6);
	aml_bt_info(dev, "Setting public BD address %pMR\n", bdaddr);
	skb = bt_skb_alloc(HCI_COMMAND_HDR_SIZE + 6, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	hdr = (struct hci_command_hdr *)skb_put(skb, HCI_COMMAND_HDR_SIZE);
	hdr->opcode = cpu_to_le16(0xfc1a);
	hdr->plen = 6;
	memcpy(skb_put(skb, 6), bdaddr->b, 6);
	hci_skb_pkt_type(skb) = HCI_COMMAND_PKT;
	return aml_bt_send(hdev, skb);
}

static int aml_bt_set_diag(struct hci_dev *hdev, bool enable)
{
	struct aml_bt_dev *dev = hci_get_drvdata(hdev);

	if (!dev)
		return -ENODEV;
	dev->debug_level = enable ? 8 : 2;
	return 0;
}

/**
 * aml_bt_send - HCI packet send callback
 * @hdev: HCI device
 * @skb: Socket buffer containing HCI packet
 *
 * This callback is invoked by the Bluetooth core when it needs to
 * send a packet to the controller.
 */
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb)
{
    struct aml_bt_dev *dev = hci_get_drvdata(hdev);

    if (!dev || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        return -ENODEV;
    }

    /* Classify packet type */
    switch (bt_cb(skb)->pkt_type) {
    case HCI_COMMAND_PKT:
        hdev->stat.cmd_tx++;
        break;
    case HCI_ACLDATA_PKT:
        hdev->stat.acl_tx++;
        break;
    case HCI_SCODATA_PKT:
        hdev->stat.sco_tx++;
        break;
    case 0x10:
    case 0xff:
        break;
    default:
        aml_bt_warn(dev, "Unknown packet type: %d\n", bt_cb(skb)->pkt_type);
        return -EINVAL;
    }

    /* Queue packet for transport layer to send */
    if (dev->send)
        return dev->send(dev, skb);

    kfree_skb(skb);
    return -ENODEV;
}
EXPORT_SYMBOL(aml_bt_send);

/**
 * aml_bt_recv_frame - Process received HCI packet
 * @dev: AML BT device
 * @skb: Socket buffer with received data
 *
 * Called by transport layer when data arrives from device
 */
static int aml_bt_recv_frame(struct aml_bt_dev *dev, struct sk_buff *skb)
{
    struct hci_dev *hdev = dev->hdev;

    if (!hdev || !test_bit(AML_BT_FLAG_RUNNING, &dev->flags)) {
        kfree_skb(skb);
        return -ENODEV;
    }

    /* Pass to HCI core for further processing */
    return hci_recv_frame(hdev, skb);
}

/**
 * aml_bt_register_device - Register device with HCI core
 * @dev: AML BT device to register
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_register_device(struct aml_bt_dev *dev)
{
    struct hci_dev *hdev = dev->hdev;
    int ret;

    if (!hdev)
        return -EINVAL;

    /* Set HCI device type based on transport */
    switch (dev->transport) {
    case AML_BT_USB:
        hdev->bus = HCI_USB;
        break;
    case AML_BT_SDIO:
        hdev->bus = HCI_SDIO;
        break;
    case AML_BT_UART:
        hdev->bus = HCI_UART;
        break;
    case AML_BT_PCIE:
        hdev->bus = HCI_VIRTUAL;
        break;
    default:
        aml_bt_err(dev, "Unknown transport type: %d\n", dev->transport);
        return -EINVAL;
    }

    /* Set HCI device callbacks */
    hdev->open = aml_bt_open;
    hdev->close = aml_bt_close;
    hdev->send = aml_bt_send;
    hdev->setup = aml_bt_setup;
    hdev->shutdown = aml_bt_shutdown;
    hdev->flush = aml_bt_flush;
    SET_HCIDEV_DEV(hdev, dev->dev);
    hdev->set_diag = aml_bt_set_diag;
    hdev->set_bdaddr = aml_bt_set_bdaddr;

    if (dev->read_reg) {
        ret = aml_bt_input_init(dev);
        if (ret)
            aml_bt_warn(dev, "input init failed: %d\n", ret);
        aml_bt_init_wakeup_irq(dev);
    }

    /* Register with HCI core */
    ret = hci_register_dev(hdev);
    if (ret) {
        aml_bt_err(dev, "Failed to register HCI device: %d\n", ret);
        aml_bt_input_cleanup(dev);
        aml_bt_cleanup_wakeup_irq(dev);
        return ret;
    }

    aml_bt_sysfs_register(dev);
    aml_bt_coex_init(dev);

    aml_bt_info(dev, "Registered HCI device: %s\n", hdev->name);

    /* Add to device list */
    mutex_lock(&aml_bt_devices_lock);
    list_add(&dev->list, &aml_bt_devices_list);
    mutex_unlock(&aml_bt_devices_lock);

    return 0;
}
EXPORT_SYMBOL(aml_bt_register_device);

/**
 * aml_bt_unregister_device - Unregister device from HCI core
 * @dev: AML BT device to unregister
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_unregister_device(struct aml_bt_dev *dev)
{
    struct hci_dev *hdev = dev->hdev;

    if (!hdev)
        return -EINVAL;

    /* Remove from device list */
    mutex_lock(&aml_bt_devices_lock);
    list_del(&dev->list);
    mutex_unlock(&aml_bt_devices_lock);

    /* Unregister from HCI core */
    hci_unregister_dev(hdev);

    aml_bt_info(dev, "Unregistered HCI device: %s\n", hdev->name);

    return 0;
}
EXPORT_SYMBOL(aml_bt_unregister_device);

/**
 * aml_bt_dev_reset - Reset the Bluetooth device
 * @dev: Device to reset
 *
 * Performs a device reset including:
 * - Toggle reset GPIO if available
 * - Re-load firmware
 * - Reinitialize device state
 */
int aml_bt_dev_reset(struct aml_bt_dev *dev)
{
    int ret = 0;

    aml_bt_info(dev, "Resetting device\n");

    set_bit(AML_BT_FLAG_RESET, &dev->flags);

    /* Flush queues */
    skb_queue_purge(&dev->rx_queue);
    skb_queue_purge(&dev->tx_queue);

    /* Reset statistics */
    memset(&dev->stats, 0, sizeof(dev->stats));

    /* Toggle reset GPIO if available */
    if (dev->reset_gpio) {
        gpiod_set_value_cansleep(dev->reset_gpio, 1);
        msleep(10);
        gpiod_set_value_cansleep(dev->reset_gpio, 0);
        msleep(50);
    }

    /*
     * Firmware download/start is performed by the transport open callback.
     * Do not reload the image into guest memory here: transports consume
     * the firmware directly and some (UART) already started the controller.
     */

    clear_bit(AML_BT_FLAG_RESET, &dev->flags);

    return ret;
}
EXPORT_SYMBOL(aml_bt_dev_reset);

/**
 * aml_bt_load_firmware - Load firmware from filesystem
 * @dev: Device to load firmware for
 *
 * Returns 0 on success, negative error code on failure
 */
int aml_bt_load_firmware(struct aml_bt_dev *dev)
{
    int ret;

    if (!dev->fw_name[0]) {
        aml_bt_dbg(dev, "No firmware configured\n");
        return 0;
    }

    aml_bt_info(dev, "Loading firmware: %s\n", dev->fw_name);

    /* Release any previously loaded firmware */
    aml_bt_release_firmware(dev);

    /* Request firmware from kernel firmware loader */
    ret = request_firmware(&dev->fw, dev->fw_name, dev->dev);
    if (ret) {
        aml_bt_err(dev, "Failed to load firmware '%s': %d\n",
                   dev->fw_name, ret);
        return ret;
    }

    aml_bt_info(dev, "Firmware loaded: %zu bytes\n", dev->fw->size);

    return 0;
}
EXPORT_SYMBOL(aml_bt_load_firmware);

/**
 * aml_bt_release_firmware - Release loaded firmware
 * @dev: Device
 */
void aml_bt_release_firmware(struct aml_bt_dev *dev)
{
    if (dev->fw) {
        release_firmware(dev->fw);
        dev->fw = NULL;
        aml_bt_dbg(dev, "Firmware released\n");
    }
}
EXPORT_SYMBOL(aml_bt_release_firmware);

/**
 * aml_bt_irq_handler - Interrupt handler
 * @irq: Interrupt number
 * @data: Device pointer
 *
 * This is the top-half interrupt handler. It runs in hard IRQ context
 * and should be as fast as possible.
 */
irqreturn_t aml_bt_irq_handler(int irq, void *data)
{
    struct aml_bt_dev *dev = (struct aml_bt_dev *)data;
    u32 status;

    if (!dev || !dev->base)
        return IRQ_NONE;

    /* Read interrupt status */
    status = readl(dev->base + AML_BT_REG_INT_STATUS);

    if (!status)
        return IRQ_NONE;

    dev->stats.interrupts++;

    /* Clear interrupts */
    writel(status, dev->base + AML_BT_REG_INT_STATUS);

    /* Schedule work for actual processing */
    if (status & AML_BT_INT_RX_READY) {
        queue_work(dev->workqueue, &dev->rx_work);
    }

    if (status & AML_BT_INT_TX_DONE) {
        queue_work(dev->workqueue, &dev->tx_work);
    }

    if (status & AML_BT_INT_ERROR) {
        aml_bt_warn(dev, "Device error interrupt\n");
        dev->stats.rx_errors++;
    }

    return IRQ_HANDLED;
}
EXPORT_SYMBOL(aml_bt_irq_handler);

static int __init aml_bt_core_init(void)
{
    pr_info("AML Bluetooth Core Driver v%s loaded\n", AML_BT_VERSION);
    return 0;
}

static void __exit aml_bt_core_exit(void)
{
    pr_info("AML Bluetooth Core Driver unloaded\n");
}

module_init(aml_bt_core_init);
module_exit(aml_bt_core_exit);
