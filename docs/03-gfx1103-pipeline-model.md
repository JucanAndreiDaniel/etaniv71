# 03 — GFX1103 (RDNA 3) Pipeline Stall, Hazard, Occupancy & Accelerator Model

Reproducers: `src/igpu_pipe.c` (Sections 1–3), `src/igpu_uarch.c` (Part B).
All cycle measurements were collected at full boost (`sclk = 2.67–2.73 GHz`,
`1 cycle = 0.366 ns`) unless noted, and verified identical within `0.03 cyc`
between `gcc` and `xspe` `tools/xcc --standalone`.

---

## 1. Execution-Unit Latency & Pipeline Stall Ranking (1 Wave32 @ `2.73 GHz`)

Ordered from **heaviest pipeline staller** to **fastest full-rate accelerator**:

| Rank | Pipe / Instruction | Pattern | Measured (`cyc/op`) | Wall (`ns`) | Throughput Rate / Notes |
| --- | --- | --- | --- | --- | --- |
| 1 | LDS `ds_load_b32 + lgkmcnt(0)` | 32-way bank conflict (`tid*128`) | **`65.60`** | `24.05` | **+30.4 cyc (+1.86x)** bank-conflict penalty |
| 2 | FP64 `v_fma_f64` | Dep chain | **`38.02`** | `13.96` | Extreme staller; avoid in hot loops |
| 3 | LDS `ds_load_b32 + lgkmcnt(0)` | 32-bank clean (`tid*4`) | `35.21` | `12.90` | Clean LDS round-trip + wait |
| 4 | WMMA `v_wmma_f32_16x16x16_f16` | 1 wave32 | `34.04` | `12.48` | **4096 FMAs / 34 cyc = `120.3 FMAs/cyc/wave`** |
| 5 | FP64 `v_add_f64` / `v_mul_f64` / `v_fma_f64` | 4-way indep | **`32.60–32.85`** | `11.96–12.02` | **1/32 rate** (~12.5x slower than FP32) |
| 6 | TRANS `v_rcp_f32` | Dep chain | **`10.07`** | `3.69` | SFU dependent chain latency |
| 7 | VALU `v_mul_lo_u32` | Dep chain | **`8.25`** | `3.02` | **Quarter-rate INT32 multiply pipe!** |
| 8 | VALU `v_mul_lo_u32` | 4-way indep | **`5.55`** | `2.04` | **2.2x slower than `v_add_nc_u32`/`v_fma_f32`** |
| 9 | VALU `v_fma_f32` | Dep chain | `5.35` | `1.97` | 4–5 cycle VALU forwarding latency |
| 10 | TRANS `v_rcp` / `sqrt` / `exp` / `sin_f32` | 4-way indep | **`5.20–5.22`** | `1.91` | **1/4-rate SFU pipe** (identical rate to `v_mul_lo_u32`) |
| 11 | SALU `s_mul_i32` | Dep / 4-way indep | `4.29` / `3.53` | `1.58` / `1.30` | Multi-cycle scalar multiply |
| 12 | ACCEL `v_permlane16_b32` | Cross-lane (16 lanes) | `3.40` | `1.25` | **10.4x faster than clean LDS** |
| 13 | SALU `s_add_u32` | Dep / 4-way indep | `3.33` / `1.91` | `1.22` / `0.70` | Full-rate scalar ALU |
| 14 | ACCEL `v_pk_fma_f16` / `v_dot2_f32_f16` | 4-way indep (2 ops/inst) | **`2.63–2.64`** | `0.97–0.99` | **Full-rate 2x FP16 ops/inst (`1.32 cyc/op`)** |
| 15 | ACCEL `v_perm_b32` / `v_bfe_u32` / `v_sad_u32` | 4-way indep | **`2.54–2.60`** | `0.94–0.97` | **Full-rate** byte crossbar, bitfield extract & 4x u8 SAD |
| 16 | ACCEL DPP16 `v_add_nc_u32_dpp` | `quad_perm=0x1B` | **`2.51`** | `0.94` | **Zero-penalty shuffle (14x faster than LDS!)** |
| 17 | VALU `v_add_nc_u32` / `v_fma_f32` | 4-way indep | `2.42–2.61` | `0.89–0.97` | Full-rate baseline VALU |
| 18 | **VOPD** `v_dual_fmac_f32` / `add_f32+add_nc_u32` | 4-way indep (2 ops/inst) | **`~2.16x–2.24x`** | — | **Dual-issue VALU** (`~0.46x` cost per op vs VOP2) |

### Key Pipeline Traps Discovered

