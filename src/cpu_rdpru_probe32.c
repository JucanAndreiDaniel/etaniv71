/*
 * cpu_rdpru_probe32.c - Standalone zero-glibc 32-bit ELF32 AMD RDPRU probe
 *
 * Compiles with:
 *   gcc -m32 -static -nostdlib -fno-pie -no-pie -std=c99 -O2 -Wall -Wextra \
 *       src/cpu_rdpru_probe32.c -o build/gcc/cpu_rdpru_probe32
 *
 * Uses raw Linux i386 int $0x80 syscalls (no 32-bit libc required) and
 * rt_sigaction + rt_sigreturn recovery to characterize RDPRU (0F 01 FD) in
 * 32-bit IA-32 compatibility mode (EAX/EDX/ECX/EFLAGS, prefixes, cross-page
 * and cross-cacheline faults).
 */

#if !defined(__i386__)
#error "cpu_rdpru_probe32.c must be compiled with -m32"
#endif

typedef unsigned char      uint8_t;
typedef unsigned int       uint32_t;
typedef int                int32_t;
typedef unsigned long long uint64_t;
typedef unsigned int       uintptr_t;

/* Linux i386 syscall numbers */
#define SYS_exit         1
#define SYS_write        4
#define SYS_mprotect     125
#define SYS_rt_sigreturn 173
#define SYS_rt_sigaction 174
#define SYS_mmap2        192

#define PROT_NONE   0x0
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4
#define MAP_PRIVATE 0x02
#define MAP_ANON    0x20

#define SIGILL   4
#define SIGTRAP  5
#define SIGSEGV  11
#define SA_SIGINFO  0x00000004U
#define SA_RESTORER 0x04000000U

#define POISON_EAX 0xDEADBEEFU
#define POISON_EDX 0x55667788U

/* i386 Linux kernel rt_sigaction struct */
struct k_sigaction32 {
    void     (*k_sa_handler)(int, void *, void *);
    uint32_t sa_flags;
    void     (*sa_restorer)(void);
    uint64_t sa_mask;
};

/* i386 Linux ucontext_t (arch/x86/include/uapi/asm/ucontext.h) */
struct i386_sigcontext {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp;
    uint32_t ebx, edx, ecx, eax;
    uint32_t trapno, err, eip, cs;
    uint32_t eflags, esp_at_signal, ss;
};

struct i386_ucontext {
    uint32_t uc_flags;
    uint32_t uc_link;
    uint32_t ss_sp;
    uint32_t ss_flags;
    uint32_t ss_size;
    struct i386_sigcontext sc;
};

/* ---- Raw i386 syscalls ---- */

static inline int32_t sc1(int32_t n, uint32_t a1)
{
    int32_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a1) : "memory");
    return r;
}

static inline int32_t sc3(int32_t n, uint32_t a1, uint32_t a2, uint32_t a3)
{
    int32_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a1), "c"(a2), "d"(a3) : "memory");
    return r;
}

static inline int32_t sc4(int32_t n, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4)
{
    int32_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a1), "c"(a2), "d"(a3), "S"(a4) : "memory");
    return r;
}

static uint32_t sys_mmap2(uint32_t len, uint32_t prot, uint32_t flags)
{
    uint32_t r;
    __asm__ volatile(
        "pushl %%ebp\n\t"
        "xorl %%ebp, %%ebp\n\t"
        "int $0x80\n\t"
        "popl %%ebp\n\t"
        : "=a"(r)
        : "a"(SYS_mmap2), "b"(0U), "c"(len), "d"(prot), "S"(flags), "D"(0xFFFFFFFFU)
        : "memory"
    );
    return r;
}

static void sys_mprotect(void *addr, uint32_t len, uint32_t prot)
{
    (void)sc3(SYS_mprotect, (uint32_t)(uintptr_t)addr, len, prot);
}

static void sys_exit(int code)
{
    (void)sc1(SYS_exit, (uint32_t)code);
    for (;;) {}
}

/* ---- Minimal freestanding I/O & memory helpers ---- */

static void out_write(const char *s, uint32_t n)
{
    (void)sc3(SYS_write, 1U, (uint32_t)(uintptr_t)s, n);
}

static void out_str(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    out_write(s, n);
}

static void out_hex32(uint32_t v)
{
    static const char hx[16] = "0123456789abcdef";
    char buf[8];
    int i;
    for (i = 7; i >= 0; i--) {
        buf[i] = hx[v & 0xFU];
        v >>= 4;
    }
    out_write(buf, 8);
}

