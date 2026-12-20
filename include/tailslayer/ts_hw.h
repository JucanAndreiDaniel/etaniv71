/*
 * ts_hw.h — Minimal-dependency C99 hardware primitives for Tailslayer
 *
 * Compatible with both standard C99 toolchains (gcc/clang) and xspe's tools/xcc
 * (including cbcaot AOT compilation on x86-64 and AArch64).
 *
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#ifndef TAILSLAYER_TS_HW_H
#define TAILSLAYER_TS_HW_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#if defined(__xspe_cc__)
#include <immintrin.h>
#endif

#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0x40000
#endif

#ifndef MAP_HUGE_SHIFT
#define MAP_HUGE_SHIFT 26
#endif

#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif

#define TS_SIZE_2M  ((size_t)1u << 21)
#define TS_SIZE_1G  ((size_t)1u << 30)

enum ts_mem_mode {
    TS_MEM_FAILED  = 0,
    TS_MEM_NORMAL  = 1,
    TS_MEM_THP     = 2,
    TS_MEM_HUGE_2M = 3,
    TS_MEM_HUGE_1G = 4
};

static inline const char *ts_mem_mode_name(int mode)
{
    switch (mode) {
    case TS_MEM_HUGE_1G: return "1GB hugetlb";
    case TS_MEM_HUGE_2M: return "2MB hugetlb";
    case TS_MEM_THP:     return "anon+MADV_HUGEPAGE";
    case TS_MEM_NORMAL:  return "anon mmap";
    default:             return "failed";
    }
}

/* ---- Cache line flush, fences, and timestamp counter ---- */

#if defined(__xspe_cc__)

static inline void ts_clflush(const volatile void *addr)
{
    _mm_clflush((const void *)addr);
}

static inline void ts_mfence(void)
{
    _mm_mfence();
}

static inline void ts_lfence(void)
{
    _mm_lfence();
}

static inline void ts_pause(void)
{
    _mm_pause();
}

static inline uint64_t ts_rdtsc_lfence(void)
{
    _mm_lfence();
    return (uint64_t)__rdtsc();
}

static inline uint64_t ts_rdtscp_lfence(void)
{
    uint64_t t;
    _mm_lfence();
    t = (uint64_t)__rdtsc();
    _mm_lfence();
    return t;
}

static inline void ts_sink_u8(uint8_t val)
{
    volatile uint8_t sink = val;
    (void)sink;
}

#elif defined(__x86_64__) || defined(__i386__)

static inline void ts_clflush(const volatile void *addr)
{
    __asm__ __volatile__("clflush (%0)" :: "r"(addr) : "memory");
}

static inline void ts_mfence(void)
{
    __asm__ __volatile__("mfence" ::: "memory");
}

static inline void ts_lfence(void)
{
    __asm__ __volatile__("lfence" ::: "memory");
}

static inline void ts_pause(void)
{
    __asm__ __volatile__("pause" ::: "memory");
}

