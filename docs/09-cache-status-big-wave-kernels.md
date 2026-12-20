# 09 — Dynamic Cache/Uncached Status Switching for Big-Wave Kernels on GFX1103

Reproducer: `src/igpu_cache_waves.c` (`./build/gcc/igpu_cache_waves`).
Target cache hierarchy: `32 KiB` L0 V$ per CU (12 CUs / 6 WGPs), `256 KiB` GL1$,
**`2048 KiB` (`2 MiB`) shared GL2$**, unified LPDDR5/DDR5 (`~62–85 GB/s`).

---

## 1. Cost & Mechanics of Moving Cache/Uncached Status on a Live BO

Two Linux `amdgpu` mechanisms were benchmarked and verified at the hardware load-cycle level:

### 1.1 `AMDGPU_VA_OP_REPLACE` (In-Place PTE MTYPE Flip)
- `4 KiB` VRAM BO (`DEFAULT <-> UC`): **`5.71–5.93 us`** p50 (`min 5.03 us`)
- `256 KiB` VRAM BO: **`7.08–7.53 us`** p50
- `4 MiB` VRAM BO: **`16.05–16.11 us`** p50 (`min 13.89 us`)
- `16 MiB` VRAM BO: **`16.24–16.89 us`** p50 (`min 13.97 us`)
- **Hidden cost:** Because PTE updates take effect at CS submit boundaries, flipping cache status mid-pipeline via `VA_OP_REPLACE` forces splitting work into **two `AMDGPU_CS` + `WAIT_CS` rounds** (`+120–160 us` host wall penalty!).

### 1.2 Zero-Cost Dual-VA BO Aliasing (`AMDGPU_VA_OP_MAP` Same Handle Twice)
- **Verified 100% supported on Linux `amdgpu` + GFX1103!**
- Mapping the **same GEM BO handle** simultaneously at `va_cached` (`MTYPE_DEFAULT`) and `va_uncached` (`MTYPE_UC`) allows switching any buffer's cacheability in **`0 ns` (zero ioctl, zero split-CS)** — inside a single IB or even mid-kernel between two base SGPR pairs!

### 1.3 Critical GFX1103 Cache-Layer Interaction (Hardware Load Latency Proof)

Measured on the exact same `1 MiB` VRAM BO (`val = 0xdeadbeef`) via `HW_REG_SHADER_CYCLES`:

| Mapping / Alias PTE Flags | `global_load_b32 (glc=0)` | `global_load_b32 (glc=1)` | Architectural Meaning |
| --- | --- | --- | --- |
| `MTYPE_DEFAULT` (`0x00`) | **`92.0 cyc`** (L0 V$ hit) | **`232.0 cyc`** (GL2$ hit) | Fully cached L0 + GL1 + GL2 |
| **`MTYPE_UC` (`0x80`)** | **`92.0 cyc`** *(still hits L0!)* | **`351.0 cyc`** *(GL2 bypass -> DRAM!)* | **Bypasses GL2 completely while allowing L0 coalescing!** |
| `MTYPE_DEFAULT \| PAGE_NOALLOC` | `92.0 cyc` | `244.0 cyc` | Weak/ignored for GL2 eviction shielding on GFX1103 |
| `MTYPE_WC` (`0x40`) | `92.0 cyc` | `234.0 cyc` | Still reads through GL2 |

This single hardware property explains why `DualVA(MTYPE_UC)` outperforms both
`ISA(glc=1)` and `PAGE_NOALLOC` on big-wave mixed workloads!

---

## 2. Pure Big-Wave Streaming Kernels (`16 MiB`, `2048` Waves Across 12 CUs)

- **Write-only streaming fill (`16 MiB`, `global_store_b128`):**
  - `57.3–62.6 GB/s` (warm clocks) / up to `83.1 GB/s` (peak boost); `MTYPE_RW` (`62.1–62.6 GB/s`) and `ISA(slc=1)` (`+1–3%`) slightly edge out `DEFAULT`, while `MTYPE_CC`/`MTYPE_UC` stay within ~2–5% once fully saturated.
