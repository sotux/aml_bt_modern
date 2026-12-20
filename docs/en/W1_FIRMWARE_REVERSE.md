# W1 Bluetooth Firmware Reverse Engineering (`w1_bt_fw_uart.bin`)

This document records the static reverse engineering results for the W1 UART Bluetooth firmware [w1_bt_fw_uart.bin](../../firmware/w1_bt_fw_uart.bin), focusing on the image layout, boot flow, HCI command dispatch, UART/HCI data path, and firmware-side clues related to the A2DP completion stall issue.

> Note: The W1 firmware has no symbol table, string table, or public chip manual; the conclusions below come from cross-verification of disassembly and data tables. Items marked "inferred" require further confirmation from hardware/vendor documentation.

## 1. Firmware Basic Information

| Item | Value |
|------|-------|
| File | `firmware/w1_bt_fw_uart.bin` |
| Size | 393224 bytes (`0x60008`) |
| MD5 | `ddc9c33b46dc2e322ce7fd6eb60c4d4e` |
| SHA256 | `21ceb1b31077621f6998cf27dbbc48187b356b542608c5abe78df00558c29c1d` |
| Architecture | RISC-V 32-bit little-endian, RV32IMC style (with compressed instructions) |
| Private CSRs | Uses custom CSRs such as `1987`, `775`, `2028`, `1988` |

The firmware is not an ELF file, but a raw image of "8-byte header + ICCM + DCCM".

### 1.1 Image Header and Layout

The header contains two little-endian `u32` values:

- `header[0] = 0x50000`: total ICCM size (327680 bytes)
- `header[1] = 0x10000`: DCCM size (65536 bytes)

File layout and runtime address mapping:

| File offset | Size | Content | CPU runtime address | Downloaded by driver |
|-------------|------|---------|---------------------|----------------------|
| `0x000000` | `0x8` | Image header | - | Parsed |
| `0x000008` | `0x40000` | ICCM first part (ROM code/data) | `0x100000`–`0x13ffff` | No (ROM already in chip) |
| `0x040008` | `0x10000` | ICCM second part (RAM code) | `0x140000`–`0x14ffff` | Yes, TCI address `0x40000` |
| `0x050008` | `0x10000` | DCCM | Data alias `0x800000`–`0x80ffff`; execution alias `0xd00000`–`0xd0ffff` | Yes, TCI address `0xd00000` |

This explains the following in the modern driver:

```c
#define ICCM_RAM_BASE  0x000000
#define DCCM_RAM_BASE  0xd00000
#define W1_ICCM_ROM_SIZE (256 * 1024)
/* Only download the 0x10000 bytes starting at ICCM_RAM_BASE + rom_size */
```

It also explains why the same DCCM memory has two address views in the disassembly:

- Code fetch/function pointers: `0xd0xxxx`
- Code access to data/global variables: `0x80xxxx`

In addition, the port-mapped region (MMIO) addresses are distributed across areas such as `0xa0xxxx`, `0xa3xxxx`, `0xa7xxxx`, `0xafx xxx`, and `0xf0xxxx`.

## 2. Boot Flow and Main Loop

### 2.1 Reset and Early Initialization

- Reset entry: at `0x100000` there is `j 0x1000cc`.
- `0x1000cc` startup code:
  - Clears general-purpose registers;
  - Computes `gp = 0x801f6c`;
  - Sets stack top `sp = 0x810000` (top of the DCCM data area);
  - Sets exception/interrupt-related CSRs:
    - `mtvec = 0x100180` (trap entry, saves context then calls `0x101e04`);
    - CSR `1987 = 0x1001fc`;
    - CSR `775 = 0x100000`;
    - CSR `2028 = 0x100274`;
  - Sets CSR `2028` bit0, then calls `0x12fa10`.

The startup function calls the initialization flow at `0x12fa14` via pointer table entry `0x141440` (value `0x12fa14`), and finally enters the main loop via `0x14144c = 0x142ea6`. The main loop at `0x142ea6` repeatedly calls `0x140150 = 0x14cc50`.

