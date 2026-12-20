# 14 — GFX1103 Cache Invalidation Hazards, Benefits & Cross-Ring Parallel Planning

Reproducer: `src/igpu_inval_plan.c` (`./build/gcc/igpu_inval_plan`).
Hardware: AMD Radeon 780M (GFX1103, 12 CUs, `2 MiB` GL2$, 4 compute rings `0xf`,
Linux `7.3.9-hardened`).

---

## 1. Complete Surgical `PKT3_ACQUIRE_MEM` (`GCR_CNTL`) Cost & GL2 Preservation Matrix

Measured on `1.5 MiB` dirty VRAM data in GL2$ followed immediately by a `glc=1`
read of that same `1.5 MiB` (bypasses L0 V$ so post-read bandwidth directly proves
GL2$ hit `~410 GB/s` vs DRAM miss `~76 GB/s`):

| `GCR_CNTL` Mode | Clean Barrier | `1.5 MiB` Dirty Barrier | Post-Read `1.5 MiB` | GL2 Kept? |
| --- | --- | --- | --- | --- |
| `NOP` (no barrier) | `0.64 us` | `2.16 us` | `4.37 us` (`360 GB/s`) | **YES** |
| `GLI_INV` (I$ only) | `0.64 us` | `0.92 us` | `3.89 us` (`405 GB/s`) | **YES** |
| `GLK_INV` (K$ only) | `0.56 us` | `0.96 us` | `3.85 us` (`409 GB/s`) | **YES** |
| `GLV_INV` (L0 V$ only) | `0.52 us` | `0.96 us` | `3.81 us` (`413 GB/s`) | **YES** |
| `GL1_INV` (GL1$ only) | `0.48 us` | `0.88 us` | `3.85 us` (`409 GB/s`) | **YES** |
| **`GL0+GL1_INV` (`0x0380`)** | **`0.52 us`** | **`0.88 us`** | **`3.81 us` (`413 GB/s`)** | **YES** |
| **`GL2_WB` only (`0x8000`, NO INV!)** | `0.64 us` | `16.67 us` | **`3.73 us` (`422 GB/s`)** | **YES (CLEAN + HOT!)** |
| `GL2_INV` only (`0x4000`, NO WB/DISCARD) | `0.64 us` | `1.36 us` | **`38.83 us` (`41 GB/s`)** | **HAZARD! (`2x` worse than WB+INV)** |
| **`GL2_DISCARD` (`0x2000` / `0x6000`)** | `0.64 us` | **`1.04 us`** | `20.12 us` (`78 GB/s`) | Dropped cleanly (0 WB!) |
| `GL2_WB+INV` (`ALL`, `SEQ=PAR/FWD/REV`) | `0.64–0.68 us` | `16.67–16.91 us` | `20.32–20.76 us` (`76–77 GB/s`) | **NO (EVICTED)** |

### Cross-`AMDGPU_CS` KMD Implicit Invalidation (`Section 1B`)
- `flags = 0`: `20.72 us` (`75.9 GB/s`) -> GL2 evicted
- `flags = AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE (0x08)`: **`20.76 us` (`75.8 GB/s`)** -> **still evicted!**
- `flags = AMDGPU_IB_FLAG_EMIT_MEM_SYNC (0x40)`: `20.64 us` (`76.2 GB/s`) -> GL2 evicted
- **Rule:** On GFX1103 Linux `amdgpu`, `TC_WB_NOT_INVALIDATE` does **not** prevent KMD from invalidating GL2 between `AMDGPU_CS` jobs. Hot GL2 working sets only survive **within a single IB** or inside a **persistent trapped ring (`docs/07`)**.

---

## 2. Where Invalidations Are **MOST HAZARDOUS**

1. **Per-Pass `GL2_WB+INV (ALL)` Inside a Hot Multi-Pass GL2 Pipeline (`5.94x` Slowdown!):**
   - `8` passes over `1.5 MiB` hot GL2 data (`Section 3A`):
     - No barrier: **`24.41 us`** (`1.00x`)
     - `GL2_WB` only (`0x8000`) every pass: **`26.65 us`** (`1.09x`)
     - `GL0+GL1_INV` (`0x0380`) every pass: `31.42 us` (`1.29x`)
     - **`GL2_WB+INV` (`0xC380`) every pass:** **`144.92 us` (`5.94x` slower!)**
