/*
 * Amlogic Bluetooth Power Management Implementation
 * Linux 5.15+ compatible
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/pm.h>
#include <linux/timer.h>
#include <linux/clk.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input-event-codes.h>

#include "aml_bt.h"
#include "aml_bt_pm.h"

#define pr_fmt(fmt) "aml_bt_pm: " fmt

#define AML_BT_AON_A17_REG		0xf00044
#define AML_BT_AON_A17_POWER_KEY	BIT(5)
#define AML_BT_AON_A17_NETFLIX_KEY	BIT(6)
#define AML_BT_KEY_NETFLIX		468

/* Power management data */
struct aml_bt_pm_data {
	enum aml_bt_power_state state;
	spinlock_t lock;
	struct timer_list sleep_timer;

	struct {
		u64 sleep_time;		/* Total sleep time (ms) */
		u64 active_time;	/* Total active time (ms) */
		u32 sleep_count;	/* Number of sleep transitions */
		ktime_t last_transition;
	} stats;
};

static void aml_bt_sleep_timeout_handler(struct timer_list *t);

/**
 * aml_bt_pm_init - Initialize power management
 */
int aml_bt_pm_init(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;

	if (!dev)
		return -EINVAL;

	pm = devm_kzalloc(dev->dev, sizeof(*pm), GFP_KERNEL);
	if (!pm)
		return -ENOMEM;

	pm->state = AML_BT_POWER_ACTIVE;
	spin_lock_init(&pm->lock);

	timer_setup(&pm->sleep_timer, aml_bt_sleep_timeout_handler, 0);

	pm->stats.last_transition = ktime_get();
	pm->stats.sleep_count = 0;

	dev->pm_data = pm;

	aml_bt_dbg(dev, "Power management initialized\n");

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_pm_init);

/**
 * aml_bt_pm_cleanup - Cleanup power management
 */
void aml_bt_pm_cleanup(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;

	if (!dev || !dev->pm_data)
		return;

	pm = dev->pm_data;

	del_timer_sync(&pm->sleep_timer);

	aml_bt_dbg(dev, "Power management cleaned up\n");
}
EXPORT_SYMBOL_GPL(aml_bt_pm_cleanup);

/**
 * aml_bt_enter_sleep - Enter sleep mode
 */
int aml_bt_enter_sleep(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;
	ktime_t now;
	s64 delta_ms;
	int ret;

	if (!dev || !dev->pm_data)
		return -EINVAL;

	pm = dev->pm_data;

	spin_lock_irq(&pm->lock);

	if (pm->state == AML_BT_POWER_SLEEP) {
		spin_unlock_irq(&pm->lock);
		return -EALREADY;
	}

	/* Update statistics */
	now = ktime_get();
	delta_ms = ktime_to_ms(ktime_sub(now, pm->stats.last_transition));
	pm->stats.active_time += delta_ms;
	pm->stats.last_transition = now;

	/* Transition state */
	pm->state = AML_BT_POWER_SLEEP;
	pm->stats.sleep_count++;

	spin_unlock_irq(&pm->lock);

	if (dev->hdev)
		hci_suspend_dev(dev->hdev);
	if (dev->transport_suspend) {
		ret = dev->transport_suspend(dev);
		if (ret)
			aml_bt_warn(dev,
				    "transport suspend failed: %d\n", ret);
	}

	aml_bt_info(dev, "Entering sleep mode (active: %llums)\n",
		    pm->stats.active_time);
	if (dev->enable_gpio)
		gpiod_set_value_cansleep(dev->enable_gpio, 0);
	if (dev->clk_core)
		clk_disable_unprepare(dev->clk_core);
	if (dev->clk_peri)
		clk_disable_unprepare(dev->clk_peri);

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_enter_sleep);

/**
 * aml_bt_exit_sleep - Exit sleep mode
 */
int aml_bt_exit_sleep(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;
	ktime_t now;
	s64 delta_ms;
	int ret;

	if (!dev || !dev->pm_data)
		return -EINVAL;

	pm = dev->pm_data;

	spin_lock_irq(&pm->lock);

	if (pm->state != AML_BT_POWER_SLEEP) {
		spin_unlock_irq(&pm->lock);
		return -EALREADY;
	}

	/* Update statistics */
	now = ktime_get();
	delta_ms = ktime_to_ms(ktime_sub(now, pm->stats.last_transition));
	pm->stats.sleep_time += delta_ms;
	pm->stats.last_transition = now;

	/* Transition state */
	pm->state = AML_BT_POWER_ACTIVE;

	spin_unlock_irq(&pm->lock);

	aml_bt_info(dev, "Exiting sleep mode (sleep: %llums)\n",
		    pm->stats.sleep_time);
	if (dev->clk_core)
		clk_prepare_enable(dev->clk_core);
	if (dev->clk_peri)
		clk_prepare_enable(dev->clk_peri);
	if (dev->enable_gpio)
		gpiod_set_value_cansleep(dev->enable_gpio, 1);

	if (dev->transport_resume) {
		ret = dev->transport_resume(dev);
		if (ret)
			aml_bt_warn(dev,
				    "transport resume failed: %d\n", ret);
	}
	if (dev->hdev)
		hci_resume_dev(dev->hdev);
	aml_bt_handle_wake_keys(dev);

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_exit_sleep);

/**
 * aml_bt_set_power_state - Set power state
 */
