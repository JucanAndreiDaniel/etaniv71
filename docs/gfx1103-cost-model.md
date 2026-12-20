# AMD Phoenix / Radeon 780M (GFX1103, RDNA 3 APU) Cost Model & Microarchitecture Notes for xspe

Empirical hardware measurements collected directly over Linux `amdgpu` DRM ioctls,
raw compute-ring PM4 indirect buffers, and hand-assembled GFX11 wave32 compute
shaders (`src/igpu_probe.c`, `src/igpu_trefi.c`, `src/igpu_uarch.c`,
`src/trefi_probe.c`, `src/benchmark/`), compiled with both `gcc 14.2` and
`xspe`'s `tools/xcc --standalone` (zero libdrm, Mesa, Vulkan, ROCm, or glibc).

These numbers are intended to calibrate `xspe`'s `src/isa/rdna/cost.lisp`
(`:rdna-apu` pass-host model and a future `phoenix-rdna` / `gfx1103` opcode cost
model) as well as `src/isa/rdna/{kmd,pm4}.lisp` submission strategy.

---

## 1. Hardware & Test Platform

- **CPU:** AMD Ryzen 7 7840U (Zen 4, family 25 model 116, 8C/16T, TSC 3.294 GHz)
- **iGPU:** AMD Radeon 780M (Phoenix, PCI `1002:15bf`, `AMDGPU_FAMILY` 148, GC `11.0`, rev 9, ext_rev `0x0a`, `AMDGPU_IDS_FLAGS_FUSION = 1`)
- **Compute geometry:** 12 CUs (6 WGPs), wave32, 4 compute rings (`available_rings = 0xf`), IB alignment `32/32` bytes
- **Clocks:** Constant GPU realtime clock `99.810 MHz` (`10.02 ns/tick`, quantized in 4-tick = `40.08 ns` steps on `MSG_RTN_GET_REALTIME`); measured shader clock during ALU loops `~1.78–1.81 GHz`
- **Memory:** Unified APU DRAM (`512 MiB` CPU-visible VRAM carveout, `15,693 MiB` GTT)
- **OS / Runtime:** Linux `7.3.9-hardened` inside an unprivileged Docker container (`/dev/dri/renderD128` `rw-rw-rw-`, no preallocated hugetlb, unprivileged `/proc/self/pagemap`)

---

## 2. Undocumented & Architectural GFX1103 Register / Message Audit

Measured via `src/igpu_uarch.c` (Part A), reading `s_getreg_b32 hwreg(id, 0, 32)`
across `id = 0..63` and `s_sendmsg_rtn_b64` across `0x80..0x8F` (skipping `0x84`
`SAVE_WAVE`) with a pre-filled `0xa5a5a5a55a5a5a5a` sentinel in destination SGPRs.

### 2.1 `S_GETREG_B32` (`hwreg(0..63)`)

- **5-bit ID decode (bit-5 aliasing):** All `29/29` static registers at `hwreg(id + 32)` returned identical values to `hwreg(id)`. GFX1103 hardware ignores bit 5 of the 6-bit `hwreg` ID field.
- **User-readable live-ticking registers:**
  - `hwreg(7)` — Live instruction-buffer / wave status (`0x18000000 -> 0x78000000 -> 0x04000000`).
  - `hwreg(8)` — **Live wave `PC_LO`** (`0x10080088 -> 0x100802c8 -> 0x100804cc`, exact byte offset of the executing `s_getreg_b32` instruction inside `code_bo`). Useful for zero-overhead self-relocating / position-independent RDNA 3 shaders without passing `shader_va` in kernargs.
  - `hwreg(29)` — **Live 20-bit `HW_REG_SHADER_CYCLES`** (`0x00005bd8 -> 0x00006965 -> 0x00008045`), single-cycle read latency.
