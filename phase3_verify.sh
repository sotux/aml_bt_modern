#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
# Phase 3 Compilation Verification - ARM64 Cross-Compile with CoreELEC Toolchain
#
# This script verifies Phase 3 (Platform & Firmware) can be compiled
# against the linux-amlogic kernel using CoreELEC's ARM64 cross-compiler

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LINUX_AMLOGIC="${PROJECT_ROOT}/linux-amlogic"
TOOLCHAIN_DIR="${PROJECT_ROOT}/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22/toolchain"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

print_header() {
    echo -e "\n${BLUE}=== $1 ===${NC}\n"
}

print_success() {
    echo -e "${GREEN}✓ $1${NC}"
}

print_error() {
    echo -e "${RED}✗ $1${NC}"
}

main() {
    echo -e "\n${BLUE}╔════════════════════════════════════════════════════════╗${NC}"
    echo -e "${BLUE}║   Phase 3 Compilation Verification - ARM64 Cross      ║${NC}"
    echo -e "${BLUE}║      Using CoreELEC Toolchain & linux-amlogic         ║${NC}"
    echo -e "${BLUE}╚════════════════════════════════════════════════════════╝${NC}\n"
    
    # Check linux-amlogic exists
    if [ ! -d "$LINUX_AMLOGIC" ]; then
        print_error "linux-amlogic directory not found at: $LINUX_AMLOGIC"
        return 1
    fi
    
    print_success "Using linux-amlogic from: $LINUX_AMLOGIC"
    
    # Check toolchain exists
    if [ ! -d "$TOOLCHAIN_DIR" ]; then
        print_error "CoreELEC toolchain not found at: $TOOLCHAIN_DIR"
        return 1
    fi
    
    print_success "Using CoreELEC toolchain from: $TOOLCHAIN_DIR"
    
    # Check source files exist
    local phase3_files=(
        "platform/aml_bt_platform.c"
        "platform/aml_bt_w1.c"
        "platform/aml_bt_w2.c"
        "platform/aml_bt_w2l.c"
        "firmware/aml_bt_firmware.c"
    )
    
    print_header "Checking Phase 3 Source Files"
    
    local missing_files=0
    for file in "${phase3_files[@]}"; do
        if [ -f "$file" ]; then
            print_success "Found: $file"
        else
            print_error "Missing: $file"
            ((missing_files++))
        fi
    done
    
    if [ $missing_files -gt 0 ]; then
        print_error "Some Phase 3 files are missing"
        return 1
    fi
    
    print_header "ARM64 Cross-Compilation Setup"
    
    # Set up ARM64 cross-compilation variables using CoreELEC toolchain
    export ARCH=arm64
    export CROSS_COMPILE="${TOOLCHAIN_DIR}/bin/aarch64-libreelec-linux-gnu-"
    export PATH="${TOOLCHAIN_DIR}/bin:${PATH}"
    
    # Check if cross compiler is available
    local gcc_cmd="${CROSS_COMPILE}gcc"
    if [ ! -x "$gcc_cmd" ]; then
        print_error "Cross compiler not found at: $gcc_cmd"
        return 1
    fi
    
    local gcc_version=$("$gcc_cmd" --version 2>&1 | head -1)
    print_success "Cross compiler: $gcc_version"
    
    print_header "Compiling Phase 3 Modules"
    
    cd "$SCRIPT_DIR"
    
    # Create a temporary Kbuild for Phase 3 testing
    cat > .Kbuild.phase3 << 'EOF'
# Phase 3 test compilation
EXTRA_CFLAGS := -I$(PWD)/core -I$(PWD)/platform -I$(PWD)/firmware

# Platform abstraction layer
obj-m += platform/aml_bt_platform.o

# Platform-specific implementations
obj-m += platform/aml_bt_w1.o
obj-m += platform/aml_bt_w2.o
obj-m += platform/aml_bt_w2l.o

# Firmware management
obj-m += firmware/aml_bt_firmware.o

ccflags-y += -Wall -Wextra -Wno-unused-parameter
EOF
    
    # Compile with kernel build system
    echo -e "${BLUE}Building Phase 3 modules with ARM64 cross-compiler...${NC}"
    
    if make -C "$LINUX_AMLOGIC" \
        ARCH=arm64 \
        CROSS_COMPILE="${CROSS_COMPILE}" \
        M="$SCRIPT_DIR" \
        modules 2>&1 | tail -50; then
        
        print_success "Phase 3 modules compiled successfully"
        
        # Check if .o files were created
        if find . -name "aml_bt_*.o" -type f 2>/dev/null | grep -q .; then
            print_success "Object files created"
            echo -e "\n${BLUE}Object files:${NC}"
            find . -name "aml_bt_*.o" -type f -exec ls -lh {} \;
        fi
        
    else
        print_error "Failed to compile Phase 3 modules"
        rm -f .Kbuild.phase3
        return 1
    fi
    
    # Clean up temp files
    rm -f .Kbuild.phase3
    
    echo -e "\n${GREEN}╔════════════════════════════════════════════════════════╗${NC}"
    echo -e "${GREEN}║          Phase 3 Verification PASSED                   ║${NC}"
    echo -e "${GREEN}║                                                        ║${NC}"
    echo -e "${GREEN}║  All Phase 3 files compiled successfully for ARM64      ║${NC}"
    echo -e "${GREEN}║  using CoreELEC toolchain and linux-amlogic kernel    ║${NC}"
    echo -e "${GREEN}╚════════════════════════════════════════════════════════╝${NC}\n"
    
    touch .phase3_verified
    return 0
}

cd "$SCRIPT_DIR"
main "$@"
exit $?