int aml_bt_set_power_state(struct aml_bt_dev *dev,
			   enum aml_bt_power_state state)
{
	struct aml_bt_pm_data *pm;
	int ret = 0;

	if (!dev || !dev->pm_data)
		return -EINVAL;

	pm = dev->pm_data;

	switch (state) {
	case AML_BT_POWER_OFF:
		if (pm->state == AML_BT_POWER_SLEEP)
			aml_bt_exit_sleep(dev);
		pm->state = AML_BT_POWER_OFF;
		aml_bt_info(dev, "Power off\n");
		break;

	case AML_BT_POWER_SLEEP:
		if (pm->state == AML_BT_POWER_ACTIVE)
			ret = aml_bt_enter_sleep(dev);
		break;

	case AML_BT_POWER_ACTIVE:
		if (pm->state == AML_BT_POWER_SLEEP)
			ret = aml_bt_exit_sleep(dev);
		pm->state = AML_BT_POWER_ACTIVE;
		break;

	default:
		return -EINVAL;
	}

	return ret;
}
EXPORT_SYMBOL_GPL(aml_bt_set_power_state);

/**
 * aml_bt_get_power_state - Get power state
 */
enum aml_bt_power_state aml_bt_get_power_state(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;
	enum aml_bt_power_state state;

	if (!dev || !dev->pm_data)
		return AML_BT_POWER_OFF;

	pm = dev->pm_data;

	spin_lock_irq(&pm->lock);
	state = pm->state;
	spin_unlock_irq(&pm->lock);

	return state;
}
EXPORT_SYMBOL_GPL(aml_bt_get_power_state);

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

/**
 * aml_bt_wakeup_irq - Handle wakeup interrupt
 */
int aml_bt_wakeup_irq(struct aml_bt_dev *dev)
{
	struct aml_bt_pm_data *pm;

	if (!dev || !dev->pm_data)
		return -EINVAL;

	pm = dev->pm_data;

	if (pm->state == AML_BT_POWER_SLEEP) {
		aml_bt_dbg(dev, "Wakeup interrupt received\n");
		return aml_bt_exit_sleep(dev);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_wakeup_irq);

/**
 * aml_bt_sleep_timeout_handler - Sleep timeout handler
 */
static void aml_bt_sleep_timeout_handler(struct timer_list *t)
{
	/* This would be called when device has been idle */
	/* Implementation depends on containing structure */
}

/**
 * aml_bt_suspend - System suspend
 */
int aml_bt_suspend(struct device *dev)
{
	struct aml_bt_dev *aml_dev;

	if (!dev)
		return -EINVAL;

	aml_dev = dev_get_drvdata(dev);
	if (!aml_dev)
		return -ENODEV;

	dev_info(dev, "System suspend\n");

	/* Transition to sleep before suspend */
	if (aml_bt_get_power_state(aml_dev) == AML_BT_POWER_ACTIVE) {
		int ret = aml_bt_enter_sleep(aml_dev);

		if (ret && ret != -EALREADY)
			return ret;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_suspend);

/**
 * aml_bt_resume - System resume
 */
int aml_bt_resume(struct device *dev)
{
	struct aml_bt_dev *aml_dev;

	if (!dev)
		return -EINVAL;

	aml_dev = dev_get_drvdata(dev);
	if (!aml_dev)
		return -ENODEV;

	dev_info(dev, "System resume\n");

	/* Transition back to active after resume */
	if (aml_bt_get_power_state(aml_dev) == AML_BT_POWER_SLEEP) {
		int ret = aml_bt_exit_sleep(aml_dev);

		if (ret && ret != -EALREADY)
			return ret;
	} else {
		aml_bt_handle_wake_keys(aml_dev);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_resume);

/**
 * aml_bt_runtime_suspend - Runtime suspend
 */
int aml_bt_runtime_suspend(struct device *dev)
{
	return aml_bt_suspend(dev);
}
EXPORT_SYMBOL_GPL(aml_bt_runtime_suspend);

/**
 * aml_bt_runtime_resume - Runtime resume
 */
int aml_bt_runtime_resume(struct device *dev)
{
	return aml_bt_resume(dev);
}
EXPORT_SYMBOL_GPL(aml_bt_runtime_resume);

/**
 * aml_bt_pm_get_stats - Get PM statistics
 */
int aml_bt_pm_get_stats(struct aml_bt_dev *dev, u64 *sleep_ms,
		        u64 *active_ms, u32 *sleep_count)
{
	struct aml_bt_pm_data *pm;

	if (!dev || !dev->pm_data || !sleep_ms || !active_ms || !sleep_count)
		return -EINVAL;

	pm = dev->pm_data;

	spin_lock_irq(&pm->lock);
	*sleep_ms = pm->stats.sleep_time;
	*active_ms = pm->stats.active_time;
	*sleep_count = pm->stats.sleep_count;
	spin_unlock_irq(&pm->lock);

	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_pm_get_stats);

/* Power management operations */
const struct dev_pm_ops aml_bt_pm_ops = {
	.suspend = aml_bt_suspend,
	.resume = aml_bt_resume,
	.runtime_suspend = aml_bt_runtime_suspend,
	.runtime_resume = aml_bt_runtime_resume,
};
EXPORT_SYMBOL_GPL(aml_bt_pm_ops);

MODULE_DESCRIPTION("Amlogic Bluetooth Power Management");
MODULE_AUTHOR("AML Bluetooth Team");
MODULE_LICENSE("GPL v2");
