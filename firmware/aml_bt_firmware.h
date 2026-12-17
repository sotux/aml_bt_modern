#ifndef __AML_BT_FIRMWARE_H__
#define __AML_BT_FIRMWARE_H__

#include <linux/types.h>
#include "../platform/aml_bt_platform.h"

/*
 * Real Amlogic firmware files use a bare little-endian header:
 *   W1/W2/W2L: u32 iccm_total; u32 dccm_size;
 *   W1U:       u32 iccm_total; u32 add_size; u32 dccm_size;
 * The header is followed by ROM, ICCM, optional ADD patch and DCCM.
 * `iccm_total` includes the ROM size (0x40000, or 0x60000 on W2L).
 */
#define AML_BT_FW_MAGIC_NONE		0

struct aml_bt_dev;

int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name);
int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data,
			   size_t size);
const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type);

#endif /* __AML_BT_FIRMWARE_H__ */