### 2.2 Scheduler / Main Processing Loop

`0x14cc50` is one of the firmware's main scheduling paths:

- Operates on global state structure `0x80a7a4`;
- Maintains counter `0x80a7a4 + 0x94`;
- When the counter exceeds about `0x523a`, resets the counter and writes debug port `0xa50c00` when the debug channel is available;
- Calls multiple module function pointers.

Around `0x140000`–`0x142000` and near `0x141000` there are many function pointer tables; the firmware organizes subsystems (HCI, UART, RF, baseband, power management, etc.) using "module table + function pointers".

## 3. HCI Command Handling Structure

### 3.1 Command Packet Conventions

From multiple command dispatch functions, the firmware-internal command buffer format can be confirmed:

- `a1`: full 16-bit HCI opcode (`OGF << 10 | OCF`)
- `a0` points to the command buffer:
  - `a0[0..1]`: opcode
  - `a0[2]`: parameter length (plen)
  - `a0[3..]`: parameters

Typical validation flow:

1. Extract `OCF = opcode & 0x3ff`;
2. Check the OCF range;
3. Compare `a0[2]` against the "expected parameter length table" in DCCM;
4. Look up the jump table and call the specific handler function;
5. On parameter length mismatch, usually return `0x12` (Invalid HCI Command Parameters).

### 3.2 Located Command Dispatchers

| OGF | Command category | Dispatch function | Expected plen table | Jump table/handler |
|-----|------------------|-------------------|---------------------|--------------------|
| `0x02` | Link Policy | `0x104574` | `0x800044 + OCF` | `0x13f0d0`, index `OCF - 1` (OCF 1..17) |
| `0x06` | Testing | `0x103a56` | `0x800f80 + OCF` | Direct comparison against 0x1801..0x1804 |
| `0x08` | LE Controller | `0x105572` | `0x8000e8 + OCF` | `0x13f358`, index `opcode - 0x2001` (OCF 1..0x4e) |

The complete dispatch entries for OGF 0x01/0x03/0x04/0x3f have not all been located yet; they may be in other ROM code regions, DCCM patch code, or entered through upper-layer generic dispatchers.

### 3.3 Link Policy and Switch Role (`0x080b`)

The most relevant command to A2DP/link role in OGF 0x02 is `Switch Role (0x080b)`:

- The generic dispatch function `0x104574` has special preprocessing for `opcode == 0x080b`:
  - Copies the 6-byte BD_ADDR from command parameters `a0[3..8]`;
  - Uses `0x140020 = 0x11197a` for connection lookup/preprocessing;
  - Validates plen: `table[0x800044 + 0x0b] == 7`;
  - Jump table index `OCF - 1 = 10` enters `0x10486e`.
- `0x10486e` Switch Role handler logic:
  - Returns `0x02` (Unknown Connection Identifier) if the connection is not found;
  - Reads global state `0x80a4a8`; if bit1 is set, returns `0x0c` (Command Disallowed);
  - Calls function pointer `0x140d7c` with the connection object and role byte `a0[9]` as parameters;
  - When the return value is 0, generates the `0x080b` completion path; otherwise returns the corresponding error code.

Conclusions:

- The firmware does implement Switch Role, and has a "busy/disabled" gate (`0x80a4a8 & 2`), in which the host receives Command Disallowed.
- The new driver retrying the role switch after encryption is reasonable; however, it needs to allow temporary rejections such as `0x0c` and retry.
- No long delay was found in the Switch Role path itself in the static code.

### 3.4 Command Complete Event Construction and Supported Command Table

Near `0x105e00`–`0x1061xx` there is HCI Command Complete event construction/dispatch logic:

- Event code is `0x0e` (Command Complete);
- Individual field assembly for common opcodes;
- Other opcodes use table `0x800138` to look up response length.

Table `0x800138` has `0x83 = 131` entries, each 4 bytes: `u16 opcode + u16 response_len` (response_len includes the status byte). Confirmed typical entries in the table:

