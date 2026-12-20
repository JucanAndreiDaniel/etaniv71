# 05 — Linux `amdgpu` Kernel Submission Overhead (Under Docker) & Stride Scaling

Reproducers: `src/igpu_kmd_overhead.c`, `src/igpu_uarch.c` (Parts F1 & F2).

---

## 1. Docker Container & Seccomp-BPF Syscall Baseline

Measured from `/proc/self/status` inside the container:
- `CapEff: 0000000000000000` (unprivileged)
- `NoNewPrivs: 1`
- **`Seccomp: 2`, `Seccomp_filters: 1`** (active BPF filter evaluated on every syscall!)

### Raw Syscall & Lightweight DRM IOCTL Latencies (`N = 2000`)

| Call | `gcc` (glibc + vDSO) `min / p50 / p99` | `xcc --standalone` (raw `syscall`) `min / p50 / p99` | Overhead Attribution |
| --- | --- | --- | --- |
| `clock_gettime(MONOTONIC)` | `10 / 20 / 21 ns` | `931 / 952 / 1152 ns` | glibc uses vDSO; `xcc --standalone` issues raw Linux `syscall(228)` + seccomp-bpf |
| `getpid()` | `530 / 541 / 671 ns` | `1162 / 1733 / 1953 ns` | **~540 ns** raw Linux syscall + Docker seccomp-bpf filter (`xcc` includes `clock_gettime` syscall) |
| `DRM_IOCTL_VERSION` | `981 / 1012 / 1032 ns` | `1572 / 1613 / 1694 ns` | **~470 ns** DRM core `drm_ioctl()` dispatch on top of syscall+seccomp |
| `AMDGPU_INFO(TIMESTAMP)` | `2765 / 3647 / 4749 ns` | `3897 / 4298 / 7053 ns` | **~2.6 us** `amdgpu` KMD ioctl + MMIO register read |

**Docker takeaway:** The Docker seccomp-bpf filter + kernel syscall entry/exit
costs **`~0.54 us`** per syscall (~10% of an `AMDGPU_CS` ioctl). For
`xcc --standalone`, adding a vDSO `clock_gettime` fast path would save `~0.93 us`
per timestamp call, though GPU-side timing uses hardware clocks directly.

---

## 2. Four-Stage End-to-End Linux Submission Decomposition (`src/igpu_kmd_overhead.c`)

Synchronizing CPU `CLOCK_MONOTONIC` to the GPU's `99.810 MHz` MEC EOP clock
(within `~0.4 us` via warm `RELEASE_TS` visibility bracketing) isolates every
stage of a minimal 1-shader compute submission (`N = 128`):

### 2.1 Warm Back-to-Back Submissions (`gcc` vs `xcc --standalone`)

| Stage | Warm + `WAIT_CS` (`gcc` p50) | Warm + `WAIT_CS` (`xcc` p50) | Warm + CPU Spin (`gcc` p50) | Warm + CPU Spin (`xcc` p50) |
| --- | --- | --- | --- | --- |
| **1. `AMDGPU_CS` ioctl() in kernel** | **`5.55 us`** (`min 5.16`) | **`6.12 us`** (`min 5.82`) | **`5.79 us`** (`min 5.11`) | **`5.98 us`** (`min 5.73`) |
| **2a. Post-ioctl -> GPU IB start** (`drm_sched` + ring + doorbell + MEC fetch) | **`12.63 us`** | **`13.86 us`** | **`11.89 us`** | **`13.93 us`** |
| **2. Total Submit enter -> GPU IB start** | **`18.18 us`** (`min 14.33`) | **`19.98 us`** (`min 15.77`) | **`17.68 us`** (`min 13.68`) | **`19.91 us`** (`min 15.88`) |
| **3. Actual GPU IB exec** (1 noop shader + flush + EOP) | **`3.29 us`** (`min 2.48`) | **`3.05 us`** (`min 3.01`) | **`2.52 us`** (`min 2.24`) | **`3.01 us`** (`min 2.48`) |
| **4. GPU EOP -> Host completion** (IRQ+`WAIT_CS` vs GTT spin) | **`18.43 us`** (`min 15.38`) | **`18.20 us`** (`min 10.36`) | **`~0.4 us`** (spin visibility) | **`~0.4 us`** (spin visibility) |
| **TOTAL CPU -> GPU -> CPU RTT** | **`39.98 us`** (`min 33.30`) | **`41.02 us`** (`min 33.35`) | **`20.90 us`** (`min 15.90`) | **`22.46 us`** (`min 18.50`) |

### 2.2 Cold Submissions After `2 ms` Idle (`SECTION 2C`: GFXOFF / C-State Wakeup)

