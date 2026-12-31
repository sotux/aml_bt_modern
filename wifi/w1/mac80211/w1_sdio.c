// SPDX-License-Identifier: GPL-2.0+
/*
 * Amlogic W1 WiFi mac80211 driver - SDIO bus, PMU, firmware download and IRQ
 *
 * The W1 SDIO core (aml_sdio.ko) owns the shared SDIO functions used by
 * both WiFi and BT.  This file only consumes the exported W1 HIF ops and
 * keeps the WiFi-specific PMU/firmware/IRQ state.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/interrupt.h>
#include <linux/firmware.h>
#include <linux/mmc/sdio.h>
#include <linux/mmc/sdio_func.h>
#include <linux/mmc/host.h>
#include <linux/jiffies.h>

#include "w1_internal.h"
#include "wifi_hal_com.h"
#include "wifi_hif.h"
#include "wifi_hal_txdesc.h"
#include "patch_fi_cmd.h"
#include "wifi_aon_addr.h"
#include "chip_intf_reg.h"
#include "w1_sdio_bus_ops.h"

#define W1_WIFI_FW_NAME "aml/w1_wifi_fw.bin"
#define W1_WIFI_FW_SIZE (ICCM_ALL_LEN + DCCM_LEN)

struct w1_dev *w1_global;
static const struct w1_sdio_bus_ops *w1_bus;

static const struct w1_sdio_bus_ops *w1_sdio_ops(void)
{
	if (!w1_bus)
		w1_bus = w1_get_sdio_bus_ops();
	return w1_bus;
}

unsigned int w1_sdio_rx_align(unsigned int len)
{
	struct sdio_func *func;

	if (!w1_sdio_ops())
		return len;
	func = w1_sdio_ops()->get_func(SDIO_FUNC6);
	if (!func || !func->card)
		return len;
	return sdio_align_size(func, len);
}

static enum irqreturn w1_irq_primary(int irq, void *data)
{
	struct w1_dev *w1 = data;

	if (!w1 || !READ_ONCE(w1->irq_registered) ||
	    !READ_ONCE(w1->device_started))
		return IRQ_NONE;

	return IRQ_WAKE_THREAD;
}

static void w1_fw_event_process(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct fw_event_to_driver *event;
	unsigned int addr;

	addr = hif->hw_config.fweventaddress;
	if (!addr)
		return;

	event = kzalloc(sizeof(*event), GFP_KERNEL);
	if (!event)
		return;

	hif->hif_ops.hi_read_sram((unsigned char *)event,
				  (unsigned char *)(SYS_TYPE)addr,
				  sizeof(*event));

	while (w1->fw_event_counter != event->event_counter) {
		struct fw_event_no_data *normal;
		u8 counter = w1->fw_event_counter;

		normal = &event->event_data[counter % WIFI_MAX_FW_EVENT].normal_event;
		if (w1_debug > 1)
			pr_info("aml_w1: fw event %u vid %u\n",
				normal->basic_info.event,
				normal->basic_info.vid);
		if (normal->basic_info.event == TBTT_EVENT) {
			/* Beacons are delivered through the normal RX path. */
		} else if (normal->basic_info.event == DPD_CALIBRATION_EVENT) {
			w1_dpd_calibration(w1);
		} else if (normal->basic_info.event == TX_ERROR_EVENT) {
			struct tx_error_event *err = (void *)normal;

			pr_warn_ratelimited("aml_w1: tx error 0x%x, frame 0x%x\n",
					    err->error_type, err->frame_type);
			w1_tx_error_recover(w1);
		}

		event->event_data[0].data[28] = counter;
		hif->hif_ops.hi_write_sram(&event->event_data[0].data[28],
					   (unsigned char *)(SYS_TYPE)(addr + 32),
					   sizeof(u32));
		w1->fw_event_counter++;
	}

	kfree(event);
}

static irqreturn_t w1_irq_thread(int irq, void *data)
{
	struct w1_dev *w1 = data;
	struct hw_interface *hif = w1->hif;
	unsigned int status;
	bool bus_claimed = false;
	bool rx_copied = false;
	bool tx_fetched = false;
	bool fw_event = false;

	if (!READ_ONCE(w1->device_started))
		return IRQ_HANDLED;

	if (hif->hif_ops.hi_bus_claim && !hif->hif_ops.hi_bus_claim())
		bus_claimed = true;

	status = hif->hif_ops.hi_read_word(RG_WIFI_IF_HOST_IRQ_ST);
	if (w1_health) {
		static unsigned long next_log;

		if (time_after(jiffies, next_log)) {
			struct tx_complete_status *txc = w1->tx_status_buf;
			u32 fwframe = 0, fwpage = 0;

			if (txc && hif->hw_config.txcompleteaddress) {
				hif->hif_ops.hi_read_sram(
					(unsigned char *)txc,
					(unsigned char *)(SYS_TYPE)
					hif->hw_config.txcompleteaddress,
					sizeof(*txc));
				fwframe = txc->txdoneframecounter;
				fwpage = txc->txpagecounter;
			}

			next_log = jiffies + 2 * HZ;
			pr_info("aml_w1: health irq=%08x rxptr=%u rxhost=%u fdh=%u fdt=%u infl=%u free=%u qlen=%u done=%u pagedone=%u off=%u fwev=%u fwf=%u fwp=%u pool=%u/%u\n",
				status,
				(status & FW_RX_PTR_MASK) >> FW_RX_PTR_OFFSET,
				w1->rx_host_offset,
				hif->rx_fifo.FDH, hif->rx_fifo.FDT,
				w1->tx_inflight, w1->tx_page_free,
				skb_queue_len(&w1->tx_queue),
				w1->tx_done_counter, w1->tx_page_done_counter,
				w1->tx_page_offset, w1->fw_event_counter,
				fwframe, fwpage, w1->rx_pool_hits,
				w1->rx_pool_fallback);
		}
	}

	if (status) {
		if (status & GOTO_WAKEUP_VID0) {
			if (w1->fw_ps_status == HAL_FW_IN_SLEEP)
				w1->fw_ps_status = HAL_FW_IN_AWAKE;
		}

		if (status & RX_OK) {
			w1_rx_copy_irq(w1,
				       (status & FW_RX_PTR_MASK) >>
				       FW_RX_PTR_OFFSET);
			rx_copied = true;
		}

		if (status & TX_OK) {
			w1_tx_complete_fetch(w1);
			tx_fetched = true;
		}

		if (status & FW_EVENT)
			fw_event = true;

		if (status & (TX_ERROR_IRQ | RX_ERROR_IRQ))
			pr_warn_ratelimited("aml_w1: irq error status=0x%08x\n",
					    status);
	}

	/* RG_WIFI_IF_HOST_IRQ_ST is read-clear; BIT(31) re-enables host IRQ. */
	hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_CLR, SDIO_FW2HOST_EN);

	if (bus_claimed)
		hif->hif_ops.hi_bus_release();

	if (fw_event)
		w1_fw_event_process(w1);
	if (rx_copied)
		w1_rx_process(w1);
	if (tx_fetched)
		w1_tx_complete_process(w1);

	return IRQ_HANDLED;
}

