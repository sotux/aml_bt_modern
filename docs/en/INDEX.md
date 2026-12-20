# Documentation Index

> Last updated: 2026-12-20
> Chinese: [docs/zh_CN/INDEX.md](../zh_CN/INDEX.md)
> Note: This reorganization provides English counterparts under `docs/en/` for the Chinese documentation; early Phase 1-4 documents, session summaries and `.phase*_verified` markers have been cleaned up; the current status is defined by this index, [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md) and [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md).

## Quick Navigation

### Getting Started and Development
1. [README.md](../../README.md): project overview, module list, build and quick testing
2. [ARCHITECTURE.md](./ARCHITECTURE.md): system architecture, transport layer and hardware access model
3. [IMPLEMENTATION.md](./IMPLEMENTATION.md): implementation manual (build, modules, firmware, device tree, flows)
4. [TESTING.md](./TESTING.md): test steps and verification methods
5. [TROUBLESHOOTING.md](./TROUBLESHOOTING.md): troubleshooting, diagnostics and isolation parameters
6. [Agent.md](../../Agent.md): repository conventions and documentation maintenance entry point

### WiFi / Firmware Analysis
| Document | Content | Updated |
|------|------|---------|
| [WIFI_PORTING_STATUS.md](./WIFI_PORTING_STATUS.md) | WiFi porting status: W1 ported, W2 not ported/postponed | 2026-12-20 |
| [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md) | W1 WiFi mac80211 architecture, implementation status, verification records and remaining limitations | 2026-12-20 |
| [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md) | W1 WiFi performance optimization plan, implementation records and measured results (aligned with mt76 TXQ/batching/SDIO architecture) | 2026-12-20 |
| [SDIO_MULTIPROTOCOL_OPTIMIZATION.md](./SDIO_MULTIPROTOCOL_OPTIMIZATION.md) | W1 SDIO multi-protocol bus, concurrency lock and throughput optimization plan referencing Silicon Labs linux-sdio-driver | 2026-12-20 |
| [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) | W1 mac80211 implemented capabilities, on-device verification and hardware/OS limitations | 2026-12-19 |
| [W1_WIFI_DRIVER_ANALYSIS.md](./W1_WIFI_DRIVER_ANALYSIS.md) | Baseline analysis of the legacy W1 WiFi (vlsicomm) driver before refactoring (historical reference) | 2026-12-20 |
| [W1_FIRMWARE_REVERSE.md](./W1_FIRMWARE_REVERSE.md) | W1 Bluetooth firmware reverse engineering analysis | 2026-12-18 |

## Full Document List

### Core Documentation
| Document | Description | Updated |
|------|------|---------|
| [README.md](../../README.md) | Project overview and quick start | 2026-12-20 |
| [API.md](./API.md) | Source API reference (structures/functions/callbacks) | 2026-12-20 |
| [ARCHITECTURE.md](./ARCHITECTURE.md) | System architecture and hardware access model | 2026-12-20 |
| [IMPLEMENTATION.md](./IMPLEMENTATION.md) | Implementation manual | 2026-12-20 |
| [TESTING.md](./TESTING.md) | Testing guide | 2026-12-20 |
| [TROUBLESHOOTING.md](./TROUBLESHOOTING.md) | Troubleshooting and debug parameters | 2026-12-20 |

### Legacy Driver Reference Documentation
Compiled from the legacy source trees `aml_bt/`, `w1-aml/`, `w2-aml/` for refactoring comparison:

| Document | Description |
|------|------|
| [LEGACY_DRIVER_OVERVIEW.md](./LEGACY_DRIVER_OVERVIEW.md) | Legacy driver source structure, chip/transport matrix, module loading and character devices |
| [LEGACY_POWER_SEQUENCE.md](./LEGACY_POWER_SEQUENCE.md) | Power-on/power-off/reset/sleep-wakeup sequences and PMU/AON registers |
| [LEGACY_FIRMWARE_LOADING.md](./LEGACY_FIRMWARE_LOADING.md) | Firmware file format, RAM layout, download flow, configuration and MAC/ManfData |
| [LEGACY_TRANSPORT_USB.md](./LEGACY_TRANSPORT_USB.md) | USB transport layer: CBW protocol, SRAM FIFO, RX/TX, HCI interface |
| [LEGACY_TRANSPORT_SDIO.md](./LEGACY_TRANSPORT_SDIO.md) | SDIO transport layer: Function planning, CMD52/CMD53, address windows |
| [LEGACY_TRANSPORT_UART.md](./LEGACY_TRANSPORT_UART.md) | UART/hciattach: TCI commands, firmware download, baud rate switching, coex |
| [LEGACY_HCI_AND_PM.md](./LEGACY_HCI_AND_PM.md) | HCI data plane, RC list, power management, recovery mechanism, coexistence |
| [LEGACY_MODERN_MAPPING.md](./LEGACY_MODERN_MAPPING.md) | Mapping and difference list from legacy implementations to `aml_bt_modern` |

