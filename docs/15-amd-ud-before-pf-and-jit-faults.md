# 15 — AMD Zen 4 `#UD`-Before-`#PF` Exception Priority & JIT Spurious `SIGILL`/`SIGSEGV` Catalog

Reproducer: `src/cpu_ud_pf_probe.c` (`./build/gcc/cpu_ud_pf_probe`).
ISA basis: `include/tailslayer/ts_x86_isa.h` (2,646 unique x86-64 forms extracted
from `scarletnx/xspe` via `scripts/gen_x86_isa_table.py`, 0 mismatches).
Hardware: **AMD Ryzen 7 7840U (Zen 4, Family 25, Model 116, Stepping 1)**,
Linux `7.3.9-hardened`.

---

## 1. Root Cause: Zen 4 Predecoder Length vs Architectural Length

Architecturally (AMD APM Vol. 2 / Intel SDM Vol. 3A), an instruction-fetch
`#PF` (trap `14`, `SIGSEGV`, `REG_ERR & 0x10`) crossing onto a non-executable
(`PROT_READ|PROT_WRITE`, NX=1) or non-present (`PROT_NONE`, P=0) page **must**
supersede `#UD` (trap `6`, `SIGILL`) and `#GP` (trap `13`, `SIGSEGV` `SI_KERNEL`).

Empirically on Zen 4, the instruction predecoder determines a hardware byte
length **`L_hw`** **before** `#UD` validation, using a shared legacy map-1 (`0F`)
length table across legacy `0F`, `VEX` map 1, `EVEX` map 1, and `EVEX` map 5
(`mmm & 3`), plus legacy AMD `XOP` (`8F /1..7`) and `SSE4a` (`0F 78`) length rules.
Whenever `L_hw != L_arch` at an `RX -> NX` or `RX -> PROT_NONE` page boundary:

- **`L_hw < L_arch` -> Spurious `SIGILL` (`#UD`) or `SI_KERNEL` (`#GP`) before `#PF`:**
  Fetch stops at `L_hw` bytes (all inside Page 1), never faults on Page 2, and
  raises `#UD` (or `#GP` at `split=15` for `>15B` encodings) instead of `#PF`.
- **`L_hw > L_arch` -> Spurious `SIGSEGV` (`#PF`) past instruction end:**
  Even when all `L_arch` bytes reside strictly inside Page 1 (`split == L_arch`),
  Zen 4 tries to fetch byte `L_arch + 1` from Page 2 and raises `#PF` (`SIGSEGV`).
- **`PROT_READ|PROT_WRITE` (NX) vs `PROT_NONE` parity:**
  **`0` differences** across all `4,449` emitted `xspe` encodings and all
  opcode-space sweeps. Fetch/predecode priority is identical for NX (`err=0x15`)
  and non-present (`err=0x14`) guard pages.

---

## 2. Pass 1: Complete `xspe` x86-64 ISA Sweep (`2,646` Forms -> `4,449` Encodings)

Every `xspe` x86-64 form was emitted in both register (`mod=11`) and memory
(`[rax+disp32]`, `mod=10`) encodings and tested at every split `1..L` across
both `PROT_READ|PROT_WRITE` (NX) and `PROT_NONE` guard pages:

| Category | Count | Details |
| --- | ---: | --- |
| **PREMATURE `#UD` (`SIGILL` before `#PF`)** | **4** | `ud1.r32.r/m32` (`0F B9 /r`, reg `2/3` & mem `2/7`), `ud01.r32.r/m32` (`0F FF /r`, reg `2/3` & mem `2/7`) |
| PREMATURE `#GP` (`SI_KERNEL` before `#PF`) | `0` | Only occurs on `>15B` encodings (see Pass 3C) |
| OVER-FETCH `#PF` (`SIGSEGV` at `split==L`) | `0` | (+1 standalone prefix pseudo-form `lock` `0xF0`) |
| Compliant `#UD` at `split == L` | `105` | Unsupported extensions on Zen 4 (`avx-vnni`, `avx-vnni-int8`, `avx-ne-convert`, `sm4`, `avx512fp16`, `movdiri`, `cet-ss`, `uintr`, `rtm`, `ptwrite`, `serialize`, `pconfig`, `msrlist`, `fred`, `lkgs`, `ud2`, `udb`, `rsm`, `clac`/`stac`) — all raised `#PF` for `1..L-1` |
| Compliant `#GP` at `split == L` | `48` | Ring-0 privileged/system instructions — all raised `#PF` for `1..L-1` |
| Compliant valid execution | `4,198` | All raised `#PF` for `1..L-1` and executed cleanly at `split == L` |
| Compliant execution traps (`#DE`/`#BP`/etc) | `23` | Executed at `split == L` (`#PF` for `1..L-1`) |
| Full-len skipped (`syscall`/`int`/`wrfsbase`/`popfq`/etc) | `70` | Splits `1..L-1` tested and compliant (`#PF`) |
| `PROT_RW(NX)` vs `PROT_NONE` differences | **`0`** | Exact parity |

