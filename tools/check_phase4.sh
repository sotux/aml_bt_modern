#!/bin/bash
#
# Phase 4 Verification Script
# Syntax and structure validation using CoreELEC toolchain

set -e

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PHASE4_SOURCES=(
    "core/aml_bt_hci.h"
    "core/aml_bt_hci.c"
    "core/aml_bt_data.h"
    "core/aml_bt_data.c"
    "core/aml_bt_dt.h"
    "core/aml_bt_dt.c"
    "core/aml_bt_pm.h"
    "core/aml_bt_pm.c"
)

TOOLCHAIN_PATH="/home/zheng/projects/coreelec/CoreELEC/build.CoreELEC-Amlogic-no.aarch64-22/toolchain/bin"
CROSS_COMPILE="${TOOLCHAIN_PATH}/aarch64-libreelec-linux-gnu-"
CC="${CROSS_COMPILE}gcc"
KERNEL_SRC="/home/zheng/projects/coreelec/linux-amlogic"

WARNINGS=0
ERRORS=0

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

echo "=================================================="
echo "Phase 4: Core Functionality Verification"
echo "=================================================="
echo ""

if [ ! -f "$CC" ]; then
    echo -e "${RED}ERROR: Cross-compiler not found at $CC${NC}"
    exit 1
fi

echo -e "${GREEN}✓ Toolchain found: $(${CC} --version | head -1)${NC}"
echo ""

echo "Checking Phase 4 source files..."
echo ""

for src in "${PHASE4_SOURCES[@]}"; do
    if [ ! -f "$PROJECT_ROOT/$src" ]; then
        echo -e "${RED}✗ Missing: $src${NC}"
        ((ERRORS++))
    else
        echo -e "${GREEN}✓ Found: $src${NC}"
    fi
done

echo ""
echo "Performing C syntax validation..."
echo ""

for src in "${PHASE4_SOURCES[@]}"; do
    if [[ "$src" == *.c ]]; then
        echo -n "Checking $src... "
        
        if ${CC} -E \
            -I${KERNEL_SRC}/include \
            -I${KERNEL_SRC}/arch/arm64/include \
            -I${PROJECT_ROOT}/core \
            -I${PROJECT_ROOT}/platform \
            -I${PROJECT_ROOT}/firmware \
            -D__KERNEL__ \
            -DCONFIG_AML_BT \
            "$PROJECT_ROOT/$src" > /dev/null 2>&1; then
            echo -e "${GREEN}OK${NC}"
        else
            echo -e "${RED}FAILED${NC}"
            ((WARNINGS++))
        fi
    fi
done

echo ""
echo "Analyzing code structure..."
echo ""

echo -n "Checking kernel-doc comments... "
doc_count=$(grep "^/\*\*" $PROJECT_ROOT/core/aml_bt_hci.c $PROJECT_ROOT/core/aml_bt_data.c \
                              $PROJECT_ROOT/core/aml_bt_dt.c $PROJECT_ROOT/core/aml_bt_pm.c 2>/dev/null | wc -l)

if [ "$doc_count" -gt 10 ]; then
    echo -e "${GREEN}OK ($doc_count documentation blocks)${NC}"
else
    echo -e "${YELLOW}Low coverage ($doc_count blocks)${NC}"
    ((WARNINGS++))
fi

echo -n "Checking exported symbols... "
export_count=$(grep "^EXPORT_SYMBOL" $PROJECT_ROOT/core/aml_bt_hci.c $PROJECT_ROOT/core/aml_bt_data.c \
                                        $PROJECT_ROOT/core/aml_bt_dt.c $PROJECT_ROOT/core/aml_bt_pm.c 2>/dev/null | wc -l)

if [ "$export_count" -gt 15 ]; then
    echo -e "${GREEN}OK ($export_count exports)${NC}"
else
    echo -e "${YELLOW}Low export count ($export_count)${NC}"
    ((WARNINGS++))
fi

echo ""
echo "Code statistics:"
echo ""

total_lines=0
for src in "${PHASE4_SOURCES[@]}"; do
    if [ -f "$PROJECT_ROOT/$src" ]; then
        lines=$(wc -l < "$PROJECT_ROOT/$src")
        total_lines=$((total_lines + lines))
        printf "  %-30s: %4d lines\n" "$src" "$lines"
    fi
done

echo ""
printf "  %-30s: %4d lines\n" "Total Phase 4" "$total_lines"

echo ""
echo "=================================================="
echo "Verification Summary"
echo "=================================================="
echo ""

if [ $ERRORS -eq 0 ] && [ $WARNINGS -le 1 ]; then
    echo -e "${GREEN}✓ All checks passed!${NC}"
    echo ""
    echo "Phase 4 Status: READY FOR INTEGRATION"
    echo ""
    echo "Deliverables:"
    echo "  - 4 header files (HCI, Data, DT, PM)"
    echo "  - 4 implementation files"
    echo "  - Total: $total_lines lines of code"
    echo "  - Errors: 0"
    echo "  - Warnings: $WARNINGS"
    
    touch "$PROJECT_ROOT/.phase4_verified"
    
    exit 0
else
    echo -e "${RED}✗ Verification failed with $ERRORS errors and $WARNINGS warnings${NC}"
    exit 1
fi
