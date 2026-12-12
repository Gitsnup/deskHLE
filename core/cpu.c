/* DeskHLE - 16-bit x86 interpreter (8086/80186 subset used by Windows 3.x
 * applications, plus the 286 shift behaviour compilers rely on).
 *
 * Plans of this file:
 *   - memory access with 20-bit wrap and 64 KiB segment wrap
 *   - ModRM decoding with segment overrides
 *   - full integer instruction set, string ops with REP, INT/IRET, far calls
 *   - two interception points: CS==SEL_THUNK is a Windows API call,
 *     CS==SEL_CALLBACK is the return of a host->guest callback.
 */
#include "hlew_int.h"
#include <stdlib.h>
#include <math.h>

/* ------------------------------------------------------------------ memory */

static inline uint32_t lin(uint16_t seg, uint16_t off) {
    return (((uint32_t)seg << 4) + (uint32_t)off) & 0xFFFFF;
}

uint8_t mem_r8(Hlew *h, uint16_t seg, uint16_t off) { return h->ram[lin(seg, off)]; }
void mem_w8(Hlew *h, uint16_t seg, uint16_t off, uint8_t v) {
    h->ram[lin(seg, off)] = v;
}
uint16_t mem_r16(Hlew *h, uint16_t seg, uint16_t off) {
    return (uint16_t)(mem_r8(h, seg, off) | (mem_r8(h, seg, (uint16_t)(off + 1)) << 8));
}
void mem_w16(Hlew *h, uint16_t seg, uint16_t off, uint16_t v) {
    mem_w8(h, seg, off, (uint8_t)(v & 0xFF));
    mem_w8(h, seg, (uint16_t)(off + 1), (uint8_t)(v >> 8));
}
uint32_t mem_r32(Hlew *h, uint16_t seg, uint16_t off) {
    return (uint32_t)mem_r16(h, seg, off) | ((uint32_t)mem_r16(h, seg, (uint16_t)(off + 2)) << 16);
}
void mem_w32(Hlew *h, uint16_t seg, uint16_t off, uint32_t v) {
    mem_w16(h, seg, off, (uint16_t)(v & 0xFFFF));
    mem_w16(h, seg, (uint16_t)(off + 2), (uint16_t)(v >> 16));
}
uint8_t *mem_ptr(Hlew *h, uint16_t seg, uint16_t off) { return &h->ram[lin(seg, off)]; }

void mem_copyin(Hlew *h, uint16_t seg, uint16_t off, const void *src, int n) {
    const uint8_t *s = (const uint8_t *)src;
    int i;
    for (i = 0; i < n; i++) mem_w8(h, seg, (uint16_t)(off + i), s[i]);
}
void mem_copyout(Hlew *h, uint16_t seg, uint16_t off, void *dst, int n) {
    uint8_t *d = (uint8_t *)dst;
    int i;
    for (i = 0; i < n; i++) d[i] = mem_r8(h, seg, (uint16_t)(off + i));
}
char *mem_cstr(Hlew *h, uint16_t seg, uint16_t off, char *buf, int buflen) {
    int i;
    if (buflen <= 0) return buf;
    for (i = 0; i < buflen - 1; i++) {
        uint8_t c = mem_r8(h, seg, (uint16_t)(off + i));
        buf[i] = (char)c;
        if (!c) return buf;
    }
    buf[buflen - 1] = 0;
    return buf;
}

/* --------------------------------------------------------------- registers */

static inline uint8_t rd_r8(Hlew *h, int i) {
    switch (i) {
    case 0: return (uint8_t)(h->ax & 0xFF);
    case 1: return (uint8_t)(h->cx & 0xFF);
    case 2: return (uint8_t)(h->dx & 0xFF);
    case 3: return (uint8_t)(h->bx & 0xFF);
    case 4: return (uint8_t)(h->ax >> 8);
    case 5: return (uint8_t)(h->cx >> 8);
    case 6: return (uint8_t)(h->dx >> 8);
    default: return (uint8_t)(h->bx >> 8);
    }
}
static inline void wr_r8(Hlew *h, int i, uint8_t v) {
    switch (i) {
    case 0: h->ax = (uint16_t)((h->ax & 0xFF00) | v); break;
    case 1: h->cx = (uint16_t)((h->cx & 0xFF00) | v); break;
    case 2: h->dx = (uint16_t)((h->dx & 0xFF00) | v); break;
    case 3: h->bx = (uint16_t)((h->bx & 0xFF00) | v); break;
    case 4: h->ax = (uint16_t)((h->ax & 0x00FF) | (v << 8)); break;
    case 5: h->cx = (uint16_t)((h->cx & 0x00FF) | (v << 8)); break;
    case 6: h->dx = (uint16_t)((h->dx & 0x00FF) | (v << 8)); break;
    default: h->bx = (uint16_t)((h->bx & 0x00FF) | (v << 8)); break;
    }
}
static inline uint16_t rd_r16(Hlew *h, int i) {
    switch (i) {
    case 0: return h->ax;
    case 1: return h->cx;
    case 2: return h->dx;
    case 3: return h->bx;
    case 4: return h->sp;
    case 5: return h->bp;
    case 6: return h->si;
    default: return h->di;
    }
}
static inline void wr_r16(Hlew *h, int i, uint16_t v) {
    switch (i) {
    case 0: h->ax = v; break;
    case 1: h->cx = v; break;
    case 2: h->dx = v; break;
    case 3: h->bx = v; break;
    case 4: h->sp = v; break;
    case 5: h->bp = v; break;
    case 6: h->si = v; break;
    default: h->di = v; break;
    }
}

void cpu_push(Hlew *h, uint16_t v) {
    h->sp = (uint16_t)(h->sp - 2);
    mem_w16(h, h->ss, h->sp, v);
}
uint16_t cpu_pop(Hlew *h) {
    uint16_t v = mem_r16(h, h->ss, h->sp);
    h->sp = (uint16_t)(h->sp + 2);
    return v;
}

/* ------------------------------------------------------------------- fetch */

static uint8_t fetch8(Hlew *h) {
    uint8_t v = mem_r8(h, h->cs, h->ip);
    h->ip = (uint16_t)(h->ip + 1);
    return v;
}
static uint16_t fetch16(Hlew *h) {
    uint16_t v = (uint16_t)(fetch8(h) | (fetch8(h) << 8));
    return v;
}
static int8_t fetchs8(Hlew *h) { return (int8_t)fetch8(h); }

/* ------------------------------------------------------------------- flags */

/* 1 when the byte has an odd number of set bits. __builtin_parity is a GCC
 * extension that MSVC does not have. */
static inline int parity8(uint8_t v) {
    v ^= (uint8_t)(v >> 4);
    v ^= (uint8_t)(v >> 2);
    v ^= (uint8_t)(v >> 1);
    return v & 1;
}
static inline void set_szp8(Hlew *h, uint8_t r) {
    h->zf = (r == 0);
    h->sf = (r >> 7) & 1;
    h->pf = (uint8_t)(parity8(r) == 0);
}
static inline void set_szp16(Hlew *h, uint16_t r) {
    h->zf = (r == 0);
    h->sf = (r >> 15) & 1;
    h->pf = (uint8_t)(parity8((uint8_t)r) == 0);
}