### Canonical ISA Premature `#UD` Findings
- **`UD1 r32, r/m32` (`0F B9 /r`):** Architectural length is `3..15` bytes
  (ModRM + optional SIB/disp). Zen 4 predecodes `0F B9` as **`L_hw = 2`** (no
  ModRM byte), raising `#UD` (`SIGILL`, `trap=6`) at `split = 2` without
  fetching ModRM/SIB/disp from Page 2.
- **`UD0 r32, r/m32` (`0F FF /r`):** Intel SDM Vol. 2B specifies ModRM `/r`
  (`3..15` bytes); AMD historically defined `0F FF` without ModRM. Zen 4
  predecodes **`L_hw = 2`**, firing `#UD` at `split = 2`.
- **Consequence (`15`-byte `#GP` bypass):** `13x 0x66 + 0F B9 80 00 00 00 00`
  (architecturally `20` bytes -> `#GP`) is predecoded as `13 + 2 = 15` bytes
  (`<= 15`), so Zen 4 raises **`#UD` (`SIGILL`)** instead of **`#GP` (`SIGSEGV`)**!

---

## 3. Pass 2: Exhaustive Opcode-Space Predecoder Audit

### 3.1 Invalid-in-64-Bit 1-Byte Opcodes (`20` Opcodes)
- **15 opcodes (`L_hw = 1`, immediate `#UD`):**
  `06, 07, 0E, 16, 17, 1E, 1F, 27, 2F, 37, 3F, 60, 61, CE, D6` (`UDB`).
- **5 opcodes (legacy 32-bit operand fetch BEFORE `#UD` -> over-fetch `#PF` if treated as 1-byte `#UD`):**
  - `0x82` (32-bit `ADD..CMP r/m8, imm8`): `L_hw = 3` (`mod=11`) .. `7` (`mod=10 disp32`)
  - `0x9A` (`CALL ptr16:32`) & `0xEA` (`JMP ptr16:32`): `L_hw = 7`
  - `0xD4` (`AAM ib`) & `0xD5` (`AAD ib`): `L_hw = 2`

### 3.2 Legacy `0F 00..FF` (`NP`, `66`, `F2`, `F3`)
- **No-ModRM `#UD` opcodes (`L_hw = 2` for `NP`, `L_hw = 3` with `66/F2/F3`):**
  - `23` opcodes (`NP`): `04, 0A, 0C, 0E, 24, 25, 26, 27, 36, 37, 39, 3B, 3C, 3D, 3E, 3F, 7A, 7B, A6, A7, AA, B9, FF`
  - `24` opcodes (`66/F2/F3`): adds `0F 77` (`EMMS` invalid with prefix).
  - ModRM-bearing opcodes truncated to 2B (**PREMATURE `#UD`**):
    `0F B9 /r` (`UD1`), `0F FF /r` (`UD0`), `0F 24/26` (legacy `MOV TR`), `0F A6/A7` (PadLock/historic `CMPXCHG`).
- **AMD SSE4a `0F 78` unconditional `+2` (`ib ib`) over-fetch:**
  - `66 0F 78 C0 ib ib` (`EXTRQ`, valid) -> `L_hw = 6`
  - `F2 0F 78 C0 ib ib` (`INSERTQ`, valid) -> `L_hw = 6`
  - **`NP 0F 78 C0` (`VMREAD`, arch=3B)** -> **`L_hw = 5` (+2B OVER-FETCH `#PF`!)**
  - **`F3 0F 78 C0` (undef, arch=4B)** -> **`L_hw = 6` (+2B OVER-FETCH `#PF`!)**
- **`0F 38 00..FF` and `0F 3A 00..FF`:** `0/256` premature `#UD`s in both maps.

### 3.3 Removed AMD XOP (`8F /1..7`) Still Active in Zen 4 Predecoder
Although Zen 1+ removed AMD XOP execution, Zen 4's predecoder **still parses
`8F` with `byte1[5:3] != 0` (`/1..7`) as a 3-byte XOP prefix + opcode + ModRM**:
- **`8F /1..7` reg (`8F C8..F8`, arch `2B` invalid `POP`):** `7/7` fetch **`L_hw = 5`** (**+3B OVER-FETCH `#PF`!**).
- **`8F /1..7 [rax+disp32]` (`8F 88..B8 00 00 00 00`, arch `6B`):** `7/7` stop at **`L_hw = 5`** (**-1B PREMATURE `#UD`!**).

