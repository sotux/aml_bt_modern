// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic Bluetooth W2 PCIe transport
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/workqueue.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../../core/aml_bt.h"
#include "../../core/aml_bt_hci.h"
#include "../../core/aml_bt_pm.h"

#define AML_BT_PCI_VENDOR 0x1f35
#define AML_BT_PCI_PRODUCT_A 0x0602
#define AML_BT_PCI_PRODUCT_B 0x0642
#define AML_BT_PCI_PRODUCT_C 0x0682

#define AML_BT_REG_DEV_RESET     0xf03058
#define AML_BT_REG_RAM_PD        0xf03050
#define AML_BT_REG_PMU_POWER_CFG 0xf03040
#define AML_BT_REG_DF_A194       0xf06308
#define AML_BT_REG_FW_MODE       0xf000e0
#define AML_BT_REG_AON_A53       0xf000d4
#define AML_BT_REG_AON_A59       0xf000ec
#define AML_BT_REG_FW_STATUS     0x5101fc
#define AML_BT_PCIE_EVENT_BASE   0x514000
#define AML_BT_PCIE_DATA_BASE    0x500000
#define AML_BT_PCIE_CMD_BASE     0x518000
#define AML_BT_PCIE_MEM_BASE     0x510000

struct aml_bt_pcie_data {
	struct pci_dev *pdev;
	void __iomem *bar0;
	void __iomem *bar2;
	void __iomem *bar4;
	struct delayed_work poll_work;
	struct sk_buff_head tx_queue;
	bool firmware_started;
	u32 rx_type_r;
	u32 rx_event_r;
	u32 rx_data_r;
	u32 cmd_fifo_r;
	u32 cmd_fifo_w;
	u8 *meta;
};

static u8 *aml_bt_pcie_map(struct aml_bt_pcie_data *data, u32 address)
{
	if (address >= 0x00200000 && address < 0x00300000)
		return (u8 *)data->bar2 + (address - 0x00200000);
	if (address >= 0x00000000 && address < 0x00080000)
		return (u8 *)data->bar2 + 0x100000 + address;
	if (address >= 0x00d00000 && address < 0x00d40000)
		return (u8 *)data->bar2 + 0x180000 + (address - 0x00d00000);
	if (address >= 0x00400000 && address < 0x00420000)
		return (u8 *)data->bar2 + 0x1c0000 + (address - 0x00400000);
	if (address >= 0x00a00000 && address < 0x00a10000)
		return (u8 *)data->bar2 + 0x1e0000 + (address - 0x00a00000);
	if (address >= 0x00a10000 && address < 0x00a18000)
		return (u8 *)data->bar2 + 0x1f0000 + (address - 0x00a10000);

	if (address >= 0x60000000 && address < 0x60080000)
		return (u8 *)data->bar4 + (address - 0x60000000);
	if (address >= 0x00300000 && address < 0x00380000)
		return (u8 *)data->bar4 + 0x80000 + (address - 0x00300000);
	if (address >= 0x60800000 && address < 0x60840000)
		return (u8 *)data->bar4 + 0x100000 + (address - 0x60800000);
	if (address >= 0x60400000 && address < 0x60440000)
		return (u8 *)data->bar4 + 0x140000 + (address - 0x60400000);
	if (address >= 0x60b00000 && address < 0x60b09000)
		return (u8 *)data->bar4 + 0x180000 + (address - 0x60b00000);
	if (address >= 0x60c00000 && address < 0x60c20000)
		return (u8 *)data->bar4 + 0x190000 + (address - 0x60c00000);
	if (address >= 0x00f00000 && address < 0x00f08000)
		return (u8 *)data->bar4 + 0x1b0000 + (address - 0x00f00000);
	if (address >= 0x00500000 && address < 0x00520000)
		return (u8 *)data->bar4 + 0x1c0000 + (address - 0x00500000);
	return NULL;
}

static u32 aml_bt_pcie_read_word(struct aml_bt_pcie_data *data, u32 address)
{
	u8 *p = aml_bt_pcie_map(data, address);
	return p ? readl(p) : 0;
}