/* ALU: 0 add, 1 or, 2 adc, 3 sbb, 4 and, 5 sub, 6 xor, 7 cmp */
static uint32_t alu(Hlew *h, int op, uint32_t a, uint32_t b, int bits, int *store) {
    uint32_t mask = (bits == 8) ? 0xFFu : 0xFFFFu;
    uint32_t sign = (bits == 8) ? 0x80u : 0x8000u;
    uint32_t r = 0;
    int carry = (op == 2 || op == 3) ? h->cf : 0;

    a &= mask;
    b &= mask;
    *store = 1;
    switch (op) {
    case 0:
    case 2:
        r = a + b + carry;
        h->cf = (r > mask);
        h->af = ((a ^ b ^ r) & 0x10) != 0;
        h->of = ((a ^ r) & (b ^ r) & sign) != 0;
        break;
    case 3:
    case 5:
    case 7: {
        uint32_t bb = b + carry;
        r = (a - bb) & mask;
        h->cf = (a < bb);
        h->af = ((a ^ b ^ r) & 0x10) != 0;
        h->of = ((a ^ b) & (a ^ r) & sign) != 0;
        if (op == 7) *store = 0;
        break;
    }
    case 1:
        r = a | b; h->cf = 0; h->of = 0; h->af = 0; break;
    case 4:
        r = a & b; h->cf = 0; h->of = 0; h->af = 0; break;
    default:
        r = a ^ b; h->cf = 0; h->of = 0; h->af = 0; break;
    }
    r &= mask;
    if (bits == 8) set_szp8(h, (uint8_t)r); else set_szp16(h, (uint16_t)r);
    return r;
}

static uint32_t do_shift(Hlew *h, int op, uint32_t v, int count, int bits) {
    uint32_t mask = (bits == 8) ? 0xFFu : 0xFFFFu;
    int sign = (bits == 8) ? 0x80 : 0x8000;
    int width = bits;
    uint32_t r = v & mask;
    int i;

    count &= 0x1F;
    if (count == 0) return r;
    switch (op) {
    case 0: /* rol */
        for (i = 0; i < count; i++) {
            int msb = (r >> (width - 1)) & 1;
            r = ((r << 1) | msb) & mask;
            h->cf = msb;
            h->of = ((r >> (width - 1)) & 1) ^ msb;
        }
        break;
    case 1: /* ror */
        for (i = 0; i < count; i++) {
            int lsb = r & 1;
            r = (r >> 1) | (lsb ? (uint32_t)sign : 0);
            h->cf = lsb;
            h->of = ((r >> (width - 1)) & 1) ^ ((r >> (width - 2)) & 1);
        }
        break;
    case 2: /* rcl */
        for (i = 0; i < count; i++) {
            int msb = (r >> (width - 1)) & 1;
            r = ((r << 1) | h->cf) & mask;
            h->cf = msb;
            h->of = ((r >> (width - 1)) & 1) ^ msb;
        }
        break;
    case 3: /* rcr */
        for (i = 0; i < count; i++) {
            int lsb = r & 1;
            r = (r >> 1) | (h->cf ? (uint32_t)sign : 0);
            h->cf = lsb;
            h->of = ((r >> (width - 1)) & 1) ^ ((r >> (width - 2)) & 1);
        }
        break;
    case 4: /* shl */
    case 6:
        for (i = 0; i < count; i++) {
            h->cf = (r >> (width - 1)) & 1;
            r = (r << 1) & mask;
        }
        h->of = ((r >> (width - 1)) & 1) ^ h->cf;
        set_szp8(h, (uint8_t)r);
        if (bits == 16) set_szp16(h, (uint16_t)r);
        break;
    case 5: /* shr */
        for (i = 0; i < count; i++) {
            h->cf = r & 1;
            r >>= 1;
        }
        h->of = (v & (uint32_t)sign) ? 1 : 0;
        set_szp8(h, (uint8_t)r);
        if (bits == 16) set_szp16(h, (uint16_t)r);
        break;
    default: /* sar */
        for (i = 0; i < count; i++) {
            h->cf = r & 1;
            r = (r >> 1) | (r & (uint32_t)sign ? (uint32_t)sign : 0);
        }
        h->of = 0;
        set_szp8(h, (uint8_t)r);
        if (bits == 16) set_szp16(h, (uint16_t)r);
        break;
    }
    return r & mask;
}

/* ------------------------------------------------------------------- ModRM */

typedef struct {
    int mod, reg, rm;
    int is_reg;
    uint16_t addr;
    uint16_t seg;
} ModRM;

static ModRM decode_modrm(Hlew *h) {
    ModRM m;
    uint8_t b;
    memset(&m, 0, sizeof(m));
    b = fetch8(h);
    m.mod = b >> 6;
    m.reg = (b >> 3) & 7;
    m.rm = b & 7;
    m.seg = h->ds;
    if (m.mod == 3) {
        m.is_reg = 1;
        return m;
    }
    switch (m.rm) {
    case 0: m.addr = h->bx + h->si; break;
    case 1: m.addr = h->bx + h->di; break;
    case 2: m.addr = h->bp + h->si; m.seg = h->ss; break;
    case 3: m.addr = h->bp + h->di; m.seg = h->ss; break;
    case 4: m.addr = h->si; break;
    case 5: m.addr = h->di; break;
    case 6:
        if (m.mod == 0) { m.addr = fetch16(h); }
        else { m.addr = h->bp; m.seg = h->ss; }
        break;
    default: m.addr = h->bx; break;
    }
    if (m.mod == 1) m.addr = (uint16_t)(m.addr + (int8_t)fetch8(h));
    else if (m.mod == 2) m.addr = (uint16_t)(m.addr + fetch16(h));
    if (h->seg_ovr >= 0) {
        switch (h->seg_ovr) {
        case 0: m.seg = h->es; break;
        case 1: m.seg = h->cs; break;
        case 2: m.seg = h->ss; break;
        default: m.seg = h->ds; break;
        }
    }
    return m;
}

static uint8_t get_rm8(Hlew *h, ModRM *m) {
    return m->is_reg ? rd_r8(h, m->rm) : mem_r8(h, m->seg, m->addr);
}
static void set_rm8(Hlew *h, ModRM *m, uint8_t v) {
    if (m->is_reg) wr_r8(h, m->rm, v); else mem_w8(h, m->seg, m->addr, v);
}
static uint16_t get_rm16(Hlew *h, ModRM *m) {
    return m->is_reg ? rd_r16(h, m->rm) : mem_r16(h, m->seg, m->addr);
}
static void set_rm16(Hlew *h, ModRM *m, uint16_t v) {
    if (m->is_reg) wr_r16(h, m->rm, v); else mem_w16(h, m->seg, m->addr, v);
}

static int cond_true(Hlew *h, int cc) {
    switch (cc) {
    case 0: return h->of;
    case 1: return !h->of;
    case 2: return h->cf;
    case 3: return !h->cf;
    case 4: return h->zf;
    case 5: return !h->zf;
    case 6: return h->cf || h->zf;
    case 7: return !h->cf && !h->zf;
    case 8: return h->sf;
    case 9: return !h->sf;
    case 10: return h->pf;
    case 11: return !h->pf;
    case 12: return h->sf != h->of;
    case 13: return h->sf == h->of;
    case 14: return h->zf || (h->sf != h->of);
    default: return !h->zf && (h->sf == h->of);
    }
}

/* --------------------------------------------------------------------- DOS */

