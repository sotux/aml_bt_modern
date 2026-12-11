# SPDX-License-Identifier: GPL-2.0+
#
# Amlogic Bluetooth Driver - Kbuild Configuration
# Linux 5.15+ Modern Implementation

EXTRA_CFLAGS := -I$(PWD)/core

# Core driver module
obj-m += core/aml_bt_core.o
core/aml_bt_core-objs := core/aml_bt_core.o

# Platform drivers
obj-$(CONFIG_AML_BT_USB) += transport/usb/aml_bt_usb.o
obj-$(CONFIG_AML_BT_SDIO) += transport/sdio/aml_bt_sdio.o

# Platform-specific modules
obj-$(CONFIG_AML_BT_W2) += platform/w2/aml_bt_w2.o
obj-$(CONFIG_AML_BT_W2L) += platform/w2l/aml_bt_w2l.o
obj-$(CONFIG_AML_BT_W1) += platform/w1/aml_bt_w1.o

# Compiler flags
ccflags-y += -Wall
ccflags-y += -Wextra
ccflags-y += -Wno-unused-parameter
ccflags-y += -Wno-missing-field-initializers