static void aml_bt_pcie_write_word(struct aml_bt_pcie_data *data,
				   u32 address, u32 value)
{
	u8 *p = aml_bt_pcie_map(data, address);
	if (p)
		writel(value, p);
}

static int aml_bt_pcie_read_reg_cb(struct aml_bt_dev *dev, u32 addr,
				   u32 *val)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u8 *p;

	if (!data)
		return -ENODEV;
	p = aml_bt_pcie_map(data, addr);
	if (!p)
		return -EINVAL;
	*val = readl(p);
	return 0;
}

static int aml_bt_pcie_write_reg_cb(struct aml_bt_dev *dev, u32 addr,
				    u32 val)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u8 *p;

	if (!data)
		return -ENODEV;
	p = aml_bt_pcie_map(data, addr);
	if (!p)
		return -EINVAL;
	writel(val, p);
	return 0;
}

static int aml_bt_pcie_read_mem_cb(struct aml_bt_dev *dev, u32 addr,
				   u8 *buf, u32 len)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u8 *p;

	if (!data)
		return -ENODEV;
	p = aml_bt_pcie_map(data, addr);
	if (!p)
		return -EINVAL;
	memcpy_fromio(buf, p, len);
	return 0;
}

static int aml_bt_pcie_write_mem_cb(struct aml_bt_dev *dev, u32 addr,
				    const u8 *buf, u32 len)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u8 *p;

	if (!data)
		return -ENODEV;
	p = aml_bt_pcie_map(data, addr);
	if (!p)
		return -EINVAL;
	memcpy_toio(p, buf, len);
	return 0;
}

static int aml_bt_pcie_transport_suspend(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u32 reg;

	if (!data)
		return -ENODEV;
	if (dev->platform == AML_BT_W1U) {
		aml_bt_sync_rc_list(dev, false);
		reg = aml_bt_pcie_read_word(data, 0xf000d0);
		aml_bt_pcie_write_word(data, 0xf000d0, reg | BIT(26));
		return 0;
	}
	aml_bt_sync_rc_list(dev, false);
	reg = aml_bt_pcie_read_word(data, 0xf00060);
	reg &= ~BIT(25);
	reg |= BIT(26);
	aml_bt_pcie_write_word(data, 0xf00060, reg);
	return 0;
}

static int aml_bt_pcie_transport_resume(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	u32 reg;
	int i, retry;

	if (!data)
		return -ENODEV;
	if (dev->platform == AML_BT_W1U) {
		reg = aml_bt_pcie_read_word(data, 0xf000d0);
		aml_bt_pcie_write_word(data, 0xf000d0, reg & ~BIT(26));
		return 0;
	}

	reg = aml_bt_pcie_read_word(data, 0xf00060);
	aml_bt_pcie_write_word(data, 0xf00060, reg | BIT(25));
	usleep_range(1000, 1000);
	for (retry = 0; retry < 4; retry++) {
		if ((aml_bt_pcie_read_word(data, 0xf0303c) & 0xf) == 0x7 ||
		    (aml_bt_pcie_read_word(data, 0xf0303c) & 0xf) == 0x8) {
			usleep_range(1000, 1000);
			reg = aml_bt_pcie_read_word(data, 0xf03040);
			reg &= ~BIT(0);
			reg |= BIT(1);
			aml_bt_pcie_write_word(data, 0xf03040, reg);
		}
		for (i = 0; i < 6; i++) {
			if (!(aml_bt_pcie_read_word(data, 0xf00044) & BIT(29)))
				break;
			usleep_range(10000, 10000);
		}
		if (i < 6)
			break;
	}
	aml_bt_sync_rc_list(dev, true);
	return 0;
}

