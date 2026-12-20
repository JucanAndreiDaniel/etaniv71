/*
 * ts_rdna3.h — Minimal RDNA 3 (GFX11) machine-code emitter for direct iGPU DRAM probing
 *
 * Encodings derived from AMD's Machine-Readable GPU ISA Specification (RDNA 3)
 * as checked in xspe/src/isa/rdna/gen/{fmt-,}rdna3.lisp (verified 1148/1148
 * against llvm-mc -mcpu=gfx1100).
 *
 * Zero external dependencies; compiles under both gcc/clang and xspe tools/xcc.
 */

#ifndef TAILSLAYER_TS_RDNA3_H
#define TAILSLAYER_TS_RDNA3_H

#include <stdint.h>
#include <stddef.h>

/* GFX11 scalar operand codes (note: GFX11 swaps NULL=124, M0=125 vs GFX10) */
#define TS_R3_NULL        124u
#define TS_R3_M0          125u
#define TS_R3_IMM0        128u /* inline integer constants 0..64 -> 128..192 */
#define TS_R3_LITERAL     255u

/* GFX11 S_SENDMSG_RTN message IDs */
#define TS_R3_MSG_REALTIME 0x83u /* 64-bit constant-frequency GPU realtime clock (~100 MHz) */

/* GFX11 HW_REG_SHADER_CYCLES (id=29, offset=0, size=20 bits) */
#define TS_R3_HWREG_SHADER_CYCLES (29u | (0u << 6) | (19u << 11))

/* Kernarg block passed to the RDNA3 tREFI probe kernel in s[0:1] (64 bytes) */
typedef struct ts_igpu_trefi_args {
    uint64_t probe_va;    /* +0x00: uncached DRAM address to read in tight loop */
    uint64_t out_va;      /* +0x08: output array of ts_igpu_record_t (16 bytes each) */
    uint32_t n_probes;    /* +0x10: timed iterations to execute */
    uint32_t threshold;   /* +0x14: record if lat > threshold (0 = record all up to max_records) */
    uint32_t max_records; /* +0x18: max ts_igpu_record_t entries in out_va */
    uint32_t warmup;      /* +0x1C: untimed warmup iterations before loop */
    uint64_t meta_va;     /* +0x20: 6 x uint64_t metadata output */
    uint64_t reserved[3]; /* +0x28..0x3F */
} ts_igpu_trefi_args_t;

typedef struct ts_igpu_record {
    uint64_t rt_ts;       /* 64-bit GPU realtime clock tick (gpu_counter_freq kHz) */
    uint32_t latency;     /* measured load latency (shader cycles or realtime ticks) */
    uint32_t loaded_val;  /* loaded 32-bit word (prevents dead-load issues & sanity check) */
} ts_igpu_record_t;

typedef struct ts_igpu_meta {
    uint64_t magic;       /* 0x52444E33 ("RDN3") */
    uint64_t n_recorded;  /* number of ts_igpu_record_t entries written */
    uint64_t ts_start;    /* GPU realtime clock before timed loop */
    uint64_t ts_end;      /* GPU realtime clock after timed loop */
    uint64_t probes_done; /* iterations completed */
    uint64_t flags;       /* bit 0: 1=realtime latency, 0=shader cycle latency */
} ts_igpu_meta_t;

typedef struct ts_r3_buf {
    uint32_t *words;
    int       max_dw;
    int       pos;
} ts_r3_buf_t;

static inline void ts_r3_emit(ts_r3_buf_t *b, uint32_t w)
{
    if (b->pos < b->max_dw)
        b->words[b->pos++] = w;
}

