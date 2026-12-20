# 12 — `io_uring` Primitives vs Linux DRM `ioctl` Submits & Stride Scaling

Reproducer: `src/igpu_iouring_stride.c` (`./build/gcc/igpu_iouring_stride`).
Tests raw `io_uring` syscalls (`425/426/427`) alongside all Linux DRM completion
and event primitives (`AMDGPU_WAIT_CS`, `DRM_IOCTL_SYNCOBJ_WAIT`,
`DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT`, `WAIT_DEADLINE`, `SYNCOBJ_HANDLE_TO_FD(SYNC_FILE)`
+ `epoll`, `DRM_IOCTL_SYNCOBJ_EVENTFD` + `epoll`, and userspace GTT spin) across
`N = 1..64` in-flight IBs on `1` and `4` compute rings.

---

## 1. Kernel / Sandbox `io_uring` Status & Architectural Gap vs DRM `ioctl`

### 1.1 Live Container Capability Probe (`Linux 7.3.9-hardened`)
- `/proc/sys/kernel/io_uring_disabled = 1`, `/proc/sys/kernel/io_uring_group = -1` (restricted to privileged / `CAP_SYS_ADMIN` on `linux-hardened`).
- Docker's seccomp-bpf filter additionally returns **`ENOSYS (-38)`** on `io_uring_setup (425)`, `io_uring_enter (426)`, and `io_uring_register (427)` across all modes (`default`, `SINGLE_ISSUER|COOP_TASKRUN`, `DEFER_TASKRUN`, `SQPOLL`).

### 1.2 Fundamental Architectural Difference: `io_uring` vs `DRM_IOCTL_AMDGPU_CS`
Even on an unconfined Linux host (`io_uring_disabled = 0`):
1. **Submission half cannot use `io_uring` today:** Upstream Linux `drm` / `amdgpu` does **not** implement `file_operations->uring_cmd` (`IORING_OP_URING_CMD` returns `-EOPNOTSUPP`). Command submission **must** still enter the kernel via `ioctl(DRM_IOCTL_AMDGPU_CS)` (or bypass KMD completely via a userspace `PKT3_WAIT_REG_MEM` trapped ring — see `docs/07`).
2. **Completion/wait half CAN use `io_uring` via two DRM fence-export bridges:**
   - **Bridge A (`sync_file` fd + `IORING_OP_POLL_ADD`):** Attach `AMDGPU_CHUNK_ID_SYNCOBJ_OUT` (`+1.43 us` per CS), export the fence via `DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD(EXPORT_SYNC_FILE)` + `close(fd)` (**`+4.89 us`** per waited fence!), and submit `IORING_OP_POLL_ADD`.
   - **Bridge B (`DRM_IOCTL_SYNCOBJ_EVENTFD` + `IORING_OP_READ` / multishot `POLL_ADD`):** Attach `AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL` (`+3.50 us` per CS), bind a **persistent `eventfd`** to the timeline point via `DRM_IOCTL_SYNCOBJ_EVENTFD` (**`+2.17 us`**, **2.25x faster** than `sync_file` export+close, zero fd churn!).

---

## 2. Per-Primitive Kernel Micro-Overhead Decomposition (`N = 256`)

| DRM / Fence Primitive | `min` | `p50` | `p99` | Marginal Cost vs Plain `AMDGPU_CS` |
| --- | --- | --- | --- | --- |
| `AMDGPU_CS` (plain, 1 IB chunk) | `4.90 us` | **`5.37 us`** | `8.63 us` | Baseline |
| `AMDGPU_CS + SYNCOBJ_OUT` (binary) | `5.64 us` | **`6.80 us`** | `9.89 us` | **`+1.43 us/submit`** |
| `AMDGPU_CS + SYNCOBJ_TIMELINE_SIGNAL` | `8.64 us` | **`8.87 us`** | `10.09 us` | **`+3.50 us/submit`** (`dma_fence_chain` alloc) |
| `DRM_IOCTL_SYNCOBJ_CREATE + DESTROY` | `2.40 us` | `2.58 us` | `5.70 us` | One-time setup |
| `DRM_IOCTL_SYNCOBJ_RESET` (1 handle) | `1.39 us` | `1.41 us` | `1.46 us` | Per binary reuse (if explicit) |
| `SYNCOBJ_HANDLE_TO_FD(SYNC_FILE) + close()` | `4.83 us` | **`4.89 us`** | `5.48 us` | **Cost per `io_uring` `POLL_ADD` fence** |
| **`DRM_IOCTL_SYNCOBJ_EVENTFD` (bind 1 pt)** | `2.10 us` | **`2.17 us`** | `7.72 us` | **2.25x cheaper than `sync_file` export!** |