static u32 aml_bt_pcie_le32(const u8 *p)
{
	return p[0] | ((u32)p[1] << 8) |
	       ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int aml_bt_pcie_load_firmware(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev->priv;
	const struct firmware *fw;
	u32 iccm_total, dccm_size, rom_size;
	u32 iccm_len, dccm_len, off, val, check;
	const u8 *iccm, *dccm;
	int ret;

	ret = request_firmware(&fw, dev->fw_name, dev->dev);
	if (ret)
		return ret;
	if (fw->size < 8) {
		ret = -EINVAL;
		goto out;
	}

	iccm_total = aml_bt_pcie_le32(fw->data);
	dccm_size = aml_bt_pcie_le32(fw->data + 4);
	rom_size = dev->platform == AML_BT_W2L ? 384 * 1024 : 256 * 1024;
	if (fw->size < rom_size + 8) {
		ret = -EINVAL;
		goto out;
	}
	iccm = fw->data + rom_size + 8;
	dccm = fw->data + iccm_total + 8;
	iccm_len = iccm_total > rom_size ? iccm_total - rom_size : 0;
	dccm_len = dccm_size;
	if (!iccm_len || fw->size < rom_size + 8 + iccm_len + dccm_len) {
		ret = -EINVAL;
		goto out;
	}

	aml_bt_pcie_write_word(data, AML_BT_REG_DEV_RESET,
			       (7 << 16) | 7);
	msleep(1);
	aml_bt_pcie_write_word(data, AML_BT_REG_DEV_RESET,
			       (4 << 16) | 4);
	msleep(1);

	for (off = 0; off < iccm_len; off += 4) {
		u32 chunk = iccm_len - off;
		u32 copy = min(chunk, 4U);
		val = 0;
		memcpy(&val, iccm + off, copy);
		aml_bt_pcie_write_word(data, 0x00300000 + rom_size + off, val);
		check = aml_bt_pcie_read_word(data, 0x00300000 + rom_size + off);
		if (check != val) {
			ret = -EIO;
			goto out;
		}
	}
	for (off = 0; off < dccm_len; off += 4) {
		u32 chunk = dccm_len - off;
		u32 copy = min(chunk, 4U);
		val = 0;
		memcpy(&val, dccm + off, copy);
		aml_bt_pcie_write_word(data, 0x00400000 + off, val);
		check = aml_bt_pcie_read_word(data, 0x00400000 + off);
		if (check != val) {
			ret = -EIO;
			goto out;
		}
	}
	aml_bt_pcie_write_word(data, AML_BT_REG_RAM_PD, 0);

	{
		u32 reg;
		__le32 tx_info[8 * 4];

		aml_bt_pcie_write_word(data, AML_BT_REG_DF_A194,
			(aml_bt_pcie_read_word(data, AML_BT_REG_DF_A194) & ~0x3U) |
			(dev->config.isolation & 0x3));
		aml_bt_pcie_write_word(data, AML_BT_REG_FW_MODE,
			(aml_bt_pcie_read_word(data, AML_BT_REG_FW_MODE) & ~0x3U) |
			(dev->config.firmware_mode & 0x3));
		reg = aml_bt_pcie_read_word(data, AML_BT_REG_PMU_POWER_CFG);
		reg &= 0xedffffff;
		reg |= (dev->config.antenna << 28) |
		       (dev->config.bt_sink << 25);
		aml_bt_pcie_write_word(data, AML_BT_REG_PMU_POWER_CFG, reg);
		reg = aml_bt_pcie_read_word(data, AML_BT_REG_AON_A53);
		reg &= 0xffcf0000;
		reg |= (dev->config.pin_mux << 20) |
		       (dev->config.factory << 21);
		reg |= ((dev->config.edr_digit_gain & 0xff) << 8) |
		       (dev->config.br_digit_gain & 0xff);
		aml_bt_pcie_write_word(data, AML_BT_REG_AON_A53, reg);
		reg = aml_bt_pcie_read_word(data, AML_BT_REG_AON_A59);
		reg &= ~0x3U;
		reg |= dev->config.fwlog & 0x3;
		aml_bt_pcie_write_word(data, AML_BT_REG_AON_A59, reg);

		/* initialize shared FIFO pointers and TX queue state */
		aml_bt_pcie_write_word(data, AML_BT_REG_FW_STATUS,
			aml_bt_pcie_read_word(data, AML_BT_REG_FW_STATUS) | BIT(1));
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x00, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x04, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x0c, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x10, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x20, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x24, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_MEM_BASE + 0x00, 0);
		aml_bt_pcie_write_word(data, AML_BT_PCIE_MEM_BASE + 0x04, 0);
		memset(tx_info, 0, sizeof(tx_info));
		for (off = 0; off < 8; off++) {
			tx_info[off * 4] = cpu_to_le32(0xffffffffU);
		}
		{
			u8 *tp = aml_bt_pcie_map(data,
				AML_BT_PCIE_MEM_BASE + 0x18);
			if (tp)
				memcpy_toio(tp, tx_info, sizeof(tx_info));
		}
		aml_bt_pcie_write_word(data, AML_BT_REG_FW_STATUS,
			aml_bt_pcie_read_word(data, AML_BT_REG_FW_STATUS) & ~BIT(1));
	}

	aml_bt_pcie_write_word(data, AML_BT_REG_DEV_RESET, 0);
	msleep(50);
	data->firmware_started = true;
	aml_bt_info(dev, "Amlogic PCIe firmware downloaded and started\n");

out:
	release_firmware(fw);
	return ret;
}

