/* DeskHLE - Windows 3.x API (KERNEL, USER, GDI) at a high level.
 *
 * Argument layout: PASCAL convention, so the first declared argument is the
 * deepest on the stack. A far pointer occupies two words with the offset at
 * the lower address (args[i]) and the segment at args[i+1]. A DWORD has its
 * low word at args[i]. Every entry lists the exact argument byte count: the
 * callee removes that many bytes.
 */
#include "hlew_int.h"
#include "win16_ordinals.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define W(i)  ((int)(uint16_t)args[i])
#define SP(i) ((int)(int16_t)args[i])
/* A 32-bit value pushed on the stack has its high word at the deeper address,
 * so for a far pointer args[i] is the segment and args[i+1] the offset. */
#define PSEG(i) ((uint16_t)args[i])
#define OFF(i) ((uint16_t)args[i + 1])
#define DW(i) ((uint32_t)(((uint32_t)(uint16_t)args[i] << 16) | (uint16_t)args[i + 1]))
#define RETL(v) do { uint32_t r_ = (uint32_t)(v); h->ax = (uint16_t)(r_ & 0xFFFF); h->dx = (uint16_t)(r_ >> 16); } while (0)
#define RETW(v) do { h->ax = (uint16_t)(v); } while (0)

static void pal_release(uint16_t obj);
static uint32_t pal_color(uint32_t c);
static void pal_realize_system(Hlew *h);
static void sys_pal_setup(void);

/* ------------------------------------------------------------ local heap
 *
 * In Windows 3.x protected mode a local handle is usable directly as a
 * selector, so LocalAlloc hands out real paragraphs of our flat memory.
 */
typedef struct { uint16_t para; uint16_t size; int used; } HeapBlock;
static HeapBlock heap[128];
static uint16_t heap_next = 0x7000;
static int heap_init;

/* Global memory: a block is a run of paragraphs in the upper half of the
 * 1 MiB space. GlobalLock returns a far pointer to it. The block table and
 * the next free paragraph live in the machine (h->gheap, h->gnext), so each
 * machine has its own heap. */
static uint16_t global_alloc(Hlew *h, uint32_t bytes) {
    int i;
    uint16_t paras;
    if (bytes > 0x70000u) return 0;
    if (!h->gnext) h->gnext = h->m.heap_start ? h->m.heap_start : 0x64C0;
    /* First fit in a block that was freed earlier. The game frees and
     * reallocates its screen buffers as it changes screens. */
    for (i = 0; i < 128; i++)
        if (!h->gheap[i].used && h->gheap[i].para && h->gheap[i].size >= bytes) {
            h->gheap[i].used = 1;
            if (h->trace)
                fprintf(stderr, "GlobalAlloc %u -> reuse %04x\n",
                        (unsigned)bytes, h->gheap[i].para);
            return h->gheap[i].para;
        }
    paras = (uint16_t)((bytes + 15) / 16 + 1);
    for (i = 0; i < 128; i++) if (!h->gheap[i].used) break;
    if (i >= 128) {
        if (h->trace) fprintf(stderr, "GlobalAlloc %u: block table full\n", (unsigned)bytes);
        return 0;
    }
    if ((uint32_t)h->gnext + paras >= 0xFFF0u) {
        if (h->trace)
            fprintf(stderr, "GlobalAlloc %u: no room at %04x\n", (unsigned)bytes, h->gnext);
        return 0;
    }
    h->gheap[i].used = 1;
    h->gheap[i].para = h->gnext;
    h->gheap[i].size = bytes;
    h->gnext = (uint16_t)(h->gnext + paras);
    if (h->trace)
        fprintf(stderr, "GlobalAlloc %u -> %04x (next %04x)\n",
                (unsigned)bytes, h->gheap[i].para, h->gnext);
    return h->gheap[i].para;
}
static GlobalBlock *global_block(Hlew *h, uint16_t para) {
    int i;
    for (i = 0; i < 128; i++)
        if (h->gheap[i].used && h->gheap[i].para == para) return &h->gheap[i];
    return NULL;
}

static uint16_t local_alloc(uint16_t bytes) {
    int i;
    uint16_t paras = (uint16_t)((bytes + 15) / 16 + 2);
    if (!heap_init) { memset(heap, 0, sizeof(heap)); heap_init = 1; }
    for (i = 0; i < 128; i++)
        if (!heap[i].used) {
            heap[i].used = 1;
            heap[i].para = heap_next;
            heap[i].size = paras;
            heap_next = (uint16_t)((heap_next + paras + 15) & 0xFFF0);
            if (heap_next < 0x7000 || heap_next + paras >= 0x8000) heap_next = 0x7000;
            return heap[i].para;
        }
    return 0;
}

/* ------------------------------------------------------------------- GDI */

/* A COLORREF from the program is 0x00BBGGRR; the framebuffer holds 0x00RRGGBB. */
static uint32_t colorref(uint32_t c) {
    return ((c & 0x0000FFu) << 16) | (c & 0x00FF00u) | ((c >> 16) & 0x0000FFu);
}

static uint32_t sys_color(int idx) {
    static const uint32_t table[16] = {
        0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xC0C0C0,
        0x808080, 0xFF0000, 0x00FF00, 0xFFFF00, 0x0000FF, 0xFF00FF, 0x00FFFF, 0xFFFFFF
    };
    if (idx < 0 || idx > 15) return 0xFFFFFF;
    return table[idx];
}

/* Fonts made by CreateFont. Stock fonts use 0x3200..0x3203; these use the
 * next four handles. The core has one built-in face, so a created font only
 * carries its size and weight. */
typedef struct { int height; int bold; int used; } FontObj;
static FontObj fonts[4];

static int api_SetBkMode(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    if (dc) dc->bk_mode = W(1);
    RETW(1);
    return 1;
}
static int api_SetBkColor(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint32_t old = dc ? dc->bk_color : 0;
    if (dc) dc->bk_color = pal_color(DW(1));
    RETL(old);
    return 1;
}
static int api_SetTextColor(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint32_t old = dc ? dc->text_color : 0;
    if (dc) dc->text_color = pal_color(DW(1));
    RETL(old);
    return 1;
}
static int api_MoveTo(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    if (dc) { dc->cur_x = SP(1); dc->cur_y = SP(2); }
    RETL(0);
    return 1;
}
static int api_LineTo(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    if (dc) {
        gdi_line(h, dc, dc->cur_x, dc->cur_y, SP(1), SP(2), dc->text_color);
        dc->cur_x = SP(1);
        dc->cur_y = SP(2);
    }
    RETW(1);
    return 1;
}
/* Rectangle(hdc, left, top, right, bottom): the interior in the brush, the
 * one pixel border in the pen. Tetris draws every block this way. */
static int api_Rectangle(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int l = SP(1), t = SP(2), r = SP(3), b = SP(4);
    if (dc && r > l && b > t) {
        gdi_fill(h, dc, l, t, r, b, dc->brush_color);
        gdi_fill(h, dc, l, t, r, t + 1, dc->pen_color);
        gdi_fill(h, dc, l, b - 1, r, b, dc->pen_color);
        gdi_fill(h, dc, l, t, l + 1, b, dc->pen_color);
        gdi_fill(h, dc, r - 1, t, r, b, dc->pen_color);
    }
    RETW(1);
    return 1;
}
static int api_Ellipse(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int l = SP(1), t = SP(2), r = SP(3), b = SP(4);
    if (dc) {
        int w = r - l, hh = b - t;
        int y, cx, cy, rx, ry;
        if (w <= 0 || hh <= 0) { gdi_fill(h, dc, l, t, l + 1, t + 1, dc->pen_color); RETW(1); return 1; }
        rx = w / 2; ry = hh / 2;
        cx = l + rx; cy = t + ry;
        for (y = t; y < b; y++) {
            int dy = y - cy;
            int span = (int)(rx * (1.0 - (double)(dy * dy) / (double)(ry * ry)) * 1.0);
            int dx = 0;
            /* integer approximation of the ellipse half width */
            while (dx * dx * ry * ry + dy * dy * rx * rx <= (long)rx * rx * ry * ry && dx <= rx) dx++;
            (void)span;
            gdi_fill(h, dc, cx - dx + 1, y, cx + dx, y + 1, dc->brush_color);
        }
        /* outline */
        for (y = t; y < b; y++) {
            int dy = y - cy, dx = 0;
            while (dx * dx * ry * ry + dy * dy * rx * rx <= (long)rx * rx * ry * ry && dx <= rx) dx++;
            gdi_fill(h, dc, cx - dx + 1, y, cx - dx + 2, y + 1, dc->pen_color);
            gdi_fill(h, dc, cx + dx - 1, y, cx + dx, y + 1, dc->pen_color);
        }
    }
    RETW(1);
    return 1;
}
/* RoundRect(hdc, l, t, r, b, w, h): a rectangle with elliptical corners.
 * Reversi draws its discs with this call, so it must fill and outline. */
static int api_RoundRect(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int l = SP(1), t = SP(2), r = SP(3), b = SP(4);
    int rw = SP(5) / 2, rh = SP(6) / 2;
    int y;

    if (!dc) { RETW(0); return 1; }
    if (r <= l || b <= t) { RETW(1); return 1; }
    if (rw < 0) rw = 0;
    if (rh < 0) rh = 0;
    if (rw > (r - l) / 2) rw = (r - l) / 2;
    if (rh > (b - t) / 2) rh = (b - t) / 2;
    for (y = t; y < b; y++) {
        int inset = 0;
        if (rh > 0 && (y < t + rh || y >= b - rh)) {
            int dy = (y < t + rh) ? (t + rh - 1 - y) : (y - (b - rh));
            while (inset < rw &&
                   (long)(rw - inset) * (rw - inset) * rh * rh +
                   (long)dy * dy * rw * rw > (long)rw * rw * rh * rh)
                inset++;
        }
        gdi_fill(h, dc, l + inset, y, r - inset, y + 1, dc->brush_color);
        gdi_fill(h, dc, l + inset, y, l + inset + 1, y + 1, dc->pen_color);
        gdi_fill(h, dc, r - inset - 1, y, r - inset, y + 1, dc->pen_color);
    }
    gdi_fill(h, dc, l + rw, t, r - rw, t + 1, dc->pen_color);
    gdi_fill(h, dc, l + rw, b - 1, r - rw, b, dc->pen_color);
    RETW(1);
    return 1;
}
static int api_PatBlt(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int x = SP(1), y = SP(2), w = SP(3), hh = SP(4);
    uint32_t col;
    if (!dc) { RETW(0); return 1; }
    col = dc->brush_color;
    if (dc->pat > 0) {
        GdiBmp *b = &h->bmp[dc->pat - 1];
        int yy, xx;
        for (yy = 0; yy < hh; yy++)
            for (xx = 0; xx < w; xx++) {
                int sx = xx % (b->w ? b->w : 1), sy = yy % (b->h ? b->h : 1);
                uint32_t c = col;
                if (b->bits && b->w) {
                    int bit = b->bits[sy * b->stride + sx / 8] & (0x80 >> (sx & 7));
                    c = bit ? 0x000000u : 0xFFFFFFu;
                }
                gdi_fill(h, dc, x + xx, y + yy, x + xx + 1, y + yy + 1, c);
            }
    } else {
        gdi_fill(h, dc, x, y, x + w, y + hh, col);
    }
    RETW(1);
    return 1;
}
static int api_TextOut(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int x = SP(1), y = SP(2);
    int n = W(5);
    char buf[256];
    if (n > 255) n = 255;
    if (dc) {
        mem_copyout(h, PSEG(3), OFF(3), buf, n);
        buf[n] = 0;
        /* OPAQUE text also fills the character cells with the background
         * colour; several programs use that instead of a rectangle. */
        if (dc->bk_mode == 2) {
            int w = gdi_text_dc_width(dc, buf);
            gdi_fill(h, dc, x, y, x + w, y + 16 * gdi_font_scale(dc), dc->bk_color);
        }
        gdi_text(h, dc, x, y, buf, dc->text_color, 0);
    }
    RETW(1);
    return 1;
}
/* Stock objects keep their own colours. A program can create a brush and
 * select a stock brush of the same small index later; sharing one colour
 * table made the created brush take the stock colour (Reversi drew black
 * and white discs after it selected LTGRAY and DKGRAY). */
static uint32_t stock_brush_color(int idx)
{
    static const uint32_t brushes[6] = {0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0x000000, 0xFFFFFF};
    return idx >= 0 && idx < 6 ? brushes[idx] : 0xFFFFFFu;
}
static uint32_t stock_pen_color(int idx)
{
    static const uint32_t pens[3] = {0xFFFFFF, 0x000000, 0x000000};
    return idx >= 0 && idx < 3 ? pens[idx] : 0x000000u;
}
static int api_SelectObject(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint16_t obj = (uint16_t)args[1];
    uint16_t old = 0;
    if (dc) {
        if (obj >= 0x3000 && obj < 0x3008) {
            old = dc->brush;
            dc->brush = obj;
            dc->brush_color = stock_brush_color(obj - 0x3000);
            dc->pat = 0;
        } else if (obj >= 0x3100 && obj < 0x3104) {
            old = dc->pen;
            dc->pen = obj;
            dc->pen_color = stock_pen_color(obj - 0x3100);
        } else if (obj >= 0x3200 && obj < 0x3208) {
            old = dc->font;
            dc->font = obj;
            if (obj >= 0x3204 && fonts[obj - 0x3204].used) {
                dc->font_height = fonts[obj - 0x3204].height;
                dc->font_bold = fonts[obj - 0x3204].bold;
            } else {
                dc->font_height = 16;
                dc->font_bold = 0;
            }
        } else if (obj >= 0x2000 && obj < 0x2010) {
            old = dc->brush;
            dc->brush = obj;
            dc->brush_color = h->brush_color[obj & 0x0F];
            dc->pat = h->brush_pat[obj & 0x0F];
        } else if (obj >= 0x4000 && obj < 0x4010) {
            old = dc->pen;
            dc->pen = obj;
            dc->pen_color = h->pen_color[obj - 0x4000];
        } else if (obj >= 0x6000 && obj < 0x6040) {
            old = dc->bmp ? (uint16_t)(0x6000 + dc->bmp - 1) : 0;
            dc->bmp = (obj - 0x6000) + 1;
        }
    }
    RETW(old);
    return 1;
}
/* CreateDIBitmap: convert a packed DIB (with its palette) to the core's
 * 32-bit top-down bitmap, so BitBlt and the window painter can use it. */
