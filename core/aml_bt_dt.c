/*
 * Amlogic Bluetooth Device Tree Support Implementation
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_gpio.h>
#include <linux/clk.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input-event-codes.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/pm_wakeup.h>

#include "aml_bt.h"
#include "aml_bt_dt.h"
#include "aml_bt_pm.h"

#define pr_fmt(fmt) "aml_bt_dt: " fmt

#define AML_BT_AON_A17_REG		0xf00044
#define AML_BT_AON_A17_POWER_KEY	BIT(5)
#define AML_BT_AON_A17_NETFLIX_KEY	BIT(6)
#define AML_BT_KEY_NETFLIX		468
#define AML_BT_INPUT_NAME		"input_btrcu"
#define AML_BT_INPUT_PHYS		"aml_bt/input0"
#define AML_BT_RC_LIST_ADDR		0x514940
#define AML_BT_RC_LIST_MAX		8

/* Device tree match table */
const struct of_device_id aml_bt_of_match_table[] = {
	{ .compatible = "aml,w1-bt", .data = (void *)(long)AML_BT_W1 },
	{ .compatible = "aml,w1u-bt", .data = (void *)(long)AML_BT_W1U },
	{ .compatible = "aml,w2-bt", .data = (void *)(long)AML_BT_W2 },
	{ .compatible = "aml,w2l-bt", .data = (void *)(long)AML_BT_W2L },
	{ .compatible = "amlogic,aml-bt", .data = (void *)(long)AML_BT_W1 },
	{ .compatible = "amlogic, aml-bt", .data = (void *)(long)AML_BT_W1 },
	{},
};
EXPORT_SYMBOL_GPL(aml_bt_of_match_table);

/**
 * aml_bt_get_platform_type - Parse platform type
 */
int aml_bt_get_platform_type(struct device_node *node)
{
	const char *platform;
	int ret;

	if (!node)
		return -EINVAL;

	/* Try explicit property first */
	ret = of_property_read_string(node, AML_BT_DT_PROP_PLATFORM,
				      &platform);
	if (ret == 0) {
		if (strcmp(platform, AML_BT_PLATFORM_W1) == 0)
			return AML_BT_W1;
		if (strcmp(platform, AML_BT_PLATFORM_W1U) == 0)
			return AML_BT_W1U;
		if (strcmp(platform, AML_BT_PLATFORM_W2) == 0)
			return AML_BT_W2;
		if (strcmp(platform, AML_BT_PLATFORM_W2L) == 0)
			return AML_BT_W2L;

		pr_warn("Unknown platform string: %s\n", platform);
		return -EINVAL;
	}

	/* Fallback to compatible property */
	if (of_device_is_compatible(node, "aml,w1-bt"))
		return AML_BT_W1;
	if (of_device_is_compatible(node, "aml,w1u-bt"))
		return AML_BT_W1U;
	if (of_device_is_compatible(node, "aml,w2-bt"))
		return AML_BT_W2;
	if (of_device_is_compatible(node, "aml,w2l-bt"))
		return AML_BT_W2L;
	if (of_device_is_compatible(node, AML_BT_DT_COMPAT_LEGACY_NOSPACE) ||
	    of_device_is_compatible(node, AML_BT_DT_COMPAT_LEGACY_SPACE))
		return AML_BT_W1;

	pr_err("No matching platform type found\n");
	return -ENODEV;
}
EXPORT_SYMBOL_GPL(aml_bt_get_platform_type);

/**
 * aml_bt_get_firmware_name - Get firmware filename
 */
int aml_bt_get_firmware_name(struct device_node *node, char *name,
			     size_t size)
{
	const char *fw_name;
	int ret;

	if (!node || !name || size == 0)
		return -EINVAL;

	ret = of_property_read_string(node, AML_BT_DT_PROP_FIRMWARE,
				      &fw_name);
	if (ret != 0)
		return -ENOENT;

	if (strlen(fw_name) >= size)
		return -ENAMETOOLONG;

	strlcpy(name, fw_name, size);
	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_get_firmware_name);

/**
 * aml_bt_get_clk_rate - Get clock rate
 */
unsigned long aml_bt_get_clk_rate(struct device_node *node)
{
	u32 rate = 0;

	if (!node)
		return 24000000;  /* Default 24MHz */

	of_property_read_u32(node, AML_BT_DT_PROP_CLK_RATE, &rate);

	return rate ? rate : 24000000;
}
EXPORT_SYMBOL_GPL(aml_bt_get_clk_rate);

/**
 * aml_bt_get_irq - Get interrupt number
 */
