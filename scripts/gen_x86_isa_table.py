#!/usr/bin/env python3
"""
gen_x86_isa_table.py - Extract x86-64 ISA instruction forms from xspe into C99.

Reads xspe's x86-64 ISA definitions (src/isa/x86/*.lisp and gen/*.lisp),
verifies every definsn encoding word bit-for-bit against defx86.lisp's
x86-encoding algorithm, and writes include/tailslayer/ts_x86_isa.h so
etaniv71 compiles with zero external dependencies.

Usage:
    python3 scripts/gen_x86_isa_table.py [path/to/xspe] [output_header]
"""

import os
import re
import sys


X86_LISP_FILES = [
    "gen/gp.lisp",
    "gen/sse.lisp",
    "gen/avx.lisp",
    "gen/avx512.lisp",
    "avx512mask.lisp",
    "avx512vl.lisp",
    "avx512zmm.lisp",
    "gfni.lisp",
    "sse4a.lisp",
    "pcmpstr.lisp",
    "x87forms.lisp",
    "misc.lisp",
    "sysforms.lisp",
]

# Bitfield layout matching xspe/src/isa/x86/defx86.lisp (*x86-enc-fields*)
ENC_FIELDS = {
    "opc": (8, 0),
    "map": (2, 8),
    "p66": (1, 10),
    "rep": (2, 11),
    "rexw": (1, 13),
    "vex": (1, 14),
    "vexl": (1, 15),
    "pp": (2, 16),
    "vexw": (1, 18),
    "modrm": (4, 19),
    "plusr": (1, 23),
    "imm": (4, 24),
    "imm2": (4, 28),
    "extra": (9, 32),
    "byte": (1, 41),
    "rmmem": (1, 42),
    "rmreg": (1, 43),
    "lig": (1, 44),
    "wig": (1, 45),
    "is4": (1, 46),
    "evex": (1, 47),
    "evexb": (1, 48),
    "rc": (2, 49),
    "regcls": (3, 51),
    "rmcls": (3, 54),
    "vvvvcls": (3, 57),
}

CLS_CODE = {"gpr": 1, "vec": 2, "kreg": 3, "mm": 4, "sreg": 5, "fpr": 6}


def tokenize(s):
    tokens = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c in " \t\r\n":
            i += 1
        elif c == ";":
            while i < n and s[i] != "\n":
                i += 1
        elif c in "()":
            tokens.append(c)
            i += 1
        elif c == '"':
            j = i + 1
            buf = []
            while j < n and s[j] != '"':
                if s[j] == "\\" and j + 1 < n:
                    buf.append(s[j + 1])
                    j += 2
                else:
                    buf.append(s[j])
                    j += 1
            tokens.append(("STR", "".join(buf)))
            i = j + 1
        elif c in "'`,":
            if c == "," and i + 1 < n and s[i + 1] == "@":
                tokens.append(",@")
                i += 2
            else:
                tokens.append(c)
                i += 1
        elif c == "#" and i + 1 < n and s[i + 1] == "|":
            i += 2
            depth = 1
            while i + 1 < n and depth > 0:
                if s[i] == "#" and s[i + 1] == "|":
                    depth += 1
                    i += 2
                elif s[i] == "|" and s[i + 1] == "#":
                    depth -= 1
                    i += 2
                else:
                    i += 1
        else:
            j = i
            while j < n and s[j] not in ' \t\r\n();"':
                j += 1
            tokens.append(("SYM", s[i:j]))
            i = j
    return tokens


def parse_all(s):
    toks = tokenize(s)
    pos = 0
    n = len(toks)

    def parse_one():
        nonlocal pos
        if pos >= n:
            return None
        t = toks[pos]
        if t == "(":
            pos += 1
            lst = []
            while pos < n and toks[pos] != ")":
                lst.append(parse_one())
            if pos < n and toks[pos] == ")":
                pos += 1
            return lst
        if t in ("'", "`", ",", ",@"):
            pos += 1
            return [t, parse_one()]
        pos += 1
        return t

    out = []
    while pos < n:
        out.append(parse_one())
    return out