2. **Unscoped `ALL GL2_WB+INV` When Flushing a Small Output Next to a Hot LUT (`5.8x` Collateral Hit!):**
   - Flushing `4 KiB`–`512 KiB` of dirty `Buf B` using `ALL` nukes an untouched `1.5 MiB` Hot `Buf A` from **`3.29 us` (`479 GB/s`)** down to **`19.16 us` (`82 GB/s`)** (`Section 2`).
3. **Naive Cross-Ring Parallel `ALL GL2_WB+INV` While Another Ring Reads GL2 (`0.66x` — 50% SLOWER Than Serial!):**
   - Because GL2$ is shared across all 4 compute rings, running an unscoped `ALL GL2_WB+INV` on Ring 1 while Ring 0 reads `1.5 MiB` hot `Buf A` (`Section 4C`) shoots Ring 0's active lines out of GL2 mid-flight (`43.20 us` vs `28.69 us` serial = **`0.66x`**!).
4. **`GL2_INV` Without `GL2_WB` or `GL2_DISCARD` on Dirty Lines (`0x4000`):**
   - Leaves dirty lines in an invalid/writeback collision path, cutting the next `1.5 MiB` read in half to **`38.83 us` (`41 GB/s`)** vs `20.12 us` (`78 GB/s`) for `GL2_DISCARD` (`Section 1A`).
5. **Splitting GL2-Hot Passes Across Separate `AMDGPU_CS` Submits:**
   - Implicit KMD GL2 invalidation causes a `5.6x–8.5x` bandwidth drop (`413–654 GB/s -> 76 GB/s`).

---

## 3. Where Invalidations Are **LESS HAZARDOUS** (Safe Surgical Options)

1. **`GL0+GL1_INV` (`0x0380`) / `GLV_INV` (`0x0100`) / `GLK_INV` (`0x0080`) / `GLI_INV` (`0x0001`):**
   - Costs only **`0.52–0.96 us`** (even with `1.5 MiB` dirty GL2$) and preserves **100% of GL2$ (`413 GB/s`)**. Use for all GPU-to-GPU producer->consumer barriers within 1 IB!
2. **`GL2_WB` Without `GL2_INV` (`0x8000`):**
   - Publishes dirty lines to DRAM for CPU/VCN while **keeping all lines clean & resident in GL2$ (`3.73 us`, `422 GB/s` on next GPU pass!)** — `5.6x` faster subsequent GPU read than `GL2_WB+INV`, and near-free (`1.09x`) on clean passes.
3. **Range-Scoped `GL2_WB+INV` (`GL2_RANGE = 2`, `COHER_BASE = va >> 8`, `COHER_SIZE = bytes >> 8`):**
   - Verified 100% CPU-visible across `4 KiB`, `64 KiB`, `256 KiB`, and `512 KiB` (`Section 2`), with identical flush latency (`0.64–6.57 us`) while **preserving 100% of untouched `1.5 MiB` Hot `Buf A` at `3.29–3.37 us` (`467–479 GB/s` vs `82 GB/s` for `ALL` — `5.8x` faster!)**.

---

## 4. Where Invalidation / Discard Is Actively **BENEFICIAL** (`-11.0%` Faster Total Time!)

**`GL2_DISCARD | GL2_INV` (`0x6000`) on Dead `2 MiB` Dirty Scratch Before a Streaming Read (`Section 3B`):**
When a producer leaves `2 MiB` of **dead** dirty temporary scratch in GL2$ and the next kernel streams `16 MiB` from DRAM:

| Strategy Before `16 MiB` Streaming Read | Barrier | `16 MiB` Read | Total Time | Delta vs No Inval |
| --- | --- | --- | --- | --- |
| Leave `2 MiB` dirty scratch (no inval) | `0.48 us` | `218.54 us` | `219.02 us` | `0.0%` *(sync dirty evictions!)* |
| Explicit `GL2_WB+INV` (ALL) | `19.28 us` | `194.09 us` | `213.33 us` | `-2.6%` |
| **`GL2_DISCARD\|INV` (ALL, `0x6000`)** | **`0.76 us`** | **`194.17 us`** | **`194.89 us`** | **`-11.0%` (1.12x faster!)** |
| **`GL2_DISCARD\|INV` (RANGE `2 MiB`)** | `2.24 us` | `194.29 us` | **`196.53 us`** | **`-10.3%` (1.11x faster!)** |