static void out_u32(uint32_t v)
{
    char buf[12];
    int i = 0;
    if (v == 0) {
        out_write("0", 1);
        return;
    }
    while (v > 0) {
        buf[i++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (i > 0) {
        i--;
        out_write(&buf[i], 1);
    }
}

static void out_s32(int32_t v)
{
    if (v < 0) {
        out_write("-", 1);
        out_u32((uint32_t)(-v));
    } else {
        out_write("+", 1);
        out_u32((uint32_t)v);
    }
}

static void mem_copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) dst[i] = src[i];
}

static void mem_fill(uint8_t *dst, uint8_t v, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) dst[i] = v;
}

/* ---- Signal handling & fault recovery (zero libc) ---- */

static volatile uint32_t g_sig, g_trap, g_err, g_eip;
static volatile uint32_t g_eax, g_edx, g_ecx, g_efl;
static volatile uint32_t g_rec_eip, g_rec_esp, g_rec_ebp;
static uint8_t          *g_pages;

__attribute__((naked))
static void restorer_rt(void)
{
    __asm__ volatile(
        "movl $173, %eax\n\t"
        "int $0x80\n\t"
    );
}

static void sig_handler(int sig, void *si, void *ucv)
{
    struct i386_ucontext *uc = (struct i386_ucontext *)ucv;
    (void)si;
    g_sig  = (uint32_t)sig;
    g_trap = uc->sc.trapno;
    g_err  = uc->sc.err;
    g_eip  = uc->sc.eip;
    g_eax  = uc->sc.eax;
    g_edx  = uc->sc.edx;
    g_ecx  = uc->sc.ecx;
    g_efl  = uc->sc.eflags;

    /* Redirect execution cleanly to recovery label on rt_sigreturn */
    uc->sc.eip = g_rec_eip;
    uc->sc.esp = g_rec_esp;
    uc->sc.ebp = g_rec_ebp;
    uc->sc.eflags &= ~0x40500U; /* clear DF, TF, AC */
}

static void install_signal(int sig)
{
    struct k_sigaction32 ksa;
    ksa.k_sa_handler = sig_handler;
    ksa.sa_flags     = SA_SIGINFO | SA_RESTORER;
    ksa.sa_restorer  = restorer_rt;
    ksa.sa_mask      = 0;
    (void)sc4(SYS_rt_sigaction, (uint32_t)sig, (uint32_t)(uintptr_t)&ksa, 0U, 8U);
}

/* Execute snippet at entry (must end with RET for non-faulting calls, or fault) */
static volatile uint32_t g_fn_ptr;
static volatile uint32_t g_in_eax, g_in_edx, g_in_ecx;
static volatile uint32_t g_out_eax, g_out_edx, g_out_ecx, g_efl_diff;

__attribute__((noinline))
static uint32_t run_call_raw(void)
{
    g_sig = 0; g_trap = 0; g_err = 0; g_eip = 0;
    g_out_eax = 0; g_out_edx = 0; g_out_ecx = 0; g_efl_diff = 0;

    __asm__ volatile(
        "pushl %%ebx\n\t"
        "pushl %%esi\n\t"
        "pushl %%edi\n\t"
        "movl %%esp, g_rec_esp\n\t"
        "movl %%ebp, g_rec_ebp\n\t"
        "movl $1f, g_rec_eip\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        "movl g_in_eax, %%eax\n\t"
        "movl g_in_edx, %%edx\n\t"
        "movl g_in_ecx, %%ecx\n\t"
        "call *g_fn_ptr\n\t"
        "pushfl\n\t"
        "popl %%edi\n\t"
        "xorl %%esi, %%edi\n\t"
        "movl %%eax, g_out_eax\n\t"
        "movl %%edx, g_out_edx\n\t"
        "movl %%ecx, g_out_ecx\n\t"
        "movl %%edi, g_efl_diff\n\t"
        "1:\n\t"
        "popl %%edi\n\t"
        "popl %%esi\n\t"
        "popl %%ebx\n\t"
        ::: "eax", "ecx", "edx", "memory", "cc"
    );

    if (g_sig != 0) {
        g_out_eax = g_eax;
        g_out_edx = g_edx;
        g_out_ecx = g_ecx;
    }
    return g_sig;
}