static unsigned char w1_pmu_status(struct w1_dev *w1)
{
	return w1->hif->hif_ops.hi_bottom_read8(SDIO_FUNC1,
						RG_SDIO_PMU_STATUS);
}

/* Power the Wi-Fi part off, as the vendor recovery does: PHY, MAC and CPU in
 * reset, PMU forced to sleep. The Bluetooth part has its own PMU registers.
 */
static void w1_pmu_power_off(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	RG_BG_A16_FIELD_T reg_bg16;
	RG_BG_A12_FIELD_T reg_bg12;
	unsigned int reg;

	/* rf dig back to dvdd09_ao, then its ldo and bg ldo off */
	reg_bg16.data = hif->hif_ops.hi_read_word(RG_BG_A16);
	reg_bg16.b.RG_WF_SLEEP_ENB = 0;
	hif->hif_ops.hi_write_word(RG_BG_A16, reg_bg16.data);
	reg_bg16.b.RG_WF_DVDD_LDO_EN = 0;
	hif->hif_ops.hi_write_word(RG_BG_A16, reg_bg16.data);
	msleep(2);
	reg_bg12.data = hif->hif_ops.hi_read_word(RG_BG_A12);
	reg_bg12.b.RG_WF_BG_EN = 0;
	hif->hif_ops.hi_write_word(RG_BG_A12, reg_bg12.data);

	reg = hif->hif_ops.hi_read_word(RG_AON_A29);
	hif->hif_ops.hi_write_word(RG_AON_A29, reg | BIT(1) | BIT(0));

	hif->hif_ops.hi_write_word(RG_PMU_A12, 0xbea2e);
	hif->hif_ops.hi_write_word(RG_PMU_A14, 0x1);
	hif->hif_ops.hi_write_word(RG_PMU_A16, 0x0);
	msleep(2);
	hif->hif_ops.hi_write_word(RG_PMU_A18, 0x8700);
	hif->hif_ops.hi_write_word(RG_PMU_A20, 0x3ff01ff);
	hif->hif_ops.hi_write_word(RG_PMU_A17, 0x703);

	/* rf idle */
	reg = hif->hif_ops.hi_read_word(RG_AON_A30);
	hif->hif_ops.hi_write_word(RG_AON_A30, reg | BIT(12));

	hif->hif_ops.hi_write_word(RG_PMU_A22, 0x707);
	hif->hif_ops.hi_write_word(RG_INTF_CPU_CLK, 0x4f070001);
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ,
				      (PMU_SLEEP_MODE << 1) | BIT(0));
	msleep(50);
}

static void w1_pmu_power_on(struct w1_dev *w1, bool restart)
{
	struct hw_interface *hif = w1->hif;
	unsigned char host_req_status;
	unsigned char wifi_pmu_status;
	unsigned int retry = 0;
	RG_BG_A16_FIELD_T reg_bg16;
	RG_BG_A12_FIELD_T reg_bg12;

	wifi_pmu_status = w1_pmu_status(w1);
	pr_debug("aml_w1: PMU status before power on: 0x%x\n",
		 wifi_pmu_status);

	host_req_status = 0;
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ,
				      host_req_status);
	msleep(10);

	/* open bg ldo */
	reg_bg12.data = hif->hif_ops.hi_read_word(RG_BG_A12);
	reg_bg12.b.RG_WF_BG_EN = 1;
	hif->hif_ops.hi_write_word(RG_BG_A12, reg_bg12.data);

	/* switch rf dig to rf ldo */
	reg_bg16.data = hif->hif_ops.hi_read_word(RG_BG_A16);
	reg_bg16.b.RG_WF_DVDD_LDO_EN = 1;
	hif->hif_ops.hi_write_word(RG_BG_A16, reg_bg16.data);
	msleep(20);

	/* switch off rf dig from dvdd09_ao */
	reg_bg16.data = hif->hif_ops.hi_read_word(RG_BG_A16);
	reg_bg16.b.RG_WF_SLEEP_ENB = 1;
	hif->hif_ops.hi_write_word(RG_BG_A16, reg_bg16.data);
	msleep(2);

	hif->hif_ops.hi_write_word(RG_PMU_A12, restart ? 0x16a2c : 0x2a2c);
	hif->hif_ops.hi_write_word(RG_PMU_A14, 0x1);
	hif->hif_ops.hi_write_word(RG_PMU_A17, 0x700);
	hif->hif_ops.hi_write_word(RG_PMU_A20, 0x0);
	hif->hif_ops.hi_write_word(RG_PMU_A18, 0x1700);
	hif->hif_ops.hi_write_word(RG_PMU_A22, 0x704);
	hif->hif_ops.hi_write_word(RG_PMU_A24, 0x0);

	host_req_status = (PMU_PWR_OFF << 1) | BIT(0);
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ,
				      host_req_status);
	host_req_status = 0;
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ,
				      host_req_status);
	msleep(20);

	wifi_pmu_status = w1_pmu_status(w1);
	while ((wifi_pmu_status & 0xF) != PMU_ACT_MODE) {
		if ((wifi_pmu_status & 0xF) == 0xF) {
			pr_err("aml_w1: PMU not responding (0x%x)\n",
			       wifi_pmu_status);
			return;
		}
		if (retry++ >= 100) {
			pr_err("aml_w1: PMU did not reach ACT mode (0x%x)\n",
			       wifi_pmu_status);
			return;
		}
		msleep(10);
		wifi_pmu_status = w1_pmu_status(w1);
	}

	pr_debug("aml_w1: PMU powered on (0x%x)\n", wifi_pmu_status);
}

