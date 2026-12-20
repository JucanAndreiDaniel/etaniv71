# 04 — GFX11 Compute-Ring PM4 Packet Costs, Bubble-Reducers & Zero-IOCTL Doorbells

Reproducers: `src/igpu_probe.c`, `src/igpu_uarch.c` (Parts C, D, E),
`src/igpu_pipe.c` (Section 4). Packet builders: `include/tailslayer/ts_igpu.h`.

---

## 1. Individual PM4 Packet & Cache-Barrier Costs (EOP GPU Clock)

Measured on `AMDGPU_HW_IP_COMPUTE` ring 0 by bracketing `64–256` identical
packets between two `PKT3_RELEASE_MEM` (`BOTTOM_OF_PIPE_TS`, `DATA_SEL=3`,
`99.810 MHz` hardware clock) timestamps:

| PM4 Packet | Opcode / Flags | Measured Cost | `xspe` Barrier Mapping |
| --- | --- | --- | --- |
| `PKT3_NOP_1DW` | `0xFFFF1000` | `12.5–20.8 ns` | MEC CP fetch/decode floor |
| `PKT3_EVENT_WRITE (CS_PARTIAL_FLUSH)` | `0x46`, `0x0407` | `85.2–117.1 ns` | Empty-pipe compute drain (`:rdna-event-cs-flush`) |
| `PKT3_ACQUIRE_MEM (GL0+GL1 inv)` | `0x58`, `GCR=0x00000380` | `135.3–137.1 ns` | `:rdna-acquire-gl0-shader` |
| `PKT3_ACQUIRE_MEM (I$+GL0+GL1 inv)` | `0x58`, `GCR=0x00000381` | `136.5–147.8 ns` | Shader code + L0/L1 invalidation |
| `PKT3_WRITE_DATA` (1 dword) | `0x37`, `DST_SEL=5, WR_CONFIRM=1` | `234.2–633.7 ns` | CP direct memory write (scales with GTT/DRAM warmth) |
| `PKT3_ACQUIRE_MEM (GL2 WB+inv)` | `0x58`, `GCR=0x0000C380` | `251.1–1269.9 ns` | `:rdna-acquire-gl2` (251 ns clean; up to 1.27 us dirty L2) |
| `PKT3_ACQUIRE_MEM (ALL inv)` | `0x58`, `GCR=0x0000C381` | `251.1–345.0 ns` | Full cache invalidation |
| `PKT3_RELEASE_MEM` (EOP 64b TS) | `0x49`, `0x528, 0x60000000` | `803.4–814.0 ns` | `:rdna-release-host` |

**Note on `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID`:**
On GFX1103, allocating IB and target BOs with `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID`
and mapping IB BOs with `AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_EXECUTABLE`
eliminates per-submit `AMDGPU_CHUNK_ID_BO_HANDLES` chunks and avoids asynchronous
VA-update stalls.

---

## 2. Intra-IB Dispatch Bubble-Reducers (`64x` Minimal Wave32 Dispatches)

Comparing four PM4 emission strategies for `64` back-to-back `s_endpgm` wave32
dispatches inside a single IB (`src/igpu_uarch.c` Part D):

| Strategy | GPU EOP (`ns/disp`) | Speedup vs Naive | What Bubble Is Eliminated |
| --- | --- | --- | --- |
| **Naive:** full `SET_SH_REG` + `DISPATCH_DIRECT` + `CS_FLUSH` + `ACQUIRE_MEM(GL2_WB_INV)` | `693.8–3891.1 ns` | `1.00x` | Baseline (dirty L2 makes `GL2_WB_INV` dominate at 3.89 us!) |
| **Shadowed + GL0/GL1 inv:** `SET_SH_REG` once, `DISPATCH_DIRECT` + `CS_FLUSH` + `ACQUIRE(0x380)` | `464.0–990.0 ns` | `1.50x–3.93x` | Eliminates redundant SH register writes & L2 writeback |
| **Shadowed + `CS_FLUSH` only:** `SET_SH_REG` once, `DISPATCH_DIRECT` + `CS_FLUSH` | `335.6–705.7 ns` | `2.07x–5.51x` | Eliminates `ACQUIRE_MEM` cache-flush bubble |
| **Shadowed + NOSYNC:** `SET_SH_REG` once, `64x DISPATCH_DIRECT`, 1 trailing `CS_FLUSH` | **`156.5–211.0 ns`** | **`4.43x–18.44x`** | Eliminates per-dispatch wave-drain bubble (asymptotes to **`119.7 ns/disp`** at `K = 4096`) |

---

## 3. Zero-Shader Compute-Ring `PKT3_DMA_DATA` (`0x50`) Accelerator

