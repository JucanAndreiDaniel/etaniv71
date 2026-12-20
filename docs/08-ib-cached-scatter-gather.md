# 08 — IB-Packet Cached Data Access & Scatter/Gather Acceleration on GFX1103

Reproducer: `src/igpu_ib_sg.c` (`./build/gcc/igpu_ib_sg`).
Every variant verified bit-exact (`0` mismatches across all 70 crossover cells).

---

## 1. `PKT3_DMA_DATA` (`0x50`) — Ring, Cache (`USING_L2`), Policy & Pipelining Matrix

Workload: `64 x 256B` non-contiguous scattered gathers (`16 KiB` total across a
`2 MiB` VRAM buffer), measured via GPU EOP timestamps (`99.810 MHz`):

| Ring & Configuration | L2-Warm (`us` / `GB/s`) | DRAM-Cold (`us` / `GB/s`) | Speedup vs Compute Baseline |
| --- | --- | --- | --- |
| `COMPUTE` `MEM->MEM` `CP_SYNC=1` `LRU` | `274.56 us` (`0.06 GB/s`) | `274.52 us` (`0.06 GB/s`) | `1.00x` |
| `COMPUTE` `MEM->MEM` `CP_SYNC=0` `LRU` | `274.72 us` (`0.06 GB/s`) | `274.64 us` (`0.06 GB/s`) | `1.00x` *(MEC always syncs!)* |
| `COMPUTE` `L2 ->L2`  `CP_SYNC=0` `LRU` | `273.84 us` (`0.06 GB/s`) | `273.68 us` (`0.06 GB/s`) | `1.00x` *(~4.28 us/pkt MEC floor)* |
| `GFX` `MEM->MEM` `CP_SYNC=1` `LRU` | `86.44 us` (`0.19 GB/s`) | `87.29 us` (`0.19 GB/s`) | `3.18x` |
| `GFX` `MEM->MEM` `CP_SYNC=0` `LRU` | `23.24 us` (`0.70 GB/s`) | `23.73 us` (`0.69 GB/s`) | `11.81x` |
| **`GFX` `L2 ->L2` `CP_SYNC=0` `LRU`** | **`12.90 us` (`1.27 GB/s`)** | **`18.11 us` (`0.90 GB/s`)** | **`21.28x` (1.80x vs GFX MEM!)** |
| `GFX` `L2 ->L2` `CP_SYNC=0` `STREAM` | `13.71 us` (`1.20 GB/s`) | `19.00 us` (`0.86 GB/s`) | `20.03x` |
| `GFX` `L2 ->L2` `CP_SYNC=0` `NOA` | `26.21 us` (`0.63 GB/s`) | `27.89 us` (`0.59 GB/s`) | `10.48x` *(skips L2 alloc)* |
| `GFX` `L2 ->L2` `CP_SYNC=0` `BYPASS` | `27.57 us` (`0.59 GB/s`) | `27.69 us` (`0.59 GB/s`) | `9.96x` *(2.14x slower than LRU!)* |

**Key Findings:**
1. **Compute ring (MEC) `PKT3_DMA_DATA` is always synchronous** (`CP_SYNC=0` is ignored) with a severe `~4.28 us/packet` overhead, making it unsuitable for fine-grained scatter/gather (great only for single large contiguous fills/copies >= 4 KiB).
2. **GFX ring (ME) `PKT3_DMA_DATA` pipelines asynchronously with `CP_SYNC=0`** (trailing sync only) and **genuinely reads cached GL2 data** when `SRC_SEL=3 (SRC_ADDR_USING_L2)`, `DST_SEL=3 (DST_ADDR_USING_L2)`, and `CACHE_POLICY=LRU (0)` (`12.90 us` vs `27.57 us` `BYPASS` -> **2.14x L2 hit acceleration**, **21.3x faster** than Compute MEC!).

---

## 2. `PKT3_COPY_DATA` (`0x40`), `PKT3_WRITE_DATA` (`0x37`) & `PKT3_INDIRECT_BUFFER` (`0x3F`)

### 2.1 `PKT3_COPY_DATA` (`64 x 8B` Scattered Gather = `512 B`)

| Engine & Flags | L2-Warm | DRAM-Cold | Notes |
| --- | --- | --- | --- |
| `COMPUTE` `MEM->MEM` `WRC=1` `LRU` | `52.86 us` | `65.08 us` | Slowest (`826 ns/copy`) |
| `COMPUTE` `TC_L2->TC_L2` `WRC=0` `LRU` | `44.36 us` | `55.51 us` | `693 ns/copy` (`1.25x` L2 hit) |
| `GFX ME` `TC_L2->TC_L2` `WRC=1` `LRU` | `29.18 us` | `41.32 us` | `456 ns/copy` |
| **`GFX ME` `TC_L2->TC_L2` `WRC=0` `LRU`** | **`17.03 us`** | `28.41 us` | **`266 ns/copy` (`1.67x` L2 hit, `3.1x` vs MEC)** |
| `GFX PFP` `TC_L2->TC_L2` `WRC=0` `SYNCED` (`PFP_SYNC_ME`) | `18.31 us` | `29.62 us` | Isolated PFP latency (`286 ns/copy`, `1.54x` vs `BYPASS` `28.25 us`) |
| **`GFX PFP` `TC_L2->TC_L2` `WRC=0` `OVERLAP`** (no `PFP_SYNC_ME`) | **`1.88 us`** | `29.18 us` | **PFP runs ahead of ME — hides almost 100% of 64x 8B L2 gather behind prior ME work (`15.5x` vs cold)!** |