/* The Wi-Fi firmware clears this bit when it starts.  It is set again later in a
 * cold start, but not when only the Wi-Fi part is started again: the wake-up
 * pulse on gpioA18 then does not get out of the chip.
 */
static bool w1_wake_pin_get(struct w1_dev *w1)
{
	return w1->hif->hif_ops.hi_read_word(RG_AON_A8) & BIT(0);
}

static void w1_wake_pin_restore(struct w1_dev *w1, bool set)
{
	struct hw_interface *hif = w1->hif;

	if (set)
		hif->hif_ops.hi_write_word(RG_AON_A8,
			hif->hif_ops.hi_read_word(RG_AON_A8) | BIT(0));
}

static void w1_sdio_calibration(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	unsigned int i, j, k, l;
	int ret;
	bool bus_claimed = false;

	/*
	 * Calibration sweeps SDIO timing/abort settings; keep it exclusive so
	 * another SDIO client (e.g. BT func5 sideband) is not hit by transient
	 * CRC/IO_ABORT errors while WiFi probes.
	 */
	if (hif->hif_ops.hi_bus_claim && !hif->hif_ops.hi_bus_claim())
		bus_claimed = true;

	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c0, 0);
	for (i = 0; i < 32; i += 4) {
		hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c2, i);
		for (j = 0; j < 32; j += 4) {
			hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c3, j);
			for (k = 0; k < 32; k += 4) {
				hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c4, k);
				for (l = 0; l < 32; l += 4) {
					hif->hif_ops.hi_bottom_write8(SDIO_FUNC1,
								      0x2c5, l);
					ret = hif->hif_ops.hi_write_reg32(
						RG_SCFG_SRAM_FUNC, l);
					if (!ret)
						goto out;
					hif->hif_ops.hi_bottom_write8(
						SDIO_FUNC0, SDIO_CCCR_IOABORT, 0x1);
				}
			}
		}
	}

	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c2, 0);
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c3, 0);
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c4, 0);
	hif->hif_ops.hi_bottom_write8(SDIO_FUNC1, 0x2c5, 0);
out:
	if (bus_claimed)
		hif->hif_ops.hi_bus_release();
}

static void w1_aon_write(struct w1_dev *w1, unsigned int addr,
			 unsigned int data)
{
	w1->hif->hif_ops.bt_hi_write_word(addr, data);
}

static unsigned int w1_aon_read(struct w1_dev *w1, unsigned int addr)
{
	return w1->hif->hif_ops.bt_hi_read_word(addr);
}

static void w1_bbpll_init(struct w1_dev *w1)
{
	RG_DPLL_A0_FIELD_T a0 = { .data = 0x00000c01 };
	RG_DPLL_A1_FIELD_T a1 = { .data = 0x00000090 };
	RG_DPLL_A2_FIELD_T a2 = { .data = 0x40095000 };
	RG_DPLL_A3_FIELD_T a3 = { .data = 0x02fe78fd };
	RG_DPLL_A4_FIELD_T a4 = { .data = 0x00050851 };
	RG_DPLL_A5_FIELD_T a5 = { .data = 0x00000138 };
	RG_DPLL_A6_FIELD_T a6 = { .data = 0x00000000 };

	w1_aon_write(w1, RG_DPLL_A0, a0.data);
	w1_aon_write(w1, RG_DPLL_A1, a1.data);
	w1_aon_write(w1, RG_DPLL_A2, a2.data);
	w1_aon_write(w1, RG_DPLL_A3, a3.data);
	w1_aon_write(w1, RG_DPLL_A4, a4.data);
	w1_aon_write(w1, RG_DPLL_A5, a5.data);
	w1_aon_write(w1, RG_DPLL_A6, a6.data);
}

