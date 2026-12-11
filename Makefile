# SPDX-License-Identifier: GPL-2.0+
# Amlogic Bluetooth Modern Driver - Build Configuration

KERNEL_SRC ?= $(shell cd ../linux-amlogic 2>/dev/null && pwd || echo "/lib/modules/$(shell uname -r)/build")
KERNEL_BUILD ?= $(KERNEL_SRC)
ARCH ?= arm64
CROSS_COMPILE ?=

M := $(shell pwd)
PWD := $(shell pwd)

# Module targets
MODULE_NAME := aml_bt_core
MODULES := $(MODULE_NAME).ko

# Source files
CORE_SRCS := core/aml_bt_core.c
TRANSPORT_SRCS := transport/usb/aml_bt_usb.c transport/sdio/aml_bt_sdio.c
PLATFORM_SRCS := platform/aml_bt_platform.c platform/aml_bt_w1.c platform/aml_bt_w2.c platform/aml_bt_w2l.c
FIRMWARE_SRCS := firmware/aml_bt_firmware.c

# All source files for dependency tracking
ALL_SRCS := $(CORE_SRCS) $(TRANSPORT_SRCS) $(PLATFORM_SRCS) $(FIRMWARE_SRCS)
ALL_HEADERS := $(shell find core platform firmware -name "*.h" 2>/dev/null)

# Phase 3 sources for syntax check
PHASE3_SRCS := $(PLATFORM_SRCS) $(FIRMWARE_SRCS)
PHASE3_HEADERS := platform/aml_bt_platform.h firmware/aml_bt_firmware.h

# Default target
.PHONY: all
all: modules

# Build modules
.PHONY: modules
modules:
	@$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) \
	         -C $(KERNEL_SRC) M=$(M) modules

# Install modules
.PHONY: modules_install
modules_install:
	@$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) \
	         -C $(KERNEL_SRC) M=$(M) modules_install

# Clean build artifacts
.PHONY: clean
clean:
	@$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) \
	         -C $(KERNEL_SRC) M=$(M) clean
	@rm -f Module.symvers modules.order

# Check kernel headers
.PHONY: check_kernel
check_kernel:
	@if [ ! -f "$(KERNEL_SRC)/include/net/bluetooth/hci_core.h" ]; then \
		echo "ERROR: Kernel headers not found at $(KERNEL_SRC)"; \
		exit 1; \
	fi
	@echo "Kernel source: $(KERNEL_SRC)"
	@echo "Architecture: $(ARCH)"

# Display build configuration
.PHONY: config
config: check_kernel
	@echo "Build Configuration:"
	@echo "  Kernel: $(KERNEL_SRC)"
	@echo "  Arch: $(ARCH)"
	@echo "  Cross-compile: $(CROSS_COMPILE)"
	@echo "  PWD: $(PWD)"

# Help target
.PHONY: help
help:
	@echo "AML Bluetooth Modern Driver - Build System"
	@echo ""
	@echo "Targets:"
	@echo "  make all              - Build all modules (default)"
	@echo "  make modules          - Build kernel modules"
	@echo "  make modules_install  - Install modules to system"
	@echo "  make clean            - Clean build artifacts"
	@echo "  make config           - Show build configuration"
	@echo "  make check_kernel     - Verify kernel headers"
	@echo "  make check-phase3     - Verify Phase 3 (platform & firmware) syntax"
	@echo "  make build-phase3     - Compile Phase 3 object files"
	@echo ""
	@echo "Variables:"
	@echo "  KERNEL_SRC=path       - Path to kernel source (default: /lib/modules/\$(uname -r)/build)"
	@echo "  ARCH=arch             - Target architecture (default: arm64)"
	@echo "  CROSS_COMPILE=prefix  - Cross compiler prefix"
	@echo ""
	@echo "Examples:"
	@echo "  make                  # Build with default kernel"
	@echo "  make KERNEL_SRC=/path/to/kernel-5.15  # Specific kernel"
	@echo "  make ARCH=arm CROSS_COMPILE=arm-linux-"  # Cross-compile"

# Phase 3 Validation
.PHONY: check-phase3
check-phase3:
	@echo "=== Phase 3 Compilation Verification ==="
	@./check_phase3.sh

.PHONY: tags
tags:
	@find . -name "*.c" -o -name "*.h" | xargs ctags
	@find . -name "*.c" -o -name "*.h" | xargs cscope -b -i /dev/stdin

.PHONY: tags_clean
tags_clean:
	@rm -f tags cscope.out cscope.in.out cscope.po.out

.PHONY: license
license:
	@grep -r "SPDX-License-Identifier" . --include="*.c" --include="*.h" | wc -l
	@echo "Files with SPDX headers found above"

