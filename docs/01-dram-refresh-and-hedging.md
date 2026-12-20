# 01 — DRAM Refresh (`tREFI`) & Channel-Hedged Reads (CPU + iGPU under Docker)

Reproducers: `src/trefi_probe.c`, `src/benchmark/`, `src/tailslayer_example.c`,
`src/igpu_probe.c`, `src/igpu_trefi.c`.

---

## 1. Docker / Unprivileged Container Constraints

Running Tailslayer-style memory probes inside an unprivileged Docker container
introduces four kernel restrictions that break naive bare-metal assumptions:

1. **No preallocated hugetlb pages (`HugePages_Total: 0`):** `MAP_HUGETLB` (both
   1 GiB and 2 MiB) returns `ENOMEM`. Our `ts_alloc_dram_region()` in
   `include/tailslayer/ts_hw.h` falls back cleanly through:
   `1GB hugetlb -> 2MB hugetlb -> anon mmap + MADV_HUGEPAGE (THP) -> anon mmap`.
   Under `THP=madvise` (the container default), `madvise(p, sz, MADV_HUGEPAGE)`
   backs the 2 MiB buffer with a contiguous 2 MiB physical page on `gcc`.
2. **Tight container memory limit (`memory.max = 2 GiB`) & `RLIMIT_MEMLOCK = 8 MiB`:**
   Allocating two 1 GiB superpages (replicas + stress) triggers container OOM.
   Fallback sizes default to `2 MiB` for replicas and `32 MiB` (2x L3 cache) for
   stress; `mlock()` is best-effort.
3. **Zeroed `/proc/self/pagemap` PFNs (`CapEff = 0`):** Linux clears bits 0..54
   of `pagemap` entries without `CAP_SYS_ADMIN`, so `virt_to_phys()` cannot
   confirm physical channel bit `B` above bit 11. However, **bits 0..11 are
   identical between virtual and physical addresses** on 4 KiB pages, so
   `--channel-bit 8` (`256 B` offset), `9` (`512 B`), `10` (`1 KiB`), and `11`
   (`2 KiB`) still land on distinct DRAM channels without root.
4. **`xcc` `sysconf(_SC_NPROCESSORS_ONLN)` post-pinning quirk:** In `xspe`'s
   `tools/cbcaot/linux_rt.c` (`sys 25`), `_SC_NPROCESSORS_ONLN` counts bits in
   `sched_getaffinity(0, ...)`. If the main thread pins itself to one core
   before spawning workers, subsequent calls to `sysconf(_SC_NPROCESSORS_ONLN)`
   return `1` and collapse all worker threads onto core `0` (resulting in 0%
   timestamp pairing). `ts_online_cpus()` caches the online CPU count *before*
   any `ts_pin_to_core()` call.

---

## 2. CPU `clflush` `tREFI` Probe (`trefi_probe`)

Using `clflush + mfence + lfence + rdtsc + load + rdtscp + lfence` (under `gcc`)
and `_mm_clflush (sys 84) + _mm_mfence + _mm_lfence + __rdtsc (sys 82)` (under
`xspe` `tools/xcc`):

Command: `--no-csv --probes 3000000 --trefi-us 3.9 --thresh-mult 3.5 --core 2`

| Build | Median | p90 | p99 | p99.9 | p99.99 | Wide / 1T Peak |
| --- | --- | --- | --- | --- | --- | --- |
| `gcc/trefi_probe` | `330 cyc (100.2 ns)` | `528 cyc` | `858 cyc` | `1551 cyc (471 ns)` | `33000 cyc` | `2.02 us` (`tREFI/2`) |
| `xcc/trefi_probe` | `396 cyc (120.2 ns)` | `561 cyc` | `891 cyc` | `1155 cyc (351 ns)` | `14883 cyc` | `4.34 us` (1T), `1.52 us` (wide) |
| `xcc/trefi_probe_standalone` (`2.0x`) | `396 cyc (120.2 ns)` | `561 cyc` | `924 cyc` | `1419 cyc (431 ns)` | `18150 cyc` | `2.10 us` (1T) |

- The `p99.9` latency of `351–471 ns` directly matches DDR5/LPDDR5 `tRFC`
  (~295–410 ns) added to the `100–120 ns` base DRAM load.
- `xcc`'s `sys 84` (`_mm_clflush`) adds only `~20 ns` (`~66 cycles`) overhead
  over raw inline-asm `clflush` in `gcc`, confirming real DRAM misses.

---

## 3. CPU 2-Channel Hedged Read Benchmark (`hedged_read`)

Command: `--all --samples 500000 --stress-threads 2 --channel-bit 8`
(replicas at `+0` and `+256 B`, sliding-window pairing gap `< 400` TSC cycles).

### `gcc/hedged_read`