static void w1_bbpll_start(struct w1_dev *w1)
{
	RG_DPLL_A2_FIELD_T a2;
	RG_DPLL_A3_FIELD_T a3;
	RG_DPLL_A4_FIELD_T a4;
	RG_DPLL_A5_FIELD_T a5;

	a4.data = w1_aon_read(w1, RG_DPLL_A4);
	a4.b.rg_wifi_bb_bt_dac_clk_div = 0x1;
	a4.b.rg_wifi_bb_bt_adc_div = 0x5;
	w1_aon_write(w1, RG_DPLL_A4, a4.data);
	udelay(50);
	a4.b.rg_wifi_bb_bt_dac_clk_div = 0x3;
	w1_aon_write(w1, RG_DPLL_A4, a4.data);
	udelay(10);

	a3.data = w1_aon_read(w1, RG_DPLL_A3);
	a3.b.rg_wifi_bb_pll_bias_en = 1;
	w1_aon_write(w1, RG_DPLL_A3, a3.data);
	udelay(50);
	a3.b.rg_wifi_bb_pll_rst = 0;
	w1_aon_write(w1, RG_DPLL_A3, a3.data);
	udelay(80);

	a2.data = w1_aon_read(w1, RG_DPLL_A2);
	a2.b.rg_wifi_bb_pll_reve |= BIT(6);
	a2.b.rg_wifi_bb_pll_reve |= BIT(4);
	w1_aon_write(w1, RG_DPLL_A2, a2.data);
	udelay(10);

	a5.data = w1_aon_read(w1, RG_DPLL_A5);
	if (a5.b.ro_wifi_bb_pll_done != 1)
		pr_warn("aml_w1: BB PLL did not lock\n");
}

static void w1_cpu_clk_switch(struct w1_dev *w1, unsigned int clk_cfg)
{
	w1->hif->hif_ops.hi_write_word(RG_INTF_CPU_CLK, clk_cfg);
}

static void w1_cfg_firmware(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;

	hif->hw_config.txpagenum = DEFAULT_TXPAGENUM;
	hif->hw_config.rxpagenum = DEFAULT_RXPAGENUM;
	hif->hw_config.bcn_page_num = DEFAULT_BCN_NUM;
	hif->hw_config.flags = 0;

	hif->hif_ops.hi_write_sram((unsigned char *)&hif->hw_config,
				   (unsigned char *)(SYS_TYPE)HW_CONFIG_ADDR,
				   sizeof(HW_CONFIG));
}

static void w1_change_sram_concurrent_mode(struct w1_dev *w1)
{
#ifdef SRAM_CONCURRENT
	unsigned int reg = w1->hif->hif_ops.hi_read_word(RG_INTF_RTC_CLK_CTRL);

#if (SRAM_16KMODE == 0)
	reg &= ~BIT(31);
#else
	reg |= BIT(31);
#endif
	w1->hif->hif_ops.hi_write_word(RG_INTF_RTC_CLK_CTRL, reg);
#endif
}

static void w1_sdio_write_sram_chunks(struct w1_dev *w1, const u8 *buf,
				      size_t len, u32 addr)
{
	struct hw_interface *hif = w1->hif;

	while (len) {
		size_t chunk = min_t(size_t, len, SRAM_MAX_LEN);

		hif->hif_ops.hi_write_sram((unsigned char *)buf,
					   (unsigned char *)(SYS_TYPE)addr,
					   chunk);
		buf += chunk;
		addr += chunk;
		len -= chunk;
	}
}

static void w1_sdio_write_iccm_ram(struct w1_dev *w1, const u8 *buf,
				   size_t len)
{
	struct hw_interface *hif = w1->hif;
	u32 offset = ICCM_ROM_LEN;
	u32 offset_base = 0;

	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_ICCM_AHB_BASE);
	while (len) {
		size_t chunk = min_t(size_t, len, SRAM_MAX_LEN);

		if ((offset + chunk) >= MAX_OFFSET) {
			offset_base += offset;
			hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC,
						    MAC_ICCM_AHB_BASE + offset_base);
			offset = 0;
		}
		hif->hif_ops.hi_write_sram((unsigned char *)buf,
					   (unsigned char *)(SYS_TYPE)offset,
					   chunk);
		buf += chunk;
		offset += chunk;
		len -= chunk;
	}
}

static int w1_download_firmware(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	const struct firmware *fw = NULL;
	u8 *zero_buf = NULL;
	RG_PMU_A22_FIELD_T pmu_a22;
	RG_DPLL_A5_FIELD_T dpll_a5;
	unsigned int regdata;
	unsigned int to_sdio = ~0U;
	int ret;

	ret = request_firmware(&fw, W1_WIFI_FW_NAME, w1->dev);
	if (ret) {
		pr_err("aml_w1: request_firmware(%s) failed: %d\n",
		       W1_WIFI_FW_NAME, ret);
		return ret;
	}
	if (fw->size != W1_WIFI_FW_SIZE) {
		pr_err("aml_w1: invalid %s size %zu (expected %zu)\n",
		       W1_WIFI_FW_NAME, (size_t)fw->size,
		       (size_t)W1_WIFI_FW_SIZE);
		ret = -EINVAL;
		goto out;
	}
	zero_buf = kzalloc(SRAM_LEN, GFP_KERNEL);
	if (!zero_buf) {
		ret = -ENOMEM;
		goto out;
	}

	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_REG_BASE);
	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_ICCM_AHB_BASE);
	hif->hif_ops.hi_write_reg32(RG_SCFG_REG_FUNC, MAC_REG_BASE);
	hif->hif_ops.hi_write_reg32(RG_SCFG_EEPROM_FUNC, MAC_REG_BASE);
	hif->hif_ops.hi_write_word(RG_WIFI_RST_CTRL, to_sdio);

	dpll_a5.data = w1_aon_read(w1, RG_DPLL_A5);
	if (dpll_a5.b.ro_wifi_bb_pll_done != 1) {
		w1_bbpll_init(w1);
		w1_bbpll_start(w1);
	} else {
		pr_debug("aml_w1: BB PLL already locked\n");
	}

	/* SRAM concurrent mode is required for W1 MAC/test-bus sharing. */
	w1_change_sram_concurrent_mode(w1);
	w1_sdio_write_iccm_ram(w1, fw->data + ICCM_ROM_LEN,
			       ALIGN(ICCM_RAM_LEN, 4));
	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_DCCM_AHB_BASE);
	w1_sdio_write_sram_chunks(w1, fw->data + ICCM_ALL_LEN, DCCM_LEN, 0);

	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_REG_BASE);
	w1_sdio_write_sram_chunks(w1, zero_buf, SRAM_LEN, MAC_SRAM_BASE);

	w1_cfg_firmware(w1);

	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC, MAC_REG_BASE);
	regdata = hif->hif_ops.hi_read_reg32(RG_SCFG_REG_FUNC);
	pr_debug("aml_w1: RG_SCFG_REG_FUNC=0x%x\n", regdata);

	w1_cpu_clk_switch(w1, 0x4f770033);
	/* MAC clock 160 MHz */
	hif->hif_ops.hi_write_word(RG_INTF_MAC_CLK, 0x00030001);

	hif->hif_ops.hi_write_word(CMD_DOWN_FIFO_FDH_ADDR, 0);
	hif->hif_ops.hi_write_word(CMD_DOWN_FIFO_FDT_ADDR, 0);
	hif->hif_ops.hi_write_word(RG_WIFI_IF_RXPAGE_BUF_RDPTR, 0);
	hif->hif_ops.hi_write_word(RG_WIFI_IF_MAC_TXTABLE_RD_ID, 0);

	/* start RISC-V CPU */
	regdata = hif->hif_ops.hi_read_word(RG_WIFI_CPU_CTRL);
	regdata |= 0x10000;
	hif->hif_ops.hi_write_word(RG_WIFI_CPU_CTRL, regdata);

	pmu_a22.data = hif->hif_ops.bt_hi_read_word(RG_PMU_A22);
	pmu_a22.b.rg_dev_reset_sw = 0;
	hif->hif_ops.bt_hi_write_word(RG_PMU_A22, pmu_a22.data);

	pr_debug("aml_w1: firmware %s downloaded\n", W1_WIFI_FW_NAME);
	ret = 0;
