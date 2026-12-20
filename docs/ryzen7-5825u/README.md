# Ryzen 7 5825U (Zen 3, Barcelo Vega iGPU, PCI `1002:15e7`) Measurements

First pass of the CPU probes on this TrueNAS system. One clean capture per probe;
treat small differences as noise on this live system. Raw output is in
[`results/`](results/).

## Platform

- **CPU:** `AMD Ryzen 7 5825U with Radeon Graphics`, Zen 3 (Barcelo), family 25 model 80 stepping 0, microcode `0xa500011`, 8C/16T, L1d 32 KiB/core, L1i 32 KiB/core, L2 512 KiB/core, L3 16 MiB, TSC `1.996 GHz`
- **GPU:** AMD Barcelo iGPU, PCI `1002:15e7`, `amdgpu` (`renderD128`); Vega-class GFX9 (gfx90c class)
- **Memory:** 58 GiB RAM (live system with background services)
- **Kernel:** Linux `6.18.52-production+truenas`, TrueNAS `27.0.0-RC.1`, governor `performance`, normal user (no root)
- **Build:** static C99 binaries cross-built on the Ryzen 5 3600 system with `gcc 16.2.1`, staged in `/var/tmp` because `/home` and `/tmp` are mounted `noexec`. This system has no C compiler installed.

## What was run

| Probe | Result |
| --- | --- |
| `trefi_probe`, `hedged_read` | Pass (weak `tREFI` signal, see below) |
| `cpu_ud_pf_probe`, `cpu_rdpru_probe`, `cpu_rdpru_probe32` | Pass |
| `igpu_probe` | **Not run:** `/dev/dri/renderD128` is `root:render` 0660 and the user is not in `render` (no passwordless sudo); GFX9 PM4 path now supported |
| All other `igpu_*` probes | **Not run:** require GC 11.x (GFX11/RDNA 3 shader code) and refuse on GFX9 |

The Barcelo iGPU is a Vega-class (GFX9) part. `igpu_probe` now has a GFX9
`PKT3_ACQUIRE_MEM` path, so it could run on this GPU, but the render node is not
accessible to the normal user account and no passwordless root access is
available. Opening `/dev/dri/renderD128` returns `Permission denied`.
The other `igpu_*` probes still submit GFX11 shader code (`ts_rdna3.h`) and now
refuse to run unless the compute IP reports GC 11.x.

## 1. DRAM refresh (`trefi_probe`, 20M probes)

Command: `trefi_probe --no-csv --probes 20000000 --trefi-us 7.8 --thresh-mult 3.5 --core 2`

- Median `clflush` latency: `150.3 ns` (300 cycles); threshold `1050` cycles (3.5x median).
- Spikes: `4.70%` (940,669 / 20M), average spike latency `714.5 ns` (min `531.0 ns`, max `123.9 us`).
- Only `12.1%` of intervals land on 1T (`21.1%` on 1T–3T harmonics); `78.9%` are other intervals.
- Histogram peak near 1T: `7.78 us` (expected `7.80 us`, deviation `0.2%`, count 3,550); wide-scan peak at `1.77 us` (count 7,626).
- **Verdict:** `WEAK SIGNAL -- 21% at harmonics (borderline)`. The expected 7.8 us line is weak and the broad 1.77 us peak dominates the wide scan. No `--trefi-us 3.9` rerun was done because no 3.9 us peak appeared. Treat this as inconclusive on a live TrueNAS system rather than evidence that refresh is absent.

## 2. Hedged reads (`hedged_read --all -n 1000000`)

| Arm | Paired | p50 | p99 | p99.9 | p99.99 | p99.99 vs single | Max |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `single_quiet` | 100% | `160.3 ns` | `631.2 ns` | `831.6 ns` | `1262.5 ns` | 1.0x | `62.8 us` |
| `hedged_quiet` | 81.5% | `160.3 ns` | `440.9 ns` | `651.3 ns` | `821.6 ns` | 1.54x | `17.7 us` |
| `single_stress` | 100% | `170.3 ns` | `661.3 ns` | `861.7 ns` | `1523.0 ns` | 1.0x | `82.1 us` |
| `hedged_stress` | 79.3% | `160.3 ns` | `501.0 ns` | `671.3 ns` | `791.5 ns` | 1.92x | `22.8 us` |

Without root the physical addresses are not readable, so it is **not verified**
that the two copies sit on different memory channels (offset 256 B, bit 8, the
defaults). Unpaired samples are dropped from the hedged rows. On this live TrueNAS system
the hedged p99.99 is 1.54x better in quiet and 1.92x better in stress, and the
maximum drops from 62.8 us to 17.7 us (quiet) and from 82.1 us to 22.8 us
(stress). Absolute latencies are load-sensitive.