static int api_CreateDIBitmap(Hlew *h, uint16_t *args) {
    uint16_t hdr_seg = PSEG(1), hdr_off = OFF(1);
    uint16_t bmi_seg = PSEG(7), bmi_off = OFF(7);
    uint16_t bits_seg = PSEG(5), bits_off = OFF(5);
    uint32_t fdwInit = DW(3);
    uint32_t biSize = mem_r32(h, hdr_seg, hdr_off);
    int32_t w = (int32_t)mem_r32(h, hdr_seg, (uint16_t)(hdr_off + 4));
    int32_t hh = (int32_t)mem_r32(h, hdr_seg, (uint16_t)(hdr_off + 8));
    int bpp = mem_r16(h, hdr_seg, (uint16_t)(hdr_off + 14));
    uint32_t comp = mem_r32(h, hdr_seg, (uint16_t)(hdr_off + 16));
    uint32_t clrUsed = mem_r32(h, hdr_seg, (uint16_t)(hdr_off + 32));
    int topdown = hh < 0;
    int aw = w < 0 ? -w : w, ah = hh < 0 ? -hh : hh;
    int id, x, y, i;
    int src_stride;
    uint32_t pal[256];
    uint8_t *dst;

    if (aw <= 0 || ah <= 0 || aw > 2048 || ah > 2048 || comp != 0) { RETW(0); return 1; }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) { RETW(0); return 1; }
    for (id = 0; id < 64; id++) if (!h->bmp[id].w) break;
    if (id >= 64) { RETW(0); return 1; }
    dst = (uint8_t *)calloc(1, (size_t)aw * (size_t)ah * 4);
    if (!dst) { RETW(0); return 1; }
    h->bmp[id].w = aw;
    h->bmp[id].h = ah;
    h->bmp[id].bpp = 32;
    h->bmp[id].stride = aw * 4;
    h->bmp[id].topdown = 1;
    h->bmp[id].bits = dst;

    for (i = 0; i < 256; i++) pal[i] = 0;
    if (bpp <= 8) {
        int ncolors = clrUsed ? (int)clrUsed : (1 << bpp);
        if (ncolors > 256) ncolors = 256;
        for (i = 0; i < ncolors; i++) {
            uint8_t b = mem_r8(h, bmi_seg, (uint16_t)(bmi_off + biSize + i * 4));
            uint8_t g = mem_r8(h, bmi_seg, (uint16_t)(bmi_off + biSize + i * 4 + 1));
            uint8_t r = mem_r8(h, bmi_seg, (uint16_t)(bmi_off + biSize + i * 4 + 2));
            pal[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
    if (!(fdwInit & 4)) { RETW((uint16_t)(0x6000 + id)); return 1; }

    src_stride = ((aw * bpp + 31) / 32) * 4;
    for (y = 0; y < ah; y++) {
        int sy = topdown ? y : ah - 1 - y;
        for (x = 0; x < aw; x++) {
            uint32_t c = 0;
            uint16_t so = (uint16_t)(bits_off + sy * src_stride);
            switch (bpp) {
            case 1: {
                uint8_t v = mem_r8(h, bits_seg, (uint16_t)(so + (x >> 3)));
                c = pal[(v >> (7 - (x & 7))) & 1];
                break;
            }
            case 4: {
                uint8_t v = mem_r8(h, bits_seg, (uint16_t)(so + (x >> 1)));
                c = pal[(x & 1) ? (v & 15) : (v >> 4)];
                break;
            }
            case 8:
                c = pal[mem_r8(h, bits_seg, (uint16_t)(so + x))];
                break;
            case 24: {
                uint8_t b = mem_r8(h, bits_seg, (uint16_t)(so + x * 3));
                uint8_t g = mem_r8(h, bits_seg, (uint16_t)(so + x * 3 + 1));
                uint8_t r = mem_r8(h, bits_seg, (uint16_t)(so + x * 3 + 2));
                c = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
                break;
            }
            default: {
                uint8_t b = mem_r8(h, bits_seg, (uint16_t)(so + x * 4));
                uint8_t g = mem_r8(h, bits_seg, (uint16_t)(so + x * 4 + 1));
                uint8_t r = mem_r8(h, bits_seg, (uint16_t)(so + x * 4 + 2));
                c = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
                break;
            }
            }
            dst[(size_t)y * aw * 4 + (size_t)x * 4 + 0] = (uint8_t)(c & 0xFF);
            dst[(size_t)y * aw * 4 + (size_t)x * 4 + 1] = (uint8_t)((c >> 8) & 0xFF);
            dst[(size_t)y * aw * 4 + (size_t)x * 4 + 2] = (uint8_t)((c >> 16) & 0xFF);
            dst[(size_t)y * aw * 4 + (size_t)x * 4 + 3] = 0xFF;
        }
    }
    RETW((uint16_t)(0x6000 + id));
    return 1;
}
static int api_CreateBitmap(Hlew *h, uint16_t *args) {
    win16_log(h, "CreateBitmap w=%d h=%d planes=%d bits=%d lp=%04x:%04x", W(0), W(1), W(2), W(3), PSEG(4), OFF(4));
    int w = W(0), hh = W(1), planes = W(2), bpp = W(3);
    int stride, i, id;
    (void)planes;
    if (w <= 0 || hh <= 0 || w > 1024 || hh > 1024) { RETW(0); return 1; }
    stride = ((w * (bpp ? bpp : 1) + 15) / 16) * 2;
    for (id = 0; id < 64; id++) if (!h->bmp[id].w) break;
    if (id >= 64) { RETW(0); return 1; }
    h->bmp[id].w = w;
    h->bmp[id].h = hh;
    h->bmp[id].bpp = bpp ? bpp : 1;
    h->bmp[id].stride = stride;
    h->bmp[id].topdown = 0;
    if (h->bmp[id].bpp == 8) {
        /* A created 8 bit bitmap has no colour table: draw it as grey. */
        for (i = 0; i < 256; i++) h->bmp[id].pal[i] = ((uint32_t)i << 16) | ((uint32_t)i << 8) | (uint32_t)i;
    }
    h->bmp[id].bits = (uint8_t *)calloc(1, (size_t)(stride * hh));
    if (OFF(4) && PSEG(4) && h->bmp[id].bits) {
        for (i = 0; i < hh; i++)
            mem_copyout(h, PSEG(4), (uint16_t)(OFF(4) + i * stride),
                        h->bmp[id].bits + i * stride, stride);
    }
    RETW((uint16_t)(0x6000 + id));
    return 1;
}
/* The brush keeps its own copy of the pattern bitmap: programs delete the
 * bitmap right after CreatePatternBrush. */
static int api_CreatePatternBrush(Hlew *h, uint16_t *args) {
    uint16_t hbmp = (uint16_t)args[0];
    win16_log(h, "CreatePatternBrush bmp=%04x", hbmp);
    int id, src = -1, dst = -1;
    for (id = 0; id < 16; id++) if (!h->brush_used[id]) break;
    if (id >= 16) { RETW(0); return 1; }
    h->brush_used[id] = 1;
    h->brush_pat[id] = 0;
    h->brush_color[id] = 0x008080u;
    if (hbmp >= 0x4000 && hbmp < 0x4010) src = hbmp & 0x0F;
    else if (hbmp >= 0x6000 && hbmp < 0x6040) src = hbmp & 0x3F;
    if (src >= 0) for (dst = 0; dst < 16; dst++) if (!h->bmp[dst].w) break;
    if (src >= 0 && dst < 16 && h->bmp[src].w > 0 && h->bmp[src].bits) {
        GdiBmp *s = &h->bmp[src], *d = &h->bmp[dst];
        *d = *s;
        d->bits = (uint8_t *)malloc((size_t)(s->stride * s->h));
        if (d->bits) {
            memcpy(d->bits, s->bits, (size_t)(s->stride * s->h));
            h->brush_pat[id] = dst + 1;
        } else {
            memset(d, 0, sizeof(*d));
        }
    }
    RETW((uint16_t)(0x2000 + id));
    return 1;
}
static int api_CreateSolidBrush(Hlew *h, uint16_t *args) {
    int id;
    for (id = 0; id < 16; id++) if (!h->brush_used[id]) break;
    if (id >= 16) { RETW(0); return 1; }
    h->brush_used[id] = 1;
    h->brush_pat[id] = 0;
    h->brush_color[id] = pal_color(DW(0));
    RETW((uint16_t)(0x2000 + id));
    return 1;
}
static int api_CreatePen(Hlew *h, uint16_t *args) {
    int id;
    (void)args;
    for (id = 0; id < 16; id++) if (!h->pen_color[id]) break;
    if (id >= 16) { RETW(0); return 1; }
    h->pen_color[id] = pal_color(DW(2));
    RETW((uint16_t)(0x4000 + id));
    return 1;
}
static int api_DeleteObject(Hlew *h, uint16_t *args) {
    uint16_t obj = (uint16_t)args[0];
    if (obj >= 0x6000 && obj < 0x6040) {
        int id = obj - 0x6000;
        if (h->bmp[id].bits) free(h->bmp[id].bits);
        memset(&h->bmp[id], 0, sizeof(GdiBmp));
    }
    if (obj >= 0x4000 && obj < 0x4000 + 16) {
        h->pen_color[obj - 0x4000] = 0;     /* a pen, not a bitmap */
    }
    if (obj >= 0x3204 && obj < 0x3208) {
        fonts[obj - 0x3204].used = 0;
    }
    pal_release(obj);
    if (obj >= 0x2000 && obj < 0x2010) {
        int id = obj - 0x2000;
        if (h->brush_pat[id] > 0 && h->brush_pat[id] <= 16) {
            GdiBmp *b = &h->bmp[h->brush_pat[id] - 1];
            if (b->bits) free(b->bits);
            memset(b, 0, sizeof(*b));
        }
        h->brush_pat[id] = 0;
        h->brush_used[id] = 0;
    }
    RETW(1);
    return 1;
}
static int api_GetDeviceCaps(Hlew *h, uint16_t *args) {
    int idx = W(1), v = 0;
    switch (idx) {
    case 0: v = 0x0100; break;
    case 2: v = 1; break;
    case 4: v = 169; break;
    case 6: v = 127; break;
    case 8: v = h->screen_w; break;
    case 10: v = h->screen_h; break;
    case 12: v = 8; break;
    case 14: v = 1; break;
    case 16: v = 16; break;
    case 18: v = 16; break;
    case 22: v = 4; break;
    case 24: v = 256; break;
    case 38: v = 0x0101; break;  /* RC_BITBLT and RC_PALETTE: a 256 colour display */
    case 40: v = 36; break;
    case 42: v = 36; break;
    case 44: v = 36; break;
    case 104: v = 256; break;    /* SIZEPALETTE */
    case 106: v = 20; break;     /* NUMRESERVED */
    case 108: v = 8; break;      /* COLORRES: bits per pixel */
    case 88: v = 96; break;
    case 90: v = 96; break;
    default: v = 0; break;
    }
    RETW(v);
    return 1;
}
/* --------------------------------------------------------------- palettes
 * A palette holds 256 colour entries. The screen here is drawn in true
 * colour, so a palette does not change the pixels of the desktop, but the
 * test program reads its entries back and needs them to stay consistent. */
#define HLEW_PALS 8
#define HPAL_BASE 0x9000
typedef struct { int used; int n; uint32_t e[256]; } PalObj;
static PalObj pals[HLEW_PALS];
static uint32_t sys_pal[256];
static int sys_pal_init, sys_pal_use = 1;

static PalObj *pal_find(uint16_t h) {
    int i = (int)(h - HPAL_BASE);
    if (h < HPAL_BASE || i >= HLEW_PALS || !pals[i].used) return NULL;
    return &pals[i];
}
/* A colour value may name a palette entry (PALETTEINDEX) instead of an RGB
 * triple. The entry is looked up in the system palette, which RealizePalette
 * fills from the program's palette. */
static uint32_t pal_color(uint32_t c) {
    if (c & 0x01000000u) return c & 0x01FFFFFFu;  /* keep the index for GDI */
    return colorref(c);
}
/* The colour an index stands for now. GDI calls this for every pixel that was
 * drawn with PALETTEINDEX. */
uint32_t pal_index_rgb(Hlew *h, int index) {
    (void)h;
    sys_pal_setup();
    return sys_pal[index & 0xFF];
}
/* Recolor the pixels that came from a palette entry, so a palette change shows
 * without a repaint, as on a 256 colour display. */
static void pal_remap(Hlew *h) {
    int i, n = h->screen_w * h->screen_h;
    for (i = 0; i < n; i++) {
        if (h->fb_idx[i] != 0xFF)
            h->fb[i] = 0xFF000000u | (sys_pal[h->fb_idx[i]] & 0x00FFFFFFu);
    }
    h->dirty = 1;
    ui_compose(h);
}
static void pal_realize_system(Hlew *h) {
    int i, k;
    for (i = 0; i < HLEW_DCS; i++) {
        Dc *dc = &h->dc[i];
        PalObj *p;
        if (!dc->used || !dc->pal) continue;
        p = pal_find(dc->pal);
        if (!p) continue;
        sys_pal_setup();
        for (k = 0; k < p->n && k < 256; k++) sys_pal[k] = p->e[k];
        break;
    }
}
static void pal_release(uint16_t obj) {
    if (obj >= HPAL_BASE && obj < HPAL_BASE + HLEW_PALS)
        pals[obj - HPAL_BASE].used = 0;
}
static void sys_pal_setup(void) {
    int i;
    if (sys_pal_init) return;
    sys_pal_init = 1;
    for (i = 0; i < 256; i++) {
        /* The shape of the standard 256 colour palette: a 3-3-2 ramp. */
        int r = ((i >> 5) & 7) * 255 / 7;
        int g = ((i >> 2) & 7) * 255 / 7;
        int b = (i & 3) * 255 / 3;
        sys_pal[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
}
static void put_pal_entry(Hlew *h, uint16_t seg, uint16_t off, uint32_t rgb) {
    mem_w8(h, seg, off, (uint8_t)((rgb >> 16) & 0xFF));
    mem_w8(h, seg, (uint16_t)(off + 1), (uint8_t)((rgb >> 8) & 0xFF));
    mem_w8(h, seg, (uint16_t)(off + 2), (uint8_t)(rgb & 0xFF));
    mem_w8(h, seg, (uint16_t)(off + 3), 0);
}
static uint32_t get_pal_entry(Hlew *h, uint16_t seg, uint16_t off) {
    return ((uint32_t)mem_r8(h, seg, off) << 16) |
           ((uint32_t)mem_r8(h, seg, (uint16_t)(off + 1)) << 8) |
           mem_r8(h, seg, (uint16_t)(off + 2));
}

/* CreatePalette(lpLogPalette): the call keeps the entries for later reads. */
static int api_CreatePalette(Hlew *h, uint16_t *args) {
    int n = mem_r16(h, PSEG(0), (uint16_t)(OFF(0) + 2));
    int i, k;
    if (n < 0) n = 0;
    if (n > 256) n = 256;
    for (i = 0; i < HLEW_PALS; i++) {
        if (pals[i].used) continue;
        pals[i].used = 1;
        pals[i].n = n;
        for (k = 0; k < n; k++)
            pals[i].e[k] = get_pal_entry(h, PSEG(0), (uint16_t)(OFF(0) + 4 + k * 4));
        RETW((uint16_t)(HPAL_BASE + i));
        return 1;
    }
    RETW(0);
    return 1;
}
static int api_GetPaletteEntries(Hlew *h, uint16_t *args) {
    PalObj *p = pal_find((uint16_t)W(0));
    int start = W(1), count = W(2), k;
    if (!p || start < 0 || start >= p->n) { RETW(0); return 1; }
    if (count > p->n - start) count = p->n - start;
    for (k = 0; k < count; k++)
        put_pal_entry(h, PSEG(3), (uint16_t)(OFF(3) + k * 4), p->e[start + k]);
    RETW((uint16_t)count);
    return 1;
}
static int api_SetPaletteEntries(Hlew *h, uint16_t *args) {
    PalObj *p = pal_find((uint16_t)W(0));
    int start = W(1), count = W(2), k;
    if (!p || start < 0 || start >= p->n) { RETW(0); return 1; }
    if (count > p->n - start) count = p->n - start;
    for (k = 0; k < count; k++)
        p->e[start + k] = get_pal_entry(h, PSEG(3), (uint16_t)(OFF(3) + k * 4));
    pal_realize_system(h);
    pal_remap(h);
    RETW((uint16_t)count);
    return 1;
}
static int api_AnimatePalette(Hlew *h, uint16_t *args) {
    PalObj *p = pal_find((uint16_t)W(0));
    int start = W(1), count = W(2), k;
    if (!p || start < 0 || start >= p->n) { RETW(0); return 1; }
    if (count > p->n - start) count = p->n - start;
    for (k = 0; k < count; k++)
        p->e[start + k] = get_pal_entry(h, PSEG(3), (uint16_t)(OFF(3) + k * 4));
    pal_realize_system(h);
    pal_remap(h);
    RETW(1);
    return 1;
}
static int api_ResizePalette(Hlew *h, uint16_t *args) {
    PalObj *p = pal_find((uint16_t)W(0));
    int n = W(1);
    if (!p) { RETW(0); return 1; }
    if (n < 0) n = 0;
    if (n > 256) n = 256;
    p->n = n;
    RETW(1);
    return 1;
}
static int api_GetNearestPaletteIndex(Hlew *h, uint16_t *args) {
    PalObj *p = pal_find((uint16_t)W(0));
    uint32_t c = DW(1), best = 0xFFFFFFFFu;
    int i, idx = 0;
    if (!p || p->n <= 0) { RETW(0); return 1; }
    for (i = 0; i < p->n; i++) {
        uint32_t e = p->e[i];
        uint32_t dr = ((e >> 16) & 0xFF) - ((c >> 16) & 0xFF);
        uint32_t dg = ((e >> 8) & 0xFF) - ((c >> 8) & 0xFF);
        uint32_t db = (e & 0xFF) - (c & 0xFF);
        uint32_t d = dr * dr + dg * dg + db * db;
        if (d < best) { best = d; idx = i; }
    }
    RETW((uint16_t)idx);
    return 1;
}
static int api_SelectPalette(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)W(0));
    uint16_t old = dc ? dc->pal : 0;
    if (dc) dc->pal = (uint16_t)W(1);
    RETW(old);
    return 1;
}
static int api_RealizePalette(Hlew *h, uint16_t *args) {
    (void)args;
    pal_realize_system(h);
    pal_remap(h);
    RETW(0);
    return 1;
}
/* GetSystemPaletteEntries(hdc, iStart, cEntries, lpEntries). */
static int api_GetSystemPaletteEntries(Hlew *h, uint16_t *args) {
    int start = W(1), count = W(2), k;
    sys_pal_setup();
    if (start < 0 || start >= 256) { RETW(0); return 1; }
    if (count > 256 - start) count = 256 - start;
    for (k = 0; k < count; k++)
        put_pal_entry(h, PSEG(3), (uint16_t)(OFF(3) + k * 4), sys_pal[start + k]);
    RETW((uint16_t)count);
    return 1;
}
static int api_SetSystemPaletteUse(Hlew *h, uint16_t *args) {
    int old = sys_pal_use;
    (void)h;
    sys_pal_use = W(1);
    RETW((uint16_t)old);
    return 1;
}
static int api_GetSystemPaletteUse(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETW((uint16_t)sys_pal_use);
    return 1;
}
static int api_UpdateColors(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_RealizeDefaultPalette(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }

static int api_SetMapMode(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETW(1);                    /* MM_TEXT, the only mode here */
    return 1;
}
static int api_GetStockObject(Hlew *h, uint16_t *args) {
    int idx = W(0);
    win16_log(h, "GetStockObject idx=%d -> %04x", idx, (uint16_t)(0x3000 + idx));
    if (idx >= 0 && idx < 6) {
        h->brush_used[idx] = 1;   /* keep created brushes off these handles */
        RETW((uint16_t)(0x3000 + idx));
        return 1;
    }
    if (idx >= 6 && idx <= 8) { RETW((uint16_t)(0x3100 + (idx - 6))); return 1; }
    if (idx >= 10 && idx <= 13) { RETW((uint16_t)(0x3200 + (idx - 10))); return 1; }
    RETW((uint16_t)(0x3000));
    return 1;
}
static int api_GetTextExtent(Hlew *h, uint16_t *args) {
    int n = W(3);
    char buf[512];
    int w;
    if (n > 511) n = 511;
    mem_copyout(h, PSEG(1), OFF(1), buf, n);
    buf[n] = 0;
    w = gdi_text_width(buf, 0);
    RETL((uint32_t)(((uint32_t)16 << 16) | (uint32_t)(uint16_t)w));
    return 1;
}
/* TEXTMETRIC is 32 bytes in Windows 3.1: 11 words followed by nine bytes.
 * Do not write more than that: programs size their buffer to this struct and
 * a longer write lands on the caller's stack frame. */
static int api_GetTextMetrics(Hlew *h, uint16_t *args) {
    uint8_t tm[32];
    memset(tm, 0, sizeof(tm));
    tm[0] = 16;                 /* tmHeight */
    tm[2] = 12;                 /* tmAscent */
    tm[4] = 4;                  /* tmDescent */
    tm[6] = 0;                  /* tmInternalLeading */
    tm[8] = 0;                  /* tmExternalLeading */
    tm[10] = 8;                 /* tmAveCharWidth */
    tm[12] = 8;                 /* tmMaxCharWidth */
    tm[14] = 400 & 0xFF;        /* tmWeight = 400 */
    tm[15] = (400 >> 8) & 0xFF;
    tm[16] = 0;                 /* tmOverhang */
    tm[18] = 96;                /* tmDigitizedAspectX */
    tm[20] = 96;                /* tmDigitizedAspectY */
    tm[22] = 32;                /* tmFirstChar */
    tm[23] = 127;               /* tmLastChar */
    tm[24] = 127;               /* tmDefaultChar */
    tm[25] = 32;                /* tmBreakChar */
    tm[26] = 0;                 /* tmItalic */
    tm[27] = 0;                 /* tmUnderlined */
    tm[28] = 0;                 /* tmStruckOut */
    tm[29] = 0x31;              /* tmPitchAndFamily: FF_MODERN | FIXED_PITCH */
    tm[30] = 0;                 /* tmCharSet: ANSI */
    mem_copyin(h, PSEG(1), OFF(1), tm, sizeof(tm));
    RETW(1);
    return 1;
}
static int api_UnrealizeObject(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_GetBkColor(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    RETL(dc ? dc->bk_color : 0xFFFFFF);
    return 1;
}
static int api_GetTextColor(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    RETL(dc ? dc->text_color : 0);
    return 1;
}

/* A memory DC has no window: it draws into its selected bitmap, or into the
 * screen when no bitmap is selected. Programs build a picture there and copy
 * it to the window with BitBlt. */
uint16_t ui_create_mem_dc(Hlew *h) {
    int i;
    for (i = 0; i < HLEW_DCS; i++) {
        Dc *dc;
        if (h->dc[i].used) continue;
        dc = &h->dc[i];
        memset(dc, 0, sizeof(*dc));
        dc->used = 1;
        dc->hdc = h->next_hdc++;
        dc->hwnd = 0;
        dc->ox = 0;
        dc->oy = 0;
        dc->clip.left = 0;
        dc->clip.top = 0;
        dc->clip.right = (int16_t)h->screen_w;
        dc->clip.bottom = (int16_t)h->screen_h;
        dc->text_color = 0x00000000u;
        dc->bk_color = 0x00FFFFFFu;
        dc->bk_mode = 2;
        dc->brush = 0x3000;
        dc->brush_color = 0xFFFFFFu;
        dc->pen = 0x3100;
        dc->pen_color = 0x000000u;
        return dc->hdc;
    }
    return 0;
}

static int api_CreateCompatibleDC(Hlew *h, uint16_t *args) {
    (void)args;
    RETW(ui_create_mem_dc(h));
    return 1;
}
static int api_DeleteDC(Hlew *h, uint16_t *args) {
    ui_release_dc(h, (uint16_t)args[0]);
    RETW(1);
    return 1;
}
static int api_CreateCompatibleBitmap(Hlew *h, uint16_t *args) {
    int w = W(1), hh = W(2), id;
    size_t stride;
    if (w <= 0 || hh <= 0 || w > 2048 || hh > 2048) { RETW(0); return 1; }
    for (id = 0; id < 64; id++) if (!h->bmp[id].w) break;
    if (id >= 64) { RETW(0); return 1; }
    stride = (size_t)w * 4;
    h->bmp[id].w = w;
    h->bmp[id].h = hh;
    h->bmp[id].bpp = 32;
    h->bmp[id].stride = (int)stride;
    h->bmp[id].topdown = 0;
    h->bmp[id].bits = (uint8_t *)calloc(1, stride * (size_t)hh);
    if (!h->bmp[id].bits) { memset(&h->bmp[id], 0, sizeof(GdiBmp)); RETW(0); return 1; }
    RETW((uint16_t)(0x6000 + id));
    return 1;
}
static int api_GetNearestColor(Hlew *h, uint16_t *args) {
    RETL(DW(1) & 0xFFFFFFu);
    return 1;
}
/* Copy a rectangle between two DCs. The common raster operations are
 * supported; anything else falls back to a plain copy. */
static int api_BitBlt(Hlew *h, uint16_t *args) {
    Dc *dst = ui_dc(h, (uint16_t)args[0]);
    Dc *src = ui_dc(h, (uint16_t)args[5]);
    int x = SP(1), y = SP(2), cx = SP(3), cy = SP(4);
    int sx = SP(6), sy = SP(7);
    uint32_t rop = DW(8);
    int i, j;

    if (getenv("HLEW_BLT"))
        win16_log(h, "BitBlt dst=%04x %d,%d %dx%d src=%04x %d,%d rop=%08lx",
                  (uint16_t)args[0], x, y, cx, cy, (uint16_t)args[5], sx, sy,
                  (unsigned long)rop);
    if (!dst) { RETW(0); return 1; }
    if (cx < 0) { x += cx; cx = -cx; }
    if (cy < 0) { y += cy; cy = -cy; }
    if (cx > 2048) cx = 2048;
    if (cy > 2048) cy = 2048;
    for (j = 0; j < cy; j++) {
        for (i = 0; i < cx; i++) {
            uint32_t s = src ? gdi_dc_px(h, src, sx + i, sy + j) : 0xFFFFFFu;
            uint32_t d = gdi_dc_px(h, dst, x + i, y + j);
            if (s == 0xFFFFFFFFu) continue;   /* outside the source bitmap */
            uint32_t o;
            switch (rop) {
            case 0x00000042u: o = 0x000000u; break;              /* BLACKNESS */
            case 0x00FF0062u: o = 0xFFFFFFu; break;              /* WHITENESS */
            case 0x00550009u: o = ~d & 0xFFFFFFu; break;         /* DSTINVERT */
            case 0x00330008u: o = ~s & 0xFFFFFFu; break;         /* NOTSRCCOPY */
            case 0x008800C6u: o = s & d; break;                  /* SRCAND */
            case 0x00EE0086u: o = s | d; break;                  /* SRCPAINT */
            case 0x00F00021u: o = dst->brush_color; break;       /* PATCOPY */
            default: o = s; break;                               /* SRCCOPY */
            }
            gdi_dc_put(h, dst, x + i, y + j, o);
        }
    }
    RETW(1);
    return 1;
}
static int api_FillRect(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint16_t br = (uint16_t)args[3];
    int l = (int16_t)mem_r16(h, PSEG(1), OFF(1));
    int t = (int16_t)mem_r16(h, PSEG(1), (uint16_t)(OFF(1) + 2));
    int r = (int16_t)mem_r16(h, PSEG(1), (uint16_t)(OFF(1) + 4));
    int b = (int16_t)mem_r16(h, PSEG(1), (uint16_t)(OFF(1) + 6));
    uint32_t col = 0xFFFFFFu;
    if (br >= 0x2000 && br < 0x2010) col = h->brush_color[br & 0x0F];
    else if (br >= 0x3000 && br < 0x3008) col = h->brush_color[br - 0x3000];
    if (dc) gdi_fill(h, dc, l, t, r, b, col);
    RETW(1);
    return 1;
}
static int api_GlobalReAlloc(Hlew *h, uint16_t *args) {
    GlobalBlock *b = global_block(h, (uint16_t)args[0]);
    uint32_t n = DW(1);
    if (!b) { RETW(0); return 1; }
    b->size = n;
    RETW(b->para);
    return 1;
}
static int api_GlobalHandle(Hlew *h, uint16_t *args) {
    GlobalBlock *b = global_block(h, (uint16_t)args[0]);
    RETW(b ? b->para : 0);
    return 1;
}
static int api_LocalReAlloc(Hlew *h, uint16_t *args) {
    int i, paras = (int)((DW(1) + 15u) / 16u + 2u);
    (void)h;
    for (i = 0; i < 64; i++)
        if (heap[i].used && heap[i].para == (uint16_t)args[0]) { heap[i].size = (uint16_t)paras; break; }
    RETW((uint16_t)args[0]);
    return 1;
}
static int api_GlobalAlloc(Hlew *h, uint16_t *args) {
    uint16_t flags = (uint16_t)W(0);
    uint16_t para = global_alloc(h, DW(1));
    (void)h;
    if (flags & 2) RETW(para);
    else RETL(para ? ((uint32_t)para << 16) : 0);
    return 1;
}
static int api_GlobalLock(Hlew *h, uint16_t *args) {
    GlobalBlock *b = global_block(h, (uint16_t)args[0]);
    (void)h;
    RETL(b ? ((uint32_t)b->para << 16) : 0);
    return 1;
}
static int api_GlobalUnlock(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_GlobalSize(Hlew *h, uint16_t *args) {
    GlobalBlock *b = global_block(h, (uint16_t)args[0]);
    (void)h;
    RETL(b ? b->size : 0);
    return 1;
}
static int api_GlobalFree(Hlew *h, uint16_t *args) {
    GlobalBlock *b = global_block(h, (uint16_t)args[0]);
    if (h->trace)
        fprintf(stderr, "GlobalFree %04x -> %s\n", (unsigned)(uint16_t)args[0],
                b ? "ok" : "no such block");
    if (b) b->used = 0;
    RETW(0);
    return 1;
}
static int api_GetModuleFileName(Hlew *h, uint16_t *args) {
    char name[64];
    int n, cap = W(4);
    snprintf(name, sizeof(name), "%s.EXE", h->module_name);
    n = (int)strlen(name);
    if (cap <= 0) { RETW(0); return 1; }
    if (n > cap - 1) n = cap - 1;
    mem_copyin(h, PSEG(2), OFF(2), name, (size_t)n);
    mem_w8(h, PSEG(2), (uint16_t)(OFF(2) + n), 0);
    RETW((uint16_t)n);
    return 1;
}
static int api_GetDOSEnvironment(Hlew *h, uint16_t *args) {
    uint16_t para = global_alloc(h, 16);
    (void)args;
    if (para) mem_w8(h, para, 0, 0);
    RETL(para ? ((uint32_t)para << 16) : 0);
    return 1;
}
/* ------------------------------------------------------------- file I/O */

static int api__lopen(Hlew *h, uint16_t *args) {
    char path[256];
    int mode = W(2);
    int fd;
    mem_cstr(h, PSEG(0), OFF(0), path, sizeof(path));
    /* _lopen opens an existing file. A write handle must not truncate it. */
    fd = fileio_open(h, path, mode == 0 ? 0 : 2);
    RETW((uint16_t)fd);
    return 1;
}
static int api__lcreat(Hlew *h, uint16_t *args) {
    char path[256];
    int fd;
    mem_cstr(h, PSEG(0), OFF(0), path, sizeof(path));
    fd = fileio_open(h, path, 1);
    RETW((uint16_t)fd);
    return 1;
}
static int api__lread(Hlew *h, uint16_t *args) {
    int fd = W(0), n = W(3);
    char *buf;
    int r;
    if (n <= 0) { RETW(0); return 1; }
    buf = (char *)malloc((size_t)n);
    if (!buf) { RETW((uint16_t)-1); return 1; }
    r = fileio_read(h, fd, buf, n);
    if (r > 0) mem_copyin(h, PSEG(1), OFF(1), buf, r);
    free(buf);
    RETW((uint16_t)r);
    return 1;
}
static int api__lwrite(Hlew *h, uint16_t *args) {
    int fd = W(0), n = W(3);
    char *buf;
    int r;
    if (n <= 0) { RETW(0); return 1; }
    buf = (char *)malloc((size_t)n);
    if (!buf) { RETW((uint16_t)-1); return 1; }
    mem_copyout(h, PSEG(1), OFF(1), buf, n);
    r = fileio_write(h, fd, buf, n);
    free(buf);
    RETW((uint16_t)r);
    return 1;
}
static int api__llseek(Hlew *h, uint16_t *args) {
    int fd = W(0);
    long off = (long)(int32_t)DW(1);
    int origin = W(3);
    long r = fileio_seek(h, fd, off, origin);
    RETL(r < 0 ? 0xFFFFFFFFu : (uint32_t)r);
    return 1;
}
static int api__lclose(Hlew *h, uint16_t *args) {
    RETW((uint16_t)fileio_close(h, W(0)));
    return 1;
}
static int api_OpenFile(Hlew *h, uint16_t *args) {
    char path[256];
    int style = W(4);
    int fd;
    mem_cstr(h, PSEG(0), OFF(0), path, sizeof(path));
    if (style & 0x1000)                  /* OF_CREATE */
        fd = fileio_open(h, path, 1);
    else
        fd = fileio_open(h, path, (style & 3) == 0 ? 0 : 2);
    /* OFSTRUCT: cBytes, fFixedDisk, nErrCode, reserved, szPathName */
    mem_w8(h, PSEG(2), OFF(2), 136);
    mem_w8(h, PSEG(2), (uint16_t)(OFF(2) + 1), 0);
    mem_w16(h, PSEG(2), (uint16_t)(OFF(2) + 2), fd < 0 ? 2 : 0);
    mem_w16(h, PSEG(2), (uint16_t)(OFF(2) + 4), 0);
    mem_copyin(h, PSEG(2), (uint16_t)(OFF(2) + 6), path, (int)strlen(path) + 1);
    RETW((uint16_t)fd);
    return 1;
}

/* GetVersion: Windows 3.10, the version this emulator reports. Programs
 * often read it before they create their window. */
static int api_lstrcpy(Hlew *h, uint16_t *args) {
    char buf[512];
    mem_cstr(h, PSEG(2), OFF(2), buf, sizeof(buf));
    mem_copyin(h, PSEG(0), OFF(0), buf, (size_t)strlen(buf) + 1);
    RETL(DW(0));
    return 1;
}
/* Yield only gives other tasks a turn; there is one task here. */
static int api_Yield(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
/* No WIN.INI here, so a private profile string is the caller's default. */
static int api_GetPrivateProfileString(Hlew *h, uint16_t *args) {
    char def[256];
    int cap = W(8), n;
    mem_cstr(h, PSEG(4), OFF(4), def, sizeof(def));
    n = (int)strlen(def);
    if (cap <= 0) { RETW(0); return 1; }
    if (n > cap - 1) n = cap - 1;
    mem_copyin(h, PSEG(6), OFF(6), def, (size_t)n);
    mem_w8(h, PSEG(6), (uint16_t)(OFF(6) + n), 0);
    RETW((uint16_t)n);
    return 1;
}
static int api_GetVersion(Hlew *h, uint16_t *args) {
    (void)args;
    RETW(0x0A03);
    return 1;
}
/* LocalLock returns a pointer to a local block. Our handles are selectors in
 * the upper part of the 1 MiB space, so the pointer is segment:0. */
static int api_LocalLock(Hlew *h, uint16_t *args) {
    (void)h;
    RETL((uint32_t)(uint16_t)args[0] << 16);
    return 1;
}
static int api_LocalUnlock(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETW(0);
    return 1;
}
/* DOS3Call asks DOS with the guest registers. There is no DOS here, so the
 * call fails with the carry flag set and "invalid function" in AX. */
static int api_DOS3Call(Hlew *h, uint16_t *args) {
    (void)args;
    h->ax = 1;
    h->cf = 1;
    return 1;
}
static int api_GetDesktopWindow(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_FatalExit(Hlew *h, uint16_t *args) { (void)h; (void)args; return 1; }
static int api_FatalAppExit(Hlew *h, uint16_t *args) { (void)h; (void)args; return 1; }
static int api_GetWinFlags(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETL(0x0001u | 0x0004u);   /* protected mode, 386, no FPU */
    return 1;
}
static int api_LoadLibrary(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETW(1);                   /* a module handle; the DLL is not loaded */
    return 1;
}
/* WIN87EM.1 is the floating-point emulator entry. The core skips the x87
 * instructions, so the call only has to report success. */
static int api_Win87em(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETW(1);
    return 1;
}
static int api_GetProcAddress(Hlew *h, uint16_t *args) {
    (void)h; (void)args;
    RETL(0);
    return 1;
}
static int api_GetPrivateProfileInt(Hlew *h, uint16_t *args) {
    (void)h;
    RETW(W(4));
    return 1;
}
/* WIN.INI has no meaning here, so the caller's default is the value. */
static int api_GetProfileInt(Hlew *h, uint16_t *args) {
    (void)h;
    RETW(W(4));
    return 1;
}
static int api_GetProfileString(Hlew *h, uint16_t *args) {
    /* GetProfileString(lpApp, lpKey, lpDefault, lpReturned, nSize) */
    char def[256];
    int cap = W(8), n;
    mem_cstr(h, PSEG(4), OFF(4), def, sizeof(def));
    n = (int)strlen(def);
    if (cap <= 0) { RETW(0); return 1; }
    if (n > cap - 1) n = cap - 1;
    mem_copyin(h, PSEG(6), OFF(6), def, (size_t)n);
    mem_w8(h, PSEG(6), (uint16_t)(OFF(6) + n), 0);
    RETW((uint16_t)n);
    return 1;
}

/* ------------------------------------------------------------------ USER */

static int api_InitApp(Hlew *h, uint16_t *args) { (void)args; RETW(1); (void)h; return 1; }
static int api_InitTask(Hlew *h, uint16_t *args) { (void)args; RETW(1); return 1; }
static int api_WaitEvent(Hlew *h, uint16_t *args) { (void)args; RETW(0); (void)h; return 1; }
static int api_LocalAlloc(Hlew *h, uint16_t *args) {
    (void)h;
    RETW(local_alloc((uint16_t)W(1)));
    return 1;
}
static int api_LocalFree(Hlew *h, uint16_t *args) {
    int i;
    (void)h;
    for (i = 0; i < 64; i++)
        if (heap[i].used && heap[i].para == (uint16_t)args[0]) heap[i].used = 0;
    RETW(0);
    return 1;
}
static int api_LockSegment(Hlew *h, uint16_t *args) { (void)h; RETW((uint16_t)args[0]); return 1; }
static int api_UnlockSegment(Hlew *h, uint16_t *args) { (void)h; RETW((uint16_t)args[0]); return 1; }
static int api_GetModuleUsage(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_FreeProcInstance(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_MakeProcInstance(Hlew *h, uint16_t *args) {
    uint32_t fp = ((uint32_t)PSEG(0) << 16) | OFF(0);
    (void)h;
    RETL(fp);
    return 1;
}
static int api_GetInstanceData(Hlew *h, uint16_t *args) { (void)h; RETW(W(3)); return 1; }
static int api_lstrlen(Hlew *h, uint16_t *args) {
    int n = 0;
    while (n < 0x7FFF && mem_r8(h, PSEG(0), (uint16_t)(OFF(0) + n))) n++;
    RETW(n);
    return 1;
}

static int api_GetMessage(Hlew *h, uint16_t *args) {
    Msg m;
    if (!ui_peek_msg(h, (uint16_t)args[2], (uint16_t)args[3], (uint16_t)args[4], &m, NULL))
        return 0;
    ui_next_msg(h, &m);
    if (m.message == 0x0012) { RETW(0); h->state = 2; return 1; }
    mem_w16(h, PSEG(0), OFF(0), m.hwnd);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 2), m.message);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 4), m.wparam);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 6), (uint16_t)((uint32_t)m.lparam & 0xFFFF));
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 8), (uint16_t)((uint32_t)m.lparam >> 16));
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 10), (uint16_t)m.time);
    RETW(1);
    return 1;
}
static int api_PeekMessage(Hlew *h, uint16_t *args) {
    Msg m;
    int idx = -1;
    if (!ui_peek_msg(h, (uint16_t)args[2], (uint16_t)args[3], (uint16_t)args[4], &m, &idx)) {
        RETW(0);
        return 1;
    }
    if (m.message == 0x0012) h->state = 2;
    mem_w16(h, PSEG(0), OFF(0), m.hwnd);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 2), m.message);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 4), m.wparam);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 6), (uint16_t)((uint32_t)m.lparam & 0xFFFF));
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 8), (uint16_t)((uint32_t)m.lparam >> 16));
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 10), (uint16_t)m.time);
    if (W(5)) ui_remove_msg(h, idx);
    RETW(1);
    return 1;
}
static int api_PostMessage(Hlew *h, uint16_t *args) {
    ui_post(h, (uint16_t)args[0], (uint16_t)args[1], (uint16_t)args[2], (int32_t)DW(3));
    RETW(1);
    return 1;
}
static int api_PostQuitMessage(Hlew *h, uint16_t *args) {
    ui_post(h, 0, 0x0012, (uint16_t)args[0], 0);
    RETW(0);
    return 1;
}
static int api_TranslateMessage(Hlew *h, uint16_t *args) {
    uint16_t seg = PSEG(0), off = OFF(0);
    uint16_t msg = mem_r16(h, seg, (uint16_t)(off + 2));
    uint16_t vk = mem_r16(h, seg, (uint16_t)(off + 4));
    uint16_t hwnd = mem_r16(h, seg, off);
    if (msg == 0x0100 && vk >= 0x20 && vk < 0x7F) {
        ui_post(h, hwnd, 0x0102, vk, 1);
        RETW(1);
        return 1;
    }
    if (msg == 0x0100 && vk == 0x0D) {
        ui_post(h, hwnd, 0x0102, 0x0D, 1);
        RETW(1);
        return 1;
    }
    RETW(0);
    return 1;
}
static int api_DispatchMessage(Hlew *h, uint16_t *args) {
    uint16_t seg = PSEG(0), off = OFF(0), hwnd, msg, wp;
    int32_t lp;
    Hwnd *w;
    int16_t a[5];
    hwnd = mem_r16(h, seg, off);
    msg = mem_r16(h, seg, (uint16_t)(off + 2));
    wp = mem_r16(h, seg, (uint16_t)(off + 4));
    lp = (int32_t)((uint32_t)mem_r16(h, seg, (uint16_t)(off + 6)) |
                   ((uint32_t)mem_r16(h, seg, (uint16_t)(off + 8)) << 16));
    w = ui_find(h, hwnd);
    if (!w || !w->wndproc_seg) { RETW(0); return 1; }
    a[0] = (int16_t)hwnd;
    a[1] = (int16_t)msg;
    a[2] = (int16_t)wp;
    a[3] = (int16_t)((uint32_t)lp >> 16);
    a[4] = (int16_t)((uint32_t)lp & 0xFFFF);
    RETL(call_guest(h, w->wndproc_seg, w->wndproc_off, 10, a));
    return 1;
}
static int api_RegisterClass(Hlew *h, uint16_t *args) {
    uint16_t seg = PSEG(0), off = OFF(0);
    uint16_t proc_off, proc_seg, brush;
    uint16_t mo, ms;
    char name[32], menu_name[32];
    uint32_t bg = 0xFFFFFFu;
    int menu_id = 0;
    proc_off = mem_r16(h, seg, (uint16_t)(off + 2));
    proc_seg = mem_r16(h, seg, (uint16_t)(off + 4));
    brush = mem_r16(h, seg, (uint16_t)(off + 16));
    if (brush >= 1 && brush <= 16) bg = sys_color(brush - 1);
    else if (brush >= 0x2000) bg = h->brush_color[brush & 0x0F];
    mem_cstr(h, mem_r16(h, seg, (uint16_t)(off + 24)),
             mem_r16(h, seg, (uint16_t)(off + 22)), name, sizeof(name));
    /* WNDCLASS.lpszMenuName: a pointer, or a resource id when the segment 0.
     * 0xFFFF means "no menu". */
    menu_name[0] = 0;
    ms = mem_r16(h, seg, (uint16_t)(off + 20));
    mo = mem_r16(h, seg, (uint16_t)(off + 18));
    if (ms == 0 && mo != 0 && mo != 0xFFFF) menu_id = (int)mo;
    else if (ms != 0 && mo != 0xFFFF) mem_cstr(h, ms, mo, menu_name, sizeof(menu_name));
    win16_log(h, "RegisterClass '%s' proc=%04x:%04x brush=%04x menu='%s' id=%d", name,
              proc_seg, proc_off, brush, menu_name, menu_id);
    ui_register_class(h, name, proc_seg, proc_off, bg, menu_name, menu_id);
    RETW(0xC001);
    return 1;
}
static int api_CreateWindow(Hlew *h, uint16_t *args) {
    char cls[64], title[128];
    uint16_t hwnd;
    mem_cstr(h, PSEG(0), OFF(0), cls, sizeof(cls));
    mem_cstr(h, PSEG(2), OFF(2), title, sizeof(title));
    {
        int wx = SP(6), wy = SP(7), wcx = W(8), wcy = W(9);
        /* A program may ask for a window bigger than the desktop: Solitaire II
         * needs 800x600. Grow the screen to hold it when the framebuffer can. */
        if (wcx > 0 && wcx != 0x8000 && wcx > h->screen_w && wcx <= HLEW_SCREEN_W) {
            h->screen_w = wcx;
            h->clear_desktop = 1;
        }
        if (wcy > 0 && wcy != 0x8000 && wcy > h->screen_h && wcy <= HLEW_SCREEN_H) {
            h->screen_h = wcy;
            h->clear_desktop = 1;
        }
        /* CW_USEDEFAULT lets Windows pick the size; 0 or a negative size is
         * just as unusable, so give those the same default. */
        if (wcx == 0x8000 || wcx <= 0) wcx = (h->screen_w * 7) / 8;
        if (wcy == 0x8000 || wcy <= 0) wcy = (h->screen_h * 7) / 8;
        if (wx == -32768) { wx = (h->screen_w - wcx) / 2; if (wx < 0) wx = 0; }
        if (wy == -32768) { wy = (h->screen_h - wcy) / 2; if (wy < 0) wy = 0; }
        hwnd = ui_create_window(h, (uint16_t)args[10], cls, title, wx, wy, wcx, wcy,
                                DW(4), (uint16_t)args[11]);
    }
    /* Attach a menu bar: the one CreateWindow was given, or the one the class
     * names. Programs that pass LoadMenu's handle get it here. */
    if (hwnd) {
        Hwnd *w = ui_find(h, hwnd);
        uint16_t mh = (uint16_t)args[11];
        if (w && !mh) mh = ui_class_menu(h, cls);
        if (w && mh) ui_set_window_menu(h, w, mh);
    }
    win16_log(h, "CreateWindow cls='%s' title='%s' style=%04lx rect=%d,%d,%d,%d menu=%04x -> hwnd %04x",
              cls, title, (unsigned long)DW(4), SP(6), SP(7), W(8), W(9), (uint16_t)args[11], hwnd);
    /* Windows sends WM_CREATE from inside CreateWindow, before it returns. */
    if (hwnd) {
        Hwnd *w = ui_find(h, hwnd);
        if (w && w->wndproc_seg) {
            int16_t a[5];
            a[0] = (int16_t)hwnd;
            a[1] = 0x0001;      /* WM_CREATE */
            a[2] = 0;
            a[3] = 0;
            a[4] = 0;
            int16_t rc = (int16_t)call_guest(h, w->wndproc_seg, w->wndproc_off, 10, a);
            if (rc == -1) {
                w->visible = 0;
                RETW(0);
                return 1;
            }
        }
    }
    RETW(hwnd);
    return 1;
}
static void erase_client(Hlew *h, Hwnd *w, uint32_t color) {
    Dc dc;
    memset(&dc, 0, sizeof(dc));
    dc.ox = w->client.left;
    dc.oy = w->client.top;
    dc.clip.left = w->client.left;
    dc.clip.top = w->client.top;
    dc.clip.right = w->client.right;
    dc.clip.bottom = w->client.bottom;
    dc.brush_color = color;
    gdi_fill(h, &dc, 0, 0, w->client.right - w->client.left,
             w->client.bottom - w->client.top, color);
}
static int api_ShowWindow(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int cmd = W(1);
    win16_log(h, "ShowWindow %04x cmd=%d found=%d startup_ncmd=%04x saved_dx=%04x", (uint16_t)args[0], cmd, w != NULL, mem_r16(h, h->ds, 0x5ec), h->dx);
    if (w) {
        w->needs_bg = 1;
        h->clear_desktop = 1;
        if (cmd == 0) { w->visible = 0; }
        else {
            w->visible = 1;
            erase_client(h, w, w->bg);
            h->hwnd_active = w->hwnd;
            /* Windows activates the window and sends WM_SIZE when it appears;
             * programs compute their layout from the client size here. */
            ui_post(h, w->hwnd, 0x0006, 1, 0);
            ui_post(h, w->hwnd, 0x0005, 0,
                    (int32_t)(((uint32_t)(uint16_t)(w->client.bottom - w->client.top) << 16) |
                              (uint16_t)(w->client.right - w->client.left)));
            /* The size change invalidates the client, so a paint follows. */
            ui_post(h, w->hwnd, 0x000F, 0, 0);
            /* Windows only invalidates here; UpdateWindow sends WM_PAINT. */
        }
        ui_compose(h);
        h->state = 1;
    }
    RETW(w && w->visible && cmd != 6);
    return 1;
}
static int api_UpdateWindow(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int16_t a[5];
    win16_log(h, "UpdateWindow %04x proc=%04x:%04x", (uint16_t)args[0], w ? w->wndproc_seg : 0, w ? w->wndproc_off : 0);
    if (w && w->wndproc_seg) {
        a[0] = (int16_t)w->hwnd;
        a[1] = 0x000F;
        a[2] = 0;
        a[3] = 0;
        a[4] = 0;
        w->dirty = 0;
        call_guest(h, w->wndproc_seg, w->wndproc_off, 10, a);
    }
    RETW(1);
    return 1;
}
/* InvalidateRect(hwnd, lpRect, bErase): the window asks for a new WM_PAINT.
 * The whole client is repainted, which is what a full redraw of the screen
 * needs anyway. */