- **Streaming copy (`16 MiB R + 16 MiB W = 32 MiB`):**
  - `67.6–74.2 GB/s` (up to `85.1 GB/s` peak GTT boost); `MTYPE_RW` (`72.3 GB/s`), `MTYPE_WC`/`NC` (`71.1 GB/s`), and `ISA(glc/slc)` (`69.3–73.4 GB/s`) slightly beat `MTYPE_UC`/`CC` (`68.8–71.6 GB/s`) because contiguous streaming benefits from GL2 write-combining.

---

## 3. Big-Wave Mixed Hot-LUT + Streaming Kernel (Up to `1.79x` Speedup!)

Workload: `16..4096` waves streaming a `16 MiB` input, performing **8 lookups per
thread** into a shared **Hot LUT** (`256 KiB`, `1 MiB`, or `2 MiB`), and writing a
`16 MiB` streaming output:

### 3.1 Cache-Pollution Matrix (`2 MiB` Hot LUT + `16 MiB` In + `16 MiB` Out, `2048` Waves)

| Cache Configuration | GPU EOP Time | Speedup vs All-Cached | Why |
| --- | --- | --- | --- |
| All Cached (`PTE=DEFAULT`, `ISA=000`) | `1711.01 us` | `1.00x` | 32 MiB stream constantly evicts the 2 MiB LUT from GL2$ |
| All Uncached (`ISA=111`) | `2854.34 us` | `0.60x` | Destroys LUT locality |
| LUT=Cached, Stream=`ISA(glc=1)` | `1707.24 us` | `1.00x` | `glc=1` only skips L0, still thrashes GL2$ |
| LUT=Cached, Stream=`DualVA(PAGE_NOALLOC)` | `1722.19 us` | `0.99x` | `PAGE_NOALLOC` does not prevent GL2$ eviction on GFX1103 |
| LUT=Cached, Stream=`ISA(slc=1)` | **`1081.82 us`** | **`1.58x`** | `slc=1` marks stream lines evict-early in GL2$ |
| LUT=Cached, In=`DualVA(UC)`, Out=`DualVA(WC)` | `1430.32 us` | `1.20x` | `WC` writes still displace GL2$ lines |
| **LUT=Cached, Stream=`DualVA(MTYPE_UC)`** | **`975.21 us`** | **`1.75x–1.79x`** | **Zero-allocation GL2 bypass for stream, 100% GL2 pinned for LUT!** |

- When the Hot LUT is smaller (`256 KiB`), `DualVA(MTYPE_UC)` still delivers **`1.10x–1.14x`** (`673 -> 612 us`).
- At `1 MiB` LUT, both LUT (`1 MiB`) and the active streaming window fit inside `2 MiB` GL2$, so all selective modes match (`~714 us`).

### 3.2 Wave-Count Scaling (`2 MiB` LUT + `16 MiB` Stream, Constant Total Work)

| Waves | Loops/Wave | All-Cached | `ISA(slc=1)` | `DualVA(NOALLOC)` | **`DualVA(MTYPE_UC)`** |
| --- | --- | --- | --- | --- | --- |
| `16` | `2048` | `2281.7 us` | `1907.7 us` (`1.20x`) | `2271.5 us` (`1.00x`) | **`1752.5 us` (`1.30x`)** |
| `64` | `512` | `1794.0 us` | `1173.1 us` (`1.53x`) | `1793.1 us` (`1.00x`) | **`1049.5 us` (`1.71x`)** |
| `256` | `128` | `1716.1 us` | `1100.6 us` (`1.56x`) | `1714.8 us` (`1.00x`) | **`992.2 us` (`1.73x`)** |
| `1024` | `32` | `1773.8 us` | `1143.1 us` (`1.55x`) | `1780.7 us` (`1.00x`) | **`1028.4 us` (`1.72x`)** |
| `2048` | `16` | `1704.5 us` | `1080.4 us` (`1.58x`) | `1706.5 us` (`1.00x`) | **`972.5 us` (`1.75x`)** |
| `4096` | `8` | `1719.2 us` | `1080.1 us` (`1.59x`) | `1715.7 us` (`1.00x`) | **`968.7 us` (`1.77x`)** |

