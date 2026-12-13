/* DeskHLE software rasteriser: rectangles, lines, text and bitmaps into the
 * emulator's 32-bit framebuffer. All coordinates entering this file are
 * client coordinates relative to the device context origin; they are
 * converted to screen pixels and clipped here. */
#include "hlew_int.h"
#include "font8x16.h"

static void dc_limits(Hlew *h, Dc *dc, int *l, int *t, int *r, int *b)
{
    int cl = dc->clip.left, ct = dc->clip.top, cr = dc->clip.right, cb = dc->clip.bottom;

    if (cr <= cl || cb <= ct) {         /* no clip recorded: use the screen */
        cl = 0; ct = 0; cr = h->screen_w; cb = h->screen_h;
    }
    if (cl < 0) cl = 0;
    if (ct < 0) ct = 0;
    if (cr > h->screen_w) cr = h->screen_w;
    if (cb > h->screen_h) cb = h->screen_h;
    *l = cl; *t = ct; *r = cr; *b = cb;
}

/* Pixel slot of the DC target: its selected bitmap, or the screen. */
static uint32_t *dc_slot(Hlew *h, Dc *dc, int x, int y)
{
    if (dc->bmp > 0 && dc->bmp <= 64) {
        GdiBmp *b = &h->bmp[dc->bmp - 1];
        if (b->bits == NULL || b->w <= 0 || b->h <= 0) return NULL;
        if (x < 0 || y < 0 || x >= b->w || y >= b->h) return NULL;
        return (uint32_t *)(void *)(b->bits + (size_t)y * b->stride + (size_t)x * 4);
    }
    if (x < 0 || y < 0 || x >= h->screen_w || y >= h->screen_h) return NULL;
    return &h->fb[(unsigned)y * (unsigned)h->screen_w + (unsigned)x];
}

/* A colour with bit 24 set names a palette entry. The screen keeps the entry
 * number of each pixel, so a palette change can recolor it in place. */
static void screen_put(Hlew *h, int off, uint32_t color)
{
    if (color & 0x01000000u) {
        int idx = (int)(color & 0xFFu);
        h->fb_idx[off] = (uint8_t)idx;
        h->fb[off] = 0xFF000000u | (pal_index_rgb(h, idx) & 0x00FFFFFFu);
    } else {
        h->fb_idx[off] = 0xFF;
        h->fb[off] = 0xFF000000u | (color & 0x00FFFFFFu);
    }
}

static void px_dc(Hlew *h, Dc *dc, int x, int y, uint32_t color)
{
    uint32_t *p = dc_slot(h, dc, x, y);
    if (p == NULL) return;
    if (dc->bmp > 0) {
        if (color & 0x01000000u) color = pal_index_rgb(h, (int)(color & 0xFFu));
        *p = 0xFF000000u | (color & 0x00FFFFFFu);
    } else {
        screen_put(h, (int)(p - h->fb), color);
    }
    h->dirty = 1;
}

static uint32_t bmp_px(const GdiBmp *bmp, int sx, int sy);

/* Read one pixel of the DC target in client coordinates. A selected bitmap
 * can have any depth, so its pixels come from bmp_px; the screen is 32-bit. */
uint32_t gdi_dc_px(Hlew *h, Dc *dc, int x, int y)
{
    uint32_t *p;
    if (dc == NULL) return 0xFFFFFFu;
    if (dc->bmp > 0 && dc->bmp <= 64) {
        GdiBmp *b = &h->bmp[dc->bmp - 1];
        if (b->bits && b->w > 0 && b->h > 0 && b->bpp != 32)
            return bmp_px(b, x, y);
    }
    p = dc_slot(h, dc, x + dc->ox, y + dc->oy);
    return p ? (*p & 0x00FFFFFFu) : 0xFFFFFFu;
}

void gdi_dc_put(Hlew *h, Dc *dc, int x, int y, uint32_t color)
{
    if (dc == NULL) return;
    px_dc(h, dc, x + dc->ox, y + dc->oy, color);
}

static void put_px(Hlew *h, Dc *dc, int l, int t, int r, int b, int x, int y, uint32_t color)
{
    if (x < l || x >= r || y < t || y >= b)
        return;
    px_dc(h, dc, x, y, color);
}

