# 07 — GFX1103 Ring Trap, Ring Scheduling & Ring Reset Costs

Reproducer: `src/igpu_ring_trap.c` (`./build/gcc/igpu_ring_trap [--test-reset]`).
Platform: AMD Radeon 780M (GFX1103, 12 CUs, 4 compute rings `0xf`, 1 GFX ring,
`compute_reset_mask: queue full`, `gfx_reset_mask: queue full`, MES FW `0x96`,
MEC FW `0x46`, ME FW `0x67`, Linux `7.3.9-hardened`).

---

## 1. KMD Ring Scheduling Costs (Baseline)

### 1.1 Context Lifecycle, Priority & Switching
- `AMDGPU_CTX_OP_ALLOC_CTX` + `FREE_CTX`: **`2.38 us`** p50 (`min 2.35 us`, `p99 20.23 us`).
- Unprivileged container priorities: `VERY_LOW`, `LOW`, `NORMAL` allowed; `HIGH` rejected (`-EACCES`).
- 2 contexts alternating on Compute Ring 0 (`N = 64`): **`39.75 us/sub`** vs **`40.00 us/sub`** single context (~0 us context-switch overhead on KMD compute queue).
- 2 contexts alternating on Compute Ring 0 & Ring 1: **`46.86 us/sub`** (`+7 us` cross-ring fence/wakeup tail).
- IB flags (`PREEMPT`, `EMIT_MEM_SYNC`, `TC_WB_NOT_INVALIDATE`): **`< 1 us`** measurable ioctl/RTT delta vs `flags = 0` (`39.0–41.1 us` Compute, `36.8–37.0 us` GFX).

### 1.2 Multi-IB Chunks in a Single `AMDGPU_CS` Ioctl (Compute Ring 0, Warm)

| IB Chunks / CS | `AMDGPU_CS` p50 | Total RTT p50 | Amortized RTT / IB |
| --- | --- | --- | --- |
| `1` | `5.44 us` | `36.54 us` | `36.54 us/IB` |
| `2` | `5.89 us` | `41.79 us` | `20.89 us/IB` |
| `4` | `6.49 us` | `52.34 us` | `13.08 us/IB` |
| `8` | `9.73 us` | `73.59 us` | `9.20 us/IB` |
| `16` | `14.70 us` | `119.85 us` | **`7.49 us/IB`** |

Each additional IB chunk adds `~0.6 us` inside `amdgpu_cs_ioctl()` and `~5.2 us` GPU+ring overhead, amortizing KMD scheduling down to `7.49 us/IB` at 16 chunks.

---

## 2. Userspace Ring Trap: Submitting Dynamic IBs Faster Than KMD Scheduling

Yes — holding a hardware ring open ("ring trap") with `PKT3_WAIT_REG_MEM` (`0x3C`)
allows CPU userspace to author **brand-new dynamic PM4 IBs** (arbitrary shader
dispatches, kernargs, or DMA commands) into uncached GTT memory (`MTYPE_UC`) and
trigger them with a single atomic store, bypassing `AMDGPU_CS` + `drm_sched` +
`WAIT_CS` completely:

| Dynamic IB Submission Mechanism | `min` | `p50` | `p99` | Verification | Speedup vs KMD (`36.54 us`) |
| --- | --- | --- | --- | --- | --- |
| KMD `AMDGPU_CS + WAIT_CS` (1 IB) | — | `36.54 us` | — | — | `1.0x` |
| **GFX Ring Trap -> Dynamic IB2 (`WRITE_DATA`)** (`WAIT_REG_MEM(PFP)` + `INDIRECT_BUFFER CHAIN=0, BYPASS`) | `3.22 us` | **`3.34 us`** | `8.33 us` | `64/64 PASS` | **`10.9x`** |
| **GFX Ring Trap -> Dynamic IB2 (RDNA 3 Shader)** | `2.95 us` | **`3.40 us`** | `17.48 us` | `64/64 PASS` | **`10.7x`** |
| **COMPUTE Ring Trap -> Dynamic Self-Chaining IB1 (RDNA 3 Shader)** (`INDIRECT_BUFFER CHAIN=1, BYPASS`) | `4.71 us` | **`4.93 us`** | `5.29 us` | `64/64 PASS` | **`7.4x`** |
| Graceful `PKT3_COND_EXEC` (`0x22`) Exit + Single-Ring Re-Arm | `61.23 us` | **`63.17 us`** | `72.82 us` | PASS | Amortized over N steps |
| **Dual-Ring Ping-Pong Handoff (Compute R0 -> pre-armed R1)** | `1.82 us` | **`1.93 us`** | `72.92 us` | PASS | **Hides 63 us re-arm!** |

### Critical GFX11 Hardware Constraints Discovered
1. **GFX vs Compute `PKT3_INDIRECT_BUFFER` (`0x3F`) Split:**
   - **GFX ring (PFP):** supports BOTH `CHAIN=0` (nested IB2 call/return) and `CHAIN=1`. Parking **PFP** (`WAIT_REG_MEM` bit 8 = `1`) guarantees PFP does not prefetch the dynamic IB2 before the CPU finishes writing it.
   - **COMPUTE ring (MEC):** **does NOT support `CHAIN=0` (nested IB2)** — emitting `CHAIN=0` inside a compute IB immediately hangs the MEC queue until TDR reset. However, **`CHAIN=1` (tail-chaining IB1 -> IB1)** works 100% reliably (`64/64 PASS`, `4.93 us` p50), enabling an arbitrary-length dynamic userspace compute command ring!