## 3. `#UD` before `#PF` (`cpu_ud_pf_probe`)

2,646 forms, 4,449 encodings, compared with Zen 2 and Zen 4:

| Pass 1 category | Ryzen 7 5825U (Zen 3) | Zen 2 (Ryzen 5 3600 / Deck) | Zen 4 |
| --- | --- | --- | --- |
| Premature `#UD` (`SIGILL` before `#PF`) | **1,036** | 1,036 | 4 |
| Premature `#GP` (`SI_KERNEL` before `#PF`) | 0 | 0 | 0 |
| Over-fetch `#PF` (`SIGSEGV` at full length) | 0 (+ 1 standalone `lock`) | 0 (+ 1 standalone `lock`) | 0 |
| Compliant `#UD` at full length | **129** | 143 | 143 |
| Compliant `#GP` at full length | **52** | 48 | 48 |
| Compliant valid execution | **3,146** | 3,136 | 3,136 |
| Compliant other traps | 19 | 19 | 19 |
| Skipped full-length execution | 70 | 70 | 70 |
| `PROT_RW(NX)` vs `PROT_NONE` diffs | 0 | 0 | 0 |

- Early `#UD`: 1,032 EVEX (no AVX-512; stops after 2 bytes) + 4 `UD0`/`UD1`.
- Relative to Zen 2, Zen 3 moves 14 forms out of full-length `#UD`: 10 become valid execution and 4 become full-length `#GP`.
- The Pass 2/Pass 3 length audit is otherwise identical to Zen 2/Steam Deck: `REX` + VEX/EVEX gives 1,354 early `SIGILL` with low regs and 135 early `SIGILL` + 612 over-fetch `SIGSEGV` with high regs; `8F /1..7` over-fetches 7/7 in register form and gives premature `#UD` 7/7 for `[rax+disp32]`; `0F 78` over-fetches 2 B; `66` + near branch truncates RIP to 16 bits; valid page-end execution is 3/3 clean.
- The closing `JIT Fault Categorization Summary` is fixed Zen 4 text. Its EVEX map lines do not apply here: pass 2F found 0 cases for every EVEX map.

## 4. `RDPRU` (`cpu_rdpru_probe` and `cpu_rdpru_probe32`)

- Supported: CPUID `0x80000008` `EBX[4](RDPRU)=1`, `EDX[31:16](RdpruMaxInput)=1`.
- Allowed `ECX` IDs: only `0` (`MPERF`) and `1` (`APERF`) return nonzero; IDs `>= 2` return 0. The 64-bit sweep covered 65,536 low IDs plus 20,480 high IDs with **0 faults**; the 32-bit sweep covered 65,536 plus 4,096 high IDs with **0 faults**.
- `RCX[63:32]` is ignored and preserved; `RFLAGS` are unchanged (`efl_diff=0`). Results zero the upper 32 bits of `RAX`/`RDX` (and `EAX`/`EDX` in 32-bit mode).
- Spin deltas: `dTSC=2244060`, `dMPERF=2244080`, `dAPERF=2000212`; `MPERF/TSC=1.0000`, `APERF/MPERF=0.891x`.
- Minimum latency (TSC cycles): `RDPRU(0)=100`, `RDPRU(1)=80`, `RDPRU(2)=80`, `RDTSC+LFENCE=120`.
- Prefixes: `66`, `F2`, `F3`, `67`, segment prefixes and `REX` (and combinations) execute; `LOCK`, VEX and EVEX forms give `#UD` with destinations left as poison. 15 bytes executes; 16 bytes gives `#GP` (`trap=13`) with poison untouched.
- Cross-page: splitting `0F 01 FD` at 1/3 or 2/3 gives `#PF` at `RIP+0` with poison untouched; 3/3 executes RDPRU and faults at `RIP+3` with live MPERF. `RW(NX)` and `PROT_NONE` behave identically. The `F0`/VEX prefixed splits end in `#UD`; the 16-byte prefix case faults at splits 1..14 and gives `#GP` at 15/16.
- Cross-cacheline (offsets 60..64): warm latency is `140` cycles at every offset (no line-split penalty); cold `clflush` is `260–280` cycles. Fault ordering at offsets 62 and 63: `RDPRU;UD2` reports `#UD` at +3 with live MPERF, `UD2;RDPRU` reports `#UD` at +0 with poison untouched, `LD[0];RDPRU` reports `#PF` at +0 with poison untouched, and `RDPRU;LD[0]` reports `#PF` at +3 with live MPERF.
- The 32-bit probe confirms the same selector/prefix/fault behavior. In 32-bit mode the `REX` byte values are `INC`/`DEC` instructions (for example `41` increments `ECX` to 1 before RDPRU, selecting `APERF`).