void gdi_fill(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color)
{
    int l, t, r, b, x, y, tmp;

    if (dc == NULL) return;
    if (x1 < x0) { tmp = x0; x0 = x1; x1 = tmp; }
    if (y1 < y0) { tmp = y0; y0 = y1; y1 = tmp; }
    dc_limits(h, dc, &l, &t, &r, &b);
    x0 += dc->ox; x1 += dc->ox;
    y0 += dc->oy; y1 += dc->oy;
    if (x0 < l) x0 = l;
    if (y0 < t) y0 = t;
    if (x1 > r) x1 = r;
    if (y1 > b) y1 = b;
    if (x0 >= x1 || y0 >= y1) return;
    if (dc->bmp > 0) {
        for (y = y0; y < y1; y++)
            for (x = x0; x < x1; x++) px_dc(h, dc, x, y, color);
        return;
    }
    for (y = y0; y < y1; y++) {
        int off = (int)((unsigned)y * (unsigned)h->screen_w);
        for (x = x0; x < x1; x++)
            screen_put(h, off + x, color);
    }
    h->dirty = 1;
}

void gdi_rect(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color, int thickness)
{
    int i;

    if (thickness < 1) thickness = 1;
    for (i = 0; i < thickness; i++) {
        gdi_fill(h, dc, x0 + i, y0 + i, x1 - i, y0 + i + 1, color);
        gdi_fill(h, dc, x0 + i, y1 - i - 1, x1 - i, y1 - i, color);
        gdi_fill(h, dc, x0 + i, y0 + i, x0 + i + 1, y1 - i, color);
        gdi_fill(h, dc, x1 - i - 1, y0 + i, x1 - i, y1 - i, color);
    }
}

