# Tailslayer (Raw C99)

Minimal-dependency C99 translation of [LaurieWired/tailslayer](https://github.com/LaurieWired/tailslayer), built to compile and run with both standard C99 toolchains (`gcc`/`clang`) and `xspe`'s `tools/xcc` + `cbcaot` AOT toolchain (and work cleanly inside unprivileged Docker containers).

## Layout

- `include/tailslayer/ts_hw.h` — Hardware & OS primitives (`ts_clflush`, `ts_mfence`, `ts_lfence`, `ts_rdtsc_lfence`, `ts_rdtscp_lfence`, `ts_pin_to_core`, `ts_virt_to_phys`, `ts_calibrate_tsc_ghz`, Docker-safe `ts_alloc_dram_region`). Uses `_mm_clflush` / `_mm_lfence` / `_mm_mfence` / `__rdtsc` under `__xspe_cc__`, and inline asm on x86-64/AArch64 under gcc/clang.
- `include/tailslayer/hedged_reader.h` — Raw C99 translation of `HedgedReader`, providing both a runtime-generic struct API (`ts_hedged_reader_t`) and a zero-overhead compile-time specialized generator macro (`TS_DEFINE_HEDGED_READER`).
- `include/tailslayer/ts_igpu.h` — Zero-dependency direct AMD iGPU driver (raw Linux `amdgpu` DRM ioctls + GFX10/GFX11 compute-ring PM4 command builder: `PKT3_WRITE_DATA`, `PKT3_ACQUIRE_MEM`, `PKT3_RELEASE_MEM` EOP timestamps, `PKT3_DISPATCH_DIRECT`).
- `include/tailslayer/ts_rdna3.h` — Minimal RDNA 3 (GFX11) machine-code emitter generating a wave32 DRAM `tREFI` probe kernel (`s_sendmsg_rtn_b64 0x83` 100 MHz realtime clock, `HW_REG_SHADER_CYCLES`, uncached `global_load_b32 glc slc dlc`).
- `src/igpu_probe.c` — Direct iGPU writer & DRAM buffer probe (submits PM4 compute-ring writes + EOP GPU clock timestamps to VRAM/GTT BOs and optionally runs CPU `clflush` latency probes on the mapped iGPU BO).
- `src/igpu_trefi.c` — Pure iGPU-native DRAM refresh (`tREFI`) probe dispatching the hand-assembled RDNA 3 kernel directly on a Radeon CU (supports `--domain vram|gtt`, `--clock realtime|cycles`, `--capture-all` local-median detrending, `--debounce-us`).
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
./build/gcc/igpu_trefi --domain gtt --clock realtime --probes 500000 --trefi-us 3.9
./build/xcc/igpu_trefi_standalone --domain gtt --clock realtime --capture-all --probes 200000 --trefi-us 3.9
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
