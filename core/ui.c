/* DeskHLE - window manager, window chrome, input, message queue, dialogs.
 *
 * Windows 3.1 look: teal desktop, grey frames, blue caption bar. The guest
 * paints the client rectangle itself through GDI; this file draws the frame.
 */
#include "hlew_int.h"
#include <stdlib.h>
#include <string.h>

#define FRAME_W 3
#define CAPTION_H 18
#define MENU_H 18

#define COL_DESKTOP 0x008080u
#define COL_FRAME   0xC0C0C0u
#define COL_DARK    0x808080u
#define COL_TITLE_A 0x000080u
#define COL_TITLE_I 0x808080u
#define COL_TITLE_TX 0xFFFFFFu

typedef struct {
    char name[32];
    uint16_t seg, off;
    uint32_t bg;
    char menu_name[32];     /* menu named in the class, empty = none */
    int menu_id;            /* MAKEINTRESOURCE id of the class menu, 0 = none */
} WinClass;

static WinClass classes[8];
static int nclasses;

static int ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* ------------------------------------------------------- screen primitives */

static void px(Hlew *h, int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || x >= h->screen_w || y >= h->screen_h) return;
    h->fb[y * h->screen_w + x] = c | 0xFF000000u;
    h->dirty = 1;
}
static void fill(Hlew *h, int x0, int y0, int x1, int y1, uint32_t c) {
    int x, y;
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->screen_w) x1 = h->screen_w;
    if (y1 > h->screen_h) y1 = h->screen_h;
    c |= 0xFF000000u;
    for (y = y0; y < y1; y++) {
        uint32_t *row = &h->fb[y * h->screen_w];
        for (x = x0; x < x1; x++) row[x] = c;
    }
    h->dirty = 1;
}
static void hline(Hlew *h, int x0, int x1, int y, uint32_t c) { fill(h, x0, y, x1 + 1, y + 1, c); }
static void vline(Hlew *h, int x, int y0, int y1, uint32_t c) { fill(h, x, y0, x + 1, y1 + 1, c); }

static void glyph(Hlew *h, int x, int y, int ch, uint32_t color, int bold) {
    const unsigned char *font = bold ? hlew_font8x16_bold : hlew_font8x16;
    const unsigned char *g;
    int row, col;
    if (ch < 32 || ch > 127) ch = 63;
    g = font + (ch - 32) * 16;
    for (row = 0; row < 16; row++) {
        unsigned char bits = g[row];
        for (col = 0; col < 8; col++)
            if (bits & (0x80 >> col)) px(h, x + col, y + row, color);
    }
}
static void text_raw(Hlew *h, int x, int y, const char *s, uint32_t color, int bold) {
    for (; *s; s++, x += 8) glyph(h, x, y, (unsigned char)*s, color, bold);
}
/* Menu text carries a mnemonic after '&'; draw the text without it. */
static int amp_len(const char *s) {
    int n = 0;
    for (; *s; s++) if (*s != '&') n++;
    return n * 8;
}
static void amp_text(Hlew *h, int x, int y, const char *s, uint32_t color) {
    for (; *s; s++) {
        if (*s == '&') continue;
        glyph(h, x, y, (unsigned char)*s, color, 0);
        x += 8;
    }
}
static int text_w(const char *s, int bold) {
    int n = 0;
    (void)bold;
    while (*s++) n++;
    return n * 8;
}

static void draw_message(Hlew *h);

static void rect3d(Hlew *h, int x0, int y0, int x1, int y1) {
    fill(h, x0, y0, x1, y1, COL_FRAME);
    hline(h, x0, x1 - 1, y0, 0xFFFFFFu);
    vline(h, x0, y0, y1 - 1, 0xFFFFFFu);
    hline(h, x0, x1 - 1, y1 - 1, 0x404040u);
    vline(h, x1 - 1, y0, y1 - 1, 0x404040u);
}

/* ---------------------------------------------------------------- classes */

void ui_init(Hlew *h) {
    int i;
    for (i = 0; i < h->screen_w * h->screen_h; i++) h->fb[i] = COL_DESKTOP | 0xFF000000u;
    h->dirty = 1;
    h->nwin = 0;
    nclasses = 0;
    h->menu_top = -1;
    h->menu_hwnd = 0;
}

Hwnd *ui_find(Hlew *h, uint16_t hwnd) {
    int i;
    for (i = 0; i < h->nwin; i++) if (h->win[i].hwnd == hwnd) return &h->win[i];
    return NULL;
}

int ui_register_class(Hlew *h, const char *name, uint16_t seg, uint16_t off, uint32_t bg,
                      const char *menu_name, int menu_id) {
    (void)h;
    if (nclasses >= 8) return 0;
    memset(&classes[nclasses], 0, sizeof(classes[0]));
    strncpy(classes[nclasses].name, name, sizeof(classes[0].name) - 1);
    classes[nclasses].seg = seg;
    classes[nclasses].off = off;
    classes[nclasses].bg = bg;
    if (menu_name && menu_name[0]) strncpy(classes[nclasses].menu_name, menu_name,
                                           sizeof(classes[0].menu_name) - 1);
    else if (menu_id) classes[nclasses].menu_id = menu_id;
    nclasses++;
    return 1;
}

