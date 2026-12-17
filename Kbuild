# SPDX-License-Identifier: GPL-2.0+
#
# Amlogic Bluetooth Driver - Kbuild Configuration
# Linux 5.15+ Modern Implementation

EXTRA_CFLAGS := -I$(PWD)/core -I$(PWD)/platform -I$(PWD)/firmware

# Core driver module
obj-m += core/aml_bt_core.o

# Transport layer
obj-m += transport/usb/aml_bt_usb.o
obj-m += transport/sdio/aml_bt_sdio.o
obj-m += transport/pci/aml_bt_pcie.o
obj-m += transport/uart/aml_bt_uart.o

# Firmware management
obj-m += firmware/aml_bt_firmware.o

# Phase 3: Platform abstraction layer
obj-m += platform/aml_bt_platform.o
obj-m += platform/aml_bt_w1.o
obj-m += platform/aml_bt_w2.o
obj-m += platform/aml_bt_w2l.o

# Phase 4: Core functionality and HCI command processing
obj-m += core/aml_bt_hci.o
obj-m += core/aml_bt_data.o
obj-m += core/aml_bt_dt.o
obj-m += core/aml_bt_pm.o

# Compiler flags
ccflags-y += -Wall
ccflags-y += -Wextra
ccflags-y += -Wno-unused-parameter
ccflags-y += -Wno-missing-field-initializers