static void dos_int21(Hlew *h) {
    uint16_t ax = h->ax, bx = h->bx, cx = h->cx, dx = h->dx;
    switch (ax >> 8) {
    case 0x30: /* DOS version 3.30 */
        h->ax = 0x1E03; break;
    case 0x19: /* current drive */
        h->ax = 3; break;
    case 0x25: case 0x35: /* set/get vector */
        h->es = 0; h->bx = 0; break;
    case 0x2C: /* time */
        h->cx = 0x0C00; h->dx = 0; break;
    case 0x2A: /* date */
        h->cx = 1990; h->dx = 0x0501; break;
    case 0x3D: { /* open existing */
        char path[256];
        int mode = ax & 3;
        int fd;
        mem_cstr(h, h->ds, dx, path, sizeof(path));
        /* DOS open never truncates, so modes 1 and 2 both read/write. */
        fd = fileio_open(h, path, mode == 0 ? 0 : 2);
        if (fd < 0) { h->ax = 2; h->cf = 1; }
        else { h->ax = (uint16_t)fd; h->cf = 0; }
        break;
    }
    case 0x3C: { /* create */
        char path[256];
        int fd;
        mem_cstr(h, h->ds, dx, path, sizeof(path));
        fd = fileio_open(h, path, 1);
        if (fd < 0) { h->ax = 3; h->cf = 1; }
        else { h->ax = (uint16_t)fd; h->cf = 0; }
        break;
    }
    case 0x3E: /* close */
        if (fileio_close(h, bx) < 0) { h->ax = 6; h->cf = 1; }
        else { h->ax = 0; h->cf = 0; }
        break;
    case 0x3F: { /* read */
        char *buf = (char *)malloc(cx ? cx : 1);
        int n = buf ? fileio_read(h, bx, buf, cx) : -1;
        if (n < 0) { h->ax = 5; h->cf = 1; }
        else { mem_copyin(h, h->ds, dx, buf, n); h->ax = (uint16_t)n; h->cf = 0; }
        free(buf);
        break;
    }
    case 0x40: { /* write */
        char *buf = (char *)malloc(cx ? cx : 1);
        int n = -1;
        if (buf) {
            mem_copyout(h, h->ds, dx, buf, cx);
            n = fileio_write(h, bx, buf, cx);
        }
        if (n < 0) { h->ax = 5; h->cf = 1; }
        else { h->ax = (uint16_t)n; h->cf = 0; }
        free(buf);
        break;
    }
    case 0x42: { /* seek */
        long off = (long)(int32_t)(((uint32_t)cx << 16) | dx);
        long r = fileio_seek(h, bx, off, ax & 3);
        if (r < 0) { h->ax = 1; h->cf = 1; }
        else { h->ax = (uint16_t)(r & 0xFFFF); h->dx = (uint16_t)((r >> 16) & 0xFFFF); h->cf = 0; }
        break;
    }
    case 0x41: { /* delete */
        char path[256];
        mem_cstr(h, h->ds, dx, path, sizeof(path));
        if (fileio_delete(h, path) < 0) { h->ax = 2; h->cf = 1; }
        else { h->ax = 0; h->cf = 0; }
        break;
    }
    case 0x44: /* ioctl */
        h->dx = 0x0081; h->cf = 0; break;
    case 0x48: /* alloc: fail */
    case 0x49:
    case 0x4A:
        h->ax = 8; h->bx = 0; h->cf = 1; break;
    case 0x4C: /* exit */
        win16_log(h, "DOS exit %d at %04x:%04x", h->ax & 0xFF, h->cs, h->ip);
        h->state = 2;
        break;
    case 0x0E: /* select disk */
        h->ax = 5; break;
    default:
        h->cf = 0;
        break;
    }
    (void)bx; (void)dx;
}

static void do_int(Hlew *h, int n) {
    if (n == 0x21) {
        dos_int21(h);
        return;
    }
    if (n == 0x20) {
        win16_log(h, "int 20 at %04x:%04x", h->cs, h->ip);
        h->state = 2;
        return;
    }
    if (n == 0x3F) {
        /* Windows 3.x API entry. Programs normally have their calls patched
         * to thunks, so this is only a fallback: ignore the call. */
        win16_log(h, "int 3F at %04x:%04x", h->cs, h->ip);
        return;
    }
    if (n == 0x29) { h->ax = 0; return; }
    /* Generic: behave like an immediate IRET. */
    h->ip = cpu_pop(h);
    h->cs = cpu_pop(h);
    {
        uint16_t fl = cpu_pop(h);
        h->cf = fl & 1; h->pf = (fl >> 2) & 1; h->af = (fl >> 4) & 1;
        h->zf = (fl >> 6) & 1; h->sf = (fl >> 7) & 1; h->tf = (fl >> 8) & 1;
        h->if_ = (fl >> 9) & 1; h->df = (fl >> 10) & 1; h->of = (fl >> 11) & 1;
    }
    h->ax = 0;
}

static uint16_t make_flags(Hlew *h) {
    return (uint16_t)(0xF002 | h->cf | (h->pf << 2) | (h->af << 4) | (h->zf << 6) |
                      (h->sf << 7) | (h->tf << 8) | (h->if_ << 9) | (h->df << 10) |
                      (h->of << 11));
}
static void load_flags(Hlew *h, uint16_t fl) {
    h->cf = fl & 1; h->pf = (fl >> 2) & 1; h->af = (fl >> 4) & 1;
    h->zf = (fl >> 6) & 1; h->sf = (fl >> 7) & 1; h->tf = (fl >> 8) & 1;
    h->if_ = (fl >> 9) & 1; h->df = (fl >> 10) & 1; h->of = (fl >> 11) & 1;
}

/* ------------------------------------------------------------------- x87 */

/* The stack is a ring of eight doubles. The tag word is not tracked: the
 * game only uses the value stack, and an empty slot reads as zero. */
static double *fpu_st(Hlew *h, int i) { return &h->fpu_st[(h->fpu_top + i) & 7]; }
static double fpu_get(Hlew *h, int i) { return *fpu_st(h, i); }
static void fpu_set(Hlew *h, int i, double v) { *fpu_st(h, i) = v; }
static void fpu_push(Hlew *h, double v) { h->fpu_top = (h->fpu_top - 1) & 7; h->fpu_st[h->fpu_top] = v; }
static double fpu_pop(Hlew *h) { double v = h->fpu_st[h->fpu_top]; h->fpu_top = (h->fpu_top + 1) & 7; return v; }

static void fpu_cmp(Hlew *h, double a, double b) {
    uint16_t s = (uint16_t)(h->fpu_status & ~0x4500);
    if (isnan(a) || isnan(b)) s |= 0x4500;
    else if (a < b) s |= 0x0100;
    else if (a == b) s |= 0x4000;
    h->fpu_status = s;
}
static void fpu_cmpi(Hlew *h, double a, double b) {
    h->zf = (a == b);
    h->pf = (isnan(a) || isnan(b));
    h->cf = (a < b);
    h->of = h->sf = h->af = 0;
}
static double rd_m32(Hlew *h, ModRM *m) {
    uint32_t u = mem_r32(h, m->seg, m->addr);
    float f;
    memcpy(&f, &u, 4);
    return (double)f;
}
static double rd_m64(Hlew *h, ModRM *m) {
    uint64_t u = (uint64_t)mem_r32(h, m->seg, m->addr) |
                 ((uint64_t)mem_r32(h, m->seg, (uint16_t)(m->addr + 4)) << 32);
    double d;
    memcpy(&d, &u, 8);
    return d;
}
static int32_t rd_i32(Hlew *h, ModRM *m) { return (int32_t)mem_r32(h, m->seg, m->addr); }
static int16_t rd_i16(Hlew *h, ModRM *m) { return (int16_t)mem_r16(h, m->seg, m->addr); }
static int64_t rd_i64(Hlew *h, ModRM *m) {
    uint64_t lo = mem_r32(h, m->seg, m->addr);
    uint64_t hi = mem_r32(h, m->seg, (uint16_t)(m->addr + 4));
    return (int64_t)(lo | (hi << 32));
}
static void wr_m32(Hlew *h, ModRM *m, double v) {
    float f = (float)v;
    uint32_t u;
    memcpy(&u, &f, 4);
    mem_w32(h, m->seg, m->addr, u);
}
static void wr_m64(Hlew *h, ModRM *m, double v) {
    uint64_t u;
    memcpy(&u, &v, 8);
    mem_w32(h, m->seg, m->addr, (uint32_t)u);
    mem_w32(h, m->seg, (uint16_t)(m->addr + 4), (uint32_t)(u >> 32));
}
static int32_t fpu_round(double v) { return (int32_t)(v >= 0 ? v + 0.5 : v - 0.5); }