static void aml_bt_pcie_poll_work(struct work_struct *work)
{
	struct aml_bt_pcie_data *data =
		container_of(work, struct aml_bt_pcie_data, poll_work.work);
	struct aml_bt_dev *dev = pci_get_drvdata(data->pdev);
	u8 *meta = data->meta;
	u8 *p;
	u32 type_w, type_r, event_w, event_r, data_w, data_r;
	u32 type_diff, event_diff, data_diff, count, i;
	u32 type_consumed = 0;

	if (!dev || !data->firmware_started || !meta)
		goto resched;

	p = aml_bt_pcie_map(data, AML_BT_PCIE_EVENT_BASE);
	if (!p)
		goto resched;
	memcpy_fromio(meta, p, 2364);

	type_r = data->rx_type_r;
	type_w = get_unaligned_le32(meta + 32) % 0x100;
	event_r = data->rx_event_r;
	event_w = get_unaligned_le32(meta + 36) % 0x800;
	data_r = data->rx_data_r;
	data_w = get_unaligned_le32(meta + 16) % 0x1020;

	type_diff = (type_w >= type_r) ? type_w - type_r :
		    0x100 - type_r + type_w;
	count = type_diff & ~3U;

	for (i = 0; i < count; i += 4) {
		u32 type_off = type_r % 0x100;
		u8 type = meta[0x3c + type_off];
		u32 consumed = 4;

		event_diff = (event_w >= event_r) ? event_w - event_r :
			     0x800 - event_r + event_w;
		data_diff = (data_w >= data_r) ? data_w - data_r :
			    0x1020 - data_r + data_w;

		if (type == HCI_EVENT_PKT && event_diff >= 3) {
			u32 evt_off = event_r % 0x800;
			u8 code = meta[0x13c + ((evt_off + 1) % 0x800)];
			u8 plen = meta[0x13c + ((evt_off + 2) % 0x800)];
			u32 len = (3 + plen + 3) & ~3U;
			struct sk_buff *skb;

			if (len > event_diff || 2 + plen > 2048)
				break;
			skb = bt_skb_alloc(2 + plen, GFP_ATOMIC);
			if (skb) {
				u8 *q = skb_put(skb, 2 + plen);
				u32 j;

				q[0] = code;
				q[1] = plen;
				for (j = 0; j < plen; j++)
					q[2 + j] =
					  meta[0x13c +
					       ((evt_off + 3 + j) % 0x800)];
				hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
				hci_recv_frame(dev->hdev, skb);
			}
			event_r = (event_r + len) % 0x800;
		} else if (type == HCI_ACLDATA_PKT && data_diff >= 8) {
			u8 *dp = aml_bt_pcie_map(data, AML_BT_PCIE_DATA_BASE);
			u32 d_off = data_r % 0x1020;
			u16 handle, dlen;
			u32 record_len, d_consumed, j;
			struct sk_buff *skb;

			if (!dp)
				break;
			handle = dp[d_off + 4] | (dp[d_off + 5] << 8);
			dlen = dp[d_off + 6] | (dp[d_off + 7] << 8);
			record_len = 8 + dlen;
			d_consumed = (record_len + 3) & ~3U;
			if (record_len > data_diff)
				break;
			skb = bt_skb_alloc(4 + dlen, GFP_ATOMIC);
			if (skb) {
				u8 *q = skb_put(skb, 4 + dlen);
				put_unaligned_le16(handle, q);
				put_unaligned_le16(dlen, q + 2);
				for (j = 0; j < dlen; j++)
					q[4 + j] = dp[(d_off + 8 + j) % 0x1020];
				hci_skb_pkt_type(skb) = HCI_ACLDATA_PKT;
				hci_recv_frame(dev->hdev, skb);
			}
			data_r = (data_r + d_consumed) % 0x1020;
		}
		type_r = (type_r + 4) % 0x100;
		type_consumed += consumed;
	}

	data->rx_type_r = type_r;
	data->rx_event_r = event_r;
	data->rx_data_r = data_r;

	aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x00, type_r);
	aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x04, event_r);
	aml_bt_pcie_write_word(data, AML_BT_PCIE_EVENT_BASE + 0x0c, data_r);