---

## 3. High-Accuracy Stride Comparison (`N = 1..64` In-Flight IBs, 1 Ring vs 4 Rings)

Every IB writes its top-of-pipe `99.810 MHz` `GPU_CLOCK_COUNT` (`PKT3_COPY_DATA SRC_SEL=9`)
to uncached GTT, measuring exact **GPU inter-IB arrival stride (`GPU dTS p50 / p99`)**
alongside host enqueue and total completion throughput:

### 3.1 Single Compute Ring (`N = 1, 4, 16, 32, 64`)

| Depth `N` | Wait Primitive | Sub (`us/IB`) | Total (`us/IB`) | Rate (`k/s`) | GPU `dTS` (`p50 / p99`) |
| --- | --- | --- | --- | --- | --- |
| `1` | `AMDGPU_WAIT_CS` | `8.19` | `40.64` | `24.6 k/s` | — |
| `1` | `SYNCOBJ_WAIT(bin)` / `TIMELINE_WAIT` | `8.72 / 9.03` | `40.69 / 43.62` | `24.6 / 22.9 k/s` | — |
| `1` | `sync_file+epoll` / `SYNCOBJ_EVENTFD` | `8.91 / 9.27` | `45.41 / 46.65` | `22.0 / 21.4 k/s` | — |
| `1` | `GTT_SPIN` (0-wait) | `8.16` | **`20.90`** | **`47.8 k/s`** | — |
| `16` | `AMDGPU_WAIT_CS` | `5.31` | `10.77` | `92.8 k/s` | `7.17 / 20.79 us` |
| `16` | `sync_file+epoll` / `SYNCOBJ_EVENTFD` | `5.10 / 5.53` | `10.96 / 11.04` | `91.2 / 90.6 k/s` | `7.17 / 20.78 us` |
| `64` | `AMDGPU_WAIT_CS` | `4.93` | `9.46` | `105.7 k/s` | `7.33 / 20.67 us` |
| `64` | `SYNCOBJ_EVENTFD` / `GTT_SPIN` | `5.66 / 4.71` | **`8.82 / 8.92`** | **`113.4 / 112.2 k/s`** | `9.66 / 20.02 us` |

### 3.2 Four Compute Rings (`rings = 0xf`, `N = 1, 4, 16, 32, 64`)

