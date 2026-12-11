#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
# Phase 3 Compilation Verification using kernel Makefile
#
# This script verifies Phase 3 (Platform & Firmware) can be compiled
# against the linux-amlogic kernel

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LINUX_AMLOGIC="${PROJECT_ROOT}/linux-amlogic"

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
    echo -e "${BLUE}║   Phase 3 Compilation Verification                    ║${NC}"
    echo -e "${BLUE}║      Compiling against linux-amlogic kernel          ║${NC}"
    echo -e "${BLUE}╚════════════════════════════════════════════════════════╝${NC}\n"
    
    # Check linux-amlogic exists
    if [ ! -d "$LINUX_AMLOGIC" ]; then
        print_error "linux-amlogic directory not found at: $LINUX_AMLOGIC"
        return 1
    fi
    
    print_success "Using linux-amlogic from: $LINUX_AMLOGIC"
    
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
    
    print_header "Compiling Phase 3 Modules"
    
    # Create temporary build directory
    local build_dir="$SCRIPT_DIR/.phase3_build"
    mkdir -p "$build_dir"
    
    cd "$SCRIPT_DIR"
    
    # Compile each Phase 3 file
    local failed=0
    
    # Compile platform files
    for file in platform/aml_bt_platform.c platform/aml_bt_w1.c platform/aml_bt_w2.c platform/aml_bt_w2l.c; do
        echo -e "${BLUE}Compiling: $file${NC}"
        
        # Use kernel build system to compile
        if make KERNEL_SRC="$LINUX_AMLOGIC" -C "$LINUX_AMLOGIC" M="$SCRIPT_DIR" \
            -f "$SCRIPT_DIR/Makefile" "$(basename ${file%.c}.o)" 2>&1 | tail -20; then
            print_success "Compiled: $file"
        else
            print_error "Failed to compile: $file"
            ((failed++))
        fi
    done
    
    # Compile firmware file
    echo -e "${BLUE}Compiling: firmware/aml_bt_firmware.c${NC}"
    if make KERNEL_SRC="$LINUX_AMLOGIC" -C "$LINUX_AMLOGIC" M="$SCRIPT_DIR" \
        -f "$SCRIPT_DIR/Makefile" firmware 2>&1 | tail -20; then
        print_success "Compiled: firmware/aml_bt_firmware.c"
    else
        print_error "Failed to compile: firmware/aml_bt_firmware.c"
        ((failed++))
    fi
    
    # Clean up
    rm -rf "$build_dir"
    
    if [ $failed -gt 0 ]; then
        echo -e "\n${RED}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${RED}║          Phase 3 Verification FAILED                   ║${NC}"
        echo -e "${RED}╚════════════════════════════════════════════════════════╝${NC}\n"
        return 1
    else
        echo -e "\n${GREEN}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${GREEN}║          Phase 3 Verification PASSED                   ║${NC}"
        echo -e "${GREEN}║                                                        ║${NC}"
        echo -e "${GREEN}║  All Phase 3 files compiled successfully                ║${NC}"
        echo -e "${GREEN}╚════════════════════════════════════════════════════════╝${NC}\n"
        
        touch .phase3_verified
        return 0
    fi
}

cd "$SCRIPT_DIR"
main "$@"