static int api_InvalidateRect(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) {
        ui_invalidate(h, w->hwnd);
        h->state = 1;
    }
    RETW(1);
    return 1;
}
static int api_BeginPaint(Hlew *h, uint16_t *args) {
    win16_log(h, "BeginPaint %04x", (uint16_t)args[0]);
    uint16_t hwnd = (uint16_t)args[0];
    uint16_t seg = PSEG(1), off = OFF(1);
    Hwnd *w = ui_find(h, hwnd);
    uint16_t hdc;
    if (!w) { RETW(0); return 1; }
    hdc = ui_get_dc(h, hwnd);
    if (!hdc) { RETW(0); return 1; }
    mem_w16(h, seg, off, hdc);
    mem_w16(h, seg, (uint16_t)(off + 2), 1);
    mem_w16(h, seg, (uint16_t)(off + 4), 0);
    mem_w16(h, seg, (uint16_t)(off + 6), 0);
    mem_w16(h, seg, (uint16_t)(off + 8), (uint16_t)(w->client.right - w->client.left));
    mem_w16(h, seg, (uint16_t)(off + 10), (uint16_t)(w->client.bottom - w->client.top));
    w->dirty = 0;
    RETW(hdc);
    return 1;
}
static int api_EndPaint(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    ui_release_dc(h, (uint16_t)args[0]);
    if (w) {
        int i;
        for (i = 0; i < HLEW_DCS; i++) if (h->dc[i].used && h->dc[i].hwnd == w->hwnd) h->dc[i].used = 0;
    }
    RETW(1);
    return 1;
}
static int api_GetDC(Hlew *h, uint16_t *args) {
    RETW(ui_get_dc(h, (uint16_t)args[0]));
    return 1;
}
static int api_ReleaseDC(Hlew *h, uint16_t *args) {
    ui_release_dc(h, (uint16_t)args[1]);
    RETW(1);
    return 1;
}
static int api_GetClientRect(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) {
        mem_w16(h, PSEG(1), OFF(1), 0);
        mem_w16(h, PSEG(1), (uint16_t)(OFF(1) + 2), 0);
        mem_w16(h, PSEG(1), (uint16_t)(OFF(1) + 4), (uint16_t)(w->client.right - w->client.left));
        mem_w16(h, PSEG(1), (uint16_t)(OFF(1) + 6), (uint16_t)(w->client.bottom - w->client.top));
    }
    RETW(1);
    return 1;
}
static int api_ClientToScreen(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) {
        int x = (int16_t)mem_r16(h, PSEG(1), OFF(1));
        int y = (int16_t)mem_r16(h, PSEG(1), (uint16_t)(OFF(1) + 2));
        mem_w16(h, PSEG(1), OFF(1), (uint16_t)(x + w->client.left));
        mem_w16(h, PSEG(1), (uint16_t)(OFF(1) + 2), (uint16_t)(y + w->client.top));
    }
    RETW(1);
    return 1;
}
static int api_DefWindowProc(Hlew *h, uint16_t *args) {
    uint16_t hwnd = (uint16_t)args[0], msg = (uint16_t)args[1];
    switch (msg) {
    case 0x0001: RETW(1); return 1;   /* WM_CREATE */
    case 0x0014: RETW(1); return 1;   /* WM_ERASEBKGND */
    case 0x000F: {                    /* WM_PAINT: nothing to draw */
        RETW(0);
        return 1;
    }
    case 0x0010: {                    /* WM_CLOSE */
        Hwnd *w = ui_find(h, hwnd);
        if (w) w->visible = 0;
        ui_post(h, hwnd, 0x0002, 0, 0);
        ui_compose(h);
        RETW(0);
        return 1;
    }
    case 0x0002: {                    /* WM_DESTROY */
        int i, any = 0;
        for (i = 0; i < h->nwin; i++) if (h->win[i].visible) any = 1;
        if (!any) ui_post(h, 0, 0x0012, 0, 0);
        RETW(0);
        return 1;
    }
    case 0x0020: RETW(0); return 1;   /* WM_SETCURSOR */
    default: RETW(0); return 1;
    }
}
/* The box is drawn by the emulator, not by the program, so the call returns at
 * once with IDOK and a tap only closes the box. A program that waits inside a
 * dialog would otherwise stop the whole machine. */
