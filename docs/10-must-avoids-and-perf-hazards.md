# 10 — GFX1103 & Linux `amdgpu` Must-Avoids and Severe Performance Hazards

Consolidated catalog of empirically measured performance cliffs, stall traps,
and hang hazards on **AMD Radeon 780M (GFX1103 / Phoenix, 12 CUs / 6 WGPs /
24 SIMDs, 1024 VGPRs/SIMD32, 32 KiB L0 V$/CU, 256 KiB GL1$, 2 MiB GL2$, 4 TCC
blocks, Linux `7.3.9-hardened`, MES FW `0x96`)**.

Primary reproducer for Hazards 1–13: `src/igpu_hazards.c` (`./build/gcc/igpu_hazards`).
Cross-referenced hazards from earlier suites: `src/igpu_pipe.c`, `src/igpu_uarch.c`,
`src/igpu_kmd_overhead.c`, `src/igpu_ring_trap.c`, `src/igpu_ib_sg.c`, `src/igpu_cache_waves.c`.

---

## Severity Quick-Rank (Worst to Mildest)

| Rank | Hazard ("Must-Avoid") | Measured Penalty | Primary Fix |
| --- | --- | --- | --- |
| **1** | **Unlisted single-issue opcodes / MEC `INDIRECT_BUFFER(CHAIN=0)` / `RELEASE_MEM`+`WAIT_REG_MEM` loop** | **`~2050 ms` TDR hang + `-ETIME` ctx death** | Never emit unlisted single-issue ISA ops; use `CHAIN=1` on MEC; use `CS_FLUSH` + `WRITE_DATA` or `COPY_DATA(GPU_CLOCK_COUNT)` |
| **2** | **CPU linear readback from `VRAM` BAR or `CPU_GTT_USWC` mapped BO** | **`214x–429x` slower (`0.073 GB/s` vs `15.8–31.3 GB/s`)** | GPU-copy (`PKT3_DMA_DATA` / shader) into a cached WB `GTT` BO before CPU reads |
| **3** | **1 tiny dispatch per `AMDGPU_CS + WAIT_CS` (esp. cold 2 ms GFXOFF)** | **`30x–1200x` slower (`36.5–140.6 us` vs `0.12–3.4 us`)** | Batch `K=256..4096` dispatches/IB, or use a `WAIT_REG_MEM` trapped ring (`1.1–4.9 us`) |
| **4** | **Sparse 32-bit partial-line stores (`64B..128B` stride)** | **`63x–67x` slower (`2.2 GB/s` vs `147.8 GB/s`)** | Pack/coalesce stores via LDS or wave shuffle before writing global memory |
| **5** | **Under-filled Wave32 (`local_x < 32`, e.g. `local_x = 1`)** | **`2.0x–42.3x` slower (`4490 us` vs `106 us`)** | Always set `local_x` to a multiple of `32` (`32, 64, 128, 256`) |
| **6** | **Unnecessary `PKT3_ACQUIRE_MEM(GL2_WB_INV)` with dirty GL2$** | **`21x–41x` barrier stall (`31.9–44.3 us` vs `1.0 us`)** | Use `GL0_GL1_INV` (`0x380`, `1.0 us`) between GPU passes; reserve `GL2_WB_INV` for CPU handoff |
| **7** | **Unreduced global atomic hotspot (`65k` threads -> 1 address)** | **`24.9x` slower (`209.6 us` vs `8.1–8.4 us`)** | Reduce per-wave via DPP/`v_permlane16` and emit **1 atomic per wave32** |
| **8** | **COMPUTE (MEC) `PKT3_DMA_DATA` for fine-grained scatter/gather** | **`21.3x` slower than GFX DMA; `30x–120x` slower than shader** | Use GFX `COPY_DATA`/`DMA_DATA(L2, SYNC=0)` for `N<=4`; compute shader for `N>=16` |
| **9** | **Huge per-WG LDS (`32–64 KiB`) on 1-wave workgroups** | **`7.9x–15.5x` slower (`163–319 us` vs `20.5 us`)** | Use multi-wave workgroups (`128–256` threads) when allocating large LDS |
| **10** | **Trapping shared GFX Ring 0 with `WAIT_REG_MEM`** | **Hard-blocks ALL other GFX clients for full trap (`15+ ms`), ignores `PREEMPT`** | Trap one of the 4 Compute Rings (`0..3`) instead (cross-context isolated) |
| **11** | **FP64 (`v_fma_f64`) in hot VALU loops** | **`12.5x–15x` slower (`32.6–38.0 cyc` vs `2.5 cyc`)** | Avoid FP64 on RDNA 3 unless strictly required |
| **12** | **Uncoalesced lane stride (`64B..64 KiB`) + GTT 4 KiB TLB thrashing** | **`2.4x–8.5x` slower (plus `2.0x` extra GTT TLB penalty at 32 MiB)** | Coalesce adjacent lanes (`tid * 4/16`); place >8 MiB random-access tables in VRAM |
| **13** | **`VALU -> SALU` / `VALU -> VCC -> SALU` cross-pipe drain in hot loops** | **`10x–12x` slower (`27.1–29.2 cyc` vs `2.5 cyc`)** | Keep vector data in VGPRs; avoid `v_readfirstlane` / `v_cmp -> s_and vcc` inside loops |
| **14** | **50/50 lane-divergent `EXEC` split (`s_and_saveexec`/`s_xor`)** | **`1.95x` vs uniform, `3.61x` vs `v_cndmask_b32`** | Replace short divergent `if/else` with branchless `v_cndmask_b32` |
| **15** | **Zero-MLP serialized `global_load + s_waitcnt_vmcnt 0`** | **`3.51x` slower on 1 wave (`8.86` vs `2.52 us`)** | Issue `4–8` independent loads before `s_waitcnt_vmcnt` |
| **16** | **VGPRs exceeding `64` / `192` per wave (`1024` VGPRs/SIMD32)** | **`1.21x` (96) -> `1.90x` (192) -> `2.25x` (200–256 VGPRs)** | Keep latency-bound kernels `<= 64` VGPRs (16w/SIMD) or `<= 128` (8w/SIMD) |
| **17** | **32-way LDS bank conflicts (`tid * 128`) & quarter-rate `v_mul_lo_u32`** | **`1.86x` LDS (`65.6` vs `35.2 cyc`); `2.2x` MUL32 (`5.55` vs `2.5 cyc`)** | Pad LDS rows by +4B; replace `v_mul_lo_u32` with `v_lshl_add_u32` / `v_mul_u32_u24` |
| **18** | **All-cached big-wave streaming thrashing a `2 MiB` Hot LUT** | **`1.75x–1.79x` slower (`1719 us` vs `969 us`)** | Move streaming buffers to `DualVA(MTYPE_UC)` (`1.78x`) or tag ISA `slc=1` (`1.59x`) |
| **19** | **Power-of-two wave/loop stride aliasing (`16–64 KiB` on 4 TCCs)** | **`1.48x` slower (`60.4 us` vs `40.8 us` padded)** | Pad 2D row/wave strides by `+256B` (non-power-of-two) |
| **20** | **Concurrent high-FPS VCN 4.0 media load during DRAM-bound waves** | **`+19%` (enc) / `+24%` (dec) / `+52%` (enc+dec) DRAM copy slowdown (`-34%` GB/s)** | Schedule heavy VCN transcode/multi-stream decode away from DRAM-bound compute (ALU waves unaffected) |
| **21** | **Non-`VM_ALWAYS_VALID` BO lists, `MTYPE_NC` default, misaligned `b128`, `VA_OP_REPLACE` mid-frame, per-CS `SYNCOBJ_TIMELINE`/`sync_file` churn** | **`1.15x–2.2x` (`+0.68 us/BO`, `+33%` L0 lat, `+27%` copy, `+150 us` split-CS, `+3.5–4.9 us/fence`)** | Use `VM_ALWAYS_VALID`, `MTYPE_DEFAULT`, 16B alignment, Dual-VA aliasing, plain `AMDGPU_WAIT_CS` (or `SYNCOBJ_EVENTFD` for async loops) |