## Recommended Reading Paths

### Quick Overview
```
README.md
  ↓
ARCHITECTURE.md
  ↓
WIFI_PORTING_STATUS.md + W1_WIFI_MAC80211_PLAN.md
```

### Development and Debugging
```
IMPLEMENTATION.md
  ↓
API.md
  ↓
TESTING.md
  ↓
TROUBLESHOOTING.md
```

### Hardware/Firmware Details
```
LEGACY_DRIVER_OVERVIEW.md
  ↓
LEGACY_POWER_SEQUENCE.md + LEGACY_FIRMWARE_LOADING.md
  ↓
LEGACY_TRANSPORT_{USB,SDIO,UART}.md + LEGACY_HCI_AND_PM.md
  ↓
LEGACY_MODERN_MAPPING.md
```

## Documentation Update History

### 2026-12-20
- Moved Chinese documentation into `docs/zh_CN/` and added English counterparts under `docs/en/`; moved `CAPABILITY_MATRIX.md` into `docs/zh_CN/` with an English version as well; added bilingual `API.md` sync rules to `Agent.md`;
- Aligned `API.md` with the current source: added missing exported symbols (wakeup/input/rc list/wake key), DT/PM/transport callback behavior, UART module parameters, SDIO diagnostic exports, and error codes;
- Added [SDIO_MULTIPROTOCOL_OPTIMIZATION.md](./SDIO_MULTIPROTOCOL_OPTIMIZATION.md), planning W1 SDIO multi-protocol bus arbitration, batched host claims and IRQ transaction optimization with reference to Silicon Labs linux-sdio-driver;
- Implemented and documented W1 WiFi performance optimizations (TX buffer reuse, SDIO large-aggregation direct writes, A-MPDU aggregation-level status, 8-MPDU, mac80211 TXQ, RX batch submission); measured data and unimplemented items are in Section 8 of [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md);
- Added [W1_WIFI_PERFORMANCE_OPTIMIZATION.md](./W1_WIFI_PERFORMANCE_OPTIMIZATION.md), planning the priority of W1 WiFi TXQ, SDIO hot path, completion batching and RX optimization following the mt76 architecture;
- Thoroughly cleaned up outdated historical troubleshooting records, legacy `vlsicomm`/`bt_coexist`/`wifi_radio_disable` debug content, legacy image/uncommitted state notes and stale phase descriptions in README and docs;
- Aligned with the current source: lifecycle/reset/firmware, platform detection, PM behavior, module parameter defaults, W1 WiFi Stage A–I status, `firmware/w1_wifi_fw.bin`, `w1_health` diagnostics, and the `/dev/aml_thread`/`/dev/aml_zigbee` character devices and sysfs attributes;
- Explicitly marked `W1_WIFI_DRIVER_ANALYSIS.md` as a pre-refactoring historical baseline.

### 2026-12-19
- Removed outdated `PHASE2_*`, `PHASE3_*`, `PHASE4_*` documents, `ROADMAP*`, `SESSION_SUMMARY.md`, phase verification scripts, and `.phase3_verified`/`.phase4_verified` markers;
- Updated [CAPABILITY_MATRIX.md](./CAPABILITY_MATRIX.md) and [W1_WIFI_MAC80211_PLAN.md](./W1_WIFI_MAC80211_PLAN.md), adding WEP/TKIP/PMF, P2P GO, monitor, AP 5 GHz VHT80, ARP agent/PM and hardware/OS limitations;
- Rewrote the documentation index to list navigation based on the actual documents in the repository.

### 2026-12-18
- Added W1 WiFi driver status analysis, mac80211 refactoring plan, W1 firmware reverse engineering analysis, and 8 `LEGACY_*` legacy driver reference documents;
- Updated `README.md`, `ARCHITECTURE.md`, `IMPLEMENTATION.md`, `API.md`, `TROUBLESHOOTING.md`, `TESTING.md` to align with legacy driver hardware details.

### 2026-12-17
- Completed the legacy driver source comparison and `WIFI_PORTING_STATUS.md`, clarifying that W1 is ported and W2 WiFi is not ported for now.