| opcode | Command | response_len |
|--------|---------|--------------|
| `0x1001` | Read Local Version | 9 |
| `0x1002` | Read Local Supported Commands | 65 |
| `0x1003` | Read Local Supported Features | 9 |
| `0x1005` | Read Buffer Size | 8 |
| `0x1009` | Read BD_ADDR | 7 |
| `0x0c14` | Read Local Name | 249 |
| `0x0c51` | Read Extended Inquiry Response etc. | 242 |
| `0x1406` | Read AFH Channel Map | 14 |
| `0x1405` | Read RSSI | 4 |
| `0x1403` | Read Link Quality | 4 |
| `0x0c2d` | Read TX Power Level | 4 |
| `0x2002` onward | Multiple LE commands | 4, 9, 2, etc. |

This table also explains why host queries for AFH/RSSI/TX Power can get complete events; it can be used to determine "whether the controller command channel is still responsive".

### 3.5 Vendor Command `0xFC1A` and Version/Date Fields

In DCCM:

- `0x800fe0`: `0x7458`
- `0x800fe4`: `0x5226`

DCCM function `0xd0d29a` has the following logic:

- Checks that the 6-byte input parameter is all zeros;
- Reads the two 16-bit fields `0x800fe4` and `0x800fe0`;
- Sends 4 bytes of data through the `0xfc1a`-related return path.

Therefore it can be inferred that this is the Amlogic vendor version/date query path (opcode `0xfc1a`), and the return value contains the current firmware's `0x7458/0x5226` identifier. When comparing different firmware versions later, `0x800fe0/0x800fe4` can be compared directly.

## 4. UART / HCI Data Path

### 4.1 UART Register Block (`0xa30000`)

UART registers/operations confirmed in the firmware:

| Address | Observed role |
|---------|---------------|
| `0xa30128` | UART mode/config register; initialization/recovery flows write `0x80070005`, `0x80070009` |
| `0xa3012c` | Status register; DCCM TX path polls bit27 (`0x08000000`) until cleared |
| `0xa30130` | UART config/control register |
| `0xa30138` | Writes `0x15e` (350), appears in UART wake/recovery flows |
| `0xa30140` | Status register; some paths check bit29 (`0x20000000`) |
| `0xa30144` | Operated in power/wake save-restore flows (bit15, etc.) |
| `0xa30200` / `0xa30204` | Two UART TX data ports, written byte-wise by the firmware |
| `0xa30210` / `0xa30214` | Corresponding TX descriptor/control registers |

The baud rate setting function is at `0x101136`:

```text
reg = 0xa30128
clear low bits, then write divider to 0x01460248
divider = (0x16e3600 / baud) - 1     // 0x16e3600 = 24,000,000
```

That is, the divider is computed using an approximately 24 MHz clock. When `a0 == 0`, the setting is skipped.

### 4.2 Debug Log Channel (not HCI UART)

`0xa50c00` is another "debug print" channel:

- Function `0x1010a2` writes its argument to `0xa50c00` when global mode byte `0x800fe8 == 1`;
- The trap handling path `0x101e04` calls this output function;
- This channel is independent of the HCI UART (`0xa30000`); `0xa50c00` must not be treated as an HCI data port.

### 4.3 Controller -> Host ACL RX Forwarding Path (DCCM patch)

`0xd0dd74` in DCCM is the key ACL data uplink path, with the following logic:

1. Uses a 1120-byte stack frame, the first 1029 bytes of which are a zero-initialized H4 buffer (maximum ACL packet: 5-byte header + 1024-byte payload).
2. Checks global flag `0x80a598 == 1` (HCI/host interface mode); returns directly if not satisfied.
3. Reads baseband/connection status:
   - `idx = *(u32 *)0xa700fc & 7`;
   - Reads descriptor field `a4` from `0xa70058 + idx*4`;
   - Reads the length field from `0xa700bc + idx*4` and takes the low 10 bits (`& 0x3ff`);
   - The low byte of handle comes from `0x80a59c`;
   - ACL flags come from `((a4 >> 8) & 0x30)` (PB/BC bits).