| Arm | Paired | p50 | p99 | p99.9 | p99.99 | Reduction vs Single (p99.99) |
| --- | --- | --- | --- | --- | --- | --- |
| `single_quiet` | 100% | `150.3 ns` | `511.0 ns` | `731.4 ns` | `8516.1 ns` | 1.0x |
| `hedged_quiet` | 66.6% | `110.2 ns` | `360.7 ns` | `460.9 ns` | **`681.3 ns`** | **12.5x** |
| `single_stress` | 100% | `140.3 ns` | `490.9 ns` | `771.5 ns` | `7694.5 ns` | 1.0x |
| `hedged_stress` | 67.3% | `110.2 ns` | `350.7 ns` | `450.9 ns` | **`681.3 ns`** | **11.3x** |

### `xcc/hedged_read` (100% `xspe` `tools/xcc` + `cbcaot` + `libc`, zero glibc)

| Arm | Paired | p50 | p99 | p99.9 | p99.99 | Reduction vs Single (p99.99) |
| --- | --- | --- | --- | --- | --- | --- |
| `single_quiet` | 100% | `190.4 ns` | `551.1 ns` | `901.7 ns` | `8937.2 ns` | 1.0x |
| `hedged_quiet` | 63.2% | `130.3 ns` | `330.6 ns` | `410.8 ns` | **`691.3 ns`** | **12.9x** |
| `single_stress` | 100% | `160.3 ns` | `551.1 ns` | `951.8 ns` | `12714.5 ns` | 1.0x |
| `hedged_stress` | 55.7% | `130.3 ns` | `340.7 ns` | `430.8 ns` | **`911.8 ns`** | **13.9x** |

---

## 4. iGPU-Native RDNA 3 DRAM `tREFI` Probe (`igpu_trefi`)

`src/igpu_trefi.c` dispatches a hand-assembled 85-dword GFX11 wave32 shader
(`include/tailslayer/ts_rdna3.h`) directly on a single Radeon 780M CU. The
shader polls a single uncached DRAM word (`global_load_b32 glc slc dlc` on an
`AMDGPU_VM_MTYPE_UC` BO) with zero OS scheduler interrupts.

### 4.1 Critical APU Hardware Findings: VRAM vs GTT & DPM Drift

1. **VRAM Carveout vs GTT Arbitration (`14.3 us` DCN Stalls):**
   - Measuring 100,000 consecutive uncached loads on a **VRAM** BO revealed **73
     periodic `~14.3 us` (`1424–1456` RT ticks) stalls** (`p99.9 = 14.3 us`,
     inter-event median `180.7 us`), caused by DCN display/scanout engine
     arbitration on the 512 MiB VRAM carveout.
   - Measuring the exact same shader on a **GTT** BO recorded **0 stalls >= 10 us**
     (`min = 240 ns`, `p50 = 280 ns`, `p99 = 400–1120 ns`, `max = 4.96 us`).
   - **Rule:** On AMD APUs, always use **GTT + `AMDGPU_VM_MTYPE_UC`** for clean
     system DRAM refresh measurements; VRAM carveout injects DCN scanout jitter.
2. **SMU / DPM Clock Shift at `~60–80 ms`:**
   - Under a long single-wave dispatch (`> 80 ms`), AMD's SMU observes low CU
     utilization and transitions SCLK/FCLK power states mid-run.
   - If latency is measured in `HW_REG_SHADER_CYCLES` (`hwreg(29)`), an SCLK
     ramp from `1.4 GHz -> 2.7 GHz` doubles raw cycle counts for the same
     `240 ns` DRAM access and invalidates any static calibration threshold.
   - **Solution (`--clock realtime --capture-all`):** Timing with the constant
     `99.810 MHz` crystal (`s_sendmsg_rtn_b64 0x83`) in a single pass plus
     local 9-sample median detrending completely removes DPM drift.

### 4.2 Measured iGPU `tREFI` Peaks (`--domain gtt --clock realtime --capture-all --probes 200000`)

| Build | Probes | Duration | Baseline Load | Unbiased Wide Scan `[1.0..16.0 us]` Peak | Fine 1T Peak | Interpretation |
| --- | --- | --- | --- | --- | --- | --- |
| `gcc/igpu_trefi` | 200,000 | `112 ms` | `240–280 ns` | **`3.88 us`** (count=54) | **`3.89 us`** (0.3% dev) | Exact DDR5/LPDDR5 **`tREFI` (3.90 us)** |
| `xcc/igpu_trefi_standalone` | 200,000 | `74 ms` | `240–280 ns` | **`1.98 us`** (count=31) | **`1.96 us`** | Exact **`tREFI / 2` (1.95 us)** FGR / Same-Bank Refresh |

Both `tREFI` (`3.90 us`) and `tREFI / 2` (`1.95 us`) emerge cleanly as the
global peak across all 300 wide-scan bins directly from inside the RDNA 3 CU.