### 3.4 `VEX` Map 1 & `EVEX` Maps `0..7` (Shared Legacy-`0F` Table + `mmm & 3` Aliasing)

Zen 4 reuses the legacy `0F` predecode length table for `VEX` map 1 (`C5` /
`C4.0F`), `EVEX` map 1, and `EVEX` map 5 (`AVX-512 FP16`), with only three EVEX
overrides (`0x78` drops SSE4a's `+2 imm8` for `VCVTT*`, and `0x7A`/`0x7B` gain
ModRM for `VCVT*`):

| Encoding Space | No-ModRM Premature `#UD` | Ignored-Mod (`20..23`) | `+4` `Jcc` (`80..8F`) Over-Fetch | `+2` SSE4a (`78`) Over-Fetch | `+1` `imm8`/3DNow Over-Fetch |
| --- | ---: | ---: | ---: | ---: | ---: |
| `VEX` map 1 (`C5`/`C4.0F`) | **50** (`hw=3`) | **4** (`hw=4` vs `8`) | **16** (`hw=7` vs `4`) | **1** (`hw=6` vs `4`) | **10** (`0F,70..73,A4,AC,BA,C4,C5`) |
| `VEX3` map 2 (`0F38`) / map 3 (`0F3A`) | `0` / `0` | `0` / `0` | `0` / `0` | `0` / `0` | `0` / `0` (all map 3 expect `imm8`) |
| `EVEX` map 0 & map 4 (`4 & 3 == 0`) | `0` | `0` | `0` | `0` | `0` (256/256 `hw=6`) |
| `EVEX` map 1 & **map 5 (`AVX512-FP16`)** | **49** (`hw=5`) | **4** (`hw=6` vs `10`) | **16** (`hw=9` vs `6`) | `0` (`78` overridden) | **12** (incl. valid `C2`/`C6` on m1) |
| `EVEX` map 2 & **map 6 (`AVX512-FP16`)** | `0` | `0` | `0` | `0` | `0` (256/256 `hw=6`) |
| `EVEX` map 3 & **map 7 (`7 & 3 == 3`)** | `0` | `0` | `0` | `0` | **256/256 (`hw=7`, +1B OVER-FETCH on map 7!)** |

Across all `256` opcodes in EVEX maps `4, 5, 6, 7`, there are **`0` length
differences** vs maps `0, 1, 2, 3` (`mmm & 3` 2-bit aliasing in the predecoder).

---

## 4. Pass 3: JIT Prefix-Collision, `>15B` & Page-Boundary Hazards

### 4.1 `REX` (`40..4F`) + `VEX` / `EVEX` (1,354 `xspe` Forms Tested)
When a `REX` byte accidentally precedes `C4` (VEX3), `C5` (VEX2), or `62` (EVEX),
Zen 4 **cancels VEX/EVEX decoding** and parses `C4`/`C5`/`62` as legacy 32-bit
`LES`/`LDS`/`BOUND` with `VEX1`/`EVEX.P0` decoded as a **ModRM byte**:

- **Low registers (`VEX1`/`P0` bits `[7:6] == 11`, e.g. `xmm0..7`/`rax..rdi`):**
  `1,354 / 1,354` VEX+EVEX `xspe` forms predecode as **`L_hw = 3`** ->
  **PREMATURE `#UD` (`SIGILL`) up to 12 bytes early!**
- **High registers (`VEX1`/`P0` bits `[7:6] == 10`, e.g. `xmm8..15`/`r8..15`):**
  Legacy `LES`/`LDS`/`BOUND` decodes `mod=10` (`+disp32`, `+SIB` if `rm==4`) ->
  `L_hw = 7` (or `8`):
  - **`612` shorter forms (`5..6B`)**: **SPURIOUS OVER-FETCH `#PF` (`SIGSEGV`)** on Page 2!
  - **`135` longer forms (`>=8B`)**: **PREMATURE `#UD` (`SIGILL`)** before Page 2!
- **Control (`66`/`F2`/`F3`/`LOCK` + VEX/EVEX, bad EVEX reserved bits, `LOCK` + non-lockable):**
  `9/9` controls properly complete full instruction fetch (`#PF` for `1..L-1`,
  `#UD` only at `split == L`). Only **`REX`** breaks VEX/EVEX length decoding.