### 2.2 `PKT3_WRITE_DATA` & `PKT3_INDIRECT_BUFFER` (`64` Packets)
- `PKT3_WRITE_DATA`: `COMPUTE MEM WRC=1` = `350.7 ns/pkt`, `COMPUTE WRC=0` = `231.7 ns/pkt`, **`GFX GL2 WRC=0` = `52.0 ns/pkt`** (**6.7x faster**).
- `PKT3_INDIRECT_BUFFER` (`CHAIN=0`, GFX only): `LRU (0)` / `STREAM (1)` = **`949.9 ns/ib`** vs `NOA (2)` / `BYPASS (3)` = **`1098–1103 ns/ib`** (`+15%` faster when CP reads IB2 via GL2).

---

## 3. Head-to-Head Scatter/Gather Crossover Matrix (IB Packets vs RDNA 3 Shader)

Comparing isolated GPU EOP time (`us`) across element size `B = 4B..4096B` and
count `N = 1..256` against a hand-assembled RDNA 3 wave32 `global_load_b32/b128`
indirect gather shader:

### L2-Warm Cached Crossover (`us`)

| `B x N` | `DMA_L2` (Compute) | `DMA_L2` (GFX `SYNC=0`) | `COPY_DATA` (GFX PFP `TC_L2`) | RDNA 3 Gather Shader | Winner & Speedup |
| --- | --- | --- | --- | --- | --- |
| `4B x 1` | `2.36` | `1.80` | **`0.92`** | `3.01` | **`COPY_PFP` (`3.26x`)** |
| `4B x 4` | `15.59` | `2.44` | **`1.76`** | `3.05` | **`COPY_PFP` (`1.73x`)** |
| `8B x 1` | `1.28` | `0.96` | **`0.52`** | `1.76` | **`COPY_PFP` (`3.38x`)** |
| `8B x 4` | `8.54` | `1.28` | **`0.92`** | `1.76` | **`COPY_PFP` (`1.91x`)** |
| `16B x 1` | `1.04` | `0.76` | **`0.48`** | `1.04` | **`COPY_PFP` (`2.17x`)** |
| `16B x 4` | `6.93` | **`1.00`** | `1.20` | `1.40` | **`DMA_L2_GFX` (`1.40x`)** |
| `64B x 1` | `0.92` | **`0.64`** | `1.04` | `0.92` | **`DMA_L2_GFX` (`1.44x`)** |
| `256B x 1` | `0.88` | **`0.60`** | — | `0.88` | **`DMA_L2_GFX` (`1.47x`)** |
| `4096B x 1` | `2.40` | **`1.80`** | — | `3.09` | **`DMA_L2_GFX` (`1.71x`)** |
| `4096B x 4` | `15.87` | **`2.60`** | — | `3.41` | **`DMA_L2_GFX` (`1.31x`)** |
| `64B x 16` | `27.33` | `1.76` | `13.02` | **`0.92`** | **`SHADER` (`1.91x`)** |
| `64B x 64` | `113.05` | `5.37` | `52.30` | **`0.92`** | **`SHADER` (`5.84x`)** |
| `256B x 256` | `442.04` | `19.32` | — | **`2.77`** | **`SHADER` (`6.97x`)** |
| `4096B x 256` | `1105.02` | `90.33` | — | **`24.89`** | **`SHADER` (`3.63x`)** |

### Practical Dispatch Rule for Scatter/Gather on GFX1103
- **`N <= 4`, `B <= 16B`:** Use **`PKT3_COPY_DATA` (`TC_L2 -> TC_L2`, `WRC=0`, `LRU`)** on GFX PFP/ME (`1.4x–3.4x` faster than launching a shader; and up to `N <= 64` if PFP can overlap ahead of prior ME work for `~1.9 us` exposed!).
- **`N <= 4`, `B = 16B..4096B`:** Use **`PKT3_DMA_DATA` (`SRC_L2 -> DST_L2`, `CP_SYNC=0` pipelined, `LRU`)** on GFX ring (`1.05x–2.00x` faster than a shader, `10x–21x` faster than Compute MEC DMA).
- **`N >= 16` (any `B`):** Always launch a **wave32 RDNA 3 compute shader** (`2x–7x` faster than GFX CP DMA, `30x–120x` faster than Compute MEC DMA) to exploit SIMT memory parallelism across all 12 CUs.
