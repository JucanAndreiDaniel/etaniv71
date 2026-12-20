# 16 — AMD Zen 4 `RDPRU` (`0F 01 FD`) Hardware Characterization (64-Bit & 32-Bit ELF32)

Reproducers:
- 64-bit: `src/cpu_rdpru_probe.c` (`./build/gcc/cpu_rdpru_probe`)
- 32-bit freestanding ELF32 (`Intel 80386`, zero glibc, raw `int $0x80` syscalls):
  `src/cpu_rdpru_probe32.c` (`./build/gcc/cpu_rdpru_probe32`)

Hardware: **AMD Ryzen 7 7840U (Zen 4 / Phoenix A1, `CPUID 0x00A70F41`,
Family 25 Model 116 Stepping 1, microcode `0xa70410a`)**, Linux `7.3.9-hardened`.

---

## 1. Allowed `RDPRU` Registers (`ECX` Selector Sweep)

CPUID `0x80000008` reports:
- `EBX[4]` (`RDPRU` supported) = **`1`**
- `EDX[31:16]` (`RdpruMaxInput`) = **`1`** (registers `0` and `1` implemented)

Empirical sweep across `0x0000..0xFFFF` (`65,536` values) plus high/MSR-like
ranges (`0x00010000`, `0x80000000`, `0xC0000000`, `0xC0010000`, `0xFFFFF000`,
each 4 KiB wide in 64-bit / 1 KiB wide in 32-bit):

| `ECX` Selector | Register | 64-Bit Result | 32-Bit Result | Fault? |
| --- | --- | --- | --- | --- |
| `0x00000000` | `MPERF` | Live 64-bit counter in `EDX:EAX` (`MPERF/TSC = 1.0000`) | Live 64-bit counter in `EDX:EAX` | No |
| `0x00000001` | `APERF` | Live 64-bit counter in `EDX:EAX` (scales with core freq) | Live 64-bit counter in `EDX:EAX` | No |
| `0x00000002 .. 0x0000FFFF` | Unimplemented | `RAX = 0`, `RDX = 0` (`0` non-zero) | `EAX = 0`, `EDX = 0` (`0` non-zero) | **No (`0` faults)** |
| `0x00010000+`, `0x80000000+`, `0xC0000000+`, `0xC0010000+`, `0xFFFFF000..0xFFFFFFFF` | Unimplemented / MSR-like | `RAX = 0`, `RDX = 0` (`0` non-zero) | `EAX = 0`, `EDX = 0` (`0` non-zero) | **No (`0` faults)** |

- **Key rule:** Zen 4 **never faults** on out-of-range `ECX` values (`ECX > RdpruMaxInput`); it silently executes and writes `0` to both `EAX` and `EDX` (zero-extending `RAX` and `RDX` in 64-bit mode).

---

## 2. Observable `RAX` / `RDX` / `RCX` (and 32-Bit `EAX` / `EDX` / `ECX`) Behaviour

Measured with pre-poisoned registers (`RAX = 0xCAFEBABEDEADBEEF`,
`RDX = 0x1122334455667788` in 64-bit; `EAX = 0xDEADBEEF`, `EDX = 0x55667788` in
32-bit):

- **`RAX` / `EAX`:** Receives `counter[31:0]`. In 64-bit mode, **`RAX[63:32]` is
  unconditionally cleared to `0`** — including for unsupported `ECX >= 2` (returns
  `0x0000000000000000`, wiping the pre-poisoned upper 32 bits).
- **`RDX` / `EDX`:** Receives `counter[63:32]`. In 64-bit mode, **`RDX[63:32]` is
  unconditionally cleared to `0`** — including for unsupported `ECX >= 2`.
- **`RCX` / `ECX`:**
  - **Completely preserved** (all 64 bits in 64-bit mode, all 32 bits in 32-bit mode).
  - **Upper 32 bits of `RCX` are ignored** in 64-bit mode:
    - `RCX = 0xDEADBEEF_00000000` -> reads `MPERF`, returns `RCX = 0xDEADBEEF_00000000`.
    - `RCX = 0xDEADBEEF_00000001` -> reads `APERF`, returns `RCX = 0xDEADBEEF_00000001`.
    - `RCX = 0xDEADBEEF_00000002` -> returns `RAX=0, RDX=0`, preserves `RCX`.