---

## Detailed Breakdown of Newly Probed Hazards (`src/igpu_hazards.c`)

### 1. Catastrophic CPU Readback on WC / USWC / VRAM BAR Mappings (`214x–429x`)
Measured on `4 MiB` linear CPU access (`Ryzen 7 7840U`):
- `GTT (CPU WB cached)`: write `4.36–9.01 GB/s`, read **`15.77–31.33 GB/s`** (`134–266 us`).
- `GTT (CPU_GTT_USWC)`: write `6.10–8.29 GB/s`, read **`0.073–0.074 GB/s`** (`56.8–57.3 ms`, **`214x–428x` slower**).
- `VRAM (WC BAR mapping)`: write `7.58–7.60 GB/s`, read **`0.073 GB/s`** (`57.5–57.6 ms`, **`217x–429x` slower**).
- **Must-Avoid:** Never read GPU outputs directly from `VRAM` or `CPU_GTT_USWC` on the CPU. Have the GPU copy results to a standard WB-cached `GTT` staging BO first.

### 2. Dirty-GL2 `PKT3_ACQUIRE_MEM(GL2_WB_INV)` Stall Explosion (`40.9x`)
`PKT3_ACQUIRE_MEM(GL0_GL1_INV)` stays flat at **`1.00–1.16 us`** regardless of dirty cache state, while `PKT3_ACQUIRE_MEM(GL2_WB_INV)` scales linearly with dirty GL2 bytes:
- `0 KiB` dirty: `1.28 us` (`1.3x`)
- `64 KiB` dirty: `2.08 us` (`2.1x`)
- `256 KiB` dirty: `5.89 us` (`5.9x`)
- `512 KiB` dirty: `11.26 us` (`11.2x`)
- `1024 KiB` dirty: `21.88 us` (`21.0x`)
- `2048 KiB` dirty (100% GL2): **`31.86 us` (`27.4x`)**
- `4096 KiB` written: **`44.28 us` (`40.9x`)**
- **Must-Avoid:** Never emit `GL2_WB_INV` (`0xC380`/`0xC381`) between GPU-to-GPU dispatches — GL2 is shared across all 12 CUs, so `GL0_GL1_INV` (`0x380`) is sufficient and **27x–41x faster**.

