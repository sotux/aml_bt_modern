/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Amlogic W1 shared SDIO/PMU bus operations.
 *
 * aml_sdio.ko owns the shared SDIO functions used by WiFi and BT.  The
 * mac80211 driver consumes this immutable ops table instead of reaching
 * into aml_sdio's mutable global state directly.
 */

#ifndef __W1_SDIO_BUS_OPS_H__
#define __W1_SDIO_BUS_OPS_H__

#include <linux/types.h>
#include <linux/device.h>
#include <linux/mmc/sdio_func.h>

struct w1_sdio_bus_ops {
	int (*wake_w1)(void);
	int (*host_suspend)(struct device *dev);
	int (*host_resume)(struct device *dev);
	void (*set_driver_bit)(bool is_register, int shift);
	void (*power_lock)(void);
	void (*power_unlock)(void);
	int (*init_sdio)(void);
	void *(*mem_prealloc)(int section, unsigned long size);
	int (*irq_num)(void);
	bool (*driver_loaded)(void);
	bool (*after_probe)(void);
	bool (*wifi_sdio_access)(void);
	void (*set_in_insmod)(bool value);
	void (*set_probe_done)(bool value);
	void (*set_irq_enable)(bool value);
	void (*set_wake_cb)(unsigned char (*fn)(void));
	void (*clear_wake_cb)(unsigned char (*fn)(void));
	void (*set_suspend_resume_cb)(int (*suspend)(struct device *dev),
				      int (*resume)(struct device *dev));
	struct sdio_func *(*get_func)(int func_num);
	void (*copy_hif_ops)(void *dst, size_t size);
};

const struct w1_sdio_bus_ops *w1_get_sdio_bus_ops(void);

#endif /* __W1_SDIO_BUS_OPS_H__ */