1. **`v_mul_lo_u32` is Quarter-Rate (Not Full-Rate!):**
   On GFX1103, 32-bit integer multiplication (`v_mul_lo_u32`) executes on the
   exact same **1/4-rate** throughput pipe as transcendental `v_rcp_f32`
   (`5.55 cyc` 4-way, `8.25 cyc` dep; saturating at 4 waves/WGP just like
   `TRANS`). For `xspe` address calculations and constant multiplies, emit
   `v_lshl_add_u32` or full-rate 24-bit `v_mul_u32_u24` whenever possible.
2. **Full-Rate Emulation Accelerators (`2.51–2.64 cyc`):**
   - `v_perm_b32` (`2.55 cyc`): arbitrary 4-byte crossbar from 8 input bytes in
     one VALU op — ideal for big-endian PS3/Cell byte swaps and RGBA channel
     swizzles.
   - `v_bfe_u32` (`2.54 cyc`) and `v_sad_u32` (`2.60 cyc`): full-rate bitfield
     extraction and 4x8-bit pixel SAD.
   - `DPP16` (`2.51 cyc`) and `v_permlane16_b32` (`3.40 cyc`): **10x–14x faster**
     than LDS for intra-wave reductions, prefix sums, and 2x2 quad derivatives.

---

## 2. Cross-Unit & Register-File Pipeline Hazard Matrix (1 Wave32 @ `2.73 GHz`)