static uint32_t exec_at_off(uint32_t off, const uint8_t *code, uint32_t len,
                            uint32_t eax_in, uint32_t edx_in, uint32_t ecx_in)
{
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    mem_fill(g_pages + off, 0x90, 32);
    mem_copy(g_pages + off, code, len);
    g_pages[off + len] = 0xC3; /* RET */
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);

    g_fn_ptr = (uint32_t)(uintptr_t)(g_pages + off);
    g_in_eax = eax_in;
    g_in_edx = edx_in;
    g_in_ecx = ecx_in;
    return run_call_raw();
}

static uint32_t exec_split(const uint8_t *code, uint32_t len, uint32_t split, uint32_t p2_prot,
                           uint32_t eax_in, uint32_t edx_in, uint32_t ecx_in)
{
    uint8_t *entry = g_pages + 4096 - split;
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    sys_mprotect(g_pages + 4096, 4096, PROT_READ | PROT_WRITE);
    mem_fill(g_pages + 4096, 0x00, 32);
    if (p2_prot == PROT_NONE) mem_copy(entry, code, split);
    else mem_copy(entry, code, len);
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
    sys_mprotect(g_pages + 4096, 4096, p2_prot);

    g_fn_ptr = (uint32_t)(uintptr_t)entry;
    g_in_eax = eax_in;
    g_in_edx = edx_in;
    g_in_ecx = ecx_in;
    return run_call_raw();
}