out:
	kfree(zero_buf);
	release_firmware(fw);
	return ret;
}

static unsigned int w1_get_device_id(struct w1_dev *w1)
{
	return w1->hif->hif_ops.hi_read_word(PRODUCT_AMLOGIC_ADDR);
}

static unsigned int w1_get_vendor_id(struct w1_dev *w1)
{
	return w1->hif->hif_ops.hi_read_word(VENDOR_AMLOGIC_ADDR);
}

static int w1_wait_device_id(struct w1_dev *w1)
{
	int delay_ms = 0;
	unsigned int id = 0;

	while (id != PRODUCT_AMLOGIC && delay_ms < HI_FI_SYNC_DELAY_MS) {
		id = w1_get_device_id(w1);
		msleep(HI_FI_SYNC_DELAY_MS_STEP);
		delay_ms += HI_FI_SYNC_DELAY_MS_STEP;
	}
	if (id != PRODUCT_AMLOGIC) {
		pr_err("aml_w1: unexpected device id 0x%x\n", id);
		return -ENODEV;
	}
	return 0;
}

static void w1_host_init(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	struct _FIFO_SHARE_CTRL *fifo = &hif->CmdDownFifo;
	Irq_Time irq_time = {
		.MaxTimerOut = 200,
		.MinInterval = 1,
	};
	unsigned int reg_tmp;
	int rfmode = HOST_VERSION;

	fifo->FDH = 0;
	fifo->FDT = 0;
	fifo->FDN = hif->hif_ops.hi_read_word(CMD_DOWN_FIFO_FDN_ADDR);
	fifo->FDB = hif->hif_ops.hi_read_word(CMD_DOWN_FIFO_FDB_ADDR);
	fifo->FCB = CMD_DOWN_FIFO_CTRL_ADDR;
	fifo->FDL = APP_CMD_PERFIFO_LEN;

	memset(&hif->HiStatus, 0, sizeof(hif->HiStatus));

	hif->hif_ops.hi_write_sram((unsigned char *)&rfmode,
				   (unsigned char *)(SYS_TYPE)HOST_VERSION_ADDR,
				   sizeof(rfmode));
	hif->hif_ops.hi_write_sram((unsigned char *)&irq_time,
				   (unsigned char *)(SYS_TYPE)FW_IRQ_TIME_ADDR,
				   sizeof(irq_time));

	{
		int delay_ms = 0;
		unsigned int vid = 0;

		while (vid != VENDOR_AMLOGIC &&
		       delay_ms < HI_FI_SYNC_DELAY_MS) {
			vid = w1_get_vendor_id(w1);
			msleep(HI_FI_SYNC_DELAY_MS_STEP);
			delay_ms += HI_FI_SYNC_DELAY_MS_STEP;
		}
	}

	hif->hif_ops.hi_read_sram((unsigned char *)&hif->hw_config,
				  (unsigned char *)(SYS_TYPE)HW_CONFIG_ADDR,
				  sizeof(HW_CONFIG));

	w1->tx_page_free = hif->hw_config.txpagenum;
	w1->tx_page_offset = 0;
	w1->tx_done_counter = 0;
	w1->tx_page_done_counter = 0;
	w1->rx_host_offset = 0;
	w1->fw_event_counter = 0;
	w1->fw_ps_status = HAL_FW_IN_ACTIVE;

	/* set Rx SRAM buffer start address for func6 */
	hif->hif_ops.hi_write_reg32(RG_SCFG_SRAM_FUNC6,
				    hif->hw_config.rxframeaddress);

	reg_tmp = hif->hif_ops.hi_read_word(RG_SDIO_IF_MISC_CTRL);
	reg_tmp |= BIT(8);
#if (SDIO_UPDATE_HOST_WRPTR == 0)
	reg_tmp |= BIT(9);
#endif
#if RTL_WRAPPER_AROUND_ADDR
	reg_tmp |= BIT(16);
#endif
	reg_tmp |= BIT(23) | BIT(24);
	hif->hif_ops.hi_write_word(RG_SDIO_IF_MISC_CTRL, reg_tmp);

	reg_tmp = hif->hif_ops.hi_read_word(RG_SDIO_IF_MISC_CTRL2);
#if SDIO_UPDATE_HOST_RDPTR
	reg_tmp |= BIT(6);
#endif
	hif->hif_ops.hi_write_word(RG_SDIO_IF_MISC_CTRL2, reg_tmp);

	/* Match legacy hal_host_init(): unmask all FW-to-host interrupts. */
	hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_MASK, 0xffffffff);
}