### 4.2 `>15`-Byte Instructions (`#GP` Before `#PF`)
- `11x 2E + ADD EAX, imm32` (`16B`) and `12x 2E + ADD EAX, imm32` (`17B`) at
  `split = 15` (byte 16 on Page 2) raise **`#GP` (`SIGSEGV`, `trap=13`,
  `si_code=SI_KERNEL=128`, `si_addr=NULL`)** BEFORE `#PF` (`trap=14`,
  `si_code=SEGV_ACCERR/SEGV_MAPERR`, `si_addr=page2`).
- Conversely, `13x 66 + UD1/UD0 [rax+disp32]` (`20B`) computes `L_hw = 15` and
  raises **`#UD` (`SIGILL`, `trap=6`)** instead of `#GP`.

### 4.3 `0x66` Prefix on 64-Bit Near Branches (`66 E8`, `66 E9`, `66 0F 80..8F`)
- Zen 4 decodes `rel16` (`L_hw = 4` for `66 E8/E9`, `L_hw = 5` for `66 0F 8x`,
  2 bytes shorter than `rel32`) and, when taken, **truncates `RIP` to 16 bits**
  (`0x0000xxxx`), causing an immediate spurious `SIGSEGV` at a low address.

### 4.4 Valid Page-End Execution Safety
- Valid instructions ending right at byte `4095` of an `RX` page (`1B RET`,
  `5B JMP -> RET`, `15B NOP` before NX or `PROT_NONE` Page 2) execute **`3/3`
  cleanly** with **0 spurious `SIGILL`** and **0 spurious `SIGSEGV`**.

---

## 5. JIT Fault Triage & Mitigation Rules (for `xspe` / x86-64 Recompilers)

| Symptom in JIT | Linux Signal / `ucontext` Signature | Root Cause on AMD Zen 4 | Mitigation |
| --- | --- | --- | --- |
| **Spurious `SIGILL` instead of guard-page `SIGSEGV`** | `SIGILL`, `trap=6`, `si_addr = page_end - k` | `UD1`/`UD0` (`0F B9`/`0F FF`), `REX+VEX/EVEX` (`mod=11`), `8F /1..7 [disp32]`, or no-ModRM `0F`/VEX/EVEX map 1/5 straddling `RX -> NX/NONE` | Never emit `UD1`/`UD0` across a page boundary (prefer `UD2` `0F 0B` or `INT3` `CC` for JIT traps); enforce zero `REX` before `VEX`/`EVEX` (already guaranteed by `xspe`'s `x86-emit-head` `cond` branch) |
| **Spurious `SIGSEGV` (`SEGV_ACCERR`/`MAPERR`) when insn fits on Page 1** | `SIGSEGV`, `trap=14`, `err & 0x10`, `rip = entry`, `si_addr = page2` | `REX+VEX/EVEX` with high regs (`mod=10`), `0F 78`/`F3 0F 78`/`VEX.78` (SSE4a `+2B`), `8F /1..7` reg (`+3B` XOP), `EVEX map 7` (`+1B`), or `VEX/EVEX m1/m5` `80..8F` (`+3B`) | Keep `>= 15B` padding (or canonical `INT3`/`UD2` sled) before an NX/guard page if patching/switching W^X; never emit `REX` before `VEX`/`EVEX` or unimplemented `0F 78` / `8F /1..7` / `EVEX m5..7` |
| **Spurious `SIGSEGV` (`SI_KERNEL`, `si_addr=0`) instead of guard-page `#PF`** | `SIGSEGV`, `trap=13`, `si_code=128`, `si_addr=NULL` | Instruction `>15B` straddling page boundary at `split=15` | Assert `len <= 15` in emitter; do not rely solely on `si_addr == guard_page` if malformed prefix chains can reach 15 bytes |
| **Spurious `SIGSEGV` at `0x0000xxxx`** | `SIGSEGV`, `trap=14`, `rip < 0x10000` | `0x66` operand-size prefix emitted on near `JMP`/`CALL`/`Jcc` (`E8`/`E9`/`0F 8x`) | Never emit `0x66` on 64-bit near branches (ensure `opsize != 16` for `E8`/`E9`/`0F 8x`) |
| **Safe W^X / Lazy-Commit JIT Code** | Clean `EXEC` / compliant `#PF` | Valid canonical `xspe` encodings (`4,198` tested) | All valid canonical x86-64 encodings in `xspe` have `L_hw == L_arch` and never produce spurious `SIGILL` or `SIGSEGV` right up to byte `4095` |
