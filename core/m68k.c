/* DeskHLE - 68000 interpreter for Macintosh programs.
 *
 * Only user-mode code is needed: a Mac application is ordinary 68000 code.
 * The flags live in the status register with the standard bits:
 * T 0x8000, S 0x2000, X 0x10, N 0x08, Z 0x04, V 0x02, C 0x01.
 */
#include "macint.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define SR_X 0x10
#define SR_N 0x08
#define SR_Z 0x04
#define SR_V 0x02
#define SR_C 0x01

enum { SZ_B = 0, SZ_W = 1, SZ_L = 2 };

static uint32_t mask_of(int size) {
    if (size == SZ_B) return 0xFF;
    if (size == SZ_W) return 0xFFFF;
    return 0xFFFFFFFFu;
}

static uint32_t sign_bit(int size) {
    if (size == SZ_B) return 0x80;
    if (size == SZ_W) return 0x8000;
    return 0x80000000u;
}

/* ------------------------------------------------------------- memory */

static uint32_t addr24(uint32_t a) { return a & 0xFFFFFF; }

static uint8_t rd8(Mac *m, uint32_t a) { return m->mem[addr24(a)]; }
static void wr8(Mac *m, uint32_t a, uint32_t v) {
    a = addr24(a);
    if (getenv("MAC_TRACE") && m->a5 && a >= m->a5 + 32 && a < m->a5 + 32 + 0x1000) {
        static int warnedw;
        if (!warnedw) { warnedw = 1; fprintf(stderr, "mac: write %06X=%02X at pc=%06X\n", a, v & 0xFF, m->pc); }
    }
    m->mem[a] = (uint8_t)v;
}

static uint16_t rd16(Mac *m, uint32_t a) {
    a = addr24(a);
    return (uint16_t)((m->mem[a] << 8) | m->mem[a + 1]);
}

static void wr16(Mac *m, uint32_t a, uint32_t v) {
    a = addr24(a);
    if (getenv("MAC_TRACE") && a >= 0x400 && a < 0xC00) {
        static int warnedt;
        if (!warnedt) { warnedt = 1; fprintf(stderr, "mac: trap table write %06X=%04X at pc=%06X\n", a, v & 0xFFFF, m->pc); }
    }
    if (getenv("MAC_TRACE") && m->a5 && a >= m->a5 + 32 && a < m->a5 + 32 + 0x1000) {
        static int warnedw;
        if (!warnedw) { warnedw = 1; fprintf(stderr, "mac: write16 %06X=%04X at pc=%06X\n", a, v & 0xFFFF, m->pc); }
    }
    m->mem[a] = (uint8_t)(v >> 8);
    m->mem[a + 1] = (uint8_t)v;
}

static uint32_t rd32(Mac *m, uint32_t a) {
    return ((uint32_t)rd16(m, a) << 16) | rd16(m, a + 2);
}

static void wr32(Mac *m, uint32_t a, uint32_t v) {
    wr16(m, a, v >> 16);
    wr16(m, a + 2, v & 0xFFFF);
}

static uint16_t fetch16(Mac *m) {
    uint16_t v = rd16(m, m->pc);
    m->pc = addr24(m->pc + 2);
    return v;
}

static uint32_t fetch32(Mac *m) {
    uint32_t v = ((uint32_t)fetch16(m) << 16);
    return v | fetch16(m);
}

/* ------------------------------------------------------------- flags */

static void set_nz(Mac *m, uint32_t v, int size) {
    m->sr &= ~(SR_N | SR_Z);
    if (v & sign_bit(size)) m->sr |= SR_N;
    if ((v & mask_of(size)) == 0) m->sr |= SR_Z;
}

static int cond_true(Mac *m, int cond) {
    int n = (m->sr & SR_N) != 0, z = (m->sr & SR_Z) != 0;
    int v = (m->sr & SR_V) != 0, c = (m->sr & SR_C) != 0;
    switch (cond) {
    case 0: return 1;               /* T  */
    case 1: return 0;               /* F  */
    case 2: return !c && !z;        /* HI */
    case 3: return c || z;          /* LS */
    case 4: return !c;              /* CC */
    case 5: return c;               /* CS */
    case 6: return !z;              /* NE */
    case 7: return z;               /* EQ */
    case 8: return !v;              /* VC */
    case 9: return v;               /* VS */
    case 10: return !n;             /* PL */
    case 11: return n;              /* MI */
    case 12: return n == v;         /* GE */
    case 13: return n != v;         /* LT */
    case 14: return !z && (n == v); /* GT */
    default: return z || (n != v);  /* LE */
    }
}

/* ------------------------------------------------- effective addresses */

static int step_size(int size, int reg) {
    if (size == SZ_L) return 4;
    if (size == SZ_W) return 2;
    return reg == 7 ? 2 : 1;        /* a byte on the stack keeps it even */
}