2. **Watchdog-Safe Infinite Trapped Rings:**
   - Because Linux `amdgpu` enforces a `~2000 ms` watchdog timer per submitted job, an unbounded ring trap must exit and re-arm periodically (e.g., every `100–500 ms`).
   - Using `PKT3_COND_EXEC` (`0x22`) allows clean instant drain + re-arm in `63.17 us`, and **ping-ponging across Compute Ring 0 and Compute Ring 1** cuts the handoff stall to **`1.93 us`**.

---

## 3. Ring Trap Contention & Cross-Ring Isolation (15 ms Held Trap)

| Held Trap (ctx A, 15 ms) | Concurrent Probe (ctx B) | `AMDGPU_CS` | Total RTT | Behavior |
| --- | --- | --- | --- | --- |
| Compute Ring 0 | Compute Ring 0 (same) | `41.7 us` | `3.69 ms` | **Non-blocking** (`drm_sched` load-balances KCQs across 4 compute rings) |
| Compute Ring 0 | Compute Ring 1 (other) | `42.3 us` | `1.99 ms` | **Independent** |
| Compute Ring 0 | GFX Ring 0 (other) | `42.9 us` | `1.96 ms` | **Independent** (`237.5 us` without thread-spawn jitter) |
| GFX Ring 0 | Compute Ring 0 (other) | `29.9 us` | **`224.6 us`** | **Completely independent** |
| GFX Ring 0 | GFX Ring 0 (same) | `24.2 us` | **`15.58 ms`** | **BLOCKED (single GFX HW queue serialized)** |
| GFX Ring 0 | GFX Ring 0 (`IB_FLAG_PREEMPT`) | `25.7 us` | **`15.29 ms`** | **STILL BLOCKED (`PREEMPT` cannot preempt CP `WAIT_REG_MEM`)** |

**Rule:** Never trap the single shared **GFX Ring 0** if other graphics/display/compute clients share it; trap one of the **4 Compute Rings (`0..3`)** instead so other contexts continue unhindered.

---

## 4. Hardware Wave Trap (`s_trap`) & Watchdog Ring Reset Costs

### 4.1 `s_trap 1` (`SOPP` `0x10`) Without Trap Handler (`TBA=0, TMA=0`)
- Unlike unlisted single-issue illegal opcodes (which stall the wave until watchdog reset), **`s_trap 1` with `TBA=0/TMA=0` does NOT hang or reset the ring**:
  - Pre-stamp `0x57524150` and post-stamp `0xaffe0001` both completed cleanly (`rc=0`, `ctx_state=0x0`).
  - Measured execution cost: **`9` shader cycles** (`~3.3 ns @ 2.7 GHz`).

### 4.2 Watchdog + MES Per-Queue Soft Ring Reset (Stuck `PKT3_WAIT_REG_MEM`)

| Metric | Compute Ring 0 Reset | GFX Ring 0 Reset |
| --- | --- | --- |
| Other-IP probe during hang | GFX R0: **`237.5 us`** (`rc=0/0`) | Compute R0: **`144.9 us`** (`rc=0/0`) |
| **Total watchdog + reset wall time** | **`2068.50 ms`** (`2000 ms` TDR + **`68.5 ms`** reset) | **`2047.06 ms`** (`2000 ms` TDR + **`47.1 ms`** reset) |
| `AMDGPU_WAIT_CS` return | `-ETIME` (`errno=62`) | `-ETIME` (`errno=62`) |
| `CTX_QUERY_STATE2` (guilty ctx) | `0x5` (`RESET \| GUILTY`, `VRAMLOST=0`) | `0x5` (`RESET \| GUILTY`, `VRAMLOST=0`) |
| `CTX_QUERY_STATE2` (innocent ctx) | `0x1` (`RESET`, `GUILTY=0`, `VRAMLOST=0`) | `0x1` (`RESET`, `GUILTY=0`, `VRAMLOST=0`) |
| Guilty ctx subsequent submit | Permanently poisoned (`-ETIME`) | Permanently poisoned (`-ETIME`) |
| **VRAM sentinel survival** | **INTACT (`0x55aa1234 0xcafe5678`)** | **INTACT (`0x55aa1234 0xcafe5678`)** |
| **Fresh-context recovery on reset ring** | **`116.26 us`** (`CTX_ALLOC` + IB + `WAIT_CS`) | **`159.21 us`** (`CTX_ALLOC` + IB + `WAIT_CS`) |

GFX1103 + MES FW `0x96` executes a true **per-queue soft reset** (`~47–69 ms`
actual reset time after the `2000 ms` watchdog expires), preserving 100% of VRAM
and keeping all other IP rings running uninterrupted, with `< 160 us` fresh-context
recovery.
