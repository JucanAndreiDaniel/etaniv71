# 02 — GFX1103 (RDNA 3) ISA Encodings & Undocumented Hardware Audit

Reproducers: `src/igpu_uarch.c` (Part A), `src/igpu_pipe.c` (Section 4),
`include/tailslayer/ts_rdna3.h`. Reference tables:
`xspe/src/isa/rdna/gen/{fmt-,}rdna3.lisp`.

---

## 1. Key GFX11 (RDNA 3) Encoding Differences vs GFX10 (RDNA 2)

1. **`NULL` and `M0` Scalar Operand Swap:**
   - GFX10: `M0 = 124`, `NULL = 125`
   - **GFX11/GFX12:** **`NULL = 124 (0x7C)`**, **`M0 = 125 (0x7D)`**
   - Critical for `SMEM` (`soffset = 124` for zero offset) and `s_waitcnt_*`
     (`SOPK` `sdst = 124`). Using `125` silently reads `M0` as a base offset!
2. **`S_MEMTIME` / `S_MEMREALTIME` Replaced by `S_SENDMSG_RTN_B64`:**
   - GFX11 removes `SMEM` opcodes `36/37` (`s_memtime`/`s_memrealtime`) and
     replaces them with `SOP1` opcode `77` (`s_sendmsg_rtn_b64 sdst, msg_id`),
     synchronized with `s_waitcnt_lgkmcnt null, 0` (`SOPK` op `27`).
3. **`VOPD` (64-bit Dual-Issue VALU) Opposite-Parity Destination Constraint:**
   - `dw0 = (0x32 << 26) | (opx:4 << 22) | (opy:5 << 17) | (vsrcx1:8 << 9) | srcx0:9`
   - `dw1 = (vdstx:8 << 24) | ((vdsty >> 1):7 << 17) | (vsrcy1:8 << 9) | srcy0:9`
   - `vdsty` bit 0 is implied as `!(vdstx & 1)`: X and Y destinations **must**
     have opposite even/odd parity.
4. **GFX11 Scheduling Hint `S_DELAY_ALU` (`SOPP` op `7`):**
   - `imm16[3:0]`: `INSTID0` (`1..4 = VALU_DEP_1..4`, `5..7 = TRANS32_DEP_1..3`,
     `8 = FMA_ACCUM_CYCLE_1`, `9..11 = SALU_CYCLE_1..3`)
   - `imm16[6:4]`: `INSTSKIP` (`0..5` skipped instructions before `INSTID1`)
   - `imm16[10:7]`: `INSTID1`
5. **`COMPUTE_PGM_RSRC2` LDS Allocation:**
   - Bits `[23:15]` specify `LDS_SIZE` in `128`-dword (`512`-byte) granules.
     Leaving it `0` while executing `ds_load_b32`/`ds_store_b32` reads/writes
     out-of-bounds LDS.

---

## 2. Complete `S_GETREG_B32` (`HW_REG(0..63)`) Audit on Live GFX1103

Measured by reading every `hwreg(id, 0, 32)` twice (separated by `16 x s_nop 15`
= 256+ cycles) and comparing `id = 0..31` against `id = 32..63`:

### 2.1 Hardware 5-Bit ID Aliasing

- **`29 / 29` static registers at `hwreg(id + 32)` returned bit-identical values
  to `hwreg(id)`.**
- Live registers (`hwreg(7+32)`, `hwreg(8+32)`, `hwreg(29+32)`) also tracked
  `hwreg(7)`, `hwreg(8)`, and `hwreg(29)` continuously.
- **Conclusion:** GFX1103 ignores bit 5 of the 6-bit `hwreg` ID field; only
  indices `0..31` exist in silicon.

### 2.2 All Non-Zero User-Readable Hardware Registers on GFX1103

| `hwreg` ID | Pass 0 | Pass 1 (+256 cyc) | Live? | Architectural / Empirical Identity |
| --- | --- | --- | --- | --- |
| `1` | `0x000003c0` | `0x000003c0` | Static | `HW_REG_MODE` (`FP_DENORM=0x3c`, f32 denorms flushed, round-to-nearest) |
| `2` | `0x00010000` | `0x00010000` | Static | `HW_REG_STATUS` (wave status; bit 16 `ALLOW_REPLAY` / `EXECZ` flags) |
| `5` | `0x0000103c` | `0x0000103c` | Static | `HW_REG_GPR_ALLOC` (VGPR/SGPR allocation) |
| `6` | `0x000001fc` | `0x000001fc` | Static | `HW_REG_LDS_ALLOC` |
| **`7`** | `0x18000000` | `0x78000000` | **LIVE** | `HW_REG_IB_STS` (instruction buffer / wave issue status) |
| **`8`** | `0x10080088` | `0x100802c8` | **LIVE** | **`HW_REG_PC_LO` — exact 32-bit instruction byte address of the wave!** (`+0x240 = 576 B` exact code delta between pass 0 & pass 1; `hi(+32) = 0x100804cc`) |
| `15` | `0x20001000` | `0x20001000` | Static | `HW_REG_SH_MEM_BASES` (shared/private aperture bases) |
| `18` | `0x6f80e4e4` | `0x6f80e4e4` | Per-wave | Dynamic per-wave state (changes across dispatches, e.g. `0x311da6f8`, `0xa9e1dc54`) |
| `19` | `0x00006ae8` | `0x00006ae8` | Per-wave | Dynamic per-wave high/mask word (changes across dispatches, e.g. `0x0000ff77`, `0x00008aa0`) |
| `23` | `0x20000a01` | `0x20000a01` | Per-wave | `HW_REG_WAVE_HW_ID1` (moved from GFX10 `hwreg(4)`: wave/SIMD/WGP/SA/SE ID) |
| `24` | `0x071f0110` | `0x071f0110` | Per-wave | `HW_REG_WAVE_HW_ID2` (moved from GFX10 `hwreg(5)`: queue/pipe/ME/state ID) |
| `27` | `0x0080fe7e` | `0x0080fe7e` | Per-wave | Dynamic per-wave status (e.g. `0x00223f02`, `0x00132250`, `0x0080fe7e`) |
| **`28`** | **`0x00000603`** | **`0x00000603`** | **Constant** | **Undocumented constant `0x00000603`** across all waves and dispatches (6 WGPs / GFX1103 config or fixed hardware ID) |
| **`29`** | `0x00005bd8` | `0x00006965` | **LIVE** | **`HW_REG_SHADER_CYCLES`** (20-bit single-cycle GPU shader clock counter; `size=20` in bits `[19:0]`) |