static void w1_fifo_circle_add_one(unsigned int *idx, unsigned int size)
{
	*idx += 1;
	if (*idx >= size)
		*idx = 0;
}

static bool w1_down_fifo_full(struct _FIFO_SHARE_CTRL *fifo)
{
	unsigned int fdh = fifo->FDH;

	w1_fifo_circle_add_one(&fdh, fifo->FDN);
	return fdh == fifo->FDT;
}

int w1_send_cmd(struct w1_dev *w1, void *cmd, size_t len)
{
	struct hw_interface *hif = w1->hif;
	struct _FIFO_SHARE_CTRL *fifo = &hif->CmdDownFifo;
	unsigned int loop = 0;

	if (READ_ONCE(w1->powering_off))
		return -ENODEV;
	if (READ_ONCE(w1->suspended))
		return -EBUSY;
	if (!w1_sdio_ops()->wifi_sdio_access())
		return -EIO;
	if (!fifo->FDN || len > fifo->FDL)
		return -EINVAL;

	mutex_lock(&w1->io_lock);
	for (;;) {
		fifo->FDT = hif->hif_ops.hi_read_word(fifo->FCB + 12);
		if (!w1_down_fifo_full(fifo)) {
			unsigned int addr = fifo->FDB + fifo->FDH * fifo->FDL;

			hif->hif_ops.hi_write_sram(cmd,
						   (unsigned char *)(SYS_TYPE)addr,
						   len);
			w1_fifo_circle_add_one(&fifo->FDH, fifo->FDN);
			hif->hif_ops.hi_write_sram((unsigned char *)&fifo->FDH,
						   (unsigned char *)(SYS_TYPE)(fifo->FCB + 8),
						   sizeof(fifo->FDH));
			break;
		}
		if (loop++ > 10000) {
			WRITE_ONCE(w1->cmd_timeout, true);
			mutex_unlock(&w1->io_lock);
			return -ETIMEDOUT;
		}
		usleep_range(20, 40);
	}
	mutex_unlock(&w1->io_lock);
	return 0;
}

int w1_send_cmd_sync(struct w1_dev *w1, void *cmd, size_t len)
{
	struct hw_interface *hif = w1->hif;
	struct _FIFO_SHARE_CTRL *fifo = &hif->CmdDownFifo;
	u8 cmd_id = ((u8 *)cmd)[0];
	unsigned int loop = 0;
	int ret;

	ret = w1_send_cmd(w1, cmd, len);
	if (ret)
		return ret;

	mutex_lock(&w1->io_lock);
	for (;;) {
		fifo->FDT = hif->hif_ops.hi_read_word(fifo->FCB + 12);
		if (fifo->FDH == fifo->FDT) {
			if (fifo->FDT == 0)
				fifo->FDT = fifo->FDN;
			fifo->FDT--;
			hif->hif_ops.hi_read_sram(cmd,
						  (unsigned char *)(SYS_TYPE)(fifo->FDB + fifo->FDT * fifo->FDL),
						  len);
			w1_fifo_circle_add_one(&fifo->FDT, fifo->FDN);
			mutex_unlock(&w1->io_lock);
			return ((u8 *)cmd)[0] == cmd_id ? 0 : -EIO;
		}
		if (loop++ > 10000) {
			WRITE_ONCE(w1->cmd_timeout, true);
			mutex_unlock(&w1->io_lock);
			return -ETIMEDOUT;
		}
		usleep_range(20, 40);
	}
}

static void w1_fill_rx_fifo(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;

	if (!w1->rx_buf) {
		w1->rx_buf = w1_sdio_ops()->mem_prealloc(11,
						 W1_RX_FIFO_SIZE + W1_RX_FIFO_EXTRA);
		w1->rx_buf_size = W1_RX_FIFO_SIZE + W1_RX_FIFO_EXTRA;
		if (w1->rx_buf) {
			w1->rx_buf_prealloc = true;
		} else {
			w1->rx_buf = kmalloc(w1->rx_buf_size,
					     GFP_KERNEL | __GFP_RETRY_MAYFAIL);
			w1->rx_buf_prealloc = false;
		}
	}
	if (!w1->rx_buf)
		return;

	hif->rx_fifo.FDB = w1->rx_buf;
	hif->rx_fifo.FDN = W1_RX_FIFO_SIZE;
	hif->rx_fifo.FDH = 0;
	hif->rx_fifo.FDT = 0;
}

int w1_irq_setup(struct w1_dev *w1)
{
	struct hw_interface *hif = w1->hif;
	unsigned int reg;
	int irq;
	int ret;

	irq = w1_sdio_ops()->irq_num();
	if (irq <= 0) {
		pr_err("aml_w1: invalid wifi irq %d\n", irq);
		return -ENODEV;
	}

	ret = request_threaded_irq(irq, w1_irq_primary, w1_irq_thread,
				   IRQF_TRIGGER_LOW | IRQF_SHARED | IRQF_ONESHOT,
				   "aml_w1_wifi", w1);
	if (ret) {
		pr_err("aml_w1: request_threaded_irq(%d) failed: %d\n", irq, ret);
		return ret;
	}

	w1->irq = irq;
	w1->irq_registered = true;

	/* Route interrupt to GPIO line (same as legacy aml_sdio_irq_path()). */
	reg = hif->hif_ops.hi_read8_func0(SDIO_CCCR_IEN);
	hif->hif_ops.hi_write8_func0(SDIO_CCCR_IEN, reg & ~0x3);
	hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_CLR, SDIO_FW2HOST_EN);

	w1_sdio_ops()->set_irq_enable(true);
	return 0;
}