Instead of switching to the separate `AMDGPU_HW_IP_DMA` (SDMA) ring (paying a
cross-ring semaphore/switch cost) or launching a copy/fill compute shader,
`PKT3_DMA_DATA` executes hardware-accelerated fills (`SRC_SEL=2`, `CP_SYNC=1`)
and copies (`SRC_SEL=0`, `CP_SYNC=1`) **directly inside the compute IB**:

| Transfer Size | Zero-Shader Fill (`PKT3_DMA_DATA`) | Zero-Shader Copy (`PKT3_DMA_DATA`) | Notes |
| --- | --- | --- | --- |
| `4 KiB` | `2.12–2.24 us` (`1.8–1.9 GB/s`) | **`0.88 us`** (`4.6 GB/s`) | Faster than launching a 1-wave shader! |
| `64 KiB` | `2.77–3.01 us` (`21.8–23.7 GB/s`) | `1.76 us` (`37.2 GB/s`) | L2-resident high-speed transfer |
| `256 KiB` | `6.81–7.05 us` (`37.2–38.5 GB/s`) | **`2.28–3.01 us` (`87.2–114.8 GB/s`)** | **Saturates L2 cache bandwidth (`114.8 GB/s`)!** |
| `1024 KiB` | **`16.47–18.56 us` (`56.5–63.7 GB/s`)** | **`16.83–18.39 us` (`57.0–62.3 GB/s`)** | **Saturates Phoenix LPDDR5/DDR5 DRAM bandwidth!** |

Verified with `0` byte mismatches across 1 MiB under both `gcc` and `xcc --standalone`.

---

## 4. Zero-IOCTL Userspace Doorbell (`PKT3_WAIT_REG_MEM`)

Abusing `PKT3_WAIT_REG_MEM` (`0x3C`, `mem_space=1`, `func=EQ (3)`,
`poll_interval=1`) inside a pre-submitted compute IB allows the CPU to trigger
arbitrary GPU shader dispatches via a single 32-bit release-store to uncached
GTT memory — **completely bypassing the Linux kernel `DRM_IOCTL_AMDGPU_CS` and
`WAIT_CS` syscalls** (`src/igpu_uarch.c` Part E):

| Launch Mechanism | Measured Round-Trip | Speedup vs `AMDGPU_CS + WAIT_CS` |
| --- | --- | --- |
| `AMDGPU_CS + WAIT_CS` ioctl (1 real shader, cold/mixed) | `180.04–313.61 us` | `1.0x` |
| `AMDGPU_CS + WAIT_CS` ioctl (1 noop shader, warm p50) | `39.98 us` | `4.5x` |
| `AMDGPU_CS` + CPU userspace spin on GTT sentinel (warm p50) | `20.90–35.34 us` | `5.1x–8.6x` |
| **`PKT3_WAIT_REG_MEM` doorbell -> `PKT3_WRITE_DATA` ack** | **`0.75–1.49 us`** | **`121x–418x`** |
| **`PKT3_WAIT_REG_MEM` doorbell -> REAL RDNA 3 SHADER (`0xc0de0001`) -> `CS_FLUSH` -> ack** | **`1.10–1.51 us`** | **`119x–285x`** |

### Critical Hardware Caveat: `PKT3_WAIT_REG_MEM` + `PKT3_RELEASE_MEM` Interaction

During `src/igpu_kmd_overhead.c` development, pairing `PKT3_WAIT_REG_MEM`
immediately with `PKT3_RELEASE_MEM` (`BOTTOM_OF_PIPE_TS`, `EVENT_INDEX=5`) in
a tight doorbell chain revealed a MEC pipeline interaction:
- `PKT3_WAIT_REG_MEM` -> **`PKT3_WRITE_DATA`** (CP ME path) completes in
  **`0.75–0.95 us`** with 100% reliability (`poll_interval = 1, 4, 10`).
- `PKT3_WAIT_REG_MEM` -> `PKT3_DISPATCH_DIRECT` -> `CS_PARTIAL_FLUSH` ->
  **`PKT3_WRITE_DATA`** completes in **`1.10–1.51 us`** with 100% reliability.
- In contrast, placing `PKT3_RELEASE_MEM` (`EVENT_INDEX=5`) inside a tight
  `PKT3_WAIT_REG_MEM` loop caused an **`~85 us` EOP flush delay** (and
  occasional watchdog stalls when chained back-to-back with `DATA_SEL=2`).
- **Rule for `xspe`:** In persistent `PKT3_WAIT_REG_MEM` doorbell rings, always
  use **`CS_PARTIAL_FLUSH` + `PKT3_WRITE_DATA` (`WR_CONFIRM=1`)** for userspace
  completion signaling rather than mid-ring `PKT3_RELEASE_MEM` EOP packets!