/* The class menu name is picked up here so CreateWindow can attach a bar. */
uint16_t ui_class_menu(Hlew *h, const char *cls) {
    int i;
    for (i = nclasses - 1; i >= 0; i--) {
        if (!ci_equal(classes[i].name, cls)) continue;
        if (classes[i].menu_name[0]) return ui_load_menu(h, 0, classes[i].menu_name);
        if (classes[i].menu_id) return ui_load_menu(h, classes[i].menu_id, NULL);
        return 0;
    }
    return 0;
}

int ui_find_class(Hlew *h, const char *name, uint16_t *seg, uint16_t *off) {
    int i;
    (void)h;
    for (i = nclasses - 1; i >= 0; i--) {
        if (ci_equal(classes[i].name, name)) {
            *seg = classes[i].seg;
            *off = classes[i].off;
            return 1;
        }
    }
    if (ci_equal(name, "STATIC") || ci_equal(name, "BUTTON") ||
        ci_equal(name, "EDIT") || ci_equal(name, "LISTBOX")) {
        *seg = 0;
        *off = 0;
        return 1;
    }
    return 0;
}

uint32_t ui_class_bg(Hlew *h, const char *name) {
    int i;
    (void)h;
    for (i = nclasses - 1; i >= 0; i--)
        if (ci_equal(classes[i].name, name)) return classes[i].bg;
    return 0xFFFFFFu;
}

static void frame_metrics(Hlew *h, Hwnd *w) {
    int cx = w->cx, cy = w->cy;
    uint32_t st = w->style;
    int captioned = (st & 0x00C00000u) == 0x00C00000u;   /* WS_CAPTION */
    int border = captioned ? FRAME_W : ((st & 0x00800000u) ? 1 : 0);
    int cap = captioned ? CAPTION_H : 0;
    if (w->menu_data) cap += MENU_H;
    (void)h;
    if (cx < 16) cx = 16;
    if (cy < 16) cy = 16;
    w->client.left = (int16_t)(w->x + border);
    w->client.top = (int16_t)(w->y + cap);
    w->client.right = (int16_t)(w->x + cx - border);
    w->client.bottom = (int16_t)(w->y + cy - border);
}

/* ------------------------------------------------------------------ menus */

static int menu_str(const uint8_t *r, int len, int p, char *out, int cap) {
    int i = 0;
    while (p < len && r[p]) {
        if (i < cap - 1) out[i++] = (char)r[p];
        p++;
    }
    out[i] = 0;
    return p + 1;
}