int aml_bt_get_irq(struct device_node *node, struct aml_bt_dev *dev)
{
	int irq;

	if (!node || !dev)
		return -EINVAL;

	irq = of_irq_get(node, 0);
	if (irq < 0) {
		if (dev)
			aml_bt_err(dev, "Failed to get IRQ from DT\n");
		return irq;
	}

	if (dev)
		aml_bt_dbg(dev, "Got IRQ %d from DT\n", irq);

	return irq;
}
EXPORT_SYMBOL_GPL(aml_bt_get_irq);

/**
 * aml_bt_get_gpio - Get GPIO descriptor
 */
struct gpio_desc *aml_bt_get_gpio(struct device *dev, const char *name)
{
	struct gpio_desc *gd;

	if (!dev || !name)
		return ERR_PTR(-EINVAL);

	gd = devm_gpiod_get_optional(dev, name, GPIOD_OUT_HIGH);
	if (IS_ERR(gd)) {
		dev_dbg(dev, "Failed to get GPIO '%s'\n", name);
		return gd;
	}

	if (gd)
		dev_dbg(dev, "Got GPIO '%s'\n", name);

	return gd;
}
EXPORT_SYMBOL_GPL(aml_bt_get_gpio);

/**
 * aml_bt_get_clk - Get clock handle
 */
struct clk *aml_bt_get_clk(struct device *dev, const char *name)
{
	struct clk *clk;

	if (!dev || !name)
		return ERR_PTR(-EINVAL);

	clk = devm_clk_get_optional(dev, name);
	if (IS_ERR(clk)) {
		dev_dbg(dev, "Failed to get clock '%s'\n", name);
		return clk;
	}

	if (clk)
		dev_dbg(dev, "Got clock '%s'\n", name);

	return clk;
}
EXPORT_SYMBOL_GPL(aml_bt_get_clk);

static void aml_bt_report_key(struct aml_bt_dev *dev, unsigned int keycode,
			      const char *name)
{
	if (!dev->input_dev || !dev->input_registered)
		return;

	input_report_key(dev->input_dev, keycode, 1);
	input_sync(dev->input_dev);
	input_report_key(dev->input_dev, keycode, 0);
	input_sync(dev->input_dev);
	aml_bt_info(dev, "wake key: %s\n", name);
}

int aml_bt_handle_wake_keys(struct aml_bt_dev *dev)
{
	u32 key;
	int ret;

	if (!dev || !dev->read_reg || !dev->write_reg)
		return 0;

	ret = dev->read_reg(dev, AML_BT_AON_A17_REG, &key);
	if (ret)
		return ret;

	if (key & AML_BT_AON_A17_POWER_KEY) {
		key &= ~AML_BT_AON_A17_POWER_KEY;
		dev->write_reg(dev, AML_BT_AON_A17_REG, key);
		aml_bt_report_key(dev, KEY_POWER, "power");
	} else if (key & AML_BT_AON_A17_NETFLIX_KEY) {
		key &= ~AML_BT_AON_A17_NETFLIX_KEY;
		dev->write_reg(dev, AML_BT_AON_A17_REG, key);
		aml_bt_report_key(dev, AML_BT_KEY_NETFLIX, "netflix");
	}

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_handle_wake_keys);

int aml_bt_input_init(struct aml_bt_dev *dev)
{
	struct input_dev *idev;
	int ret;

	if (!dev)
		return -EINVAL;
	if (dev->input_registered)
		return 0;

	idev = input_allocate_device();
	if (!idev)
		return -ENOMEM;

	idev->name = AML_BT_INPUT_NAME;
	idev->phys = AML_BT_INPUT_PHYS;
	idev->dev.parent = dev->dev;
	idev->id.bustype = BUS_ISA;
	idev->id.vendor = 0x0001;
	idev->id.product = 0x0001;
	idev->id.version = 0x0100;
	idev->rep[REP_DELAY] = 0xffffffff;
	idev->rep[REP_PERIOD] = 0xffffffff;
	idev->keycodesize = sizeof(unsigned short);
	idev->keycodemax = 0x1ff;

	set_bit(EV_KEY, idev->evbit);
	set_bit(KEY_POWER, idev->keybit);
	set_bit(AML_BT_KEY_NETFLIX, idev->keybit);

	ret = input_register_device(idev);
	if (ret) {
		aml_bt_warn(dev, "input_register_device failed: %d\n", ret);
		input_free_device(idev);
		return ret;
	}

	dev->input_dev = idev;
	dev->input_registered = true;
	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_input_init);

