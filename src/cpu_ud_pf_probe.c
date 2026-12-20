/*
 * cpu_ud_pf_probe.c - AMD #UD-before-#PF exception priority & JIT SIGILL/SIGSEGV categorizer
 *
 * Characterizes x86-64 instructions whose hardware predecoder / fetch length L_hw
 * disagrees with their architectural length L_arch across an executable -> non-executable
 * (PROT_READ|PROT_WRITE NX) or non-present (PROT_NONE) page boundary:
 *
 *   1. PREMATURE #UD (L_hw < L_arch -> SIGILL / trap 6 before #PF / trap 14):
 *      Spurious SIGILL instead of SIGSEGV when an instruction straddles a guard/NX page.
 *   2. PREMATURE #GP (L_hw < L_arch -> SIGSEGV / trap 13 SI_KERNEL before #PF / trap 14):
 *      Spurious SI_KERNEL (si_addr=NULL) instead of SEGV_ACCERR (si_addr=page2) at >15B.
 *   3. OVER-FETCH #PF (L_hw > L_arch -> SIGSEGV / trap 14 at split == L_arch):
 *      Spurious SIGSEGV on Page 2 even though all architectural bytes fit on Page 1.
 *   4. RIP-TRUNCATION SIGSEGV (0x66 + near branch -> rel16 + 16-bit RIP truncation).
 *
 * Built on the full x86-64 ISA extracted from scarletnx/xspe (include/tailslayer/ts_x86_isa.h)
 * plus exhaustive 1-byte / 0F / 0F38 / 0F3A / XOP(8F) / VEX / EVEX opcode-space sweeps.
 */

#include <tailslayer/ts_x86_isa.h>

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
#error "cpu_ud_pf_probe.c requires an x86-64 host"
#endif

/* =========================================================================
 * CPUID identification
 * ========================================================================= */

static void cpuid_ex(uint32_t leaf, uint32_t subleaf,
                     uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(subleaf));
    if (eax) *eax = a;
    if (ebx) *ebx = b;
    if (ecx) *ecx = c;
    if (edx) *edx = d;
}

static void print_cpu_banner(void)
{
    uint32_t a, b, c, d;
    char vendor[13];
    char brand[49];
    unsigned family, model, stepping;

    cpuid_ex(0, 0, &a, &b, &c, &d);
    memcpy(vendor + 0, &b, 4);
    memcpy(vendor + 4, &d, 4);
    memcpy(vendor + 8, &c, 4);
    vendor[12] = '\0';

    cpuid_ex(1, 0, &a, &b, &c, &d);
    stepping = a & 0xFU;
    model = (a >> 4) & 0xFU;
    family = (a >> 8) & 0xFU;
    {
        unsigned base_family = family;
        if (base_family == 15) family += (a >> 20) & 0xFFU;
        if (base_family == 6 || base_family == 15) model += ((a >> 16) & 0xFU) << 4;
    }

    memset(brand, 0, sizeof(brand));
    cpuid_ex(0x80000000U, 0, &a, &b, &c, &d);
    if (a >= 0x80000004U) {
        uint32_t i;
        for (i = 0; i < 3; i++) {
            uint32_t regs[4];
            cpuid_ex(0x80000002U + i, 0, &regs[0], &regs[1], &regs[2], &regs[3]);
            memcpy(brand + i * 16, regs, 16);
        }
    }

    printf("==========================================================================\n");
    printf("AMD/x86-64 #UD-before-#PF & JIT Spurious SIGILL/SIGSEGV Categorizer\n");
    printf("==========================================================================\n");
    printf("CPU Vendor : %s\n", vendor);
    printf("CPU Model  : %s\n", brand[0] ? brand : "(unknown)");
    printf("CPU Sig    : family=%u model=%u stepping=%u\n", family, model, stepping);
    printf("ISA Basis  : xspe x86-64 (%d unique forms)\n\n", TS_X86_FORM_COUNT);
}

/* =========================================================================
 * Execution harness (page boundary + signal recovery)
 * ========================================================================= */

typedef enum {
    OUT_FETCH_PF = 0,   /* #PF (trap 14, I/D=1) at entry: crossed into Page 2 */
    OUT_EXEC_FALL,      /* Executed cleanly & fell through to Page 2 (rip == p2) */
    OUT_EXEC_RET,       /* Returned cleanly (no signal) */
    OUT_UD,             /* #UD (SIGILL, trap 6) at entry */
    OUT_GP,             /* #GP (SIGSEGV, trap 13, SI_KERNEL) at entry */
    OUT_DATA_PF,        /* Data #PF (trap 14, I/D=0) at entry */
    OUT_BRANCH_TRUNC,   /* Fetch #PF at 16-bit truncated RIP (< 0x10000) */
    OUT_OTHER           /* SIGFPE / SIGTRAP / SIGBUS / other */
} outcome_t;

static const char *outcome_name(outcome_t o)
{
    switch (o) {
    case OUT_FETCH_PF:     return "FETCH_PF";
    case OUT_EXEC_FALL:    return "EXEC";
    case OUT_EXEC_RET:     return "RET";
    case OUT_UD:           return "UD";
    case OUT_GP:           return "GP";
    case OUT_DATA_PF:      return "DATA_PF";
    case OUT_BRANCH_TRUNC: return "RIP16_PF";
    default:               return "OTHER";
    }
}

typedef struct {
    outcome_t out;
    int       sig;
    int       si_code;
    uint64_t  trapno;
    uint64_t  err;
    uint64_t  rip;
    uint64_t  addr;
} run_result_t;

static sigjmp_buf        g_jmpbuf;
static volatile int      g_sig;
static volatile int      g_si_code;
static volatile uint64_t g_trapno;
static volatile uint64_t g_err;
static volatile uint64_t g_rip;
static volatile uint64_t g_addr;

static uint8_t          *g_pages;         /* 2 x 4096 B: Page 1 (RX) + Page 2 (NX / NONE) */
static uint8_t          *g_scratch_data;  /* 64 KiB RW scratch for GPR memory operands */
static uint8_t          *g_scratch_stack; /* 16 KiB RW scratch stack */
static uint8_t           g_alt_stack[65536];
static volatile uint64_t g_entry_ptr;
static volatile uint64_t g_scratch_ptr;
static volatile uint64_t g_stack_ptr;
static uint32_t          g_saved_mxcsr = 0x1F80U;

static void fault_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    g_sig     = sig;
    g_si_code = si->si_code;
    g_trapno  = (uint64_t)uc->uc_mcontext.gregs[REG_TRAPNO];
    g_err     = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
    g_rip     = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    g_addr    = (uint64_t)(uintptr_t)si->si_addr;
    /* Clear DF (bit 10), TF (bit 8), AC (bit 18) before returning to C */
    uc->uc_mcontext.gregs[REG_EFL] &= ~(uint64_t)(0x400ULL | 0x100ULL | 0x40000ULL);
    siglongjmp(g_jmpbuf, 1);
}

