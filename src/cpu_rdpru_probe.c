/*
 * cpu_rdpru_probe.c - AMD Zen 4 RDPRU (0F 01 FD) hardware characterization (64-bit)
 *
 * Empirically characterizes:
 *   1. Allowed RDPRU ECX registers (CPUID 0x80000008.EBX[4] / EDX[31:16],
 *      sweep 0..65535 + high/MSR-like ranges).
 *   2. Observable RAX/RDX/RCX/RFLAGS behaviour (poisoning, upper-32 zeroing,
 *      RCX upper-32 ignoring & preservation, MPERF/APERF/RDTSC rate & latency).
 *   3. Prefix matrix (NP, 66, F3, F2, F0/LOCK, 67, seg overrides, REX 40..4F,
 *      multi-prefix combos, VEX2/VEX3/EVEX, 15B vs 16B #GP).
 *   4. Cross-page (RX -> RW/NX & PROT_NONE) and cross-cacheline (64B warm &
 *      clflush cold) behaviour, inspecting exact ucontext RAX/RDX/RCX at fault.
 */

#include <tailslayer/ts_hw.h>

#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#if !defined(__x86_64__)
#error "cpu_rdpru_probe.c requires x86-64"
#endif

static void cpuid_ex(uint32_t leaf, uint32_t sub,
                     uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid"
                     : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(sub));
}

static sigjmp_buf        g_jb;
static volatile int      g_sig, g_code;
static volatile uint64_t g_trap, g_err, g_rip, g_addr;
static volatile uint64_t g_rax, g_rdx, g_rcx, g_efl;
static uint8_t          *g_pages;
static uint8_t           g_alt_stack[65536];
static volatile uint64_t g_fn;

#define POISON_RAX 0xCAFEBABEDEADBEEFULL
#define POISON_RDX 0x1122334455667788ULL

static void handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    g_sig  = sig;
    g_code = si->si_code;
    g_trap = (uint64_t)uc->uc_mcontext.gregs[REG_TRAPNO];
    g_err  = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
    g_rip  = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    g_addr = (uint64_t)(uintptr_t)si->si_addr;
    g_rax  = (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
    g_rdx  = (uint64_t)uc->uc_mcontext.gregs[REG_RDX];
    g_rcx  = (uint64_t)uc->uc_mcontext.gregs[REG_RCX];
    g_efl  = (uint64_t)uc->uc_mcontext.gregs[REG_EFL];
    siglongjmp(g_jb, 1);
}

static int exec_at_offset(int off, const uint8_t *code, int len,
                          uint64_t init_rax, uint64_t init_rdx, uint64_t init_rcx,
                          uint64_t *out_rax, uint64_t *out_rdx, uint64_t *out_rcx,
                          uint64_t *out_efl_diff)
{
    uint64_t a = init_rax, d = init_rdx, c = init_rcx;
    uint64_t f0 = 0, f1 = 0;

    mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    memset(g_pages + off, 0x90, 32);
    memcpy(g_pages + off, code, (size_t)len);
    g_pages[off + len] = 0xC3; /* RET */
    mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);

    g_sig = 0; g_code = 0; g_trap = 0; g_err = 0; g_rip = 0; g_addr = 0;
    g_fn = (uint64_t)(uintptr_t)(g_pages + off);

    if (sigsetjmp(g_jb, 1) == 0) {
        __asm__ volatile(
            "pushfq; popq %3\n\t"
            "call *g_fn(%%rip)\n\t"
            "pushfq; popq %4\n\t"
            : "+a"(a), "+d"(d), "+c"(c), "=&r"(f0), "=&r"(f1)
            :
            : "memory", "cc"
        );
        if (out_rax) *out_rax = a;
        if (out_rdx) *out_rdx = d;
        if (out_rcx) *out_rcx = c;
        if (out_efl_diff) *out_efl_diff = (f0 ^ f1);
        return 0;
    }
    if (out_rax) *out_rax = g_rax;
    if (out_rdx) *out_rdx = g_rdx;
    if (out_rcx) *out_rcx = g_rcx;
    if (out_efl_diff) *out_efl_diff = 0;
    return g_sig;
}

