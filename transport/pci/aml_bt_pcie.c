// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic Bluetooth W2 PCIe transport
 *
 * On W2 PCIe modules the Bluetooth HCI and firmware download run over the
 * host UART (legacy hciattach "aml").  The PCIe BAR window is only used for
 * AON/PMU registers, RC list shared memory, wakeup keys and power management.
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "../../core/aml_bt.h"
#include "../../core/aml_bt_hci.h"
#include "../../core/aml_bt_pm.h"
#include "../uart/aml_bt_uart.h"

#define AML_BT_PCI_VENDOR    0x1f35
#define AML_BT_PCI_PRODUCT_A 0x0602
#define AML_BT_PCI_PRODUCT_B 0x0642
#define AML_BT_PCI_PRODUCT_C 0x0682

#define AML_BT_REG_PMU_A15      0xf0303c
#define AML_BT_REG_PMU_A16      0xf03040

struct aml_bt_pcie_data {
	struct pci_dev *pdev;
	void __iomem *bar0;
	void __iomem *bar2;
	void __iomem *bar4;
};

struct aml_bt_pcie_wifi_pm {
	atomic_t bus_suspend_cnt;
	atomic_t drv_suspend_cnt;
	atomic_t is_shut_down;
	atomic_t wifi_enable;
	atomic_t wifi_suspend_state;
};

extern struct aml_bt_pcie_wifi_pm w2_g_wifi_pm __attribute__((weak));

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

static int aml_bt_pcie_write_word(struct aml_bt_pcie_data *data,
				  u32 address, u32 value)
{
	u8 *p = aml_bt_pcie_map(data, address);

	if (!p)
		return -EINVAL;
	writel(value, p);
	return 0;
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

	if (!data)
		return -ENODEV;
	return aml_bt_pcie_write_word(data, addr, val);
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

static int aml_bt_pcie_aon_update(struct aml_bt_dev *dev, u32 addr,
				  u32 set, u32 clear)
{
	struct aml_bt_pcie_data *data = dev->priv;
	u32 reg = aml_bt_pcie_read_word(data, addr);

	reg &= ~clear;
	reg |= set;
	return aml_bt_pcie_write_word(data, addr, reg);
}

static bool aml_bt_pcie_fw_in_sleep(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev->priv;
	u32 reg = aml_bt_pcie_read_word(data, AML_BT_REG_PMU_A15);

	return (reg & 0xf) == 0x7 || (reg & 0xf) == 0x8;
}

static int aml_bt_pcie_wake_fw(struct aml_bt_dev *dev)
{
	return aml_bt_pcie_aon_update(dev, AML_BT_REG_PMU_A16, BIT(1),
				      BIT(0));
}

static int aml_bt_pcie_transport_suspend(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	struct aml_bt_pcie_wifi_pm *pm;

	if (!data)
		return -ENODEV;
	pm = symbol_get(w2_g_wifi_pm);
	if (pm) {
		int cnt = atomic_read(&pm->bus_suspend_cnt);

		symbol_put(w2_g_wifi_pm);
		if (cnt != 0) {
			aml_bt_warn(dev,
				    "PCIe suspend skipped: WiFi bus_suspend_cnt=%d\n",
				    cnt);
			return 0;
		}
	}
	aml_bt_sync_rc_list(dev, false);
	return aml_bt_pcie_aon_update(dev, 0xf00060, BIT(26), BIT(25));
}

static int aml_bt_pcie_transport_resume(struct aml_bt_dev *dev)
{
	struct aml_bt_pcie_data *data = dev ? dev->priv : NULL;
	struct aml_bt_pcie_wifi_pm *pm;
	int ret, i, retry;

	if (!data)
		return -ENODEV;
	pm = symbol_get(w2_g_wifi_pm);
	if (pm) {
		int cnt = atomic_read(&pm->bus_suspend_cnt);

		symbol_put(w2_g_wifi_pm);
		if (cnt != 0) {
			aml_bt_warn(dev,
				    "PCIe resume skipped: WiFi bus_suspend_cnt=%d\n",
				    cnt);
			return 0;
		}
	}

	ret = aml_bt_pcie_aon_update(dev, 0xf00060, BIT(25), 0);
	if (ret)
		return ret;
	usleep_range(1000, 1000);

	for (retry = 0; retry < 4; retry++) {
		if (aml_bt_pcie_fw_in_sleep(dev)) {
			usleep_range(1000, 1000);
			aml_bt_pcie_wake_fw(dev);
		}
		for (i = 0; i < 6; i++) {
			if (!(aml_bt_pcie_read_word(data, 0xf00044) & BIT(29)))
				break;
			usleep_range(10000, 10000);
		}
		if (i < 6)
			break;
	}
	if (retry == 4)
		aml_bt_warn(dev, "PCIe resume: BT firmware wake timeout\n");
	return 0;
}

static void aml_bt_pcie_start_work(struct work_struct *work)
{
	struct aml_bt_dev *dev =
		container_of(work, struct aml_bt_dev, fw_load_work.work);
	int attempt, ret = 0;

	aml_bt_load_config(dev);

	ret = aml_bt_pcie_aon_update(dev, 0xf00060, BIT(24),
				     BIT(27) | BIT(26));
	if (ret) {
		aml_bt_warn(dev, "PCIe clear BT low-power flags failed: %d\n",
			    ret);
		return;
	}

	for (attempt = 0; attempt < 3; attempt++) {
		ret = aml_bt_uart_start(dev);
		if (!ret)
			return;
		aml_bt_warn(dev, "PCIe UART HCI start attempt %d failed: %d\n",
			    attempt + 1, ret);
		msleep(500);
	}
	aml_bt_err(dev, "PCIe giving up on UART HCI start: %d\n", ret);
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

	ret = aml_bt_alloc_dev(&pdev->dev, AML_BT_W2, &dev);
	if (ret)
		goto unmap;

	if (dev->hdev) {
		hci_free_dev(dev->hdev);
		dev->hdev = NULL;
	}
	dev->priv = data;
	dev->transport = AML_BT_PCIE;
	dev->read_reg = aml_bt_pcie_read_reg_cb;
	dev->write_reg = aml_bt_pcie_write_reg_cb;
	dev->read_mem = aml_bt_pcie_read_mem_cb;
	dev->write_mem = aml_bt_pcie_write_mem_cb;
	dev->transport_suspend = aml_bt_pcie_transport_suspend;
	dev->transport_resume = aml_bt_pcie_transport_resume;
	strlcpy(dev->fw_name, "aml/w2_bt_fw_uart.bin",
		sizeof(dev->fw_name));

	pci_set_drvdata(pdev, dev);
	aml_bt_input_init(dev);
	aml_bt_init_wakeup_irq(dev);
	aml_bt_sysfs_register(dev);
	aml_bt_coex_init(dev);

	INIT_DELAYED_WORK(&dev->fw_load_work, aml_bt_pcie_start_work);
	schedule_delayed_work(&dev->fw_load_work, msecs_to_jiffies(20));
	aml_bt_info(dev, "W2 PCIe device registered (HCI via UART)\n");
	return 0;

unmap:
	if (data->bar4)
		iounmap(data->bar4);
	if (data->bar2)
		iounmap(data->bar2);
	if (data->bar0)
		iounmap(data->bar0);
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
	cancel_delayed_work_sync(&dev->fw_load_work);
	aml_bt_uart_stop();
	if (data) {
		if (data->bar4)
			iounmap(data->bar4);
		if (data->bar2)
			iounmap(data->bar2);
		if (data->bar0)
			iounmap(data->bar0);
	}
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