4. Constructs the H4 ACL header on the stack:
   - `byte[0] = 0x02` (HCI ACL Data)
   - `byte[1] = handle low`
   - `byte[2] = (a4 >> 8) & 0x30`
   - `byte[3..4] = payload length`
5. Copies the payload from fixed buffer `0xaf6740` to `sp + 32`.
6. Sends via the UART TX engine:
   - The first chunk (up to 64 bytes) is written to `0xa30200`, and descriptor `0xa30210` is written with value `0xc000 | len`;
   - Subsequent chunks alternate between ports `0xa30200` / `0xa30204`;
   - A full 64-byte chunk uses descriptor `0x8040`;
   - The last chunk with length ≤63 uses descriptor `0xa000 | len`;
   - After each chunk write, polls `0xa3012c` bit27 until cleared, and calls `0x10748e` to perform a `200 * 16` busy-wait loop;
   - After sending completes, performs register cleanup (`0xa70000`/`0xa70010`/`0xa70014`/`0xa70050`, etc.).

Observations and analysis:

- This path sends at most 64 bytes at a time, with status polling and busy waiting between chunks; under normal A2DP throughput this should not be enough to cause a stall on the order of hundreds of milliseconds, but it will increase jitter under UART/descriptor anomalies or high load.
- The descriptor bit definitions (`0x8000` enable, `0x4000` first, `0x2000` last) are inferred from the write patterns; no hardware documentation has confirmed them yet.
- If the total length is exactly a multiple of 64, the last chunk uses `0x8040` rather than `0xa000 | len`; whether this matches hardware expectations requires measurement/vendor confirmation and cannot be asserted as a bug based solely on static analysis.
- When `0x80a598` is 0, this path does not send ACL data; that flag is maintained by mode-setting code such as `0x130d3c`.

### 4.4 Host -> Controller and Event Directions

- The firmware also contains UART status check paths (e.g. `0x102820`, `0x1036e0`, `0x14df04` checking `0xa30140` bit29) and baseband/controller data movement paths, indicating HCI command/ACL downstream is handled by another set of functions.
- Event/Command Complete construction has been located (`0x105e00`–`0x1061xx`); its final lower-level path for writing to UART has not yet been completely mapped to a single function, and may share hardware with the DCCM UART TX descriptor engine; confirmation via runtime tracing is needed.

## 5. RF / Power / Baseband Register Clues

Register blocks directly accessed by firmware boot and runtime paths include:

