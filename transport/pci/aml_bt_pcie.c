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

#define AML_BT_PCI_VENDOR 0x1f35
#define AML_BT_PCI_PRODUCT_A 0x0602
#define AML_BT_PCI_PRODUCT_B 0x0642
#define AML_BT_PCI_PRODUCT_C 0x0682

#define AML_BT_REG_DEV_RESET     0xf03058
#define AML_BT_REG_RAM_PD        0xf03050
#define AML_BT_REG_PMU_POWER_CFG 0xf03040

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
	aml_bt_pcie_write_word(data, AML_BT_REG_PMU_POWER_CFG, 0);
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
	u8 meta[2364];
	u8 *p;
	u32 type_w, type_r, event_w, event_r, data_w, data_r;
	u32 type_diff, count, i;
	u32 type_consumed = 0;

	if (!dev || !data->firmware_started)
		goto resched;

	p = aml_bt_pcie_map(data, 0x514000);
	if (!p)
		goto resched;
	memcpy_fromio(meta, p, sizeof(meta));

	type_r = data->rx_type_r;
	type_w = get_unaligned_le32(meta + 32);
	event_r = data->rx_event_r;
	event_w = get_unaligned_le32(meta + 36);
	data_r = data->rx_data_r;
	data_w = get_unaligned_le32(meta + 16);

	type_diff = (type_w >= type_r) ? type_w - type_r :
		    0x100 - (type_r - 0x51403c) +
		    (type_w - 0x51403c);
	count = type_diff & ~3U;

	for (i = 0; i < count; i += 4) {
		u32 type_off = (type_r - 0x51403c) % 0x100;
		u8 type = meta[0x3c + type_off];
		u32 evt_off = (event_r - 0x51413c) % 0x800;
		u32 consumed = 4;

		if (type == HCI_EVENT_PKT && event_w != event_r) {
			u8 code = meta[0x13c + evt_off];
			u8 plen = meta[0x13c + evt_off + 1];
			u32 len = (3 + plen + 3) & ~3U;
			struct sk_buff *skb =
				bt_skb_alloc(2 + plen, GFP_ATOMIC);
			if (skb) {
				u8 *q = skb_put(skb, 2 + plen);
				memcpy(q, meta + 0x13c + evt_off, 2 + plen);
				hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
				hci_recv_frame(dev->hdev, skb);
			}
			event_r = 0x51413c + ((event_r - 0x51413c + len) % 0x800);
			consumed = 4;
			type_consumed += consumed;
		} else if (type == HCI_ACLDATA_PKT && data_w != data_r) {
			u8 *dp = aml_bt_pcie_map(data, 0x500000);
			u32 d_off = (data_r - 0x500000) % 0x1020;
			u16 dlen;
			struct sk_buff *skb;
			if (!dp)
				break;
			dlen = get_unaligned_le16(dp + d_off + 6);
			skb = bt_skb_alloc(4 + dlen, GFP_ATOMIC);
			if (skb) {
				u8 *q = skb_put(skb, 4 + dlen);
				memcpy(q, dp + d_off + 4, 4 + dlen);
				hci_skb_pkt_type(skb) = HCI_ACLDATA_PKT;
				hci_recv_frame(dev->hdev, skb);
			}
			data_r = 0x500000 +
				 ((data_r - 0x500000 +
				   ((8 + dlen + 3) & ~3U)) % 0x1020);
			type_consumed += 4;
		} else {
			type_consumed += 4;
		}
		type_r = 0x51403c +
			 ((type_r - 0x51403c + 4) % 0x100);
	}

	data->rx_type_r = type_r;
	data->rx_event_r = event_r;
	data->rx_data_r = data_r;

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
	data->rx_type_r = 0x51403c;
	data->rx_event_r = 0x51413c;
	data->rx_data_r = 0x500000;
	/* PCIe receive-ring framing is not enabled until the legacy
	 * endpoint ring addresses and record layouts are fully validated. */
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
};

module_pci_driver(aml_bt_pcie_driver);

MODULE_DESCRIPTION("Amlogic Bluetooth W2 PCIe Transport");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