| Depth `N` | Wait Primitive | Sub (`us/IB`) | Total (`us/IB`) | Rate (`k/s`) | GPU `dTS` (`p50 / p99`) |
| --- | --- | --- | --- | --- | --- |
| `1` | `AMDGPU_WAIT_CS` / `GTT_SPIN` | `5.39 / 5.40` | `32.10 / 15.73` | `31.2 / 63.6 k/s` | — |
| `4` | `AMDGPU_WAIT_CS` | `5.25` | `9.30` | `107.5 k/s` | `3.61 / 7.05 us` |
| `4` | `SYNCOBJ_WAIT(bin)` / `TIMELINE_WAIT` | `5.63 / 5.89` | `9.94 / 10.92` | `100.6 / 91.6 k/s` | `5.45 / 7.37 us` |
| `4` | `sync_file+epoll` / `SYNCOBJ_EVENTFD` | `5.64 / 6.16` | `12.85 / 12.59` | `77.8 / 79.4 k/s` | `5.45 / 7.61 us` |
| `16` | `AMDGPU_WAIT_CS` | `5.26` | `6.33` | `158.0 k/s` | `5.37 / 9.50 us` |
| `32` | `AMDGPU_WAIT_CS` | `5.29` | `5.82` | `171.9 k/s` | `4.97 / 9.50 us` |
| **`64`** | **`AMDGPU_WAIT_CS`** | **`5.34`** | **`5.65`** | **`176.9 k/s`** | **`5.21 / 10.82 us`** |
| `64` | `SYNCOBJ_WAIT(bin)` | `5.97` | `6.23` | `160.6 k/s` | `6.05 / 9.54 us` |
| `64` | `TIMELINE_WAIT` / `+DEADLINE` | `6.25 / 6.32` | `6.53 / 6.86` | `153.0 / 145.7 k/s` | `6.13 / 13.75 us` |
| `64` | `sync_file+epoll` | `5.88` | `6.28` | `159.3 k/s` | `5.85 / 13.31 us` |
| `64` | `SYNCOBJ_EVENTFD` | `6.19` | `6.49` | `154.1 k/s` | `6.05 / 14.95 us` |
| **`64`** | **`GTT_SPIN` (0-wait)** | **`5.35`** | **`5.46`** | **`183.3 k/s`** | **`5.49 / 12.94 us`** |

---

## 4. Key Takeaways: `io_uring` / Event-Driven Syncobjs vs DRM `ioctl`

1. **4-ring striping breaks the single-ring `drm_sched` floor (`176.9–183.3 k/s`):**
   - Single-ring GPU inter-IB stride hits a floor of **`7.2–7.3 us`** (`p99 ~20.7 us`, `~106 k/s`) due to `amdgpu.sched_hw_submission = 2`.
   - Striping across all **4 compute rings** lowers GPU inter-IB stride to **`5.2–5.5 us`** (`p99 9.5–12.9 us`) and saturates the `5.34 us` CPU `AMDGPU_CS` syscall ceiling at **`176.9 k/s` (`AMDGPU_WAIT_CS`)** / **`183.3 k/s` (`GTT_SPIN`)**.
2. **Why `AMDGPU_WAIT_CS` beats `SYNCOBJ` / `sync_file` / `eventfd` / `io_uring` for raw compute-only stride throughput:**
   - Because `amdgpu` has no `f_op->uring_cmd`, **every submission still pays `ioctl(AMDGPU_CS)`**, AND attaching a syncobj chunk adds **`+0.6–1.4 us/CS` (binary)** or **`+0.9–3.5 us/CS` (timeline)** on every single submit — costing `10–15%` peak submission rate (`153–160 k/s` vs `176.9 k/s`) even before counting wait-side `sync_file` export (`+4.89 us`) or `eventfd` bind (`+2.17 us`).
   - `DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE` shows no speedup on warm continuous compute loops (and adds `~0.3 us` overhead at `N=64`).
3. **When to use `io_uring` + `DRM_IOCTL_SYNCOBJ_EVENTFD`:**
   - Use **`DRM_IOCTL_SYNCOBJ_EVENTFD` (`2.17 us`, zero fd churn) + `io_uring` multishot `IORING_OP_READ` / `POLL_ADD`** (on unconfined hosts where `io_uring_disabled=0`) when integrating GPU completions into a **unified async event loop** alongside sockets/NVMe/timers without spawning blocking `WAIT_CS` threads.
   - Prefer `SYNCOBJ_EVENTFD` over `SYNCOBJ_HANDLE_TO_FD(SYNC_FILE)` (**2.25x lower kernel overhead** and zero per-frame `fd`/`close()` churn).
   - For minimum latency and maximum GPU-only dispatch rate, skip kernel submission altogether with a **userspace ring trap (`1.1–4.9 us`, `docs/07`)** or batch `K = 256..4096` dispatches per IB (`docs/05`).