static inline uint64_t ts_rdtsc_lfence(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__(
        "lfence\n\t"
        "rdtsc"
        : "=a"(lo), "=d"(hi)
        :
        : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline uint64_t ts_rdtscp_lfence(void)
{
    uint32_t lo, hi, aux;
    __asm__ __volatile__(
        "rdtscp\n\t"
        "lfence"
        : "=a"(lo), "=d"(hi), "=c"(aux)
        :
        : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void ts_sink_u8(uint8_t val)
{
    __asm__ __volatile__("" :: "r"(val));
}

#elif defined(__aarch64__)

static inline void ts_clflush(const volatile void *addr)
{
    __asm__ __volatile__("dc civac, %0" :: "r"(addr) : "memory");
}

static inline void ts_mfence(void)
{
    __asm__ __volatile__("dsb sy" ::: "memory");
}

static inline void ts_lfence(void)
{
    __asm__ __volatile__("isb" ::: "memory");
}

static inline void ts_pause(void)
{
    __asm__ __volatile__("yield" ::: "memory");
}

static inline uint64_t ts_rdtsc_lfence(void)
{
    uint64_t v;
    __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
}

static inline uint64_t ts_rdtscp_lfence(void)
{
    uint64_t v;
    __asm__ __volatile__("dsb sy\n\tisb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(v) :: "memory");
    return v;
}

static inline void ts_sink_u8(uint8_t val)
{
    __asm__ __volatile__("" :: "r"(val));
}

#else

static inline void ts_clflush(const volatile void *addr) { (void)addr; }
static inline void ts_mfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void ts_lfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void ts_pause(void)  {}

static inline uint64_t ts_rdtsc_lfence(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t ts_rdtscp_lfence(void)
{
    return ts_rdtsc_lfence();
}

static inline void ts_sink_u8(uint8_t val)
{
    volatile uint8_t sink = val;
    (void)sink;
}

#endif

static inline uint64_t ts_timed_load_u8(const volatile uint8_t *addr, uint64_t *out_t0)
{
    uint64_t t0, t1;
    uint8_t val;

    ts_clflush(addr);
    ts_mfence();
    ts_lfence();
    t0 = ts_rdtsc_lfence();
    val = *addr;
    ts_sink_u8(val);
    t1 = ts_rdtscp_lfence();
    if (out_t0 != NULL)
        *out_t0 = t0;
    return t1 - t0;
}

/* ---- OS helpers (Linux, compatible with both glibc and xcc libc) ---- */

static int ts_cached_ncpus_ = 0;

static inline int ts_online_cpus(void)
{
    int v = __atomic_load_n(&ts_cached_ncpus_, __ATOMIC_RELAXED);
    if (v <= 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        v = (n > 0 && n <= 1024) ? (int)n : 1;
        __atomic_store_n(&ts_cached_ncpus_, v, __ATOMIC_RELAXED);
    }
    return v;
}

static inline int ts_pin_to_core(int core_id)
{
    cpu_set_t cpuset;
    if (core_id < 0 || core_id >= 1024)
        return -1;
    (void)ts_online_cpus();
    CPU_ZERO(&cpuset);
    CPU_SET((unsigned)core_id, &cpuset);
    return (int)syscall(SYS_sched_setaffinity, (long)0, (long)sizeof(cpuset), (long)&cpuset);
}

static inline void ts_sleep_us(uint64_t us)
{
    struct timespec req;
    req.tv_sec  = (time_t)(us / 1000000ULL);
    req.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    nanosleep(&req, NULL);
}

static inline int ts_compute_channel(uint64_t phys, int channel_bit)
{
    return (int)((phys >> (unsigned)channel_bit) & 1ULL);
}

static inline uint64_t ts_virt_to_phys(uint64_t vaddr)
{
    int fd;
    uint64_t entry = 0;
    uint64_t pfn;
    off_t offset;

    fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0)
        return 0;
    offset = (off_t)((vaddr / 4096ULL) * 8ULL);
    if (pread(fd, &entry, 8, offset) != 8) {
        close(fd);
        return 0;
    }
    close(fd);
    if ((entry & (1ULL << 63)) == 0)
        return 0;
    pfn = entry & ((1ULL << 55) - 1ULL);
    if (pfn == 0)
        return 0; /* unprivileged kernel hides PFNs */
    return (pfn * 4096ULL) | (vaddr & 0xFFFULL);
}

static inline double ts_calibrate_tsc_ghz(void)
{
    struct timespec t0, t1, req;
    uint64_t tsc0, tsc1;
    double elapsed_ns;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    tsc0 = ts_rdtsc_lfence();

    req.tv_sec = 0;
    req.tv_nsec = 100000000L; /* 100 ms */
    nanosleep(&req, NULL);

    tsc1 = ts_rdtscp_lfence();
    clock_gettime(CLOCK_MONOTONIC, &t1);

    elapsed_ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
                 (double)(t1.tv_nsec - t0.tv_nsec);
    if (elapsed_ns <= 0.0)
        return 1.0;
    return (double)(tsc1 - tsc0) / elapsed_ns;
}

/*
 * Allocate a DRAM-backed memory region with graceful fallback for Docker /
 * unprivileged environments where hugetlb pages or large mlock limits are absent.
 */
static inline void *ts_alloc_dram_region(size_t huge_bytes,
                                         size_t fallback_bytes,
                                         int fill_byte,
                                         int try_hugetlb,
                                         size_t *out_bytes,
                                         int *out_mode)
{
    void *p = MAP_FAILED;
    size_t sz = huge_bytes;
    int mode = TS_MEM_FAILED;

    if (try_hugetlb && huge_bytes >= TS_SIZE_1G) {
        p = mmap(NULL, huge_bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | (30 << MAP_HUGE_SHIFT),
                 -1, 0);
        if (p != MAP_FAILED) {
            sz = huge_bytes;
            mode = TS_MEM_HUGE_1G;
        }
    }

    if (p == MAP_FAILED && try_hugetlb && fallback_bytes >= TS_SIZE_2M) {
        size_t sz2m = (fallback_bytes + TS_SIZE_2M - 1u) & ~(TS_SIZE_2M - 1u);
        p = mmap(NULL, sz2m, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | (21 << MAP_HUGE_SHIFT),
                 -1, 0);
        if (p != MAP_FAILED) {
            sz = sz2m;
            mode = TS_MEM_HUGE_2M;
        }
    }

    if (p == MAP_FAILED) {
        sz = fallback_bytes;
        p = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            mode = TS_MEM_NORMAL;
#if !defined(__xspe_cc__)
            if (madvise(p, sz, MADV_HUGEPAGE) == 0)
                mode = TS_MEM_THP;
#endif
        }
    }

    if (p == MAP_FAILED) {
        if (out_bytes) *out_bytes = 0;
        if (out_mode)  *out_mode  = TS_MEM_FAILED;
        return NULL;
    }

    memset(p, fill_byte, sz);

#if !defined(__xspe_cc__)
    (void)mlock(p, sz); /* best-effort: may fail under container RLIMIT_MEMLOCK */
#endif

    if (out_bytes) *out_bytes = sz;
    if (out_mode)  *out_mode  = mode;
    return p;
}

static inline void ts_free_dram_region(void *ptr, size_t bytes)
{
    if (ptr != NULL && bytes > 0)
        munmap(ptr, bytes);
}

static inline size_t ts_ctz_size(size_t v)
{
    size_t n = 0;
    if (v == 0)
        return 0;
    while ((v & 1u) == 0u) {
        v >>= 1u;
        n++;
    }
    return n;
}

static inline void *ts_alloc_aligned64(size_t bytes, void **raw_out)
{
    uintptr_t raw;
    void *p = malloc(bytes + 64u);
    if (p == NULL) {
        if (raw_out) *raw_out = NULL;
        return NULL;
    }
    if (raw_out) *raw_out = p;
    raw = (uintptr_t)p;
    return (void *)((raw + 63u) & ~(uintptr_t)63u);
}

#endif /* TAILSLAYER_TS_HW_H */