- **`RFLAGS` / `EFLAGS`:** **Completely unmodified** (`efl_diff = 0`) across all
  `ECX` values in both 64-bit and 32-bit modes.
- **Counter rate & latency (64-bit):**
  - Busy spin: `dTSC = 3,423,486`, `dMPERF = 3,423,486` (**`MPERF/TSC = 1.0000`**),
    `dAPERF = 2,021,557` (`APERF/MPERF = 0.590x` at low P-state).
  - Minimum back-to-back latency (TSC cycles, 33-cycle TSC step): `RDPRU(0) = 165 cyc`,
    `RDPRU(1) = 132 cyc`, `RDPRU(2) = 132 cyc` (vs `RDTSC+LFENCE = 198 cyc`).

---

## 3. Prefixes with `RDPRU` (`0F 01 FD`) — 64-Bit vs 32-Bit Matrix

| Prefix / Encoding | 64-Bit Behaviour | 32-Bit IA-32 Behaviour | `RAX`/`RDX` (`EAX`/`EDX`) |
| --- | --- | --- | --- |
| `NP 0F 01 FD` | **EXEC** | **EXEC** | Live `MPERF` (64b: zero-ext) |
| **`66 0F 01 FD` (OSZ)** | **EXEC (ignored!)** | **EXEC (ignored!)** | Full 32:32 `MPERF` (no 16-bit truncation!) |
| `67 0F 01 FD` (ASZ) | **EXEC (ignored)** | **EXEC (ignored)** | Live `MPERF` |
| `26/2E/36/3E/64/65 0F 01 FD` (Seg) | **EXEC (ignored)** | **EXEC (ignored)** | Live `MPERF` |
| `40..4F 0F 01 FD` (`REX`, incl. `48 REX.W`, `41 REX.B`, `4F REX.WRXB`) | **EXEC (all 16 REX ignored)** — `REX.W` still splits 32:32 & zeros upper halves | **EXEC as 2 insns (`INC`/`DEC r32 ; RDPRU`)** — e.g. `41 0F 01 FD` increments `ECX` `0 -> 1` and reads **`APERF`**! | 64b: `MPERF`; 32b `41`: **`APERF`** (`ECX=1`) |
| `66 48 0F 01 FD` / `48 66 0F 01 FD` | **EXEC (ignored)** | N/A (`48` is `DEC EAX`) | Live `MPERF` |
| **`F3 0F 01 FD` (REP)** | **`#UD` (`SIGILL`, trap 6)** | **`#UD` (`SIGILL`, trap 6)** | Poison untouched |
| **`F2 0F 01 FD` (REPNE)** | **`#UD` (`SIGILL`, trap 6)** | **`#UD` (`SIGILL`, trap 6)** | Poison untouched |
| **`F0 0F 01 FD` (LOCK)** | **`#UD` (`SIGILL`, trap 6)** | **`#UD` (`SIGILL`, trap 6)** | Poison untouched |
| Any combo with `F3`/`F2`/`F0` (`F3 48`, `66 F3`, `F3 66`, `66 F2`) | **`#UD` (`SIGILL`, trap 6)** | **`#UD` (`SIGILL`, trap 6)** | Poison untouched |
| `VEX2` (`C5 F8..FB 01 FD`), `VEX3` (`C4 E1 78 01 FD`), `EVEX` (`62 F1 7C 48 01 FD`) | **`#UD` (`SIGILL`, trap 6)** | **`#UD` (`SIGILL`, trap 6)** | Poison untouched |
| `12x 2E + 0F 01 FD` (`15B` max len) | **EXEC** | **EXEC** | Live `MPERF` |
| `13x 2E + 0F 01 FD` (`16B` >15B) | **`#GP` (`SIGSEGV`, trap 13)** | **`#GP` (`SIGSEGV`, trap 13)** | Poison untouched |

