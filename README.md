# Tailslayer (Raw C99)

Minimal-dependency C99 translation of [LaurieWired/tailslayer](https://github.com/LaurieWired/tailslayer), built to compile and run with both standard C99 toolchains (`gcc`/`clang`) and `xspe`'s `tools/xcc` + `cbcaot` AOT toolchain (and work cleanly inside unprivileged Docker containers).

## Layout

- `include/tailslayer/ts_hw.h` — Hardware & OS primitives (`ts_clflush`, `ts_mfence`, `ts_lfence`, `ts_rdtsc_lfence`, `ts_rdtscp_lfence`, `ts_pin_to_core`, `ts_virt_to_phys`, `ts_calibrate_tsc_ghz`, Docker-safe `ts_alloc_dram_region`). Uses `_mm_clflush` / `_mm_lfence` / `_mm_mfence` / `__rdtsc` under `__xspe_cc__`, and inline asm on x86-64/AArch64 under gcc/clang.
- `include/tailslayer/hedged_reader.h` — Raw C99 translation of `HedgedReader`, providing both a runtime-generic struct API (`ts_hedged_reader_t`) and a zero-overhead compile-time specialized generator macro (`TS_DEFINE_HEDGED_READER`).
- `include/tailslayer/ts_igpu.h` — Zero-dependency direct AMD iGPU driver (raw Linux `amdgpu` DRM ioctls + GFX10/GFX11 compute-ring PM4 command builder: `PKT3_WRITE_DATA`, `PKT3_ACQUIRE_MEM`, `PKT3_RELEASE_MEM` EOP timestamps, `PKT3_DISPATCH_DIRECT`).
- `include/tailslayer/ts_rdna3.h` — Minimal RDNA 3 (GFX11) machine-code emitter generating a wave32 DRAM `tREFI` probe kernel (`s_sendmsg_rtn_b64 0x83` 100 MHz realtime clock, `HW_REG_SHADER_CYCLES`, uncached `global_load_b32 glc slc dlc`).
- `src/igpu_probe.c` — Direct iGPU writer & DRAM buffer probe (submits PM4 compute-ring writes + EOP GPU clock timestamps to VRAM/GTT BOs and optionally runs CPU `clflush` latency probes on the mapped iGPU BO).
- `src/igpu_trefi.c` — Pure iGPU-native DRAM refresh (`tREFI`) probe dispatching the hand-assembled RDNA 3 kernel directly on a Radeon CU (supports `--domain vram|gtt`, `--clock realtime|cycles`, `--capture-all` local-median detrending, `--debounce-us`).
- `src/igpu_uarch.c` — GFX1103 microarchitecture, undocumented register/message audit (`HW_REG(0..63)`, `S_SENDMSG_RTN_B64(0x80..0x8F)`), ALU/VOPD/`s_delay_alu`/memory-hierarchy microbenchmarks, PM4 barrier costs, dispatch bubble-reducers, `PKT3_WAIT_REG_MEM` zero-ioctl doorbell, and submission-stride scaling (`K = 1..16384`, `N = 1..256`).
- `src/igpu_pipe.c` — GFX1103 pipeline stall hierarchy (SALU, VALU, MUL32, TRANS SFU, FP64, WMMA, DPP16, `v_perm_b32`/`v_bfe_u32`/`v_sad_u32`, LDS bank conflicts), cross-unit hazards (`VALU->SALU`, `VALU->VCC->SALU`, `SALU->VALU`, `EXEC`, VGPR 4-bank conflicts, branches), multi-wave occupancy hiding (`1..16` waves), undocumented `VOPD` slot behavior, and zero-shader `PKT3_DMA_DATA` fill/copy accelerator.
- `src/igpu_kmd_overhead.c` — Decomposes Linux `amdgpu` DRM kernel + Docker seccomp-bpf submission overhead into syscall/ioctl baselines, `AMDGPU_CS` in-kernel time, per-BO `ttm_eu_reserve_buffers` scaling (`0..12` BOs), `drm_sched` dispatch latency, GPU exec, IRQ/`WAIT_CS` wakeup tail, cold 2 ms GFXOFF wakeup, and `COMPUTE` vs `GFX` rings.
- `src/igpu_ring_trap.c` — GFX1103 ring scheduling (1..16 IB chunks, multi-ctx, flags), userspace ring traps with dynamic `PKT3_INDIRECT_BUFFER` (`CHAIN=0` GFX IB2 / `CHAIN=1` Compute tail-chain), dual-ring ping-pong handoff, cross-ring trap isolation, `s_trap 1`, and MES per-queue watchdog ring reset costs (`--test-reset`).
- `src/igpu_ib_sg.c` — IB-packet cached GL2 scatter/gather (`PKT3_DMA_DATA` `USING_L2` + `CP_SYNC=0` on GFX vs MEC, `PKT3_COPY_DATA` `TC_L2` ME & PFP isolated/overlapped, `PKT3_WRITE_DATA`, `PKT3_INDIRECT_BUFFER` cache policy) and full `4B..4096B x 1..256` IB-vs-shader crossover matrix.
- `src/igpu_cache_waves.c` — Dynamic cache/uncached status switching (`AMDGPU_VA_OP_REPLACE` vs 0 ns Dual-VA BO aliasing), GFX1103 `MTYPE_UC` GL2-bypass / L0-hit verification, big-wave streaming & Hot-LUT+Stream speedup (`16..4096` waves), and two-phase producer->consumer cache transitions.
- `src/igpu_hazards.c` — Performance hazard hunter measuring WC/VRAM CPU readback, dirty `GL2_WB_INV` explosion, sparse stores, misaligned `b128`, atomic hotspots, VGPR/LDS occupancy cliffs, wave underfill & tail quantization, lane stride & GTT TLB cliffs, pow2 aliasing, zero-MLP `vmcnt(0)`, and lane divergence.
- `src/igpu_vcn_media.c` — VCN 4.0 hardware H.264 1080p encode & decode via Vulkan Video (`VK_KHR_video_encode_h264`/`decode_h264`) on synthetic moving NV12 frames (42.4 dB PSNR round-trip) + concurrent RDNA 3 main-wave degradation benchmark (ALU, DRAM copy, Hot-LUT+Stream, KMD RTT).
- `src/igpu_iouring_stride.c` — Raw `io_uring` capability/syscall probe + DRM `syncobj` / `sync_file` / `DRM_IOCTL_SYNCOBJ_EVENTFD` / `epoll` / `AMDGPU_WAIT_CS` / GTT-spin stride scaling (`N=1..64`, 1 vs 4 compute rings).
- `src/igpu_vcn_compute_coop.c` — Shared VCN 4.0 + RDNA 3 compute cooperative throughput across 4 cache strategies (Cache Warmed, Cache Cold, Split VCN-Good/Compute-Bad, Split Compute-Good/VCN-Bad) + GL2 cross-CS/VCN eviction probe.
- `src/igpu_inval_plan.c` — Surgical `GCR_CNTL` invalidation matrix, `GL2_RANGE=2` range flush vs `ALL`, beneficial `GL2_DISCARD` on dead dirty scratch, and multi-ring parallel invalidation plans (Ring 0 work || Ring 1 flush).
- `include/tailslayer/ts_x86_isa.h` & `scripts/gen_x86_isa_table.py` — Complete 2,646-form x86-64 ISA encoding table & C99 emitter extracted from `scarletnx/xspe` (zero mismatches).
- `src/cpu_ud_pf_probe.c` — AMD `#UD`-before-`#PF` exception priority & JIT spurious `SIGILL`/`SIGSEGV` categorizer across all 2,646 `xspe` x86-64 forms (reg + mem, NX & `PROT_NONE`), exhaustive 1B/`0F`/`0F38`/`0F3A`/`8F`(XOP)/`VEX`/`EVEX` opcode-space audits, `REX+VEX/EVEX` prefix collisions, `>15B` `#GP`-before-`#PF`, and `0x66` near-branch `RIP16` truncation.
- `src/cpu_rdpru_probe.c` & `src/cpu_rdpru_probe32.c` — 64-bit & zero-glibc freestanding 32-bit ELF32 (`Intel 80386`) AMD `RDPRU` (`0F 01 FD`) probes characterizing allowed `ECX` registers, `RAX`/`RDX`/`RCX` (`EAX`/`EDX`/`ECX`) & flags behaviour, legacy/REX/VEX/EVEX prefixes, and cross-page / cross-cacheline fault register states.
- `docs/` — Fine-grained per-category documentation for `xspe` (`docs/README.md`, `01-dram-refresh-and-hedging.md` through `16-amd-rdpru-characterization.md`).
- `src/trefi_probe.c` — Periodic DRAM refresh (`tREFI`) spike timing probe (no `<getopt.h>`, Docker hugepage fallback, plus `[1.5..16.0 us]` wide peak scan for DDR4/DDR5/LPDDR5).
- `src/benchmark/` — Raw C99 translation of `discovery/benchmark/` (`app_config`, `stats`, `benchmark`, `main`).
- `src/tailslayer_example.c` — Minimal example using `TS_DEFINE_HEDGED_READER`.

## Build

```sh
# System C99 compiler (gcc/clang) -> build/gcc/
make

# xspe tools/xcc -> build/xcc/ (including zero-runtime --standalone trefi_probe)
make xcc XCC=../xspe/build/tools/xcc/xcc

# Both
make all
```

## Run (Docker / Linux)

```sh
# Probe DRAM refresh rate (use --trefi-us 3.9 for DDR5/LPDDR5, 7.8 for DDR4)
./build/gcc/trefi_probe --no-csv --probes 3000000 --trefi-us 3.9 --thresh-mult 3.5 --core 2
./build/xcc/trefi_probe --no-csv --probes 3000000 --trefi-us 3.9 --thresh-mult 3.5 --core 2

# Channel-hedged read benchmark
./build/gcc/hedged_read --all --samples 500000 --stress-threads 2 --channel-bit 8
./build/xcc/hedged_read --all --samples 500000 --stress-threads 2 --channel-bit 8

# HedgedReader library example
./build/gcc/tailslayer_example
./build/xcc/tailslayer_example

# Direct iGPU PM4 writer & VRAM/GTT DRAM probe (zero libdrm/Mesa/Vulkan)
./build/gcc/igpu_probe --domain vram --uncached --probes 500000 --core 2
./build/xcc/igpu_probe_standalone --domain vram --uncached --probes 500000

# Pure iGPU-native RDNA 3 DRAM tREFI probe (hand-assembled GFX11 wave32 shader)
./build/gcc/igpu_trefi --domain gtt --clock realtime --capture-all --probes 200000 --trefi-us 3.9
./build/xcc/igpu_trefi_standalone --domain gtt --clock realtime --capture-all --probes 200000 --trefi-us 3.9

# GFX1103 uarch, undocumented HW_REG/SENDMSG, PM4 bubble-reducers & submit stride suite
./build/gcc/igpu_uarch
./build/xcc/igpu_uarch_standalone

# GFX1103 pipeline stall hierarchy, cross-unit hazards, occupancy & accelerators
./build/gcc/igpu_pipe
./build/xcc/igpu_pipe_standalone

# Linux amdgpu KMD + Docker seccomp submission overhead decomposition
./build/gcc/igpu_kmd_overhead
./build/xcc/igpu_kmd_overhead_standalone

# GFX1103 ring trap, ring scheduling & MES per-queue ring reset suite
./build/gcc/igpu_ring_trap [--test-reset]

# GFX1103 IB-packet cached GL2 scatter/gather vs RDNA 3 shader crossover suite
./build/gcc/igpu_ib_sg

# GFX1103 dynamic cache/uncached status switching for big-wave kernels
./build/gcc/igpu_cache_waves

# GFX1103 & Linux amdgpu severe performance hazard hunter ("must-avoids")
./build/gcc/igpu_hazards

# VCN 4.0 synthetic 1080p H.264 encode/decode & concurrent main-wave degradation suite
./build/gcc/igpu_vcn_media

# io_uring & DRM syncobj/sync_file/eventfd stride comparison suite
./build/gcc/igpu_iouring_stride

# Shared VCN 4.0 + RDNA 3 compute cooperative throughput (4 cache strategies)
./build/gcc/igpu_vcn_compute_coop

# Surgical GCR_CNTL invalidation hazards, GL2_DISCARD benefits & parallel ring plans
./build/gcc/igpu_inval_plan

# AMD #UD-before-#PF & JIT spurious SIGILL/SIGSEGV categorizer (xspe x86-64 ISA)
./build/gcc/cpu_ud_pf_probe [--section 1|2|3|all] [--page2 rw|none|both] [--csv] [--verbose]

# AMD RDPRU (0F 01 FD) 64-bit & freestanding 32-bit ELF32 characterization
./build/gcc/cpu_rdpru_probe
./build/gcc/cpu_rdpru_probe32
```

## xspe `tools/xcc` additions

To support real cache-line flushing in `xcc` without inline assembly, `xspe` was extended with:
- `src/isa/cbc/sys.lisp`: `+sys-clflush+` (`sys 84`)
- `tools/xcc/src/ppdata.lisp` & `tools/xcc/src/lexpr.lisp`: `_mm_clflush(const void *)` (`sys 84`) and `_mm_mfence(void)` (`fence`)
- `tools/cbcaot/syslin.lisp`, `tools/cbcaot/linux_rt.c`, `tools/ctil/resolute/unix/unix.c`: x86-64 `clflush (%rdi)` (`0F AE 3F`) and AArch64 `dc civac, x0` (`0xD50B7E20`) lowering/runtime handlers.

## Docker Notes

- **Hugepages**: Automatically falls back `1GB hugetlb -> 2MB hugetlb -> anon mmap (+ MADV_HUGEPAGE under glibc)` and caps fallback stress buffer to 32 MiB (`--stress-mb N`) to stay within container memory limits.
- **`/proc/self/pagemap`**: When unprivileged (kernel zeroes PFNs), `hedged_read` warns and continues using virtual channel offsets (`bits 0..11` match physical addresses within a 4 KiB page). Pass `--require-pagemap` to enforce root PFN verification.
- **Core pinning**: Queries online CPU count before pinning so `xcc`'s `sched_getaffinity`-based `sysconf(_SC_NPROCESSORS_ONLN)` does not collapse to 1 after pinning the main thread.