| Stage | Cold `2 ms` Idle (`gcc` p50 / p99) | Cold `2 ms` Idle (`xcc` p50 / p99) | Delta vs Warm |
| --- | --- | --- | --- |
| **1. `AMDGPU_CS` ioctl() in kernel** | **`10.97 us` / `26.26 us`** | **`12.40 us` / `34.62 us`** | **+5.4 to +6.3 us** (cold caches + sched) |
| **2. Submit enter -> GPU IB start** | **`119.30 us` / `231.63 us`** | **`122.37 us` / `222.53 us`** | **+101 to +102 us (GFXOFF / SMU wake!)** |
| **3. Actual GPU IB exec** | `2.24 us` / `3.57 us` | `2.24 us` / `3.53 us` | Unchanged |
| **4. GPU EOP -> `WAIT_CS` return (IRQ)** | **`18.93 us` / `48.51 us`** | **`45.26 us` / `118.91 us`** | +0.5 to +27 us (CPU C-state wake) |
| **TOTAL Cold CPU -> GPU -> CPU RTT** | **`140.60 us` / `247.44 us`** | **`163.36 us` / `283.17 us`** | **+101 to +122 us (+3.5x–4.0x!)** |

### Key Kernel Overhead Breakdown Conclusions

1. **Where the `40 us` warm submit RTT goes:**
   - `~0.54 us` (**1.4%**): Docker seccomp-bpf + syscall entry/exit
   - `~5.01 us` (**12.5%**): `amdgpu_cs_ioctl()` in kernel (parsing, entity push)
   - `~12.63 us` (**31.6%**): Linux `drm_sched` kthread wakeup + ring packet emit + doorbell + MEC IB fetch
   - `~3.29 us` (**8.2%**): Actual GPU execution
   - `~18.43 us` (**46.1%**): GPU EOP IRQ + kernel fence signal + `AMDGPU_WAIT_CS` waitqueue wakeup!
   - **91.8% of a warm single-dispatch submission (and 98.4% of a cold submission!) is Linux kernel driver, scheduler, IRQ, and GFXOFF overhead.**
2. **Clock-Domain Caveat Discovered:**
   On Phoenix, `AMDGPU_INFO_TIMESTAMP` (RLC refclock register) and
   `PKT3_RELEASE_MEM` (MEC EOP timestamp) both tick at `99.810 MHz` but carry a
   constant **`53.017 s` (`5,291,703,863` ticks)** offset from each other
   (accumulated across GFXOFF/suspend cycles). Never mix RLC and MEC timestamps
   without calibrating their offset first.

---

## 3. Per-BO Kernel Reservation Overhead (`AMDGPU_CHUNK_ID_BO_HANDLES`)

Measuring `ioctl(DRM_IOCTL_AMDGPU_CS)` duration as a function of non-`VM_ALWAYS_VALID`
BOs passed in `AMDGPU_CHUNK_ID_BO_HANDLES` (`ttm_eu_reserve_buffers` +
`dma_resv` locking, `gcc` p50):

| BO List Entries | `AMDGPU_CS` `min` | `AMDGPU_CS` `p50` | `AMDGPU_CS` `p99` | Marginal Cost |
| --- | --- | --- | --- | --- |
| `0` (`VM_ALWAYS_VALID` only, 1 chunk) | `5.16–6.28 us` | **`5.55–7.05 us`** | `9.01 us` | Baseline (zero reservation walk) |
| `1` BO | `7.71 us` | `8.36 us` | `11.69 us` | `+1.3 us` chunk + list setup |
| `2` BOs | `8.57 us` | `9.28 us` | `12.29 us` | `+0.92 us` |
| `4` BOs | `9.79 us` | `10.50 us` | `17.52 us` | `+0.61 us/BO` |
| `8` BOs | `12.42 us` | `13.59 us` | `19.76 us` | `+0.77 us/BO` |
| `12` BOs | `13.31 us` | **`15.37 us`** | `22.01 us` | **`~0.68 us/BO`** linear scaling |

**Rule for `xspe`:** Allocate every private GPU BO with
`AMDGPU_GEM_CREATE_VM_ALWAYS_VALID` to save `~1.3 us + 0.68 us * N_BO` on every
single kernel submission.

---

## 4. `AMDGPU_HW_IP_COMPUTE` vs `AMDGPU_HW_IP_GFX` Ring Overhead (`NOP IB`)

| Ring | `cs_ioctl` p50 (`gcc` / `xcc`) | `cs + wait_cs` p50 (`gcc` / `xcc`) | Notes |
| --- | --- | --- | --- |
| `AMDGPU_HW_IP_COMPUTE` | `5.42 us` / `5.98 us` | `33.04 us` / `33.74 us` | 4 async compute rings (`0xf`) |
| `AMDGPU_HW_IP_GFX` | `5.31 us` / `5.90 us` | `31.94 us` / `31.73 us` | Virtually identical (`~1.1 us` lower IRQ tail) |