static uint32_t index_addr(Mac *m, uint16_t ext, uint32_t base) {
    int ireg = (ext >> 12) & 7;
    int is_a = (ext >> 15) & 1;
    int is_long = (ext >> 11) & 1;
    int32_t disp = (int8_t)(ext & 0xFF);
    uint32_t idx = is_a ? m->a[ireg] : m->d[ireg];
    if (!is_long) idx = (uint32_t)(int32_t)(int16_t)(idx & 0xFFFF);
    return addr24(base + (uint32_t)disp + idx);
}

/* Returns the address an operand uses, applying the increment or decrement. */
static uint32_t ea_get(Mac *m, int mode, int reg, int size) {
    uint32_t base;
    switch (mode) {
    case 0: return 0;               /* handled by ea_read/ea_write */
    case 1: return m->a[reg];
    case 2: return addr24(m->a[reg]);
    case 3:
        base = addr24(m->a[reg]);
        m->a[reg] = addr24(m->a[reg] + (uint32_t)step_size(size, reg));
        return base;
    case 4:
        m->a[reg] = addr24(m->a[reg] - (uint32_t)step_size(size, reg));
        return addr24(m->a[reg]);
    case 5:
        base = m->a[reg] + (uint32_t)(int32_t)(int16_t)fetch16(m);
        return addr24(base);
    case 6:
        base = m->pc;
        {
            uint16_t ext = fetch16(m);
            if (reg == 2 || reg == 3) return index_addr(m, ext, base);
            return index_addr(m, ext, m->a[reg]);
        }
    default:
        switch (reg) {
        case 0: return addr24((uint32_t)(int32_t)(int16_t)fetch16(m));
        case 1: return addr24(fetch32(m));
        case 2: base = m->pc; return addr24(base + (uint32_t)(int32_t)(int16_t)fetch16(m));
        case 3: {
            uint32_t b = m->pc;
            uint16_t ext = fetch16(m);
            return index_addr(m, ext, b);
        }
        default: return 0;          /* immediate: ea_read reads it */
        }
    }
}

/* The value of an operand, immediate included. */
static uint32_t ea_read(Mac *m, int mode, int reg, int size) {
    uint32_t a;
    if (mode == 0) return m->d[reg] & mask_of(size);
    if (mode == 7 && reg == 4) {
        if (size == SZ_L) return fetch32(m);
        {
            uint16_t w = fetch16(m);
            return size == SZ_B ? (w & 0xFF) : w;
        }
    }
    a = ea_get(m, mode, reg, size);
    if (mode == 1) return m->a[reg];
    if (size == SZ_B) return rd8(m, a);
    if (size == SZ_W) return rd16(m, a);
    return rd32(m, a);
}

static void ea_write(Mac *m, int mode, int reg, int size, uint32_t v) {
    uint32_t a;
    if (mode == 0) {
        if (size == SZ_B) m->d[reg] = (m->d[reg] & 0xFFFFFF00u) | (v & 0xFF);
        else if (size == SZ_W) m->d[reg] = (m->d[reg] & 0xFFFF0000u) | (v & 0xFFFF);
        else m->d[reg] = v;
        return;
    }
    if (mode == 1) {                /* MOVEA: a word sign-extends */
        m->a[reg] = size == SZ_W ? (uint32_t)(int32_t)(int16_t)v : v;
        return;
    }
    a = ea_get(m, mode, reg, size);
    if (size == SZ_B) wr8(m, a, v);
    else if (size == SZ_W) wr16(m, a, v);
    else wr32(m, a, v);
}

/* An operand that is read and then written must decode its addressing mode
 * only once: the extension words and the register changes belong to one
 * access. */
typedef struct {
    int kind;           /* 0 = data register, 1 = address register, 2 = memory */
    int reg;
    uint32_t addr;
} EaRef;

static EaRef ea_ref(Mac *m, int mode, int reg, int size) {
    EaRef e;
    e.kind = mode == 0 ? 0 : mode == 1 ? 1 : 2;
    e.reg = reg;
    e.addr = e.kind == 2 ? ea_get(m, mode, reg, size) : 0;
    return e;
}

static uint32_t ea_ref_ld(Mac *m, EaRef e, int size) {
    if (e.kind == 0) return m->d[e.reg] & mask_of(size);
    if (e.kind == 1) return m->a[e.reg];
    if (size == SZ_B) return rd8(m, e.addr);
    if (size == SZ_W) return rd16(m, e.addr);
    return rd32(m, e.addr);
}

static void ea_ref_st(Mac *m, EaRef e, int size, uint32_t v) {
    if (e.kind == 0) {
        if (size == SZ_B) m->d[e.reg] = (m->d[e.reg] & 0xFFFFFF00u) | (v & 0xFF);
        else if (size == SZ_W) m->d[e.reg] = (m->d[e.reg] & 0xFFFF0000u) | (v & 0xFFFF);
        else m->d[e.reg] = v;
        return;
    }
    if (e.kind == 1) {
        m->a[e.reg] = size == SZ_W ? (uint32_t)(int32_t)(int16_t)v : v;
        return;
    }
    if (size == SZ_B) wr8(m, e.addr, v);
    else if (size == SZ_W) wr16(m, e.addr, v);
    else wr32(m, e.addr, v);
}