### 3. Sparse Partial-Line Stores (`66.7x`) & Misaligned `b128` (`1.27x`)
- **Sparse 32-bit stores** (`1 MiB` useful payload = `262,144` dwords across `2048` waves):
  - `4 B` stride (coalesced): **`7.09 us`** (`147.82 GB/s` effective)
  - `16 B` stride: `87.33 us` (`12.01 GB/s`, **`12.31x` slower**)
  - `64 B` stride: `447.65 us` (`2.34 GB/s`, **`63.11x` slower**)
  - `128 B` stride: **`473.42 us`** (`2.21 GB/s`, **`66.74x` slower**)
- **Misaligned `global_load_b128` / `global_store_b128`** (`16 MiB` copy):
  - `+0B / +0B`: `424.85 us` (`77.13 GB/s`, `1.00x`)
  - `+4B` load only: `444.60 us` (`73.70 GB/s`, `1.05x`)
  - `+4B` store only: `505.24 us` (`64.86 GB/s`, **`1.19x` slower**)
  - `+4B / +4B` or `+12B / +12B`: `538.8–540.4 us` (`60.6–60.8 GB/s`, **`1.27x` slower**)
- **Must-Avoid:** Never scatter-store 4-byte elements sparsely across distinct cache lines; coalesce via LDS/wave-shuffle first and keep `b128` stores 16-byte aligned.

### 4. Wave32 Underfill (`42.3x`) & CU/SIMD Tail Quantization
- **Constant `32,768` workitems** sweeping `local_x`:
  - `local_x = 32 / 64 / 128 / 256`: **`105.5–108.3 us`** (`1.00x`)
  - `local_x = 16`: `215.45 us` (`2.03x`), `local_x = 8`: `427.89 us` (`4.03x`), `local_x = 4`: `880.23 us` (`8.29x`), `local_x = 2`: `1886.62 us` (`17.76x`), **`local_x = 1`: `4490.29 us` (`42.26x` slower!)**.
- **Resident-slot tail effect (12 CUs / 24 SIMDs):**
  - `1..13` heavy 1-wave WGs: `97.9 us`; `24` WGs: `165.6 us`; `192` WGs (full `12 x 16` slots): `598.9 us`; **`193` WGs (+1 tail WG): `657.7 us` (`+58.8 us`, +9.8% latency for +0.5% work)**.
- **Must-Avoid:** Never dispatch `local_x < 32` or non-multiples of 32; avoid `N_waves = k * 192 + 1` on heavy low-iteration grids.

### 5. Global Atomic Hotspot Contention (`24.9x`)
`2048` waves (`65,536` threads x `4` `global_atomic_add_u32` = `262,144` atomics):
- All 65,536 threads -> 1 single address: **`209.64 us`** (**`24.9x` slower**).
- Spread across `16..2048` distinct 64B counters (no wave reduction): `53.2–58.5 us` (`6.3x–7.0x` slower).
- **Wave-reduced (1 lane/wave -> 1 single address OR 2048 counters):** **`8.14–8.42 us`** (`1.0x`).
- **Must-Avoid:** Never let all 32 lanes of a wave issue unreduced global atomics — reduce in-wave with DPP/`v_permlane16` (or `s_bcnt1_i32_b32` for ballot counts) and issue **1 atomic per wave32**.