void gdi_line(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color)
{
    int l, t, r, b;
    int dx, dy, sx, sy, err, e2;

    if (dc == NULL) return;
    dc_limits(h, dc, &l, &t, &r, &b);
    x0 += dc->ox; x1 += dc->ox;
    y0 += dc->oy; y1 += dc->oy;
    dx = x1 > x0 ? x1 - x0 : x0 - x1;
    dy = y1 > y0 ? y1 - y0 : y0 - y1;
    sx = x0 < x1 ? 1 : -1;
    sy = y0 < y1 ? 1 : -1;
    err = dx - dy;
    for (;;) {
        put_px(h, dc, l, t, r, b, x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

int gdi_text_width(const char *s, int bold)
{
    (void)bold;
    return s ? (int)strlen(s) * 8 : 0;
}

/* A created font asks for a pixel height; the built-in glyphs are 16 rows, so
 * the text is enlarged by an integer factor. 1 is the normal size. */
int gdi_font_scale(const Dc *dc)
{
    int s = ((dc->font_height ? dc->font_height : 16) + 8) / 16;
    if (s < 1) s = 1;
    if (s > 8) s = 8;
    return s;
}

int gdi_text_dc_width(Dc *dc, const char *s)
{
    if (dc == NULL || s == NULL) return 0;
    return (int)strlen(s) * 8 * gdi_font_scale(dc);
}

void gdi_text(Hlew *h, Dc *dc, int x, int y, const char *s, uint32_t color, int bold)
{
    int l, t, r, b, scl;
    const unsigned char *font;

    if (dc == NULL || s == NULL) return;
    scl = gdi_font_scale(dc);
    font = (bold || dc->font_bold) ? hlew_font8x16_bold : hlew_font8x16;
    dc_limits(h, dc, &l, &t, &r, &b);
    x += dc->ox;
    y += dc->oy;
    for (; *s; s++) {
        int ch = (unsigned char)*s;
        int gi = (ch >= 32 && ch < 128) ? ch - 32 : '?' - 32;
        int row, col, dy, dx;

        if (x >= r) break;
        if (x + 8 * scl <= l) { x += 8 * scl; continue; }
        for (row = 0; row < 16; row++) {
            unsigned bits = font[gi * 16 + row];
            if (!bits) continue;
            for (col = 0; col < 8; col++) {
                if (!(bits & (0x80u >> col))) continue;
                for (dy = 0; dy < scl; dy++)
                    for (dx = 0; dx < scl; dx++)
                        put_px(h, dc, l, t, r, b, x + col * scl + dx, y + row * scl + dy, color);
            }
        }
        x += 8 * scl;
    }
}

/* Fetch one source pixel of a bitmap as an opaque RGB value. */
static uint32_t bmp_px(const GdiBmp *bmp, int sx, int sy)
{
    int row = bmp->topdown ? sy : bmp->h - 1 - sy;
    const uint8_t *p;

    if (sx < 0 || sy < 0 || sx >= bmp->w || sy >= bmp->h || bmp->bits == NULL)
        return 0xFFFFFFFFu;
    switch (bmp->bpp) {
    case 1: {
        const uint8_t *q = bmp->bits + (size_t)row * bmp->stride + (sx >> 3);
        return (*q & (0x80u >> (sx & 7))) ? bmp->fg : bmp->bg;
    }
    case 4: {
        const uint8_t *q = bmp->bits + (size_t)row * bmp->stride + (sx >> 1);
        int v = (sx & 1) ? (*q & 0x0F) : (*q >> 4);
        return bmp->pal[v];
    }
    case 8:
        p = bmp->bits + (size_t)row * bmp->stride + sx;
        return bmp->pal[p[0]];
    case 24:
        p = bmp->bits + (size_t)row * bmp->stride + (size_t)sx * 3;
        return ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
    case 32:
        p = bmp->bits + (size_t)row * bmp->stride + (size_t)sx * 4;
        return ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
    default:
        return 0xFFFFFFFFu;
    }
}

void gdi_bmp_draw(Hlew *h, Dc *dc, const GdiBmp *bmp, int x, int y, int w, int hgt)
{
    int l, t, r, b, dy, dx;

    if (dc == NULL || bmp == NULL || bmp->w <= 0 || bmp->h <= 0) return;
    if (w <= 0) w = bmp->w;
    if (hgt <= 0) hgt = bmp->h;
    dc_limits(h, dc, &l, &t, &r, &b);
    x += dc->ox;
    y += dc->oy;
    for (dy = 0; dy < hgt; dy++) {
        int sy = (int)((long)dy * bmp->h / hgt);
        int py = y + dy;
        if (py < t || py >= b) continue;
        if (py >= 0 && py < h->screen_h) h->dirty = 1;
        for (dx = 0; dx < w; dx++) {
            int sx = (int)((long)dx * bmp->w / w);
            int px = x + dx;
            if (px < l || px >= r) continue;
            px_dc(h, dc, px, py, bmp_px(bmp, sx, sy));
        }
    }
}

void gdi_bmp_fill(GdiBmp *bmp, uint32_t color)
{
    int row;

    if (bmp == NULL || bmp->bits == NULL) return;
    for (row = 0; row < bmp->h; row++) {
        uint8_t *p = bmp->bits + (size_t)row * bmp->stride;
        int x;
        switch (bmp->bpp) {
        case 1:
            memset(p, 0xFF, (size_t)bmp->stride);
            bmp->fg = color & 0x00FFFFFFu;
            break;
        case 8:
            memset(p, 0, (size_t)bmp->stride);
            break;
        case 24:
            for (x = 0; x < bmp->w; x++) {
                p[x * 3 + 0] = (uint8_t)(color & 0xFF);
                p[x * 3 + 1] = (uint8_t)((color >> 8) & 0xFF);
                p[x * 3 + 2] = (uint8_t)((color >> 16) & 0xFF);
            }
            break;
        case 32:
            for (x = 0; x < bmp->w; x++) {
                p[x * 4 + 0] = (uint8_t)(color & 0xFF);
                p[x * 4 + 1] = (uint8_t)((color >> 8) & 0xFF);
                p[x * 4 + 2] = (uint8_t)((color >> 16) & 0xFF);
                p[x * 4 + 3] = 0;
            }
            break;
        default:
            break;
        }
    }
}

/* Monochrome BitBlt: set bits take the DC text colour, clear bits the
 * background colour. Widths are in pixels, stride in bytes. */
void gdi_bitblt(Hlew *h, Dc *dc, int dx, int dy, int w, int hgt, const uint8_t *bits, int stride)
{
    int l, t, r, b, y, x;

    if (dc == NULL || bits == NULL) return;
    dc_limits(h, dc, &l, &t, &r, &b);
    dx += dc->ox;
    dy += dc->oy;
    for (y = 0; y < hgt; y++) {
        for (x = 0; x < w; x++) {
            int bit = (bits[(size_t)y * stride + (x >> 3)] >> (7 - (x & 7))) & 1;
            put_px(h, dc, l, t, r, b, dx + x, dy + y, bit ? dc->text_color : dc->bk_color);
        }
    }
}