static void push32(Mac *m, uint32_t v) {
    m->a[7] = addr24(m->a[7] - 4);
    wr32(m, m->a[7], v);
}

static uint32_t pop32(Mac *m) {
    uint32_t v = rd32(m, m->a[7]);
    m->a[7] = addr24(m->a[7] + 4);
    return v;
}

/* ---------------------------------------------------------- arithmetic */

static uint32_t do_add(Mac *m, uint32_t a, uint32_t b, int size, int carry) {
    uint32_t mask = mask_of(size);
    uint64_t ua = a & mask, ub = b & mask, ur = ua + ub + (uint32_t)carry;
    uint32_t r = (uint32_t)ur & mask;
    m->sr &= ~(SR_X | SR_C | SR_V);
    if (ur > mask) m->sr |= SR_C | SR_X;
    if (((ua ^ ur) & (ub ^ ur) & sign_bit(size)) != 0) m->sr |= SR_V;
    set_nz(m, r, size);
    return r;
}

static uint32_t do_sub(Mac *m, uint32_t a, uint32_t b, int size, int borrow) {
    uint32_t mask = mask_of(size);
    uint64_t ua = a & mask, ub = b & mask;
    uint32_t r = (uint32_t)((ua - ub - (uint32_t)borrow) & mask);
    m->sr &= ~(SR_X | SR_C | SR_V);
    if (ub + (uint32_t)borrow > ua) m->sr |= SR_C | SR_X;
    if (((ua ^ ub) & (ua ^ (uint64_t)r) & sign_bit(size)) != 0) m->sr |= SR_V;
    set_nz(m, r, size);
    return r;
}

static uint32_t do_logic(Mac *m, uint32_t v, int size) {
    v &= mask_of(size);
    m->sr &= ~(SR_V | SR_C);
    set_nz(m, v, size);
    return v;
}

/* -------------------------------------------------------------- shifts */

/* kind: 0 ASL, 1 ASR, 2 LSL, 3 LSR, 4 ROXL, 5 ROXR, 6 ROL, 7 ROR */
static uint32_t do_shift(Mac *m, uint32_t v, int size, int kind, int count, int reg_shift) {
    uint32_t mask = mask_of(size);
    uint32_t out = v & mask;
    int i;

    (void)reg_shift;
    if (count <= 0) {
        set_nz(m, out, size);
        return out;
    }
    m->sr &= ~(SR_V | SR_C | SR_X);

    if (kind <= 1) {                /* arithmetic */
        for (i = 0; i < count; i++) {
            int before = (out & sign_bit(size)) != 0;
            if (kind == 0) {
                m->sr &= ~(SR_C | SR_X);
                if (before) m->sr |= SR_C | SR_X;
                out = (out << 1) & mask;
                if (((out & sign_bit(size)) != 0) != before) m->sr |= SR_V;
            } else {
                m->sr &= ~(SR_C | SR_X);
                if (out & 1) m->sr |= SR_C | SR_X;
                out >>= 1;
                if (before) out |= sign_bit(size);
            }
        }
    } else if (kind <= 3) {         /* logical */
        for (i = 0; i < count; i++) {
            m->sr &= ~(SR_C | SR_X);
            if (kind == 2) {
                if (out & sign_bit(size)) m->sr |= SR_C | SR_X;
                out = (out << 1) & mask;
            } else {
                if (out & 1) m->sr |= SR_C | SR_X;
                out >>= 1;
            }
        }
    } else if (kind <= 5) {         /* through the extend bit */
        for (i = 0; i < count; i++) {
            int x = (m->sr & SR_X) != 0;
            m->sr &= ~(SR_C | SR_X);
            if (kind == 4) {
                if (out & sign_bit(size)) m->sr |= SR_C | SR_X;
                out = ((out << 1) & mask) | (x ? 1u : 0u);
            } else {
                if (out & 1) m->sr |= SR_C | SR_X;
                out = (out >> 1) | (x ? sign_bit(size) : 0u);
            }
        }
    } else {                        /* circular */
        for (i = 0; i < count; i++) {
            m->sr &= ~SR_C;
            if (kind == 6) {
                if (out & sign_bit(size)) m->sr |= SR_C;
                out = ((out << 1) & mask) | ((m->sr & SR_C) ? 1u : 0u);
            } else {
                if (out & 1) m->sr |= SR_C;
                out = (out >> 1) | ((m->sr & SR_C) ? sign_bit(size) : 0u);
            }
        }
    }
    set_nz(m, out, size);
    return out;
}