resched:
	if (data->firmware_started)
		queue_delayed_work(system_wq, &data->poll_work,
				   msecs_to_jiffies(20));
}

static int aml_bt_pcie_open(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev->priv;
	int ret;

	skb_queue_head_init(&data->tx_queue);
	INIT_DELAYED_WORK(&data->poll_work, aml_bt_pcie_poll_work);
	ret = aml_bt_pcie_load_firmware(dev);
	if (ret)
		return ret;
	data->rx_type_r = 0;
	data->rx_event_r = 0;
	data->rx_data_r = 0;
	data->cmd_fifo_r = 0;
	data->cmd_fifo_w = 0;
	queue_delayed_work(system_wq, &data->poll_work,
			   msecs_to_jiffies(20));
	return 0;
}

static int aml_bt_pcie_close(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev->priv;
	data->firmware_started = false;
	cancel_delayed_work_sync(&data->poll_work);
	skb_queue_purge(&data->tx_queue);
	return 0;
}

static int aml_bt_pcie_send(struct aml_bt_dev *dev, struct sk_buff *skb)
{
	struct aml_bt_pcie_data *data = dev->priv;
	u32 r, w, aligned, off;
	u8 *buf;
	u32 pkt_type = hci_skb_pkt_type(skb);

	if (pkt_type == HCI_SCODATA_PKT) {
		kfree_skb(skb);
		return -ENOTSUPP;
	}

	aligned = (skb->len + 3) & ~3U;
	buf = kmemdup(skb->data, skb->len, GFP_KERNEL);
	if (!buf) {
		kfree_skb(skb);
		return -ENOMEM;
	}
	if (aligned > skb->len)
		memset(buf + skb->len, 0, aligned - skb->len);
	if (pkt_type == HCI_COMMAND_PKT) {
		r = aml_bt_pcie_read_word(data, 0x510000);
		w = aml_bt_pcie_read_word(data, 0x510004);
		off = w & 0xfff;
		if (off + aligned <= 0x1000)
			memcpy_toio(aml_bt_pcie_map(data, 0x518000 + off),
				    buf, aligned);
		else
			memcpy_toio(aml_bt_pcie_map(data, 0x518000),
				    buf, aligned);
		w = (w + aligned) & 0xfff;
		aml_bt_pcie_write_word(data, 0x510004, w);
	} else if (pkt_type == HCI_ACLDATA_PKT) {
		u32 i, slot = 8, status, handle;
		handle = skb->len >= 2 ?
			 get_unaligned_le16(skb->data) & 0xfff : 0;
		for (i = 0; i < 8; i++) {
			status = aml_bt_pcie_read_word(data,
						       0x510018 + i * 16 + 8);
			if (status == 0) {
				slot = i;
				break;
			}
			if (status == 2)
				aml_bt_pcie_write_word(data,
						       0x510018 + i * 16 + 8, 0);
		}
		if (slot == 8) {
			kfree(buf);
			kfree_skb(skb);
			return -EBUSY;
		}
		memcpy_toio(aml_bt_pcie_map(data, 0x508000 + slot * 1032),
			    buf, aligned);
		aml_bt_pcie_write_word(data, 0x510018 + slot * 16,
				       0xffffffff);
		aml_bt_pcie_write_word(data, 0x510018 + slot * 16 + 4,
				       handle);
		aml_bt_pcie_write_word(data, 0x510018 + slot * 16 + 8,
				       1);
	} else {
		kfree(buf);
		kfree_skb(skb);
		return -EINVAL;
	}
	kfree(buf);
	kfree_skb(skb);
	return 0;
}