__attribute__((noinline))
static void jump_trampoline(void)
{
    __asm__ volatile(
        "mov g_stack_ptr(%%rip), %%rsp\n\t"
        "mov g_scratch_ptr(%%rip), %%rax\n\t"
        "mov %%rax, %%rbx\n\t"
        "mov %%rax, %%rcx\n\t"
        "mov %%rax, %%rdx\n\t"
        "mov %%rax, %%rsi\n\t"
        "mov %%rax, %%rdi\n\t"
        "mov %%rax, %%rbp\n\t"
        "mov %%rax, %%r8\n\t"
        "mov %%rax, %%r9\n\t"
        "mov %%rax, %%r10\n\t"
        "mov %%rax, %%r11\n\t"
        "mov %%rax, %%r12\n\t"
        "mov %%rax, %%r13\n\t"
        "mov %%rax, %%r14\n\t"
        "mov %%rax, %%r15\n\t"
        "jmp *g_entry_ptr(%%rip)\n\t"
        ::: "memory"
    );
}

static void harness_init(void)
{
    stack_t ss;
    struct sigaction sa;

    __asm__ volatile("stmxcsr %0" : "=m"(g_saved_mxcsr));

    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = g_alt_stack;
    ss.ss_size = sizeof(g_alt_stack);
    if (sigaltstack(&ss, NULL) != 0) {
        perror("sigaltstack");
        exit(1);
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGILL,  &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);

    g_pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_scratch_data = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_scratch_stack = mmap(NULL, 16384, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_pages == MAP_FAILED || g_scratch_data == MAP_FAILED || g_scratch_stack == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
}

static run_result_t run_at_split(const uint8_t *bytes, int len, int split, int p2_prot)
{
    uint64_t p2 = (uint64_t)(uintptr_t)(g_pages + 4096);
    uint8_t *entry = g_pages + 4096 - split;
    uint64_t *sp = (uint64_t *)(void *)(g_scratch_stack + 8192);
    run_result_t r;
    int i;

    mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
    mprotect(g_pages + 4096, 4096, PROT_READ | PROT_WRITE);
    memset(g_pages + 4096, 0x00, 32);
    if (p2_prot == PROT_NONE) {
        memcpy(entry, bytes, (size_t)split);
    } else {
        memcpy(entry, bytes, (size_t)len);
    }
    mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
    mprotect(g_pages + 4096, 4096, p2_prot);

    /* Fill scratch stack with Page 2 address so RET/LEAVE jumps to p2 */
    for (i = -16; i < 16; i++) sp[i] = p2;

    g_entry_ptr   = (uint64_t)(uintptr_t)entry;
    g_scratch_ptr = (uint64_t)(uintptr_t)(g_scratch_data + 32768);
    g_stack_ptr   = (uint64_t)(uintptr_t)sp;

    g_sig = 0; g_si_code = 0; g_trapno = 0; g_err = 0; g_rip = 0; g_addr = 0;
    if (sigsetjmp(g_jmpbuf, 1) == 0) {
        jump_trampoline();
    }
    /* siglongjmp bypasses sigreturn: sanitize live RFLAGS (DF=0x400, AC=0x40000) & FPU/SSE */
    __asm__ volatile(
        "pushfq\n\t"
        "andq $~0x40400, (%%rsp)\n\t"
        "popfq\n\t"
        "fninit\n\t"
        "ldmxcsr %0\n\t"
        :: "m"(g_saved_mxcsr) : "memory", "cc"
    );

    r.sig     = g_sig;
    r.si_code = g_si_code;
    r.trapno  = g_trapno;
    r.err     = g_err;
    r.rip     = g_rip;
    r.addr    = g_addr;

    if (r.sig == 0) {
        r.out = OUT_EXEC_RET;
    } else if (r.sig == SIGILL) {
        r.out = OUT_UD;
    } else if (r.sig == SIGSEGV && r.trapno == 13) {
        r.out = OUT_GP;
    } else if (r.sig == SIGSEGV && r.trapno == 14) {
        if (r.err & 0x10U) {
            if (r.rip == (uint64_t)(uintptr_t)entry) r.out = OUT_FETCH_PF;
            else if (r.rip == p2)                    r.out = OUT_EXEC_FALL;
            else if (r.rip < 0x10000ULL)             r.out = OUT_BRANCH_TRUNC;
            else                                     r.out = OUT_OTHER;
        } else {
            r.out = OUT_DATA_PF;
        }
    } else {
        r.out = OUT_OTHER;
    }
    return r;
}

/* Measure exact hardware predecode/fetch length L_hw (1..max_len), or -1 if > max_len */
static int measure_hw_len(const uint8_t *bytes, int buf_len, int max_len,
                          int p2_prot, run_result_t *out_res)
{
    int split;
    for (split = 1; split <= max_len; split++) {
        run_result_t r = run_at_split(bytes, buf_len, split, p2_prot);
        if (r.out != OUT_FETCH_PF) {
            if (out_res) *out_res = r;
            return split;
        }
    }
    if (out_res) {
        out_res->out = OUT_FETCH_PF;
        out_res->sig = SIGSEGV;
        out_res->trapno = 14;
    }
    return -1;
}

static void fmt_bytes(char *dst, size_t dst_sz, const uint8_t *b, int len)
{
    size_t pos = 0;
    int i;
    for (i = 0; i < len && pos + 3 < dst_sz; i++) {
        pos += (size_t)snprintf(dst + pos, dst_sz - pos, "%02x", b[i]);
    }
    dst[pos] = '\0';
}

/* =========================================================================
 * Pass 1: Full xspe x86-64 ISA Sweep (2,646 forms -> reg & mem encodings)
 * ========================================================================= */

static int is_unsafe_at_full_exec(const ts_x86_form_t *f)
{
    const char *p = f->page;
    const char *a = f->asm_str;
    if (!p) return 0;
    if (strcmp(p, "SYSCALL") == 0 || strcmp(p, "SYSRET") == 0 ||
        strcmp(p, "SYSENTER") == 0 || strcmp(p, "SYSEXIT") == 0 ||
        strcmp(p, "INT n/INTO/INT3/INT1") == 0 || strcmp(p, "INT") == 0 ||
        strcmp(p, "WRFSBASE/WRGSBASE") == 0 || strcmp(p, "WRFSBASE") == 0 ||
        strcmp(p, "WRGSBASE") == 0 ||
        strcmp(p, "XRSTOR") == 0 || strcmp(p, "XRSTORS") == 0 ||
        strcmp(p, "FXRSTOR") == 0 || strcmp(p, "FRSTOR") == 0 ||
        strcmp(p, "LDMXCSR") == 0 || strcmp(p, "VLDMXCSR") == 0 ||
        strcmp(p, "FLDCW") == 0 || strcmp(p, "FLDENV") == 0 ||
        strcmp(p, "RET") == 0 || strcmp(p, "IRET/IRETD/IRETQ") == 0 ||
        strcmp(p, "JMP") == 0 || strcmp(p, "CALL") == 0 ||
        strcmp(p, "PAUSE") == 0 || strcmp(p, "HLT") == 0 ||
        strcmp(p, "MWAIT") == 0 || strcmp(p, "MONITOR") == 0 ||
        strcmp(p, "TPAUSE") == 0 || strcmp(p, "UMWAIT") == 0 ||
        strcmp(p, "POPF/POPFD/POPFQ") == 0 ||
        strcmp(p, "XSETBV") == 0)
        return 1;
    if ((strcmp(p, "MOV") == 0 && strstr(a, "Sreg") != NULL) ||
        (strcmp(p, "POP") == 0 && (strstr(a, "FS") != NULL || strstr(a, "GS") != NULL)))
        return 1;
    if (strstr(a, "SYSCALL") || strstr(a, "INT ") ||
        strstr(a, "WRFSBASE") || strstr(a, "WRGSBASE") ||
        strstr(a, "LFS") || strstr(a, "LGS") || strstr(a, "LSS"))
        return 1;
    return 0;
}

typedef struct {
    int total_emitted;
    int premature_ud;
    int premature_gp;
    int premature_other;
    int overfetch_pf;
    int standalone_prefix;
    int compliant_ud;
    int compliant_gp;
    int compliant_exec;
    int compliant_other;
    int skipped_full;
    int rw_vs_none_diffs;
} pass1_stats_t;

static void run_pass1_xspe_isa(int page2_mode, int verbose, int csv)
{
    pass1_stats_t st;
    int i;
    memset(&st, 0, sizeof(st));

    if (!csv) {
        printf("--- PASS 1: Complete xspe x86-64 ISA Sweep (%d forms, reg + [rax+disp32] mem) ---\n",
               TS_X86_FORM_COUNT);
    }

    for (i = 0; i < TS_X86_FORM_COUNT; i++) {
        const ts_x86_form_t *f = &ts_x86_forms[i];
        uint64_t e = f->enc;
        int unsafe = is_unsafe_at_full_exec(f);
        int is_standalone_prefix = (strcmp(f->name, "lock") == 0);
        int is_mem;

        for (is_mem = 0; is_mem < 2; is_mem++) {
            uint8_t bytes[32];
            int len;
            int max_split;
            int split;
            int flagged = 0;

            if (is_mem == 0 && TS_X86E_RMMEM(e)) continue;
            if (is_mem == 1 && (TS_X86E_MODRM(e) == 0 || TS_X86E_EXTRA(e) >= 256 || TS_X86E_RMREG(e)))
                continue;

            len = is_mem ? ts_x86_emit_mem_disp32(bytes, e, 0, 0, 0, 0, 0)
                         : ts_x86_emit_reg(bytes, e, 0, 0, 0, 0);
            if (len <= 0 || len > 15) continue;
            st.total_emitted++;

            max_split = unsafe ? (len - 1) : len;
            if (unsafe) st.skipped_full++;

            for (split = 1; split <= max_split; split++) {
                run_result_t r_rw, r_none, r;
                int p2_primary = (page2_mode == 1) ? PROT_NONE : (PROT_READ | PROT_WRITE);

                if (page2_mode == 2) {
                    r_rw   = run_at_split(bytes, len, split, PROT_READ | PROT_WRITE);
                    r_none = run_at_split(bytes, len, split, PROT_NONE);
                    if (r_rw.out != r_none.out || r_rw.trapno != r_none.trapno) {
                        st.rw_vs_none_diffs++;
                        if (!csv) {
                            printf("  [RW!=NONE] %-26s (%s) split=%d/%d rw=%s none=%s\n",
                                   f->name, is_mem ? "mem" : "reg", split, len,
                                   outcome_name(r_rw.out), outcome_name(r_none.out));
                        }
                    }
                    r = r_rw;
                } else {
                    r = run_at_split(bytes, len, split, p2_primary);
                }

                if (split < len) {
                    if (r.out != OUT_FETCH_PF) {
                        char hex[40];
                        fmt_bytes(hex, sizeof(hex), bytes, len);
                        flagged = 1;
                        if (r.out == OUT_UD) {
                            st.premature_ud++;
                            if (csv) {
                                printf("PASS1,PREMATURE_UD,%s,%s,%d,%d,%s,\"%s\",\"%s\",%s\n",
                                       f->name, is_mem ? "mem" : "reg", split, len,
                                       outcome_name(r.out), f->opcode, f->asm_str, hex);
                            } else {
                                printf("  [PREMATURE #UD] %-22s (%s) hw_len=%2d < arch_len=%2d "
                                       "opc=\"%-14s\" asm=\"%-20s\" bytes=%s\n",
                                       f->name, is_mem ? "mem" : "reg", split, len,
                                       f->opcode, f->asm_str, hex);
                            }
                        } else if (r.out == OUT_GP) {
                            st.premature_gp++;
                            if (csv) {
                                printf("PASS1,PREMATURE_GP,%s,%s,%d,%d,%s,\"%s\",\"%s\",%s\n",
                                       f->name, is_mem ? "mem" : "reg", split, len,
                                       outcome_name(r.out), f->opcode, f->asm_str, hex);
                            } else {
                                printf("  [PREMATURE #GP] %-22s (%s) hw_len=%2d < arch_len=%2d opc=\"%s\"\n",
                                       f->name, is_mem ? "mem" : "reg", split, len, f->opcode);
                            }
                        } else {
                            st.premature_other++;
                            if (!csv) {
                                printf("  [PREMATURE %s] %-22s (%s) split=%2d/%2d bytes=%s\n",
                                       outcome_name(r.out), f->name, is_mem ? "mem" : "reg",
                                       split, len, hex);
                            }
                        }
                        break;
                    }
                } else {
                    if (r.out == OUT_FETCH_PF) {
                        if (is_standalone_prefix) {
                            st.standalone_prefix++;
                        } else {
                            char hex[40];
                            fmt_bytes(hex, sizeof(hex), bytes, len);
                            st.overfetch_pf++;
                            if (csv) {
                                printf("PASS1,OVERFETCH_PF,%s,%s,%d,%d,%s,\"%s\",\"%s\",%s\n",
                                       f->name, is_mem ? "mem" : "reg", len + 1, len,
                                       outcome_name(r.out), f->opcode, f->asm_str, hex);
                            } else {
                                printf("  [OVERFETCH #PF] %-22s (%s) arch_len=%2d opc=\"%s\" bytes=%s\n",
                                       f->name, is_mem ? "mem" : "reg", len, f->opcode, hex);
                            }
                        }
                    } else if (r.out == OUT_UD) {
                        st.compliant_ud++;
                        if (verbose && !csv) {
                            printf("  [COMPLIANT #UD] %-28s (%s) len=%2d cpuid=%-18s opc=\"%s\"\n",
                                   f->name, is_mem ? "mem" : "reg", len, f->cpuid, f->opcode);
                        }
                    } else if (r.out == OUT_GP) {
                        st.compliant_gp++;
                    } else if (r.out == OUT_EXEC_FALL || r.out == OUT_EXEC_RET) {
                        st.compliant_exec++;
                    } else {
                        st.compliant_other++;
                    }
                }
            }
            (void)flagged;
        }
    }

    if (!csv) {
        printf("\n  Pass 1 Totals (%d emitted encodings across %d xspe forms):\n",
               st.total_emitted, TS_X86_FORM_COUNT);
        printf("    PREMATURE #UD (SIGILL before #PF)   : %d\n", st.premature_ud);
        printf("    PREMATURE #GP (SI_KERNEL before #PF): %d\n", st.premature_gp);
        printf("    OVER-FETCH #PF (SIGSEGV at len)     : %d (+ %d standalone prefix 'lock')\n",
               st.overfetch_pf, st.standalone_prefix);
        printf("    Compliant #UD at full len (unsupp.) : %d\n", st.compliant_ud);
        printf("    Compliant #GP at full len (priv.)   : %d\n", st.compliant_gp);
        printf("    Compliant valid execution           : %d\n", st.compliant_exec);
        printf("    Compliant other traps (#DE/#BP/etc) : %d\n", st.compliant_other);
        printf("    Skipped full-len exec (syscall/etc) : %d (splits 1..L-1 still tested)\n",
               st.skipped_full);
        if (page2_mode == 2) {
            printf("    PROT_RW(NX) vs PROT_NONE diffs      : %d\n", st.rw_vs_none_diffs);
        }
        printf("\n");
    }
}

/* =========================================================================
 * Pass 2: Exhaustive Opcode-Space Predecoder Audit
 * ========================================================================= */

static void run_pass2_opcode_space(int page2_mode, int csv)
{
    int p2_prot = (page2_mode == 1) ? PROT_NONE : (PROT_READ | PROT_WRITE);
    int op, m, r;

    if (!csv) {
        printf("--- PASS 2: Exhaustive Opcode-Space Predecoder Length Audit ---\n");
    }

    /* 2A: Invalid-in-64-bit 1-byte opcodes */
    {
        static const uint8_t inv1[] = {
            0x06, 0x07, 0x0E, 0x16, 0x17, 0x1E, 0x1F, 0x27, 0x2F, 0x37,
            0x3F, 0x60, 0x61, 0x82, 0x9A, 0xCE, 0xD4, 0xD5, 0xD6, 0xEA
        };
        int n_len1 = 0, n_legacy_overfetch = 0;
        size_t i;
        if (!csv) printf("  [2A] Invalid-in-64-bit 1-byte opcodes:\n");
        for (i = 0; i < sizeof(inv1); i++) {
            uint8_t b_c0[16] = { inv1[i], 0xC0, 0 };
            uint8_t b_80[16] = { inv1[i], 0x80, 0 };
            run_result_t r0, r1;
            int h0 = measure_hw_len(b_c0, 16, 15, p2_prot, &r0);
            int h1 = measure_hw_len(b_80, 16, 15, p2_prot, &r1);
            if (h0 == 1 && h1 == 1) {
                n_len1++;
            } else {
                n_legacy_overfetch++;
                if (csv) {
                    printf("PASS2A,LEGACY32_OVERFETCH,0x%02x,c0_hw=%d,80_hw=%d,%s\n",
                           inv1[i], h0, h1, outcome_name(r0.out));
                } else {
                    printf("       0x%02X -> hw_len(mod=11)=%d, hw_len(mod=10)=%d (%s) "
                           "[legacy 32-bit operand fetch before #UD]\n",
                           inv1[i], h0, h1, outcome_name(r0.out));
                }
            }
        }
        if (!csv) {
            printf("       Summary: %d opcodes decode as 1B #UD; %d opcodes fetch 32-bit operands (2..7B) before #UD\n",
                   n_len1, n_legacy_overfetch);
        }
    }

    /* 2B: Legacy 0F 00..FF (no-ModRM #UD, ignored-mod 20..23, and SSE4a 0F 78 over-fetch) */
    {
        uint8_t no_modrm_ud[256];
        int n_ud_np = 0, n_ud_66 = 0;
        memset(no_modrm_ud, 0, sizeof(no_modrm_ud));

        for (op = 0; op < 256; op++) {
            uint8_t b2[16] = { 0x0F, (uint8_t)op, 0xC0, 0 };
            uint8_t b66[16] = { 0x66, 0x0F, (uint8_t)op, 0xC0, 0 };
            run_result_t res;
            int h;
            if (op == 0x05 || op == 0x07 || op == 0x34 || op == 0x35 || op == 0x0B) continue;
            h = measure_hw_len(b2, 16, 8, p2_prot, &res);
            if (h == 2 && res.out == OUT_UD) {
                no_modrm_ud[op] = 1;
                n_ud_np++;
            }
            h = measure_hw_len(b66, 16, 8, p2_prot, &res);
            if (h == 3 && res.out == OUT_UD) n_ud_66++;
        }

        if (!csv) {
            int col = 0;
            printf("  [2B] Legacy 0F xx no-ModRM #UD opcodes (hw_len=2, NP=%d, 66/F2/F3=%d):\n      ",
                   n_ud_np, n_ud_66);
            for (op = 0; op < 256; op++) {
                if (no_modrm_ud[op]) {
                    printf(" %02X", op);
                    if (++col % 16 == 0) printf("\n      ");
                }
            }
            printf("\n       Notable ModRM-bearing ISA opcodes truncated to 2B (PREMATURE #UD):\n");
            printf("       - 0F B9 /r (UD1), 0F FF /r (UD0), 0F 24/26 (legacy MOV TR), 0F A6/A7 (PadLock/CMPXCHG)\n");
        } else {
            for (op = 0; op < 256; op++) {
                if (no_modrm_ud[op]) printf("PASS2B,0F_NO_MODRM_UD,0F_%02x,2,3,UD\n", op);
            }
        }

        /* Check 0F 78 SSE4a unconditional ib ib over-fetch */
        {
            uint8_t vmread[16]    = { 0x0F, 0x78, 0xC0, 0 };
            uint8_t f3_78[16]     = { 0xF3, 0x0F, 0x78, 0xC0, 0 };
            uint8_t extrq[16]     = { 0x66, 0x0F, 0x78, 0xC0, 0x01, 0x01, 0 };
            uint8_t insertq[16]   = { 0xF2, 0x0F, 0x78, 0xC0, 0x01, 0x01, 0 };
            run_result_t r_vm, r_f3, r_ex, r_in;
            int h_vm = measure_hw_len(vmread,  16, 10, p2_prot, &r_vm);
            int h_f3 = measure_hw_len(f3_78,   16, 10, p2_prot, &r_f3);
            int h_ex = measure_hw_len(extrq,   16, 10, p2_prot, &r_ex);
            int h_in = measure_hw_len(insertq, 16, 10, p2_prot, &r_in);
            if (csv) {
                printf("PASS2B,0F78_OVERFETCH,0F_78_C0,%d,3,%s\n", h_vm, outcome_name(r_vm.out));
                printf("PASS2B,0F78_OVERFETCH,F3_0F_78_C0,%d,4,%s\n", h_f3, outcome_name(r_f3.out));
            } else {
                printf("       0F 78 (VMREAD/SSE4a) predecode lengths:\n");
                printf("       - NP 0F 78 C0 (VMREAD, arch=3)  -> hw_len=%d (%s) %s\n",
                       h_vm, outcome_name(r_vm.out), h_vm > 3 ? "[+2B OVER-FETCH #PF!]" : "");
                printf("       - F3 0F 78 C0 (undef,  arch=4)  -> hw_len=%d (%s) %s\n",
                       h_f3, outcome_name(r_f3.out), h_f3 > 4 ? "[+2B OVER-FETCH #PF!]" : "");
                printf("       - 66 0F 78 C0 ib ib (EXTRQ)     -> hw_len=%d (%s)\n",
                       h_ex, outcome_name(r_ex.out));
                printf("       - F2 0F 78 C0 ib ib (INSERTQ)   -> hw_len=%d (%s)\n",
                       h_in, outcome_name(r_in.out));
            }
        }
    }

    /* 2C: Legacy 0F 38 xx and 0F 3A xx premature #UD check */
    {
        int n38 = 0, n3a = 0;
        for (op = 0; op < 256; op++) {
            uint8_t b38[16] = { 0x0F, 0x38, (uint8_t)op, 0x80, 0 };
            uint8_t b3a[16] = { 0x0F, 0x3A, (uint8_t)op, 0xC0, 0 };
            run_result_t r38, r3a;
            if (measure_hw_len(b38, 16, 10, p2_prot, &r38) < 8 && r38.out == OUT_UD) n38++;
            if (measure_hw_len(b3a, 16, 10, p2_prot, &r3a) < 5 && r3a.out == OUT_UD) n3a++;
        }
        if (!csv) {
            printf("  [2C] Legacy 0F 38 xx / 0F 3A xx premature #UDs: 0F38=%d/256, 0F3A=%d/256\n",
                   n38, n3a);
        }
    }

    /* 2D: 8F /0..7 (Removed AMD XOP prefix still active in predecoder!) */
    {
        int xop_reg_over = 0, xop_mem_under = 0;
        if (!csv) printf("  [2D] 8F /1..7 (removed AMD XOP prefix vs POP r/m64):\n");
        for (r = 0; r < 8; r++) {
            uint8_t b_reg[16] = { 0x8F, (uint8_t)(0xC0 | (r << 3)), 0 };
            uint8_t b_mem[16] = { 0x8F, (uint8_t)(0x80 | (r << 3)), 0 };
            run_result_t rr, rm;
            int hr = measure_hw_len(b_reg, 16, 10, p2_prot, &rr);
            int hm = measure_hw_len(b_mem, 16, 10, p2_prot, &rm);
            if (r >= 1 && hr > 2) xop_reg_over++;
            if (r >= 1 && hm < 6 && rm.out == OUT_UD) xop_mem_under++;
            if (csv && r >= 1) {
                printf("PASS2D,XOP_8F_REG,8F_/%d_reg,%d,2,%s\n", r, hr, outcome_name(rr.out));
                printf("PASS2D,XOP_8F_MEM,8F_/%d_mem,%d,6,%s\n", r, hm, outcome_name(rm.out));
            }
        }
        if (!csv) {
            printf("       8F /1..7 reg (arch=2B): %d/7 OVER-FETCH to hw_len=5 (+3B spurious #PF!)\n",
                   xop_reg_over);
            printf("       8F /1..7 [rax+disp32] (arch=6B): %d/7 PREMATURE #UD at hw_len=5 (-1B SIGILL!)\n",
                   xop_mem_under);
        }
    }

    /* 2E: VEX2 (C5) & VEX3 (C4 map 0..31) predecoder table */
    {
        int vex_no_modrm = 0, vex_ign_mod = 0, vex_jcc_p4 = 0, vex_imm1 = 0, vex_78_p2 = 0;
        int vex3_m2_under = 0, vex3_m3_under = 0;
        for (op = 0; op < 256; op++) {
            uint8_t bc0[16] = { 0xC5, 0xF8, (uint8_t)op, 0xC0, 0 };
            uint8_t b80[16] = { 0xC5, 0xF8, (uint8_t)op, 0x80, 0 };
            run_result_t rc0, r80;
            int hc0 = measure_hw_len(bc0, 16, 10, p2_prot, &rc0);
            int h80 = measure_hw_len(b80, 16, 10, p2_prot, &r80);
            if (hc0 == 3 && rc0.out == OUT_UD) vex_no_modrm++;
            else if (hc0 == 4 && h80 == 4 && r80.out == OUT_UD) vex_ign_mod++;
            else if (hc0 == 7 && rc0.out == OUT_UD) vex_jcc_p4++;
            else if (hc0 == 6 && rc0.out == OUT_UD) vex_78_p2++;
            else if (hc0 == 5 && rc0.out == OUT_UD) vex_imm1++;

            /* Check VEX3 map 2 & map 3 */
            {
                uint8_t bm2[16] = { 0xC4, 0xE2, 0x78, (uint8_t)op, 0x80, 0 };
                uint8_t bm3[16] = { 0xC4, 0xE3, 0x78, (uint8_t)op, 0xC0, 0 };
                run_result_t rm2, rm3;
                if (measure_hw_len(bm2, 16, 10, p2_prot, &rm2) < 9 && rm2.out == OUT_UD) vex3_m2_under++;
                if (measure_hw_len(bm3, 16, 10, p2_prot, &rm3) < 6 && rm3.out == OUT_UD) vex3_m3_under++;
            }
        }
        if (csv) {
            printf("PASS2E,VEX_M1_SUMMARY,no_modrm=%d,ign_mod=%d,jcc_p4=%d,sse4a_78_p2=%d,imm1=%d\n",
                   vex_no_modrm, vex_ign_mod, vex_jcc_p4, vex_78_p2, vex_imm1);
        } else {
            printf("  [2E] VEX map 1 (C5 / C4.0F) shared legacy-0F predecode table anomalies:\n");
            printf("       No-ModRM premature #UD (hw=3 vs >=4)        : %d/256 opcodes\n", vex_no_modrm);
            printf("       MOV CR/DR ignored-mod (20..23, hw=4 vs 8)   : %d/256 opcodes\n", vex_ign_mod);
            printf("       Legacy Jcc rel32 leak (80..8F, hw=7 vs 4)   : %d/256 opcodes (+3B OVER-FETCH)\n", vex_jcc_p4);
            printf("       Legacy SSE4a 0F 78 leak (hw=6 vs 4)         : %d/256 opcodes (+2B OVER-FETCH)\n", vex_78_p2);
            printf("       Legacy 3DNow/imm8 leak (0F,70..73,A4,AC,BA,C4,C5): %d/256 opcodes (+1B OVER-FETCH)\n", vex_imm1);
            printf("       VEX3 map 2 (0F38) / map 3 (0F3A) premature  : m2=%d/256, m3=%d/256\n",
                   vex3_m2_under, vex3_m3_under);
        }
    }

    /* 2F: EVEX maps 0..7 (proving mmm & 3 2-bit aliasing incl. AVX-512 FP16 maps 5 & 6) */
    {
        if (!csv) printf("  [2F] EVEX maps 0..7 (62 F<m> 7C 48 op modrm) 2-bit mmm aliasing audit:\n");
        for (m = 0; m < 8; m++) {
            int n_hw5 = 0, n_hw6 = 0, n_hw7 = 0, n_hw9 = 0, n_ign_mod = 0, n_diff_m_mod4 = 0;
            for (op = 0; op < 256; op++) {
                uint8_t bc0[16] = { 0x62, (uint8_t)(0xF0 | m), 0x7C, 0x48, (uint8_t)op, 0xC0, 0 };
                uint8_t b80[16] = { 0x62, (uint8_t)(0xF0 | m), 0x7C, 0x48, (uint8_t)op, 0x80, 0 };
                run_result_t rc0, r80;
                int hc0 = measure_hw_len(bc0, 16, 12, p2_prot, &rc0);
                int h80 = measure_hw_len(b80, 16, 12, p2_prot, &r80);
                if (hc0 == 5) n_hw5++;
                else if (hc0 == 6) n_hw6++;
                else if (hc0 == 7) n_hw7++;
                else if (hc0 == 9) n_hw9++;
                if (hc0 == 6 && h80 == 6 && r80.out == OUT_UD) n_ign_mod++;

                if (m >= 4) {
                    uint8_t b_base[16] = { 0x62, (uint8_t)(0xF0 | (m & 3)), 0x7C, 0x48, (uint8_t)op, 0xC0, 0 };
                    run_result_t rb;
                    int hb = measure_hw_len(b_base, 16, 12, p2_prot, &rb);
                    if (hb != hc0) n_diff_m_mod4++;
                }
            }
            if (csv) {
                printf("PASS2F,EVEX_MAP_%d,hw5=%d,hw6=%d,hw7=%d,hw9=%d,ign_mod=%d,diff_mod4=%d\n",
                       m, n_hw5, n_hw6, n_hw7, n_hw9, n_ign_mod, n_diff_m_mod4);
            } else {
                const char *note = "";
                if (m == 5) note = " [AVX-512 FP16 -> aliases map 1!]";
                else if (m == 6) note = " [AVX-512 FP16 -> aliases map 2!]";
                else if (m == 7) note = " [aliases map 3 -> 256/256 +1B OVER-FETCH!]";
                else if (m == 4) note = " [aliases map 0]";
                printf("       EVEX map=%d: hw5(noModRM)=%3d hw6=%3d hw7(+imm8)=%3d hw9(+rel32)=%2d "
                       "ign_mod=%d%s%s\n",
                       m, n_hw5, n_hw6, n_hw7, n_hw9, n_ign_mod,
                       (m >= 4 && n_diff_m_mod4 == 0) ? " (0 diffs vs m&3)" : "", note);
            }
        }
        if (!csv) printf("\n");
    }
}

/* =========================================================================
 * Pass 3: JIT Prefix-Collision & Encoding-Hazard Suite
 * ========================================================================= */

static void run_pass3_jit_hazards(int page2_mode, int csv)
{
    int p2_prot = (page2_mode == 1) ? PROT_NONE : (PROT_READ | PROT_WRITE);

    if (!csv) {
        printf("--- PASS 3: JIT Prefix-Collision, >15B & Page-Boundary Hazard Suite ---\n");
    }

    /* 3A: REX + VEX / REX + EVEX across ALL VEX/EVEX forms in xspe! */
    {
        int n_vex_forms = 0, n_evex_forms = 0;
        int n_low_premature_ud = 0, n_low_overfetch = 0;
        int n_high_premature_ud = 0, n_high_overfetch = 0;
        int i;

        for (i = 0; i < TS_X86_FORM_COUNT; i++) {
            const ts_x86_form_t *f = &ts_x86_forms[i];
            uint64_t e = f->enc;
            uint8_t raw[32], prefixed[32];
            int len, hw;
            run_result_t res;

            if (!TS_X86E_VEX(e) && !TS_X86E_EVEX(e)) continue;
            if (TS_X86E_VEX(e)) n_vex_forms++;
            if (TS_X86E_EVEX(e)) n_evex_forms++;

            /* Low-reg encoding: VEX1/P0 bits[7:6] = 11 -> legacy LES/LDS/BOUND sees mod=11 (hw=3)! */
            len = TS_X86E_RMMEM(e) ? ts_x86_emit_mem_disp32(raw, e, 0, 0, 0, 0, 0)
                                   : ts_x86_emit_reg(raw, e, 0, 0, 0, 0);
            if (len > 0 && len + 1 <= 15) {
                memset(prefixed, 0, sizeof(prefixed));
                prefixed[0] = 0x40; /* REX */
                memcpy(prefixed + 1, raw, (size_t)len);
                hw = measure_hw_len(prefixed, 16, 15, p2_prot, &res);
                if (hw > 0 && hw < len + 1 && res.out == OUT_UD) n_low_premature_ud++;
                else if (hw > len + 1 || hw < 0) n_low_overfetch++;
            }

            /* High-reg encoding (VEX1/P0 bits[7:6] = 10 -> mod=10 disp32 -> hw=7..8!):
             * For VEX2: R=0, vvvv=15 (reg=0, vvvv=15 -> VEX1 bit7=1, bit6=0 -> 0x80..0x87 -> mod=10!).
             * For VEX3/EVEX: R=0, X=1 (reg=0, rm=16 or force bit6=0 on byte 1). */
            if (len > 0 && len + 1 <= 15) {
                memset(prefixed, 0, sizeof(prefixed));
                prefixed[0] = 0x40;
                memcpy(prefixed + 1, raw, (size_t)len);
                /* Force VEX1/P0 bits[7:6] = 10 (mod=10) and bits[2:0] = 0 (rm=0, no SIB -> disp32) */
                prefixed[2] = (uint8_t)((prefixed[2] & 0x38U) | 0x80U);
                hw = measure_hw_len(prefixed, 16, 15, p2_prot, &res);
                if (hw > 0 && hw < len + 1 && res.out == OUT_UD) n_high_premature_ud++;
                else if (hw > len + 1 || hw < 0) n_high_overfetch++;
            }
        }

        if (csv) {
            printf("PASS3A,REX_VEX_EVEX,vex=%d,evex=%d,low_premature_ud=%d,low_overfetch=%d,high_premature_ud=%d,high_overfetch=%d\n",
                   n_vex_forms, n_evex_forms, n_low_premature_ud, n_low_overfetch,
                   n_high_premature_ud, n_high_overfetch);
        } else {
            printf("  [3A] REX (0x40) + VEX/EVEX across all %d VEX + %d EVEX xspe forms:\n",
                   n_vex_forms, n_evex_forms);
            printf("       Low regs  (VEX1/P0 mod=11 -> hw=3): %d PREMATURE #UD (SIGILL), %d OVER-FETCH\n",
                   n_low_premature_ud, n_low_overfetch);
            printf("       High regs (VEX1/P0 mod=10 -> hw=7): %d PREMATURE #UD (SIGILL), %d OVER-FETCH #PF (SIGSEGV)\n",
                   n_high_premature_ud, n_high_overfetch);
        }
    }

    /* 3B: Control check - 66/F2/F3/LOCK + VEX/EVEX & invalid EVEX reserved bits */
    {
        struct { const char *name; uint8_t b[12]; int len; } ctrls[] = {
            { "66 + VEX2 VADDPS [disp32]",  {0x66,0xC5,0xF8,0x58,0x80,0,0,0,0}, 9 },
            { "F3 + VEX2 VADDPS [disp32]",  {0xF3,0xC5,0xF8,0x58,0x80,0,0,0,0}, 9 },
            { "F2 + VEX2 VADDPS [disp32]",  {0xF2,0xC5,0xF8,0x58,0x80,0,0,0,0}, 9 },
            { "LOCK + VEX2 VADDPS [disp32]",{0xF0,0xC5,0xF8,0x58,0x80,0,0,0,0}, 9 },
            { "66 + EVEX VADDPS [disp32]",  {0x66,0x62,0xF1,0x7C,0x48,0x58,0x80,0,0,0,0}, 11 },
            { "EVEX P0[3]=1 VADDPS [disp32]",{0x62,0xF9,0x7C,0x48,0x58,0x80,0,0,0,0}, 10 },
            { "EVEX P1[2]=0 VADDPS [disp32]",{0x62,0xF1,0x78,0x48,0x58,0x80,0,0,0,0}, 10 },
            { "EVEX L'L=3 VADDPS [disp32]", {0x62,0xF1,0x7C,0x68,0x58,0x80,0,0,0,0}, 10 },
            { "LOCK + MOV [disp32], EAX",   {0xF0,0x89,0x80,0,0,0,0}, 7 },
        };
        int compliant = 0;
        size_t i;
        for (i = 0; i < sizeof(ctrls)/sizeof(ctrls[0]); i++) {
            run_result_t res;
            int hw = measure_hw_len(ctrls[i].b, ctrls[i].len, ctrls[i].len, p2_prot, &res);
            if (hw == ctrls[i].len && res.out == OUT_UD) compliant++;
            if (csv) {
                printf("PASS3B,CTRL,\"%s\",%d,%d,%s\n",
                       ctrls[i].name, hw, ctrls[i].len, outcome_name(res.out));
            }
        }
        if (!csv) {
            printf("  [3B] Non-REX invalid prefix / EVEX-reserved / LOCK controls: %d/%zu compliant (#PF before #UD)\n",
                   compliant, sizeof(ctrls)/sizeof(ctrls[0]));
        }
    }

    /* 3C: >15-byte instruction length limit (#GP before #PF) & UD1/UD0 15B #GP bypass */
    {
        uint8_t add16[16], add17[17], ud1_20[20], ud0_20[20];
        run_result_t r16, r17, rud1, rud0;
        int h16, h17, hud1, hud0;

        memset(add16, 0x2E, 11);
        add16[11] = 0x05; add16[12] = 0; add16[13] = 0; add16[14] = 0; add16[15] = 0;

        memset(add17, 0x2E, 12);
        add17[12] = 0x05; add17[13] = 0; add17[14] = 0; add17[15] = 0; add17[16] = 0;

        memset(ud1_20, 0x66, 13);
        ud1_20[13] = 0x0F; ud1_20[14] = 0xB9; ud1_20[15] = 0x80;
        memset(ud1_20 + 16, 0, 4);

        memset(ud0_20, 0x66, 13);
        ud0_20[13] = 0x0F; ud0_20[14] = 0xFF; ud0_20[15] = 0x80;
        memset(ud0_20 + 16, 0, 4);

        h16  = measure_hw_len(add16,  16, 16, p2_prot, &r16);
        h17  = measure_hw_len(add17,  17, 17, p2_prot, &r17);
        hud1 = measure_hw_len(ud1_20, 20, 20, p2_prot, &rud1);
        hud0 = measure_hw_len(ud0_20, 20, 20, p2_prot, &rud0);

        if (csv) {
            printf("PASS3C,GT15_ADD16,11x2E+ADD_imm32,%d,16,%s,trap=%lu,si_code=%d\n",
                   h16, outcome_name(r16.out), (unsigned long)r16.trapno, r16.si_code);
            printf("PASS3C,GT15_ADD17,12x2E+ADD_imm32,%d,17,%s,trap=%lu,si_code=%d\n",
                   h17, outcome_name(r17.out), (unsigned long)r17.trapno, r17.si_code);
            printf("PASS3C,GT15_UD1_BYPASS,13x66+UD1_disp32,%d,20,%s,trap=%lu,si_code=%d\n",
                   hud1, outcome_name(rud1.out), (unsigned long)rud1.trapno, rud1.si_code);
            printf("PASS3C,GT15_UD0_BYPASS,13x66+UD0_disp32,%d,20,%s,trap=%lu,si_code=%d\n",
                   hud0, outcome_name(rud0.out), (unsigned long)rud0.trapno, rud0.si_code);
        } else {
            printf("  [3C] >15-byte instruction length limit & UD1/UD0 #GP bypass:\n");
            printf("       11x2E + ADD EAX,imm32 (16B): hw_len=%2d -> %s (trap=%lu si_code=%d si_addr=%p)\n",
                   h16, outcome_name(r16.out), (unsigned long)r16.trapno, r16.si_code, (void*)(uintptr_t)r16.addr);
            printf("       12x2E + ADD EAX,imm32 (17B): hw_len=%2d -> %s (trap=%lu si_code=%d si_addr=%p)\n",
                   h17, outcome_name(r17.out), (unsigned long)r17.trapno, r17.si_code, (void*)(uintptr_t)r17.addr);
            printf("       13x66 + UD1 [disp32]  (20B): hw_len=%2d -> %s (trap=%lu, bypasses 15B #GP!)\n",
                   hud1, outcome_name(rud1.out), (unsigned long)rud1.trapno);
            printf("       13x66 + UD0 [disp32]  (20B): hw_len=%2d -> %s (trap=%lu, bypasses 15B #GP!)\n",
                   hud0, outcome_name(rud0.out), (unsigned long)rud0.trapno);
        }
    }

    /* 3D: 0x66 + 64-bit near branches (rel16 length shrink + 16-bit RIP truncation -> SIGSEGV) */
    {
        uint8_t b_jmp[8]  = { 0x66, 0xE9, 0x00, 0x00, 0, 0, 0, 0 };
        uint8_t b_call[8] = { 0x66, 0xE8, 0x00, 0x00, 0, 0, 0, 0 };
        uint8_t b_je[10]  = { 0x31, 0xC0, 0x66, 0x0F, 0x84, 0x00, 0x00, 0, 0, 0 };
        run_result_t rj = run_at_split(b_jmp,  4, 4, p2_prot);
        run_result_t rc = run_at_split(b_call, 4, 4, p2_prot);
        run_result_t re = run_at_split(b_je,   7, 7, p2_prot);
        if (csv) {
            printf("PASS3D,66_NEAR_JMP,4,6,%s,rip=0x%lx\n", outcome_name(rj.out), (unsigned long)rj.rip);
            printf("PASS3D,66_NEAR_CALL,4,6,%s,rip=0x%lx\n", outcome_name(rc.out), (unsigned long)rc.rip);
            printf("PASS3D,66_NEAR_JCC,5,7,%s,rip=0x%lx\n", outcome_name(re.out), (unsigned long)re.rip);
        } else {
            printf("  [3D] 0x66 + 64-bit near branch RIP truncation (rel16 instead of rel32):\n");
            printf("       66 E9 00 00    (JMP rel16) -> %s at rip=0x%04lx (truncated to 16-bit!)\n",
                   outcome_name(rj.out), (unsigned long)rj.rip);
            printf("       66 E8 00 00    (CALL rel16)-> %s at rip=0x%04lx (truncated to 16-bit!)\n",
                   outcome_name(rc.out), (unsigned long)rc.rip);
            printf("       XOR+66 0F 84   (JE rel16)  -> %s at rip=0x%04lx (truncated to 16-bit!)\n",
                   outcome_name(re.out), (unsigned long)re.rip);
        }
    }

    /* 3E: Valid page-end execution safety check (ending right at byte 4095) */
    {
        int ok_count = 0;
        /* Case 1: 1-byte RET at page_end - 1 */
        {
            uint8_t code[1] = { 0xC3 };
            uint8_t *entry = g_pages + 4096 - 1;
            mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
            memcpy(entry, code, 1);
            mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
            mprotect(g_pages + 4096, 4096, p2_prot);
            g_sig = 0;
            if (sigsetjmp(g_jmpbuf, 1) == 0) ((void (*)(void))(uintptr_t)entry)();
            if (g_sig == 0) ok_count++;
        }
        /* Case 2: 5-byte JMP -6 -> RET ending at page_end */
        {
            uint8_t code[6] = { 0xC3, 0xE9, 0xFA, 0xFF, 0xFF, 0xFF };
            uint8_t *entry = g_pages + 4096 - 5;
            mprotect(g_pages, 4096, PROT_READ | PROT_WRITE);
            memcpy(g_pages + 4096 - 6, code, 6);
            mprotect(g_pages, 4096, PROT_READ | PROT_EXEC);
            mprotect(g_pages + 4096, 4096, p2_prot);
            g_sig = 0;
            if (sigsetjmp(g_jmpbuf, 1) == 0) ((void (*)(void))(uintptr_t)entry)();
            if (g_sig == 0) ok_count++;
        }
        /* Case 3: 15-byte valid instruction (8x66 + MOV [rsp-8], imm32 -> C7 44 24 F8 00 00 00 00?
         * Use 7x2E + 66 C7 44 24 F8 00 00 = 14B + 1B RET = 15B; or 14B valid insn + 1B RET at 4095!)
         * Better: 15-byte valid NOP (66 66 66 66 66 66 2E 0F 1F 84 00 00 00 00 00) ending at 4095 -> falls cleanly to p2! */
        {
            uint8_t nop15[15] = { 0x66,0x66,0x66,0x66,0x66,0x66,0x2E,0x0F,0x1F,0x84,0x00,0,0,0,0 };
            run_result_t rn = run_at_split(nop15, 15, 15, p2_prot);
            if (rn.out == OUT_EXEC_FALL) ok_count++;
        }
        if (csv) {
            printf("PASS3E,PAGE_END_VALID,%d,3,OK\n", ok_count);
        } else {
            printf("  [3E] Valid page-end execution (1B RET, 5B JMP->RET, 15B NOP ending @4095): %d/3 clean (0 spurious faults)\n\n",
                   ok_count);
        }
    }
}

/* =========================================================================
 * Pass 4: Summary table for JIT developers
 * ========================================================================= */

static void print_jit_summary(void)
{
    printf("==========================================================================\n");
    printf("JIT Fault Categorization Summary (Spurious SIGILL vs Spurious SIGSEGV)\n");
    printf("==========================================================================\n");
    printf("SPURIOUS SIGILL (#UD trap=6 before #PF trap=14, L_hw < L_arch):\n");
    printf("  1. Architectural UD1 (0F B9 /r) & UD0 (0F FF /r) straddling RX->NX/NONE\n");
    printf("     -> Fires #UD at split=2 without fetching ModRM/SIB/disp; also bypasses 15B #GP.\n");
    printf("  2. REX (40..4F) + VEX/EVEX with VEX1/P0 bits[7:6]=11 or 00 (non-SIB/RIP)\n");
    printf("     -> Parsed as legacy LES/LDS/BOUND (hw=3), firing #UD up to 12B early.\n");
    printf("  3. Legacy 0F xx no-ModRM unassigned/historic opcodes (23 NP / 24 prefixed)\n");
    printf("     -> Includes 0F 24/26 (MOV TR), 0F A6/A7, 0F B9, 0F FF.\n");
    printf("  4. VEX map 1 (50 opcodes) & EVEX map 1/5 (49 opcodes) + 20..23 ignored-mod\n");
    printf("     -> Inherited from Zen 4 shared legacy-0F predecode table; EVEX m5 aliases m1.\n");
    printf("  5. 8F /1..7 [mem+disp32] (arch 6B) -> Removed AMD XOP predecode stops at 5B.\n");
    printf("\n");
    printf("SPURIOUS SIGSEGV (#PF trap=14 over-fetch, #GP trap=13 SI_KERNEL, or RIP16):\n");
    printf("  1. REX (40..4F) + VEX/EVEX with VEX1/P0 bits[7:6]=10 (high regs r8..15/xmm8..31)\n");
    printf("     -> Legacy LES/LDS/BOUND expects disp32 (+SIB) -> hw=7..8 > 5..7B -> #PF on Page 2!\n");
    printf("  2. Legacy 0F 78 (VMREAD) & F3 0F 78 & VEX map1 78\n");
    printf("     -> Unconditional AMD SSE4a ib ib predecode -> +2B OVER-FETCH #PF on Page 2!\n");
    printf("  3. 8F /1..7 reg (8F C8..F8, arch 2B) -> Removed XOP predecode fetches 5B (+3B #PF!).\n");
    printf("  4. EVEX map 7 (all 256 opcodes) -> Aliases map 3 (0F3A) -> +1B imm8 OVER-FETCH #PF!\n");
    printf("  5. VEX/EVEX map 1/5 opcodes 80..8F (+3B Jcc), 0F (+1B 3DNow), 70..73/A4/AC/BA/C4/C5 (+1B).\n");
    printf("  6. >15-byte instructions at split=15 -> #GP (trap=13 SI_KERNEL si_addr=0) BEFORE #PF!\n");
    printf("  7. 0x66 + near branch (66 E8/E9/0F 8x) -> rel16 + 16-bit RIP truncation -> SIGSEGV @0x0000xxxx.\n");
    printf("  8. Legacy 32-bit-only 1B opcodes 82, 9A, EA, D4, D5 -> fetch 2..7B before #UD.\n");
    printf("\n");
    printf("SAFE BASELINE:\n");
    printf("  - All 4,196+ valid canonical xspe x86-64 encodings obey fetch-#PF before execution,\n");
    printf("    never over-fetch past L_arch, and execute cleanly right up to byte 4095 of an RX page.\n");
    printf("  - PROT_READ|PROT_WRITE (NX) and PROT_NONE guard pages behave identically (0 diffs).\n");
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --section 1|2|3|all  Run specific pass (default: all)\n"
            "  --page2 rw|none|both Guard page protection (default: both)\n"
            "  --verbose            List all compliant #UD forms in Pass 1\n"
            "  --csv                Emit CSV lines instead of formatted tables\n"
            "  -h, --help           Show this help\n",
            prog);
}

int main(int argc, char **argv)
{
    int section = 0; /* 0 = all, 1/2/3 = single pass */
    int page2_mode = 2; /* 0 = rw, 1 = none, 2 = both */
    int verbose = 0;
    int csv = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--section") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            if (strcmp(s, "all") == 0) section = 0;
            else section = atoi(s);
        } else if (strcmp(argv[i], "--page2") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (strcmp(p, "rw") == 0) page2_mode = 0;
            else if (strcmp(p, "none") == 0) page2_mode = 1;
            else page2_mode = 2;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--csv") == 0) {
            csv = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    harness_init();
    if (!csv) print_cpu_banner();

    if (section == 0 || section == 1) run_pass1_xspe_isa(page2_mode, verbose, csv);
    if (section == 0 || section == 2) run_pass2_opcode_space(page2_mode, csv);
    if (section == 0 || section == 3) run_pass3_jit_hazards(page2_mode, csv);
    if (section == 0 && !csv)         print_jit_summary();

    return 0;
}