static int shift_kind(int type, int left) {
    if (type == 0) return left ? 0 : 1;
    if (type == 1) return left ? 2 : 3;
    if (type == 2) return left ? 4 : 5;
    return left ? 6 : 7;
}

static int shift_count(Mac *m, int encoded, int from_reg) {
    if (!from_reg) return encoded == 0 ? 8 : encoded;
    return (int)(m->d[encoded] & 63);
}

/* --------------------------------------------------------------- MOVEM */

static void movem_to_mem(Mac *m, int mode, int reg, int size, uint16_t mask) {
    int i, step = size == SZ_L ? 4 : 2;
    uint32_t a;
    if (mode == 4) {                /* predecrement stores A7 down to D0 */
        a = addr24(m->a[reg]);
        for (i = 0; i < 16; i++) {
            uint32_t v;
            int r = 15 - i;         /* the mask is reversed: bit 0 = A7, bit 15 = D0 */
            if (!(mask & (1u << i))) continue;
            a = addr24(a - (uint32_t)step);
            v = r < 8 ? m->d[r] : m->a[r - 8];
            if (size == SZ_L) wr32(m, a, v);
            else wr16(m, a, v & 0xFFFF);
        }
        m->a[reg] = a;
        return;
    }
    a = ea_get(m, mode, reg, SZ_W);
    for (i = 0; i < 16; i++) {
        uint32_t v;
        if (!(mask & (1u << i))) continue;
        v = i < 8 ? m->d[i] : m->a[i - 8];
        if (size == SZ_L) wr32(m, a, v);
        else wr16(m, a, v & 0xFFFF);
        a = addr24(a + (uint32_t)step);
    }
}

static void movem_from_mem(Mac *m, int mode, int reg, int size, uint16_t mask) {
    int i, step = size == SZ_L ? 4 : 2;
    uint32_t a = ea_get(m, mode, reg, SZ_W);
    for (i = 0; i < 16; i++) {
        if (!(mask & (1u << i))) continue;
        if (size == SZ_L) {
            uint32_t v = rd32(m, a);
            if (i < 8) m->d[i] = v; else m->a[i - 8] = v;
        } else {
            uint16_t v = rd16(m, a);
            if (i < 8) m->d[i] = (m->d[i] & 0xFFFF0000u) | v;
            else m->a[i - 8] = (uint32_t)(int32_t)(int16_t)v;
        }
        a = addr24(a + (uint32_t)step);
    }
    if (mode == 3) m->a[reg] = a;
}

/* ------------------------------------------------------------ the step */

static int trace_left = -1;

void m68k_trace(int n) { trace_left = n; }

static uint32_t recent_pc[128];
static int recent_n;

void m68k_dump_recent(void) {
    int i;
    fprintf(stderr, "mac: last pcs:");
    for (i = 0; i < 128 && i < recent_n; i++)
        fprintf(stderr, " %06X", recent_pc[(recent_n - 1 - i) & 127]);
    fprintf(stderr, "\n");
}