- `0xf03050`: RAM power-down control (corresponds to legacy driver's `RG_BT_PMU_A20` / `REG_RAM_PD_SHUTDWONW_SW`); early firmware initialization clears it;
- `0xf03060`: PMU/reset-related register;
- `0xa7000c`, `0xa70014`, `0xa70000`, `0xa70024`, `0xa700fc`, `0xa70058`, `0xa700bc`: baseband/HCI transport/link status registers;
- `0xaf6000`, `0xaf6740`, `0xafa000`, `0xaf1000`, etc.: baseband/RF/buffer control blocks;
- `0xa30000`: HCI UART;
- `0xa50c00`: debug print UART;
- Blocks such as `0xa00000`, `0xa10000`, `0xa80000` appear in multiple initialization/configuration code paths; their specific peripheral names have not been confirmed yet.

These accesses indicate that the firmware itself manages the PMU, RF, and baseband queues; register operations on the USB/SDIO/UART driver side are only for control/download, and most runtime link scheduling is performed by the firmware.

## 6. Relation to the A2DP Completion Stall Issue

Combining host-side debug logs with this static analysis:

1. **The firmware main loop is still alive during the stall**
   - In earlier gap probes, during some stalls HCI commands (RSSI/TX Power, etc.) still returned, and PMU status remained `ACT`.
   - The firmware's HCI Command Complete construction and command dispatch paths are separate from baseband ACL scheduling; if the command channel is usable while ACL completion does not return, this is more likely a baseband scheduling/waiting-for-air-ACK/queue-state issue rather than the entire firmware hanging or host UART TX blocking.

2. **Controller -> Host ACL uplink has fixed 64-byte chunking and per-chunk waiting**
   - This path is implemented in `0xd0dd74`, using dual FIFO/descriptor registers with status polling and busy waiting after each chunk.
   - This can explain "increased jitter at high throughput", but static analysis alone cannot explain completion gaps of more than 1 second; it is more likely that the baseband side is not producing new ACL data/events.

3. **Role and EDR related clues**
   - The firmware clearly implements `Switch Role`, with the `0x80a4a8 & 2` gate; the host's retry to switch to CENTRAL after encryption has firmware support.
   - Host-side tests show EDR triggers completion stalls/timeouts, while BR-only eliminates disconnects but still has occasional stalls; this suggests EDR packet type/rate negotiation as well as retransmission/scheduling under BR may both be root causes, and these two parts (baseband packet type scheduling, AFH, retransmission) have not yet been fully located in this static analysis.
   - Stability for 120 seconds after disabling WiFi, while occasional stalls remain with WiFi enabled, suggests RF/coex or shared clock/power domains may also be involved; however, no obvious WiFi/BT switching long delay was found in the firmware static code (related register accesses are numerous and need further dynamic confirmation).

4. **Currently verifiable firmware-side hypotheses**
   - When the ACL length is exactly a multiple of 64, the DCCM uplink descriptor uses `0x8040` instead of the last marker; this can be compared/tested by fixing `max_acl_mtu` or manually constructing 64/128-byte ACL packets.
   - `0x80a598` mode switching (values 0/1/2) may affect the ACL uplink path; whether its value changes midway can be confirmed at runtime.
   - The timing of baseband `0xa70058/0xa700bc` connection table state, `0xa700fc` index, and `0x80a59c` handle updates is worth focused observation; if these registers do not update during a stall, the problem is on the baseband/air side rather than UART.

## 7. Further Reverse Engineering Suggestions

1. **Compare other W1 firmware versions**
   - Focus on comparing `0x800fe0/0x800fe4` (version/date), DCCM patch region `0xd0b000`–`0xd0e154`, and UART/HCI functions to find already-fixed differences.
2. **Continue locating OGF 0x01/0x03/0x04/0x3f dispatchers and baseband scheduling**
   - Focus on finding code handling ACL packet types (BR/EDR DM/DH/2-DH/3-DH), AFH, link role, and retransmission.
3. **Runtime verification of DCCM hypotheses**
   - Under debuggable conditions, observe the states of `0xa70058/0xa700bc/0xa700fc`, `0x80a598/0x80a59c`, `0xa3012c/0xa30140`;
   - Test ACL length behavior around the 64-byte boundary;
   - Compare baseband queue state under BR-only and EDR.
4. **Be cautious with firmware binary modification**
   - Before hardware verification methods are available, directly modifying the DCCM patch chunking/descriptor logic is not recommended; W1 firmware has no download verification mechanism, and incorrect modification may make the controller unresponsive or require power cycling to recover.

## 8. Appendix: Reverse Engineering Methodology

- Disassemble separately according to ICCM/DCCM address mapping using a RISC-V disassembler (LLVM `llvm-objdump --triple=riscv32 --mattr=+m,+c` or Capstone `CS_ARCH_RISCV`);
- Recursively track branch/call targets, supplementing function entries with the `0x140000`/`0x141000` function pointer tables and jump tables (`0x13f0d0`, `0x13f358`, etc.);
- Recover MMIO access addresses through constant propagation of `lui`/`addi`/`lw`/`sw`, then cross-verify against PMU/RF register definitions in legacy driver documentation;
- Parse DCCM data tables (opcode/plen, opcode/response_len) and cross-check with kernel `include/net/bluetooth/hci.h` definitions.
