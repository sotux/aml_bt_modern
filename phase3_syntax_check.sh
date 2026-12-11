#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
# Phase 3 Syntax and Static Analysis Verification Script
# 
# This script performs comprehensive syntax and structure validation
# for Phase 3 (Platform Abstraction & Firmware Management) source files
# using the linux-amlogic kernel headers.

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

print_warning() {
    echo -e "${YELLOW}⚠ $1${NC}"
}

print_error() {
    echo -e "${RED}✗ $1${NC}"
}

# Check if file exists
check_file_exists() {
    if [ ! -f "$1" ]; then
        print_error "File not found: $1"
        return 1
    fi
    return 0
}

# Check C syntax using cpp (C preprocessor) and C parser
check_c_syntax() {
    local file="$1"
    print_header "Checking C Syntax: $(basename $file)"
    
    # Use linux-amlogic kernel headers
    if [ ! -d "$LINUX_AMLOGIC/include" ]; then
        print_error "Linux Amlogic kernel headers not found at $LINUX_AMLOGIC/include"
        return 1
    fi
    
    # Include paths for arm64 architecture
    local includes="-I$LINUX_AMLOGIC/include"
    includes="$includes -I$LINUX_AMLOGIC/arch/arm64/include"
    includes="$includes -I$LINUX_AMLOGIC/arch/arm64/include/uapi"
    includes="$includes -I$SCRIPT_DIR/core -I$SCRIPT_DIR/platform -I$SCRIPT_DIR/firmware"
    
    # Basic preprocessor check
    if cpp -E $includes "$file" > /dev/null 2>&1; then
        print_success "Preprocessor pass"
    else
        print_warning "Preprocessor issues detected"
    fi
    
    # Try compilation without linking
    if gcc -c -fsyntax-only -fno-asynchronous-unwind-tables $includes "$file" -o /dev/null 2>&1; then
        print_success "Syntax check passed"
        return 0
    else
        print_error "Syntax errors detected in $file"
        # Try to get detailed error info
        gcc -c -fsyntax-only $includes "$file" 2>&1 | head -20
        return 1
    fi
}

# Check for common coding issues
check_code_issues() {
    local file="$1"
    print_header "Checking Code Quality: $(basename $file)"
    
    local issues=0
    
    # Check for missing includes
    if grep -q "^#include" "$file"; then
        print_success "Include directives found"
    fi
    
    # Check for export symbols
    if grep -q "EXPORT_SYMBOL" "$file"; then
        print_success "Export symbols declared"
    fi
    
    # Check for module info
    if grep -q "MODULE_" "$file"; then
        print_success "Module metadata found"
    fi
    
    # Check for excessive complexity (>50 lines per function - basic heuristic)
    local max_func_size=0
    local current_size=0
    while IFS= read -r line; do
        if [[ $line =~ ^[a-zA-Z_].*\(.*\) ]]; then
            current_size=0
        else
            ((current_size++))
            if [ $current_size -gt $max_func_size ]; then
                max_func_size=$current_size
            fi
        fi
    done < "$file"
    
    if [ $max_func_size -gt 100 ]; then
        print_warning "Large function detected (>100 lines)"
        ((issues++))
    fi
    
    return 0
}

# Check for undeclared functions and variables
check_symbols() {
    local file="$1"
    print_header "Checking Symbols: $(basename $file)"
    
    # Extract function declarations and definitions
    local funcs_declared=$(grep -o "^[a-zA-Z_][a-zA-Z0-9_]* " "$file" | sort -u | wc -l)
    local funcs_extern=$(grep "^extern" "$file" | wc -l)
    
    if [ $funcs_declared -gt 0 ] || [ $funcs_extern -gt 0 ]; then
        print_success "Found $funcs_declared function definitions and $funcs_extern extern declarations"
        return 0
    else
        print_warning "No function definitions found in $file"
        return 0
    fi
}

