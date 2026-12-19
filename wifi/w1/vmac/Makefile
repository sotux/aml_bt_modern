# SPDX-License-Identifier: GPL-2.0+
# Amlogic W1 shared SDIO/PMU bus module (used by W1 Bluetooth and W1 WiFi).

ifeq ($(ARCH),)
ARCH ?= arm64
endif
ifeq ($(ARCH),arm64)
SYSTEM_TYPE = SYSTEM64
else
SYSTEM_TYPE = SYSTEM32
endif

M ?= $(shell pwd)
ifneq ($(KERNEL_SRC),)
ifneq ($(filter /%,$(M)),)
CUR_DIR := $(M)
else
CUR_DIR := $(KERNEL_SRC)/$(M)
endif
else
CUR_DIR := $(M)
endif

ifneq ($(KERNELRELEASE),)

obj-m += aml_sdio.o
aml_sdio-objs += w1_sdio/w1_sdio.o

ccflags-y += -I$(src) -I$(src)/../common
ccflags-y += -D$(SYSTEM_TYPE)
ccflags-y += -Wno-enum-conversion -Wno-strict-prototypes
ccflags-y += -Wno-implicit-function-declaration -Wno-int-conversion
ccflags-y += -Wno-misleading-indentation -Wno-unused-but-set-variable
ccflags-y += -Wno-extra-tokens -Wno-unused-label -Wno-macro-redefined
ccflags-y += -Wno-unused-function -Wno-unused-variable -Wno-format
ccflags-y += -DCONFIG_WAPI -DPHY_TEST_FUNC -DCONFIG_CONCURRENT_MODE
ccflags-y += -DHAL_FPGA_VER -DPROJECT_W1 -DINTER_BEACON -DSRAM_CONCURRENT
ccflags-y += -DCTS_VERIFIER_GAS -DCONFIG_AML_USE_STATIC_BUF -DSDIO_BUILD_IN
ccflags-y += -DFW_RF_CALIBRATION -DAML_WPA3 -DDYNAMIC_BW
ccflags-y += -DCONFIG_GXL -DCONFIG_HAS_WAKELOCK -DUSE_GPIO_IRQ=1 -DUSE_SDIO_IRQ=0
ccflags-y += -DCONFIG_SDIO_IF -DFPGA -DWITH_RF -DRF_T9026 -DCONFIG_MAC_SUPPORT
ccflags-y += -DWIFIMAC_PATH=\"/storage/.config/wifimac.txt\" -DWIFI_CAPTURE
ccflags-y += -DUSE_T902X_RF -DCONFIG_AML_CFG80211 -DCONFIG_P2P -DCONFIG_WFD
KBUILD_CFLAGS_MODULE += -Wframe-larger-than=200000000
KBUILD_CFLAGS_MODULE += -Wlarger-than=20000000

else

default modules:
	$(MAKE) -C $(KERNEL_SRC) M=$(M) ARCH=$(ARCH) $(if $(CROSS_COMPILE),CROSS_COMPILE=$(CROSS_COMPILE)) modules

clean:
	rm -rf *.o *~ core .depend *.cmd *.ko *.mod.c *.order *.symvers
	rm -rf ./w1_sdio/*.o ./w1_sdio/.*.cmd

endif