static int x87_exec(Hlew *h, int op) {
    ModRM m = decode_modrm(h);
    int reg = m.reg;
    int i = m.rm;
    double a, b;

    switch (op) {
    case 0xD8:
        if (m.mod != 3) {
            b = rd_m32(h, &m);
            switch (reg) {
            case 0: fpu_set(h, 0, fpu_get(h, 0) + b); break;
            case 1: fpu_set(h, 0, fpu_get(h, 0) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), b); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), b); fpu_pop(h); break;
            case 4: fpu_set(h, 0, fpu_get(h, 0) - b); break;
            case 5: fpu_set(h, 0, b - fpu_get(h, 0)); break;
            case 6: fpu_set(h, 0, fpu_get(h, 0) / b); break;
            default: fpu_set(h, 0, b / fpu_get(h, 0)); break;
            }
        } else {
            b = fpu_get(h, i);
            switch (reg) {
            case 0: fpu_set(h, 0, fpu_get(h, 0) + b); break;
            case 1: fpu_set(h, 0, fpu_get(h, 0) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), b); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), b); fpu_pop(h); break;
            case 4: fpu_set(h, 0, fpu_get(h, 0) - b); break;
            case 5: fpu_set(h, 0, b - fpu_get(h, 0)); break;
            case 6: fpu_set(h, 0, fpu_get(h, 0) / b); break;
            default: fpu_set(h, 0, b / fpu_get(h, 0)); break;
            }
        }
        return 0;
    case 0xD9:
        if (m.mod != 3) {
            switch (reg) {
            case 0: fpu_push(h, rd_m32(h, &m)); break;
            case 2: wr_m32(h, &m, fpu_get(h, 0)); break;
            case 3: wr_m32(h, &m, fpu_get(h, 0)); fpu_pop(h); break;
            case 5: h->fpu_ctrl = mem_r16(h, m.seg, m.addr); break;
            case 7: mem_w16(h, m.seg, m.addr, h->fpu_ctrl); break;
            default: break;
            }
        } else {
            switch (reg) {
            case 0: fpu_push(h, fpu_get(h, i)); break;
            case 1: a = fpu_get(h, 0); fpu_set(h, 0, fpu_get(h, i)); fpu_set(h, i, a); break;
            case 2: break;
            case 4:
                switch (i) {
                case 0: fpu_set(h, 0, -fpu_get(h, 0)); break;
                case 1: fpu_set(h, 0, fabs(fpu_get(h, 0))); break;
                case 4: fpu_cmp(h, fpu_get(h, 0), 0.0); break;
                default: break;
                }
                break;
            case 5:
                switch (i) {
                case 0: fpu_push(h, 1.0); break;
                case 1: fpu_push(h, 3.321928094887362); break;
                case 2: fpu_push(h, 1.4426950408889634); break;
                case 3: fpu_push(h, 3.141592653589793); break;
                case 4: fpu_push(h, 0.3010299956639812); break;
                case 5: fpu_push(h, 0.6931471805599453); break;
                case 6: fpu_push(h, 0.0); break;
                default: break;
                }
                break;
            case 6:
                switch (i) {
                case 0: fpu_set(h, 0, pow(2.0, fpu_get(h, 0)) - 1.0); break;
                case 1: b = fpu_pop(h); fpu_set(h, 0, fpu_get(h, 0) * log(b) / log(2.0)); break;
                case 2: a = fpu_get(h, 0); fpu_set(h, 0, tan(a)); fpu_push(h, 1.0); break;
                case 3: b = fpu_pop(h); fpu_set(h, 0, atan2(fpu_get(h, 0), b)); break;
                case 6: h->fpu_top = (h->fpu_top + 1) & 7; break;
                case 7: h->fpu_top = (h->fpu_top - 1) & 7; break;
                default: break;
                }
                break;
            case 7:
                switch (i) {
                case 1:
                    /* FYL2XP1: st1 * log2(st0 + 1), then pop */
                    a = fpu_pop(h);
                    fpu_set(h, 0, fpu_get(h, 0) * log(a + 1.0) / log(2.0));
                    break;
                case 2: fpu_set(h, 0, sqrt(fpu_get(h, 0))); break;
                case 3: a = fpu_get(h, 0); fpu_set(h, 0, sin(a)); fpu_push(h, cos(a)); break;
                case 4: fpu_set(h, 0, floor(fpu_get(h, 0) + 0.5)); break;
                case 5: b = fpu_pop(h); fpu_set(h, 0, ldexp(fpu_get(h, 0), (int)b)); break;
                case 6: fpu_set(h, 0, sin(fpu_get(h, 0))); break;
                case 7: fpu_set(h, 0, cos(fpu_get(h, 0))); break;
                default: break;
                }
                break;
            }
        }
        return 0;
    case 0xDA:
        if (m.mod != 3) {
            b = (double)rd_i32(h, &m);
            switch (reg) {
            case 0: fpu_set(h, 0, fpu_get(h, 0) + b); break;
            case 1: fpu_set(h, 0, fpu_get(h, 0) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), b); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), b); fpu_pop(h); break;
            case 4: fpu_set(h, 0, fpu_get(h, 0) - b); break;
            case 5: fpu_set(h, 0, b - fpu_get(h, 0)); break;
            case 6: fpu_set(h, 0, fpu_get(h, 0) / b); break;
            default: fpu_set(h, 0, b / fpu_get(h, 0)); break;
            }
        }
        return 0;
    case 0xDB:
        if (m.mod != 3) {
            switch (reg) {
            case 0: fpu_push(h, (double)rd_i32(h, &m)); break;
            case 2: wr_m32(h, &m, (double)fpu_round(fpu_get(h, 0))); break;
            case 3: wr_m32(h, &m, (double)fpu_round(fpu_get(h, 0))); fpu_pop(h); break;
            default: break;
            }
        } else {
            switch (reg) {
            case 4:
                if (i == 2) h->fpu_status = 0;
                else if (i == 3) { h->fpu_top = 0; h->fpu_ctrl = 0x037F; h->fpu_status = 0; }
                break;
            /* FCOMI and FUCOMI set the flags but do not pop */
            case 5: fpu_cmpi(h, fpu_get(h, 0), fpu_get(h, i)); break;
            case 6: fpu_cmpi(h, fpu_get(h, 0), fpu_get(h, i)); break;
            default: break;
            }
        }
        return 0;
    case 0xDC:
        if (m.mod != 3) {
            b = rd_m64(h, &m);
            switch (reg) {
            case 0: fpu_set(h, 0, fpu_get(h, 0) + b); break;
            case 1: fpu_set(h, 0, fpu_get(h, 0) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), b); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), b); fpu_pop(h); break;
            case 4: fpu_set(h, 0, fpu_get(h, 0) - b); break;
            case 5: fpu_set(h, 0, b - fpu_get(h, 0)); break;
            case 6: fpu_set(h, 0, fpu_get(h, 0) / b); break;
            default: fpu_set(h, 0, b / fpu_get(h, 0)); break;
            }
        } else {
            b = fpu_get(h, 0);
            switch (reg) {
            case 0: fpu_set(h, i, fpu_get(h, i) + b); break;
            case 1: fpu_set(h, i, fpu_get(h, i) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), fpu_get(h, i)); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), fpu_get(h, i)); fpu_pop(h); break;
            case 4: fpu_set(h, i, b - fpu_get(h, i)); break;
            case 5: fpu_set(h, i, fpu_get(h, i) - b); break;
            case 6: fpu_set(h, i, b / fpu_get(h, i)); break;
            case 7: fpu_set(h, i, fpu_get(h, i) / b); break;
            default: break;
            }
        }
        return 0;
    case 0xDD:
        if (m.mod != 3) {
            switch (reg) {
            case 0: fpu_push(h, rd_m64(h, &m)); break;
            case 2: wr_m64(h, &m, fpu_get(h, 0)); break;
            case 3: wr_m64(h, &m, fpu_get(h, 0)); fpu_pop(h); break;
            case 7: mem_w16(h, m.seg, m.addr, h->fpu_status); break;
            default: break;
            }
        } else {
            switch (reg) {
            case 0: break;
            case 2: fpu_set(h, i, fpu_get(h, 0)); break;
            case 3: fpu_set(h, i, fpu_get(h, 0)); fpu_pop(h); break;
            case 4: fpu_cmp(h, fpu_get(h, 0), fpu_get(h, i)); break;
            case 5: fpu_cmp(h, fpu_get(h, 0), fpu_get(h, i)); fpu_pop(h); break;
            default: break;
            }
        }
        return 0;
    case 0xDE:
        if (m.mod != 3) {
            b = (double)rd_i16(h, &m);
            switch (reg) {
            case 0: fpu_set(h, 0, fpu_get(h, 0) + b); break;
            case 1: fpu_set(h, 0, fpu_get(h, 0) * b); break;
            case 2: fpu_cmp(h, fpu_get(h, 0), b); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), b); fpu_pop(h); break;
            case 4: fpu_set(h, 0, fpu_get(h, 0) - b); break;
            case 5: fpu_set(h, 0, b - fpu_get(h, 0)); break;
            case 6: fpu_set(h, 0, fpu_get(h, 0) / b); break;
            default: fpu_set(h, 0, b / fpu_get(h, 0)); break;
            }
        } else {
            b = fpu_get(h, 0);
            switch (reg) {
            case 0: fpu_set(h, i, fpu_get(h, i) + b); fpu_pop(h); break;
            case 1: fpu_set(h, i, fpu_get(h, i) * b); fpu_pop(h); break;
            case 3: fpu_cmp(h, fpu_get(h, 0), fpu_get(h, 1)); fpu_pop(h); fpu_pop(h); break;
            case 4: fpu_set(h, i, b - fpu_get(h, i)); fpu_pop(h); break;
            case 5: fpu_set(h, i, fpu_get(h, i) - b); fpu_pop(h); break;
            case 6: fpu_set(h, i, b / fpu_get(h, i)); fpu_pop(h); break;
            case 7: fpu_set(h, i, fpu_get(h, i) / b); fpu_pop(h); break;
            default: break;
            }
        }
        return 0;
    default: /* 0xDF */
        if (m.mod != 3) {
            switch (reg) {
            case 0: fpu_push(h, (double)rd_i16(h, &m)); break;
            case 2: mem_w16(h, m.seg, m.addr, (uint16_t)fpu_round(fpu_get(h, 0))); break;
            case 3: mem_w16(h, m.seg, m.addr, (uint16_t)fpu_round(fpu_get(h, 0))); fpu_pop(h); break;
            case 5: fpu_push(h, (double)rd_i64(h, &m)); break;
            case 7: {
                int64_t v = (int64_t)(fpu_get(h, 0) >= 0 ? fpu_get(h, 0) + 0.5 : fpu_get(h, 0) - 0.5);
                mem_w32(h, m.seg, m.addr, (uint32_t)v);
                mem_w32(h, m.seg, (uint16_t)(m.addr + 4), (uint32_t)((uint64_t)v >> 32));
                fpu_pop(h);
                break;
            }
            default: break;
            }
        } else {
            switch (reg) {
            case 4: if (i == 0) h->ax = h->fpu_status; break;
            case 5: fpu_cmpi(h, fpu_get(h, 0), fpu_get(h, i)); fpu_pop(h); break;
            case 6: fpu_cmpi(h, fpu_get(h, 0), fpu_get(h, i)); fpu_pop(h); break;
            default: break;
            }
        }
        return 0;
    }
}