static int api_MessageBox(Hlew *h, uint16_t *args) {
    char text[512], caption[128];
    mem_cstr(h, PSEG(1), OFF(1), text, sizeof(text));
    mem_cstr(h, PSEG(3), OFF(3), caption, sizeof(caption));
    win16_log(h, "MessageBox text='%s' caption='%s'", text, caption);
    ui_show_message(h, text, caption[0] ? caption : "DeskHLE");
    RETW(1);
    return 1;
}
static int api_SetWindowText(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) mem_cstr(h, PSEG(1), OFF(1), w->title, sizeof(w->title));
    RETW(1);
    return 1;
}
static int api_IsIconic(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_SetWindowPos(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int flags = W(6);
    if (w) {
        int x = w->x, y = w->y, cx = w->cx, cy = w->cy;
        if (!(flags & 0x0002)) { x = SP(2); y = SP(3); }
        if (!(flags & 0x0001)) { cx = SP(4); cy = SP(5); }
        ui_move_window(h, w, x, y, cx, cy);
        ui_post(h, w->hwnd, 0x0005, 0,
                (int32_t)(((uint32_t)(uint16_t)(w->client.bottom - w->client.top) << 16) |
                          (uint16_t)(w->client.right - w->client.left)));
        ui_post(h, w->hwnd, 0x000F, 0, 0);
        h->state = 1;
    }
    RETW(1);
    return 1;
}
static int api_SetCapture(Hlew *h, uint16_t *args) {
    uint16_t prev = h->hwnd_capture;
    h->hwnd_capture = (uint16_t)args[0];
    RETW(prev);
    return 1;
}
static int api_ReleaseCapture(Hlew *h, uint16_t *args) {
    (void)args;
    h->hwnd_capture = 0;
    RETW(0);
    return 1;
}
static int api_SetFocus(Hlew *h, uint16_t *args) {
    uint16_t prev = h->hwnd_active;
    h->hwnd_active = (uint16_t)args[0];
    RETW(prev);
    return 1;
}
/* Class words are per class, but these programs keep one window per class, so
 * a small table keyed by offset is enough. */
static int api_GetWindowWord(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int off = SP(1);
    int v = 0;
    if (w) {
        if (off == -4) v = w->wndproc_off;
        else if (off == -6) v = SEG_GUEST_BASE;     /* hInstance */
        else if (off == -8) v = w->parent;
        else if (off == -12) v = 0;                 /* child id */
        else if (off == -16) v = (int)(w->style & 0xFFFFu);
        else if (off >= 0 && off / 2 < 16) v = w->word[off / 2];
    }
    RETW((uint16_t)v);
    return 1;
}
static int api_SetWindowWord(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int off = SP(1);
    uint16_t v = (uint16_t)args[2];
    if (w && off >= 0 && off / 2 < 16) w->word[off / 2] = (int16_t)v;
    RETW(v);
    return 1;
}
static int api_GetClassWord(Hlew *h, uint16_t *args) {
    int i, off = (int16_t)W(1);
    for (i = 0; i < HLEW_CLASS_WORDS; i++)
        if (h->class_word_off[i] == off + 1) { RETW((uint16_t)h->class_word_val[i]); return 1; }
    RETW(0);
    return 1;
}
static int api_SetClassWord(Hlew *h, uint16_t *args) {
    int i, off = (int16_t)W(1);
    uint16_t val = W(2), prev = 0;
    for (i = 0; i < HLEW_CLASS_WORDS; i++) {
        if (h->class_word_off[i] == off + 1) { prev = (uint16_t)h->class_word_val[i]; break; }
    }
    if (i == HLEW_CLASS_WORDS) {
        for (i = 0; i < HLEW_CLASS_WORDS; i++) if (!h->class_word_off[i]) break;
        if (i == HLEW_CLASS_WORDS) { RETW(0); return 1; }
        h->class_word_off[i] = off + 1;
    }
    h->class_word_val[i] = val;
    RETW(prev);
    return 1;
}
static int api_GetTickCount(Hlew *h, uint16_t *args) {
    (void)args;
    /* Programs wait for an animation by calling GetTickCount in a loop. Our
     * clock only moved between frames, so such a loop inside one window
     * procedure never saw time pass and the handler never returned (Reversi
     * stopped after the human's move with its "thinking" flag left on).
     * Each poll means some real time has gone by. */
    h->clock_ms++;
    RETL(h->clock_ms);
    return 1;
}
static int api_SetTimer(Hlew *h, uint16_t *args) {
    int i, id = W(1);
    int elapse = W(2) ? W(2) : 100;
    uint16_t hwnd = (uint16_t)args[0];
    if (!id) {
        for (id = 1, i = 0; i < HLEW_TIMERS; i++)
            if (h->timer[i].used && h->timer[i].id == id) { id++; i = -1; }
    }
    for (i = 0; i < HLEW_TIMERS; i++) {
        Timer *t = &h->timer[i];
        if (t->used && t->hwnd == hwnd && t->id == id) break;
        if (!t->used) break;
    }
    if (i == HLEW_TIMERS) { RETW(0); return 1; }
    h->timer[i].used = 1;
    h->timer[i].hwnd = hwnd;
    h->timer[i].id = id;
    h->timer[i].elapse = elapse;
    h->timer[i].next = h->clock_ms + (uint32_t)elapse;
    win16_log(h, "SetTimer %04x id=%d elapse=%d", hwnd, id, elapse);
    RETW((uint16_t)id);
    return 1;
}
static int api_KillTimer(Hlew *h, uint16_t *args) {
    int i, id = W(1);
    uint16_t hwnd = (uint16_t)args[0];
    for (i = 0; i < HLEW_TIMERS; i++)
        if (h->timer[i].used && h->timer[i].id == id && (!hwnd || h->timer[i].hwnd == hwnd))
            h->timer[i].used = 0;
    RETW(1);
    return 1;
}
static int api_GetKeyState(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_MessageBeep(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_GetSystemMetrics(Hlew *h, uint16_t *args) {
    int v = 0;
    switch (W(0)) {
    case 0: v = h->screen_w; break;
    case 1: v = h->screen_h; break;
    case 4: v = 18; break;
    case 5: case 6: v = 3; break;
    case 11: case 12: v = 3; break;
    case 15: v = 0; break;
    case 16: v = h->screen_w; break;
    case 17: v = 18; break;
    case 32: case 33: v = 3; break;
    default: v = 0; break;
    }
    RETW(v);
    return 1;
}
static int api_LoadCursor(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0x7001); return 1; }
static int api_LoadIcon(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0x7002); return 1; }

/* A string table holds 16 strings. Standard blocks use a word length per
 * string; some old resource compilers wrote one byte per length after a two
 * byte header, so try the standard form first and fall back to that one. */
static int api_LoadString(Hlew *h, uint16_t *args) {
    int id = W(1);
    int cap = W(4);
    int block = id / 16 + 1, idx = id % 16;
    const uint8_t *r;
    int len = 0, i, p, n = 0;
    char buf[512];

    if (cap <= 0) { RETW(0); return 1; }
    r = ne_resource(h, 6, block, NULL, &len);
    buf[0] = 0;
    if (r) {
        int bad = 0;
        p = 0;
        for (i = 0; i < 16; i++) {
            int ln;
            if (p + 2 > len) { bad = 1; break; }
            ln = r[p] | (r[p + 1] << 8);
            p += 2;
            if (p + ln > len) { bad = 1; break; }
            if (i == idx) { n = ln; memcpy(buf, r + p, (size_t)ln); }
            p += ln;
        }
        if (bad || p != len) {
            /* Old form: a byte length per string, 16 strings, no header. */
            p = 0;
            n = 0;
            for (i = 0; i < 16 && p < len; i++) {
                int ln = r[p++];
                if (p + ln > len) break;
                if (i == idx) { n = ln; memcpy(buf, r + p, (size_t)ln); }
                p += ln;
            }
        }
    }
    if (n > cap - 1) n = cap - 1;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    if (n < 0) n = 0;
    buf[n] = 0;
    mem_copyin(h, PSEG(2), OFF(2), buf, (size_t)(n + 1));
    RETW(n);
    return 1;
}
static int api_LoadAccelerators(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_TranslateAccelerator(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_SetCursor(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0x7001); return 1; }
static int api_SetCursorPos(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_GetCursorPos(Hlew *h, uint16_t *args) {
    mem_w16(h, PSEG(0), OFF(0), (uint16_t)h->mouse_x);
    mem_w16(h, PSEG(0), (uint16_t)(OFF(0) + 2), (uint16_t)h->mouse_y);
    RETW(1);
    return 1;
}
static int api_ShowCursor(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_GetMenu(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    RETW(w ? w->menu : 0);
    return 1;
}
static int api_LoadMenu(Hlew *h, uint16_t *args) {
    uint16_t handle;
    if (PSEG(1) == 0) {
        handle = ui_load_menu(h, (int)OFF(1), NULL);
    } else {
        char nm[32];
        mem_cstr(h, PSEG(1), OFF(1), nm, sizeof(nm));
        win16_log(h, "LoadMenu '%s'", nm);
        handle = ui_load_menu(h, 0, nm);
    }
    win16_log(h, "LoadMenu -> %04x", handle);
    RETW(handle);
    return 1;
}
static int api_SetMenu(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) ui_set_window_menu(h, w, (uint16_t)args[1]);
    RETW(1);
    return 1;
}
static int api_DrawMenuBar(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_CheckMenuItem(Hlew *h, uint16_t *args) {
    Menu *m = ui_menu(h, (uint16_t)args[0]);
    RETW(ui_menu_check_item(h, m, (uint16_t)args[1], (uint16_t)args[2]));
    return 1;
}
static int api_EnableMenuItem(Hlew *h, uint16_t *args) {
    Menu *m = ui_menu(h, (uint16_t)args[0]);
    RETW(ui_menu_enable_item(h, m, (uint16_t)args[1], (uint16_t)args[2]));
    return 1;
}
static int api_WinHelp(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
/* ShellAbout: the About box of the Windows 3.1 applets. */
static int api_ShellAbout(Hlew *h, uint16_t *args) {
    char app[128], extra[256], text[512], cap[160];
    app[0] = 0;
    extra[0] = 0;
    if (PSEG(1)) mem_cstr(h, PSEG(1), OFF(1), app, sizeof(app));
    if (PSEG(3)) mem_cstr(h, PSEG(3), OFF(3), extra, sizeof(extra));
    if (!app[0]) snprintf(app, sizeof(app), "%s", h->module_name);
    snprintf(cap, sizeof(cap), "About %s", app);
    if (extra[0]) snprintf(text, sizeof(text), "%s\n\n%s", app, extra);
    else snprintf(text, sizeof(text), "%s", app);
    win16_log(h, "ShellAbout '%s'", app);
    ui_show_message(h, text, cap);
    RETW(1);
    return 1;
}
/* Dialog templates in this format start with the style, then the control
 * count, the rectangle in dialog units and three zero terminated strings:
 * menu, class and caption. The items that follow vary between resource
 * compilers, so the box is shown as a text popup built from the printable
 * strings of the template instead of a half-drawn window. */
static int dialog_str(const uint8_t *r, int len, int p, char *out, int cap) {
    int i = 0;
    while (p < len && r[p]) {
        if (out && i < cap - 1) out[i++] = (char)r[p];
        p++;
    }
    if (out) out[i] = 0;
    return p + 1;
}

/* The text of a dialog is the text of its controls, in template order. Walk the
 * control list instead of scanning for printable bytes: the bytes after the
 * last string are not text. */
static void dialog_text(const uint8_t *r, int len, char *title, int tcap,
                        char *body, int bcap) {
    int p = 5;                  /* style dword, control count byte */
    int b = 0, nctl, i;
    uint32_t style = (uint32_t)r[0] | ((uint32_t)r[1] << 8) |
                     ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24);
    nctl = r[4];
    p += 8;                     /* x, y, cx, cy */
    p = dialog_str(r, len, p, NULL, 0);     /* menu */
    p = dialog_str(r, len, p, NULL, 0);     /* class */
    p = dialog_str(r, len, p, title, tcap);
    if (style & 0x0040) {       /* DS_SETFONT: point size and face name */
        p += 2;
        p = dialog_str(r, len, p, NULL, 0);
    }
    body[0] = 0;
    /* A control is x, y, cx, cy, id, style dword, one class byte, text, then
     * the length of its creation data. */
    for (i = 0; i < nctl && p + 15 <= len; i++) {
        char txt[128];
        int cls;
        uint32_t istyle;
        p += 14;                /* x, y, cx, cy, id, style */
        istyle = (uint32_t)r[p - 4] | ((uint32_t)r[p - 3] << 8) |
                 ((uint32_t)r[p - 2] << 16) | ((uint32_t)r[p - 1] << 24);
        cls = r[p];
        if (cls >= 0x80) p += 1;                /* class ordinal */
        else p = dialog_str(r, len, p, NULL, 0); /* class name */
        p = dialog_str(r, len, p, txt, sizeof(txt));
        p += 1;                 /* one byte of creation data length */
        /* Skip buttons and the icon: their text is not a line of the box. */
        if (cls != 0x80 && (istyle & 0x1F) != 3 && txt[0] &&
            b + (int)strlen(txt) + 2 < bcap)
            b += snprintf(body + b, (size_t)(bcap - b), "%s\n", txt);
    }
    if (b) body[b - 1] = 0;
}

static int api_DialogBox(Hlew *h, uint16_t *args) {
    static char body[400];
    const uint8_t *r;
    int len = 0;
    char title[64];

    if (PSEG(1) == 0) {
        r = ne_resource(h, 5, (int)OFF(1), NULL, &len);
    } else {
        char nm[32];
        mem_cstr(h, PSEG(1), OFF(1), nm, sizeof(nm));
        r = ne_resource(h, 5, 0, nm, &len);
    }
    title[0] = 0;
    if (r) dialog_text(r, len, title, sizeof(title), body, sizeof(body));
    if (!title[0]) snprintf(title, sizeof(title), "%s", "Dialog");
    if (!body[0]) snprintf(body, sizeof(body), "%s", "This program opens a dialog.");
    win16_log(h, "DialogBox '%s'", title);
    ui_show_message(h, body, title);
    RETW(1);
    return 1;
}
static int api_EndDialog(Hlew *h, uint16_t *args) {
    h->dlg_result = (int16_t)args[1];
    h->dlg_done = 1;
    RETW(1);
    return 1;
}
static int api_GetFocus(Hlew *h, uint16_t *args) { (void)args; RETW(h->hwnd_active); return 1; }
/* FindWindow: the PALS test only looks for another copy of itself. None
 * exists here, so the answer is "no window". */
static int api_FindWindow(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_GetActiveWindow(Hlew *h, uint16_t *args) { (void)args; RETW(h->hwnd_active); return 1; }
static int api_EnableWindow(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_SendMessage(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    int16_t a[5];
    if (!w || !w->wndproc_seg) { RETW(0); return 1; }
    a[0] = (int16_t)args[0];
    a[1] = (int16_t)args[1];
    a[2] = (int16_t)args[2];
    a[3] = (int16_t)(DW(3) >> 16);
    a[4] = (int16_t)(DW(3) & 0xFFFF);
    RETL(call_guest(h, w->wndproc_seg, w->wndproc_off, 10, a));
    return 1;
}

/* ---------------------------------------------------------- rectangles
 * The Win 1.x programs do most of their geometry in these helpers, and none
 * of them touch the screen. */
static void read_rect(Hlew *h, uint16_t seg, uint16_t off, RECT16 *r) {
    r->left = (int16_t)mem_r16(h, seg, off);
    r->top = (int16_t)mem_r16(h, seg, (uint16_t)(off + 2));
    r->right = (int16_t)mem_r16(h, seg, (uint16_t)(off + 4));
    r->bottom = (int16_t)mem_r16(h, seg, (uint16_t)(off + 6));
}
static void write_rect(Hlew *h, uint16_t seg, uint16_t off, const RECT16 *r) {
    mem_w16(h, seg, off, (uint16_t)r->left);
    mem_w16(h, seg, (uint16_t)(off + 2), (uint16_t)r->top);
    mem_w16(h, seg, (uint16_t)(off + 4), (uint16_t)r->right);
    mem_w16(h, seg, (uint16_t)(off + 6), (uint16_t)r->bottom);
}
static int api_SetRect(Hlew *h, uint16_t *args) {
    RECT16 r;
    r.left = (int16_t)args[2];
    r.top = (int16_t)args[3];
    r.right = (int16_t)args[4];
    r.bottom = (int16_t)args[5];
    write_rect(h, PSEG(0), OFF(0), &r);
    RETW(1);
    return 1;
}
static int api_SetRectEmpty(Hlew *h, uint16_t *args) {
    RECT16 r;
    memset(&r, 0, sizeof(r));
    write_rect(h, PSEG(0), OFF(0), &r);
    RETW(1);
    return 1;
}
static int api_IsRectEmpty(Hlew *h, uint16_t *args) {
    RECT16 r;
    read_rect(h, PSEG(0), OFF(0), &r);
    RETW(r.right <= r.left || r.bottom <= r.top);
    return 1;
}
static int api_PtInRect(Hlew *h, uint16_t *args) {
    RECT16 r;
    /* POINT is passed by value; its two words arrive in the opposite order. */
    int x = (int16_t)args[3], y = (int16_t)args[2];
    read_rect(h, PSEG(0), OFF(0), &r);
    RETW(x >= r.left && x < r.right && y >= r.top && y < r.bottom);
    return 1;
}
static int api_IntersectRect(Hlew *h, uint16_t *args) {
    RECT16 a, b, out;
    read_rect(h, PSEG(2), OFF(2), &a);
    read_rect(h, PSEG(4), OFF(4), &b);
    out.left = a.left > b.left ? a.left : b.left;
    out.top = a.top > b.top ? a.top : b.top;
    out.right = a.right < b.right ? a.right : b.right;
    out.bottom = a.bottom < b.bottom ? a.bottom : b.bottom;
    write_rect(h, PSEG(0), OFF(0), &out);
    RETW(out.right > out.left && out.bottom > out.top);
    return 1;
}
static int api_GetWindowRect(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) {
        RECT16 r;
        r.left = w->x;
        r.top = w->y;
        r.right = (int16_t)(w->x + w->cx);
        r.bottom = (int16_t)(w->y + w->cy);
        write_rect(h, PSEG(1), OFF(1), &r);
    }
    RETW(w != NULL);
    return 1;
}
static int api_IsWindowVisible(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    RETW(w && w->visible);
    return 1;
}
static int api_MoveWindow(Hlew *h, uint16_t *args) {
    Hwnd *w = ui_find(h, (uint16_t)args[0]);
    if (w) {
        ui_move_window(h, w, SP(1), SP(2), SP(3), SP(4));
        ui_post(h, w->hwnd, 0x0005, 0,
                (int32_t)(((uint32_t)(uint16_t)(w->client.bottom - w->client.top) << 16) |
                          (uint16_t)(w->client.right - w->client.left)));
        ui_post(h, w->hwnd, 0x000F, 0, 0);
        h->state = 1;
    }
    RETW(1);
    return 1;
}
/* AdjustWindowRect expands a client rectangle to the whole window. The frame
 * sizes are ours, so the result only has to be big enough to hold the client. */
static int api_AdjustWindowRect(Hlew *h, uint16_t *args) {
    RECT16 r;
    uint32_t style = DW(2);
    int menu = W(4);
    read_rect(h, PSEG(0), OFF(0), &r);
    if (style & 0x00C00000u) {          /* WS_CAPTION */
        r.top -= 18;
        r.left -= 4; r.right += 4; r.bottom += 4;
    } else if (style & 0x00040000u) {    /* WS_THICKFRAME */
        r.left -= 4; r.top -= 4; r.right += 4; r.bottom += 4;
    }
    if (menu) r.top -= 18;
    write_rect(h, PSEG(0), OFF(0), &r);
    RETW(1);
    return 1;
}
/* A bitmap resource as a GDI bitmap the program can select into a memory DC.
 * Win 3 resources start with a 40 byte BITMAPINFOHEADER and a colour table; the
 * Win 1 resources start with a 16 byte header and are always monochrome. */
static int api_LoadBitmap(Hlew *h, uint16_t *args) {
    const uint8_t *r;
    int len = 0, w, hgt, bpp, stride, id, row, p, flip = 1;
    uint32_t fg = 0xFFFFFFu, bg = 0x000000u;
    uint32_t pal[256];
    int npal = 0, i;
    char nm[32];

    /* A Win 1 program passes the resource name as a near pointer: the segment
     * word is 0 and the offset counts from DS. MAKEINTRESOURCE(id) has the same
     * shape, so try the number as a resource id first, then as a name. */
    if (PSEG(1) == 0) {
        int c0 = OFF(1) ? mem_r8(h, h->ds, OFF(1)) : 0;
        r = ne_resource(h, 2, (int)OFF(1), NULL, &len);
        if (r) {
            snprintf(nm, sizeof(nm), "#%d", OFF(1));
        } else if (c0 >= 32 && c0 <= 126) {
            mem_cstr(h, h->ds, OFF(1), nm, sizeof(nm));
            r = ne_resource(h, 2, 0, nm, &len);
        } else {
            snprintf(nm, sizeof(nm), "#%d", OFF(1));
        }
    } else {
        mem_cstr(h, PSEG(1), OFF(1), nm, sizeof(nm));
        r = ne_resource(h, 2, 0, nm, &len);
    }
    win16_log(h, "LoadBitmap '%s' -> %s", nm, r ? "found" : "missing");
    if (!r || len < 16) { RETW(0); return 1; }

    memset(pal, 0, sizeof(pal));
    if (r[0] == 40 && r[1] == 0) {
        w = (int)((uint32_t)r[4] | ((uint32_t)r[5] << 8) | ((uint32_t)r[6] << 16) | ((uint32_t)r[7] << 24));
        hgt = (int)((uint32_t)r[8] | ((uint32_t)r[9] << 8) | ((uint32_t)r[10] << 16) | ((uint32_t)r[11] << 24));
        bpp = (int)(r[14] | (r[15] << 8));
        p = 40;
        stride = (((w * (bpp ? bpp : 1)) + 31) / 32) * 4;
        if (bpp > 0 && bpp <= 8) {
            int ncol = 1 << bpp;
            if (p + ncol * 4 <= len) {
                for (i = 0; i < ncol; i++)
                    pal[i] = (uint32_t)r[p + i * 4] | ((uint32_t)r[p + i * 4 + 1] << 8) |
                             ((uint32_t)r[p + i * 4 + 2] << 16);
                npal = ncol;
                p += ncol * 4;      /* the colour table is not part of the bits */
            }
        }
    } else if (r[0] == 12 && r[1] == 0 && r[2] == 0 && r[3] == 0) {
        /* BITMAPCOREHEADER: 16 bit size and a three byte colour table. */
        w = (int)(r[4] | (r[5] << 8));
        hgt = (int)(r[6] | (r[7] << 8));
        bpp = (int)(r[10] | (r[11] << 8));
        p = 12;
        stride = (((w * (bpp ? bpp : 1)) + 31) / 32) * 4;
        if (bpp > 0 && bpp <= 8 && p + (1 << bpp) * 3 <= len) {
            int ncol = 1 << bpp;
            for (i = 0; i < ncol; i++)
                pal[i] = (uint32_t)r[p + i * 3] | ((uint32_t)r[p + i * 3 + 1] << 8) |
                         ((uint32_t)r[p + i * 3 + 2] << 16);
            npal = ncol;
            p += ncol * 3;
        }
    } else {
        /* Win 1: version, width, height, bytes per row, planes, bits, unused. */
        w = (int)(r[4] | (r[5] << 8));
        hgt = (int)(r[6] | (r[7] << 8));
        bpp = r[11] ? r[11] : 1;
        p = 16;
        stride = (((w * bpp) + 15) / 16) * 2;
        flip = 0;                   /* the Win 1 bitmaps store the top row first */
    }
    if (w <= 0 || hgt <= 0 || w > 1024 || hgt > 1024) { RETW(0); return 1; }
    if (p + stride * hgt > len) { RETW(0); return 1; }
    if (npal > 0) {
        if (bpp == 1) {
            bg = pal[0];
            fg = pal[1];
        }
    }
    for (id = 0; id < 64; id++) if (!h->bmp[id].w) break;
    if (id >= 64) { RETW(0); return 1; }
    h->bmp[id].w = w;
    h->bmp[id].h = hgt;
    h->bmp[id].bpp = bpp;
    h->bmp[id].stride = stride;
    h->bmp[id].topdown = 1;      /* the rows are stored top down below */
    h->bmp[id].fg = fg;
    h->bmp[id].bg = bg;
    if (npal > 0) memcpy(h->bmp[id].pal, pal, (size_t)npal * sizeof(uint32_t));
    h->bmp[id].bits = (uint8_t *)malloc((size_t)(stride * hgt));
    if (!h->bmp[id].bits) { memset(&h->bmp[id], 0, sizeof(GdiBmp)); RETW(0); return 1; }
    /* A DIB stores its rows bottom up; the Win 1 bitmaps store them top down. */
    for (row = 0; row < hgt; row++)
        memcpy(h->bmp[id].bits + (size_t)row * stride,
               r + p + (size_t)(flip ? hgt - 1 - row : row) * stride, (size_t)stride);
    win16_log(h, "LoadBitmap '%s' %dx%d bpp=%d -> %04x", nm, w, hgt, bpp, (uint16_t)(0x6000 + id));
    RETW((uint16_t)(0x6000 + id));
    return 1;
}

/* GetObject: a program asks for the size of a bitmap before it draws it. */
static int api_GetObject(Hlew *h, uint16_t *args) {
    uint16_t obj = (uint16_t)args[0];
    int cb = W(1);
    uint16_t seg = PSEG(2), off = OFF(2);
    const GdiBmp *b = NULL;
    if (obj >= 0x6000 && obj < 0x6040) b = &h->bmp[obj - 0x6000];
    if (!b || !b->bits) { RETW(0); return 1; }
    if (cb < 14) { RETW(0); return 1; }
    /* BITMAP in Windows 3.1 is 14 bytes: type, width, height, width bytes,
     * planes, bits per pixel, then the far pointer to the bits. */
    mem_w16(h, seg, off, 0);
    mem_w16(h, seg, (uint16_t)(off + 2), (uint16_t)b->w);
    mem_w16(h, seg, (uint16_t)(off + 4), (uint16_t)b->h);
    mem_w16(h, seg, (uint16_t)(off + 6), (uint16_t)b->stride);
    mem_w8(h, seg, (uint16_t)(off + 8), 1);
    mem_w8(h, seg, (uint16_t)(off + 9), (uint8_t)b->bpp);
    mem_w32(h, seg, (uint16_t)(off + 10), 0);
    RETW(14);
    return 1;
}


/* _wsprintf(lpOut, lpFmt, ...): a C convention call. The caller pops the
 * arguments, so api_dispatch gives every stack word to this handler. The
 * format string and its arguments live in the guest data segment. */
static int api_wsprintf(Hlew *h, uint16_t *args) {
    char fmt[256], out[512];
    int outlen = 0, k = 4, i;
    const char *p;

    mem_cstr(h, (uint16_t)args[3], (uint16_t)args[2], fmt, sizeof(fmt));
    for (p = fmt; *p && outlen < (int)sizeof(out) - 1; p++) {
        int left = 0, zero = 0, width = 0, lng = 0, tn = 0;
        char tmp[64];
        if (*p != '%') { out[outlen++] = *p; continue; }
        p++;
        while (*p == '-' || *p == '0') { if (*p == '-') left = 1; else zero = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (*p == 'l') { lng = 1; p++; }
        switch (*p) {
        case '%': tmp[tn++] = '%'; break;
        case 'c': tmp[tn++] = (char)(args[k++] & 0xFF); break;
        case 's': {
            char s[200];
            mem_cstr(h, (uint16_t)args[k + 1], (uint16_t)args[k], s, sizeof(s));
            k += 2;
            for (i = 0; s[i] && tn < (int)sizeof(tmp) - 1; i++) tmp[tn++] = s[i];
            break;
        }
        case 'd': case 'i': {
            int32_t v = lng ? (int32_t)(args[k] | ((uint32_t)args[k + 1] << 16))
                            : (int32_t)(int16_t)args[k];
            k += lng ? 2 : 1;
            if (lng) tn = snprintf(tmp, sizeof(tmp), "%ld", (long)v);
            else tn = snprintf(tmp, sizeof(tmp), "%d", (int)v);
            break;
        }
        case 'u': case 'x': case 'X': {
            uint32_t v = lng ? (args[k] | ((uint32_t)args[k + 1] << 16)) : (uint16_t)args[k];
            k += lng ? 2 : 1;
            if (*p == 'u') {
                if (lng) tn = snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)v);
                else tn = snprintf(tmp, sizeof(tmp), "%u", (unsigned)v);
            } else if (*p == 'x') {
                if (lng) tn = snprintf(tmp, sizeof(tmp), "%lx", (unsigned long)v);
                else tn = snprintf(tmp, sizeof(tmp), "%x", (unsigned)v);
            } else {
                if (lng) tn = snprintf(tmp, sizeof(tmp), "%lX", (unsigned long)v);
                else tn = snprintf(tmp, sizeof(tmp), "%X", (unsigned)v);
            }
            break;
        }
        default:
            tmp[tn++] = '%';
            if (*p) tmp[tn++] = *p;
            break;
        }
        for (i = tn; i < width && outlen < (int)sizeof(out) - 1; i++) {
            if (left) break;
            out[outlen++] = (char)(zero ? '0' : ' ');
        }
        for (i = 0; i < tn && outlen < (int)sizeof(out) - 1; i++) out[outlen++] = tmp[i];
        for (i = tn; left && i < width && outlen < (int)sizeof(out) - 1; i++) out[outlen++] = ' ';
        if (!*p) break;
    }
    out[outlen] = 0;
    mem_copyin(h, (uint16_t)args[1], (uint16_t)args[0], out, outlen + 1);
    RETW((uint16_t)outlen);
    return 1;
}

/* Polygon(hdc, lpPoints, nCount): a closed filled shape. The candles of the
 * Cake sample are polygons inside a small bitmap. */
static int api_Polygon(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint16_t seg = PSEG(1), off = OFF(1);
    int n = W(3), i, j;
    int16_t px[32], py[32];

    if (n > 32) n = 32;
    if (!dc || n < 2) { RETW(0); return 1; }
    for (i = 0; i < n; i++) {
        px[i] = (int16_t)mem_r16(h, seg, (uint16_t)(off + i * 4));
        py[i] = (int16_t)mem_r16(h, seg, (uint16_t)(off + i * 4 + 2));
    }
    {
        int miny = py[0], maxy = py[0];
        for (i = 1; i < n; i++) {
            if (py[i] < miny) miny = py[i];
            if (py[i] > maxy) maxy = py[i];
        }
        for (j = miny; j <= maxy; j++) {
            int xs[32], cnt = 0, a, b;
            for (i = 0; i < n; i++) {
                int k = (i + 1) % n;
                int y1 = py[i], y2 = py[k];
                if ((y1 <= j && y2 > j) || (y2 <= j && y1 > j)) {
                    long x = px[i] + (long)(j - y1) * (px[k] - px[i]) / (y2 - y1);
                    if (cnt < 32) xs[cnt++] = (int)x;
                }
            }
            for (a = 1; a < cnt; a++) {
                int v = xs[a];
                for (b = a - 1; b >= 0 && xs[b] > v; b--) xs[b + 1] = xs[b];
                xs[b + 1] = v;
            }
            for (a = 0; a + 1 < cnt; a += 2)
                gdi_fill(h, dc, xs[a], j, xs[a + 1], j + 1, dc->brush_color);
        }
    }
    for (i = 0; i < n; i++) {
        int k = (i + 1) % n;
        gdi_line(h, dc, px[i], py[i], px[k], py[k], dc->pen_color);
    }
    RETW(1);
    return 1;
}

/* CreateFont(height, width, ..., weight, ..., face). The core has one face,
 * so only the height and the weight are kept. */
static int api_CreateFont(Hlew *h, uint16_t *args) {
    int i, height = SP(0), weight = W(4);
    (void)h;
    for (i = 0; i < 4; i++) if (!fonts[i].used) break;
    if (i >= 4) { RETW(0); return 1; }
    if (height < 0) height = -height;
    fonts[i].used = 1;
    fonts[i].height = height > 0 ? height : 16;
    fonts[i].bold = weight >= 600;
    RETW((uint16_t)(0x3204 + i));
    return 1;
}

/* OffsetRect(lprc, dx, dy) changes the rectangle in the caller's memory. */
static int api_OffsetRect(Hlew *h, uint16_t *args) {
    uint16_t seg = PSEG(0), off = OFF(0);
    int dx = SP(2), dy = SP(3), i;
    for (i = 0; i < 4; i++) {
        int16_t v = (int16_t)mem_r16(h, seg, (uint16_t)(off + i * 2));
        mem_w16(h, seg, (uint16_t)(off + i * 2), (uint16_t)(v + (i & 1 ? dy : dx)));
    }
    RETW(1);
    return 1;
}

/* DrawText(hdc, lpText, nCount, lpRect, wFormat). The core font has one size,
 * so DT_CENTER, DT_RIGHT, DT_VCENTER and DT_WORDBREAK are honoured. */
static int api_DrawText(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    int n = (int16_t)args[3];
    int fmt = W(6);
    int l, t, r, b, s, lineh, y, i, nlines = 1, linelen = 0;
    char text[512], lines[16][96];

    if (!dc) { RETW(0); return 1; }
    if (n < 0) {
        mem_cstr(h, PSEG(1), OFF(1), text, sizeof(text));
    } else {
        if (n > 511) n = 511;
        mem_copyout(h, PSEG(1), OFF(1), text, (size_t)n);
        text[n] = 0;
    }
    l = (int16_t)mem_r16(h, PSEG(4), OFF(4));
    t = (int16_t)mem_r16(h, PSEG(4), (uint16_t)(OFF(4) + 2));
    r = (int16_t)mem_r16(h, PSEG(4), (uint16_t)(OFF(4) + 4));
    b = (int16_t)mem_r16(h, PSEG(4), (uint16_t)(OFF(4) + 6));
    s = gdi_font_scale(dc);
    lineh = 16 * s;
    lines[0][0] = 0;

    {
        const char *p = text;
        while (*p) {
            char word[64];
            int wl = 0;
            if (*p == '\n') {
                if (nlines < 16) { lines[nlines][0] = 0; nlines++; }
                linelen = 0;
                p++;
                continue;
            }
            while (*p && *p != ' ' && *p != '\n' && wl < 63) word[wl++] = *p++;
            word[wl] = 0;
            while (*p == ' ') p++;
            if (!wl) { if (*p) p++; continue; }
            if (linelen && ((fmt & 0x0010) ? (linelen + 1 + wl) * 8 * s > r - l : 0)) {
                if (nlines >= 16) break;
                lines[nlines][0] = 0;
                nlines++;
                linelen = 0;
            }
            if (linelen && linelen < 95) lines[nlines - 1][linelen++] = ' ';
            for (i = 0; i < wl && linelen < 95; i++) lines[nlines - 1][linelen++] = word[i];
            lines[nlines - 1][linelen] = 0;
        }
    }

    y = (fmt & 0x0004) ? t + ((b - t) - nlines * lineh) / 2 : t;
    for (i = 0; i < nlines; i++) {
        int w = (int)strlen(lines[i]) * 8 * s;
        int x = l;
        if (fmt & 0x0001) x = l + ((r - l) - w) / 2;
        else if (fmt & 0x0002) x = r - w;
        gdi_text(h, dc, x, y, lines[i], dc->text_color, 0);
        y += lineh;
    }
    RETW((uint16_t)(nlines * lineh));
    return 1;
}

static int api_SetPixel(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint32_t old = 0xFFFFFFu;
    if (dc) {
        old = gdi_dc_px(h, dc, SP(1), SP(2));
        gdi_dc_put(h, dc, SP(1), SP(2), pal_color(DW(3)));
    }
    RETL(old);
    return 1;
}
static int api_GetPixel(Hlew *h, uint16_t *args) {
    Dc *dc = ui_dc(h, (uint16_t)args[0]);
    uint32_t c = dc ? gdi_dc_px(h, dc, SP(1), SP(2)) : 0xFFFFFFu;
    RETL(colorref(c));
    return 1;
}

/* ------------------------------------------------------------- MMSYSTEM */

/* The game only needs sound to be accepted, not played. */
static int api_SndPlaySound(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(1); return 1; }
static int api_MciSendString(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }
static int api_MMRet0(Hlew *h, uint16_t *args) { (void)h; (void)args; RETW(0); return 1; }

/* --------------------------------------------------------------- registry */

static const WinApi win16_api[] = {
    /* GDI */
    {"SetBkMode", 4, api_SetBkMode},
    {"SetBkColor", 8, api_SetBkColor},
    {"GetBkColor", 2, api_GetBkColor},
    {"SetTextColor", 8, api_SetTextColor},
    {"GetTextColor", 2, api_GetTextColor},
    {"MoveTo", 6, api_MoveTo},
    {"LineTo", 6, api_LineTo},
    {"Ellipse", 10, api_Ellipse},
    {"Rectangle", 10, api_Rectangle},
    {"RoundRect", 14, api_RoundRect},
    {"PatBlt", 14, api_PatBlt},
    {"TextOut", 12, api_TextOut},
    {"SelectObject", 4, api_SelectObject},
    {"CreateBitmap", 12, api_CreateBitmap},
    {"CreateDIBitmap", 20, api_CreateDIBitmap},
    {"CreatePatternBrush", 2, api_CreatePatternBrush},
    {"CreateSolidBrush", 4, api_CreateSolidBrush},
    {"CreatePen", 8, api_CreatePen},
    {"DeleteObject", 2, api_DeleteObject},
    {"GetDeviceCaps", 4, api_GetDeviceCaps},
    {"GetStockObject", 2, api_GetStockObject},
    {"GetTextExtent", 8, api_GetTextExtent},
    {"GetTextMetrics", 6, api_GetTextMetrics},
    {"UnrealizeObject", 2, api_UnrealizeObject},
    {"CreateCompatibleDC", 2, api_CreateCompatibleDC},
    {"CreateCompatibleBitmap", 6, api_CreateCompatibleBitmap},
    {"DeleteDC", 2, api_DeleteDC},
    {"BitBlt", 20, api_BitBlt},
    {"GetNearestColor", 6, api_GetNearestColor},
    {"SetMapMode", 4, api_SetMapMode},
    {"CreatePalette", 4, api_CreatePalette},
    {"GetPaletteEntries", 10, api_GetPaletteEntries},
    {"SetPaletteEntries", 10, api_SetPaletteEntries},
    {"AnimatePalette", 10, api_AnimatePalette},
    {"ResizePalette", 4, api_ResizePalette},
    {"GetNearestPaletteIndex", 6, api_GetNearestPaletteIndex},
    {"GetSystemPaletteEntries", 10, api_GetSystemPaletteEntries},
    {"SetSystemPaletteUse", 4, api_SetSystemPaletteUse},
    {"GetSystemPaletteUse", 2, api_GetSystemPaletteUse},
    {"UpdateColors", 2, api_UpdateColors},
    {"RealizeDefaultPalette", 2, api_RealizeDefaultPalette},
    {"Polygon", 8, api_Polygon},
    {"CreateFont", 30, api_CreateFont},
    {"SetPixel", 8, api_SetPixel},
    {"GetPixel", 6, api_GetPixel},
    /* KERNEL */
    {"InitTask", 0, api_InitTask},
    {"WaitEvent", 2, api_WaitEvent},
    {"LocalAlloc", 4, api_LocalAlloc},
    {"LocalFree", 2, api_LocalFree},
    {"LocalReAlloc", 6, api_LocalReAlloc},
    {"GlobalReAlloc", 8, api_GlobalReAlloc},
    {"GlobalHandle", 2, api_GlobalHandle},
    {"FreeProcInstance", 2, api_FreeProcInstance},
    {"LockSegment", 2, api_LockSegment},
    {"UnlockSegment", 2, api_UnlockSegment},
    {"GetModuleUsage", 2, api_GetModuleUsage},
    {"MakeProcInstance", 6, api_MakeProcInstance},
    {"GetInstanceData", 8, api_GetInstanceData},
    {"lstrlen", 4, api_lstrlen},
    {"GetProcAddress", 6, api_GetProcAddress},
    {"GetWinFlags", 0, api_GetWinFlags},
    {"GetModuleFileName", 8, api_GetModuleFileName},
    {"GetDOSEnvironment", 0, api_GetDOSEnvironment},
    {"OpenFile", 10, api_OpenFile},
    {"_lopen", 6, api__lopen},
    {"_lcreat", 6, api__lcreat},
    {"_lread", 8, api__lread},
    {"_lwrite", 8, api__lwrite},
    {"_llseek", 8, api__llseek},
    {"_lclose", 2, api__lclose},
    {"LoadLibrary", 4, api_LoadLibrary},
    {"GlobalAlloc", 6, api_GlobalAlloc},
    {"GlobalLock", 2, api_GlobalLock},
    {"GlobalUnlock", 2, api_GlobalUnlock},
    {"GlobalSize", 2, api_GlobalSize},
    {"GlobalFree", 2, api_GlobalFree},
    {"GetVersion", 0, api_GetVersion},
    {"lstrcpy", 8, api_lstrcpy},
    {"Yield", 0, api_Yield},
    {"GetPrivateProfileString", 18, api_GetPrivateProfileString},
    {"LocalLock", 2, api_LocalLock},
    {"LocalUnlock", 2, api_LocalUnlock},
    {"DOS3Call", 0, api_DOS3Call},
    {"GetDesktopWindow", 0, api_GetDesktopWindow},
    {"FatalExit", 2, api_FatalExit},
    {"FatalAppExit", 4, api_FatalAppExit},
    {"GetPrivateProfileInt", 14, api_GetPrivateProfileInt},
    {"GetProfileInt", 10, api_GetProfileInt},
    {"GetProfileString", 18, api_GetProfileString},
    /* USER */
    {"InitApp", 0, api_InitApp},
    {"GetMessage", 10, api_GetMessage},
    {"PeekMessage", 12, api_PeekMessage},
    {"PostMessage", 10, api_PostMessage},
    {"PostQuitMessage", 2, api_PostQuitMessage},
    {"TranslateMessage", 4, api_TranslateMessage},
    {"DispatchMessage", 4, api_DispatchMessage},
    {"RegisterClass", 4, api_RegisterClass},
    {"CreateWindow", 30, api_CreateWindow},
    {"ShowWindow", 4, api_ShowWindow},
    {"UpdateWindow", 2, api_UpdateWindow},
    {"BeginPaint", 6, api_BeginPaint},
    {"EndPaint", 6, api_EndPaint},
    {"GetDC", 2, api_GetDC},
    {"ReleaseDC", 4, api_ReleaseDC},
    {"GetClientRect", 6, api_GetClientRect},
    {"InvalidateRect", 8, api_InvalidateRect},
    {"GetClassWord", 4, api_GetClassWord},
    {"SetClassWord", 6, api_SetClassWord},
    {"GetWindowWord", 4, api_GetWindowWord},
    {"SetWindowWord", 6, api_SetWindowWord},
    {"ClientToScreen", 6, api_ClientToScreen},
    {"FillRect", 8, api_FillRect},
    {"OffsetRect", 8, api_OffsetRect},
    {"DrawText", 14, api_DrawText},
    {"DefWindowProc", 10, api_DefWindowProc},
    {"MessageBox", 12, api_MessageBox},
    {"SetWindowText", 6, api_SetWindowText},
    {"IsIconic", 2, api_IsIconic},
    {"SetWindowPos", 14, api_SetWindowPos},
    {"SetCapture", 2, api_SetCapture},
    {"ReleaseCapture", 0, api_ReleaseCapture},
    {"SetFocus", 2, api_SetFocus},
    {"GetFocus", 0, api_GetFocus},
    {"FindWindow", 8, api_FindWindow},
    {"_wsprintf", -1, api_wsprintf},
    {"SelectPalette", 6, api_SelectPalette},
    {"RealizePalette", 2, api_RealizePalette},
    {"GetActiveWindow", 0, api_GetActiveWindow},
    {"EnableWindow", 4, api_EnableWindow},
    {"SendMessage", 10, api_SendMessage},
    {"GetTickCount", 0, api_GetTickCount},
    {"SetTimer", 10, api_SetTimer},
    {"KillTimer", 4, api_KillTimer},
    {"GetKeyState", 2, api_GetKeyState},
    {"GetSystemMetrics", 2, api_GetSystemMetrics},
    {"LoadCursor", 6, api_LoadCursor},
    {"LoadIcon", 6, api_LoadIcon},
    {"LoadString", 10, api_LoadString},
    {"LoadAccelerators", 6, api_LoadAccelerators},
    {"TranslateAccelerator", 8, api_TranslateAccelerator},
    {"SetCursor", 2, api_SetCursor},
    {"SetCursorPos", 4, api_SetCursorPos},
    {"GetCursorPos", 4, api_GetCursorPos},
    {"ShowCursor", 2, api_ShowCursor},
    {"GetMenu", 2, api_GetMenu},
    {"LoadMenu", 6, api_LoadMenu},
    {"SetMenu", 4, api_SetMenu},
    {"DrawMenuBar", 2, api_DrawMenuBar},
    {"CheckMenuItem", 6, api_CheckMenuItem},
    {"EnableMenuItem", 6, api_EnableMenuItem},
    {"WinHelp", 12, api_WinHelp},
    {"MessageBeep", 2, api_MessageBeep},
    {"DialogBox", 12, api_DialogBox},
    {"EndDialog", 4, api_EndDialog},
    {"SetRect", 12, api_SetRect},
    {"SetRectEmpty", 4, api_SetRectEmpty},
    {"IsRectEmpty", 4, api_IsRectEmpty},
    {"PtInRect", 8, api_PtInRect},
    {"IntersectRect", 12, api_IntersectRect},
    {"IsWindowVisible", 2, api_IsWindowVisible},
    {"GetWindowRect", 6, api_GetWindowRect},
    {"MoveWindow", 12, api_MoveWindow},
    {"AdjustWindowRect", 10, api_AdjustWindowRect},
    {"LoadBitmap", 6, api_LoadBitmap},
    {"GetObject", 8, api_GetObject},
    {NULL, 0, NULL}
};

static const Win16Export *find_table(const char *module) {
    if (!module) return NULL;
    if (module[0] == 'K' || module[0] == 'k') return win16_kernel_ordinals;
    if (module[0] == 'G' || module[0] == 'g') return win16_gdi_ordinals;
    if (module[0] == 'U' || module[0] == 'u') return win16_user_ordinals;
    return NULL;
}

const char *win16_name_for(const char *module, int ordinal) {
    const Win16Export *tab = find_table(module);
    int i;
    if (!tab) return NULL;
    for (i = 0; tab[i].name; i++) if (tab[i].ordinal == ordinal) return tab[i].name;
    return NULL;
}

const WinApi *win16_lookup_name(const char *module, const char *name) {
    int i;
    if (!name) return NULL;
    if (module && (module[0] == 'M' || module[0] == 'm')) {
        static const WinApi mm[] = {
            {"sndPlaySound", 6, api_SndPlaySound},
            {"mciSendString", 12, api_MciSendString},
            {"waveOutGetNumDevs", 0, api_MMRet0},
            {"waveOutOpen", 18, api_MMRet0},
            {"waveOutClose", 2, api_MMRet0},
            {"waveOutPrepareHeader", 8, api_MMRet0},
            {"waveOutUnprepareHeader", 8, api_MMRet0},
            {"waveOutWrite", 8, api_MMRet0},
            {"waveOutReset", 2, api_MMRet0},
            {"timeGetDevCaps", 6, api_MMRet0},
            {"timeBeginPeriod", 2, api_MMRet0},
            {"timeEndPeriod", 2, api_MMRet0},
            {NULL, 0, NULL}
        };
        for (i = 0; mm[i].name; i++)
            if (strcmp(mm[i].name, name) == 0) return &mm[i];
    }
    for (i = 0; win16_api[i].name; i++)
        if (strcmp(win16_api[i].name, name) == 0) return &win16_api[i];
    return NULL;
}

const WinApi *win16_lookup(const char *module, int ordinal) {
    const char *name;
    int i;
    if (module && (module[0] == 'W' || module[0] == 'w') && ordinal == 1) {
        static const WinApi win87em = {"WIN87EM.1", 0, api_Win87em};
        return &win87em;
    }
    if (module && (module[0] == 'S' || module[0] == 's') &&
        (module[1] == 'H' || module[1] == 'h') &&
        (module[2] == 'E' || module[2] == 'e') && ordinal == 22) {
        static const WinApi shellabout = {"ShellAbout", 12, api_ShellAbout};
        return &shellabout;
    }
    name = win16_name_for(module, ordinal);
    if (!name) return NULL;
    for (i = 0; win16_api[i].name; i++)
        if (strcmp(win16_api[i].name, name) == 0) return &win16_api[i];
    return NULL;
}

void user_timers(Hlew *h) {
    int i;
    for (i = 0; i < HLEW_TIMERS; i++) {
        Timer *t = &h->timer[i];
        if (!t->used) continue;
        if (h->clock_ms >= t->next) {
            ui_post(h, t->hwnd, 0x0113, (uint16_t)t->id, 0);
            t->next = h->clock_ms + (uint32_t)t->elapse;
        }
    }
}