/* SOP2: 10 op:7 sdst:7 ssrc1:8 ssrc0:8 */
static inline void ts_r3_sop2(ts_r3_buf_t *b, uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1)
{
    ts_r3_emit(b, (2u << 30) | ((op & 0x7Fu) << 23) | ((sdst & 0x7Fu) << 16) |
                  ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
}

static inline void ts_r3_sop2_lit(ts_r3_buf_t *b, uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t lit)
{
    ts_r3_sop2(b, op, sdst, ssrc0, TS_R3_LITERAL);
    ts_r3_emit(b, lit);
}

/* SOP1: 101111101 sdst:7 op:8 ssrc0:8 */
static inline void ts_r3_sop1(ts_r3_buf_t *b, uint32_t op, uint32_t sdst, uint32_t ssrc0)
{
    ts_r3_emit(b, (0x17Du << 23) | ((sdst & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (ssrc0 & 0xFFu));
}

static inline void ts_r3_sop1_lit(ts_r3_buf_t *b, uint32_t op, uint32_t sdst, uint32_t lit)
{
    ts_r3_sop1(b, op, sdst, TS_R3_LITERAL);
    ts_r3_emit(b, lit);
}

/* SOPK: 1011 op:5 sdst:7 simm16:16 */
static inline void ts_r3_sopk(ts_r3_buf_t *b, uint32_t op, uint32_t sdst, uint32_t simm16)
{
    ts_r3_emit(b, (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sdst & 0x7Fu) << 16) | (simm16 & 0xFFFFu));
}

/* SOPC: 101111110 op:7 ssrc1:8 ssrc0:8 */
static inline void ts_r3_sopc(ts_r3_buf_t *b, uint32_t op, uint32_t ssrc0, uint32_t ssrc1)
{
    ts_r3_emit(b, (0x17Eu << 23) | ((op & 0x7Fu) << 16) | ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
}

/* SOPP: 101111111 op:7 simm16:16 */
static inline int ts_r3_sopp(ts_r3_buf_t *b, uint32_t op, int16_t simm16)
{
    int idx = b->pos;
    ts_r3_emit(b, (0x17Fu << 23) | ((op & 0x7Fu) << 16) | ((uint32_t)(uint16_t)simm16));
    return idx;
}

static inline void ts_r3_patch_branch(ts_r3_buf_t *b, int br_idx, int target_idx)
{
    int16_t rel = (int16_t)(target_idx - (br_idx + 1));
    b->words[br_idx] = (b->words[br_idx] & 0xFFFF0000u) | (uint32_t)(uint16_t)rel;
}

/* SMEM (64-bit): dw0 = 111101 op:8 ... glc:1 dlc:1 sdata:7 sbase:6, dw1 = soffset:7 .... offset:21 */
static inline void ts_r3_smem(ts_r3_buf_t *b, uint32_t op, uint32_t sdata, uint32_t sbase,
                              uint32_t offset, uint32_t glc, uint32_t dlc)
{
    ts_r3_emit(b, (0x3Du << 26) | ((op & 0xFFu) << 18) | ((glc & 1u) << 14) | ((dlc & 1u) << 13) |
                  ((sdata & 0x7Fu) << 6) | ((sbase >> 1) & 0x3Fu));
    ts_r3_emit(b, (TS_R3_NULL << 25) | (offset & 0x1FFFFFu));
}

/* VOP1: 0111111 vdst:8 op:8 src0:9 */
static inline void ts_r3_vop1(ts_r3_buf_t *b, uint32_t op, uint32_t vdst, uint32_t src0)
{
    ts_r3_emit(b, (0x3Fu << 25) | ((vdst & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (src0 & 0x1FFu));
}

/* VOP2: 0 op:6 vdst:8 vsrc1:8 src0:9 */
static inline void ts_r3_vop2(ts_r3_buf_t *b, uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1)
{
    ts_r3_emit(b, ((op & 0x3Fu) << 25) | ((vdst & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
}

/* VOPC: 0111110 op:8 vsrc1:8 src0:9 */
static inline void ts_r3_vopc(ts_r3_buf_t *b, uint32_t op, uint32_t src0, uint32_t vsrc1)
{
    ts_r3_emit(b, (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) | (src0 & 0x1FFu));
}

/* VOP3A (64-bit): dw0 = 110101 op:10 clmp:1 opsel:4 abs:3 vdst:8, dw1 = neg:3 omod:2 src2:9 src1:9 src0:9 */
static inline void ts_r3_vop3a(ts_r3_buf_t *b, uint32_t op, uint32_t vdst,
                               uint32_t src0, uint32_t src1, uint32_t src2)
{
    ts_r3_emit(b, (0x35u << 26) | ((op & 0x3FFu) << 16) | (vdst & 0xFFu));
    ts_r3_emit(b, ((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
}

/* VOP3P (64-bit): dw0 = 11001100 . op:7 clmp:1 opsel_hi2:1 opsel:3 neg_hi:3 vdst:8,
 *                 dw1 = neg:3 opsel_hi:2 src2:9 src1:9 src0:9 */
static inline void ts_r3_vop3p(ts_r3_buf_t *b, uint32_t op, uint32_t vdst,
                               uint32_t src0, uint32_t src1, uint32_t src2)
{
    ts_r3_emit(b, (0xCCu << 24) | ((op & 0x7Fu) << 16) | (vdst & 0xFFu));
    ts_r3_emit(b, ((src2 & 0x1FFu) << 18) | ((src1 & 0x1FFu) << 9) | (src0 & 0x1FFu));
}

/* DS (64-bit LDS): dw0 = 110110 op:8 gds:1 . offset1:8 offset0:8, dw1 = vdst:8 data1:8 data0:8 addr:8 */
static inline void ts_r3_ds(ts_r3_buf_t *b, uint32_t op, uint32_t vdst, uint32_t addr,
                            uint32_t data0, uint32_t data1, uint32_t offset0, uint32_t offset1)
{
    ts_r3_emit(b, (0x36u << 26) | ((op & 0xFFu) << 18) | ((offset1 & 0xFFu) << 8) | (offset0 & 0xFFu));
    ts_r3_emit(b, ((vdst & 0xFFu) << 24) | ((data1 & 0xFFu) << 16) |
                  ((data0 & 0xFFu) << 8) | (addr & 0xFFu));
}

/* DPP16 extension dword (follows VOP1/VOP2 with src0 = 250) */
static inline void ts_r3_dpp16(ts_r3_buf_t *b, uint32_t vsrc0, uint32_t dpp_ctrl)
{
    ts_r3_emit(b, (0xFu << 28) | (0xFu << 24) | (1u << 19) | ((dpp_ctrl & 0x1FFu) << 8) | (vsrc0 & 0xFFu));
}

/* VOPD (64-bit dual-issue): dw0 = 110010 opx:4 opy:5 vsrcx1:8 srcx0:9,
 *                           dw1 = vdstx:8 vdsty[7:1]:7 vsrcy1:8 srcy0:9
 * Note: vdstx and vdsty must have opposite parity (bit 0 of vdsty is !bit0(vdstx)). */
static inline void ts_r3_vopd(ts_r3_buf_t *b,
                              uint32_t opx, uint32_t vdstx, uint32_t srcx0, uint32_t vsrcx1,
                              uint32_t opy, uint32_t vdsty, uint32_t srcy0, uint32_t vsrcy1)
{
    ts_r3_emit(b, (0x32u << 26) | ((opx & 0xFu) << 22) | ((opy & 0x1Fu) << 17) |
                  ((vsrcx1 & 0xFFu) << 9) | (srcx0 & 0x1FFu));
    ts_r3_emit(b, ((vdstx & 0xFFu) << 24) | (((vdsty >> 1) & 0x7Fu) << 17) |
                  ((vsrcy1 & 0xFFu) << 9) | (srcy0 & 0x1FFu));
}

/* GFX11 scheduling/hint SOPP instructions */
static inline void ts_r3_nop(ts_r3_buf_t *b, uint16_t count)       { (void)ts_r3_sopp(b, 0u, (int16_t)count); }
static inline void ts_r3_clause(ts_r3_buf_t *b, uint16_t n_insns)  { (void)ts_r3_sopp(b, 5u, (int16_t)(n_insns > 0 ? n_insns - 1u : 0u)); }
static inline void ts_r3_delay_alu(ts_r3_buf_t *b, uint16_t imm16) { (void)ts_r3_sopp(b, 7u, (int16_t)imm16); }

/* GLOBAL (64-bit): dw0 = 110111 . op:7 10 slc:1 glc:1 dlc:1 offset:13, dw1 = vdst:8 sve:1 saddr:7 data:8 addr:8 */
static inline void ts_r3_global(ts_r3_buf_t *b, uint32_t op, uint32_t vdst, uint32_t vaddr,
                                uint32_t vdata, uint32_t saddr, int32_t offset,
                                uint32_t slc, uint32_t glc, uint32_t dlc)
{
    ts_r3_emit(b, (0x37u << 26) | ((op & 0x7Fu) << 18) | (2u << 16) |
                  ((slc & 1u) << 15) | ((glc & 1u) << 14) | ((dlc & 1u) << 13) |
                  ((uint32_t)offset & 0x1FFFu));
    ts_r3_emit(b, ((vdst & 0xFFu) << 24) | ((saddr & 0x7Fu) << 16) |
                  ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu));
}

/* Minimal 1-instruction wave32 kernel (s_endpgm) for dispatch-overhead microbenchmarks */
static inline int ts_rdna3_emit_noop_kernel(uint32_t *code, int max_dw)
{
    ts_r3_buf_t b = { code, max_dw, 0 };
    (void)ts_r3_sopp(&b, 48u, 0); /* s_endpgm */
    return b.pos;
}

/* Minimal wave32 kernel that writes 0xC0DE0001 to s[0:1] */
static inline int ts_rdna3_emit_stamp_kernel(uint32_t *code, int max_dw)
{
    ts_r3_buf_t b = { code, max_dw, 0 };
    ts_r3_vop1(&b, 1u, 0u, TS_R3_IMM0);               /* v0 = 0 */
    ts_r3_sop1_lit(&b, 0u, 4u, 0xC0DE0001u);          /* s4 = 0xC0DE0001 */
    ts_r3_vop1(&b, 1u, 1u, 4u);                       /* v1 = s4 */
    ts_r3_global(&b, 26u, 0u, 0u, 1u, 0u, 0, 0u, 1u, 0u); /* global_store_b32 v0, v1, s[0:1] glc */
    ts_r3_sopk(&b, 24u, TS_R3_NULL, 0u);              /* s_waitcnt_vscnt null, 0 */
    (void)ts_r3_sopp(&b, 48u, 0);                     /* s_endpgm */
    return b.pos;
}

/*
 * Emit the RDNA 3 (GFX11) wave32 single-thread DRAM tREFI probe kernel.
 *
 * Register allocation:
 *   s[0:1]   kernarg pointer (from COMPUTE_USER_DATA_0..1)
 *   s[4:5]   probe_va
 *   s[6:7]   out_va
 *   s8       n_probes
 *   s9       threshold
 *   s10      max_records
 *   s11      warmup
 *   s[12:13] meta_va
 *   s14      loop counter (iter)
 *   s15      recorded count (rec_count)
 *   s[16:17] t0 / spike realtime timestamp
 *   s[18:19] t1 (realtime mode) or c0/c1 (shader cycle mode)
 *   s20      lat (measured latency)
 *   s[22:23] ts_start
 *   s[24:25] ts_end
 *   v0       constant 0 (vaddr for probe_va and meta_va)
 *   v1       out_offset (bytes into out_va; increments by 16 per record)
 *   v2       loaded 32-bit word from probe_va
 *   v[4:7]   store staging VGPRs
 *
 * Returns number of 32-bit dwords emitted.
 */
static inline int ts_rdna3_emit_trefi_kernel(uint32_t *code, int max_dw, int use_realtime_lat)
{
    ts_r3_buf_t b;
    int warmup_skip_br, warmup_loop_lbl;
    int probe_skip_br, probe_loop_lbl;
    int skip_store_br1, skip_store_br2;

    b.words  = code;
    b.max_dw = max_dw;
    b.pos    = 0;

    /* Load kernargs from s[0:1] via SMEM s_load_b64 (op=1) */
    ts_r3_smem(&b, 1u, 4u,  0u, 0x00u, 0u, 0u); /* s[4:5]   = probe_va */
    ts_r3_smem(&b, 1u, 6u,  0u, 0x08u, 0u, 0u); /* s[6:7]   = out_va */
    ts_r3_smem(&b, 1u, 8u,  0u, 0x10u, 0u, 0u); /* s[8:9]   = (n_probes, threshold) */
    ts_r3_smem(&b, 1u, 10u, 0u, 0x18u, 0u, 0u); /* s[10:11] = (max_records, warmup) */
    ts_r3_smem(&b, 1u, 12u, 0u, 0x20u, 0u, 0u); /* s[12:13] = meta_va */
    ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);         /* s_waitcnt_lgkmcnt null, 0 */

    /* Init VGPRs & counters */
    ts_r3_vop1(&b, 1u, 0u, TS_R3_IMM0);          /* v0 = 0 */
    ts_r3_vop1(&b, 1u, 1u, TS_R3_IMM0);          /* v1 = 0 (out byte offset) */
    ts_r3_sop1(&b, 0u, 14u, TS_R3_IMM0);         /* s14 = 0 (iter) */
    ts_r3_sop1(&b, 0u, 15u, TS_R3_IMM0);         /* s15 = 0 (rec_count) */

    /* ---- Warmup loop: while (s14 < s11) ---- */
    ts_r3_sopc(&b, 10u, 14u, 11u);               /* s_cmp_lt_u32 s14, s11 */
    warmup_skip_br = ts_r3_sopp(&b, 33u, 0);     /* s_cbranch_scc0 warmup_done */
    warmup_loop_lbl = b.pos;
    ts_r3_global(&b, 20u, 2u, 0u, 0u, 4u, 0, 1u, 1u, 1u); /* global_load_b32 v2, v0, s[4:5] slc glc dlc */
    ts_r3_sopk(&b, 25u, TS_R3_NULL, 0u);         /* s_waitcnt_vmcnt null, 0 */
    ts_r3_sop2(&b, 0u, 14u, 14u, TS_R3_IMM0 + 1u); /* s_add_u32 s14, s14, 1 */
    ts_r3_sopc(&b, 10u, 14u, 11u);               /* s_cmp_lt_u32 s14, s11 */
    ts_r3_sopp(&b, 34u, (int16_t)(warmup_loop_lbl - (b.pos + 1))); /* s_cbranch_scc1 warmup_loop */
    ts_r3_patch_branch(&b, warmup_skip_br, b.pos);

    /* Capture ts_start -> s[22:23] */
    ts_r3_sop1(&b, 77u, 22u, TS_R3_MSG_REALTIME);
    ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);

    /* ---- Main timed probe loop: for (s14 = 0; s14 < s8; s14++) ---- */
    ts_r3_sop1(&b, 0u, 14u, TS_R3_IMM0);         /* s14 = 0 */
    ts_r3_sopc(&b, 10u, 14u, 8u);                /* s_cmp_lt_u32 s14, s8 */
    probe_skip_br = ts_r3_sopp(&b, 33u, 0);      /* s_cbranch_scc0 probe_done */
    probe_loop_lbl = b.pos;

    if (use_realtime_lat) {
        /* Read constant-freq realtime clock t0 -> s[16:17] */
        ts_r3_sop1(&b, 77u, 16u, TS_R3_MSG_REALTIME);
        ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);
        /* Uncached global load bypassing L0/L1/L2 */
        ts_r3_global(&b, 20u, 2u, 0u, 0u, 4u, 0, 1u, 1u, 1u);
        ts_r3_sopk(&b, 25u, TS_R3_NULL, 0u);     /* s_waitcnt_vmcnt null, 0 */
        /* Read realtime clock t1 -> s[18:19] */
        ts_r3_sop1(&b, 77u, 18u, TS_R3_MSG_REALTIME);
        ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);
        /* s20 = s18 - s16 (low 32 bits of delta ticks; max single load << 42s) */
        ts_r3_sop2(&b, 1u, 20u, 18u, 16u);
    } else {
        /* Read 20-bit shader cycle counter c0 -> s18 (single cycle, zero msg overhead) */
        ts_r3_sopk(&b, 17u, 18u, TS_R3_HWREG_SHADER_CYCLES);
        /* Uncached global load bypassing L0/L1/L2 */
        ts_r3_global(&b, 20u, 2u, 0u, 0u, 4u, 0, 1u, 1u, 1u);
        ts_r3_sopk(&b, 25u, TS_R3_NULL, 0u);     /* s_waitcnt_vmcnt null, 0 */
        /* Read 20-bit shader cycle counter c1 -> s19 */
        ts_r3_sopk(&b, 17u, 19u, TS_R3_HWREG_SHADER_CYCLES);
        /* s20 = (s19 - s18) & 0xFFFFF */
        ts_r3_sop2(&b, 1u, 20u, 19u, 18u);
        ts_r3_sop2_lit(&b, 22u, 20u, 20u, 0x000FFFFFu);
    }

    /* Check if lat > threshold (s20 > s9); if threshold==0, all lat>0 are recorded */
    ts_r3_sopc(&b, 8u, 20u, 9u);                 /* s_cmp_gt_u32 s20, s9 */
    skip_store_br1 = ts_r3_sopp(&b, 33u, 0);     /* s_cbranch_scc0 next_iter */

    /* Check if rec_count < max_records (s15 < s10) */
    ts_r3_sopc(&b, 10u, 15u, 10u);               /* s_cmp_lt_u32 s15, s10 */
    skip_store_br2 = ts_r3_sopp(&b, 33u, 0);     /* s_cbranch_scc0 next_iter */

    if (!use_realtime_lat) {
        /* Capture 64-bit constant-freq realtime timestamp ONLY on spike */
        ts_r3_sop1(&b, 77u, 16u, TS_R3_MSG_REALTIME);
        ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);
    }

    /* Store 16-byte ts_igpu_record_t at out_va + v1:
     *   +0x00: rt_ts (s[16:17])
     *   +0x08: latency (s20)
     *   +0x0C: loaded_val (v2)
     */
    ts_r3_vop1(&b, 1u, 4u, 16u);                 /* v4 = s16 (rt_ts lo) */
    ts_r3_vop1(&b, 1u, 5u, 17u);                 /* v5 = s17 (rt_ts hi) */
    ts_r3_global(&b, 27u, 0u, 1u, 4u, 6u, 0, 0u, 1u, 0u);  /* global_store_b64 v1, v[4:5], s[6:7] glc */
    ts_r3_vop1(&b, 1u, 6u, 20u);                 /* v6 = s20 (latency) */
    ts_r3_global(&b, 26u, 0u, 1u, 6u, 6u, 8, 0u, 1u, 0u);  /* global_store_b32 v1, v6, s[6:7] offset:8 glc */
    ts_r3_global(&b, 26u, 0u, 1u, 2u, 6u, 12, 0u, 1u, 0u); /* global_store_b32 v1, v2, s[6:7] offset:12 glc */

    /* rec_count++, out_offset += 16 */
    ts_r3_sop2(&b, 0u, 15u, 15u, TS_R3_IMM0 + 1u);
    ts_r3_vop2(&b, 37u, 1u, TS_R3_IMM0 + 16u, 1u); /* v_add_nc_u32 v1, 16, v1 */

    /* next_iter: */
    ts_r3_patch_branch(&b, skip_store_br1, b.pos);
    ts_r3_patch_branch(&b, skip_store_br2, b.pos);

    ts_r3_sop2(&b, 0u, 14u, 14u, TS_R3_IMM0 + 1u); /* s14++ */
    ts_r3_sopc(&b, 10u, 14u, 8u);                  /* s14 < n_probes */
    ts_r3_sopp(&b, 34u, (int16_t)(probe_loop_lbl - (b.pos + 1)));

    /* probe_done: */
    ts_r3_patch_branch(&b, probe_skip_br, b.pos);

    /* Capture ts_end -> s[24:25] */
    ts_r3_sop1(&b, 77u, 24u, TS_R3_MSG_REALTIME);
    ts_r3_sopk(&b, 27u, TS_R3_NULL, 0u);

    /* Write ts_igpu_meta_t to meta_va (s[12:13]) using v0=0 */
    /* +0x00: magic = 0x52444E33 */
    ts_r3_sop1_lit(&b, 0u, 26u, 0x52444E33u);
    ts_r3_sop1(&b, 0u, 27u, TS_R3_IMM0);
    ts_r3_vop1(&b, 1u, 4u, 26u);
    ts_r3_vop1(&b, 1u, 5u, 27u);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x00, 1u, 1u, 0u);

    /* +0x08: n_recorded = s15 */
    ts_r3_vop1(&b, 1u, 4u, 15u);
    ts_r3_vop1(&b, 1u, 5u, TS_R3_IMM0);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x08, 1u, 1u, 0u);

    /* +0x10: ts_start = s[22:23] */
    ts_r3_vop1(&b, 1u, 4u, 22u);
    ts_r3_vop1(&b, 1u, 5u, 23u);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x10, 1u, 1u, 0u);

    /* +0x18: ts_end = s[24:25] */
    ts_r3_vop1(&b, 1u, 4u, 24u);
    ts_r3_vop1(&b, 1u, 5u, 25u);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x18, 1u, 1u, 0u);

    /* +0x20: probes_done = s14 */
    ts_r3_vop1(&b, 1u, 4u, 14u);
    ts_r3_vop1(&b, 1u, 5u, TS_R3_IMM0);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x20, 1u, 1u, 0u);

    /* +0x28: flags */
    ts_r3_vop1(&b, 1u, 4u, TS_R3_IMM0 + (use_realtime_lat ? 1u : 0u));
    ts_r3_vop1(&b, 1u, 5u, TS_R3_IMM0);
    ts_r3_global(&b, 27u, 0u, 0u, 4u, 12u, 0x28, 1u, 1u, 0u);

    /* Drain all vector stores and exit */
    ts_r3_sopk(&b, 24u, TS_R3_NULL, 0u);         /* s_waitcnt_vscnt null, 0 */
    ts_r3_sopp(&b, 48u, 0);                      /* s_endpgm */

    return b.pos;
}

#endif /* TAILSLAYER_TS_RDNA3_H */