---

## 5. How Far Can We Take Submission Strides? (`src/igpu_uarch.c` Parts F1 & F2)

### 5.1 Intra-IB Batching Stride (`K = 1 .. 16,384` Nosync Dispatches in 1 IB)

| Batch `K` | IB Bytes | Host Total | Host Amortized | GPU EOP Amortized | GPU Dispatch Rate |
| --- | --- | --- | --- | --- | --- |
| `1` | `128 B` | `59.3 us` | `59.33 us/disp` | `1162.2 ns/disp` | `0.9 M/s` |
| `4` | `192 B` | `59.2 us` | `14.81 us/disp` | `360.7 ns/disp` | `2.8 M/s` |
| `16` | `416 B` | `65.3 us` | `4.08 us/disp` | `192.9 ns/disp` | `5.2 M/s` |
| `64` | `1.3 KiB` | `66.8 us` | `1.04 us/disp` | `140.3 ns/disp` | `7.1 M/s` |
| `256` | `5.2 KiB` | `112.7 us` | `0.44 us/disp` | `125.6 ns/disp` | `8.0 M/s` |
| `512` | `10.3 KiB` | `133.4 us` | `0.26 us/disp` | `122.3 ns/disp` | `8.2 M/s` |
| `2048` | `41.1 KiB` | `320.8 us` | `0.16 us/disp` | `120.6 ns/disp` | `8.3 M/s` |
| **`4096`** | **`82.0 KiB`** | **`618.8 us`** | **`0.15 us/disp`** | **`119.7 ns/disp`** | **`8.4 M/s` (MEC peak!)** |
| `8192` | `164.1 KiB` | `1279.8 us` | `0.16 us/disp` | `120.5 ns/disp` | `8.3 M/s` |
| `16384` | `327.9 KiB` | `2884.1 us` | `0.18 us/disp` | `154.2–169.6 ns/disp` | `5.9–6.5 M/s` (past L2 IB footprint) |

- **MEC hardware floor:** **`119.7 ns/dispatch`** (`8.4 M dispatches/sec`).
- **Sweet spot:** `K = 256..4096` dispatches per IB keeps the IB under `82 KiB`
  (L2-resident), amortizes kernel overhead below 20%, and achieves `0.15–0.44 us`
  host wall time per dispatch.

### 5.2 In-Flight Pipelined `AMDGPU_CS` Submit Stride (`N = 1 .. 256`, 1 vs 4 Rings)

| Depth `N` | 1 Ring (`gcc` sub / tot per sub) | 4 Rings (`gcc` sub / tot per sub) | 1 Ring (`xcc` sub / tot per sub) |
| --- | --- | --- | --- |
| `1` | `19.6 / 66.5 us` (`15.0 k/s`) | `21.3 / 65.9 us` (`15.2 k/s`) | `52.2 / 133.3 us` (`7.5 k/s`) |
| `4` | `17.3 / 26.4 us` (`37.8 k/s`) | `18.5 / 142.9 us` | `28.9 / 44.1 us` (`22.7 k/s`) |
| `32` | **`17.5 / 18.5 us` (`54.0 k/s`)** | `16.8 / 49.5 us` (`20.2 k/s`) | `31.1 / 31.8 us` (`31.4 k/s`) |
| `64` | `16.4 / 21.3 us` (`46.9 k/s`) | `16.8 / 32.6 us` (`30.7 k/s`) | `31.2 / 32.1 us` (`31.2 k/s`) |
| `128` | `114.6 / 316.3 us` *(credit stall!)* | **`17.9 / 69.9 us`** *(stall-free)* | `31.5 / 32.0 us` (`31.3 k/s`) |
| `256` | `110.4 / 124.3 us` *(stall)* / `18.6 us` | **`23.2 / 26.5 us` (`37.7 k/s`)** | `35.7 / 36.1 us` (`27.7 k/s`) |

- **1-ring `drm_sched` credit knee:** Enqueueing stays flat at `~16.5–18 us/sub`
  up to `N = 32..64`, hitting `46.9–54.0 k submits/sec`, then hits sudden
  `drm_sched` hw-credit blocking (`110–115 us/sub`) at `N = 64..256`.
- **4-ring striping (`rings = 0xf`):** Eliminates enqueue stalls through
  `N = 128..256` (`17.6–23.2 us/sub` enqueue), but adds cross-ring fence-wait
  tail when waiting synchronously on all 4 rings.
- **Combined Strategy:** Batch inside 1 IB up to `K = 256..4096` (8.4 M disp/s),
  pipeline `N = 4..32` IBs in flight per ring, or use a persistent
  `PKT3_WAIT_REG_MEM` doorbell IB (`1.10 us` RTT) for ultra-low-latency frames.