static int exec_split(const uint8_t *code, int len, int split, int p2_prot,
                      uint64_t init_rax, uint64_t init_rdx, uint64_t init_rcx)
{
    uint8_t *entry = g_pages + 4096 - split;
    mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    mprotect(g_pages + 4096, 4096, PROT_READ | PROT_WRITE);
    memset(g_pages + 4096, 0x00, 32);
    if (p2_prot == PROT_NONE) memcpy(entry, code, (size_t)split);
    else memcpy(entry, code, (size_t)len);
    mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
    mprotect(g_pages + 4096, 4096, p2_prot);

    g_sig = 0; g_code = 0; g_trap = 0; g_err = 0; g_rip = 0; g_addr = 0;
    g_rax = 0; g_rdx = 0; g_rcx = 0;
    g_fn = (uint64_t)(uintptr_t)entry;

    if (sigsetjmp(g_jb, 1) == 0) {
        __asm__ volatile(
            "jmp *g_fn(%%rip)\n\t"
            :
            : "a"(init_rax), "d"(init_rdx), "c"(init_rcx)
            : "memory"
        );
    }
    return g_sig;
}

static uint64_t rdpru_read(uint32_t ecx_id)
{
    uint32_t lo, hi;
    __asm__ volatile(".byte 0x0f, 0x01, 0xfd"
                     : "=a"(lo), "=d"(hi)
                     : "c"(ecx_id));
    return ((uint64_t)hi << 32) | lo;
}

static int call_rdpru_fast(uint64_t in_rax, uint64_t in_rdx, uint64_t in_rcx,
                           uint64_t *out_rax, uint64_t *out_rdx, uint64_t *out_rcx)
{
    uint64_t ta = in_rax, td = in_rdx, tc = in_rcx;
    g_sig = 0;
    if (sigsetjmp(g_jb, 1) == 0) {
        __asm__ volatile("call *g_fn(%%rip)" : "+a"(ta), "+d"(td), "+c"(tc) :: "memory", "cc");
        *out_rax = ta;
        *out_rdx = td;
        *out_rcx = tc;
        return 0;
    }
    *out_rax = g_rax;
    *out_rdx = g_rdx;
    *out_rcx = g_rcx;
    return g_sig;
}