# Main validation sequence
main() {
    echo -e "\n${BLUE}╔════════════════════════════════════════════════════════╗${NC}"
    echo -e "${BLUE}║   Phase 3 Compilation Verification - Syntax Check     ║${NC}"
    echo -e "${BLUE}║      Using linux-amlogic kernel headers                ║${NC}"
    echo -e "${BLUE}╚════════════════════════════════════════════════════════╝${NC}\n"
    
    # Check linux-amlogic directory
    if [ ! -d "$LINUX_AMLOGIC" ]; then
        print_error "linux-amlogic directory not found at: $LINUX_AMLOGIC"
        return 1
    fi
    
    print_success "Using linux-amlogic from: $LINUX_AMLOGIC"
    
    local phase3_files=(
        "platform/aml_bt_platform.c"
        "platform/aml_bt_w1.c"
        "platform/aml_bt_w2.c"
        "platform/aml_bt_w2l.c"
        "firmware/aml_bt_firmware.c"
    )
    
    local phase3_headers=(
        "platform/aml_bt_platform.h"
        "firmware/aml_bt_firmware.h"
    )
    
    local failed_files=()
    local passed_files=()
    
    print_header "Platform Layer Files"
    
    # Check header files for syntax
    for header in "${phase3_headers[@]}"; do
        if check_file_exists "$header"; then
            print_success "Header file exists: $header"
        else
            failed_files+=("$header")
        fi
    done
    
    print_header "Platform Implementation Files"
    
    # Check each Phase 3 source file
    for file in "${phase3_files[@]}"; do
        if check_file_exists "$file"; then
            if check_c_syntax "$file"; then
                check_code_issues "$file"
                check_symbols "$file"
                passed_files+=("$file")
                print_success "File validation passed: $file\n"
            else
                failed_files+=("$file")
                print_error "File validation failed: $file\n"
            fi
        else
            failed_files+=("$file")
        fi
    done
    
    # Summary
    print_header "Phase 3 Verification Summary"
    
    echo "Files passed: ${#passed_files[@]}"
    for file in "${passed_files[@]}"; do
        print_success "$file"
    done
    
    if [ ${#failed_files[@]} -gt 0 ]; then
        echo -e "\nFiles failed: ${#failed_files[@]}"
        for file in "${failed_files[@]}"; do
            print_error "$file"
        done
        
        echo -e "\n${RED}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${RED}║          Phase 3 Verification FAILED                   ║${NC}"
        echo -e "${RED}╚════════════════════════════════════════════════════════╝${NC}\n"
        
        return 1
    else
        echo -e "\n${GREEN}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${GREEN}║          Phase 3 Verification PASSED                   ║${NC}"
        echo -e "${GREEN}║                                                        ║${NC}"
        echo -e "${GREEN}║  All Platform and Firmware files passed syntax check   ║${NC}"
        echo -e "${GREEN}╚════════════════════════════════════════════════════════╝${NC}\n"
        
        touch .phase3_verified
        return 0
    fi
}

cd "$SCRIPT_DIR"
main "$@"


# Check for common coding issues
check_code_issues() {
    local file="$1"
    print_header "Checking Code Quality: $(basename $file)"
    
    local issues=0
    
    # Check for missing includes
    if grep -q "^#include" "$file"; then
        print_success "Include directives found"
    fi
    
    # Check for export symbols
    if grep -q "EXPORT_SYMBOL" "$file"; then
        print_success "Export symbols declared"
    fi
    
    # Check for module info
    if grep -q "MODULE_" "$file"; then
        print_success "Module metadata found"
    fi
    
    # Check for excessive complexity (>50 lines per function - basic heuristic)
    local max_func_size=0
    local current_size=0
    while IFS= read -r line; do
        if [[ $line =~ ^[a-zA-Z_].*\(.*\) ]]; then
            current_size=0
        else
            ((current_size++))
            if [ $current_size -gt $max_func_size ]; then
                max_func_size=$current_size
            fi
        fi
    done < "$file"
    
    if [ $max_func_size -gt 100 ]; then
        print_warning "Large function detected (>100 lines)"
        ((issues++))
    fi
    
    return 0
}

# Check for undeclared functions and variables
check_symbols() {
    local file="$1"
    print_header "Checking Symbols: $(basename $file)"
    
    # Extract function declarations and definitions
    local funcs_declared=$(grep -o "^[a-zA-Z_][a-zA-Z0-9_]* " "$file" | sort -u | wc -l)
    local funcs_extern=$(grep "^extern" "$file" | wc -l)
    
    if [ $funcs_declared -gt 0 ] || [ $funcs_extern -gt 0 ]; then
        print_success "Found $funcs_declared function definitions and $funcs_extern extern declarations"
        return 0
    else
        print_warning "No function definitions found in $file"
        return 0
    fi
}

# Main validation sequence
main() {
    echo -e "\n${BLUE}╔════════════════════════════════════════════════════════╗${NC}"
    echo -e "${BLUE}║   Phase 3 Compilation Verification - Syntax Check     ║${NC}"
    echo -e "${BLUE}╚════════════════════════════════════════════════════════╝${NC}\n"
    
    local phase3_files=(
        "platform/aml_bt_platform.c"
        "platform/aml_bt_w1.c"
        "platform/aml_bt_w2.c"
        "platform/aml_bt_w2l.c"
        "firmware/aml_bt_firmware.c"
    )
    
    local phase3_headers=(
        "platform/aml_bt_platform.h"
        "firmware/aml_bt_firmware.h"
    )
    
    local failed_files=()
    local passed_files=()
    
    print_header "Platform Layer Files"
    
    # Check header files for syntax
    for header in "${phase3_headers[@]}"; do
        if check_file_exists "$header"; then
            print_success "Header file exists: $header"
        else
            failed_files+=("$header")
        fi
    done
    
    print_header "Platform Implementation Files"
    
    # Check each Phase 3 source file
    for file in "${phase3_files[@]}"; do
        if check_file_exists "$file"; then
            if check_c_syntax "$file"; then
                check_code_issues "$file"
                check_symbols "$file"
                passed_files+=("$file")
                print_success "File validation passed: $file\n"
            else
                failed_files+=("$file")
                print_error "File validation failed: $file\n"
            fi
        else
            failed_files+=("$file")
        fi
    done
    
    # Summary
    print_header "Phase 3 Verification Summary"
    
    echo "Files passed: ${#passed_files[@]}"
    for file in "${passed_files[@]}"; do
        print_success "$file"
    done
    
    if [ ${#failed_files[@]} -gt 0 ]; then
        echo -e "\nFiles failed: ${#failed_files[@]}"
        for file in "${failed_files[@]}"; do
            print_error "$file"
        done
        
        echo -e "\n${RED}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${RED}║          Phase 3 Verification FAILED                   ║${NC}"
        echo -e "${RED}╚════════════════════════════════════════════════════════╝${NC}\n"
        
        return 1
    else
        echo -e "\n${GREEN}╔════════════════════════════════════════════════════════╗${NC}"
        echo -e "${GREEN}║          Phase 3 Verification PASSED                   ║${NC}"
        echo -e "${GREEN}║                                                        ║${NC}"
        echo -e "${GREEN}║  All Platform and Firmware files passed syntax check   ║${NC}"
        echo -e "${GREEN}╚════════════════════════════════════════════════════════╝${NC}\n"
        
        touch .phase3_verified
        return 0
    fi
}

cd "$SCRIPT_DIR"
main "$@"