void aml_bt_input_cleanup(struct aml_bt_dev *dev)
{
	if (!dev)
		return;

	if (dev->input_registered && dev->input_dev) {
		input_unregister_device(dev->input_dev);
		dev->input_dev = NULL;
		dev->input_registered = false;
	} else if (dev->input_dev) {
		input_free_device(dev->input_dev);
		dev->input_dev = NULL;
	}
}
EXPORT_SYMBOL_GPL(aml_bt_input_cleanup);

static void aml_bt_wake_work(struct work_struct *work)
{
	struct aml_bt_dev *dev =
		container_of(work, struct aml_bt_dev, wake_work);

	if (dev->wakeup_source)
		__pm_stay_awake(dev->wakeup_source);
	aml_bt_handle_wake_keys(dev);
	aml_bt_wakeup_irq(dev);
	if (dev->wakeup_source)
		__pm_relax(dev->wakeup_source);
}

static irqreturn_t aml_bt_wakeup_isr(int irq, void *data)
{
	struct aml_bt_dev *dev = data;

	if (!dev)
		return IRQ_NONE;
	queue_work(dev->workqueue, &dev->wake_work);
	return IRQ_HANDLED;
}

static struct gpio_desc *aml_bt_find_wakeup_gpio(struct aml_bt_dev *dev)
{
	struct device_node *np;
	struct gpio_desc *gd;
	int gpio, ret;

	if (dev->btwakeup_gpio)
		return dev->btwakeup_gpio;

	gd = devm_gpiod_get_optional(dev->dev, "btwakeup", GPIOD_IN);
	if (!IS_ERR_OR_NULL(gd))
		return gd;
	if (IS_ERR(gd))
		aml_bt_dbg(dev, "btwakeup GPIO lookup failed: %ld\n",
			   PTR_ERR(gd));

	np = of_find_node_by_name(NULL, "aml_bt");
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "amlogic,aml-bt");
	if (!np)
		return NULL;

	gpio = of_get_named_gpio(np, "btwakeup-gpios", 0);
	of_node_put(np);
	if (!gpio_is_valid(gpio))
		return NULL;

	ret = devm_gpio_request_one(dev->dev, gpio, GPIOF_IN,
				    "aml_bt_wakeup");
	if (ret) {
		aml_bt_warn(dev, "legacy btwakeup GPIO request failed: %d\n",
			    ret);
		return NULL;
	}
	return gpio_to_desc(gpio);
}

int aml_bt_init_wakeup_irq(struct aml_bt_dev *dev)
{
	struct gpio_desc *gd;
	int irq, ret;

	if (!dev || !dev->dev)
		return -EINVAL;

	if (!dev->wake_work_initialized) {
		INIT_WORK(&dev->wake_work, aml_bt_wake_work);
		dev->wake_work_initialized = true;
	}
	if (dev->wake_irq_requested)
		return 0;
	if (!dev->workqueue)
		return 0;

	gd = aml_bt_find_wakeup_gpio(dev);
	if (!gd)
		return 0;
	dev->btwakeup_gpio = gd;

	irq = gpiod_to_irq(gd);
	if (irq < 0) {
		aml_bt_warn(dev, "btwakeup GPIO has no IRQ: %d\n", irq);
		return irq;
	}

	ret = request_irq(irq, aml_bt_wakeup_isr, IRQF_TRIGGER_FALLING,
			  "aml_bt_wakeup", dev);
	if (ret) {
		aml_bt_warn(dev, "failed to request wakeup IRQ %d: %d\n",
			    irq, ret);
		return ret;
	}

	dev->wake_irq = irq;
	dev->wake_irq_requested = true;
	device_init_wakeup(dev->dev, true);
	if (!dev->wakeup_source)
		dev->wakeup_source = wakeup_source_register(dev->dev,
							    "aml_bt_wakeup");
	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_init_wakeup_irq);

void aml_bt_cleanup_wakeup_irq(struct aml_bt_dev *dev)
{
	if (!dev)
		return;

	if (dev->wake_work_initialized)
		cancel_work_sync(&dev->wake_work);

	if (dev->wake_irq_requested && dev->wake_irq >= 0) {
		free_irq(dev->wake_irq, dev);
		dev->wake_irq_requested = false;
	}
	dev->wake_irq = -1;

	if (dev->wakeup_source) {
		wakeup_source_unregister(dev->wakeup_source);
		dev->wakeup_source = NULL;
	}
	if (dev->dev)
		device_init_wakeup(dev->dev, false);
}
EXPORT_SYMBOL_GPL(aml_bt_cleanup_wakeup_irq);