def sym(x):
    return x[1].lower() if isinstance(x, tuple) and x[0] == "SYM" else None


def is_str(x):
    return isinstance(x, tuple) and x[0] == "STR"


def hex_byte_p(w):
    return len(w) == 2 and all(c in "0123456789abcdefABCDEF" for c in w)


def compute_enc(opcode, operands, opsize, vlen, addr=64):
    f = {"modrm": 0, "extra": 0}
    bytes_list = []
    vex = False
    imms = []
    words = [w for w in re.split(r"[ ,]+", opcode.strip()) if w]
    for w in words:
        if w in ("+", "NP", "NFx"):
            continue
        elif w == "REX.W":
            f["rexw"] = 1
        elif w in ("{rn-sae}", "{rd-sae}", "{ru-sae}", "{rz-sae}"):
            f["evexb"] = 1
            f["rc"] = ["{rn-sae}", "{rd-sae}", "{ru-sae}", "{rz-sae}"].index(w)
        elif w.startswith("VEX.") or w.startswith("EVEX."):
            vex = True
            if w.startswith("EVEX."):
                f["evex"] = 1
            else:
                f["vex"] = 1
            for p in w.split(".")[1:]:
                if p in ("LZ", "L0", "128"):
                    f["vexl"] = 0
                elif p in ("LIG", "LLIG"):
                    f["lig"] = 1
                elif p == "NP":
                    pass
                elif p in ("L1", "256"):
                    f["vexl"] = 1
                elif p == "512":
                    f["rc"] = 2
                elif p == "66":
                    f["pp"] = 1
                elif p == "F3":
                    f["pp"] = 2
                elif p == "F2":
                    f["pp"] = 3
                elif p == "0F":
                    f["map"] = 1
                elif p == "0F38":
                    f["map"] = 2
                elif p == "0F3A":
                    f["map"] = 3
                elif p == "W1":
                    f["vexw"] = 1
                elif p == "W0":
                    pass
                elif p == "WIG":
                    f["wig"] = 1
                else:
                    raise ValueError(f"Unknown VEX/EVEX field {p} in {opcode}")
        elif w.startswith("/r"):
            f["modrm"] = 9
        elif len(w) == 2 and w[0] == "/" and w[1] in "01234567":
            f["modrm"] = 1 + int(w[1])
        elif w == "/is4":
            f["is4"] = 1
            imms.append(1)
        elif w in ("ib", "cb"):
            imms.append(1)
        elif w in ("iw", "cw"):
            imms.append(2)
        elif w in ("id", "cd"):
            imms.append(4)
        elif w == "io":
            imms.append(8)
        elif w in ("rb", "rw", "rd", "ro"):
            f["plusr"] = 1
        elif len(w) >= 2 and hex_byte_p(w[:2]):
            b = int(w[:2], 16)
            rest = w[2:]
            if rest == "":
                pass
            elif rest == "+i" and bytes_list and 0xD8 <= bytes_list[-1] <= 0xDF and b >= 0xC0:
                f["modrm"] = 1 + ((b >> 3) & 7)
                b = None
            elif rest.startswith("+"):
                f["plusr"] = 1
            elif rest == "/r":
                f["modrm"] = 9
            elif b == 0x0F and hex_byte_p(rest):
                bytes_list.append(b)
                b = int(rest, 16)
            else:
                raise ValueError(f"Unknown opcode word {w} in {opcode}")
            if b is not None:
                if not bytes_list and not vex and b in (0x66, 0xF2, 0xF3):
                    if b == 0x66:
                        f["p66"] = 1
                    else:
                        f["rep"] = 1 if b == 0xF3 else 2
                else:
                    bytes_list.append(b)
        else:
            raise ValueError(f"Unknown opcode word {w} in {opcode}")

    for o in operands:
        if len(o) >= 2 and sym(o[1]) == ":moffs":
            imms.append(addr // 8)
    if not vex and len(bytes_list) >= 2 and bytes_list[0] == 0x0F:
        bytes_list.pop(0)
        f["map"] = 1
        if len(bytes_list) >= 2 and bytes_list[0] in (0x38, 0x3A):
            f["map"] = 2 if bytes_list.pop(0) == 0x38 else 3
    f["opc"] = bytes_list.pop(0)
    if bytes_list:
        f["extra"] = 256 + bytes_list.pop(0)
    f["imm"] = imms[0] if len(imms) > 0 else 0
    f["imm2"] = imms[1] if len(imms) > 1 else 0
    if opsize == 16 and not vex and vlen == 0:
        f["p66"] = 1
    for o in operands:
        role = sym(o[1])
        cls = sym(o[2])
        width = int(sym(o[3])) if sym(o[3]) and sym(o[3]).isdigit() else 0
        opts = [sym(x) for x in o[5:]]
        if cls == "gpr" and width == 8 and role in (":reg", ":rm", ":opreg"):
            f["byte"] = 1
        if role == ":reg":
            f["regcls"] = CLS_CODE.get(cls, 0)
        elif role in (":rm", ":opreg"):
            f["rmcls"] = CLS_CODE.get(cls, 0)
        elif role == ":vvvv":
            f["vvvvcls"] = CLS_CODE.get(cls, 0)
        if role == ":rm":
            if cls == "mem":
                f["rmmem"] = 1
            if not (cls == "mem" or ":mem" in opts):
                f["rmreg"] = 1
            if f.get("modrm", 0) == 0 and f.get("plusr", 0) == 0:
                f["modrm"] = 1

    word = 0
    for k, v in f.items():
        w, pos = ENC_FIELDS[k]
        word |= (v & ((1 << w) - 1)) << pos
    return word


def c_escape(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


def extract_forms(xspe_root):
    base = os.path.join(xspe_root, "src", "isa", "x86")
    forms = {}
    order = []
    mismatches = 0

    def walk(expr):
        nonlocal mismatches
        if not isinstance(expr, list) or not expr:
            return
        h = sym(expr[0])
        if h == "definsn" and len(expr) >= 5 and sym(expr[1]) == "x86":
            name = sym(expr[2])
            enc_bits = int(expr[3][1].split()[-1], 2)
            operands = []
            props = {}
            for sub in expr[4:]:
                if isinstance(sub, list) and sub:
                    sh = sym(sub[0])
                    if sh == ":operands":
                        operands = sub[1:]
                    elif sh == ":props":
                        it = iter(sub[1:])
                        for k in it:
                            props[sym(k)] = next(it, None)
            opcode = props[":opcode"][1] if ":opcode" in props and is_str(props[":opcode"]) else ""
            asm = props[":asm"][1] if ":asm" in props and is_str(props[":asm"]) else ""
            page = props[":page"][1] if ":page" in props and is_str(props[":page"]) else ""
            opsize = int(sym(props[":opsize"])) if ":opsize" in props and sym(props[":opsize"]) else 0
            vlen = int(sym(props[":vlen"])) if ":vlen" in props and sym(props[":vlen"]) else 0
            cpuid = ""
            if ":cpuid" in props and isinstance(props[":cpuid"], list):
                cpuid = ",".join(sym(x).lstrip(":") for x in props[":cpuid"] if sym(x))
            calc = compute_enc(opcode, operands, opsize, vlen)
            if calc != enc_bits:
                mismatches += 1
            if name not in forms:
                order.append(name)
            forms[name] = (name, enc_bits, opcode, asm, page, cpuid)
        elif h == "defx86" and len(expr) >= 4 and is_str(expr[2]):
            name = sym(expr[1])
            opcode = expr[2][1]
            operands = expr[3] if isinstance(expr[3], list) else []
            opts = {}
            for sub in expr[4:]:
                if isinstance(sub, list) and sub and sym(sub[0]) and sym(sub[0]).startswith(":"):
                    opts[sym(sub[0])] = sub[1:]
                else:
                    break
            asm = opts[":asm"][0][1] if ":asm" in opts and is_str(opts[":asm"][0]) else ""
            page = opts[":page"][0][1] if ":page" in opts and is_str(opts[":page"][0]) else ""
            opsize = int(sym(opts[":opsize"][0])) if ":opsize" in opts and sym(opts[":opsize"][0]) else 0
            vlen = int(sym(opts[":vlen"][0])) if ":vlen" in opts and sym(opts[":vlen"][0]) else 0
            cpuid = ",".join(sym(x).lstrip(":") for x in opts.get(":cpuid", []) if sym(x))
            calc = compute_enc(opcode, operands, opsize, vlen)
            if name not in forms:
                order.append(name)
            forms[name] = (name, calc, opcode, asm, page, cpuid)
        else:
            for sub in expr:
                walk(sub)

    for rel in X86_LISP_FILES:
        path = os.path.join(base, rel)
        with open(path, "r", encoding="utf-8") as fh:
            for expr in parse_all(fh.read()):
                walk(expr)

    if mismatches != 0:
        raise RuntimeError(f"Encoding verification failed: {mismatches} mismatches")
    return [forms[n] for n in order]


def write_header(forms, out_path):
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as out:
        out.write(
            f"""/*
 * ts_x86_isa.h - x86-64 ISA encoding table & emitter extracted from xspe
 *
 * AUTO-GENERATED by scripts/gen_x86_isa_table.py from scarletnx/xspe
 * (src/isa/x86/gen/{{gp,sse,avx,avx512}}.lisp + avx512mask/vl/zmm, gfni,
 * sse4a, pcmpstr, x87forms, misc, sysforms). Total forms: {len(forms)}.
 *
 * Bitfield layout matches xspe/src/isa/x86/defx86.lisp (*x86-enc-fields*)
 * and the C99 emitters below mirror xspe/src/isa/x86/enc.lisp.
 */

#ifndef TAILSLAYER_TS_X86_ISA_H
#define TAILSLAYER_TS_X86_ISA_H

#include <stdint.h>

#define TS_X86E_OPC(e)     ((uint8_t)((e) & 0xFFU))
#define TS_X86E_MAP(e)     ((uint8_t)(((e) >> 8) & 0x3U))
#define TS_X86E_P66(e)     ((uint8_t)(((e) >> 10) & 0x1U))
#define TS_X86E_REP(e)     ((uint8_t)(((e) >> 11) & 0x3U))
#define TS_X86E_REXW(e)    ((uint8_t)(((e) >> 13) & 0x1U))
#define TS_X86E_VEX(e)     ((uint8_t)(((e) >> 14) & 0x1U))
#define TS_X86E_VEXL(e)    ((uint8_t)(((e) >> 15) & 0x1U))
#define TS_X86E_PP(e)      ((uint8_t)(((e) >> 16) & 0x3U))
#define TS_X86E_VEXW(e)    ((uint8_t)(((e) >> 18) & 0x1U))
#define TS_X86E_MODRM(e)   ((uint8_t)(((e) >> 19) & 0xFU))
#define TS_X86E_PLUSR(e)   ((uint8_t)(((e) >> 23) & 0x1U))
#define TS_X86E_IMM(e)     ((uint8_t)(((e) >> 24) & 0xFU))
#define TS_X86E_IMM2(e)    ((uint8_t)(((e) >> 28) & 0xFU))
#define TS_X86E_EXTRA(e)   ((uint16_t)(((e) >> 32) & 0x1FFU))
#define TS_X86E_BYTE(e)    ((uint8_t)(((e) >> 41) & 0x1U))
#define TS_X86E_RMMEM(e)   ((uint8_t)(((e) >> 42) & 0x1U))
#define TS_X86E_RMREG(e)   ((uint8_t)(((e) >> 43) & 0x1U))
#define TS_X86E_LIG(e)     ((uint8_t)(((e) >> 44) & 0x1U))
#define TS_X86E_WIG(e)     ((uint8_t)(((e) >> 45) & 0x1U))
#define TS_X86E_IS4(e)     ((uint8_t)(((e) >> 46) & 0x1U))
#define TS_X86E_EVEX(e)    ((uint8_t)(((e) >> 47) & 0x1U))
#define TS_X86E_EVEXB(e)   ((uint8_t)(((e) >> 48) & 0x1U))
#define TS_X86E_RC(e)      ((uint8_t)(((e) >> 49) & 0x3U))
#define TS_X86E_REGCLS(e)  ((uint8_t)(((e) >> 51) & 0x7U))
#define TS_X86E_RMCLS(e)   ((uint8_t)(((e) >> 54) & 0x7U))
#define TS_X86E_VVVVCLS(e) ((uint8_t)(((e) >> 57) & 0x7U))

typedef struct {{
    uint64_t    enc;
    const char *name;
    const char *opcode;
    const char *asm_str;
    const char *page;
    const char *cpuid;
}} ts_x86_form_t;

static inline int ts_x86_emit_head(uint8_t *buf, uint64_t e,
                                   int r, int x, int b, int r2,
                                   int vvvv, int bytereg)
{{
    int p = 0;
    int map = TS_X86E_MAP(e);
    int v4 = vvvv & 15;
    if (TS_X86E_EVEX(e)) {{
        int ll = TS_X86E_EVEXB(e) ? TS_X86E_RC(e) : (TS_X86E_VEXL(e) | TS_X86E_RC(e));
        buf[p++] = 0x62;
        buf[p++] = (uint8_t)(((1 - r) << 7) | ((1 - x) << 6) | ((1 - b) << 5) | ((1 - r2) << 4) | map);
        buf[p++] = (uint8_t)((TS_X86E_VEXW(e) << 7) | ((15 ^ v4) << 3) | 4 | TS_X86E_PP(e));
        buf[p++] = (uint8_t)((ll << 5) | (TS_X86E_EVEXB(e) << 4) | ((1 - (vvvv >> 4)) << 3));
    }} else if (TS_X86E_VEX(e)) {{
        if (x == 0 && b == 0 && TS_X86E_VEXW(e) == 0 && map == 1) {{
            buf[p++] = 0xC5;
            buf[p++] = (uint8_t)(((1 - r) << 7) | ((15 ^ v4) << 3) | (TS_X86E_VEXL(e) << 2) | TS_X86E_PP(e));
        }} else {{
            buf[p++] = 0xC4;
            buf[p++] = (uint8_t)(((1 - r) << 7) | ((1 - x) << 6) | ((1 - b) << 5) | map);
            buf[p++] = (uint8_t)((TS_X86E_VEXW(e) << 7) | ((15 ^ v4) << 3) | (TS_X86E_VEXL(e) << 2) | TS_X86E_PP(e));
        }}
    }} else {{
        if (TS_X86E_P66(e)) buf[p++] = 0x66;
        if (TS_X86E_REP(e) == 1) buf[p++] = 0xF3;
        else if (TS_X86E_REP(e) == 2) buf[p++] = 0xF2;
        if (TS_X86E_REXW(e) || r || x || b || bytereg) {{
            buf[p++] = (uint8_t)(0x40 | (TS_X86E_REXW(e) << 3) | (r << 2) | (x << 1) | b);
        }}
        if (map != 0) {{
            buf[p++] = 0x0F;
            if (map == 2) buf[p++] = 0x38;
            else if (map == 3) buf[p++] = 0x3A;
        }}
    }}
    return p;
}}

static inline int ts_x86_emit_reg(uint8_t *buf, uint64_t e,
                                  int reg, int rm, int vvvv, uint64_t imm)
{{
    int evex = TS_X86E_EVEX(e);
    int rbit = (TS_X86E_MODRM(e) == 9) ? ((reg >> 3) & 1) : 0;
    int r2   = (evex && TS_X86E_MODRM(e) == 9) ? ((reg >> 4) & 1) : 0;
    int rmp  = TS_X86E_PLUSR(e) || (TS_X86E_MODRM(e) != 0 && TS_X86E_EXTRA(e) < 256);
    int xbit = (evex && rmp) ? ((rm >> 4) & 1) : 0;
    int bbit = rmp ? ((rm >> 3) & 1) : 0;
    int p = ts_x86_emit_head(buf, e, rbit, xbit, bbit, r2,
                             (TS_X86E_VEX(e) || evex) ? vvvv : 0, 0);
    int i;
    if (TS_X86E_PLUSR(e)) {{
        buf[p++] = (uint8_t)(TS_X86E_OPC(e) | (rm & 7));
    }} else {{
        buf[p++] = TS_X86E_OPC(e);
    }}
    if (TS_X86E_EXTRA(e) >= 256) {{
        buf[p++] = (uint8_t)(TS_X86E_EXTRA(e) - 256);
    }} else if (TS_X86E_MODRM(e) != 0) {{
        int r = (TS_X86E_MODRM(e) == 9) ? (reg & 7) : (TS_X86E_MODRM(e) - 1);
        buf[p++] = (uint8_t)(0xC0 | (r << 3) | (rm & 7));
    }}
    for (i = 0; i < TS_X86E_IMM(e); i++)  buf[p++] = (uint8_t)((imm >> (8 * i)) & 0xFFU);
    for (i = 0; i < TS_X86E_IMM2(e); i++) buf[p++] = (uint8_t)((imm >> (32 + 8 * i)) & 0xFFU);
    return p;
}}

/* Emits [base + disp32] (mod=10, base=0 -> [rax + disp32]) */
static inline int ts_x86_emit_mem_disp32(uint8_t *buf, uint64_t e,
                                         int reg, int base, int vvvv,
                                         uint32_t disp32, uint64_t imm)
{{
    int evex = TS_X86E_EVEX(e);
    int rbit = (TS_X86E_MODRM(e) == 9) ? ((reg >> 3) & 1) : 0;
    int r2   = (evex && TS_X86E_MODRM(e) == 9) ? ((reg >> 4) & 1) : 0;
    int bbit = (base >> 3) & 1;
    int p = ts_x86_emit_head(buf, e, rbit, 0, bbit, r2,
                             (TS_X86E_VEX(e) || evex) ? vvvv : 0, 0);
    int r = (TS_X86E_MODRM(e) == 9) ? (reg & 7) : (TS_X86E_MODRM(e) - 1);
    int i;
    buf[p++] = TS_X86E_OPC(e);
    buf[p++] = (uint8_t)(0x80 | (r << 3) | (base & 7));
    if ((base & 7) == 4) buf[p++] = 0x24; /* SIB for rsp/r12 */
    buf[p++] = (uint8_t)(disp32 & 0xFFU);
    buf[p++] = (uint8_t)((disp32 >> 8) & 0xFFU);
    buf[p++] = (uint8_t)((disp32 >> 16) & 0xFFU);
    buf[p++] = (uint8_t)((disp32 >> 24) & 0xFFU);
    for (i = 0; i < TS_X86E_IMM(e); i++)  buf[p++] = (uint8_t)((imm >> (8 * i)) & 0xFFU);
    for (i = 0; i < TS_X86E_IMM2(e); i++) buf[p++] = (uint8_t)((imm >> (32 + 8 * i)) & 0xFFU);
    return p;
}}

#define TS_X86_FORM_COUNT {len(forms)}

static const ts_x86_form_t ts_x86_forms[TS_X86_FORM_COUNT] = {{
"""
        )
        for name, enc, opc, asm, page, cpuid in forms:
            out.write(
                f'    {{ 0x{enc:015x}ULL, "{c_escape(name)}", "{c_escape(opc)}", '
                f'"{c_escape(asm)}", "{c_escape(page)}", "{c_escape(cpuid)}" }},\n'
            )
        out.write("};\n\n#endif /* TAILSLAYER_TS_X86_ISA_H */\n")


def main():
    xspe_root = sys.argv[1] if len(sys.argv) > 1 else "../xspe"
    out_path = sys.argv[2] if len(sys.argv) > 2 else "include/tailslayer/ts_x86_isa.h"
    forms = extract_forms(xspe_root)
    write_header(forms, out_path)
    print(f"Generated {out_path} with {len(forms)} x86-64 forms (0 mismatches).")


if __name__ == "__main__":
    main()