int m68k_step(Mac *m) {
    uint16_t op;
    int top, size, mode, reg;

    if (trace_left < 0) trace_left = getenv("MAC_TRACE") ? 300 : 0;
    if (trace_left > 0) {
        trace_left--;
        fprintf(stderr, "%06X %04X sp=%06X\n", m->pc, rd16(m, m->pc), m->a[7]);
    }
    {
        static uint32_t last_sp;
        static int have_sp;
        int32_t d = (int32_t)(m->a[7] - last_sp);
        if (have_sp && getenv("MAC_TRACE") && (d < -0x1000 || d > 0x1000)) {
            static int warnedsp;
            if (!warnedsp) {
                warnedsp = 1;
                fprintf(stderr, "mac: sp jumped %d at pc=%06X sp=%06X\n", d, m->pc, m->a[7]);
                if (m->a5) {
                    int k;
                    fprintf(stderr, "mac: jt:");
                    for (k = 0; k < 32; k++) fprintf(stderr, " %02X", m->mem[(m->a5 + 32 + (uint32_t)k) & 0xFFFFFF]);
                    fprintf(stderr, "\n");
                }
                m68k_dump_recent();
            }
        }
        if (getenv("MAC_TRACE") && m->a[6] > 0x1000000) {
            static int warneda6;
            if (!warneda6) {
                warneda6 = 1;
                fprintf(stderr, "mac: bad a6=%08X at pc=%06X sp=%06X\n", m->a[6], m->pc, m->a[7]);
                m68k_dump_recent();
            }
        }
        last_sp = m->a[7];
        have_sp = 1;
    }
    recent_pc[recent_n & 127] = m->pc;
    recent_n++;
    if (getenv("MAC_TRACE") && m->a5 && m->pc < 0x60000u) {
        static int warnedst;
        if (!warnedst) {
            warnedst = 1;
            fprintf(stderr, "mac: entered stack at %06X sp=%06X\n", m->pc, m->a[7]);
            m68k_dump_recent();
        }
    }
    if (getenv("MAC_TRACE") && m->a5 && m->pc >= 0x60000u && m->pc < m->a5) {
        static int warnedgl;
        if (!warnedgl) {
            warnedgl = 1;
            fprintf(stderr, "mac: entered globals at %06X sp=%06X\n", m->pc, m->a[7]);
            m68k_dump_recent();
        }
    }
    if (getenv("MAC_TRACE") && m->a5 && m->pc >= m->a5 + 32 && m->pc < m->a5 + 32 + 0x1000 &&
        ((m->pc - (m->a5 + 32)) % 8) != 2) {
        static int warnedjt;
        if (!warnedjt) {
            warnedjt = 1;
            fprintf(stderr, "mac: entered jump table at %06X sp=%06X\n", m->pc, m->a[7]);
            m68k_dump_recent();
        }
    }
    if (m->a[5] >= 0xF00000u && getenv("MAC_TRACE")) {
        static int warned5;
        if (!warned5) {
            warned5 = 1;
            fprintf(stderr, "mac: a5 became %06X at pc=%06X sp=%06X\n", m->a[5], m->pc, m->a[7]);
            m68k_dump_recent();
        }
    }
    if (m->pc >= 0xF00000u && getenv("MAC_TRACE")) {
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "mac: pc ran to %06X sp=%06X\n", m->pc, m->a[7]);
            m68k_dump_recent();
        }
    }
    if (m->pc > MAC_MEM_SIZE - 2) {
        m->stopped = 1;
        return 0;
    }
    op = fetch16(m);
    top = (op >> 12) & 0xF;

    switch (top) {
    case 0x0: {                     /* immediate and static bit operations */
        int sub = (op >> 9) & 7;
        size = (op >> 6) & 3;
        mode = (op >> 3) & 7;
        reg = op & 7;

        if (sub == 4) {             /* BTST, BCHG, BCLR, BSET */
            int which = (op >> 6) & 3;
            uint32_t bit = (op & 0x0100) ? (m->d[(op >> 9) & 7] & 31) : (fetch16(m) & 31);
            int sz = (op & 0x40) ? SZ_L : SZ_B;
            EaRef e = ea_ref(m, mode, reg, sz);
            uint32_t v = ea_ref_ld(m, e, sz);
            uint32_t bitmask = (uint32_t)1 << (bit & (sz == SZ_L ? 31 : 7));
            if ((v & bitmask) == 0) m->sr |= SR_Z; else m->sr &= ~SR_Z;
            if (which == 1) v ^= bitmask;
            else if (which == 2) v &= ~bitmask;
            else if (which == 3) v |= bitmask;
            if (which != 0) ea_ref_st(m, e, sz, v);
            return 1;
        }
        if (sub == 6) {             /* CMPI */
            uint32_t imm = ea_read(m, 7, 4, size == 3 ? SZ_W : size);
            uint32_t v = ea_read(m, mode, reg, size == 3 ? SZ_W : size);
            do_sub(m, v, imm, size == 3 ? SZ_W : size, 0);
            return 1;
        }
        if (sub == 0 || sub == 1 || sub == 2 || sub == 3 || sub == 5) {
            int sz = size == 3 ? SZ_W : size;
            uint32_t imm = ea_read(m, 7, 4, sz);
            EaRef e = ea_ref(m, mode, reg, sz);
            uint32_t v = ea_ref_ld(m, e, sz);
            if (sub == 0) v = do_logic(m, v | imm, sz);
            else if (sub == 1) v = do_logic(m, v & imm, sz);
            else if (sub == 2) v = do_sub(m, v, imm, sz, 0);
            else if (sub == 3) v = do_add(m, v, imm, sz, 0);
            else v = do_logic(m, v ^ imm, sz);
            ea_ref_st(m, e, sz, v);
        }
        return 1;
    }

    case 0x1: case 0x2: case 0x3: {     /* MOVE */
        size = (op >> 12) == 1 ? SZ_B : (op >> 12) == 3 ? SZ_W : SZ_L;
        mode = (op >> 3) & 7;
        reg = op & 7;
        {
            int dmode = (op >> 6) & 7, dreg = (op >> 9) & 7;
            uint32_t v = ea_read(m, mode, reg, size);
            if (size != SZ_B && dmode == 1) {
                m->a[dreg] = size == SZ_W ? (uint32_t)(int32_t)(int16_t)v : v;
            } else {
                ea_write(m, dmode, dreg, size, v);
            }
            m->sr &= ~(SR_V | SR_C);
            set_nz(m, v, size);
        }
        return 1;
    }

    case 0x4: {
        if ((op & 0xFFC0) == 0x40C0) {      /* MOVE from SR */
            ea_write(m, (op >> 3) & 7, op & 7, SZ_W, m->sr);
            return 1;
        }
        if ((op & 0xFFC0) == 0x44C0 || (op & 0xFFC0) == 0x46C0) {
            return 1;                       /* MOVE to CCR/SR: ignored */
        }
        if ((op & 0xFFF8) == 0x4840) {      /* SWAP Dn */
            int r = op & 7;
            m->d[r] = (m->d[r] >> 16) | (m->d[r] << 16);
            do_logic(m, m->d[r], SZ_L);
            return 1;
        }
        if ((op & 0xFFF8) == 0x4880) {      /* EXT.W Dn */
            int r = op & 7;
            m->d[r] = (m->d[r] & 0xFFFF0000u) | (uint32_t)(int32_t)(int8_t)(m->d[r] & 0xFF);
            m->sr &= ~(SR_V | SR_C);
            set_nz(m, m->d[r], SZ_W);
            return 1;
        }
        if ((op & 0xFFF8) == 0x48C0) {      /* EXT.L Dn */
            int r = op & 7;
            m->d[r] = (uint32_t)(int32_t)(int16_t)(m->d[r] & 0xFFFF);
            do_logic(m, m->d[r], SZ_L);
            return 1;
        }
        if ((op & 0xFB80) == 0x4880 && !(op & 0x0400)) {   /* MOVEM regs -> <ea> */
            int sz = (op & 0x40) ? SZ_L : SZ_W;
            movem_to_mem(m, (op >> 3) & 7, op & 7, sz, fetch16(m));
            return 1;
        }
        if ((op & 0xFB80) == 0x4880) {   /* MOVEM <ea> -> regs */
            int sz = (op & 0x40) ? SZ_L : SZ_W;
            uint16_t mask = fetch16(m);
            movem_from_mem(m, (op >> 3) & 7, op & 7, sz, mask);
            return 1;
        }
        if ((op & 0xFFC0) == 0x4840) {      /* PEA <ea> */
            push32(m, ea_get(m, (op >> 3) & 7, op & 7, SZ_L));
            return 1;
        }
        if ((op & 0xF1C0) == 0x41C0) {      /* LEA <ea>,An */
            m->a[(op >> 9) & 7] = ea_get(m, (op >> 3) & 7, op & 7, SZ_L);
            return 1;
        }
        if ((op & 0xF100) == 0x4100) {      /* CHK */
            int32_t bound = (int32_t)(int16_t)ea_read(m, (op >> 3) & 7, op & 7, SZ_W);
            int32_t v = (int16_t)m->d[(op >> 9) & 7];
            if (v > bound) m->sr |= SR_N; else m->sr &= ~SR_N;
            return 1;
        }
        if ((op & 0xFF00) == 0x4000 || (op & 0xFF00) == 0x4200 ||
            (op & 0xFF00) == 0x4400 || (op & 0xFF00) == 0x4600 ||
            (op & 0xFF00) == 0x4A00) {
            int kind = (op >> 9) & 7;       /* 0 NEGX 1 CLR 2 NEG 3 NOT 5 TST */
            int sz = (op >> 6) & 3;
            EaRef e;
            uint32_t v;
            if (sz == 3) sz = SZ_W;
            mode = (op >> 3) & 7;
            reg = op & 7;
            e = ea_ref(m, mode, reg, sz);
            v = ea_ref_ld(m, e, sz);
            switch (kind) {
            case 1: v = do_logic(m, 0, sz); break;
            case 2: v = do_sub(m, 0, v, sz, 0); break;
            case 3: v = do_logic(m, ~v, sz); break;
            case 5: do_logic(m, v, sz); break;          /* TST writes nothing */
            default: v = do_sub(m, v, 0, sz, (m->sr & SR_X) ? 1 : 0); break;
            }
            if (kind != 5) ea_ref_st(m, e, sz, v);
            return 1;
        }
        switch (op) {
        case 0x4E71: return 1;              /* NOP */
        case 0x4E70: return 1;              /* RESET */
        case 0x4E72: m->stopped = 1; return 0;   /* STOP */
        case 0x4E73:                        /* RTE */
            m->sr = (uint16_t)(pop32(m) & 0xFFFF);
            m->pc = pop32(m);
            return 1;
        case 0x4E75:                        /* RTS */
            m->pc = pop32(m);
            if (getenv("MAC_TRACE") && (m->pc < 0x100000 || m->pc >= 0x1100000)) {
                static int warnedr;
                if (!warnedr) {
                    warnedr = 1;
                    fprintf(stderr, "mac: bad RTS to %06X sp=%06X a6=%06X\n", m->pc, m->a[7], m->a[6]);
                    m68k_dump_recent();
                }
            }
            return 1;
        case 0x4E76: return 1;              /* TRAPV */
        case 0x4E77:                        /* RTR */
            m->sr = (uint16_t)((m->sr & 0xFF00) | (rd16(m, m->a[7]) & 0x1F));
            m->a[7] = addr24(m->a[7] + 2);
            m->pc = pop32(m);
            return 1;
        default: break;
        }
        if ((op & 0xFFF8) == 0x4E50) {      /* LINK An,#disp */
            int r = op & 7;
            int16_t disp = (int16_t)fetch16(m);
            if (getenv("MAC_TRACE") && m->pc == 0x10A2BE)
                fprintf(stderr, "mac: startup entry sp=%06X a6=%06X a5=%06X\n", m->a[7], m->a[6], m->a[5]);
            push32(m, m->a[r]);
            m->a[r] = m->a[7];
            m->a[7] = addr24(m->a[7] + (uint32_t)(int32_t)disp);
            return 1;
        }
        if ((op & 0xFFF8) == 0x4E58) {      /* UNLK An */
            int r = op & 7;
            m->a[7] = m->a[r];
            m->a[r] = pop32(m);
            return 1;
        }
        if ((op & 0xFFF0) == 0x4E40) return 1;      /* TRAP #n */
        if ((op & 0xFFC0) == 0x4E80) {      /* JSR <ea> */
            uint32_t target = ea_get(m, (op >> 3) & 7, op & 7, SZ_L);
            push32(m, m->pc);
            m->pc = target;
            return 1;
        }
        if ((op & 0xFFC0) == 0x4EC0) {      /* JMP <ea> */
            m->pc = ea_get(m, (op >> 3) & 7, op & 7, SZ_L);
            return 1;
        }
        return 1;
    }

    case 0x5: {
        if ((op & 0xF0F8) == 0x50C8) {      /* DBcc Dn,label */
            int cond = (op >> 8) & 0xF;
            int r = op & 7;
            int16_t disp = (int16_t)fetch16(m);
            if (!cond_true(m, cond)) {
                uint16_t v = (uint16_t)((m->d[r] & 0xFFFF) - 1);
                m->d[r] = (m->d[r] & 0xFFFF0000u) | v;
                if (v != 0xFFFF) m->pc = addr24(m->pc + (uint32_t)(int32_t)disp - 2);
            }
            return 1;
        }
        if ((op & 0xF0C0) == 0x50C0) {      /* Scc <ea> */
            int cond = (op >> 8) & 0xF;
            ea_write(m, (op >> 3) & 7, op & 7, SZ_B, cond_true(m, cond) ? 0xFF : 0);
            return 1;
        }
        {
            int data = (op >> 9) & 7;
            int sz = (op >> 6) & 3;
            EaRef e;
            uint32_t v;
            if (data == 0) data = 8;
            if (sz == 3) sz = SZ_W;
            mode = (op >> 3) & 7;
            reg = op & 7;
            /* ADDQ/SUBQ to an address register works on all 32 bits and
             * leaves the flags alone. */
            if (mode == 1) sz = SZ_L;
            e = ea_ref(m, mode, reg, sz);
            v = ea_ref_ld(m, e, sz);
            v = (op & 0x0100) ? do_sub(m, v, (uint32_t)data, sz, 0)
                              : do_add(m, v, (uint32_t)data, sz, 0);
            ea_ref_st(m, e, sz, v);
            return 1;
        }
    }

    case 0x6: {
        int cond = (op >> 8) & 0xF;
        int32_t base = (int32_t)m->pc;      /* the byte after the opcode */
        int32_t disp = (int8_t)(op & 0xFF);
        int32_t target;
        if (disp == 0) target = base + (int32_t)(int16_t)fetch16(m);
        else target = base + disp;
        if (cond == 1) {                    /* BSR */
            push32(m, m->pc);
            m->pc = addr24((uint32_t)target);
            return 1;
        }
        if (cond == 0 || cond_true(m, cond)) m->pc = addr24((uint32_t)target);
        return 1;
    }

    case 0x7: {
        if (op & 0x0100) return 1;
        m->d[(op >> 9) & 7] = (uint32_t)(int32_t)(int8_t)(op & 0xFF);
        do_logic(m, m->d[(op >> 9) & 7], SZ_L);
        return 1;
    }

    case 0x8: case 0x9: case 0xB: case 0xC: case 0xD: {
        int kind = top;
        int opmode = (op >> 6) & 7;
        int dreg = (op >> 9) & 7;
        mode = (op >> 3) & 7;
        reg = op & 7;
        size = opmode & 3;

        if (opmode == 3 || opmode == 7) {
            if (kind == 0x8 && opmode == 3) {           /* DIVU */
                uint32_t d = ea_read(m, mode, reg, SZ_W);
                uint32_t q, r;
                if (d == 0) { m->sr |= SR_V; return 1; }
                q = (m->d[dreg] & 0xFFFF) / d;
                r = (m->d[dreg] & 0xFFFF) % d;
                if (q > 0xFFFF) { m->sr |= SR_V; return 1; }
                m->d[dreg] = (r << 16) | q;
                do_logic(m, q, SZ_W);
                return 1;
            }
            if (kind == 0x8 && opmode == 7) {           /* DIVS */
                int32_t d = (int16_t)ea_read(m, mode, reg, SZ_W);
                int32_t n, q, r;
                if (d == 0) { m->sr |= SR_V; return 1; }
                n = (int16_t)(m->d[dreg] & 0xFFFF);
                q = n / d;
                r = n % d;
                if (q > 32767 || q < -32768) { m->sr |= SR_V; return 1; }
                m->d[dreg] = ((uint32_t)(uint16_t)r << 16) | (uint16_t)q;
                do_logic(m, (uint32_t)q, SZ_W);
                return 1;
            }
            if (kind == 0xC && opmode == 3) {           /* MULU */
                uint32_t v = (m->d[dreg] & 0xFFFF) * ea_read(m, mode, reg, SZ_W);
                m->d[dreg] = v;
                m->sr &= ~(SR_V | SR_C);
                set_nz(m, v, SZ_L);
                return 1;
            }
            if (kind == 0xC && opmode == 7) {           /* MULS */
                int32_t v = (int32_t)(int16_t)(m->d[dreg] & 0xFFFF) *
                            (int32_t)(int16_t)ea_read(m, mode, reg, SZ_W);
                m->d[dreg] = (uint32_t)v;
                m->sr &= ~(SR_V | SR_C);
                set_nz(m, (uint32_t)v, SZ_L);
                return 1;
            }
            {                                           /* ADDA/SUBA/CMPA */
                uint32_t src = opmode == 7 ? ea_read(m, mode, reg, SZ_L)
                                           : (uint32_t)(int32_t)(int16_t)ea_read(m, mode, reg, SZ_W);
                if (kind == 0x9) m->a[dreg] = do_sub(m, m->a[dreg], src, SZ_L, 0);
                else if (kind == 0xD) m->a[dreg] = do_add(m, m->a[dreg], src, SZ_L, 0);
                else do_sub(m, m->a[dreg], src, SZ_L, 0);
            }
            return 1;
        }

        if (opmode <= 2) {              /* <ea> op Dn */
            uint32_t a = m->d[dreg] & mask_of(size);
            uint32_t b = ea_read(m, mode, reg, size);
            uint32_t r = a;
            switch (kind) {
            case 0x8: r = do_logic(m, a | b, size); break;
            case 0x9: r = do_sub(m, a, b, size, 0); break;
            case 0xB: do_sub(m, a, b, size, 0); break;
            case 0xC: r = do_logic(m, a & b, size); break;
            case 0xD: r = do_add(m, a, b, size, 0); break;
            default: break;
            }
            if (kind != 0xB) m->d[dreg] = (m->d[dreg] & ~mask_of(size)) | r;
            return 1;
        }

        {                               /* Dn op <ea> */
            EaRef e = ea_ref(m, mode, reg, size);
            uint32_t b = ea_ref_ld(m, e, size);
            uint32_t a = m->d[dreg] & mask_of(size);
            uint32_t r = b;
            switch (kind) {
            case 0x8: r = do_logic(m, b | a, size); break;
            case 0x9: r = do_sub(m, b, a, size, 0); break;
            case 0xB: r = (b ^ a) & mask_of(size); do_logic(m, r, size); break;
            case 0xC: r = do_logic(m, b & a, size); break;
            default: r = do_add(m, b, a, size, 0); break;
            }
            ea_ref_st(m, e, size, r);
            return 1;
        }
    }

    case 0xE: {
        int sz = (op >> 6) & 3;
        mode = (op >> 3) & 7;
        reg = op & 7;
        if (sz == 3) {                  /* memory shift by one */
            int kind = shift_kind((op >> 9) & 3, (op & 0x0100) != 0);
            EaRef e = ea_ref(m, mode, reg, SZ_W);
            uint32_t v = ea_ref_ld(m, e, SZ_W);
            ea_ref_st(m, e, SZ_W, do_shift(m, v, SZ_W, kind, 1, 0));
            return 1;
        }
        {
            int from_reg = (op & 0x20) != 0;
            int count = shift_count(m, (op >> 9) & 7, from_reg);
            int kind = shift_kind((op >> 3) & 3, (op & 0x0100) != 0);
            uint32_t v = do_shift(m, m->d[reg], sz, kind, count, from_reg);
            m->d[reg] = (m->d[reg] & ~mask_of(sz)) | v;
        }
        return 1;
    }

    default:                            /* A-line: a Mac Toolbox trap */
        if ((op & 0xF000) == 0xA000) {
            if (mac_trap(m, op)) return 0;
            return 1;
        }
        return 1;
    }
}

void m68k_reset(Mac *m) {
    memset(m->d, 0, sizeof(m->d));
    memset(m->a, 0, sizeof(m->a));
    m->sr = 0x2700;
    m->pc = 0;
    m->stopped = 0;
    m->a[7] = MAC_STACK_TOP;
}