void w1_irq_teardown(struct w1_dev *w1)
{
	if (!w1->irq_registered)
		return;

	w1_sdio_ops()->set_irq_enable(false);
	free_irq(w1->irq, w1);
	w1->irq_registered = false;
}

static int w1_sdio_pm_suspend(struct device *dev)
{
	struct w1_dev *w1 = w1_global;

	if (!w1 || !w1->hif)
		return 0;
	if (w1->hif->hif_ops.hif_suspend)
		return w1->hif->hif_ops.hif_suspend(1);
	return 0;
}

static int w1_sdio_pm_resume(struct device *dev)
{
	struct w1_dev *w1 = w1_global;

	if (!w1 || !w1->hif)
		return 0;
	if (w1->hif->hif_ops.hif_suspend)
		return w1->hif->hif_ops.hif_suspend(0);
	return 0;
}

int w1_hw_probe(struct w1_dev *w1, struct device *dev)
{
	struct hw_interface *hif;
	bool wake_pin;
	int ret;
	int i;

	const struct w1_sdio_bus_ops *bus = w1_sdio_ops();

	w1->dev = dev;
	w1_global = w1;
	w1_hal_init();

	if (!bus) {
		pr_err("aml_w1: aml_sdio bus ops unavailable\n");
		return -ENODEV;
	}
	if (!bus->driver_loaded()) {
		bus->init_sdio();
		msleep(200);
	}
	for (i = 0; i < 30; i++) {
		if (bus->get_func(SDIO_FUNC1) &&
		    bus->get_func(SDIO_FUNC2) &&
		    bus->get_func(SDIO_FUNC7))
			break;
		msleep(100);
	}
	if (i >= 30)
		return -ENODEV;

	if (!w1->dev)
		w1->dev = &bus->get_func(SDIO_FUNC1)->dev;

	hif = kzalloc(sizeof(*hif), GFP_KERNEL);
	if (!hif)
		return -ENOMEM;
	bus->copy_hif_ops(&hif->hif_ops, sizeof(hif->hif_ops));
	w1->hif = hif;

	mutex_init(&w1->io_lock);
	mutex_init(&w1->chan_lock);
	spin_lock_init(&w1->tx_slot_lock);

	bus->set_in_insmod(true);
	bus->set_probe_done(false);
	bus->set_driver_bit(AML_W1_WIFI_POWER_ON,
			    WIFI_POWER_CHANGE_SHIFT);

	w1_sdio_calibration(w1);
	w1_pmu_power_on(w1, false);
	wake_pin = w1_wake_pin_get(w1);

	ret = w1_download_firmware(w1);
	if (ret)
		goto err_release;

	if (w1_wait_device_id(w1)) {
		ret = -ENODEV;
		goto err_release;
	}

	w1_host_init(w1);
	w1_set_mac_control_default(w1);
	w1_fill_rx_fifo(w1);
	if (!w1->rx_buf) {
		ret = -ENOMEM;
		goto err_release;
	}

	w1_rx_init(w1);

	hal_tx_desc_init();

	ret = w1_tx_init(w1);
	if (ret)
		goto err_release;

	/* RF calibration / firmware configuration commands are sent after
	 * host init and before the first data frame. */
	w1_rf_init(w1);
	w1_set_coexist_en(w1, 1);
	w1_wake_pin_restore(w1, wake_pin);

	/* Wake callback used by aml_sdio.ko for every shared SDIO access. */
	bus->set_wake_cb(w1_wake_fw_req);
	bus->set_suspend_resume_cb(w1_sdio_pm_suspend, w1_sdio_pm_resume);
	bus->set_probe_done(true);
	bus->set_in_insmod(false);

	pr_info("aml_w1: W1 WiFi hardware ready (fw ver 0x%x)\n",
		hif->hif_ops.hi_read_word(FIRMWARE_VERSION_ADDR));
	return 0;

err_release:
	bus->set_driver_bit(AML_W1_WIFI_POWER_OFF,
			    WIFI_POWER_CHANGE_SHIFT);
	bus->set_in_insmod(false);
err_free:
	kfree(hif);
	w1->hif = NULL;
	if (w1_global == w1)
		w1_global = NULL;
	return ret;
}

void w1_hw_remove(struct w1_dev *w1)
{
	const struct w1_sdio_bus_ops *bus = w1_sdio_ops();

	if (w1_global == w1)
		w1_global = NULL;
	w1->device_started = false;
	w1_irq_teardown(w1);
	w1_tx_deinit(w1);
	w1_rx_flush(w1);
	w1_rx_deinit(w1);

	if (w1->rx_buf && !w1->rx_buf_prealloc)
		kvfree(w1->rx_buf);
	w1->rx_buf = NULL;

	if (w1->ps_enabled)
		w1_set_power_save(w1, false);
	if (w1->suspended) {
		w1->suspended = false;
		w1_set_suspend(w1, false, 0, 0);
	}

	/* The next load must not find the old firmware running: it does not
	 * always start the new one, and the SDIO bus is then lost.
	 */
	w1_pmu_power_off(w1);

	if (bus) {
		bus->clear_wake_cb(w1_wake_fw_req);
		bus->set_suspend_resume_cb(NULL, NULL);
		bus->set_probe_done(false);
		bus->set_driver_bit(AML_W1_WIFI_POWER_OFF,
				    WIFI_POWER_CHANGE_SHIFT);
	}

	kfree(w1->hif);
	w1->hif = NULL;
}

