#ifndef __AML_BT_FIRMWARE_H__
#define __AML_BT_FIRMWARE_H__

#include <linux/types.h>
#include "../platform/aml_bt_platform.h"

/**
 * struct aml_bt_firmware_header - Amlogic Bluetooth firmware header
 * @magic: Magic number (0xAML_BT01)
 * @version: Firmware version (major.minor.patch)
 * @total_size: Total firmware size in bytes
 * @segment_count: Number of segments to load
 * @checksum_type: Type of checksum (1=CRC32, 2=SHA256)
 * @reserved: Reserved for future use
 * @checksum: Checksum value (32 bytes for SHA256 or 4 bytes for CRC32 padded)
 */
struct aml_bt_firmware_header {
    u32 magic;
    u32 version;
    u32 total_size;
    u32 segment_count;
    u8 checksum_type;
    u8 reserved[3];
    u8 checksum[32];
} __packed;

#define AML_BT_FW_MAGIC           0x414D4C01  /* "AML\x01" */
#define AML_BT_FW_VERSION(maj, min, patch) \
    ((maj << 16) | (min << 8) | (patch))

/**
 * struct aml_bt_fw_segment - Firmware segment descriptor
 * @load_addr: Address to load segment into
 * @size: Segment size in bytes
 * @crc32: CRC32 checksum of segment data
 * @reserved: Reserved for future use
 */
struct aml_bt_fw_segment {
    u32 load_addr;
    u32 size;
    u32 crc32;
    u32 reserved;
} __packed;

/**
 * struct aml_bt_firmware_version - Firmware version information
 * @major: Major version number
 * @minor: Minor version number
 * @patch: Patch version number
 * @platform: Platform string (e.g., "W2", "W2L", "W1")
 * @date: Release date (YYYYMMDD)
 * @flags: Firmware flags
 */
struct aml_bt_firmware_version {
    u8 major;
    u8 minor;
    u8 patch;
    char platform[16];
    u32 date;
    u32 flags;
};

/* Firmware flags */
#define AML_BT_FW_FLAG_COMPRESSED    (1 << 0)
#define AML_BT_FW_FLAG_ENCRYPTED     (1 << 1)
#define AML_BT_FW_FLAG_HW_ACCEL      (1 << 2)

/* Checksum types */
#define AML_BT_FW_CHECKSUM_CRC32     1
#define AML_BT_FW_CHECKSUM_SHA256    2

/**
 * Firmware file locations
 */
#define AML_BT_FW_PATH_W1   "amlogic/aml_bt_w1.bin"
#define AML_BT_FW_PATH_W2   "amlogic/aml_bt_w2.bin"
#define AML_BT_FW_PATH_W2L  "amlogic/aml_bt_w2l.bin"

/**
 * Firmware operations
 */
struct aml_bt_dev; /* Forward declaration */

int aml_bt_load_firmware_image(struct aml_bt_dev *dev, const char *name);
int aml_bt_verify_firmware(struct aml_bt_dev *dev, const u8 *fw_data, size_t size);
const char *aml_bt_get_firmware_name(enum aml_bt_platform_type type);

#endif /* __AML_BT_FIRMWARE_H__ */