| Hazard / Dependency Pattern | Measured (`cyc/step`) | Wall (`ns`) | Estimated Stall Penalty |
| --- | --- | --- | --- |
| **VALU -> SALU** (`v_add -> v_readfirstlane_b32 -> s_add`) | **`29.18`** | `10.69` | **~24-cycle cross-pipe drain stall (#1 hidden killer)** |
| **VALU -> VCC -> SALU** (`v_cmp_lt_u32 -> s_and vcc_lo`) | **`27.10`** | `9.93` | **~22-cycle VCC cross-pipe stall** |
| **TRANS -> VALU** (`v_rcp_f32 -> v_add_f32`) | **`15.20`** | `5.57` | ~10-cycle SFU->VALU stall |
| **Scalar branch UNTAKEN** (`s_cmp_lt_u32 + s_cbranch_scc1`) | **`11.43`** | `4.21` | **4.5x slower than `v_cndmask_b32` predication** |
| **Scalar branch TAKEN** (`s_branch +0`) | **`11.26`** | `4.15` | Same ~11.3-cycle scalar fetch/branch cost |
| **SALU -> VALU** (`s_add s8 -> v_add_nc_u32 v2, s8, v3`) | **`10.44`** | `3.84` | ~5-cycle constant-bus / SALU->VALU hazard |
| **EXEC mask write -> VALU** (`s_or exec_lo, exec_lo, 0 -> v_add`) | **`9.45`** | `3.48` | ~7-cycle EXEC scoreboard stall |
| **VGPR 4-bank CONFLICT** (`v_fma_f32 v4, v8, v12, v16` — all bank 0) | **`2.93`** | `1.08` | **+0.41 cyc (+16%)** bank-conflict stall vs clean `2.52 cyc` |
| **VGPR 4-bank CLEAN** (`v_fma_f32 v4, v5, v6, v7` — banks 0,1,2,3) | `2.52` | `0.94` | Conflict-free 3-source FMA baseline |

### Exact VALU RAW Forwarding Depth (`d = 0 .. 3`)

Sweeping the number of independent `v_add_nc_u32` chains interleaved in a
single wave:

- `d = 0` (back-to-back RAW dep): **`5.11 cyc/inst`** (`1.89 ns`)
- `d = 1` (2 independent chains): **`3.13 cyc/inst`** (`1.16 ns`)
- `d = 2` (3 independent chains): **`2.68 cyc/inst`** (`0.99 ns`)
- `d = 3` (4 independent chains): **`2.47 cyc/inst`** (`0.92 ns`) — full issue floor!

This proves GFX1103's exact **4–5 cycle VALU RAW forwarding depth**: scheduling
at least 3 independent VALU instructions between a producer and consumer hides
100% of VALU latency even at 1-wave occupancy.

### `s_delay_alu` (`SOPP` op `7`) Behavior

- Under mid-clock / unboosted execution (`~1.80 GHz`, `src/igpu_uarch.c` Part B),
  inserting `s_delay_alu(VALU_DEP_1)` on a dependent `v_add_nc_u32` chain cut
  latency **1.71x** (`14.30 -> 8.37 cyc/inst`) by preventing speculative RAW
  replay loops.
- At full `2.73 GHz` boost (`src/igpu_pipe.c` Section 2), single-wave RAW
  forwarding already settles at `5.11 cyc`, so adding an extra `s_delay_alu`
  word (`6.37 cyc`) costs `+1.26 cyc` fetch/issue overhead on a 1-wave shader,
  while primarily benefiting multi-wave scheduling (letting another wave issue
  instead of stalling the SIMD).

---

## 3. Multi-Wave Occupancy Stall Hiding (`1 .. 16` Wave32 / Workgroup)

One Phoenix WGP contains **4 SIMD32 units** (2 CUs x 2 SIMDs). Launching a
single workgroup of `1, 2, 4, 8, 16` wave32 waves measures per-wave cycle time
as waves spread across SIMDs (`1..4w`) and then time-share each SIMD (`8..16w`):

| Pipe (4-way indep) | `1w` | `2w` | `4w` | `8w` | `16w` | Saturation Point |
| --- | --- | --- | --- | --- | --- | --- |
| VALU `v_fma_f32` | `4.1` | `4.0` | `3.8` | **`3.5`** | `5.6` | Scales across 4 SIMDs + dual-issue; best at `8w/WGP` (`2w/SIMD`) |
| MUL32 `v_mul_lo_u32` | `7.0` | `6.9` | **`6.7`** | `9.7` | `17.0` | Quarter-rate pipe saturates at `4w/WGP` (`1w/SIMD`) |
| TRANS `v_rcp_f32` | `6.6` | `6.6` | **`6.3`** | `9.2` | `16.6` | Quarter-rate SFU saturates at `4w/WGP` (`1w/SIMD`) |
| FP64 `v_fma_f64` | `32.5` | `32.5` | **`32.5`** | `64.0` | `127.6` | 1/32-rate pipe: flat `1..4w`, then exact linear 2x per doubling |

---

## 4. Memory Hierarchy & `AMDGPU_VM_MTYPE_*` Discovery

Measured on 1 wave32 (`sclk ~ 1.78–1.81 GHz`, `src/igpu_uarch.c` Part B +
MTYPE matrix):

| Path / Flags | Cycles/Load | Wall Time | Notes |
| --- | --- | --- | --- |
| SMEM K$ hit (`s_load_b32`, `MTYPE_DEFAULT`) | **`49.2 cyc`** | **`27.9 ns`** | Fastest constant/uniform load path |
| SMEM L2 hit (`s_load_b32 glc dlc`) | `204.0 cyc` | `114.4 ns` | Scalar L2 miss-through-K$ |
| VMEM L0 V$ hit (`global_load_b32`, **`MTYPE_DEFAULT=0`**) | **`110.4–126.3 cyc`** | **`61.1–70.9 ns`** | **33% faster than `MTYPE_NC`!** |
| VMEM `MTYPE_NC (0x20)` (`global_load_b32`, `glc=0`) | `138.4–164.6 cyc` | `77.7–91.2 ns` | Extra coherency/bypass penalty on GFX1103 |
| VMEM `MTYPE_CC (0x60)` (`global_load_b32`, `glc=0`) | `163.1 cyc` | `90.4 ns` | Coherently cached |
| VMEM GL2 hit (`global_load_b32 glc`, `MTYPE_DEFAULT`) | `304.1–326.2 cyc` | `170.7–178.9 ns` | Bypasses L0 V$ |
| VMEM DRAM VRAM (`global_load_b32 glc slc dlc`, `MTYPE_UC`) | `444.9–604.6 cyc` | `247.9–338.8 ns` | Uncached VRAM carveout DRAM |
| VMEM DRAM GTT (`global_load_b32 glc slc dlc`, `MTYPE_UC`) | `627.0–758.5 cyc` | `351.5–423.6 ns` | Uncached GTT system DRAM |
| 4x batched L0 V$ (`MTYPE_DEFAULT`, distinct 64B lines) | `32.7–36.6 cyc/ld` | `18.3–20.2 ns/ld` | ~3.5x latency hiding |
| 4x batched DRAM UC (`MTYPE_UC`, distinct 64B lines) | `172.0–173.7 cyc/ld` | `96.4–97.4 ns/ld` | ~3.5x latency hiding |

- **Critical driver finding for `xspe/src/isa/rdna/kmd.lisp`:** Mapping GPU
  working buffers with `AMDGPU_VM_MTYPE_DEFAULT (0x00)` instead of
  `AMDGPU_VM_MTYPE_NC (0x20)` reduces L0 V$ load latency by **33%**
  (`164.6 -> 110.4 cyc`). Reserve `MTYPE_UC (0x80)` strictly for host-coherent
  doorbells, timestamps, and DRAM-bypass probes.
- **`s_clause`:** On single-wave 4x loads, `s_clause(3)` is within `1–7%` of
  unclaused loads (`172.0` vs `173.7 cyc/ld` on DRAM UC); its primary value is
  preventing multi-wave interleaving on shared memory ports.
