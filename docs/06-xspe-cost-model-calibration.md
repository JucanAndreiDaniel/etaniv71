# 06 — Actionable `xspe` Cost Model & Runtime Calibration Blueprint (Phoenix / GFX1103)

This document translates all empirical hardware measurements from Docs `01–05`
into concrete edits for `xspe` (`src/isa/rdna/`, `tools/xcc/`, `tools/cbcaot/`).

---

## 1. `:rdna-apu` Pass-Host Calibration (`xspe/src/isa/rdna/cost.lisp`)

`xspe`'s `src/isa/rdna/cost.lisp` prices barriers at roughly `~11 ns / unit`
(where `:rdna-acquire-gl0-shader = 12` matches our measured `135–137 ns`).
Direct measured calibration for Phoenix (`:rdna-apu`):

```lisp
;; Measured AMD Radeon 780M (Phoenix, PCI 1002:15bf, GC 11.0, RDNA 3 APU)
;; Scale: ~11 ns / unit (anchored to :rdna-acquire-gl0-shader = 12 -> 135 ns)
:barriers
  ((:rdna-event-cs-flush     :cost 10    :domains (:compute))       ; measured  85-117 ns
   (:rdna-acquire-gl0-tex    :cost 12    :domains (:texture))       ; measured 135-137 ns (GL0+GL1)
   (:rdna-acquire-gl0-vtx    :cost 12    :domains (:vertex))        ; measured 135-137 ns
   (:rdna-acquire-gl0-shader :cost 12    :domains (:shader))        ; measured 135-137 ns
   (:rdna-acquire-gl2        :cost 25    :domains (:color :depth :texture :shader :vertex :copy)) ; 251 ns clean / up to 1270 ns dirty
   (:rdna-release-host       :cost 74    :domains (:host))          ; measured 803-814 ns (EOP TS)
   (:rdna-dispatch-nosync    :cost 11    :domains (:compute))       ; measured 120 ns MEC floor
   (:rdna-dma-data-4k        :cost 80    :domains (:copy))          ; measured 880 ns PKT3_DMA_DATA 4 KiB
   (:rdna-doorbell-launch    :cost 100   :domains (:host :compute)) ; measured 1.10 us WAIT_REG_MEM -> shader -> ack
   (:rdna-cs-spin-launch     :cost 1900  :domains (:host))          ; measured 20.9 us warm AMDGPU_CS + GTT spin
   (:rdna-cs-wait-launch     :cost 3600  :domains (:host))          ; measured 40.0 us warm AMDGPU_CS + WAIT_CS
   (:rdna-cs-cold-launch     :cost 12800 :domains (:host)))         ; measured 140.6 us cold (2ms idle GFXOFF)
```

### Launch-Cost Insight for `define-pass-host :rdna-apu`

Currently `cost.lisp` sets `:launch-cost 14000` for `:compute` and `:graphics`
on `:rdna-apu`:
- Under **cold 2 ms idle `AMDGPU_CS + WAIT_CS`**, `:launch-cost 12800` (~141 us)
  closely matches real hardware (`14000` is within 9%!).
- Under **warm streaming frames (`AMDGPU_CS + WAIT_CS`)**, true launch cost is
  `~3600` (`40 us`), dropping to `~1900` (`21 us`) with a userspace GTT spin!
- With a **persistent `PKT3_WAIT_REG_MEM` userspace doorbell IB**, launch cost
  collapses to **`100` (`1.10 us`)** — unlocking profitable GPU offload for
  even tiny (<100-item) emulator draws/dispatches on unified-memory APUs!

---

## 2. `phoenix-rdna` Opcode & Pipeline Cost Table (for `src/isa/rdna/cost/`)

Normalized to full-rate 32-bit VALU (`v_add_nc_u32` = `1.00`, `~2.50 cyc` on
1 wave32 at `2.73 GHz`; divide by `4` SIMDs/WGP for saturated multi-wave):