**Key Scaling Finding:** As wave occupancy scales from `16` -> `64` -> `4096` waves,
concurrent streaming waves thrash GL2 much more aggressively, pushing the
`DualVA(MTYPE_UC)` acceleration from **`1.30x`** up to **`1.77x–1.79x`** (beating
ISA `slc=1` by an additional **`+11–12%`**!).

---

## 4. Two-Phase Producer -> Consumer Dynamic Cache-Status Transition

| Working Set & Transition Strategy | GPU EOP Time | Total Host RTT | Notes |
| --- | --- | --- | --- |
| **1 MiB (fits in GL2):** Static `UC -> UC` (1 IB) | `357.20 us` | `408.01 us` | Consumer misses GL2 (`6.5x` slower GPU) |
| **1 MiB:** Static `DEFAULT -> DEFAULT` (1 IB) | **`55.27 us`** | **`119.08 us`** | Producer pre-warms GL2 for Consumer |
| **1 MiB:** `Dual-VA Alias (va_uc -> va_def, 1 IB)` | `80.11 us` | **`131.93 us`** | **2.06x faster host RTT** than `VA_OP_REPLACE` |
| **1 MiB:** `VA_OP_REPLACE (UC->DEF, 2 IBs + ioctl)` | `107.80 us` | `271.68 us` | Split-CS + ioctl overhead (`+140 us`) |
| **8 MiB (> GL2):** Static `UC -> UC` (1 IB) | `452.70 us` | `506.01 us` | Consumer misses GL2 (`2.7x` slower GPU) |
| **8 MiB:** Static `DEFAULT -> DEFAULT` (1 IB) | **`168.04 us`** | **`277.90 us`** | Baseline cached |
| **8 MiB:** `Dual-VA Alias (va_uc -> va_def, 1 IB)` | **`173.65 us`** | **`282.46 us`** | Matches Static DEFAULT; **1.56x faster host** than `VA_OP_REPLACE` |
| **8 MiB:** `VA_OP_REPLACE (UC->DEF, 2 IBs + ioctl)` | `201.10 us` | `441.93 us` | Split-CS + `VA_OP_REPLACE` penalty |

### Actionable Rules for Big-Wave Kernels on GFX1103
1. **Use Dual-VA Aliasing (`va_cached` + `va_uc`) instead of `AMDGPU_VA_OP_REPLACE`** whenever a buffer transitions between uncached/streaming and cached/reused phases: `0 ns` switch cost, works inside 1 IB, avoids `+140–160 us` split-CS overhead.
2. **Shield Hot Working Sets (`~1–2 MiB`) in GL2$ by moving streaming inputs/outputs to `DualVA(MTYPE_UC)`** (`1.75x–1.79x` speedup on `256–4096`-wave kernels) or, when aliasing isn't possible, tagging streaming `global_load`/`global_store` with **`slc=1`** (`1.58x–1.60x` speedup). Do **not** rely on `AMDGPU_VM_PAGE_NOALLOC` or `glc=1` alone for GL2 protection on GFX1103.
3. **Keep small (`<= 2 MiB`) Producer -> Consumer buffers `MTYPE_DEFAULT` in both phases** so the producer warms GL2 directly for the consumer (`55 us` vs `80 us`), and remember to emit `PKT3_ACQUIRE_MEM` (`TS_GCR_ALL_INV`) when switching an aliased BO between cached-write and uncached-read or vice versa.
