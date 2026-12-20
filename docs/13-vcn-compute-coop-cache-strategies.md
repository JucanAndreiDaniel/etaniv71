# 13 — Shared VCN 4.0 + RDNA 3 Compute Cooperative Throughput & Cache Strategies

Reproducer: `src/igpu_vcn_compute_coop.c` (`./build/gcc/igpu_vcn_compute_coop`,
links `-lvulkan -pthread -lm`).
Hardware: AMD Radeon 780M (GFX1103, 12 CUs, `2 MiB` GL2$) + VCN 4.0 (`1920x1080`
NV12 H.264 Main CABAC QP26, real `42.39 dB` PSNR encode/decode).

---

## 1. Experimental Design & Solo Baselines

To isolate cache/memory-hierarchy interaction between the dedicated **VCN 4.0**
video engine and **RDNA 3 compute waves**, both engines are given a controlled
**Good (Warm)** vs **Bad (Cold)** cache/memory placement while executing identical
logical work (`32 MiB` logical copy across `2048` compute waves; `1080p` NV12
H.264 frames on VCN 4.0):

- **Compute Warm (Good Deal):** `1.0 MiB` working set (`512 KiB` src + `512 KiB` dst, `MTYPE_DEFAULT` VRAM), stays **100% resident in the `2 MiB` GL2$** across passes -> solo **`393.59 GB/s`** (`85.25 us` at `964 MHz`, `12.7 W`; up to `556 GB/s` at `2.17 GHz`).
- **Compute Cold (Bad Deal):** `32 MiB` streaming working set (`16 MiB` src + `16 MiB` dst via `DualVA(MTYPE_UC)` + `GL2_WB_INV` every iter), hits LPDDR5/DDR5 DRAM on every access -> solo **`73.97 GB/s`** (`453.64 us` at `2700 MHz`, `15.9 W`).
- **VCN Warm (Good Deal):** `1`-frame hot `DEVICE_LOCAL` VRAM working set (`~6 MiB` total) -> solo **`694.6 FPS`** Decode (`1440 MPix/s`), **`526.2 FPS`** Encode (`1091 MPix/s`), **`824.0 FPS`** Enc+Dec (`1709 MPix/s`).
- **VCN Cold (Bad Deal):** `16`-frame rotating non-`DEVICE_LOCAL` `HOST_VISIBLE` GTT ring (`~105 MiB` total, forcing cold DRAM row buffers & 4 KiB GTT page walks every frame) -> solo **`652.2 FPS`** Decode (`-6.1%`), **`509.7 FPS`** Encode (`-3.1%`), **`705.7 FPS`** Enc+Dec (`-14.4%`).

**Aggregate Efficiency Metric:** `Agg Eff% = (Co-run Compute / Solo Compute) + (Co-run VCN / Solo VCN)`.
Ideal zero-interference heterogeneous scaling = `200%` (`> 200%` occurs when co-running raises SoC/DPM boost clocks above solo).

---

## 2. Strategy Comparison Results (600 ms Sustained Windows)

### Strategy 1 — Cache Warmed (VCN Warm VRAM + Compute Warm GL2$)

| VCN Mode | Compute (`% solo`) | VCN (`% solo`) | Aggregate Eff% | SCLK / Power |
| --- | --- | --- | --- | --- |
| `DECODE` | **`456.32 GB/s` (`115.9%`)** | **`935.4 FPS` (`134.7%`)** | **`250.6%`** | `1535 MHz / 16.0 W` |
| `ENCODE` | **`440.14 GB/s` (`111.8%`)** | **`586.3 FPS` (`111.4%`)** | **`223.2%`** | `1535 MHz / 17.2 W` |
| `ENC+DEC` | **`438.79 GB/s` (`111.5%`)** | **`827.6 FPS` (`100.4%`)** | **`211.9%`** | `1468 MHz / 18.0 W` |

- **Behavior:** Best overall heterogeneous balance. Compute executes completely inside GL2$ (near-zero DRAM traffic), leaving 100% of UMC/DRAM bandwidth to VCN 4.0 while co-running lifts APU fabric/DPM clocks (`964 -> 1535 MHz`), yielding **superlinear `212%–251%` efficiency at only `16–18 W`**.

---

### Strategy 2 — Cache Cold (VCN Cold GTT 16f + Compute Cold DRAM UC)

| VCN Mode | Compute (`% solo`) | VCN (`% solo`) | Aggregate Eff% | SCLK / Power |
| --- | --- | --- | --- | --- |
| `DECODE` | `55.97 GB/s` (**`75.7%`**) | `636.8 FPS` (`97.6%`) | `173.3%` | `2700 MHz / 21.3 W` |
| `ENCODE` | `61.78 GB/s` (**`83.5%`**) | `484.6 FPS` (`95.1%`) | `178.6%` | `2700 MHz / 20.7 W` |
| `ENC+DEC` | `54.53 GB/s` (**`73.7%`**) | `680.5 FPS` (`96.4%`) | **`170.1%`** | `2700 MHz / 23.0 W` |

- **Behavior:** Worst-case memory-bus contention. Both engines fight over the shared LPDDR5/DDR5 UMC and Infinity Fabric at full `2700 MHz` (`21–23 W`). Compute loses **`16.5%–26.3%`** of DRAM bandwidth (`8.1x` slower than Strategy 1), while VCN drops **`17.8%–31.9%`** vs warm VRAM (`637` vs `935 FPS` decode; `681` vs `828 FPS` enc+dec).

---

### Strategy 3 — Split Cache: VCN Gets Good Deal (Warm VRAM), Compute Gets Bad Deal (Cold DRAM UC)