static void cpuid32(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    uint32_t ra, rb, rc, rd;
    __asm__ volatile("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd) : "a"(leaf), "c"(0U));
    *a = ra; *b = rb; *c = rc; *d = rd;
}

static void probe_main(void)
{
    uint32_t ca, cb, cc, cd;
    uint8_t rdpru[3] = { 0x0F, 0x01, 0xFD };
    uint32_t i;

    install_signal(SIGILL);
    install_signal(SIGSEGV);
    install_signal(SIGTRAP);

    g_pages = (uint8_t *)(uintptr_t)sys_mmap2(8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON);

    cpuid32(0x80000008U, &ca, &cb, &cc, &cd);
    out_str("==========================================================================\n");
    out_str("AMD RDPRU (0F 01 FD) 32-bit IA-32 ELF32 Hardware Characterization\n");
    out_str("==========================================================================\n");
    out_str("CPUID 0x80000008: EBX[4](RDPRU)="); out_u32((cb >> 4) & 1U);
    out_str(" EDX[31:16](RdpruMaxInput)="); out_u32((cd >> 16) & 0xFFFFU);
    out_str("\n\n");

    /* ---- 1. Allowed RDPRU ECX registers ---- */
    out_str("--- 1. Allowed RDPRU ECX Registers (32-bit mode, 0..65535 + high ranges) ---\n");
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    mem_copy(g_pages, rdpru, 3);
    g_pages[3] = 0xC3;
    sys_mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
    g_fn_ptr = (uint32_t)(uintptr_t)g_pages;

    {
        uint32_t nz = 0, flt = 0;
        for (i = 0; i < 65536U; i++) {
            uint32_t s;
            g_in_eax = POISON_EAX; g_in_edx = POISON_EDX; g_in_ecx = i;
            s = run_call_raw();
            if (s != 0) flt++;
            else if (g_out_eax != 0 || g_out_edx != 0) {
                nz++;
                if (nz <= 8) {
                    out_str("  ECX=0x"); out_hex32(i);
                    out_str(": EAX="); out_hex32(g_out_eax);
                    out_str(" EDX="); out_hex32(g_out_edx);
                    out_str(" ECX="); out_hex32(g_out_ecx);
                    out_str("\n");
                }
            }
        }
        out_str("  Sweep 0x0000..0xFFFF: nonzero="); out_u32(nz);
        out_str(" faults="); out_u32(flt); out_str("\n");
    }

    {
        static const uint32_t bases[4] = { 0x00010000U, 0x80000000U, 0xC0000000U, 0xC0010000U };
        uint32_t nz = 0, flt = 0, bi, off;
        for (bi = 0; bi < 4; bi++) {
            for (off = 0; off < 1024U; off++) {
                g_in_eax = POISON_EAX; g_in_edx = POISON_EDX; g_in_ecx = bases[bi] + off;
                if (run_call_raw() != 0) flt++;
                else if (g_out_eax != 0 || g_out_edx != 0) nz++;
            }
        }
        out_str("  High/MSR ranges (4 x 1024): nonzero="); out_u32(nz);
        out_str(" faults="); out_u32(flt); out_str("\n\n");
    }

    /* ---- 2. Observable EAX/EDX/ECX/EFLAGS behaviour ---- */
    out_str("--- 2. Observable EAX / EDX / ECX / EFLAGS Behaviour (32-bit mode) ---\n");
    {
        static const uint32_t ecs[5] = { 0U, 1U, 2U, 0x80000000U, 0xFFFFFFFFU };
        for (i = 0; i < 5; i++) {
            uint32_t s = exec_at_off(0, rdpru, 3, POISON_EAX, POISON_EDX, ecs[i]);
            out_str("  in ECX="); out_hex32(ecs[i]);
            out_str(" -> sig="); out_u32(s);
            out_str(" EAX="); out_hex32(g_out_eax);
            out_str(" EDX="); out_hex32(g_out_edx);
            out_str(" ECX="); out_hex32(g_out_ecx);
            out_str(" efl_diff="); out_hex32(g_efl_diff);
            out_str("\n");
        }
        out_str("\n");
    }

    /* ---- 3. Prefixes with RDPRU in 32-bit mode ---- */
    out_str("--- 3. Prefixes with RDPRU (0F 01 FD) in 32-bit Mode ---\n");
    {
        static const struct { const char *name; uint8_t b[16]; uint32_t len; } pfx[] = {
            { "NP 0F 01 FD              ", {0x0F,0x01,0xFD}, 3 },
            { "66 0F 01 FD (OSZ)        ", {0x66,0x0F,0x01,0xFD}, 4 },
            { "F3 0F 01 FD (REP)        ", {0xF3,0x0F,0x01,0xFD}, 4 },
            { "F2 0F 01 FD (REPNE)      ", {0xF2,0x0F,0x01,0xFD}, 4 },
            { "F0 0F 01 FD (LOCK)       ", {0xF0,0x0F,0x01,0xFD}, 4 },
            { "67 0F 01 FD (ASZ)        ", {0x67,0x0F,0x01,0xFD}, 4 },
            { "26 0F 01 FD (ES)         ", {0x26,0x0F,0x01,0xFD}, 4 },
            { "2E 0F 01 FD (CS)         ", {0x2E,0x0F,0x01,0xFD}, 4 },
            { "36 0F 01 FD (SS)         ", {0x36,0x0F,0x01,0xFD}, 4 },
            { "3E 0F 01 FD (DS)         ", {0x3E,0x0F,0x01,0xFD}, 4 },
            { "64 0F 01 FD (FS)         ", {0x64,0x0F,0x01,0xFD}, 4 },
            { "65 0F 01 FD (GS)         ", {0x65,0x0F,0x01,0xFD}, 4 },
            { "40 0F 01 FD (INC EAX;RD) ", {0x40,0x0F,0x01,0xFD}, 4 },
            { "41 0F 01 FD (INC ECX;RD) ", {0x41,0x0F,0x01,0xFD}, 4 },
            { "48 0F 01 FD (DEC EAX;RD) ", {0x48,0x0F,0x01,0xFD}, 4 },
            { "C5 F8 01 FD (VEX2.NP)    ", {0xC5,0xF8,0x01,0xFD}, 4 },
            { "C5 F9 01 FD (VEX2.66)    ", {0xC5,0xF9,0x01,0xFD}, 4 },
            { "C4 E1 78 01 FD (VEX3.0F) ", {0xC4,0xE1,0x78,0x01,0xFD}, 5 },
            { "62 F1 7C 48 01 FD (EVEX) ", {0x62,0xF1,0x7C,0x48,0x01,0xFD}, 6 },
            { "12x2E + 0F 01 FD (15B)   ", {0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD}, 15 },
            { "13x2E + 0F 01 FD (16B)   ", {0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD}, 16 },
        };
        uint32_t cnt = (uint32_t)(sizeof(pfx) / sizeof(pfx[0]));
        for (i = 0; i < cnt; i++) {
            uint32_t s = exec_at_off(0, pfx[i].b, pfx[i].len, POISON_EAX, POISON_EDX, 0U);
            out_str("  "); out_str(pfx[i].name); out_str(" -> ");
            if (s == 0) out_str("EXEC ");
            else if (s == SIGILL) out_str("#UD  ");
            else if (g_trap == 13) out_str("#GP  ");
            else out_str("OTH  ");
            out_str("EAX="); out_hex32(g_out_eax);
            out_str(" EDX="); out_hex32(g_out_edx);
            out_str(" ECX="); out_hex32(g_out_ecx);
            out_str("\n");
        }
        out_str("\n");
    }

    /* ---- 4. Cross-page & cross-cacheline fault audit in 32-bit mode ---- */
    out_str("--- 4. Cross-Page (RX -> RW/NX & PROT_NONE) & Cross-Cacheline (32-bit) ---\n");
    {
        uint32_t pm, split;
        uint32_t p2 = (uint32_t)(uintptr_t)(g_pages + 4096);
        for (pm = 0; pm < 2; pm++) {
            uint32_t prot = pm ? PROT_NONE : (PROT_READ | PROT_WRITE);
            for (split = 1; split <= 3; split++) {
                uint32_t s = exec_split(rdpru, 3, split, prot, POISON_EAX, POISON_EDX, 0U);
                int32_t off = (int32_t)(g_eip - (p2 - split));
                out_str("  0F 01 FD split="); out_u32(split); out_str("/3 p2=");
                out_str(pm ? "NONE  " : "RW(NX)");
                out_str(" -> sig="); out_u32(s);
                out_str(" trap="); out_u32(g_trap);
                out_str(" err=0x"); out_hex32(g_err);
                out_str(" eip_off="); out_s32(off);
                out_str(" EAX="); out_hex32(g_out_eax);
                out_str(" EDX="); out_hex32(g_out_edx);
                out_str((g_out_eax != POISON_EAX) ? " [READ MPERF]\n" : " [POISON]\n");
            }
        }
    }

    /* 16B prefix + RDPRU split=15 (premature #GP in 32-bit mode too!) */
    {
        uint8_t b16[16] = { 0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x2E,0x0F,0x01,0xFD };
        uint32_t s14 = exec_split(b16, 16, 14, PROT_READ | PROT_WRITE, POISON_EAX, POISON_EDX, 0U);
        uint32_t t14 = g_trap;
        uint32_t s15 = exec_split(b16, 16, 15, PROT_READ | PROT_WRITE, POISON_EAX, POISON_EDX, 0U);
        uint32_t t15 = g_trap;
        out_str("  13x2E + 0F 01 FD (16B): split=14 -> sig="); out_u32(s14);
        out_str(" trap="); out_u32(t14);
        out_str(" | split=15 -> sig="); out_u32(s15);
        out_str(" trap="); out_u32(t15); out_str(" (premature #GP!)\n");
    }

    /* Cross-cacheline 64B boundary (off=62, 63) + RDPRU;UD2 vs UD2;RDPRU */
    {
        uint8_t rdpru_ud2[5] = { 0x0F, 0x01, 0xFD, 0x0F, 0x0B };
        uint8_t ud2_rdpru[5] = { 0x0F, 0x0B, 0x0F, 0x01, 0xFD };
        uint32_t off;
        for (off = 62; off <= 63; off++) {
            uint32_t s = exec_at_off(off, rdpru, 3, POISON_EAX, POISON_EDX, 0U);
            out_str("  64B split off="); out_u32(off);
            out_str(" RDPRU      -> sig="); out_u32(s);
            out_str(" EAX="); out_hex32(g_out_eax);
            out_str(" EDX="); out_hex32(g_out_edx); out_str("\n");

            s = exec_at_off(off, rdpru_ud2, 5, POISON_EAX, POISON_EDX, 0U);
            out_str("  64B split off="); out_u32(off);
            out_str(" RDPRU;UD2  -> sig="); out_u32(s);
            out_str(" trap="); out_u32(g_trap);
            out_str(" EAX="); out_hex32(g_out_eax);
            out_str((g_out_eax != POISON_EAX) ? " [READ MPERF]\n" : " [POISON]\n");

            s = exec_at_off(off, ud2_rdpru, 5, POISON_EAX, POISON_EDX, 0U);
            out_str("  64B split off="); out_u32(off);
            out_str(" UD2;RDPRU  -> sig="); out_u32(s);
            out_str(" trap="); out_u32(g_trap);
            out_str(" EAX="); out_hex32(g_out_eax);
            out_str((g_out_eax != POISON_EAX) ? " [READ!]\n" : " [POISON]\n");
        }
    }
}

void _start(void)
{
    probe_main();
    sys_exit(0);
}