int aml_bt_sync_rc_list(struct aml_bt_dev *dev, bool clear)
{
	u8 list[AML_BT_RC_LIST_MAX][6];
	u32 count, i, addr;

	if (!dev || !dev->write_mem || dev->platform == AML_BT_W1)
		return 0;

	if (dev->platform == AML_BT_W1U)
		addr = dev->transport == AML_BT_SDIO ? 0xa163c0 : 0x93bba0;
	else
		addr = AML_BT_RC_LIST_ADDR;
	memset(list, 0, sizeof(list));
	if (!clear) {
		count = min_t(u32, dev->config.rc_count, AML_BT_RC_LIST_MAX);
		for (i = 0; i < count; i++)
			memcpy(list[i], dev->config.rc_list[i], 6);
	}
	return dev->write_mem(dev, addr, (const u8 *)list, sizeof(list));
}
EXPORT_SYMBOL_GPL(aml_bt_sync_rc_list);

/**
 * aml_bt_parse_dt - Parse device tree
 */
int aml_bt_parse_dt(struct device_node *node, struct aml_bt_dev *dev)
{
	int platform_type;
	int irq;
	unsigned long clk_rate;
	struct gpio_desc *reset_gpio, *enable_gpio, *btwakeup_gpio, *hostwake_gpio;
	struct clk *clk_core, *clk_peri;
	char fw_name[256];

	if (!node || !dev)
		return -EINVAL;

	aml_bt_dbg(dev, "Parsing device tree\n");

	/* Get platform type */
	platform_type = aml_bt_get_platform_type(node);
	if (platform_type < 0) {
		aml_bt_err(dev, "Failed to get platform type from DT\n");
		return platform_type;
	}
	dev->platform = (enum aml_bt_platform)platform_type;
	aml_bt_info(dev, "Platform type: %d\n", dev->platform);

	/* Get interrupt */
	irq = aml_bt_get_irq(node, dev);
	if (irq < 0) {
		aml_bt_warn(dev, "Failed to get IRQ from DT (using default)\n");
		irq = 0;
	}
	dev->irq = irq;

	/* Get clocks */
	clk_core = aml_bt_get_clk(dev->dev, AML_BT_CLK_CORE);
	if (IS_ERR(clk_core))
		clk_core = NULL;
	dev->clk_core = clk_core;

	clk_peri = aml_bt_get_clk(dev->dev, AML_BT_CLK_PERI);
	if (IS_ERR(clk_peri))
		clk_peri = NULL;
	dev->clk_peri = clk_peri;

	/* Get clock rate */
	clk_rate = aml_bt_get_clk_rate(node);
	aml_bt_dbg(dev, "Clock rate: %lu Hz\n", clk_rate);

	/* Get GPIOs */
	reset_gpio = aml_bt_get_gpio(dev->dev, "reset");
	if (!IS_ERR_OR_NULL(reset_gpio))
		dev->reset_gpio = reset_gpio;

	enable_gpio = aml_bt_get_gpio(dev->dev, "enable");
	if (!IS_ERR_OR_NULL(enable_gpio))
		dev->enable_gpio = enable_gpio;
	else {
		enable_gpio = aml_bt_get_gpio(dev->dev, "bt_en");
		if (!IS_ERR_OR_NULL(enable_gpio))
			dev->enable_gpio = enable_gpio;
	}

	btwakeup_gpio = devm_gpiod_get_optional(dev->dev, "btwakeup", GPIOD_IN);
	if (IS_ERR(btwakeup_gpio))
		btwakeup_gpio = NULL;
	if (!IS_ERR_OR_NULL(btwakeup_gpio))
		dev->btwakeup_gpio = btwakeup_gpio;
	aml_bt_init_wakeup_irq(dev);

	hostwake_gpio = aml_bt_get_gpio(dev->dev, "hostwake");
	if (!IS_ERR_OR_NULL(hostwake_gpio))
		dev->hostwake_gpio = hostwake_gpio;

	/* Get firmware name */
	if (aml_bt_get_firmware_name(node, fw_name, sizeof(fw_name)) == 0) {
		strlcpy(dev->fw_name, fw_name, sizeof(dev->fw_name));
		aml_bt_dbg(dev, "Firmware: %s\n", dev->fw_name);
	}

	aml_bt_info(dev, "Device tree parsing complete\n");
	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_parse_dt);

MODULE_DESCRIPTION("Amlogic Bluetooth Device Tree Support");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