| VCN Mode | Compute (`% solo`) | VCN (`% solo`) | Aggregate Eff% | SCLK / Power |
| --- | --- | --- | --- | --- |
| `DECODE` | `52.19 GB/s` (**`70.6%`**) | **`812.3 FPS` (`116.9%`)** | `187.5%` | `2700 MHz / 24.2 W` |
| `ENCODE` | `60.56 GB/s` (**`81.9%`**) | `499.1 FPS` (`94.8%`) | `176.7%` | `2700 MHz / 23.4 W` |
| `ENC+DEC` | `51.51 GB/s` (**`69.6%`**) | **`779.4 FPS` (`94.6%`)** | **`164.2%`** | `2700 MHz / 24.4 W` |

- **Behavior:** Giving VCN fast warm VRAM boosts VCN by **`+15% to +28%`** over Strategy 2 (`812` vs `637 FPS` decode; `779` vs `681 FPS` enc+dec), which in turn increases VCN's DRAM consumption and pushes Compute down even further (**`-18.1%` to `-30.4%`**, lowest Compute throughput at `51.5 GB/s`, highest power `24.4 W`).
- **Use case:** Real-time, dropped-frame-intolerant video capture/streaming where background compute is purely best-effort.

---

### Strategy 4 — Split Cache: Compute Gets Good Deal (Warm GL2$), VCN Gets Bad Deal (Cold GTT 16f)

| VCN Mode | Compute (`% solo`) | VCN (`% solo`) | Aggregate Eff% | SCLK / Power |
| --- | --- | --- | --- | --- |
| `DECODE` | **`556.11 GB/s` (`141.3%`)** | `690.8 FPS` (`105.9%`) | **`247.2%`** | `2168 MHz / 22.9 W` |
| `ENCODE` | **`529.76 GB/s` (`134.6%`)** | `577.9 FPS` (`113.4%`) | **`248.0%`** | `2010 MHz / 21.7 W` |
| `ENC+DEC` | **`550.40 GB/s` (`139.8%`)** | `714.1 FPS` (`101.2%`) | **`241.0%`** | `2136 MHz / 21.5 W` |

- **Behavior:** Highest absolute Compute throughput (**`530–556 GB/s`** — VCN's cold GTT load lifts `sclk` to `2.01–2.17 GHz` while Compute stays 100% insulated in GL2$!). VCN pays its cold-GTT penalty (`-13.7%` to `-26.2%` vs Strategy 1 warm VRAM), but suffers **zero extra interference from Compute** (`101%–113%` of cold-GTT solo), achieving **`241%–248%` aggregate efficiency**.
- **Use case:** Compute-critical hot loops (AI inference, physics, rendering) paired with asynchronous host-GTT VCN ingest/egress streams.

---

## 3. Direct Silicon Probe: Does VCN 4.0 Evict Compute's `2 MiB` GL2$? (Section 5)

Reading a `1.5 MiB` VRAM buffer with `glc=1` (bypassing L0 V$ so latency reflects pure GL2$ hit vs DRAM miss):

| Probe Condition | GPU Time | Effective Bandwidth | Interpretation |
| --- | --- | --- | --- |
| **Same-IB GL2-Hot** (`warm -> read`, 0 CS boundary) | **`2.40 us`** | **`654.1 GB/s`** | True full-speed GL2$ hit ceiling |
| **Cross-CS GL2-Hot** (`warm CS -> read CS`, no VCN) | `20.32 us` | `77.4 GB/s` | **Linux `amdgpu` KMD flushes/invalidates GL2 between `AMDGPU_CS` jobs!** |
| **GL2-Evicted ref** (`warm -> GL2_WB_INV -> read`) | `20.12 us` | `78.2 GB/s` | Matches Cross-CS exactly |
| **After 8x VCN 1080p ENCODE** (`warm -> VCN -> read`) | `25.09 us` | `62.7 GB/s` | `+24%` DRAM row-buffer/UMC warmup penalty |
| **After 8x VCN 1080p DECODE** (`warm -> VCN -> read`) | `25.09 us` | `62.7 GB/s` | Identical UMC/row-buffer penalty |

---

## 4. Architectural Rules for Shared VCN + Compute Throughput

1. **VCN 4.0 has higher UMC QoS priority than Compute waves:** Whenever both engines spill to DRAM (Strategies 2 & 3), VCN keeps `94–98%` of its solo speed while Compute absorbs the entire `17–30%` loss.
2. **Keep Compute GL2-resident inside a single IB (or trapped ring):** Because `amdgpu` KMD flushes GL2 across `AMDGPU_CS` boundaries (`654 GB/s` same-IB vs `77 GB/s` cross-CS!), batch dependent compute passes inside 1 IB (or keep hot tables in GL2 via `DualVA(MTYPE_UC)` on streams, `docs/09`).
3. **Strategy Selection Summary:**
   - **Max total throughput:** **Strategy 1 (Cache Warmed)** — `439–456 GB/s` Compute + `586–935 FPS` 1080p VCN (`212–251%` eff @ `16–18 W`).
   - **Max Compute throughput with background GTT media I/O:** **Strategy 4 (Compute Good / VCN Bad)** — `530–556 GB/s` Compute + `578–714 FPS` VCN (`241–248%` eff).
   - **Hard real-time VCN priority with streaming Compute:** **Strategy 3 (VCN Good / Compute Bad)** — `499–812 FPS` VCN, Compute throttled to `52–61 GB/s` (`164–188%` eff).
   - **Avoid Strategy 2 (Cache Cold):** Worst of both worlds (`55–62 GB/s` Compute + `485–681 FPS` VCN, `170–179%` eff).