| Opcode / Pattern | Latency (`cyc`) | Rel. Cost | Pipeline Rule for `xspe` ISEL / Scheduler |
| --- | --- | --- | --- |
| `v_dual_*` (`VOPD`, per op) | `~1.15` | **`0.46`** | Aggressively pack independent VALU pairs into `VOPD` (`2.16x–2.24x` speedup) |
| `s_add_u32` (4-way / dep) | `1.91 / 3.33` | `0.76` | Full-rate SALU |
| `v_add_nc_u32` / `v_fma_f32` / `v_fmac_f32` | `2.42–2.61` (dep `5.11–5.35`) | `1.00` | Full-rate VALU; RAW depth = `4–5 cyc` (`>= 3` indep ops hide 100%) |
| `v_perm_b32` / `v_bfe_u32` / `v_sad_u32` | `2.54–2.60` | **`1.00`** | **Full-rate emulation accelerators** (endian swap, bitfield decode, pixel SAD) |
| `v_pk_fma_f16` / `v_dot2_f32_f16` | `2.63–2.64` | **`0.52/op`** | Full-rate 2x FP16/inst |
| `DPP16` (`v_*_dpp`) | `2.51` | **`1.00`** | **14x faster than LDS** for quad/row shuffles |
| `v_permlane16_b32` | `3.40` | `1.35` | **10.4x faster than LDS** for 16-lane permutes |
| `s_mul_i32` | `3.53–4.29` | `1.41` | Multi-cycle scalar mul |
| `v_rcp` / `v_rsq` / `v_sqrt` / `v_exp` / `v_sin_f32` | `5.20` (dep `10.07`) | **`2.10`** | **1/4-rate SFU**; saturates at 4 waves/WGP; `TRANS->VALU` stall = `15.2 cyc` |
| `v_mul_lo_u32` | `5.55` (dep `8.25`) | **`2.25`** | **1/4-rate INT32 mul!** Replace const muls with `v_lshl_add_u32` or `v_mul_u32_u24` |
| `s_mov exec_lo -> VALU` | `9.45` | `3.80` | Avoid redundant EXEC modifications |
| `SALU -> VALU` RAW | `10.44` | `4.20` | Hoist scalar address/constant computations out of VALU loops |
| `s_cbranch_scc1` / `s_branch` | `11.26–11.43` | **`4.50`** | **Prefer `v_cndmask_b32` predication** over short scalar branches |
| `v_cmp -> s_and vcc` / `v_readfirstlane -> s` | **`27.10–29.18`** | **`11.20`** | **#1 hidden staller** (~22–24 cyc VALU->SALU drain); never put inside hot loops |
| `v_add` / `v_mul` / `v_fma_f64` | `32.6–38.0` | **`13.10`** | **1/32-rate FP64**; linear contention past 4 waves/WGP |
| `v_wmma_f32_16x16x16_f16` | `34.04` | `13.60` (`0.0033/FMA`) | 4096 FMAs/inst (`120.3 FMAs/cyc/wave`) |
| `ds_load_b32` (clean / 32-way conflict) | `35.21 / 65.60` | `14.1 / 26.2` | Pad LDS strides to avoid bank conflicts (`+30.4 cyc`) |
| `s_load_b32` (K$ / L2) | `49.2 / 204.0` | `20 / 82` | Use SMEM for uniform descriptors & constants |
| `global_load_b32` (L0 / GL2 / DRAM) | `110 / 304 / 445–627` | `44 / 122 / 200` | Batch `>= 4` independent loads to hide ~3.5x latency |

Additional register-allocation rule:
- **VGPR 4-bank conflict:** Assigning all 3 inputs of a 3-source FMA to the
  same `vgpr % 4` bank adds **+16%** (`2.52 -> 2.93 cyc`). Modulo-4 bank
  coloring on hot FMA operands eliminates this stall cleanly.

---

## 3. Concrete Driver Optimizations for `xspe/src/isa/rdna/{kmd,pm4}.lisp`

1. **Use `AMDGPU_VM_MTYPE_DEFAULT (0x00)` instead of `MTYPE_NC (0x20)` on GFX11:**
   Cuts L0 V$ load latency by **33%** (`164.6 -> 110.4 cyc`, `91.2 -> 61.1 ns`)
   for GPU-cached buffers. Keep `MTYPE_UC (0x80)` strictly for host-coherent
   doorbells, timestamps, and DRAM-bypass probes.
2. **Always set `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID` for private BOs:**
   Eliminates `AMDGPU_CHUNK_ID_BO_HANDLES` (`ttm_eu_reserve_buffers`), saving
   `~1.3 us + 0.68 us * N_BO` per `AMDGPU_CS` ioctl.
3. **Add `PKT3_DMA_DATA` (`0x50`) to `pm4.lisp`:**
   Executes fills and copies directly on the compute ring (`0.88 us` at 4 KiB,
   `114.8 GB/s` in L2, `63.7 GB/s` in DRAM) with zero shader launch and zero
   SDMA ring switch.
4. **Add persistent `PKT3_WAIT_REG_MEM` (`0x3C`) doorbell support for `:rdna-apu`:**
   Cuts CPU->shader->CPU launch RTT from `40 us` (warm) / `141 us` (cold) down
   to **`1.10 us`**, using `CS_PARTIAL_FLUSH + PKT3_WRITE_DATA` for completion
   signaling (avoiding mid-ring `PKT3_RELEASE_MEM` EOP delays).
5. **Respect `hwreg(8)` (`PC_LO`) and GFX11 `NULL=124` / `M0=125`:**
   `hwreg(8)` provides 1-cycle position-independent PC reads on GFX1103;
   always use `124` for `NULL` in GFX11 `SMEM` and `s_waitcnt_*`.

---

## 4. `xspe` `tools/xcc` Integration (`patches/0001-xspe-xcc-clflush.patch`)

All probes (`trefi_probe`, `hedged_read`, `igpu_probe`, `igpu_trefi`,
`igpu_uarch`, `igpu_pipe`, `igpu_kmd_overhead`) compile cleanly with zero
warnings under `xspe`'s `tools/xcc` (including zero-runtime `--standalone`
static ELF64 binaries using `sys 54` `ioctl`, `sys 46` `mmap`, `sys 82`
`__rdtsc`, and our added `sys 84` `_mm_clflush` + `_mm_mfence`).
