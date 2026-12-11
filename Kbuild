# SPDX-License-Identifier: GPL-2.0+
#
# Amlogic Bluetooth Driver - Kbuild Configuration
# Linux 5.15+ Modern Implementation

EXTRA_CFLAGS := -I$(PWD)/core -I$(PWD)/platform -I$(PWD)/firmware

# Core driver module
obj-m += core/aml_bt_core.o
core/aml_bt_core-objs := core/aml_bt_core.o

# Transport layer
obj-m += transport/usb/aml_bt_usb.o
obj-m += transport/sdio/aml_bt_sdio.o

# Phase 3: Platform abstraction layer
obj-m += platform/aml_bt_platform.o
obj-m += platform/aml_bt_w1.o
obj-m += platform/aml_bt_w2.o
obj-m += platform/aml_bt_w2l.o

# Phase 3: Firmware management
obj-m += firmware/aml_bt_firmware.o

# Compiler flags
ccflags-y += -Wall
ccflags-y += -Wextra
ccflags-y += -Wno-unused-parameter
ccflags-y += -Wno-missing-field-initializers