static void copy_text(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int menu_add_top(Menu *m, const char *text) {
    int i;
    if (m->ntop >= 8) return -1;
    i = m->ntop++;
    copy_text(m->top[i].text, sizeof(m->top[i].text), text);
    m->top[i].first = m->nitems;
    m->top[i].count = 0;
    m->top[i].x = 0;
    m->top[i].w = 0;
    return i;
}

static void menu_add_item(Menu *m, int top, uint16_t id, uint16_t flags, const char *text) {
    if (top < 0 || top >= m->ntop || m->nitems >= 96) return;
    m->item[m->nitems].id = id;
    m->item[m->nitems].flags = flags;
    copy_text(m->item[m->nitems].text, sizeof(m->item[m->nitems].text), text);
    {   /* a tab separates the accelerator; the font has no tab glyph */
        char *t = m->item[m->nitems].text;
        for (; *t; t++) if (*t == '\t') *t = ' ';
    }
    m->nitems++;
    m->top[top].count++;
}

/* Each item is [flags word][id word][text]; a popup may hold the offset of its
 * own list, or the list may follow the title directly (old resource
 * compilers wrote it that way). MF_END closes the list of one popup. */
static int menu_parse(Hlew *h, Menu *m, const uint8_t *r, int len, int p, int top, int depth) {
    int guard = 0;
    (void)h;
    if (depth > 2) return len;
    while (p + 2 <= len && guard++ < 128) {
        uint16_t flags = (uint16_t)(r[p] | (r[p + 1] << 8));
        char text[48];
        p += 2;
        if (flags & 0x0010) {            /* popup */
            int off = -1, t;
            if (p + 2 <= len) {
                int v = r[p] | (r[p + 1] << 8);
                if (v >= 6 && v + 4 <= len) off = v;
            }
            if (off >= 0) p += 2;
            p = menu_str(r, len, p, text, sizeof(text));
            t = (top >= 0) ? top : menu_add_top(m, text);
            if (t < 0) return len;
            if (off >= 0) {
                int np = off;
                if (np + 4 <= len && r[np] == 0 && r[np + 1] == 0 &&
                    r[np + 2] == 0 && r[np + 3] == 0) np += 4;
                p = menu_parse(h, m, r, len, np, t, depth + 1);
            } else {
                p = menu_parse(h, m, r, len, p, t, depth + 1);
            }
        } else {
            int id;
            if (p + 2 > len) return len;
            id = r[p] | (r[p + 1] << 8);
            p += 2;
            p = menu_str(r, len, p, text, sizeof(text));
            menu_add_item(m, top, (uint16_t)id, flags, text);
        }
        if (flags & 0x0080) return p;    /* MF_END */
    }
    return p;
}

/* Older resource compilers wrote menus without the four byte header and with
 * one flag byte per entry: a popup is [flags][text] with no id, an item is
 * [flags][id word][text]. Items belong to the popup before them, and MF_END on
 * an item closes the menu. */
static int menu_parse_compact(Hlew *h, Menu *m, const uint8_t *r, int len) {
    int p = 0, top = -1;
    (void)h;
    while (p + 1 < len) {
        int flags = r[p++];
        char text[48];
        if (flags & 0x10) {
            p = menu_str(r, len, p, text, sizeof(text));
            top = menu_add_top(m, text);
            continue;
        }
        if (p + 2 > len) break;
        {
            int id = r[p] | (r[p + 1] << 8);
            p += 2;
            p = menu_str(r, len, p, text, sizeof(text));
            menu_add_item(m, top, (uint16_t)id, (uint16_t)(flags & 0x08 ? 0x0008 : 0), text);
        }
        if (flags & 0x80) {
            /* MF_END closes this popup; the menu ends unless a popup follows */
            if (p >= len || !(r[p] & 0x10)) return p;
        }
    }
    return p;
}

uint16_t ui_load_menu(Hlew *h, int name_id, const char *name) {
    const uint8_t *r;
    int len = 0, i;
    Menu *m;

    for (i = 0; i < (int)(sizeof(h->menus) / sizeof(h->menus[0])); i++)
        if (!h->menus[i].used) break;
    if (i >= (int)(sizeof(h->menus) / sizeof(h->menus[0]))) return 0;
    r = ne_resource(h, 4 /* RT_MENU */, name_id, name, &len);
    if (!r || len < 8) return 0;
    m = &h->menus[i];
    memset(m, 0, sizeof(*m));
    m->used = 1;
    if (r[0] || r[1]) menu_parse_compact(h, m, r, len);
    else menu_parse(h, m, r, len, 4, -1, 0);
    if (!m->ntop) {
        m->used = 0;
        return 0;
    }
    win16_log(h, "LoadMenu -> %d popups", m->ntop);
    return (uint16_t)(0x5000 + i);
}

Menu *ui_menu(Hlew *h, uint16_t handle) {
    int i;
    if (handle < 0x5000) return NULL;
    i = handle - 0x5000;
    if (i >= (int)(sizeof(h->menus) / sizeof(h->menus[0]))) return NULL;
    return h->menus[i].used ? &h->menus[i] : NULL;
}

void ui_set_window_menu(Hlew *h, Hwnd *w, uint16_t handle) {
    if (!w) return;
    w->menu = handle;
    w->menu_data = ui_menu(h, handle);
    frame_metrics(h, w);
    h->clear_desktop = 1;
    if (w->visible) fill(h, w->client.left, w->client.top, w->client.right, w->client.bottom, w->bg);
    ui_compose(h);
}

static void menu_bar(Hlew *h, Hwnd *w) {
    Menu *m = w->menu_data;
    int border = (w->style & 0x00C00000u) == 0x00C00000u ? FRAME_W :
                 ((w->style & 0x00800000u) ? 1 : 0);
    int y = w->client.top - MENU_H;
    int x = w->client.left - border;
    int right = w->client.right + border;
    int i;
    fill(h, x, y, right, y + MENU_H, COL_FRAME);
    for (i = 0; i < m->ntop; i++) {
        int tw = amp_len(m->top[i].text) + 12;
        m->top[i].x = x;
        m->top[i].w = tw;
        if (h->menu_hwnd == w->hwnd && h->menu_top == i) {
            fill(h, x, y, x + tw, y + MENU_H - 2, COL_TITLE_A);
            amp_text(h, x + 6, y + 1, m->top[i].text, COL_TITLE_TX);
        } else {
            amp_text(h, x + 6, y + 1, m->top[i].text, 0x000000u);
        }
        x += tw;
    }
    hline(h, x, right - 1, y + MENU_H - 1, COL_DARK);
}

static void menu_popup_geom(Hlew *h, Hwnd *w, Menu *m, int *px, int *py, int *pw, int *ph) {
    int i, wid = 48, hgt = 4;
    for (i = 0; i < m->top[h->menu_top].count; i++) {
        const MenuItem *it = &m->item[m->top[h->menu_top].first + i];
        int tw = amp_len(it->text) + 40;
        if (tw > wid) wid = tw;
        hgt += it->text[0] ? 17 : 7;
    }
    *px = m->top[h->menu_top].x - 2;
    *py = w->client.top;
    *pw = wid;
    *ph = hgt;
}

static void menu_popup_draw(Hlew *h) {
    Hwnd *w = ui_find(h, h->menu_hwnd);
    Menu *m;
    int x, y, pw, ph, i, row;
    if (!w || !w->menu_data) return;
    if (h->menu_top < 0 || h->menu_top >= w->menu_data->ntop) return;
    m = w->menu_data;
    menu_popup_geom(h, w, m, &x, &y, &pw, &ph);
    if (x + pw > h->screen_w) x = h->screen_w - pw;
    if (x < 0) x = 0;
    rect3d(h, x, y, x + pw, y + ph);
    fill(h, x + 2, y + 2, x + pw - 2, y + ph - 2, 0xFFFFFFu);
    row = y + 2;
    for (i = 0; i < m->top[h->menu_top].count; i++) {
        const MenuItem *it = &m->item[m->top[h->menu_top].first + i];
        if (!it->text[0]) {
            hline(h, x + 5, x + pw - 6, row + 3, COL_DARK);
            row += 7;
            continue;
        }
        if (h->menu_hover == i) {
            fill(h, x + 2, row, x + pw - 2, row + 17, COL_TITLE_A);
            amp_text(h, x + 8, row, it->text, COL_TITLE_TX);
        } else {
            amp_text(h, x + 8, row, it->text, 0x000000u);
        }
        row += 17;
    }
}

static int menu_popup_hit(Hlew *h, Hwnd *w, Menu *m, int x, int y) {
    int x0, y0, pw, ph, i, row;
    if (h->menu_top < 0 || h->menu_top >= m->ntop) return -1;
    menu_popup_geom(h, w, m, &x0, &y0, &pw, &ph);
    if (x < x0 || x >= x0 + pw || y < y0 || y >= y0 + ph) return -1;
    row = y0 + 2;
    for (i = 0; i < m->top[h->menu_top].count; i++) {
        const MenuItem *it = &m->item[m->top[h->menu_top].first + i];
        int hgt = it->text[0] ? 17 : 7;
        if (y >= row && y < row + hgt) return it->text[0] ? i : -2;
        row += hgt;
    }
    return -1;
}

/* The popup and the message box cover the client, and the client belongs to
 * the program. Ask it to paint again so the covered pixels go away. */
static void repaint_all(Hlew *h) {
    int i;
    h->clear_desktop = 1;
    for (i = 0; i < h->nwin; i++) {
        if (!h->win[i].visible) continue;
        h->win[i].needs_bg = 1;
        ui_post(h, h->win[i].hwnd, 0x000F, 0, 0);
    }
    ui_compose(h);
}

void ui_menu_close(Hlew *h) {
    if (h->menu_top >= 0 || h->menu_hwnd) {
        h->menu_hwnd = 0;
        h->menu_top = -1;
        h->menu_hover = -1;
        repaint_all(h);
    }
}

/* Opens or selects a menu with a press. Returns 1 when the press belongs to
 * the menu, so the program does not get it. */
int ui_menu_click(Hlew *h, int x, int y, int buttons) {
    int i;
    if (!(buttons & 1)) return 0;
    if (h->menu_hwnd) {
        Hwnd *w = ui_find(h, h->menu_hwnd);
        if (w && w->menu_data) {
            Menu *m = w->menu_data;
            int idx = menu_popup_hit(h, w, m, x, y);
            if (idx >= 0) {
                uint16_t id = m->item[m->top[h->menu_top].first + idx].id;
                win16_log(h, "menu command %d to %04x", id, w->hwnd);
                ui_post(h, w->hwnd, 0x0111, id, 0);
            }
        }
        ui_menu_close(h);
        return 1;
    }
    for (i = h->nwin - 1; i >= 0; i--) {
        Hwnd *w = &h->win[i];
        int bar_y, j;
        if (!w->visible || !w->menu_data) continue;
        bar_y = w->client.top - MENU_H;
        if (y < bar_y || y >= bar_y + MENU_H) continue;
        for (j = 0; j < w->menu_data->ntop; j++) {
            int tx = w->menu_data->top[j].x;
            if (x >= tx && x < tx + w->menu_data->top[j].w) {
                h->menu_hwnd = w->hwnd;
                h->menu_top = j;
                h->menu_hover = -1;
                h->hwnd_active = w->hwnd;
                ui_compose(h);
                return 1;
            }
        }
    }
    return 0;
}

void ui_move_window(Hlew *h, Hwnd *w, int x, int y, int cx, int cy) {
    if (!w) return;
    w->x = (int16_t)x;
    w->y = (int16_t)y;
    w->cx = (int16_t)cx;
    w->cy = (int16_t)cy;
    frame_metrics(h, w);
    w->needs_bg = 1;
    h->clear_desktop = 1;
    ui_compose(h);
}

uint16_t ui_create_window(Hlew *h, uint16_t parent, const char *cls, const char *title,
                          int x, int y, int cx, int cy, uint32_t style, uint16_t menu) {
    Hwnd *w;
    uint16_t seg = 0, off = 0;
    if (h->nwin >= 128) return 0;
    w = &h->win[h->nwin];
    memset(w, 0, sizeof(*w));
    w->hwnd = h->next_hwnd;
    h->next_hwnd = (uint16_t)(h->next_hwnd + 4);
    w->parent = parent;
    w->x = (int16_t)x;
    w->y = (int16_t)y;
    /* A child window is placed in the client area of its parent; the program
     * passes coordinates relative to that client origin. */
    if ((style & 0x40000000u) && parent) {
        Hwnd *p = ui_find(h, parent);
        if (p) {
            w->x = (int16_t)(p->client.left + w->x);
            w->y = (int16_t)(p->client.top + w->y);
        }
    }
    w->cx = (int16_t)cx;
    w->cy = (int16_t)cy;
    w->style = style;
    w->menu = menu;
    w->bg = ui_class_bg(h, cls);
    w->needs_bg = 1;
    h->clear_desktop = 1;
    strncpy(w->title, title ? title : "", sizeof(w->title) - 1);
    if (!ui_find_class(h, cls, &seg, &off)) { seg = 0; off = 0; }
    w->wndproc_seg = seg;
    w->wndproc_off = off;
    frame_metrics(h, w);
    h->nwin++;
    return w->hwnd;
}

void ui_set_wndproc(Hlew *h, uint16_t hwnd, uint16_t seg, uint16_t off) {
    Hwnd *w = ui_find(h, hwnd);
    if (w) { w->wndproc_seg = seg; w->wndproc_off = off; }
}

/* ------------------------------------------------------------------ queue */

void ui_post(Hlew *h, uint16_t hwnd, uint16_t msg, uint16_t wp, int32_t lp) {
    int next = (h->qtail + 1) % 64;
    if (next == h->qhead) return;
    h->queue[h->qtail].hwnd = hwnd;
    h->queue[h->qtail].message = msg;
    h->queue[h->qtail].wparam = wp;
    h->queue[h->qtail].lparam = lp;
    h->queue[h->qtail].time = h->clock_ms;
    h->qtail = next;
    h->state = 1;
}

int ui_next_msg(Hlew *h, Msg *m) {
    if (h->qhead == h->qtail) return 0;
    *m = h->queue[h->qhead];
    h->qhead = (h->qhead + 1) % 64;
    return 1;
}

int ui_peek_msg(Hlew *h, uint16_t hwnd, uint16_t min, uint16_t max, Msg *m, int *index) {
    int i = h->qhead;
    while (i != h->qtail) {
        Msg *q = &h->queue[i];
        int ok = 1;
        if (hwnd && q->hwnd != hwnd) ok = 0;
        if (min && max && !(q->message >= min && q->message <= max)) ok = 0;
        if (ok) {
            *m = *q;
            if (index) *index = i;
            return 1;
        }
        i = (i + 1) % 64;
    }
    return 0;
}

void ui_remove_msg(Hlew *h, int index) {
    int i = index;
    while (i != h->qtail) {
        int n = (i + 1) % 64;
        if (n == h->qtail) break;
        h->queue[i] = h->queue[n];
        i = n;
    }
    if (h->qtail != h->qhead) h->qtail = (h->qtail + 63) % 64;
}

void ui_invalidate(Hlew *h, uint16_t hwnd) {
    Hwnd *w = ui_find(h, hwnd);
    if (!w || !w->visible) return;
    w->dirty = 1;
    ui_post(h, hwnd, 0x000F, 0, 0);
}

/* -------------------------------------------------------------------- DCs */

uint16_t ui_get_dc(Hlew *h, uint16_t hwnd) {
    Hwnd *w = ui_find(h, hwnd);
    int i;
    Dc *dc;
    if (!w) return 0;
    for (i = 0; i < HLEW_DCS; i++) {
        if (!h->dc[i].used) {
            dc = &h->dc[i];
            memset(dc, 0, sizeof(*dc));
            dc->used = 1;
            dc->hdc = h->next_hdc++;
            dc->hwnd = hwnd;
            dc->ox = w->client.left;
            dc->oy = w->client.top;
            dc->clip.left = w->client.left;
            dc->clip.top = w->client.top;
            dc->clip.right = w->client.right;
            dc->clip.bottom = w->client.bottom;
            dc->text_color = 0x00000000u;
            dc->bk_color = 0x00FFFFFFu;
            dc->bk_mode = 2;
            dc->brush = 0x3000;
            dc->brush_color = 0xFFFFFFu;
            dc->pen = 0x3100;
            dc->pen_color = 0x000000u;
            return dc->hdc;
        }
    }
    return 0;
}

void ui_release_dc(Hlew *h, uint16_t hdc) {
    int i;
    for (i = 0; i < HLEW_DCS; i++) if (h->dc[i].used && h->dc[i].hdc == hdc) h->dc[i].used = 0;
}

Dc *ui_dc(Hlew *h, uint16_t hdc) {
    int i;
    for (i = 0; i < HLEW_DCS; i++) if (h->dc[i].used && h->dc[i].hdc == hdc) return &h->dc[i];
    return NULL;
}

/* ----------------------------------------------------------------- chrome */

static void draw_frame(Hlew *h, Hwnd *w) {
    int x = w->x, y = w->y, cx = w->cx, cy = w->cy;
    int i;
    for (i = 0; i < FRAME_W; i++) {
        hline(h, x + i, x + cx - 1 - i, y + i, i == 0 ? 0x000000u : COL_FRAME);
        hline(h, x + i, x + cx - 1 - i, y + cy - 1 - i, i == 0 ? 0x000000u : COL_FRAME);
        vline(h, x + i, y + i, y + cy - 1 - i, i == 0 ? 0x000000u : COL_FRAME);
        vline(h, x + cx - 1 - i, y + i, y + cy - 1 - i, i == 0 ? 0x000000u : COL_FRAME);
    }
}

static void draw_caption(Hlew *h, Hwnd *w, int active) {
    int x = w->x, y = w->y, cx = w->cx;
    uint32_t bar = active ? COL_TITLE_A : COL_TITLE_I;
    const char *t = w->title[0] ? w->title : h->title;
    int tw, tx, ty;

    draw_frame(h, w);
    /* The caption band fills CAPTION_H. It was 4 pixels short, and the menu
     * bar starts at the band's end, so the desktop showed through the gap. */
    fill(h, x + FRAME_W, y + FRAME_W, x + cx - FRAME_W, y + FRAME_W + CAPTION_H, bar);
    /* system menu box */
    fill(h, x + FRAME_W + 1, y + FRAME_W + 2, x + FRAME_W + 15, y + FRAME_W + CAPTION_H - 4, COL_FRAME);
    hline(h, x + FRAME_W + 4, x + FRAME_W + 11, y + FRAME_W + 7, 0x000000u);
    tw = text_w(t, 1);
    tx = x + (cx - tw) / 2;
    if (tx < x + FRAME_W + 18) tx = x + FRAME_W + 18;
    ty = y + FRAME_W + 2;
    text_raw(h, tx, ty, t, COL_TITLE_TX, 1);
}

void draw_controls(Hlew *h, Hwnd *w) {
    int i;
    for (i = 0; i < h->nctl; i++) {
        Control *c = &h->ctl[i];
        int x, y;
        if (!c->visible || c->parent != w->hwnd) continue;
        x = w->x + c->x;
        y = w->y + c->y;
        if (c->cls == 2) {
            rect3d(h, x, y, x + c->cx, y + c->cy);
            fill(h, x + 2, y + 2, x + c->cx - 2, y + c->cy - 2, COL_FRAME);
            text_raw(h, x + (c->cx - text_w(c->text, 0)) / 2, y + (c->cy - 16) / 2,
                     c->text, 0x000000u, 0);
        } else {
            text_raw(h, x, y, c->text, 0x000000u, 0);
        }
    }
}

void ui_compose(Hlew *h) {
    int i;
    { int k; for (k = 0; k < h->nwin; k++)
        win16_log(h, "compose win %04x vis=%d rect=%d,%d %dx%d style=%08lx", h->win[k].hwnd,
                  h->win[k].visible, h->win[k].x, h->win[k].y, h->win[k].cx, h->win[k].cy,
                  (unsigned long)h->win[k].style); }
    /* The client area belongs to the program: it paints there through a device
     * context that shares the framebuffer. So the desktop is only cleared when
     * the window layout changes, and the client is only erased once per show. */
    if (h->clear_desktop) {
        fill(h, 0, 0, h->screen_w, h->screen_h, COL_DESKTOP);
        h->clear_desktop = 0;
        /* Clearing the desktop also erases the client areas, so put the class
         * background back. The program paints on top from its WM_PAINT. */
        for (i = 0; i < h->nwin; i++) {
            Hwnd *w = &h->win[i];
            if (!w->visible) continue;
            fill(h, w->client.left, w->client.top, w->client.right, w->client.bottom, w->bg);
            /* Clearing the screen also invalidates every client, so ask the
             * program to paint again on top of the background. */
            ui_post(h, w->hwnd, 0x000F, 0, 0);
        }
    }
    for (i = 0; i < h->nwin; i++) {
        Hwnd *w = &h->win[i];
        if (!w->visible) continue;
        if (w->is_dialog) {
            rect3d(h, w->x, w->y, w->x + w->cx, w->y + w->cy);
            fill(h, w->x + 2, w->y + 2, w->x + w->cx - 2, w->y + 2 + CAPTION_H, COL_TITLE_A);
            text_raw(h, w->x + 6, w->y + 3, w->title, COL_TITLE_TX, 1);
            fill(h, w->x + 4, w->y + CAPTION_H + 4, w->x + w->cx - 4, w->y + w->cy - 4, COL_FRAME);
            draw_controls(h, w);
        } else if ((w->style & 0x00C00000u) == 0x00C00000u) {
            draw_caption(h, w, h->hwnd_active == w->hwnd || h->nwin == 1);
            if (w->menu_data) menu_bar(h, w);
        } else if (w->style & 0x00800000u) {
            draw_frame(h, w);
            if (w->menu_data) menu_bar(h, w);
        } else if (w->menu_data) {
            menu_bar(h, w);
        }
    }
    if (h->mbox_active) draw_message(h);
    if (h->menu_hwnd) menu_popup_draw(h);
    h->dirty = 1;
}

/* -------------------------------------------------------------- hit tests */

Hwnd *ui_window_at(Hlew *h, int x, int y, int *cx, int *cy) {
    int i;
    for (i = h->nwin - 1; i >= 0; i--) {
        Hwnd *w = &h->win[i];
        if (!w->visible) continue;
        if (x >= w->x && x < w->x + w->cx && y >= w->y && y < w->y + w->cy) {
            *cx = x - w->client.left;
            *cy = y - w->client.top;
            return w;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ input */

void hlew_mouse(Hlew *h, int x, int y, int buttons) {
    int cx = 0, cy = 0;
    Hwnd *w;
    uint16_t target;
    int32_t lp;

    if (!h) return;
    h->mouse_x = x;
    h->mouse_y = y;

    if (h->mbox_active) {
        if (!(buttons & 1) && (h->mouse_btn & 1)) {
            if (h->mbox_armed) h->mbox_armed = 0;   /* the press that opened it */
            else ui_close_message(h);
        }
        h->mouse_btn = buttons;
        h->state = 1;
        return;
    }

    if (ui_menu_click(h, x, y, buttons)) {
        h->mouse_btn = buttons;
        h->state = 1;
        if (buttons & 1) h->menu_swallow_up = 1;
        return;
    }
    if (!buttons && h->menu_swallow_up) {
        /* the release of a menu press belongs to the menu, not to the window */
        h->menu_swallow_up = 0;
        h->mouse_btn = 0;
        h->state = 1;
        return;
    }

    w = ui_window_at(h, x, y, &cx, &cy);
    target = h->hwnd_capture ? h->hwnd_capture : (w ? w->hwnd : 0);
    if (target) {
        Hwnd *tw = ui_find(h, target);
        if (tw) { cx = x - tw->client.left; cy = y - tw->client.top; }
    }
    lp = (int32_t)((uint32_t)(uint16_t)cx | ((uint32_t)(uint16_t)cy << 16));

    if (h->mouse_btn != buttons) {
        int changed = h->mouse_btn ^ buttons;
        if (changed & 1) {
            if (buttons & 1) {
                ui_post(h, target, 0x0201, 1, lp);
                h->hwnd_active = target;
            } else {
                ui_post(h, target, 0x0202, 0, lp);
            }
        }
        if (changed & 2) {
            if (buttons & 2) ui_post(h, target, 0x0204, 2, lp);
            else ui_post(h, target, 0x0205, 0, lp);
        }
        h->mouse_btn = buttons;
    } else if (buttons & 1) {
        ui_post(h, target, 0x0200, 1, lp);
    } else if (w) {
        h->mouse_btn_prev = w->hwnd;
        ui_post(h, w->hwnd, 0x0200, 0, lp);
    }

    if ((buttons & 1) && w && w->is_dialog) {
        int i;
        for (i = 0; i < h->nctl; i++) {
            Control *c = &h->ctl[i];
            int px = w->x + c->x, py = w->y + c->y;
            if (c->parent == w->hwnd && x >= px && x < px + c->cx &&
                y >= py && y < py + c->cy && c->cls == 2) {
                ui_post(h, w->hwnd, 0x0111, c->id, 0);
                break;
            }
        }
    }
}

void hlew_key(Hlew *h, int vk, int down) {
    uint16_t target;
    if (!h) return;
    target = h->hwnd_active;
    if (!target) return;
    ui_post(h, target, down ? 0x0100 : 0x0101, (uint16_t)vk, down ? 1 : 0xC0000001);
}

void hlew_char(Hlew *h, int ch) {
    uint16_t target;
    if (!h) return;
    target = h->hwnd_active;
    if (!target) return;
    ui_post(h, target, 0x0102, (uint16_t)ch, 1);
}

/* --------------------------------------------------------------- controls */

void ui_add_control(Hlew *h, uint16_t parent, int cls, int x, int y, int cx, int cy,
                    uint16_t id, const char *text) {
    Control *c;
    if (h->nctl >= 64) return;
    c = &h->ctl[h->nctl++];
    memset(c, 0, sizeof(*c));
    c->id = id;
    c->parent = parent;
    c->x = (int16_t)x;
    c->y = (int16_t)y;
    c->cx = (int16_t)cx;
    c->cy = (int16_t)cy;
    c->cls = cls;
    c->visible = 1;
    strncpy(c->text, text ? text : "", sizeof(c->text) - 1);
}

/* ----------------------------------------------------------------- dialogs */

/* One line of message text, cut to the width of the box. */
static void message_line(Hlew *h, int x, int y, const char *s, int cols) {
    char line[80];
    int i = 0;
    while (*s && (unsigned char)*s >= 32 && i < cols && i < (int)sizeof(line) - 1) line[i++] = *s++;
    line[i] = 0;
    text_raw(h, x, y, line, 0x000000u, 0);
}

/* Word wrap; counts the lines when h is NULL, draws them otherwise. */
static int wrapped(Hlew *h, int x, int y, const char *s, int cols, int draw) {
    char line[96], word[64];
    int li = 0, row = 0;
    line[0] = 0;
    while (*s) {
        int wl = 0, k;
        if (*s == '\n') {
            s++;
            if (draw) text_raw(h, x, y + row * 18, line, 0x000000u, 0);
            row++;
            li = 0;
            line[0] = 0;
            continue;
        }
        while (*s == ' ') s++;
        while (s[wl] && s[wl] != ' ' && s[wl] != '\n' && wl < (int)sizeof(word) - 1)
            word[wl] = s[wl], wl++;
        s += wl;
        if (!wl) { if (*s) s++; continue; }
        if (li && li + 1 + wl > cols) {
            if (draw) text_raw(h, x, y + row * 18, line, 0x000000u, 0);
            row++;
            li = 0;
            line[0] = 0;
        }
        if (li && li < (int)sizeof(line) - 1) line[li++] = ' ';
        for (k = 0; k < wl && li < (int)sizeof(line) - 1; k++) line[li++] = word[k];
        line[li] = 0;
    }
    if (li || row == 0) {
        if (draw) text_raw(h, x, y + row * 18, line, 0x000000u, 0);
        row++;
    }
    return row;
}

/* The box is drawn from the stored text on every compose, so a program that
 * repaints its client does not wipe it. */
static void draw_message(Hlew *h) {
    int x = h->mbox_x, y = h->mbox_y, w = h->mbox_w, hh = h->mbox_h;
    int cols = (w - 32) / 8;
    rect3d(h, x, y, x + w, y + hh);
    fill(h, x, y, x + w, y + CAPTION_H, COL_TITLE_A);
    message_line(h, x + 6, y + 2, h->mbox_cap, (w - 12) / 8);
    fill(h, x + 4, y + CAPTION_H + 4, x + w - 4, y + hh - 4, COL_FRAME);
    wrapped(h, x + 12, y + 26, h->mbox_text, cols, 1);
    rect3d(h, x + w / 2 - 30, y + hh - 30, x + w / 2 + 30, y + hh - 8);
    text_raw(h, x + w / 2 - 12, y + hh - 26, "OK", 0x000000u, 0);
}

void ui_show_message(Hlew *h, const char *text, const char *caption) {
    int lines, w = 320, hh, x, y, cols;
    size_t n;

    if (w > h->screen_w - 20) w = h->screen_w - 20;
    cols = (w - 32) / 8;
    lines = wrapped(NULL, 0, 0, text, cols, 0);
    hh = 40 + lines * 18 + 30;
    if (hh > h->screen_h - 20) hh = h->screen_h - 20;
    x = (h->screen_w - w) / 2;
    y = (h->screen_h - hh) / 2;
    h->mbox_x = x; h->mbox_y = y; h->mbox_w = w; h->mbox_h = hh;
    n = strlen(text);
    if (n >= sizeof(h->mbox_text)) n = sizeof(h->mbox_text) - 1;
    memcpy(h->mbox_text, text, n);
    h->mbox_text[n] = 0;
    copy_text(h->mbox_cap, sizeof(h->mbox_cap), caption);
    h->mbox_active = 1;
    h->mbox_armed = (h->mouse_btn & 1) ? 1 : 0;
    ui_compose(h);
}

void ui_close_message(Hlew *h) {
    h->mbox_active = 0;
    repaint_all(h);
}

/* Minimal DLGTEMPLATE reader: style, cdit, x, y, cx, cy then items. */
static uint16_t rdw(Hlew *h, uint16_t seg, uint16_t *off) {
    uint16_t v = mem_r16(h, seg, *off);
    *off = (uint16_t)(*off + 2);
    return v;
}
static void rdstr(Hlew *h, uint16_t seg, uint16_t *off, char *buf, int cap) {
    int i = 0;
    for (;;) {
        uint8_t c = mem_r8(h, seg, *off);
        *off = (uint16_t)(*off + 1);
        if (!c) break;
        if (i < cap - 1) buf[i++] = (char)c;
    }
    buf[i] = 0;
}

static int dlg_dispatch(Hlew *h, Msg *m) {
    int16_t a[5];
    a[0] = (int16_t)m->hwnd;
    a[1] = (int16_t)m->message;
    a[2] = (int16_t)m->wparam;
    a[3] = (int16_t)((uint32_t)m->lparam >> 16);
    a[4] = (int16_t)((uint32_t)m->lparam & 0xFFFF);
    return (int)call_guest(h, h->dlg_proc_seg, h->dlg_proc_off, 10, a);
}

int ui_dialog_run(Hlew *h, uint16_t inst, uint16_t tseg, uint16_t toff,
                  uint16_t parent, uint16_t pseg, uint16_t poff) {
    Hwnd *w;
    int i, nctl;
    uint16_t off = toff;
    uint32_t style;
    int x, y, cx, cy;
    char cls[32], title[128];

    if (!h->dlg_active) {
        style = (uint32_t)rdw(h, tseg, &off);
        style |= (uint32_t)rdw(h, tseg, &off) << 16;
        nctl = mem_r8(h, tseg, off); off++;
        x = (int16_t)rdw(h, tseg, &off);
        y = (int16_t)rdw(h, tseg, &off);
        cx = (int16_t)rdw(h, tseg, &off);
        cy = (int16_t)rdw(h, tseg, &off);
        /* dialog units -> pixels */
        x = x * 2; y = y * 2; cx = cx * 2; cy = cy * 2;
        if (cx <= 0 || cy <= 0) { cx = 200; cy = 120; }
        h->dlg_hwnd = ui_create_window(h, parent, "DIALOG", "Dialog",
                                       (h->screen_w - cx) / 2, (h->screen_h - cy) / 2,
                                       cx, cy, 0, 0);
        w = ui_find(h, h->dlg_hwnd);
        if (!w) { h->dlg_active = 0; return 0; }
        w->is_dialog = 1;
        w->visible = 1;
        w->wndproc_seg = pseg;
        w->wndproc_off = poff;
        h->dlg_proc_seg = pseg;
        h->dlg_proc_off = poff;
        h->dlg_active = 1;
        h->dlg_done = 0;
        h->dlg_result = 0;
        (void)inst;
        h->nctl = 0;
        for (i = 0; i < nctl && i < 12; i++) {
            uint32_t istyle = (uint32_t)rdw(h, tseg, &off);
            int ix, iy, icx, icy, id, ctype;
            istyle |= (uint32_t)rdw(h, tseg, &off) << 16;
            ix = (int16_t)rdw(h, tseg, &off);
            iy = (int16_t)rdw(h, tseg, &off);
            icx = (int16_t)rdw(h, tseg, &off);
            icy = (int16_t)rdw(h, tseg, &off);
            id = (int16_t)rdw(h, tseg, &off);
            if (mem_r16(h, tseg, off) == 0xFFFF) {
                off += 2;
                ctype = (int16_t)rdw(h, tseg, &off);
                ctype = (ctype == 0x0080) ? 2 : 1;
                cls[0] = 0;
            } else {
                rdstr(h, tseg, &off, cls, sizeof(cls));
                ctype = (ci_equal(cls, "BUTTON") || ci_equal(cls, "button")) ? 2 : 1;
            }
            rdstr(h, tseg, &off, title, sizeof(title));
            off += 2; /* creation data length */
            ui_add_control(h, h->dlg_hwnd, ctype, ix * 2, iy * 2 + CAPTION_H + 4,
                           icx * 2, icy * 2, (uint16_t)id, title);
            (void)istyle;
        }
        ui_post(h, h->dlg_hwnd, 0x0110 /*WM_INITDIALOG*/, 0, 0);
        ui_compose(h);
    }

    /* dispatch messages for the dialog */
    for (i = 0; i < 32; i++) {
        Msg m;
        int idx = -1;
        if (!ui_peek_msg(h, 0, 0, 0, &m, &idx)) return -1;
        ui_remove_msg(h, idx);
        if (m.message == 0x0011) { /* WM_QUERYENDSESSION style close */
            h->dlg_done = 1;
            h->dlg_result = 2;
        }
        dlg_dispatch(h, &m);
        if (m.message == 0x0111 && m.wparam == 2) { h->dlg_done = 1; h->dlg_result = 2; }
        if (h->dlg_done) break;
    }
    if (h->dlg_done) {
        Hwnd *dw = ui_find(h, h->dlg_hwnd);
        if (dw) dw->visible = 0;
        h->dlg_active = 0;
        ui_compose(h);
        return h->dlg_result;
    }
    return -1;
}