void cpu_reset(Hlew *h) {
    h->ax = h->bx = h->cx = h->dx = 0;
    h->si = h->di = h->bp = h->sp = 0;
    h->seg_ovr = -1;
}

/* --------------------------------------------------------------- execution */

int cpu_step(Hlew *h) {
    uint8_t op;
    int rep = 0, i;

    if (h->cs == SEL_CALLBACK) return 2;
    if (h->cs == SEL_THUNK) return api_dispatch(h) ? 0 : 0;

    h->seg_ovr = -1;
    if (h->trace)
        fprintf(stderr, "  %04x:%04x op=%02x\n", h->cs, h->ip, mem_r8(h, h->cs, h->ip));

    /* prefixes */
    for (;;) {
        op = mem_r8(h, h->cs, h->ip);
        if (op == 0x26) { h->seg_ovr = 0; h->ip++; }
        else if (op == 0x2E) { h->seg_ovr = 1; h->ip++; }
        else if (op == 0x36) { h->seg_ovr = 2; h->ip++; }
        else if (op == 0x3E) { h->seg_ovr = 3; h->ip++; }
        else if (op == 0xF0) { h->ip++; }
        else if (op == 0xF2) { rep = 2; h->ip++; }
        else if (op == 0xF3) { rep = 3; h->ip++; }
        else if (op == 0x66 || op == 0x67) { h->ip++; }
        else break;
    }

    op = fetch8(h);

    /* ALU block 00..3F: opcode = (operation << 3) | form, form 0..5 */
    if (op < 0x40 && ((op & 7) < 6)) {
        int aop = op >> 3;
        int form = op & 7;
        int st;
        if (form == 0 || form == 1) {
            int bits = (form == 0) ? 8 : 16;
            ModRM m = decode_modrm(h);
            if (bits == 8) {
                uint8_t r = (uint8_t)alu(h, aop, get_rm8(h, &m), rd_r8(h, m.reg), 8, &st);
                if (st) set_rm8(h, &m, r);
            } else {
                uint16_t r = (uint16_t)alu(h, aop, get_rm16(h, &m), rd_r16(h, m.reg), 16, &st);
                if (st) set_rm16(h, &m, r);
            }
        } else if (form == 2 || form == 3) {
            int bits = (form == 2) ? 8 : 16;
            ModRM m = decode_modrm(h);
            if (bits == 8) {
                uint8_t r = (uint8_t)alu(h, aop, rd_r8(h, m.reg), get_rm8(h, &m), 8, &st);
                if (st) wr_r8(h, m.reg, r);
            } else {
                uint16_t r = (uint16_t)alu(h, aop, rd_r16(h, m.reg), get_rm16(h, &m), 16, &st);
                if (st) wr_r16(h, m.reg, r);
            }
        } else if (form == 4) {
            uint8_t r = (uint8_t)alu(h, aop, rd_r8(h, 0), fetch8(h), 8, &st);
            if (st) wr_r8(h, 0, r);
        } else {
            uint16_t r = (uint16_t)alu(h, aop, rd_r16(h, 0), fetch16(h), 16, &st);
            if (st) wr_r16(h, 0, r);
        }
        return 0;
    }

    switch (op) {
    /* ---- segment register push/pop ---- */
    case 0x06: cpu_push(h, h->es); return 0;
    case 0x07: h->es = cpu_pop(h); return 0;
    case 0x0E: cpu_push(h, h->cs); return 0;
    case 0x16: cpu_push(h, h->ss); return 0;
    case 0x17: h->ss = cpu_pop(h); return 0;
    case 0x1E: cpu_push(h, h->ds); return 0;
    case 0x1F: h->ds = cpu_pop(h); return 0;

    /* ---- 40..5F: inc/dec/push/pop registers ---- */
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47: {
        int r = op & 7, st;
        uint16_t v = (uint16_t)alu(h, 0, rd_r16(h, r), 1, 16, &st);
        wr_r16(h, r, v);
        return 0;
    }
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        int r = op & 7, st;
        uint16_t v = (uint16_t)alu(h, 5, rd_r16(h, r), 1, 16, &st);
        wr_r16(h, r, v);
        return 0;
    }
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        cpu_push(h, rd_r16(h, op & 7));
        return 0;
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        wr_r16(h, op & 7, cpu_pop(h));
        return 0;

    /* ---- 60..6F ---- */
    case 0x60: { /* pusha */
        uint16_t sp = h->sp;
        cpu_push(h, h->ax); cpu_push(h, h->cx); cpu_push(h, h->dx); cpu_push(h, h->bx);
        cpu_push(h, sp); cpu_push(h, h->bp); cpu_push(h, h->si); cpu_push(h, h->di);
        return 0;
    }
    case 0x61: { /* popa */
        h->di = cpu_pop(h); h->si = cpu_pop(h); h->bp = cpu_pop(h); cpu_pop(h);
        h->bx = cpu_pop(h); h->dx = cpu_pop(h); h->cx = cpu_pop(h); h->ax = cpu_pop(h);
        return 0;
    }
    case 0x68:
        cpu_push(h, fetch16(h));
        return 0;
    case 0x6A:
        cpu_push(h, (uint16_t)(int16_t)fetchs8(h));
        return 0;
    case 0x69: case 0x6B: { /* imul r16,rm16,imm */
        ModRM m = decode_modrm(h);
        uint16_t a = get_rm16(h, &m);
        int32_t b = (op == 0x69) ? (int16_t)fetch16(h) : (int16_t)fetchs8(h);
        int32_t r = (int32_t)(int16_t)a * b;
        wr_r16(h, m.reg, (uint16_t)r);
        h->cf = h->of = (r != (int16_t)r);
        return 0;
    }

    /* ---- 70..7F: conditional jumps ---- */
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int8_t d = fetchs8(h);
        if (cond_true(h, op & 0x0F)) h->ip = (uint16_t)(h->ip + d);
        return 0;
    }

    /* ---- 80..83: ALU r/m, immediate ---- */
    case 0x80: case 0x81: case 0x82: case 0x83: {
        ModRM m = decode_modrm(h);
        int st;
        if (op == 0x80 || op == 0x82) {
            uint8_t r = (uint8_t)alu(h, m.reg, get_rm8(h, &m), fetch8(h), 8, &st);
            if (st) set_rm8(h, &m, r);
        } else {
            uint16_t imm = (op == 0x83) ? (uint16_t)(int16_t)fetchs8(h) : fetch16(h);
            uint16_t r = (uint16_t)alu(h, m.reg, get_rm16(h, &m), imm, 16, &st);
            if (st) set_rm16(h, &m, r);
        }
        return 0;
    }
    case 0x84: case 0x85: { /* test r/m,reg */
        ModRM m = decode_modrm(h);
        int st;
        if (op == 0x84) alu(h, 4, get_rm8(h, &m), rd_r8(h, m.reg), 8, &st);
        else alu(h, 4, get_rm16(h, &m), rd_r16(h, m.reg), 16, &st);
        return 0;
    }
    case 0x86: case 0x87: { /* xchg */
        ModRM m = decode_modrm(h);
        if (op == 0x86) {
            uint8_t a = get_rm8(h, &m), b = rd_r8(h, m.reg);
            set_rm8(h, &m, b); wr_r8(h, m.reg, a);
        } else {
            uint16_t a = get_rm16(h, &m), b = rd_r16(h, m.reg);
            set_rm16(h, &m, b); wr_r16(h, m.reg, a);
        }
        return 0;
    }
    case 0x88: case 0x89: { /* mov r/m,reg */
        ModRM m = decode_modrm(h);
        if (op == 0x88) set_rm8(h, &m, rd_r8(h, m.reg));
        else set_rm16(h, &m, rd_r16(h, m.reg));
        return 0;
    }
    case 0x8A: case 0x8B: { /* mov reg,r/m */
        ModRM m = decode_modrm(h);
        if (op == 0x8A) wr_r8(h, m.reg, get_rm8(h, &m));
        else wr_r16(h, m.reg, get_rm16(h, &m));
        return 0;
    }
    case 0x8C: { /* mov r/m, segreg */
        ModRM m = decode_modrm(h);
        uint16_t v = 0;
        switch (m.reg) { case 0: v = h->es; break; case 1: v = h->cs; break;
                         case 2: v = h->ss; break; default: v = h->ds; break; }
        set_rm16(h, &m, v);
        return 0;
    }
    case 0x8D: { /* lea */
        ModRM m = decode_modrm(h);
        wr_r16(h, m.reg, m.addr);
        return 0;
    }
    case 0x8E: { /* mov segreg,r/m */
        ModRM m = decode_modrm(h);
        uint16_t v = get_rm16(h, &m);
        switch (m.reg) {
        case 0: h->es = v; break;
        case 2: h->ss = v; break;
        case 3: h->ds = v; break;
        default: break;  /* loading CS with mov is not allowed */
        }
        return 0;
    }
    case 0x8F: { /* pop r/m */
        ModRM m = decode_modrm(h);
        set_rm16(h, &m, cpu_pop(h));
        return 0;
    }

    /* ---- 90..9F ---- */
    case 0x90: return 0;                              /* nop */
    case 0x91: case 0x92: case 0x93: case 0x94:
    case 0x95: case 0x96: case 0x97: {                /* xchg ax, reg */
        uint16_t t = h->ax;
        h->ax = rd_r16(h, op & 7);
        wr_r16(h, op & 7, t);
        return 0;
    }
    case 0x98: h->ax = (uint16_t)(int16_t)(int8_t)(h->ax & 0xFF); return 0;   /* cbw */
    case 0x99: h->dx = (h->ax & 0x8000) ? 0xFFFF : 0; return 0;               /* cwd */
    case 0x9C: cpu_push(h, make_flags(h)); return 0;                          /* pushf */
    case 0x9D: load_flags(h, cpu_pop(h)); return 0;                           /* popf */
    case 0x9E: {                                                              /* sahf */
        uint8_t f = (uint8_t)(h->ax >> 8);
        h->cf = f & 1; h->pf = (f >> 2) & 1; h->af = (f >> 4) & 1;
        h->zf = (f >> 6) & 1; h->sf = (f >> 7) & 1;
        return 0;
    }
    case 0x9F: {                                                              /* lahf */
        uint8_t f = (uint8_t)(h->cf | (h->pf << 2) | (h->af << 4) |
                              (h->zf << 6) | (h->sf << 7) | 0x02);
        h->ax = (uint16_t)((h->ax & 0x00FF) | (f << 8));
        return 0;
    }

    /* ---- A0..AF: moffs and string ops ---- */
    case 0xA0: h->ax = (uint16_t)((h->ax & 0xFF00) | mem_r8(h, h->seg_ovr >= 0 ? (h->seg_ovr == 0 ? h->es : h->seg_ovr == 1 ? h->cs : h->seg_ovr == 2 ? h->ss : h->ds) : h->ds, fetch16(h))); return 0;
    case 0xA1: h->ax = mem_r16(h, h->seg_ovr >= 0 ? (h->seg_ovr == 0 ? h->es : h->seg_ovr == 1 ? h->cs : h->seg_ovr == 2 ? h->ss : h->ds) : h->ds, fetch16(h)); return 0;
    case 0xA2: mem_w8(h, h->seg_ovr >= 0 ? (h->seg_ovr == 0 ? h->es : h->seg_ovr == 1 ? h->cs : h->seg_ovr == 2 ? h->ss : h->ds) : h->ds, fetch16(h), (uint8_t)(h->ax & 0xFF)); return 0;
    case 0xA3: mem_w16(h, h->seg_ovr >= 0 ? (h->seg_ovr == 0 ? h->es : h->seg_ovr == 1 ? h->cs : h->seg_ovr == 2 ? h->ss : h->ds) : h->ds, fetch16(h), h->ax); return 0;
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD:
    case 0xAE: case 0xAF: {
        int wid = op & 1;                 /* 1 = word */
        int step = wid ? 2 : 1;
        int dir = h->df ? -step : step;
        int kind = op & 0xFE;
        int n = 1;
        if (rep) {
            if (h->cx == 0) return 0;
            n = h->cx;
        }
        while (n-- > 0) {
            if (kind == 0xA4) {           /* movs */
                if (wid) mem_w16(h, h->es, h->di, mem_r16(h, h->ds, h->si));
                else mem_w8(h, h->es, h->di, mem_r8(h, h->ds, h->si));
                h->si = (uint16_t)(h->si + dir);
                h->di = (uint16_t)(h->di + dir);
            } else if (kind == 0xA6) {    /* cmps */
                int st;
                if (wid) alu(h, 7, mem_r16(h, h->ds, h->si), mem_r16(h, h->es, h->di), 16, &st);
                else alu(h, 7, mem_r8(h, h->ds, h->si), mem_r8(h, h->es, h->di), 8, &st);
                h->si = (uint16_t)(h->si + dir);
                h->di = (uint16_t)(h->di + dir);
            } else if (kind == 0xAA) {    /* stos */
                if (wid) mem_w16(h, h->es, h->di, h->ax);
                else mem_w8(h, h->es, h->di, (uint8_t)(h->ax & 0xFF));
                h->di = (uint16_t)(h->di + dir);
            } else if (kind == 0xAC) {    /* lods */
                if (wid) h->ax = mem_r16(h, h->ds, h->si);
                else h->ax = (uint16_t)((h->ax & 0xFF00) | mem_r8(h, h->ds, h->si));
                h->si = (uint16_t)(h->si + dir);
            } else {                      /* scas */
                int st;
                if (wid) alu(h, 7, h->ax, mem_r16(h, h->es, h->di), 16, &st);
                else alu(h, 7, (uint8_t)(h->ax & 0xFF), mem_r8(h, h->es, h->di), 8, &st);
                h->di = (uint16_t)(h->di + dir);
            }
            if (!rep) break;
            h->cx = (uint16_t)(h->cx - 1);
            if (kind == 0xA6 || kind == 0xAE) {
                if (rep == 3 && !h->zf) break;   /* repe/repz */
                if (rep == 2 && h->zf) break;    /* repne/repnz */
            }
            if (h->cx == 0) break;
        }
        return 0;
    }
    case 0xA8: { int st; alu(h, 4, rd_r8(h, 0), fetch8(h), 8, &st); return 0; }
    case 0xA9: { int st; alu(h, 4, rd_r16(h, 0), fetch16(h), 16, &st); return 0; }

    /* ---- B0..BF: mov reg, imm ---- */
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        wr_r8(h, op & 7, fetch8(h));
        return 0;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        wr_r16(h, op & 7, fetch16(h));
        return 0;

    /* ---- C0..CF ---- */
    case 0xC0: case 0xC1: case 0xD0: case 0xD1:
    case 0xD2: case 0xD3: { /* shifts */
        ModRM m = decode_modrm(h);
        int bits = (op == 0xC0 || op == 0xD0 || op == 0xD2) ? 8 : 16;
        int cnt;
        if (op == 0xD0 || op == 0xD1) cnt = 1;
        else if (op == 0xD2 || op == 0xD3) cnt = h->cx & 0xFF;
        else cnt = fetch8(h);
        if (bits == 8) set_rm8(h, &m, (uint8_t)do_shift(h, m.reg, get_rm8(h, &m), cnt, 8));
        else set_rm16(h, &m, (uint16_t)do_shift(h, m.reg, get_rm16(h, &m), cnt, 16));
        return 0;
    }
    case 0xC2: { uint16_t n = fetch16(h); h->ip = cpu_pop(h); h->sp = (uint16_t)(h->sp + n); return 0; }
    case 0xC3: h->ip = cpu_pop(h); return 0;
    case 0xC4: { /* les */
        ModRM m = decode_modrm(h);
        wr_r16(h, m.reg, mem_r16(h, m.seg, m.addr));
        h->es = mem_r16(h, m.seg, (uint16_t)(m.addr + 2));
        return 0;
    }
    case 0xC5: { /* lds */
        ModRM m = decode_modrm(h);
        wr_r16(h, m.reg, mem_r16(h, m.seg, m.addr));
        h->ds = mem_r16(h, m.seg, (uint16_t)(m.addr + 2));
        return 0;
    }
    case 0xC6: { ModRM m = decode_modrm(h); set_rm8(h, &m, fetch8(h)); return 0; }
    case 0xC7: { ModRM m = decode_modrm(h); set_rm16(h, &m, fetch16(h)); return 0; }
    case 0xC8: { /* enter */
        uint16_t size = fetch16(h), level = fetch8(h);
        cpu_push(h, h->bp);
        h->bp = h->sp;
        h->sp = (uint16_t)(h->sp - size);
        (void)level;
        return 0;
    }
    case 0xC9: h->sp = h->bp; h->bp = cpu_pop(h); return 0;   /* leave */
    case 0xCA: { uint16_t n = fetch16(h); h->ip = cpu_pop(h); h->cs = cpu_pop(h); h->sp = (uint16_t)(h->sp + n); return 0; }
    case 0xCB: h->ip = cpu_pop(h); h->cs = cpu_pop(h); return 0;
    case 0xCC: case 0xCD: {
        int n = (op == 0xCC) ? 3 : fetch8(h);
        if (n == 0x21 || n == 0x3F) { do_int(h, n); return 0; }
        cpu_push(h, make_flags(h));
        cpu_push(h, h->cs);
        cpu_push(h, h->ip);
        do_int(h, n);
        return 0;
    }
    case 0xCE: if (h->of) { cpu_push(h, make_flags(h)); cpu_push(h, h->cs); cpu_push(h, h->ip); do_int(h, 4); } return 0;
    case 0xCF: {
        h->ip = cpu_pop(h); h->cs = cpu_pop(h); load_flags(h, cpu_pop(h));
        return 0;
    }

    /* ---- D4..DF ---- */
    case 0xD4: { /* aam */
        uint8_t base = fetch8(h);
        uint8_t al = (uint8_t)(h->ax & 0xFF);
        if (base) { h->ax = (uint16_t)(((al / base) << 8) | (al % base)); set_szp16(h, (uint16_t)(al % base)); }
        return 0;
    }
    case 0xD5: { /* aad */
        uint8_t base = fetch8(h);
        uint16_t al = (uint16_t)(((h->ax >> 8) * base + (h->ax & 0xFF)) & 0xFF);
        h->ax = al; set_szp16(h, al);
        return 0;
    }
    case 0xD7: { /* xlat */
        uint16_t seg = h->seg_ovr == 0 ? h->es : h->seg_ovr == 2 ? h->ss : h->seg_ovr == 1 ? h->cs : h->ds;
        h->ax = (uint16_t)((h->ax & 0xFF00) | mem_r8(h, seg, (uint16_t)(h->bx + (h->ax & 0xFF))));
        return 0;
    }
    case 0x9B: return 0;         /* fwait */
    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        return x87_exec(h, op);

    /* ---- E0..EF ---- */
    case 0xE0: case 0xE1: case 0xE2: {  /* loopne/loope/loop */
        int8_t d = fetchs8(h);
        h->cx = (uint16_t)(h->cx - 1);
        if (h->cx != 0) {
            if (op == 0xE2 || (op == 0xE1 && h->zf) || (op == 0xE0 && !h->zf))
                h->ip = (uint16_t)(h->ip + d);
        }
        return 0;
    }
    case 0xE3: { int8_t d = fetchs8(h); if (h->cx == 0) h->ip = (uint16_t)(h->ip + d); return 0; }
    case 0xE4: case 0xE5: case 0xE6: case 0xE7:
    case 0xEC: case 0xED: case 0xEE: case 0xEF:
        if (op == 0xE4 || op == 0xE6) fetch8(h);
        h->ax = 0;
        return 0;
    case 0xE8: { uint16_t d = fetch16(h); cpu_push(h, h->ip); h->ip = (uint16_t)(h->ip + d); return 0; }
    case 0xE9: { uint16_t d = fetch16(h); h->ip = (uint16_t)(h->ip + d); return 0; }
    case 0xEA: { uint16_t off = fetch16(h), seg = fetch16(h); h->ip = off; h->cs = seg; return 0; }
    case 0xEB: { int8_t d = fetchs8(h); h->ip = (uint16_t)(h->ip + d); return 0; }

    /* ---- F0..FF ---- */
    case 0xF4: h->state = 2; return 0;                 /* hlt */
    case 0xF5: h->cf = (uint8_t)!h->cf; return 0;      /* cmc */
    case 0xF6: case 0xF7: {                            /* group 3 */
        ModRM m = decode_modrm(h);
        int bits = (op == 0xF6) ? 8 : 16;
        int st;
        if (m.reg == 0 || m.reg == 1) {                /* test */
            if (bits == 8) alu(h, 4, get_rm8(h, &m), fetch8(h), 8, &st);
            else alu(h, 4, get_rm16(h, &m), fetch16(h), 16, &st);
        } else if (m.reg == 2 || m.reg == 3) {         /* not / neg */
            if (bits == 8) {
                uint8_t v = get_rm8(h, &m);
                if (m.reg == 2) v = (uint8_t)~v;
                else { v = (uint8_t)((uint8_t)0 - v); h->cf = (get_rm8(h, &m) != 0); }
                set_rm8(h, &m, v); set_szp8(h, v);
            } else {
                uint16_t v = get_rm16(h, &m);
                if (m.reg == 2) v = (uint16_t)~v;
                else { v = (uint16_t)(0 - v); h->cf = (get_rm16(h, &m) != 0); }
                set_rm16(h, &m, v); set_szp16(h, v);
            }
        } else if (m.reg == 4 || m.reg == 5) {         /* mul / imul */
            if (bits == 8) {
                uint16_t r = (uint16_t)((uint16_t)(h->ax & 0xFF) * get_rm8(h, &m));
                h->ax = r;
                h->cf = h->of = (r >> 8) != 0;
            } else {
                uint32_t r = (uint32_t)h->ax * get_rm16(h, &m);
                h->ax = (uint16_t)(r & 0xFFFF);
                h->dx = (uint16_t)(r >> 16);
                h->cf = h->of = (h->dx != 0);
            }
            (void)st;
        } else {                                        /* div / idiv */
            if (bits == 8) {
                uint16_t d = get_rm8(h, &m);
                uint16_t n = h->ax;
                if (d == 0) { win16_log(h, "divide error at %04x:%04x", h->cs, h->ip); h->state = 2; return 0; }
                h->ax = (uint16_t)(((n / d) & 0xFF) | (((n % d) & 0xFF) << 8));
            } else {
                uint16_t d = get_rm16(h, &m);
                uint32_t n = ((uint32_t)h->dx << 16) | h->ax;
                if (d == 0) { win16_log(h, "divide error at %04x:%04x", h->cs, h->ip); h->state = 2; return 0; }
                h->ax = (uint16_t)(n / d);
                h->dx = (uint16_t)(n % d);
            }
        }
        return 0;
    }
    case 0xF8: h->cf = 0; return 0;   /* clc */
    case 0xF9: h->cf = 1; return 0;   /* stc */
    case 0xFA: h->if_ = 0; return 0;  /* cli */
    case 0xFB: h->if_ = 1; return 0;  /* sti */
    case 0xFC: h->df = 0; return 0;   /* cld */
    case 0xFD: h->df = 1; return 0;   /* std */
    case 0xFE: { /* group 4: inc/dec r/m8 */
        ModRM m = decode_modrm(h);
        int st;
        uint8_t v = get_rm8(h, &m);
        uint8_t r = (uint8_t)alu(h, m.reg == 0 ? 0 : 5, v, 1, 8, &st);
        set_rm8(h, &m, r);
        return 0;
    }
    case 0xFF: { /* group 5 */
        ModRM m = decode_modrm(h);
        switch (m.reg) {
        case 0: case 1: {
            int st;
            uint16_t v = get_rm16(h, &m);
            uint16_t r = (uint16_t)alu(h, m.reg == 0 ? 0 : 5, v, 1, 16, &st);
            set_rm16(h, &m, r);
            break;
        }
        case 2: { /* call near r/m */
            uint16_t off = get_rm16(h, &m);
            cpu_push(h, h->ip);
            h->ip = off;
            break;
        }
        case 3: { /* call far r/m: offset then segment in memory */
            uint16_t off = get_rm16(h, &m);
            uint16_t seg = mem_r16(h, m.seg, (uint16_t)(m.is_reg ? 0 : m.addr + 2));
            cpu_push(h, h->cs);
            cpu_push(h, h->ip);
            h->ip = off;
            if (!m.is_reg) h->cs = seg;
            break;
        }
        case 4: /* jmp near r/m */
            h->ip = get_rm16(h, &m);
            break;
        case 5: { /* jmp far r/m */
            uint16_t off = get_rm16(h, &m);
            uint16_t seg = mem_r16(h, m.seg, (uint16_t)(m.is_reg ? 0 : m.addr + 2));
            h->ip = off;
            if (!m.is_reg) h->cs = seg;
            break;
        }
        default: /* push r/m16 */
            cpu_push(h, get_rm16(h, &m));
            break;
        }
        return 0;
    }

    /* ---- BCD adjust, rare ---- */
    case 0x27: case 0x2F: case 0x37: case 0x3F:
        return 0;

    /* ---- 9A: far call ---- */
    case 0x9A: {
        uint16_t off = fetch16(h), seg = fetch16(h);
        cpu_push(h, h->cs);
        cpu_push(h, h->ip);
        h->ip = off;
        h->cs = seg;
        return 0;
    }

    /* ---- 0F: 286/386 two-byte opcodes ---- */
    case 0x0F: {
        uint8_t op2 = fetch8(h);
        if (op2 >= 0x80 && op2 <= 0x8F) {   /* Jcc rel16 */
            int16_t rel = (int16_t)fetch16(h);
            if (cond_true(h, op2 & 0x0F)) h->ip = (uint16_t)(h->ip + rel);
            return 0;
        }
        if (op2 >= 0x90 && op2 <= 0x9F) {   /* SETcc r/m8 */
            ModRM m = decode_modrm(h);
            set_rm8(h, &m, cond_true(h, op2 & 0x0F) ? 1 : 0);
            return 0;
        }
        switch (op2) {
        case 0x00: {                        /* VERR / VERW */
            ModRM m = decode_modrm(h);
            h->zf = (get_rm16(h, &m) != 0);
            h->cf = 0;
            return 0;
        }
        case 0xAF: {                        /* IMUL r16, r/m16 */
            ModRM m = decode_modrm(h);
            int32_t a = (int16_t)rd_r16(h, m.reg);
            int32_t b = (int16_t)get_rm16(h, &m);
            int32_t r = a * b;
            wr_r16(h, m.reg, (uint16_t)r);
            h->cf = h->of = (r != (int16_t)r);
            return 0;
        }
        case 0xB6: {                        /* MOVZX r16, r/m8 */
            ModRM m = decode_modrm(h);
            wr_r16(h, m.reg, (uint16_t)get_rm8(h, &m));
            return 0;
        }
        case 0xB7:                          /* MOVZX r16, r/m16 */
        case 0xBF: {                        /* MOVSX r16, r/m16 */
            ModRM m = decode_modrm(h);
            wr_r16(h, m.reg, get_rm16(h, &m));
            return 0;
        }
        case 0xBE: {                        /* MOVSX r16, r/m8 */
            ModRM m = decode_modrm(h);
            wr_r16(h, m.reg, (uint16_t)(int16_t)(int8_t)get_rm8(h, &m));
            return 0;
        }
        default:
            win16_log(h, "unknown 0f %02x at %04x:%04x", op2, h->cs, (uint16_t)(h->ip - 2));
            h->state = 2;
            return 0;
        }
    }

    default:
        win16_log(h, "unknown opcode %02x at %04x:%04x", op, h->cs, (uint16_t)(h->ip - 1));
        h->state = 2;
        return 0;
    }
    (void)rep;
    (void)i;
    return 0;
}
