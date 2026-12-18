/*
 * Amlogic Bluetooth Firmware Helpers
 *
 * Amlogic W1/W1U/W2/W2L firmware images use a bare little-endian header:
 *   - W1/W2/W2L: 8 bytes  [iccm_total, dccm_size]
 *   - W1U:       12 bytes [iccm_total, add_size, dccm_size]
 * followed by ROM, ICCM, optional ADD patch and DCCM images.
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <linux/module.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/slab.h>

#include "../core/aml_bt.h"
#include "aml_bt_firmware.h"

#define AML_BT_W1U_ROM_START_CODE	0x0cc0006fU
#define AML_BT_W1_ROM_SIZE		(256 * 1024)
#define AML_BT_W2L_ROM_SIZE		(384 * 1024)

const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type)
{
	switch (type) {
	case AML_BT_PLATFORM_W1:
		return "aml/w1_bt_fw_uart.bin";
	case AML_BT_PLATFORM_W1U:
		return "aml/w1u_bt_fw_uart.bin";
	case AML_BT_PLATFORM_W2:
		return "aml/w2_bt_fw_uart.bin";
	case AML_BT_PLATFORM_W2L:
		return "aml/w2l_bt_15p4_fw_uart.bin";
	default:
		return NULL;
	}
}
EXPORT_SYMBOL_GPL(aml_bt_get_firmware_name);

static u32 aml_bt_fw_le32(const u8 *p)
{
	return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
}

int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data,
			   size_t size)
{
	u32 iccm_total, dccm_size, add_size = 0, hdr_size = 8;
	u32 rom_size;
	u64 total;

	if (!dev || !fw_data || size < 8)
		return -EINVAL;

	if (dev->platform == AML_BT_W1U) {
		if (size < 12)
			return -EINVAL;
		iccm_total = aml_bt_fw_le32(fw_data);
		add_size = aml_bt_fw_le32(fw_data + 4);
		dccm_size = aml_bt_fw_le32(fw_data + 8);
		if (dccm_size == AML_BT_W1U_ROM_START_CODE) {
			dccm_size = add_size;
			add_size = 0;
		} else {
			hdr_size = 12;
		}
	} else {
		iccm_total = aml_bt_fw_le32(fw_data);
		dccm_size = aml_bt_fw_le32(fw_data + 4);
	}

	if (dev->platform == AML_BT_W2L)
		rom_size = AML_BT_W2L_ROM_SIZE;
	else
		rom_size = AML_BT_W1_ROM_SIZE;

	if (iccm_total < rom_size ||
	    iccm_total > rom_size + 1024 * 1024 ||
	    dccm_size > 1024 * 1024 ||
	    add_size > 256 * 1024)
		return -EINVAL;

	total = (u64)hdr_size + iccm_total + add_size + dccm_size;
	if (total > size)
		return -EINVAL;

	aml_bt_info(dev,
		    "Firmware image valid: hdr=%u iccm_total=%#x add=%#x dccm=%#x size=%zu\n",
		    hdr_size, iccm_total, add_size, dccm_size, size);
	return 0;
}
EXPORT_SYMBOL_GPL(aml_bt_verify_firmware);

int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name)
{
	const struct firmware *fw;
	int ret;

	if (!dev || !name)
		return -EINVAL;

	ret = request_firmware(&fw, name, dev->dev);
	if (ret) {
		aml_bt_err(dev, "request_firmware(%s) failed: %d\n", name, ret);
		return ret;
	}

	ret = aml_bt_verify_firmware(dev, fw->data, fw->size);
	if (!ret)
		aml_bt_info(dev, "Firmware %s verified (%zu bytes)\n",
			    name, fw->size);

	release_firmware(fw);
	return ret;
}
EXPORT_SYMBOL_GPL(aml_bt_load_firmware_image);

MODULE_AUTHOR("AML Bluetooth Team");
MODULE_DESCRIPTION("Amlogic Bluetooth Firmware Helper");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0.0");