static const struct pci_device_id aml_bt_pcie_ids[] = {
	{ PCI_DEVICE(AML_BT_PCI_VENDOR, AML_BT_PCI_PRODUCT_A) },
	{ PCI_DEVICE(AML_BT_PCI_VENDOR, AML_BT_PCI_PRODUCT_B) },
	{ PCI_DEVICE(AML_BT_PCI_VENDOR, AML_BT_PCI_PRODUCT_C) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, aml_bt_pcie_ids);

static int aml_bt_pcie_probe(struct pci_dev *pdev,
			     const struct pci_device_id *id)
{
	struct aml_bt_pcie_data *data;
	struct aml_bt_dev *dev;
	int ret;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);
	ret = pci_request_regions(pdev, "aml_bt");
	if (ret)
		goto disable;
	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data) {
		ret = -ENOMEM;
		goto regions;
	}
	data->meta = devm_kmalloc(&pdev->dev, 2364, GFP_KERNEL);
	if (!data->meta) {
		ret = -ENOMEM;
		goto regions;
	}
	data->pdev = pdev;
	data->bar0 = pci_ioremap_bar(pdev, 0);
	data->bar2 = pci_ioremap_bar(pdev, 2);
	data->bar4 = pci_ioremap_bar(pdev, 4);
	if (!data->bar0 || !data->bar2 || !data->bar4) {
		ret = -ENOMEM;
		goto unmap;
	}
	ret = aml_bt_alloc_dev(&pdev->dev,
			       id->device == AML_BT_PCI_PRODUCT_C ?
			       AML_BT_W2L : AML_BT_W2, &dev);
	if (ret)
		goto unmap;
	dev->priv = data;
	dev->transport = AML_BT_PCIE;
	dev->open = aml_bt_pcie_open;
	dev->close = aml_bt_pcie_close;
	dev->send = aml_bt_pcie_send;
	dev->read_reg = aml_bt_pcie_read_reg_cb;
	dev->write_reg = aml_bt_pcie_write_reg_cb;
	dev->read_mem = aml_bt_pcie_read_mem_cb;
	dev->write_mem = aml_bt_pcie_write_mem_cb;
	dev->transport_suspend = aml_bt_pcie_transport_suspend;
	dev->transport_resume = aml_bt_pcie_transport_resume;
	strlcpy(dev->fw_name,
		dev->platform == AML_BT_W2L ?
		"aml/w2l_bt_15p4_fw_usb.bin" :
		"aml/w2_bt_fw_usb.bin",
		sizeof(dev->fw_name));
	pci_set_drvdata(pdev, dev);
	ret = aml_bt_register_device(dev);
	if (ret)
		goto unmap;
	return 0;

unmap:
	if (data->bar4) iounmap(data->bar4);
	if (data->bar2) iounmap(data->bar2);
	if (data->bar0) iounmap(data->bar0);
regions:
	pci_release_regions(pdev);
disable:
	pci_disable_device(pdev);
	return ret;
}

static void aml_bt_pcie_remove(struct pci_dev *pdev)
{
	struct aml_bt_dev *dev = pci_get_drvdata(pdev);
	struct aml_bt_pcie_data *data;

	if (!dev)
		return;
	data = dev->priv;
	if (data) {
		data->firmware_started = false;
		cancel_delayed_work_sync(&data->poll_work);
		if (data->bar4) iounmap(data->bar4);
		if (data->bar2) iounmap(data->bar2);
		if (data->bar0) iounmap(data->bar0);
	}
	aml_bt_unregister_device(dev);
	aml_bt_free_dev(dev);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
}

static struct pci_driver aml_bt_pcie_driver = {
	.name = "aml_bt_pcie",
	.id_table = aml_bt_pcie_ids,
	.probe = aml_bt_pcie_probe,
	.remove = aml_bt_pcie_remove,
	.driver = {
		.pm = &aml_bt_pm_ops,
	},
};

module_pci_driver(aml_bt_pcie_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth W2 PCIe Transport");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