**Notable quirk:** Unlike `F3` and `F2` (which always `#UD`), **`0x66` is silently
accepted and ignored on `RDPRU`** in both 64-bit and 32-bit modes, without
truncating `EAX`/`EDX` to 16 bits. Likewise, all 16 `REX` encodings (`40..4F`,
including `REX.W` and `REX.B`) are ignored in 64-bit mode, whereas in 32-bit
compatibility mode `40..4F` execute as `INC`/`DEC` instructions before `RDPRU`
(so `41 0F 01 FD` silently switches the selector from `MPERF` to `APERF`).

---

## 4. Cross-Page & Cross-Cacheline Predecoded-at-Fault Behaviour

### 4.1 Cross-Page Boundary (`RX -> RW/NX` and `RX -> PROT_NONE`)

Identical across **both 64-bit and 32-bit modes** and **both `PROT_RW` (NX,
`err=0x15`) and `PROT_NONE` (`err=0x14`)**:

- **`split = 1/3` (`0F | 01 FD`):** `#PF` (`trap=14`, `rip_off = +0`).
  `RAX`/`RDX` (`EAX`/`EDX`) remain **100% untouched (poison preserved)** in
  `ucontext` — no partial/speculative read leaks.
- **`split = 2/3` (`0F 01 | FD`):** `#PF` (`trap=14`, `rip_off = +0`).
  `RAX`/`RDX` (`EAX`/`EDX`) remain **100% untouched** (fetch `#PF` properly
  supersedes decode; no premature `#UD`).
- **`split = 3/3` (`0F 01 FD |`):** All 3 bytes reside on Page 1; `RDPRU`
  executes and retires cleanly, writing the **live `MPERF` reading** into
  `EDX:EAX` (zero-extending upper halves in 64-bit), advances `RIP`/`EIP` to
  `page2` (`+3`), and then faults with `#PF` on Page 2. The fault handler's
  `ucontext` observes the live `RDPRU` counter.
- **Prefixed cross-page splits (`RW/NX`):**
  - `66 0F 01 FD` & `48 0F 01 FD`: `1..3 -> #PF` (poison untouched), `4 -> EXEC -> #PF` (live `MPERF` in `ucontext`).
  - `F3` / `F2` / `F0` / `VEX2 C5 F8` + `0F 01 FD`: `1..3 -> #PF` (poison untouched), `4 -> #UD` (poison untouched).
  - **`13x 2E + 0F 01 FD` (`16B`):** `1..14 -> #PF`, **`15/16 -> premature #GP (trap=13, SI_KERNEL)` BEFORE `#PF`** in **both 64-bit and 32-bit modes** (poison untouched).

### 4.2 Cross-Cacheline Boundary (64B @ offsets `60..64`) & Fault Ordering

- **Warm execution (`off = 60..64`, incl. `off=62` `0F 01|FD` and `off=63` `0F|01 FD`):**
  `0` functional anomalies and **`0` cycle warm latency penalty** (`198` TSC cyc
  across all offsets `60..64` — served cleanly from Zen 4's Op Cache).
- **Cold execution (`clflush` on lines `0` and `64`):**
  Aligned (`off=60, 64`) = `363` cyc vs split-line (`off=61, 62, 63`) = `396` cyc
  (**`+33` cyc / `+10 ns`** for the second L1i cacheline fetch).
- **Fault ordering around split-cacheline `RDPRU` (`off = 62, 63`, 64-bit & 32-bit):**
  - `RDPRU ; UD2` -> `#UD` at `rip_off = +3`; `ucontext` holds **live `MPERF`**.
  - `RDPRU ; LD [0]` -> data `#PF` at `rip_off = +3`; `ucontext` holds **live `MPERF`**.
  - `UD2 ; RDPRU` -> `#UD` at `rip_off = +0`; `ucontext` holds **poison untouched** (predecoded `RDPRU` in the same fetch window never commits architecturally).
  - `LD [0] ; RDPRU` -> data `#PF` at `rip_off = +0`; `ucontext` holds **poison untouched** (precise exception state preserved even when `RDPRU` is predecoded across a 64B cacheline boundary behind a faulting load).