All other IDs in `0..31` (`0, 3, 4, 9..14, 16, 17, 20..22, 25, 26, 30, 31`)
returned `0x00000000` in unprivileged user shaders.

**Practical acceleration note for `xspe`:** `hwreg(8)` (`PC_LO`) is user-readable
in 1 cycle via `s_getreg_b32`, enabling position-independent shader code and
PC-relative jump tables without burning a kernarg register pair to pass
`shader_va`.

---

## 3. Complete `S_SENDMSG_RTN_B64` (`0x80..0x8F`) Audit

Each message ID (excluding `0x84 = SAVE_WAVE`) was probed twice after
pre-loading destination `s[8:9]` and `s[10:11]` with `0xa5a5a5a55a5a5a5a`:

| Msg ID | Name (RDNA 3 Spec) | Result `r0` | Result `r1` | Behavior on GFX1103 |
| --- | --- | --- | --- | --- |
| `0x80` | `MSG_RTN_GET_DOORBELL` | `0x0000000000000005` | `0x0000000000000005` | Returns active hardware queue doorbell ID (`5`) |
| `0x81` | `MSG_RTN_GET_DDID` | `0x0` | `0x0` | Valid message; overwrites dest with `0` |
| `0x82` | `MSG_RTN_GET_TMA` | `0x0` | `0x0` | Valid message; overwrites dest with `0` (no trap handler) |
| **`0x83`** | **`MSG_RTN_GET_REALTIME`** | `0x0000023d6e6602a2` | `0x0000023d6e6602a6` | **Live 64-bit `99.810 MHz` constant clock** (4-tick = `40.08 ns` quantum!) |
| `0x84` | `MSG_RTN_SAVE_WAVE` | *(skipped)* | *(skipped)* | Context-save trigger (not safe in normal compute waves) |
| `0x85` | `MSG_RTN_GET_TBA` | `0x0` | `0x0` | Valid message; overwrites dest with `0` |
| **`0x86`** | *(undocumented gap)* | **`0xa5a5a5a55a5a5a5a`** | **`0xa5a5a5a55a5a5a5a`** | **Hardware no-op** — leaves dest SGPRs completely untouched |
| `0x87` | `MSG_RTN_GET_SE_AID_ID` | `0x0` | `0x0` | Valid message; overwrites dest with `0` (single-AID APU) |
| `0x88..0x8F` | *(undocumented)* | `0xa5a5a5a55a5a5a5a` | `0xa5a5a5a55a5a5a5a` | **Hardware no-op** — leaves dest SGPRs untouched |

---

## 4. Undocumented Opcode Decoder Behavior (`VOPD` vs Single-Issue)

Comparing `xspe/src/isa/rdna/gen/{rdna2,rdna3,rdna4}.lisp` identified opcode
gaps across `VOPD`, `VOP2`, `VOP1`, `SOP1`, and `SMEM`. Live silicon probing on
GFX1103 revealed two sharply different decoder paths:

1. **`VOPD` Undocumented Slots Never Trap:**
   - **`VOPD opy in {14, 15, 19..31}`** (with valid `opx`, e.g., `opx = 8`
     `v_dual_mov_b32`): executes `opx` normally and **silently writes
     `0x00000000` to `vdsty`** across integer, float (`1.0f, 3.0f`), and
     bitmask inputs without faulting. (Documented `v_dual_mov_b32 vdsty, 0`
     achieves the same zeroing portably.)
   - **`VOPD opx in {14, 15}`** (with valid `opy = 8`): **complete 64-bit dual
     no-op** — neither `vdstx` nor `vdsty` is modified, no trap.
2. **Single-Issue Unlisted Gaps Trigger Hardware Illegal-Instruction Traps:**
   - Probing unlisted single-issue opcodes (`VOP2 op=0`, `VOP1 op=9`, `SOP1
     op=6`, `SMEM op=5`) triggers a GFX11 illegal-instruction wave trap.
     Without a registered trap handler (`TMA=0`), the wave stalls until the
     kernel `amdgpu` watchdog (`~2 s`) resets the compute ring (`-ETIME`).
   - **Rule:** Never emit unlisted single-issue opcodes (including RDNA 4
     additions like `s_load_b96` or `v_cvt_f32_fp8`) on GFX1103 silicon.