- Dropping dead dirty GL2 tags via `GL2_DISCARD` takes **`0.76–2.24 us`** and eliminates `2 MiB` of wasted DRAM writebacks during the next kernel's cacheline allocations, delivering a **`10–11%` net wall-time speedup** (even larger — up to **`-28%`** — at lower/mid memory clocks!).

---

## 5. Cross-Ring Parallel Invalidation Plans (Ring 0 Work || Ring 1 Async Invalidate)

Synchronizing Compute Ring 0 and Compute Ring 1 via uncached GTT semaphores
with **`WAIT_REG_MEM(func=GE 0x15)`** (always use `GE`, never `EQ`, to prevent
multi-frame run-ahead deadlocks!):

### Plan A — Overlap `GL2_WB` / `GL2_WB_INV` on Ring 1 Behind Ring 0 ALU Waves (`Section 4A`)
- Serial 1-Ring (`Produce 2 MiB -> GL2_WB_INV -> ALU`): `546.68 us` (`18.80 us` flush + `527.72 us` ALU).
- **Parallel 2-Ring (`R0 ALU || R1 GL2_WB`):** **`519.99 us`** (`-4.9%`, saved `26.7 us`).
- **Parallel 2-Ring (`R0 ALU || R1 GL2_WB_INV`):** **`508.33 us`** (`-7.0%`, saved `38.4 us` — **100% of the `18.8 us` flush completely hidden behind Ring 0 ALU!**).

### Plan B — 8-Frame Double-Buffered Pipeline (`Buf A / Buf B`, Ring 0 Produce+ALU || Ring 1 Async Flush, `Section 4B`)
- Serial 1-Ring (`ALL GL2_WB_INV` each frame): `1061.98 us` (`1.00x`)
- Serial 1-Ring (`RANGE GL2_WB_INV` each frame): `999.18 us` (`1.06x`, saved `62.8 us`)
- **Parallel 2-Ring (`R1 RANGE GL2_WB_INV || R0 ALU`):** **`893.22 us` (`1.19x` faster, saved `168.8 us`)**
- **Parallel 2-Ring (`R1 ALL GL2_WB || R0 ALU`):** **`844.28 us` (`1.26x` faster, saved `217.7 us`!)**

### Plan C — Overlap `RANGE GL2_WB_INV(Buf B)` on Ring 1 Behind Ring 0 GL2-Hot `Buf A` Reads (`Section 4C`)
- Serial 1-Ring (`ALL GL2_WB_INV(B) -> 4x Read(A)`): `28.69 us` (`1.00x`)
- Parallel 2-Ring (`R1 ALL GL2_WB_INV || R0 4x Read(A)`): **`43.20 us` (`0.66x` — AVOID!)**
- **Parallel 2-Ring (`R1 RANGE GL2_WB_INV(B) || R0 4x Read(A)`):** **`12.66 us` (`2.27x` faster than Serial, `3.41x` faster than Parallel-ALL!)**

### Golden Rules for Invalidation Planning on GFX1103
1. **GPU -> GPU inside 1 IB:** use **`GL0+GL1_INV` (`0x0380`, `0.88 us`)** — never touch GL2.
2. **GPU -> CPU/VCN while GPU still reuses the buffer:** use **`GL2_WB` without `INV` (`0x8000`)** (or offload `GL2_WB` onto Compute Ring 1 while Ring 0 runs ALU -> **`1.26x`** across 8 frames).
3. **GPU -> CPU/VCN on a small output while another hot buffer stays in GL2$:** use **`RANGE`-scoped `GL2_WB_INV` (`GL2_RANGE=2`)**, optionally on Ring 1 in parallel with Ring 0 GL2-hot compute -> **`2.27x` faster** (`479 GB/s` preserved vs `82 GB/s` nuked).
4. **Dead temporary scratch in GL2$ before a streaming/DRAM phase:** explicitly emit **`GL2_DISCARD | GL2_INV` (`0x6000`, `0.76 us`)** to drop dirty tags without DRAM writeback -> **`10–28%` net speedup**!
5. **Never run unscoped `ALL GL2_WB_INV` on Ring 1 while Ring 0 is doing GL2-hot memory work** (`0.66x` slowdown); always scope parallel flushes with `GL2_RANGE=2` or pair `ALL GL2_WB` strictly with ALU-bound Ring 0 phases.
