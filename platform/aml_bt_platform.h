#ifndef __AML_BT_PLATFORM_H__
#define __AML_BT_PLATFORM_H__

#include <linux/types.h>
#include <linux/platform_device.h>
#include <linux/io.h>

/**
 * enum aml_bt_platform_type - Amlogic Bluetooth platform type
 * @AML_BT_PLATFORM_W1: W1 platform (legacy, SDIO sideband)
 * @AML_BT_PLATFORM_W2: W2 platform (mainstream)
 * @AML_BT_PLATFORM_W2L: W2L platform (15.4 USB capable)
 * @AML_BT_PLATFORM_W1U: W1U platform (12-byte firmware header)
 */
enum aml_bt_platform_type {
    AML_BT_PLATFORM_W1 = 1,
    AML_BT_PLATFORM_W2 = 2,
    AML_BT_PLATFORM_W2L = 3,
    AML_BT_PLATFORM_W1U = 4,
};

/**
 * struct aml_bt_platform_config - Platform-specific configuration
 * @type: Platform type (W1/W1U/W2/W2L)
 * @reg_base: Unused (kept as NULL; transport owns register access)
 * @reg_phys: Physical MMIO address reported by device tree, for diagnostics
 * @irq: Interrupt number reported by device tree
 * @features: Platform feature bitmap from device tree
 * @fw_version: Expected firmware version
 */
struct aml_bt_platform_config {
    enum aml_bt_platform_type type;
    void __iomem *reg_base;
    phys_addr_t reg_phys;
    unsigned int irq;
    u32 features;
    u32 fw_version;
};

/**
 * Platform helper functions
 */
int aml_bt_platform_get_config(struct platform_device *pdev,
                               struct aml_bt_platform_config *cfg);
int aml_bt_platform_detect_type(struct platform_device *pdev);
const char *aml_bt_platform_name(enum aml_bt_platform_type type);

#endif /* __AML_BT_PLATFORM_H__ */