### 6. LDS Occupancy Cliff (`15.5x`) & VGPR Occupancy Cliff (`2.25x`)
Measured on a `1024`-wave DRAM-latency-bound kernel:
- **LDS per 1-wave WG (`COMPUTE_PGM_RSRC2`):**
  - `0–2 KiB`: `20.4–20.6 us` (`1.00x`)
  - `4 KiB`: `28.3 us` (`1.38x`) -> `8 KiB`: `46.9 us` (`2.28x`) -> `16 KiB`: `85.6 us` (`4.16x`)
  - `32 KiB`: **`163.1 us` (`7.93x`)** -> **`48–64 KiB`: `317.2–319.2 us` (`15.52x` slower!)**.
- **VGPRs per wave (`COMPUTE_PGM_RSRC1` — proves `1024` VGPRs/SIMD32 on GFX1103!):**
  - `16..64` VGPRs (`16 w/SIMD`): flat **`20.5–20.8 us`** (`1.00x`)
  - `80` VGPRs (`12 w/SIMD`): `22.64 us` (`1.09x`) -> `96` (`10 w/SIMD`): `24.97 us` (`1.21x`)
  - `128` VGPRs (`8 w/SIMD`): `28.29 us` (`1.37x`) -> `192` (`5 w/SIMD`): `39.19 us` (`1.90x`)
  - **`200–256` VGPRs (`4 w/SIMD`): `46.41–46.49 us` (`2.25x` slower!)**.
- **Must-Avoid:** Never allocate `>= 8 KiB` LDS on a 1-wave workgroup (pack 4–8 waves per WG to share LDS), and keep memory-latency-bound shaders `<= 64` VGPRs (`16` waves/SIMD) — crossing `64 -> 80` VGPRs immediately cuts SIMD32 occupancy by 25%.

### 7. Uncoalesced Lane Stride (`8.5x`), UTCL2 GTT Page Cliff (`2.0x`), & Power-of-Two Aliasing (`1.48x`)
- **Lane stride (`1024` waves x 32 lanes x 16 loads):** `4–16 B` = `20.2 us` (`1.00x`), `64 B` = `28.6 us` (`1.41x`), `128 B` = `48.2 us` (`2.39x`), `1 KiB` = `111.8 us` (`5.53x`), `4 KiB` = `129.3 us` VRAM / `154.9 us` GTT (`6.4x–7.5x`), **`64 KiB` = `160.7 us` VRAM / `174.6 us` GTT (`7.96x–8.47x`)**.
- **UTCL1/UTCL2 4 KiB page-stride cliff (`512` waves):**
  - `16..256` pages (`<= 1 MiB`): `11.9–22.8 us` (VRAM == GTT).
  - `512` pages (`2 MiB`): jumps 5x (`107.1 us` VRAM / `126.4 us` GTT).
  - **`8192` pages (`32 MiB`): `1161.2 us` VRAM vs `2320.4 us` GTT (`2.00x` extra GTT TLB-walk penalty!)**.
- **Power-of-two wave/loop stride aliasing (4 TCC blocks):**
  - `16 KiB` / `64 KiB` power-of-two stride = `60.4 us` / `56.1 us` vs `+256B` padded = `40.8 us` / `37.8 us` (**`1.48x` slowdown**).
- **Must-Avoid:** Keep large (`> 8 MiB`) random/strided lookup tables in **VRAM** rather than fragmented GTT, coalesce lanes (`tid * 4/16`), and pad power-of-two 2D row/wave strides by `+256B`.

### 8. Lane Divergence (`3.61x`), Zero-MLP `vmcnt(0)` (`3.51x`), & MEC PM4 Hang Traps
- **50/50 lane-divergent `if/else` (`s_and_saveexec` + `s_xor`)**: `728.90 us` vs `373.75 us` uniform (`1.95x`) vs **`202.18 us` branchless `v_cndmask_b32` (`3.61x` faster than divergent!)**.
- **Zero-MLP serialized DRAM loads (`vmcnt 0` after every load)**: `8.86 us` (1 wave) vs `5.17 us` (2x), `3.33 us` (4x), **`2.52 us` (8x — `3.51x` faster)**.
- **MEC `PKT3_RELEASE_MEM` + immediate `PKT3_WAIT_REG_MEM` polling that timestamp:** triggers an **`~86 us` EOP stall** on idle pipes and **2-second TDR watchdog hangs** after compute dispatches. Use **`PKT3_COPY_DATA` (`SRC_SEL=9 GPU_CLOCK_COUNT`, `WR_CONFIRM=1`)** for top-of-pipe GPU timestamps and `CS_PARTIAL_FLUSH + PKT3_WRITE_DATA` for doorbell acknowledgments!
