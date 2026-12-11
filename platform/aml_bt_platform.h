#ifndef __AML_BT_PLATFORM_H__
#define __AML_BT_PLATFORM_H__

#include <linux/types.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

/**
 * enum aml_bt_platform_type - Amlogic Bluetooth platform type
 * @AML_BT_PLATFORM_W1: W1 platform (legacy)
 * @AML_BT_PLATFORM_W2: W2 platform (mainstream)
 * @AML_BT_PLATFORM_W2L: W2L platform (enhanced with HW acceleration)
 */
enum aml_bt_platform_type {
    AML_BT_PLATFORM_W1 = 1,
    AML_BT_PLATFORM_W2 = 2,
    AML_BT_PLATFORM_W2L = 3,
};

/**
 * struct aml_bt_platform_config - Platform-specific configuration
 * @type: Platform type (W1/W2/W2L)
 * @reg_base: Register base address (virtual)
 * @reg_phys: Register physical address
 * @irq: Interrupt number
 * @features: Supported platform features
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
 * struct aml_bt_platform_ops - Platform-specific operations
 * @probe: Platform initialization
 * @remove: Platform cleanup
 * @suspend: Power suspend handler
 * @resume: Power resume handler
 * @get_config: Get platform configuration
 * @set_power: Set power mode
 * @get_clock: Get clock frequency
 * @set_clock: Set clock frequency
 * @enable_irq: Enable interrupt
 * @disable_irq: Disable interrupt
 * @read_reg: Read platform register
 * @write_reg: Write platform register
 */
struct aml_bt_platform_ops {
    int (*probe)(struct platform_device *pdev);
    int (*remove)(struct platform_device *pdev);
    int (*suspend)(struct platform_device *pdev, pm_message_t state);
    int (*resume)(struct platform_device *pdev);
    struct aml_bt_platform_config* (*get_config)(struct platform_device *pdev);
    int (*set_power)(struct platform_device *pdev, int mode);
    u32 (*get_clock)(struct platform_device *pdev);
    int (*set_clock)(struct platform_device *pdev, u32 freq);
    void (*enable_irq)(struct platform_device *pdev);
    void (*disable_irq)(struct platform_device *pdev);
    u32 (*read_reg)(struct aml_bt_platform_config *cfg, u32 offset);
    void (*write_reg)(struct aml_bt_platform_config *cfg, u32 offset, u32 value);
};

/**
 * struct aml_bt_platform_device - Platform-specific device context
 * @pdev: Linux platform device
 * @config: Platform configuration
 * @ops: Platform operations
 * @features: Bitmap of supported features
 * @flags: Device state flags
 * @lock: Spinlock for register access
 */
struct aml_bt_platform_device {
    struct platform_device *pdev;
    struct aml_bt_platform_config config;
    struct aml_bt_platform_ops ops;
    u32 features;
    u32 flags;
    spinlock_t lock;
};

/* Platform features */
#define AML_BT_FEAT_HW_ACCEL       (1 << 0)  /* Hardware acceleration (W2L) */
#define AML_BT_FEAT_DMA            (1 << 1)  /* DMA support (W2L) */
#define AML_BT_FEAT_CACHE          (1 << 2)  /* Cache support (W2L) */
#define AML_BT_FEAT_LOW_POWER      (1 << 3)  /* Low power mode */
#define AML_BT_FEAT_IRQ_PRIORITY   (1 << 4)  /* Interrupt priority */

/* Power modes */
#define AML_BT_POWER_OFF           0
#define AML_BT_POWER_SLEEP         1
#define AML_BT_POWER_ACTIVE        2

/* Device flags */
#define AML_BT_FLAG_INITIALIZED    (1 << 0)
#define AML_BT_FLAG_SUSPENDED      (1 << 1)
#define AML_BT_FLAG_ERROR          (1 << 2)

/**
 * Platform registration functions
 */
extern int aml_bt_w2_probe(struct platform_device *pdev);
extern int aml_bt_w2_remove(struct platform_device *pdev);
extern int aml_bt_w2_suspend(struct platform_device *pdev, pm_message_t state);
extern int aml_bt_w2_resume(struct platform_device *pdev);

extern int aml_bt_w2l_probe(struct platform_device *pdev);
extern int aml_bt_w2l_remove(struct platform_device *pdev);
extern int aml_bt_w2l_suspend(struct platform_device *pdev, pm_message_t state);
extern int aml_bt_w2l_resume(struct platform_device *pdev);

extern int aml_bt_w1_probe(struct platform_device *pdev);
extern int aml_bt_w1_remove(struct platform_device *pdev);
extern int aml_bt_w1_suspend(struct platform_device *pdev, pm_message_t state);
extern int aml_bt_w1_resume(struct platform_device *pdev);

/**
 * Platform helper functions
 */
int aml_bt_platform_get_config(struct platform_device *pdev,
                               struct aml_bt_platform_config *cfg);
int aml_bt_platform_detect_type(struct platform_device *pdev);
const char *aml_bt_platform_name(enum aml_bt_platform_type type);

#endif /* __AML_BT_PLATFORM_H__ */