int main(void)
{
    stack_t ss;
    struct sigaction sa;
    uint32_t a32, b32, c32, d32;
    uint8_t rdpru[3] = { 0x0F, 0x01, 0xFD };
    uint64_t a, d, c, fdiff;
    size_t i;

    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = g_alt_stack;
    ss.ss_size = sizeof(g_alt_stack);
    sigaltstack(&ss, NULL);

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);

    g_pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_pages == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    cpuid_ex(0x80000008U, 0, &a32, &b32, &c32, &d32);
    printf("==========================================================================\n");
    printf("AMD RDPRU (0F 01 FD) 64-bit Hardware Characterization\n");
    printf("==========================================================================\n");
    printf("CPUID 0x80000008: EBX[4](RDPRU)=%u, EDX[31:16](RdpruMaxInput)=%u\n\n",
           (b32 >> 4) & 1U, (d32 >> 16) & 0xFFFFU);

    /* ---- Section 1: Allowed RDPRU ECX registers ---- */
    printf("--- 1. Allowed RDPRU ECX Registers (0..65535 + 5 high/MSR 4K blocks) ---\n");
    mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    memcpy(g_pages, rdpru, 3);
    g_pages[3] = 0xC3;
    mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
    g_fn = (uint64_t)(uintptr_t)g_pages;

    {
        int nz = 0, flt = 0;
        uint32_t reg;
        for (reg = 0; reg < 65536U; reg++) {
            uint64_t ta, td, tc;
            int s = call_rdpru_fast(POISON_RAX, POISON_RDX, 0xAABBCCDD00000000ULL | reg, &ta, &td, &tc);
            if (s != 0) {
                flt++;
            } else if (ta != 0 || td != 0) {
                nz++;
                if (nz <= 16) {
                    printf("  ECX=0x%04X (%s): RAX=%016" PRIx64 " RDX=%016" PRIx64 " RCX=%016" PRIx64 "\n",
                           reg, reg == 0 ? "MPERF" : (reg == 1 ? "APERF" : "EXTRA"), ta, td, tc);
                }
            }
        }
        printf("  Sweep 0x0000..0xFFFF: nonzero=%d, faults=%d\n", nz, flt);
    }

    {
        static const uint32_t bases[] = { 0x00010000U, 0x80000000U, 0xC0000000U, 0xC0010000U, 0xFFFFF000U };
        int nz = 0, flt = 0;
        size_t bi;
        for (bi = 0; bi < sizeof(bases) / sizeof(bases[0]); bi++) {
            uint32_t off;
            for (off = 0; off < 4096U; off++) {
                uint64_t ta, td, tc;
                int s = call_rdpru_fast(POISON_RAX, POISON_RDX, (uint64_t)(bases[bi] + off), &ta, &td, &tc);
                if (s != 0) flt++;
                else if (ta != 0 || td != 0) {
                    nz++;
                    printf("  High ECX=0x%08X -> RAX=%016" PRIx64 " RDX=%016" PRIx64 "\n",
                           bases[bi] + off, ta, td);
                }
            }
        }
        printf("  High/MSR ranges (5 x 4096 = 20480 values): nonzero=%d, faults=%d\n\n", nz, flt);
    }

    /* ---- Section 2: Observable RAX/RDX/RCX/RFLAGS & frequency/latency ---- */
    printf("--- 2. Observable RAX / RDX / RCX / RFLAGS & Rate/Latency ---\n");
    {
        static const uint64_t rcx_tests[] = {
            0x0000000000000000ULL, 0x0000000000000001ULL, 0x0000000000000002ULL,
            0xDEADBEEF00000000ULL, 0xDEADBEEF00000001ULL, 0xDEADBEEF00000002ULL,
            0x00000000FFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL
        };
        for (i = 0; i < sizeof(rcx_tests) / sizeof(rcx_tests[0]); i++) {
            int s = exec_at_offset(0, rdpru, 3, POISON_RAX, POISON_RDX, rcx_tests[i], &a, &d, &c, &fdiff);
            printf("  in RCX=%016" PRIx64 " -> sig=%d RAX=%016" PRIx64 " RDX=%016" PRIx64
                   " RCX=%016" PRIx64 " efl_diff=%" PRIx64 "\n",
                   rcx_tests[i], s, a, d, c, fdiff);
        }
    }

    /* Compare MPERF, APERF, and RDTSC over a busy spin loop */
    {
        uint64_t m0, m1, a0, a1, t0, t1;
        volatile uint64_t sink = 0;
        uint32_t k;
        t0 = ts_rdtscp_lfence();
        m0 = rdpru_read(0);
        a0 = rdpru_read(1);
        for (k = 0; k < 2000000U; k++) sink += k;
        t1 = ts_rdtscp_lfence();
        m1 = rdpru_read(0);
        a1 = rdpru_read(1);
        (void)sink;
        printf("  Spin deltas: dTSC=%" PRIu64 " dMPERF=%" PRIu64 " dAPERF=%" PRIu64
               " | MPERF/TSC=%.4f APERF/MPERF=%.3fx\n",
               t1 - t0, m1 - m0, a1 - a0,
               (double)(m1 - m0) / (double)(t1 - t0),
               (double)(a1 - a0) / (double)(m1 - m0));
    }

    /* Raw latency comparison: back-to-back RDPRU(MPERF), RDPRU(APERF), RDPRU(2), RDTSC */
    {
        uint64_t best_m = ~0ULL, best_a = ~0ULL, best_2 = ~0ULL, best_t = ~0ULL;
        int it;
        for (it = 0; it < 5000; it++) {
            uint64_t s0, s1;
            s0 = ts_rdtsc_lfence(); (void)rdpru_read(0); s1 = ts_rdtsc_lfence();
            if (s1 - s0 < best_m) best_m = s1 - s0;
            s0 = ts_rdtsc_lfence(); (void)rdpru_read(1); s1 = ts_rdtsc_lfence();
            if (s1 - s0 < best_a) best_a = s1 - s0;
            s0 = ts_rdtsc_lfence(); (void)rdpru_read(2); s1 = ts_rdtsc_lfence();
            if (s1 - s0 < best_2) best_2 = s1 - s0;
            s0 = ts_rdtsc_lfence(); (void)ts_rdtsc_lfence(); s1 = ts_rdtsc_lfence();
            if (s1 - s0 < best_t) best_t = s1 - s0;
        }
        printf("  Min latency (TSC cyc): RDPRU(0)=%" PRIu64 " RDPRU(1)=%" PRIu64
               " RDPRU(2)=%" PRIu64 " RDTSC+LFENCE=%" PRIu64 "\n\n",
               best_m, best_a, best_2, best_t);
    }

    /* ---- Section 3: Prefixes with RDPRU ---- */
    printf("--- 3. Prefixes with RDPRU (0F 01 FD) ---\n");
    {
        static const struct { const char *name; uint8_t b[16]; int len; } pfx[] = {
            { "NP 0F 01 FD",             {0x0F,0x01,0xFD}, 3 },
            { "66 0F 01 FD (OSZ)",       {0x66,0x0F,0x01,0xFD}, 4 },
            { "F3 0F 01 FD (REP)",       {0xF3,0x0F,0x01,0xFD}, 4 },
            { "F2 0F 01 FD (REPNE)",     {0xF2,0x0F,0x01,0xFD}, 4 },
            { "F0 0F 01 FD (LOCK)",      {0xF0,0x0F,0x01,0xFD}, 4 },
            { "67 0F 01 FD (ASZ)",       {0x67,0x0F,0x01,0xFD}, 4 },
            { "26 0F 01 FD (ES)",        {0x26,0x0F,0x01,0xFD}, 4 },
            { "2E 0F 01 FD (CS)",        {0x2E,0x0F,0x01,0xFD}, 4 },
            { "36 0F 01 FD (SS)",        {0x36,0x0F,0x01,0xFD}, 4 },
            { "3E 0F 01 FD (DS)",        {0x3E,0x0F,0x01,0xFD}, 4 },
            { "64 0F 01 FD (FS)",        {0x64,0x0F,0x01,0xFD}, 4 },
            { "65 0F 01 FD (GS)",        {0x65,0x0F,0x01,0xFD}, 4 },
            { "40 0F 01 FD (REX)",       {0x40,0x0F,0x01,0xFD}, 4 },
            { "41 0F 01 FD (REX.B)",     {0x41,0x0F,0x01,0xFD}, 4 },
            { "44 0F 01 FD (REX.R)",     {0x44,0x0F,0x01,0xFD}, 4 },
            { "48 0F 01 FD (REX.W)",     {0x48,0x0F,0x01,0xFD}, 4 },
            { "4F 0F 01 FD (REX.WRXB)",  {0x4F,0x0F,0x01,0xFD}, 4 },
            { "66 48 0F 01 FD",          {0x66,0x48,0x0F,0x01,0xFD}, 5 },
            { "48 66 0F 01 FD",          {0x48,0x66,0x0F,0x01,0xFD}, 5 },
            { "F3 48 0F 01 FD",          {0xF3,0x48,0x0F,0x01,0xFD}, 5 },
            { "F2 48 0F 01 FD",          {0xF2,0x48,0x0F,0x01,0xFD}, 5 },
            { "66 F3 0F 01 FD",          {0x66,0xF3,0x0F,0x01,0xFD}, 5 },
            { "F3 66 0F 01 FD",          {0xF3,0x66,0x0F,0x01,0xFD}, 5 },
            { "66 F2 0F 01 FD",          {0x66,0xF2,0x0F,0x01,0xFD}, 5 },
            { "C5 F8 01 FD (VEX2.NP)",   {0xC5,0xF8,0x01,0xFD}, 4 },
            { "C5 F9 01 FD (VEX2.66)",   {0xC5,0xF9,0x01,0xFD}, 4 },
            { "C5 FA 01 FD (VEX2.F3)",   {0xC5,0xFA,0x01,0xFD}, 4 },
            { "C5 FB 01 FD (VEX2.F2)",   {0xC5,0xFB,0x01,0xFD}, 4 },
            { "C4 E1 78 01 FD (VEX3.0F)",{0xC4,0xE1,0x78,0x01,0xFD}, 5 },
            { "62 F1 7C 48 01 FD (EVEX)",{0x62,0xF1,0x7C,0x48,0x01,0xFD}, 6 },
            { "12x2E + 0F 01 FD (15B)",  {0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD}, 15 },
            { "13x2E + 0F 01 FD (16B)",  {0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD}, 16 },
        };
        for (i = 0; i < sizeof(pfx) / sizeof(pfx[0]); i++) {
            int s = exec_at_offset(0, pfx[i].b, pfx[i].len, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, &fdiff);
            const char *res = (s == 0) ? "EXEC" : (s == SIGILL ? "#UD" : (g_trap == 13 ? "#GP" : "OTH"));
            int read_ok = (a != POISON_RAX && d != POISON_RDX && (a >> 32) == 0 && (d >> 32) == 0);
            printf("  %-26s -> %-4s (sig=%2d trap=%2" PRIu64 ") RAX=%016" PRIx64 " RDX=%016" PRIx64 " %s\n",
                   pfx[i].name, res, s, g_trap, a, d, read_ok ? "[MPERF]" : "[UNCHANGED]");
        }
        printf("\n");
    }

    /* ---- Section 4: Cross-page & cross-cacheline predecoded-at-fault ---- */
    printf("--- 4. Cross-Page (RX -> RW/NX & PROT_NONE) & Cross-Cacheline Fault Audit ---\n");
    {
        int pm, split;
        uint64_t p2 = (uint64_t)(uintptr_t)(g_pages + 4096);
        for (pm = 0; pm < 2; pm++) {
            int prot = pm ? PROT_NONE : (PROT_READ | PROT_WRITE);
            const char *pn = pm ? "NONE" : "RW(NX)";
            for (split = 1; split <= 3; split++) {
                int s = exec_split(rdpru, 3, split, prot, POISON_RAX, POISON_RDX, 0ULL);
                int read_ok = (g_rax != POISON_RAX && g_rdx != POISON_RDX);
                printf("  0F 01 FD split=%d/3 p2=%-6s -> sig=%2d trap=%2" PRIu64 " err=0x%02" PRIx64
                       " rip_off=%+ld RAX=%016" PRIx64 " RDX=%016" PRIx64 " %s\n",
                       split, pn, s, g_trap, g_err, (long)(g_rip - (p2 - (uint64_t)split)),
                       g_rax, g_rdx, read_ok ? "[READ LIVE MPERF]" : "[POISON UNTOUCHED]");
            }
        }
    }

    /* Prefixed RDPRU split across RX -> RW(NX) */
    {
        static const struct { const char *name; uint8_t b[16]; int len; } psp[] = {
            { "66 0F 01 FD",      {0x66,0x0F,0x01,0xFD}, 4 },
            { "F3 0F 01 FD",      {0xF3,0x0F,0x01,0xFD}, 4 },
            { "F2 0F 01 FD",      {0xF2,0x0F,0x01,0xFD}, 4 },
            { "F0 0F 01 FD",      {0xF0,0x0F,0x01,0xFD}, 4 },
            { "48 0F 01 FD",      {0x48,0x0F,0x01,0xFD}, 4 },
            { "C5 F8 01 FD",      {0xC5,0xF8,0x01,0xFD}, 4 },
            { "13x2E + 0F 01 FD", {0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD}, 16 },
        };
        uint64_t p2 = (uint64_t)(uintptr_t)(g_pages + 4096);
        for (i = 0; i < sizeof(psp) / sizeof(psp[0]); i++) {
            int split;
            printf("  %-18s (RW/NX): ", psp[i].name);
            for (split = 1; split <= psp[i].len; split++) {
                int s = exec_split(psp[i].b, psp[i].len, split, PROT_READ | PROT_WRITE,
                                   POISON_RAX, POISON_RDX, 0ULL);
                const char *tag = (s == SIGILL) ? "UD" : (g_trap == 13 ? "GP" : (g_rip == p2 ? "EXEC->PF" : "PF"));
                int mod = (g_rax != POISON_RAX || g_rdx != POISON_RDX);
                printf("%d:%s%s ", split, tag, mod ? "(READ)" : "");
            }
            printf("\n");
        }
    }

    /* Cross-cacheline (64B boundary @ off 60..64): warm vs clflush cold + fault ordering */
    printf("\n  Cross-cacheline (64B boundary @ offset 60..64):\n");
    {
        int off;
        for (off = 60; off <= 64; off++) {
            int s = exec_at_offset(off, rdpru, 3, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, &fdiff);
            uint64_t best_warm = ~0ULL, best_cold = ~0ULL;
            int it;
            for (it = 0; it < 2000; it++) {
                uint64_t s0 = ts_rdtscp_lfence();
                uint64_t ta = 0, td = 0, tc = 0;
                __asm__ volatile("call *g_fn(%%rip)" : "+a"(ta), "+d"(td), "+c"(tc) :: "memory", "cc");
                uint64_t s1 = ts_rdtscp_lfence();
                if (s1 - s0 < best_warm) best_warm = s1 - s0;
            }
            for (it = 0; it < 200; it++) {
                ts_clflush(g_pages);
                ts_clflush(g_pages + 64);
                ts_mfence();
                uint64_t s0 = ts_rdtscp_lfence();
                uint64_t ta = 0, td = 0, tc = 0;
                __asm__ volatile("call *g_fn(%%rip)" : "+a"(ta), "+d"(td), "+c"(tc) :: "memory", "cc");
                uint64_t s1 = ts_rdtscp_lfence();
                if (s1 - s0 < best_cold) best_cold = s1 - s0;
            }
            printf("    off=%2d (%-8s): sig=%d RAX=%016" PRIx64 " RDX=%016" PRIx64
                   " warm=%" PRIu64 "c cold_clflush=%" PRIu64 "c\n",
                   off, (off == 62) ? "0F 01|FD" : (off == 63) ? "0F|01 FD" : "aligned",
                   s, a, d, best_warm, best_cold);
        }
    }

    /* Fault immediately before vs immediately after cross-cacheline RDPRU */
    printf("\n  Fault ordering around cross-cacheline RDPRU:\n");
    {
        /* A: RDPRU ; UD2 -> RDPRU retires, fault at +3 sees live MPERF */
        uint8_t rdpru_ud2[5] = { 0x0F, 0x01, 0xFD, 0x0F, 0x0B };
        /* B: UD2 ; RDPRU -> fault at +0, RDPRU never retires, poison untouched */
        uint8_t ud2_rdpru[5] = { 0x0F, 0x0B, 0x0F, 0x01, 0xFD };
        /* C: MOV R8, [0] (4C 8B 04 25 00 00 00 00) ; RDPRU -> data #PF before RDPRU */
        uint8_t load0_rdpru[11] = { 0x4C,0x8B,0x04,0x25,0,0,0,0, 0x0F,0x01,0xFD };
        /* D: RDPRU ; MOV R8, [0] -> RDPRU retires before data #PF at +3 */
        uint8_t rdpru_load0[11] = { 0x0F,0x01,0xFD, 0x4C,0x8B,0x04,0x25,0,0,0,0 };
        int off;
        for (off = 62; off <= 63; off++) {
            int s1 = exec_at_offset(off, rdpru_ud2, 5, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, NULL);
            printf("    off=%2d RDPRU;UD2   -> sig=%2d trap=%2" PRIu64 " rip_off=%+ld RAX=%016" PRIx64 " (%s)\n",
                   off, s1, g_trap, (long)(g_rip - (uint64_t)(uintptr_t)(g_pages + off)), a,
                   (a != POISON_RAX) ? "READ LIVE MPERF" : "POISON");
            int s2 = exec_at_offset(off, ud2_rdpru, 5, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, NULL);
            printf("    off=%2d UD2;RDPRU   -> sig=%2d trap=%2" PRIu64 " rip_off=%+ld RAX=%016" PRIx64 " (%s)\n",
                   off, s2, g_trap, (long)(g_rip - (uint64_t)(uintptr_t)(g_pages + off)), a,
                   (a != POISON_RAX) ? "READ!" : "POISON UNTOUCHED");
            int s3 = exec_at_offset(off - 8, load0_rdpru, 11, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, NULL);
            printf("    off=%2d LD[0];RDPRU -> sig=%2d trap=%2" PRIu64 " rip_off=%+ld RAX=%016" PRIx64 " (%s)\n",
                   off, s3, g_trap, (long)(g_rip - (uint64_t)(uintptr_t)(g_pages + off - 8)), a,
                   (a != POISON_RAX) ? "READ!" : "POISON UNTOUCHED");
            int s4 = exec_at_offset(off, rdpru_load0, 11, POISON_RAX, POISON_RDX, 0ULL, &a, &d, &c, NULL);
            printf("    off=%2d RDPRU;LD[0] -> sig=%2d trap=%2" PRIu64 " rip_off=%+ld RAX=%016" PRIx64 " (%s)\n",
                   off, s4, g_trap, (long)(g_rip - (uint64_t)(uintptr_t)(g_pages + off)), a,
                   (a != POISON_RAX) ? "READ LIVE MPERF" : "POISON");
        }
    }

    return 0;
}