/* Open the host interrupt again, in case one was only missed */
void w1_reopen_irq(struct w1_dev *w1)
{
	w1->hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_CLR, SDIO_FW2HOST_EN);
}

/* Same sequence as w1_hw_probe(), on a chip that stopped answering */
int w1_restart_chip(struct w1_dev *w1)
{
	const struct w1_sdio_bus_ops *bus = w1_sdio_ops();
	bool wake_pin = false;
	int try, ret = -EIO;

	for (try = 1; try <= 3; try++) {
		w1->fw_ps_status = HAL_FW_IN_ACTIVE;
		w1->ps_enabled = false;
		w1->suspended = false;
		bus->set_in_insmod(true);
		bus->set_probe_done(false);

		w1_sdio_calibration(w1);
		w1_pmu_power_off(w1);
		w1_pmu_power_on(w1, true);
		wake_pin |= w1_wake_pin_get(w1);
		ret = w1_download_firmware(w1);
		if (!ret)
			ret = w1_wait_device_id(w1);
		if (!ret) {
			w1_host_init(w1);
			w1_set_mac_control_default(w1);
			w1_fill_rx_fifo(w1);
			w1_rx_flush(w1);
			WRITE_ONCE(w1->cmd_timeout, false);
			w1_rf_init(w1);
			w1_set_coexist_en(w1, 1);
			w1_wake_pin_restore(w1, wake_pin);
			if (READ_ONCE(w1->cmd_timeout))
				ret = -ETIMEDOUT;
		}
		bus->set_probe_done(true);
		bus->set_in_insmod(false);
		pr_warn("aml_w1: chip restart, try %d: %d\n", try, ret);
		if (!ret)
			return 0;
		/* longer than the cached PMU check of aml_sdio */
		msleep(600);
	}
	return ret;
}

int w1_hw_start(struct w1_dev *w1)
{
	unsigned int status;
	int ret;

	/* Clear stale interrupt state before enabling RX/TX. */
	status = w1->hif->hif_ops.hi_read_word(RG_WIFI_IF_HOST_IRQ_ST);
	if (status)
		w1->hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_CLR,
					       SDIO_FW2HOST_EN);

	w1->hif->hif_ops.hi_write_word(RG_WIFI_IF_FW2HST_CLR, SDIO_FW2HOST_EN);
	w1->device_started = true;

	ret = w1_irq_setup(w1);
	if (ret) {
		w1->device_started = false;
		return ret;
	}
	return 0;
}

void w1_hw_stop(struct w1_dev *w1)
{
	w1->device_started = false;
	w1_irq_teardown(w1);
}

unsigned char w1_wake_fw_req(void)
{
	struct w1_dev *w1 = w1_global;
	struct hw_interface *hif;
	unsigned int loop = 0;
	int wake_flag = 0;

	if (!w1 || !w1->hif)
		return 1;
	hif = w1->hif;

	if (w1->fw_ps_status == HAL_FW_IN_ACTIVE)
		return 1;
	if (READ_ONCE(w1->suspended))
		return 0;

	while (loop++ < 1000) {
		unsigned char fw_st;
		unsigned char host_req;
		unsigned char fw_ps;
		unsigned char fw_sleep;
		unsigned char host_sleep;

		fw_st = hif->hif_ops.hi_bottom_read8(SDIO_FUNC1,
						     RG_SDIO_PMU_STATUS);
		host_req = hif->hif_ops.hi_bottom_read8(SDIO_FUNC1,
							RG_SDIO_PMU_HOST_REQ);
		fw_ps = fw_st & 0xF;
		fw_sleep = (fw_st & FW_SLEEP) ? 1 : 0;
		host_sleep = (host_req & HOST_SLEEP_REQ) ? 1 : 0;

		if (fw_ps != PMU_ACT_MODE) {
			if (wake_flag == 0) {
				wake_flag = 1;
				msleep(10);
				continue;
			}
			if (fw_ps == PMU_SLEEP_MODE && wake_flag == 1) {
				unsigned char tmp;

				wake_flag = 2;
				tmp = hif->hif_ops.hi_bottom_read8(
					SDIO_FUNC1, RG_SDIO_PMU_WAKE);
				hif->hif_ops.hi_bottom_write8(
					SDIO_FUNC1, RG_SDIO_PMU_WAKE, tmp & ~BIT(0));
				hif->hif_ops.hi_bottom_write8(
					SDIO_FUNC1, RG_SDIO_PMU_WAKE, BIT(0));
				udelay(20);
			}
		}

		if (host_sleep) {
			host_req &= ~HOST_SLEEP_REQ;
			hif->hif_ops.hi_bottom_write8(
				SDIO_FUNC1, RG_SDIO_PMU_HOST_REQ, host_req);
		}

		if (fw_ps == PMU_ACT_MODE && !fw_sleep && !host_sleep) {
			if (wake_flag == 2) {
				unsigned char tmp;

				tmp = hif->hif_ops.hi_bottom_read8(
					SDIO_FUNC1, RG_SDIO_PMU_WAKE);
				hif->hif_ops.hi_bottom_write8(
					SDIO_FUNC1, RG_SDIO_PMU_WAKE, tmp & ~BIT(0));
			}
			w1->fw_ps_status = HAL_FW_IN_AWAKE;
			return 1;
		}
		udelay(200);
	}

	pr_debug("aml_w1: firmware wake timeout\n");
	return 0;
}