- **Notable static / per-wave registers:**
  - `hwreg(1) = 0x000003c0` (`MODE`: FP_DENORM=`0x3c`, f32 denorms flushed)
  - `hwreg(2) = 0x00010000` (`STATUS`)
  - `hwreg(5) = 0x0000103c`, `hwreg(6) = 0x000001fc` (GPR/LDS allocation)
  - `hwreg(15) = 0x20001000` (`SH_MEM_BASES`)
  - `hwreg(18)`, `hwreg(19)` — Per-wave dynamic values (varying across dispatches, e.g. `0x6f80e4e4`, `0x00006ae8`)
  - `hwreg(23) = 0x20000a01`, `hwreg(24) = 0x071f0110` (`WAVE_HW_ID1` / `WAVE_HW_ID2` — moved from GFX10's `4/5` to `23/24`)
  - `hwreg(27)` — Per-wave varying status (`0x00132250` / `0x0080fe7e`)
  - `hwreg(28) = 0x00000603` — Constant across all runs and waves (undocumented in public user shader guides; consistent with 6 WGPs / GFX1103 config or fixed hardware constant)

### 2.2 `S_SENDMSG_RTN_B64` (`0x80..0x8F`, excluding `0x84`)

- `0x80` (`MSG_RTN_GET_DOORBELL`): returns `0x5` (active hardware queue doorbell ID).
- `0x81`, `0x82`, `0x85`, `0x87`: overwrite destination SGPR pair with `0` (valid messages returning 0 on unconfigured trap/DDID/SE-AID state).
- `0x83` (`MSG_RTN_GET_REALTIME`): returns live 64-bit `99.810 MHz` constant-frequency GPU clock, advancing in 4-tick (`~40 ns`) quanta.
- `0x86` and `0x88..0x8F`: **confirmed hardware no-ops** — leave destination SGPR sentinel `0xa5a5a5a55a5a5a5a` completely unmodified (without pre-initialization they expose stale SGPR data, which must not be mistaken for RNG/clock output).

---

## 3. GFX1103 Instruction & Memory Hierarchy Costs

Measured on 1 wave32 (`sclk ~ 1.78–1.81 GHz`, 64x unrolled loops, `src/igpu_uarch.c` Part B).

### 3.1 ALU Latency, Dual-Issue (`VOPD`), and `s_delay_alu`

| Instruction / Pattern | Measured (`cyc/inst`) | Effective (`cyc/op`) | Notes |
| --- | --- | --- | --- |
| `s_add_u32` (dependent chain) | `2.67–2.73` | `2.67` | SALU forwarding latency |
| `s_add_u32` (4-way independent) | `1.91–1.95` | `1.91` | Single-wave SALU issue throughput |
| `v_add_nc_u32` (4-way indep) | `5.78–12.66` | `5.78–12.66` | Sensitive to single-wave issue/DPM slot |
| `v_add_nc_u32` (dep chain) | `14.30` (warm) | `14.30` | RAW stall / replay without hint |
| `v_add_nc_u32` (dep + `s_delay_alu VALU_DEP_1`) | `8.37` (warm) | `8.37` | **1.71x faster** on warm boost when hint avoids replay |
| `v_fmac_f32` (4-way indep) | `5.06–16.54` | `5.06–16.54` | Single-issue baseline |
| `VOPD v_dual_fmac_f32 :: v_dual_fmac_f32` | `4.53–15.34` | `2.26–7.67` | **2.16x–2.24x** real dual-issue op throughput |
| `VOPD v_dual_add_f32 :: v_dual_add_nc_u32` | `4.06–15.51` | `2.03–7.76` | **2.13x–2.85x** mixed float+int dual-issue |

**Takeaway for `xspe`'s RDNA 3 backend:**
- Packing independent VALU ops into `VOPD` (`v_dual_*`) consistently delivers **>2.1x** throughput per operation on GFX1103 and should be priced at **~0.47x** the cost of two separate VOP2 instructions in `phoenix-rdna`.
- Emitting `s_delay_alu` on dependent single-wave VALU chains cuts dependent latency from `14.3` to `8.4` cycles (`1.71x`) when the CU is boosted.

### 3.2 Memory Hierarchy & `AMDGPU_VM_MTYPE_*` Discovery

| Path | Measured Latency | Wall Time | Notes |
| --- | --- | --- | --- |
| SMEM K$ hit (`s_load_b32`, `MTYPE_DEFAULT`) | `49.2 cyc` | `27.9 ns` | Fastest scalar constant path |
| SMEM L2 hit (`s_load_b32 glc dlc`) | `204.0 cyc` | `114.4 ns` | Scalar L2 miss-through-K$ |
| VMEM L0 V$ hit (`global_load_b32`, `MTYPE_DEFAULT=0`) | `110.4–126.3 cyc` | `61.1–70.9 ns` | **33% faster than `MTYPE_NC`!** |
| VMEM `MTYPE_NC (0x20)` (`global_load_b32`, `glc=0`) | `138.4–164.6 cyc` | `77.7–91.2 ns` | Extra coherency penalty on GFX1103 |
| VMEM GL2 hit (`global_load_b32 glc`, `MTYPE_DEFAULT`) | `304.1–326.2 cyc` | `170.7–178.9 ns` | Bypasses L0 V$ |
| VMEM DRAM VRAM (`global_load_b32 glc slc dlc`, `MTYPE_UC`) | `444.9–604.6 cyc` | `247.9–338.8 ns` | Uncached VRAM carveout DRAM |
| VMEM DRAM GTT (`global_load_b32 glc slc dlc`, `MTYPE_UC`) | `627.0–758.5 cyc` | `351.5–423.6 ns` | Uncached GTT system DRAM |
| 4x batched L0 V$ (`MTYPE_DEFAULT`, distinct 64B lines) | `32.7–36.6 cyc/ld` | `18.3–20.2 ns/ld` | Pipelining hides L0 latency (~3.5x) |
| 4x batched DRAM UC (`MTYPE_UC`, distinct 64B lines) | `172.0–173.7 cyc/ld` | `96.4–97.4 ns/ld` | Pipelining hides DRAM latency (~3.5x) |

**Key findings for `xspe/src/isa/rdna/kmd.lisp`:**
1. **`AMDGPU_VM_MTYPE_DEFAULT (0x00)` vs `AMDGPU_VM_MTYPE_NC (0x20)`:** On GFX1103, mapping GPU-cached BOs with `AMDGPU_VM_MTYPE_DEFAULT` (`0`) instead of `AMDGPU_VM_MTYPE_NC` (`0x20`) reduced single-load L0 hit latency from `164.6 cyc (91.2 ns)` to `110.4 cyc (61.1 ns)` (**33% faster**).
2. **`s_clause`:** On 1-wave 4x loads, `s_clause(3)` showed ~`1–7%` variance (minor benefit on DRAM UC `172.0` vs `173.7 cyc/ld`, slight overhead on L0 hits under single-wave execution); primary benefit of `s_clause` is multi-wave arbitration fairness rather than single-wave latency.

---

## 4. DRAM Refresh (`tREFI`) & Tail-Latency Findings (CPU + iGPU)

- **CPU `clflush` (`trefi_probe`):** Median DRAM load `100.2 ns` (`gcc`) / `120.2 ns` (`xcc`), `p99.9 = 351–471 ns` (DDR5/LPDDR5 `tRFC`), wide peak at `2.02 us` (`tREFI/2`).
- **CPU 2-channel hedged reads (`hedged_read`, `--channel-bit 8`):**
  - `gcc`: `single_quiet` p99.99 `8516 ns` -> `hedged_quiet` p99.99 `681 ns` (**12.5x** reduction, 66.6% paired).
  - `xcc`: `single_quiet` p99.99 `8937 ns` -> `hedged_quiet` p99.99 `691 ns` (**12.9x** reduction, 63.2% paired); `single_stress` p99.99 `12715 ns` -> `hedged_stress` p99.99 `912 ns` (**13.9x** reduction).
- **iGPU-native RDNA 3 `igpu_trefi` (85-dword GFX11 wave32 shader):**
  - **VRAM vs GTT on Phoenix APU:** VRAM carveout BOs experience periodic `~14.3 us` (`~1428` RT ticks) stalls (~73 events per 100k probes) from DCN display/scanout arbitration. **GTT BOs had ZERO `>=10 us` stalls** and are strictly cleaner for DRAM refresh studies on APUs.
  - **DPM clock drift:** Single-wave dispatches running >60–80 ms allow SMU to shift SCLK/FCLK mid-run, inflating static-threshold spike counts. Using `--capture-all` (single-pass capture with local 9-sample median detrending) + `--clock realtime` (constant `99.810 MHz` crystal) completely eliminates DPM artifacts.
  - **Measured peaks (unbiased `[1.0..16.0 us]` wide scan):**
    - `gcc/igpu_trefi --domain gtt --capture-all`: single highest peak at **`3.88 us`** (fine histogram **`3.89 us`**, **0.3% deviation** from DDR5/LPDDR5 `3.90 us` `tREFI`).
    - `xcc/igpu_trefi_standalone --domain gtt --capture-all`: single highest peak at **`1.98 us`** (fine histogram **`1.96 us`**, matching `tREFI / 2 = 1.95 us` Fine-Granularity / Same-Bank Refresh).

---

## 5. PM4 Packet Costs & Dispatch Bubble-Reducers

Measured directly on `AMDGPU_HW_IP_COMPUTE` ring 0 via hardware `PKT3_RELEASE_MEM`
EOP timestamps (`src/igpu_uarch.c` Parts C, D, E).

### 5.1 Individual PM4 Packet & Barrier Costs

| PM4 Packet | Measured EOP Cost | Notes / `xspe` Barrier Mapping |
| --- | --- | --- |
| `PKT3_NOP_1DW` (`0xFFFF1000`) | `12.5–20.8 ns` | CP fetch/parse floor |
| `PKT3_EVENT_WRITE (CS_PARTIAL_FLUSH)` | `85.2–117.1 ns` | Empty-pipe flush (`:rdna-event-cs-flush`) |
| `PKT3_ACQUIRE_MEM (GL0+GL1 inv 0x380)` | `135.3–137.1 ns` | `:rdna-acquire-gl0-shader` |
| `PKT3_ACQUIRE_MEM (I$+GL0+GL1 0x381)` | `136.5–147.8 ns` | Instruction + L0/L1 inv |
| `PKT3_WRITE_DATA` (1 dword, `WR_CONFIRM=1`) | `234.2–633.7 ns` | Depends on GTT/DRAM target warmth |
| `PKT3_ACQUIRE_MEM (GL2 WB+inv 0xC380)` | `251.1–1269.9 ns` | `:rdna-acquire-gl2` (scales with dirty L2 lines) |
| `PKT3_RELEASE_MEM (EOP 64-bit TS)` | `803.4–814.0 ns` | `:rdna-release-host` |

### 5.2 Intra-IB Dispatch Bubble-Reducers (64x minimal wave32 dispatches)

| Strategy | GPU EOP (`ns/disp`) | Speedup | Bubble Eliminated |
| --- | --- | --- | --- |
| Naive (full `SET_SH_REG` + `CS_FLUSH` + `GL2_WB_INV`) | `693.8–3891.1 ns` | `1.00x` | Baseline (dirty L2 makes GL2 WB dominate) |
| State-shadowed + `CS_FLUSH` + `GL0_GL1_INV` | `464.0–990.0 ns` | `1.50x–3.93x` | Eliminates redundant SH regs & GL2 WB |
| State-shadowed + `CS_FLUSH` only | `335.6–705.7 ns` | `2.07x–5.51x` | Eliminates `ACQUIRE_MEM` stalls |
| State-shadowed + **NOSYNC** (pipelined back-to-back) | **`156.5–211.0 ns`** | **`4.43x–18.44x`** | Eliminates inter-dispatch wave drain bubble |

### 5.3 Zero-IOCTL Userspace Doorbell (`PKT3_WAIT_REG_MEM`)

Abusing `PKT3_WAIT_REG_MEM` (`0x3C`, `mem_space=1, func=EQ, poll_interval=1`) on
a pre-submitted persistent compute IB lets the CPU trigger GPU shaders by writing
a single 32-bit word in uncached GTT memory — **completely bypassing the Linux
`DRM_IOCTL_AMDGPU_CS` and `WAIT_CS` syscalls**:

| Launch Mechanism | Measured Round-Trip | Speedup vs `CS+WAIT_CS` |
| --- | --- | --- |
| `AMDGPU_CS` + `WAIT_CS` ioctl (1 real shader) | `180.04–313.61 us` | `1.0x` |
| `AMDGPU_CS` + CPU userspace spin on sentinel (no `WAIT_CS`) | `35.34–161.51 us` | `1.1x–8.9x` |
| **`PKT3_WAIT_REG_MEM` doorbell -> `WRITE_DATA` ack** | **`0.75–1.49 us`** | **`121x–418x`** |
| **`PKT3_WAIT_REG_MEM` doorbell -> REAL RDNA 3 SHADER -> `CS_FLUSH` -> ack** | **`1.10–1.51 us`** | **`119x–285x`** |

**Implication for `xspe` (`:rdna-apu`):**
- Standard `AMDGPU_CS + WAIT_CS` imposes a `~60–310 us` host launch tax (`:launch-cost 14000` in `cost.lisp` is optimistic for synchronous 1-op submits).
- Dropping `WAIT_CS` in favor of a GTT sentinel spin cuts synchronous RTT to `~35 us`.
- Using a persistent `PKT3_WAIT_REG_MEM` ring buffer (where the CPU patches the next pre-allocated IB slot's `USER_DATA` / `DISPATCH_DIRECT` parameters and rings a 32-bit GTT doorbell) collapses CPU->GPU->CPU shader launch latency to **`1.10 us`**, making even tiny (<100-item) console GPU draws/dispatches profitable to offload on unified-memory APUs!

---

## 6. Submission Stride Scaling (IB Batching & In-Flight Ring Depth)

### 6.1 Intra-IB Batching Stride (`K = 1 .. 16,384` nosync dispatches in 1 IB)

| Batch `K` | IB Size | Host Total | Host Amortized | GPU EOP Amortized | Throughput |
| --- | --- | --- | --- | --- | --- |
| `1` | `128 B` | `59.3 us` | `59.33 us/disp` | `1162.2 ns/disp` | `0.9 M/s` |
| `8` | `256 B` | `60.0 us` | `7.51 us/disp` | `265.5 ns/disp` | `3.8 M/s` |
| `32` | `736 B` | `74.4 us` | `2.33 us/disp` | `157.8 ns/disp` | `6.3 M/s` |
| `128` | `2.6 KiB` | `81.3 us` | `0.63 us/disp` | `130.9 ns/disp` | `7.6 M/s` |
| `512` | `10.3 KiB` | `133.4 us` | `0.26 us/disp` | `122.3 ns/disp` | `8.2 M/s` |
| `2048` | `41.1 KiB` | `320.8 us` | `0.16 us/disp` | `120.6 ns/disp` | `8.3 M/s` |
| **`4096`** | **`82.0 KiB`** | **`618.8 us`** | **`0.15 us/disp`** | **`119.7 ns/disp`** | **`8.4 M/s`** |
| `8192` | `164.1 KiB` | `1279.8 us` | `0.16 us/disp` | `120.5 ns/disp` | `8.3 M/s` |
| `16384` | `327.9 KiB` | `2884.1 us` | `0.18 us/disp` | `154.2–169.6 ns/disp` | `5.9–6.5 M/s` |

- **MEC front-end floor:** `~120 ns/dispatch` (`~215 SCLK cycles` at 1.80 GHz = **8.4 M dispatches/sec**).
- **Optimal batch knee:** `K = 256..4096` dispatches per IB amortizes the `~60 us` kernel submit+wait overhead to **<20% of wall time** (`0.15–0.26 us/disp`), with `K = 16,384` (328 KiB IB) still executing cleanly without hitting IB size limits (slight bump from `120` to `154–170 ns` once the IB exceeds the 256 KiB L2/prefetch footprint).

### 6.2 In-Flight `AMDGPU_CS` Submit Stride (`N = 1 .. 256`, 1 Ring vs 4 Rings)

- **Kernel enqueue floor:** `~16.5–18.0 us/submit` (`gcc`) and `~28.4–31.5 us/submit` (`xcc --standalone`) per `DRM_IOCTL_AMDGPU_CS` call when the ring is not full.
- **Peak pipelined submit rate:**
  - `1 compute ring`: peaks at **`46.9–54.0 k submits/sec`** (`N = 32..64`, and up to `53.7 k/s` at `N = 256` when draining quickly), but exhibits sudden scheduler credit stalls (`110–115 us/sub` enqueue spikes) at `N = 64..256` whenever the single `drm_sched` hw submission queue fills.
  - `4 compute rings` (`rings = 0xf` round-robin): stays stall-free through `N = 128` (`17.6–18.4 us/sub` enqueue) and avoids 1-ring credit collapse at `N = 256` (`23.2–29.8 us/sub` enqueue), though waiting across all 4 ring fences adds cross-ring completion tail (`~26–66 us/sub` total).
- **Optimal stride rule for `xspe`:** Always maximize **intra-IB batching (`K`)** first (reaches **8.4 M dispatches/sec**), and keep in-flight `AMDGPU_CS` depth at **`N = 4..32`** per ring (or switch to a persistent `PKT3_WAIT_REG_MEM` userspace doorbell IB for low-latency interactive frames).

---

## 7. Suggested `:rdna-apu` / `phoenix-rdna` Calibration Values for `xspe`

Normalized to `10 ns` = `1` unit (matching `xspe`'s `src/isa/rdna/cost.lisp` relative scale where `:rdna-acquire-gl0-shader = 12` corresponds to `~135 ns`):

```lisp
;; Measured GFX1103 (Radeon 780M Phoenix APU) barrier & launch calibration
;; Scale: ~11 ns / unit
:barriers
  ((:rdna-event-cs-flush     :cost 10  :domains (:compute))       ; measured  85-117 ns
   (:rdna-acquire-gl0-shader :cost 12  :domains (:shader))        ; measured 135-137 ns
   (:rdna-acquire-gl2        :cost 25  :domains (:color :depth :texture :shader :vertex :copy)) ; 251 ns clean / up to 1270 ns dirty
   (:rdna-release-host       :cost 74  :domains (:host))          ; measured 803-814 ns (EOP TS)
   (:rdna-dispatch-nosync    :cost 11  :domains (:compute))       ; measured 120 ns MEC floor
   (:rdna-doorbell-launch    :cost 100 :domains (:host :compute)) ; measured 1.10 us WAIT_REG_MEM -> shader -> ack
   (:rdna-cs-spin-launch     :cost 3200 :domains (:host))         ; measured 35.3 us AMDGPU_CS + spin
   (:rdna-cs-wait-launch     :cost 16000 :domains (:host)))       ; measured 180 us AMDGPU_CS + WAIT_CS
```
