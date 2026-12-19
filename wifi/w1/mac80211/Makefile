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
CUR_DIR := $(KERNEL_SRC)/$(M)
else
CUR_DIR := $(M)
endif

ifneq ($(KERNELRELEASE),)

obj-m += aml_w1_mac80211.o
aml_w1_mac80211-objs := w1_mac80211.o w1_sdio.o w1_hal.o w1_tx.o w1_rx.o w1_txdesc.o w1_keys.o

ccflags-y += -I$(src) -I$(src)/../vmac -I$(src)/../common
ccflags-y += -D$(SYSTEM_TYPE)
ccflags-y += -DHAL_FPGA_VER -DPROJECT_W1 -DSDIO_BUILD_IN -DCONFIG_SDIO_IF -DFPGA
ccflags-y += -DWITH_RF -DRF_T9026 -DUSE_T902X_RF -DFW_RF_CALIBRATION
ccflags-y += -DSRAM_CONCURRENT -DCONFIG_CONCURRENT_MODE -DCONFIG_MAC_SUPPORT
ccflags-y += -DCONFIG_AML_USE_STATIC_BUF -DCONFIG_AML_CFG80211 -DCONFIG_P2P
ccflags-y += -DCONFIG_WFD -DCONFIG_WAPI -DAML_WPA3 -DDYNAMIC_BW
ccflags-y += -DINTER_BEACON -DCTS_VERIFIER_GAS -DCONFIG_GXL -DCONFIG_HAS_WAKELOCK
ccflags-y += -DUSE_GPIO_IRQ=1 -DUSE_SDIO_IRQ=0
ccflags-y += -Wno-enum-conversion -Wno-strict-prototypes
ccflags-y += -Wno-implicit-function-declaration -Wno-int-conversion
ccflags-y += -Wno-misleading-indentation -Wno-unused-but-set-variable
ccflags-y += -Wno-extra-tokens -Wno-unused-label -Wno-macro-redefined
ccflags-y += -Wno-unused-function -Wno-unused-variable -Wno-format

else

default modules:
	$(MAKE) -C $(KERNEL_SRC) M=$(M) ARCH=$(ARCH) $(if $(CROSS_COMPILE),CROSS_COMPILE=$(CROSS_COMPILE)) modules

clean:
	rm -rf *.o *~ core .depend .*.cmd *.ko *.mod.c *.order *.symvers
	rm -f ../vmac/print_version.c

endif
