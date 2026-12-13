/* DeskHLE - Macintosh HLE: a host copy of the Mac Toolbox.
 *
 * The guest is 68000 code from the resource fork of an application. Nothing
 * of the Mac OS runs: every A-line trap in the guest calls a function here,
 * which draws on the host screen, keeps the windows and menus, and hands back
 * events. This is the same idea as the Windows core's API thunks.
 */
#include "macint.h"
#include "hlew_int.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

extern const unsigned char hlew_font8x16[96 * 16];
extern const unsigned char hlew_font8x16_bold[96 * 16];

/* ------------------------------------------------------------ guest memory */

uint8_t *mac_ptr(Mac *m, uint32_t addr) { return &m->mem[addr & 0xFFFFFF]; }

static uint8_t gr8(Mac *m, uint32_t a) { return m->mem[a & 0xFFFFFF]; }
static void gw8(Mac *m, uint32_t a, uint32_t v) { m->mem[a & 0xFFFFFF] = (uint8_t)v; }

static uint16_t gr16(Mac *m, uint32_t a) {
    a &= 0xFFFFFF;
    return (uint16_t)((m->mem[a] << 8) | m->mem[(a + 1) & 0xFFFFFF]);
}

static void gw16(Mac *m, uint32_t a, uint32_t v) {
    a &= 0xFFFFFF;
    m->mem[a] = (uint8_t)(v >> 8);
    m->mem[(a + 1) & 0xFFFFFF] = (uint8_t)v;
}

static uint32_t gr32(Mac *m, uint32_t a) {
    return ((uint32_t)gr16(m, a) << 16) | gr16(m, a + 2);
}

static void gw32(Mac *m, uint32_t a, uint32_t v) {
    gw16(m, a, v >> 16);
    gw16(m, a + 2, v & 0xFFFF);
}

/* Copies a Pascal string out of guest memory. */
static void gstr(Mac *m, uint32_t a, char *out, int cap) {
    int n = gr8(m, a), i;
    if (n > cap - 1) n = cap - 1;
    for (i = 0; i < n; i++) out[i] = (char)gr8(m, a + 1 + (uint32_t)i);
    out[n] = 0;
}

static void put_pstr(Mac *m, uint32_t a, const char *s) {
    int n = (int)strlen(s), i;
    if (n > 255) n = 255;
    gw8(m, a, (uint32_t)n);
    for (i = 0; i < n; i++) gw8(m, a + 1 + (uint32_t)i, (uint8_t)s[i]);
}

/* A Mac Rect is top, left, bottom, right; our callers pass left, top,
 * right, bottom, so swap the fields here. */
static void put_rect(Mac *m, uint32_t a, int l, int t, int r, int b) {
    gw16(m, a, (uint32_t)t);
    gw16(m, a + 2, (uint32_t)l);
    gw16(m, a + 4, (uint32_t)b);
    gw16(m, a + 6, (uint32_t)r);
}

static void get_rect(Mac *m, uint32_t a, int *l, int *t, int *r, int *b) {
    *t = (int16_t)gr16(m, a);
    *l = (int16_t)gr16(m, a + 2);
    *b = (int16_t)gr16(m, a + 4);
    *r = (int16_t)gr16(m, a + 6);
}

/* ------------------------------------------------------------- host log */

void mac_log(Hlew *h, const char *fmt, ...) {
    va_list ap;
    char tmp[256];
    if (!h) return;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    win16_log(h, "%s", tmp);
}

/* ------------------------------------------------------------- the heap */

uint32_t mac_alloc(Mac *m, uint32_t size) {
    uint32_t a;
    if (size == 0) size = 1;
    size = (size + 7) & ~7u;
    if (m->heap_top + size > MAC_HEAP_END) return 0;
    a = m->heap_top;
    m->heap_top += size;
    return a;
}

uint32_t mac_new_handle(Mac *m, uint32_t size) {
    uint32_t master = mac_alloc(m, 4);
    uint32_t data = mac_alloc(m, size);
    if (!master || !data) return 0;
    gw32(m, master, data);
    if (m->nblk < MAC_MAX_HANDLE) {
        MacBlock *b = &m->blk[m->nblk++];
        b->used = 1;
        b->is_handle = 1;
        b->master = master;
        b->addr = data;
        b->size = size;
    }
    return master;
}

static MacBlock *find_block(Mac *m, uint32_t master, int handle) {
    int i;
    for (i = 0; i < m->nblk; i++) {
        if (!m->blk[i].used) continue;
        if (handle && m->blk[i].is_handle && m->blk[i].master == master) return &m->blk[i];
        if (!handle && !m->blk[i].is_handle && m->blk[i].addr == master) return &m->blk[i];
    }
    return NULL;
}

static uint32_t block_size(Mac *m, uint32_t master, int handle) {
    MacBlock *b = find_block(m, master, handle);
    return b ? b->size : 0;
}

/* --------------------------------------------------------- resource fork */

static uint32_t rf32(const uint8_t *d, uint32_t o) {
    return ((uint32_t)d[o] << 24) | ((uint32_t)d[o + 1] << 16) |
           ((uint32_t)d[o + 2] << 8) | d[o + 3];
}

static uint32_t rf16(const uint8_t *d, uint32_t o) {
    return ((uint32_t)d[o] << 8) | d[o + 1];
}

static int res_load(Mac *m) {
    const uint8_t *d = m->rsrc;
    uint32_t dOff, mapOff, dLen, mapLen, typeList, ntypes, i, j;
    if (!d || m->rsrc_size < 16) return 0;
    dOff = rf32(d, 0);
    mapOff = rf32(d, 4);
    dLen = rf32(d, 8);
    mapLen = rf32(d, 12);
    (void)mapLen;
    if (dOff + dLen > m->rsrc_size || mapOff + 28 > m->rsrc_size) return 0;
    typeList = mapOff + rf16(d, mapOff + 24);
    if (typeList + 2 > m->rsrc_size) return 0;
    ntypes = rf16(d, typeList) + 1;

    for (i = 0; i < ntypes && typeList + 4 + i * 8 + 8 <= m->rsrc_size; i++) {
        uint32_t te = typeList + 2 + i * 8;
        uint32_t count = rf16(d, te + 4) + 1;
        uint32_t refs = typeList + rf16(d, te + 6);
        char type[5];
        memcpy(type, d + te, 4);
        type[4] = 0;
        for (j = 0; j < count; j++) {
            uint32_t re = refs + j * 12;
            MacRes *r;
            if (re + 12 > m->rsrc_size || m->nres >= MAC_MAX_RES) continue;
            r = &m->res[m->nres];
            r->id = (uint16_t)rf16(d, re);
            memcpy(r->type, type, 5);
            r->data = dOff + ((((uint32_t)d[re + 5] << 16) | ((uint32_t)d[re + 6] << 8) | d[re + 7]) & 0xFFFFFF);
            r->name[0] = 0;
            if (rf16(d, re + 2) != 0xFFFF) {
                uint32_t no = mapOff + rf16(d, mapOff + 26) + rf16(d, re + 2);
                if (no < m->rsrc_size) {
                    int n = d[no] & 63;
                    if (n > 60) n = 60;
                    memcpy(r->name, d + no + 1, (size_t)n);
                    r->name[n] = 0;
                }
            }
            m->nres++;
        }
    }

    /* Resource sizes are not stored; each one ends where the next begins. */
    {
        uint32_t *offs = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(m->nres + 1));
        int k;
        if (!offs) return 0;
        for (k = 0; k < m->nres; k++) offs[k] = m->res[k].data;
        offs[m->nres] = dOff + dLen;
        for (k = 0; k < m->nres; k++) {
            uint32_t end = dOff + dLen;
            uint32_t q;
            for (q = 0; q < (uint32_t)m->nres; q++) {
                if (offs[q] > m->res[k].data && offs[q] < end) end = offs[q];
            }
            m->res[k].size = end - m->res[k].data;
            m->res[k].loaded = NULL;
        }
        free(offs);
    }

    /* Sort by offset so the size rule above is exact. */
    {
        int a, b;
        for (a = 0; a < m->nres; a++) {
            for (b = a + 1; b < m->nres; b++) {
                if (m->res[b].data < m->res[a].data) {
                    MacRes t = m->res[a];
                    m->res[a] = m->res[b];
                    m->res[b] = t;
                }
            }
        }
        for (a = 0; a < m->nres; a++) {
            uint32_t end = (a + 1 < m->nres) ? m->res[a + 1].data : dOff + dLen;
            m->res[a].size = end - m->res[a].data;
        }
    }
    return 1;
}

static int res_find(Mac *m, const char *type, int id) {
    int i;
    for (i = 0; i < m->nres; i++) {
        if (m->res[i].id == id && memcmp(m->res[i].type, type, 4) == 0) return i;
    }
    return -1;
}

static int res_count_type(Mac *m, const char *type) {
    int i, n = 0;
    for (i = 0; i < m->nres; i++) if (memcmp(m->res[i].type, type, 4) == 0) n++;
    return n;
}

static int res_nth_type(Mac *m, const char *type, int nth) {
    int i, n = 0;
    for (i = 0; i < m->nres; i++) {
        if (memcmp(m->res[i].type, type, 4) != 0) continue;
        if (n++ == nth) return i;
    }
    return -1;
}

/* Copies a resource into a handle the guest owns. */
static uint32_t res_handle(Mac *m, int idx) {
    uint32_t data, h;
    MacRes *r;
    if (idx < 0 || idx >= m->nres) return 0;
    r = &m->res[idx];
    if (r->loaded) return *(uint32_t *)r->loaded;   /* already handed out */
    data = mac_alloc(m, r->size);
    if (!data) return 0;
    memcpy(mac_ptr(m, data), m->rsrc + r->data, r->size);
    h = mac_alloc(m, 4);
    gw32(m, h, data);
    r->loaded = (uint8_t *)malloc(4);
    if (r->loaded) memcpy(r->loaded, &h, 4);
    if (m->nblk < MAC_MAX_HANDLE) {
        MacBlock *b = &m->blk[m->nblk++];
        b->used = 1;
        b->is_handle = 1;
        b->master = h;
        b->addr = data;
        b->size = r->size;
    }
    return h;
}

/* --------------------------------------------------------------- drawing */

static void put_px(Mac *m, int x, int y, int ink) {
    if (x < 0 || y < 0 || x >= MAC_SCREEN_W || y >= MAC_SCREEN_H) return;
    if (x < m->clip_left || y < m->clip_top || x >= m->clip_right || y >= m->clip_bottom) return;
    m->bits[(unsigned)y * MAC_SCREEN_W + (unsigned)x] = (uint8_t)(ink ? 1 : 0);
}

static void fill_rect(Mac *m, int l, int t, int r, int b, int ink) {
    int x, y;
    if (r < l) { int s = l; l = r; r = s; }
    if (b < t) { int s = t; t = b; b = s; }
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > MAC_SCREEN_W) r = MAC_SCREEN_W;
    if (b > MAC_SCREEN_H) b = MAC_SCREEN_H;
    for (y = t; y < b; y++)
        for (x = l; x < r; x++) put_px(m, x, y, ink);
}

static void frame_rect(Mac *m, int l, int t, int r, int b, int ink) {
    int i;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > MAC_SCREEN_W) r = MAC_SCREEN_W;
    if (b > MAC_SCREEN_H) b = MAC_SCREEN_H;
    if (r <= l || b <= t) return;
    for (i = l; i < r; i++) {
        put_px(m, i, t, ink);
        put_px(m, i, b - 1, ink);
    }
    for (i = t; i < b; i++) {
        put_px(m, l, i, ink);
        put_px(m, r - 1, i, ink);
    }
}

static void draw_line(Mac *m, int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        put_px(m, x0, y0, m->pen_down);
        if (x0 == x1 && y0 == y1) break;
        {
            int e2 = 2 * err;
            if (e2 >= dy) { err += dy; x0 += sx; }
            if (e2 <= dx) { err += dx; y0 += sy; }
        }
    }
}

static int char_width(Mac *m) {
    return m->size >= 16 ? 8 : 7;
}

static int text_width(Mac *m, const char *s) {
    int n = 0;
    while (*s) { n += char_width(m); s++; }
    return n;
}

static void draw_text(Mac *m, const char *s, int x, int y, int ink) {
    int cw = char_width(m), scale = m->size >= 16 ? 2 : 1;
    for (; *s; s++) {
        unsigned ch = (unsigned char)*s;
        int gx, gy;
        if (ch < 32 || ch > 126) ch = '?';
        ch -= 32;
        for (gy = 0; gy < 16; gy++) {
            unsigned bits = hlew_font8x16[ch * 16 + (unsigned)gy];
            for (gx = 0; gx < 8; gx++) {
                if (!(bits & (0x80u >> gx))) continue;
                if (scale == 1) put_px(m, x + gx, y + gy, ink);
                else {
                    put_px(m, x + gx * 2, y + gy * 2, ink);
                    put_px(m, x + gx * 2 + 1, y + gy * 2, ink);
                    put_px(m, x + gx * 2, y + gy * 2 + 1, ink);
                    put_px(m, x + gx * 2 + 1, y + gy * 2 + 1, ink);
                }
            }
        }
        x += cw;
    }
}

/* --------------------------------------------------------------- windows */

static int win_index(Mac *m, uint32_t port) {
    int i;
    for (i = 0; i < MAC_MAX_WIN; i++) if (m->win[i].used && m->win[i].port == port) return i;
    return -1;
}

static void win_frame(Mac *m, MacWin *w) {
    if (!w->visible) return;
    w->dleft = (int16_t)(w->left - 1);
    w->dtop = (int16_t)(w->top - 19);
    w->dright = (int16_t)(w->right + 1);
    w->dbottom = (int16_t)(w->bottom + 1);

    fill_rect(m, w->dleft, w->dtop, w->dright, w->dbottom, 0);
    frame_rect(m, w->dleft, w->dtop, w->dright, w->dbottom, 1);
    /* The title band: a line above the content and the title text. */
    fill_rect(m, w->dleft + 1, w->dtop + 1, w->dright - 1, w->dtop + 18, 0);
    {
        int tw = text_width(m, w->title);
        int tx = (w->dleft + w->dright - tw) / 2;
        int save_size = m->size;
        int save_l = m->clip_left, save_t = m->clip_top, save_r = m->clip_right, save_b = m->clip_bottom;
        if (tx < w->dleft + 14) tx = w->dleft + 14;
        m->size = 12;
        m->clip_left = (int16_t)(w->dleft + 1);
        m->clip_top = (int16_t)(w->dtop + 1);
        m->clip_right = (int16_t)(w->dright - 1);
        m->clip_bottom = (int16_t)(w->dtop + 18);
        draw_text(m, w->title, tx, w->dtop + 1, 1);
        if (w->goaway) frame_rect(m, w->dleft + 6, w->dtop + 5, w->dleft + 15, w->dtop + 14, 1);
        m->size = (int16_t)save_size;
        m->clip_left = (int16_t)save_l;
        m->clip_top = (int16_t)save_t;
        m->clip_right = (int16_t)save_r;
        m->clip_bottom = (int16_t)save_b;
    }
    fill_rect(m, w->left, w->top, w->right, w->top + 1, 1);
}

static uint32_t win_new(Mac *m, int l, int t, int r, int b, const char *title,
                        int visible, int goaway, int is_dialog) {
    int i;
    MacWin *w = NULL;
    uint32_t port;
    for (i = 0; i < MAC_MAX_WIN; i++) if (!m->win[i].used) { w = &m->win[i]; break; }
    if (!w) return 0;
    w->used = 1;
    w->left = (int16_t)l; w->top = (int16_t)t;
    w->right = (int16_t)r; w->bottom = (int16_t)b;
    w->visible = visible;
    w->goaway = goaway;
    w->active = 1;
    w->is_dialog = is_dialog;
    w->refcon = 0;
    snprintf(w->title, sizeof w->title, "%s", title);
    port = mac_alloc(m, 156);
    w->port = port;
    w->res = port;
    /* A WindowRecord for the guest: the port rectangle at a known place. */
    put_rect(m, port + 16, l, t, r, b);
    put_rect(m, port + 108, l, t, r, b);
    if (visible) win_frame(m, w);
    return port;
}

static int win_at(Mac *m, int x, int y) {
    int i;
    for (i = MAC_MAX_WIN - 1; i >= 0; i--) {
        MacWin *w = &m->win[i];
        if (!w->used || !w->visible) continue;
        if (w->port == m->cur_port) continue;
        if (x >= w->dleft && x < w->dright && y >= w->dtop && y < w->dbottom) return i;
    }
    return -1;
}

/* ---------------------------------------------------------------- menus */

static int menu_index(Mac *m, uint32_t handle) {
    int i;
    for (i = 0; i < MAC_MAX_MENU; i++) if (m->menu[i].used && m->menu[i].handle == handle) return i;
    return -1;
}

static void menu_add_item(MacMenu *mm, const char *text) {
    char item[48];
    int n = 0;
    int disabled = 0, mark = 0;
    if (text[0] == '-' || text[0] == 0) {
        if (mm->nitems < 32) {
            snprintf(mm->item[mm->nitems], sizeof mm->item[0], "-");
            mm->mark[mm->nitems] = 0;
            mm->enabled[mm->nitems] = 0;
            mm->cmd[mm->nitems] = 0;
            mm->nitems++;
        }
        return;
    }
    if (text[0] == '(') { disabled = 1; text++; }
    if (text[0] == '!') { mark = 1; text++; }
    if (text[0] == '*') { mark = 2; text++; }
    if (text[0] == '/') {
        /* "/" prefix carries a shortcut byte; skip nothing else */
        text++;
    }
    while (text[n] && text[n] != ';' && n < 47) { item[n] = text[n]; n++; }
    item[n] = 0;
    if (mm->nitems < 32) {
        snprintf(mm->item[mm->nitems], sizeof mm->item[0], "%s", item);
        mm->mark[mm->nitems] = (uint8_t)mark;
        mm->enabled[mm->nitems] = (uint8_t)!disabled;
        mm->cmd[mm->nitems] = (int16_t)(mm->nitems + 1);
        mm->nitems++;
    }
}

static uint32_t menu_from_res(Mac *m, int idx) {
    MacRes *r;
    uint32_t p;
    int i;
    uint32_t h;
    MacMenu *mm = NULL;
    if (idx < 0 || idx >= m->nres) return 0;
    r = &m->res[idx];
    p = r->data;
    for (i = 0; i < MAC_MAX_MENU; i++) if (!m->menu[i].used) { mm = &m->menu[i]; break; }
    if (!mm) return 0;
    memset(mm, 0, sizeof *mm);
    mm->used = 1;
    mm->id = (int16_t)rf16(m->rsrc, p);
    p += 4;                                     /* id, width, height */
    p += 4;                                     /* menuProc */
    p += 4;                                     /* enableFlags */
    gstr(m, p, mm->title, sizeof mm->title);
    p += 1 + (uint32_t)(unsigned char)m->rsrc[p];
    while (m->rsrc[p] != 0 && mm->nitems < 32) {
        char text[80];
        gstr(m, p, text, sizeof text);
        p += 1 + (uint32_t)(unsigned char)m->rsrc[p];
        menu_add_item(mm, text);
    }
    h = mac_alloc(m, 4);
    mm->handle = h;
    return h;
}

static void draw_menu_bar(Mac *m) {
    int i, x = 8;
    int save_l = m->clip_left, save_t = m->clip_top, save_r = m->clip_right, save_b = m->clip_bottom;
    int save_size = m->size;
    m->clip_left = 0; m->clip_top = 0;
    m->clip_right = MAC_SCREEN_W; m->clip_bottom = MAC_SCREEN_H;
    fill_rect(m, 0, 0, MAC_SCREEN_W, 20, 0);
    m->size = 12;
    for (i = 0; i < m->nbar; i++) {
        int mi = menu_index(m, m->mbar[i]);
        if (mi < 0) continue;
        draw_text(m, m->menu[mi].title, x, 2, 1);
        x += text_width(m, m->menu[mi].title) + 18;
    }
    m->size = (int16_t)save_size;
    m->clip_left = (int16_t)save_l; m->clip_top = (int16_t)save_t;
    m->clip_right = (int16_t)save_r; m->clip_bottom = (int16_t)save_b;
}

/* --------------------------------------------------------------- events */

static void post_evt(Mac *m, int what, int32_t msg, int h, int v) {
    int next = (m->evt_tail + 1) % 16;
    if (next == m->evt_head) return;
    m->evt_what[m->evt_tail] = (uint16_t)what;
    m->evt_msg[m->evt_tail] = msg;
    m->evt_where[m->evt_tail][0] = (int16_t)v;
    m->evt_where[m->evt_tail][1] = (int16_t)h;
    m->evt_tail = next;
}

/* Copies the next event to the guest EventRecord. Returns 0 when empty. */
static int take_evt(Mac *m, uint16_t mask, uint32_t rec) {
    while (m->evt_head != m->evt_tail) {
        int i = m->evt_head;
        int what = m->evt_what[i];
        uint16_t bit = what == 1 ? 0x02 : what == 2 ? 0x04 : what == 3 ? 0x08 :
                       what == 4 ? 0x10 : what == 5 ? 0x20 : what == 6 ? 0x40 :
                       what == 8 ? 0x100 : what == 9 ? 0x80 : 0x01;
        if (!(mask & bit)) {                /* still queued for a wider mask */
            m->evt_head = (m->evt_head + 1) % 16;
            post_evt(m, what, m->evt_msg[i], m->evt_where[i][1], m->evt_where[i][0]);
            return 0;
        }
        gw16(m, rec, (uint32_t)what);
        gw32(m, rec + 2, (uint32_t)m->evt_msg[i]);
        gw32(m, rec + 6, m->ticks);
        gw16(m, rec + 10, (uint32_t)m->evt_where[i][0]);
        gw16(m, rec + 12, (uint32_t)m->evt_where[i][1]);
        gw16(m, rec + 14, what == 8 ? 1 : 0);   /* activate events go active */
        m->evt_head = (m->evt_head + 1) % 16;
        if (what == 1) m->win[0].refcon = 0;
        return 1;
    }
    return 0;
}

/* -------------------------------------------------------- trap plumbing */

typedef int (*MacTrapFn)(Mac *m, Hlew *h);

typedef struct {
    uint16_t trap;
    const char *name;
    MacTrapFn fn;
} MacTrapEntry;

#define ARG(n) gr16(m, m->a[7] + (n))
#define ARGL(n) gr32(m, m->a[7] + (n))

/* Pops n bytes of arguments and leaves the result at the new top of stack. */
static void done(Mac *m, int n) { m->a[7] = (m->a[7] + (uint32_t)n) & 0xFFFFFF; }
static void ret16(Mac *m, int v) { gw16(m, m->a[7], (uint32_t)v); }
static void ret32(Mac *m, uint32_t v) { gw32(m, m->a[7], v); }

/* ------------------------------------------------------------- QuickDraw */

static int t_initgraf(Mac *m, Hlew *h) {
    uint32_t qd = ARGL(0);
    (void)h;
    gw16(m, qd, 0);                 /* screenBits.bounds: top, left */
    gw16(m, qd + 2, 0);
    gw16(m, qd + 4, MAC_SCREEN_H);  /* bottom, right */
    gw16(m, qd + 6, MAC_SCREEN_W);
    /* MacDraw keeps a copy of the screen rectangle in its own globals and
     * builds every window frame from it. Its startup never fills it, so
     * seed it here, the way the ROM's InitGraf leaves the screen rect. */
    gw16(m, m->a5 - 272, 20);
    gw16(m, m->a5 - 270, 0);
    gw16(m, m->a5 - 268, MAC_SCREEN_H);
    gw16(m, m->a5 - 266, MAC_SCREEN_W);
    /* Same story for the document scale (ruler and drawing): MacDraw wants
     * 72 dpi at 1:1 and never sets these globals itself. */
    gw16(m, m->a5 - 430, 72);
    gw16(m, m->a5 - 422, 72);
    gw32(m, m->a5 - 574, 0x00480000);  /* zoom, 72.0 as a Fixed */
    gw32(m, m->a5 - 570, 0x00480000);

    m->cur_port = 0;
    m->clip_left = 0; m->clip_top = 0;
    m->clip_right = MAC_SCREEN_W; m->clip_bottom = MAC_SCREEN_H;
    done(m, 4);
    return 0;
}

static int t_initport(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_openport(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_closeport(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_setport(Mac *m, Hlew *h) {
    uint32_t port = ARGL(0);
    int i = win_index(m, port);
    (void)h;
    m->cur_port = port;
    if (i >= 0) {
        MacWin *w = &m->win[i];
        m->clip_left = w->left;
        m->clip_top = w->top;
        m->clip_right = w->right;
        m->clip_bottom = w->bottom;
        w->active = 1;
    } else {
        m->clip_left = 0; m->clip_top = 0;
        m->clip_right = MAC_SCREEN_W; m->clip_bottom = MAC_SCREEN_H;
    }
    done(m, 4);
    return 0;
}

static int t_getport(Mac *m, Hlew *h) {
    uint32_t out = ARGL(0);
    (void)h;
    gw32(m, out, m->cur_port);
    done(m, 4);
    return 0;
}

static int t_getwmgrport(Mac *m, Hlew *h) {
    uint32_t out = ARGL(0);
    (void)h;
    gw32(m, out, m->wmgr_port);
    done(m, 4);
    return 0;
}

static int t_moveto(Mac *m, Hlew *h) {
    (void)h;
    m->pen_v = (int16_t)ARG(0);
    m->pen_h = (int16_t)ARG(2);
    done(m, 4);
    return 0;
}

static int t_lineto(Mac *m, Hlew *h) {
    int v = (int16_t)ARG(0), hh = (int16_t)ARG(2);
    (void)h;
    draw_line(m, m->pen_h, m->pen_v, hh, v);
    m->pen_h = (int16_t)hh;
    m->pen_v = (int16_t)v;
    done(m, 4);
    return 0;
}

static int t_line(Mac *m, Hlew *h) {
    int dv = (int16_t)ARG(0), dh = (int16_t)ARG(2);
    (void)h;
    draw_line(m, m->pen_h, m->pen_v, m->pen_h + dh, m->pen_v + dv);
    done(m, 4);
    return 0;
}

static int t_pensize(Mac *m, Hlew *h) {
    (void)h;
    m->pn_size_v = (int16_t)ARG(0);
    m->pn_size_h = (int16_t)ARG(2);
    if (m->pn_size_h < 1) m->pn_size_h = 1;
    if (m->pn_size_v < 1) m->pn_size_v = 1;
    done(m, 4);
    return 0;
}

static int t_pennormal(Mac *m, Hlew *h) {
    (void)h;
    m->pn_size_h = m->pn_size_v = 1;
    m->pen_down = 1;
    done(m, 0);
    return 0;
}

static int t_penmode(Mac *m, Hlew *h) { (void)h; done(m, 2); return 0; }
static int t_penpat(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_penstate(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_setpenstate(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_getpen(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_hidepen(Mac *m, Hlew *h) { (void)h; done(m, 0); m->pen_down = 0; return 0; }
static int t_showpen(Mac *m, Hlew *h) { (void)h; done(m, 0); m->pen_down = 1; return 0; }

static int t_framerect(Mac *m, Hlew *h) {
    int l, t, r, b, i;
    uint32_t p = ARGL(0);
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    for (i = 0; i < m->pn_size_h; i++) frame_rect(m, l + i, t + i, r - i, b - i, 1);
    done(m, 4);
    return 0;
}

static int t_paintrect(Mac *m, Hlew *h) {
    int l, t, r, b;
    uint32_t p = ARGL(0);
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    fill_rect(m, l, t, r, b, 1);
    done(m, 4);
    return 0;
}

static int t_eraserect(Mac *m, Hlew *h) {
    int l, t, r, b;
    uint32_t p = ARGL(0);
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    fill_rect(m, l, t, r, b, 0);
    done(m, 4);
    return 0;
}

static int t_invertrect(Mac *m, Hlew *h) {
    int l, t, r, b, x, y;
    uint32_t p = ARGL(0);
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > MAC_SCREEN_W) r = MAC_SCREEN_W;
    if (b > MAC_SCREEN_H) b = MAC_SCREEN_H;
    for (y = t; y < b; y++)
        for (x = l; x < r; x++)
            put_px(m, x, y, !m->bits[(unsigned)y * MAC_SCREEN_W + (unsigned)x]);
    done(m, 4);
    return 0;
}

static int t_fillrect(Mac *m, Hlew *h) {
    int l, t, r, b;
    uint32_t p = ARGL(4);
    uint32_t pat = ARGL(0);
    (void)pat;
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    fill_rect(m, l, t, r, b, 1);
    done(m, 8);
    return 0;
}

static int t_setrect(Mac *m, Hlew *h) {
    uint32_t p = ARGL(8);
    int b = (int16_t)ARG(0), r = (int16_t)ARG(2), t = (int16_t)ARG(4), l = (int16_t)ARG(6);
    (void)h;
    put_rect(m, p, l, t, r, b);
    done(m, 12);
    return 0;
}

static int t_offsetrect(Mac *m, Hlew *h) {
    uint32_t p = ARGL(4);
    int dv = (int16_t)ARG(0), dh = (int16_t)ARG(2);
    int l = (int16_t)gr16(m, p), t = (int16_t)gr16(m, p + 2);
    int r = (int16_t)gr16(m, p + 4), b = (int16_t)gr16(m, p + 6);
    (void)h;
    put_rect(m, p, l + dh, t + dv, r + dh, b + dv);
    done(m, 8);
    return 0;
}

static int t_insetrect(Mac *m, Hlew *h) {
    uint32_t p = ARGL(4);
    int dv = (int16_t)ARG(0), dh = (int16_t)ARG(2);
    int l = (int16_t)gr16(m, p), t = (int16_t)gr16(m, p + 2);
    int r = (int16_t)gr16(m, p + 4), b = (int16_t)gr16(m, p + 6);
    (void)h;
    put_rect(m, p, l + dh, t + dv, r - dh, b - dv);
    done(m, 8);
    return 0;
}

static int t_unionrect(Mac *m, Hlew *h) {
    uint32_t out = ARGL(0), b = ARGL(4), a = ARGL(8);
    int l1, t1, r1, b1, l2, t2, r2, b2;
    (void)h;
    get_rect(m, a, &l1, &t1, &r1, &b1);
    get_rect(m, b, &l2, &t2, &r2, &b2);
    put_rect(m, out, l1 < l2 ? l1 : l2, t1 < t2 ? t1 : t2,
             r1 > r2 ? r1 : r2, b1 > b2 ? b1 : b2);
    done(m, 12);
    return 0;
}

static int t_sectrect(Mac *m, Hlew *h) {
    uint32_t out = ARGL(0), b = ARGL(4), a = ARGL(8);
    int l1, t1, r1, b1, l2, t2, r2, b2, l, t, r, bb;
    (void)h;
    get_rect(m, a, &l1, &t1, &r1, &b1);
    get_rect(m, b, &l2, &t2, &r2, &b2);
    l = l1 > l2 ? l1 : l2; t = t1 > t2 ? t1 : t2;
    r = r1 < r2 ? r1 : r2; bb = b1 < b2 ? b1 : b2;
    put_rect(m, out, l, t, r, bb);
    done(m, 12);
    ret16(m, l < r && t < bb);
    return 0;
}

static int t_ptinrect(Mac *m, Hlew *h) {
    uint32_t p = ARGL(0);
    int v = (int16_t)ARG(4), hh = (int16_t)ARG(6);
    int l = (int16_t)gr16(m, p), t = (int16_t)gr16(m, p + 2);
    int r = (int16_t)gr16(m, p + 4), b = (int16_t)gr16(m, p + 6);
    (void)h;
    done(m, 8);
    ret16(m, hh >= l && hh < r && v >= t && v < b);
    return 0;
}

static int t_emptyrect(Mac *m, Hlew *h) {
    uint32_t p = ARGL(0);
    int l = (int16_t)gr16(m, p), t = (int16_t)gr16(m, p + 2);
    int r = (int16_t)gr16(m, p + 4), b = (int16_t)gr16(m, p + 6);
    (void)h;
    done(m, 4);
    ret16(m, !(l < r && t < b));
    return 0;
}

static int t_cliprect(Mac *m, Hlew *h) {
    int l, t, r, b;
    uint32_t p = ARGL(0);
    (void)h;
    get_rect(m, p, &l, &t, &r, &b);
    if (l > m->clip_left) m->clip_left = (int16_t)l;
    if (t > m->clip_top) m->clip_top = (int16_t)t;
    if (r < m->clip_right) m->clip_right = (int16_t)r;
    if (b < m->clip_bottom) m->clip_bottom = (int16_t)b;
    done(m, 4);
    return 0;
}

static int t_getclip(Mac *m, Hlew *h) {
    uint32_t p = ARGL(0);
    (void)h;
    put_rect(m, p, m->clip_left, m->clip_top, m->clip_right, m->clip_bottom);
    done(m, 4);
    return 0;
}

static int t_setclip(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_setorigin(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_addpt(Mac *m, Hlew *h) {
    uint32_t dst = ARGL(0), src = ARGL(4);
    (void)h;
    gw16(m, dst, (uint32_t)(gr16(m, dst) + gr16(m, src)));
    gw16(m, dst + 2, (uint32_t)(gr16(m, dst + 2) + gr16(m, src + 2)));
    done(m, 8);
    return 0;
}

static int t_subpt(Mac *m, Hlew *h) {
    uint32_t dst = ARGL(0), src = ARGL(4);
    (void)h;
    gw16(m, dst, (uint32_t)(gr16(m, dst) - gr16(m, src)));
    gw16(m, dst + 2, (uint32_t)(gr16(m, dst + 2) - gr16(m, src + 2)));
    done(m, 8);
    return 0;
}

static int t_setpt(Mac *m, Hlew *h) {
    uint32_t p = ARGL(4);
    (void)h;
    gw16(m, p, (uint32_t)ARG(2));
    gw16(m, p + 2, (uint32_t)ARG(0));
    done(m, 8);
    return 0;
}

static int t_globalpt(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_textfont(Mac *m, Hlew *h) { (void)h; m->font = (int16_t)ARG(0); done(m, 2); return 0; }
static int t_textsize(Mac *m, Hlew *h) { (void)h; m->size = (int16_t)ARG(0); done(m, 2); return 0; }
static int t_textface(Mac *m, Hlew *h) { (void)h; m->face = (int16_t)ARG(0); done(m, 2); return 0; }
static int t_textmode(Mac *m, Hlew *h) { (void)h; done(m, 2); return 0; }

static int t_drawstring(Mac *m, Hlew *h) {
    char s[256];
    uint32_t p = ARGL(0);
    (void)h;
    gstr(m, p, s, sizeof s);
    draw_text(m, s, m->pen_h, m->pen_v, 1);
    m->pen_h = (int16_t)(m->pen_h + text_width(m, s));
    done(m, 4);
    return 0;
}

static int t_drawtext(Mac *m, Hlew *h) {
    uint32_t p = ARGL(2);
    int n = (int)ARG(0);
    char s[256];
    int i;
    (void)h;
    if (n > 255) n = 255;
    for (i = 0; i < n; i++) s[i] = (char)gr8(m, p + (uint32_t)i);
    s[n] = 0;
    draw_text(m, s, m->pen_h, m->pen_v, 1);
    m->pen_h = (int16_t)(m->pen_h + text_width(m, s));
    done(m, 8);
    return 0;
}

static int t_drawchar(Mac *m, Hlew *h) {
    char s[2];
    s[0] = (char)ARG(0);
    s[1] = 0;
    (void)h;
    draw_text(m, s, m->pen_h, m->pen_v, 1);
    m->pen_h = (int16_t)(m->pen_h + char_width(m));
    done(m, 2);
    return 0;
}

static int t_stringwidth(Mac *m, Hlew *h) {
    char s[256];
    gstr(m, ARGL(0), s, sizeof s);
    (void)h;
    done(m, 4);
    ret16(m, text_width(m, s));
    return 0;
}

static int t_charwidth(Mac *m, Hlew *h) {
    (void)h;
    done(m, 2);
    ret16(m, char_width(m));
    return 0;
}

static int t_textwidth(Mac *m, Hlew *h) {
    uint32_t p = ARGL(2);
    int n = (int)ARG(0), i, w;
    (void)h;
    w = n * char_width(m);
    (void)p;
    (void)i;
    done(m, 8);
    ret16(m, w);
    return 0;
}

static int t_getfontinfo(Mac *m, Hlew *h) {
    uint32_t p = ARGL(0);
    int sz = m->size < 9 ? 9 : m->size;
    (void)h;
    gw16(m, p, 0);
    gw16(m, p + 2, 1);
    gw16(m, p + 4, (uint32_t)sz);
    gw16(m, p + 6, 1);
    gw16(m, p + 8, 2);
    gw16(m, p + 10, (uint32_t)(sz + 1));
    done(m, 4);
    return 0;
}

static int t_fixmul(Mac *m, Hlew *h) {
    int32_t a = (int32_t)ARGL(0), b = (int32_t)ARGL(4);
    (void)h;
    done(m, 8);
    ret32(m, (uint32_t)((int64_t)a * b >> 16));
    return 0;
}

static int t_fixratio(Mac *m, Hlew *h) {
    int16_t b = (int16_t)ARG(0), a = (int16_t)ARG(2);
    (void)h;
    done(m, 4);
    ret32(m, b ? (uint32_t)(((int64_t)a << 16) / b) : 0);
    return 0;
}

static int t_hiword(Mac *m, Hlew *h) { (void)h; done(m, 4); ret16(m, ARGL(0) >> 16); return 0; }
static int t_loword(Mac *m, Hlew *h) { (void)h; done(m, 4); ret16(m, (int)ARGL(0)); return 0; }

/* ------------------------------------------------------- Window Manager */

static int t_initwindows(Mac *m, Hlew *h) {
    (void)h;
    m->wmgr_port = mac_alloc(m, 156);
    put_rect(m, m->wmgr_port + 16, 0, 20, MAC_SCREEN_W, MAC_SCREEN_H);
    done(m, 0);
    return 0;
}

static int t_newwindow(Mac *m, Hlew *h) {
    uint32_t bounds = ARGL(18), title = ARGL(14);
    int visible = ARG(12), goaway = ARG(4);
    char name[80];
    int l, t, r, b;
    (void)h;
    get_rect(m, bounds, &l, &t, &r, &b);
    gstr(m, title, name, sizeof name);
    if (getenv("MAC_TRACE"))
        fprintf(stderr, "mac: NewWindow rect %d,%d,%d,%d title '%s' visible %d\n", l, t, r, b, name, visible);
    done(m, 22);
    /* MacDraw creates its document window with visible = 0 and never calls
     * ShowWindow, so show it here or the app draws into a hidden window. */
    if (l < r && t < b) visible = 1;
    {
        uint32_t w = win_new(m, l, t, r, b, name, visible, goaway, 0);
        ret32(m, w);
        /* Ask the app to activate and draw the new window the way the
         * Window Manager would, with an activate and an update event. */
        if (w && visible) {
            post_evt(m, 8, (int32_t)w, t, l);
            post_evt(m, 6, (int32_t)w, t, l);
        }
    }
    return 0;
}

static int t_getnewwindow(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(8);
    int idx = res_find(m, "WIND", id);
    char title[80] = "";
    int l = 40, t = 60, r = 400, b = 300, visible = 1, goaway = 1;
    if (idx >= 0) {
        uint32_t p = m->res[idx].data;
        get_rect(m, p, &l, &t, &r, &b);
        visible = m->rsrc[p + 8] ? 1 : 0;
        goaway = m->rsrc[p + 9] ? 1 : 0;
        gstr(m, p + 14, title, sizeof title);
    }
    (void)h;
    done(m, 10);
    ret32(m, win_new(m, l, t, r, b, title, visible, goaway, 0));
    return 0;
}

static int t_showwindow(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) { m->win[i].visible = 1; win_frame(m, &m->win[i]); }
    done(m, 4);
    return 0;
}

static int t_hidewindow(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) m->win[i].visible = 0;
    done(m, 4);
    return 0;
}

static int t_beginupdate(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) {
        MacWin *w = &m->win[i];
        win_frame(m, w);
        m->cur_port = w->port;
        m->clip_left = w->left; m->clip_top = w->top;
        m->clip_right = w->right; m->clip_bottom = w->bottom;
    }
    done(m, 4);
    return 0;
}

static int t_endupdate(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_disposewindow(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) { m->win[i].visible = 0; m->win[i].used = 0; }
    done(m, 4);
    return 0;
}

static int t_selectwindow(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) {
        m->cur_port = m->win[i].port;
        m->clip_left = m->win[i].left; m->clip_top = m->win[i].top;
        m->clip_right = m->win[i].right; m->clip_bottom = m->win[i].bottom;
        win_frame(m, &m->win[i]);
    }
    done(m, 4);
    return 0;
}

static int t_bringtofront(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    (void)h;
    if (i >= 0) win_frame(m, &m->win[i]);
    done(m, 4);
    return 0;
}

static int t_sendbehind(Mac *m, Hlew *h) { (void)h; done(m, 8); return 0; }
static int t_dragwindow(Mac *m, Hlew *h) { (void)h; done(m, 12); return 0; }
static int t_growwindow(Mac *m, Hlew *h) { (void)h; done(m, 12); ret32(m, 0); return 0; }

static int t_settitle(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    char name[80];
    if (i >= 0) {
        gstr(m, ARGL(4), name, sizeof name);
        memcpy(m->win[i].title, name, sizeof m->win[i].title - 1);
        m->win[i].title[sizeof m->win[i].title - 1] = 0;
        win_frame(m, &m->win[i]);
        /* fill the new title band again */
        fill_rect(m, m->win[i].dleft + 1, m->win[i].dtop + 1, m->win[i].dright - 1,
                  m->win[i].dtop + 18, 0);
        win_frame(m, &m->win[i]);
    }
    (void)h;
    done(m, 8);
    return 0;
}

static int t_gettitle(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    if (i >= 0) put_pstr(m, ARGL(4), m->win[i].title);
    (void)h;
    done(m, 8);
    return 0;
}

static int t_frontwindow(Mac *m, Hlew *h) {
    int i;
    for (i = MAC_MAX_WIN - 1; i >= 0; i--) {
        if (m->win[i].used && m->win[i].visible) {
            (void)h;
            done(m, 0);
            ret32(m, m->win[i].port);
            return 0;
        }
    }
    (void)h;
    done(m, 0);
    ret32(m, 0);
    return 0;
}

static int t_findwindow(Mac *m, Hlew *h) {
    uint32_t out = ARGL(0);
    int v = (int16_t)ARG(4), hh = (int16_t)ARG(6);
    int i = win_at(m, hh, v);
    int code = 3;                       /* inDesk */
    if (v < 20) code = 1;               /* inMenuBar */
    else if (i >= 0) {
        MacWin *w = &m->win[i];
        if (hh >= w->dleft + 6 && hh < w->dleft + 15 && v >= w->dtop + 5 && v < w->dtop + 14)
            code = 6;                    /* inGoAway */
        else if (v < w->top) code = 2;   /* inDrag */
        else code = 3;                   /* inContent */
        gw32(m, out, w->port);
    } else {
        gw32(m, out, 0);
    }
    (void)h;
    done(m, 8);
    ret16(m, code);
    return 0;
}

static int t_trackgoaway(Mac *m, Hlew *h) { (void)h; done(m, 4); ret16(m, 0); return 0; }
static int t_setwindowpic(Mac *m, Hlew *h) { (void)h; done(m, 8); return 0; }

/* -------------------------------------------------------- Menu Manager */

static int t_initmenus(Mac *m, Hlew *h) { (void)h; done(m, 0); m->nbar = 0; return 0; }

static int t_newmenu(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(4);
    char title[80];
    MacMenu *mm = NULL;
    int i;
    uint32_t hnd;
    gstr(m, ARGL(0), title, sizeof title);
    for (i = 0; i < MAC_MAX_MENU; i++) if (!m->menu[i].used) { mm = &m->menu[i]; break; }
    if (!mm) { done(m, 6); ret32(m, 0); return 0; }
    memset(mm, 0, sizeof *mm);
    mm->used = 1;
    mm->id = (int16_t)id;
    memcpy(mm->title, title, sizeof mm->title - 1);
    mm->title[sizeof mm->title - 1] = 0;
    hnd = mac_alloc(m, 4);
    mm->handle = hnd;
    (void)h;
    done(m, 6);
    ret32(m, hnd);
    return 0;
}

static int t_appendmenu(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(4));
    char text[200];
    gstr(m, ARGL(0), text, sizeof text);
    if (i >= 0) {
        char *p = text;
        while (*p) {
            char item[80];
            int n = 0;
            while (*p && *p != ';' && n < 79) item[n++] = *p++;
            item[n] = 0;
            if (*p == ';') p++;
            if (item[0]) menu_add_item(&m->menu[i], item);
        }
    }
    (void)h;
    done(m, 8);
    return 0;
}

/* InsertMenu(menu, beforeID): MacDraw builds its menu bar with this call
 * and never calls SetMenuBar, so add the menu to the bar here. */
static int t_insertmenu(Mac *m, Hlew *h) {
    int before = (int16_t)ARG(0);
    uint32_t hnd = ARGL(2);
    int pos = m->nbar, i;
    (void)h;
    if (before) {
        for (i = 0; i < m->nbar; i++) {
            int mi = menu_index(m, m->mbar[i]);
            if (mi >= 0 && m->menu[mi].id == before) { pos = i; break; }
        }
    }
    if (hnd && menu_index(m, hnd) >= 0 && m->nbar < MAC_MAX_MENU) {
        for (i = m->nbar; i > pos; i--) m->mbar[i] = m->mbar[i - 1];
        m->mbar[pos] = hnd;
        m->nbar++;
    }
    done(m, 6);
    return 0;
}


static int t_setmenubar(Mac *m, Hlew *h) {
    uint32_t hnd = ARGL(0);
    m->nbar = 0;
    while (hnd && m->nbar < MAC_MAX_MENU) {
        m->mbar[m->nbar++] = (uint16_t)hnd;
        hnd = gr32(m, hnd);
    }
    draw_menu_bar(m);
    (void)h;
    done(m, 4);
    return 0;
}

static int t_getmbarheight(Mac *m, Hlew *h) { (void)h; done(m, 0); ret16(m, 20); return 0; }

static int t_getmenu(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(0);
    int idx = res_find(m, "MENU", id);
    (void)h;
    done(m, 2);
    ret32(m, idx >= 0 ? menu_from_res(m, idx) : 0);
    return 0;
}

/* GetNewMBar: a list of menu IDs in an 'MBAR' resource becomes a list of
 * menu handles, ended by a zero long. */
static int t_getnewmbar(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(0);
    int idx = res_find(m, "MBAR", id);
    uint32_t list, p;
    int n = 0;
    (void)h;
    done(m, 2);
    if (idx < 0) { ret32(m, 0); return 0; }
    list = mac_alloc(m, 4 * 20);
    for (p = 0; p + 2 <= m->res[idx].size && n < 19; p += 2) {
        int mid = (int16_t)rf16(m->rsrc, m->res[idx].data + p);
        int mi = res_find(m, "MENU", mid);
        uint32_t mh = mi >= 0 ? menu_from_res(m, mi) : 0;
        if (!mh) continue;
        gw32(m, list + (uint32_t)(n * 4), mh);
        n++;
    }
    gw32(m, list + (uint32_t)(n * 4), 0);
    ret32(m, list);
    return 0;
}

static int t_drawmenubar(Mac *m, Hlew *h) { (void)h; draw_menu_bar(m); done(m, 0); return 0; }
static int t_hilitemenu(Mac *m, Hlew *h) { (void)h; done(m, 2); return 0; }

static int t_enableitem(Mac *m, Hlew *h) {
    int i;
    (void)h;
    i = menu_index(m, ARGL(4));
    int item = (int)ARG(0);
    if (i >= 0 && item >= 1 && item <= m->menu[i].nitems) m->menu[i].enabled[item - 1] = 1;
    done(m, 6);
    return 0;
}

static int t_disableitem(Mac *m, Hlew *h) {
    int i;
    (void)h;
    i = menu_index(m, ARGL(4));
    int item = (int)ARG(0);
    if (i >= 0 && item >= 1 && item <= m->menu[i].nitems) m->menu[i].enabled[item - 1] = 0;
    done(m, 6);
    return 0;
}

static int t_checkitem(Mac *m, Hlew *h) {
    int i;
    (void)h;
    i = menu_index(m, ARGL(4));
    int item = (int)ARG(2);
    int mark = (int)ARG(0);
    if (i >= 0 && item >= 1 && item <= m->menu[i].nitems) m->menu[i].mark[item - 1] = (uint8_t)mark;
    done(m, 6);
    return 0;
}

static int t_countmitems(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(0));
    (void)h;
    done(m, 4);
    ret16(m, i >= 0 ? m->menu[i].nitems : 0);
    return 0;
}

static int t_getmenuitemtext(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(6));
    int item = (int)ARG(4);
    uint32_t out = ARGL(0);
    if (i >= 0 && item >= 1 && item <= m->menu[i].nitems) put_pstr(m, out, m->menu[i].item[item - 1]);
    else gw8(m, out, 0);
    (void)h;
    done(m, 10);
    return 0;
}

static int menu_item_at(Mac *m, int mi, int x, int y, int *item_out) {
    MacMenu *mm = &m->menu[mi];
    (void)x;
    int w = 24, i, row;
    for (i = 0; i < mm->nitems; i++) {
        int iw = text_width(m, mm->item[i]) + 40;
        if (iw > w) w = iw;
    }
    for (i = 0, row = 0; i < mm->nitems; i++) {
        int hgt = mm->item[i][0] == '-' ? 9 : 18;
        if (y >= 20 + 2 + row && y < 20 + 2 + row + hgt) {
            *item_out = i + 1;
            return w;
        }
        row += hgt;
    }
    *item_out = 0;
    return w;
}

static int t_menuselect(Mac *m, Hlew *h) {
    int v = (int16_t)ARG(0), hh = (int16_t)ARG(2);
    int i, x = 8, mi = -1;
    int w = 0, item = 0;

    /* The first call comes from a click in the menu bar. */
    for (i = 0; i < m->nbar; i++) {
        int mj = menu_index(m, m->mbar[i]);
        int tw;
        if (mj < 0) continue;
        tw = text_width(m, m->menu[mj].title) + 18;
        if (hh >= x && hh < x + tw) { mi = mj; break; }
        x += tw;
    }
    if (mi < 0) { done(m, 4); ret32(m, 0); return 0; }

    /* Wait for the click inside the popup, or a second click elsewhere. */
    if (!m->menu_tracking) {
        m->menu_tracking = 1;
        m->menu_track_handle = m->menu[mi].handle;
        m->menu_track_title = x;
        h->state = 0;
        return 1;
    }
    m->menu_tracking = 0;

    /* The release, then a press: read the current mouse. */
    if (v >= 20) {
        w = menu_item_at(m, mi, hh, v, &item);
        (void)w;
        if (item > 0 && m->menu[mi].enabled[item - 1]) {
            done(m, 4);
            ret32(m, ((uint32_t)(uint16_t)m->menu[mi].id << 16) | (uint32_t)item);
            return 0;
        }
    }
    done(m, 4);
    ret32(m, 0);
    return 0;
}

static int t_setmenuitemtext(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(6));
    int item = (int)ARG(4);
    char text[80];
    (void)h;
    if (i >= 0 && item >= 1 && item <= m->menu[i].nitems) {
        gstr(m, ARGL(0), text, sizeof text);
        memcpy(m->menu[i].item[item - 1], text, sizeof m->menu[i].item[0] - 1);
        m->menu[i].item[item - 1][sizeof m->menu[i].item[0] - 1] = 0;
    }
    done(m, 10);
    return 0;
}

static int t_getmenuhandle(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(0);
    int i;
    uint32_t found = 0;
    for (i = 0; i < m->nbar; i++) {
        int mi = menu_index(m, m->mbar[i]);
        if (mi >= 0 && m->menu[mi].id == id) { found = m->menu[mi].handle; break; }
    }
    (void)h;
    done(m, 2);
    ret32(m, found);
    return 0;
}

static int t_appendresmenu(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(4));
    char type[8];
    int nth;
    if (i >= 0) {
        int n = 0;
        while (n < 4) { type[n] = (char)gr8(m, ARGL(0) + (uint32_t)n); if (!type[n]) break; n++; }
        type[n] = 0;
        for (nth = 0;; nth++) {
            int idx = res_nth_type(m, type, nth);
            if (idx < 0) break;
            if (m->menu[i].nitems < 32) {
                snprintf(m->menu[i].item[m->menu[i].nitems], sizeof m->menu[i].item[0], "%s",
                         m->res[idx].name[0] ? m->res[idx].name : "item");
                m->menu[i].enabled[m->menu[i].nitems] = 1;
                m->menu[i].nitems++;
            }
        }
    }
    (void)h;
    done(m, 8);
    return 0;
}

static int t_menukey(Mac *m, Hlew *h) {
    unsigned ch = (unsigned)ARG(0) & 0xFF;
    int i, j;
    (void)h;
    for (i = 0; i < m->nbar; i++) {
        int mi = menu_index(m, m->mbar[i]);
        if (mi < 0) continue;
        for (j = 0; j < m->menu[mi].nitems; j++) {
            const char *t = m->menu[mi].item[j];
            if (t[0] == '/') {
                unsigned key = (unsigned char)t[1];
                if (key == ch && m->menu[mi].enabled[j]) {
                    done(m, 2);
                    ret32(m, ((uint32_t)(uint16_t)m->menu[mi].id << 16) | (uint32_t)(j + 1));
                    return 0;
                }
            }
        }
    }
    done(m, 2);
    ret32(m, 0);
    return 0;
}

static int t_disposemenu(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(0));
    if (i >= 0) m->menu[i].used = 0;
    (void)h;
    done(m, 4);
    return 0;
}

static int t_clear_menu_bar(Mac *m, Hlew *h) { (void)h; done(m, 0); m->nbar = 0; return 0; }

static void type_from_long(char *type, uint32_t v);

static int t_insertresmenu(Mac *m, Hlew *h) {
    int i = menu_index(m, ARGL(0));
    char type[8];
    int nth;
    if (i >= 0) {
        int n = (int)ARG(4);
        if (n > 4) n = 4;
        type_from_long(type, ARGL(6));
        type[n] = 0;
        for (nth = 0;; nth++) {
            int idx = res_nth_type(m, type, nth);
            MacRes *r;
            if (idx < 0) break;
            r = &m->res[idx];
            if (m->menu[i].nitems < 32) {
                snprintf(m->menu[i].item[m->menu[i].nitems], sizeof m->menu[i].item[0], "%s",
                         r->name[0] ? r->name : "item");
                m->menu[i].mark[m->menu[i].nitems] = 0;
                m->menu[i].enabled[m->menu[i].nitems] = 1;
                m->menu[i].cmd[m->menu[i].nitems] = (int16_t)(nth + 1);
                m->menu[i].nitems++;
            }
        }
    }
    (void)h;
    done(m, 10);
    return 0;
}

/* --------------------------------------------------------- Resource Mgr */

/* A resource type is passed as a four character code, not as a pointer. */
static void type_from_long(char *type, uint32_t v) {
    type[0] = (char)(v >> 24);
    type[1] = (char)(v >> 16);
    type[2] = (char)(v >> 8);
    type[3] = (char)v;
    type[4] = 0;
}

static int t_getresource(Mac *m, Hlew *h) {
    char type[5];
    int id = (int16_t)ARG(0);
    type_from_long(type, ARGL(2));
    (void)h;
    done(m, 6);
    ret32(m, res_handle(m, res_find(m, type, id)));
    return 0;
}

/* The standard ROM packages: the selector and the argument are on the stack
 * and the result goes back on the stack.  Pack6 selector 4 asks whether a
 * dialog item is present; answer no. */
static int t_pack6(Mac *m, Hlew *h) {
    uint32_t ra = gr32(m, m->a[7]);     /* the glue puts the return address on top */
    (void)h;
    m->a[7] = (m->a[7] + 8) & 0xFFFFFF; /* return address, selector, argument */
    m->a[7] = (m->a[7] - 2) & 0xFFFFFF;
    gw16(m, m->a[7], 0);
    m->pc = ra;
    return 0;
}

static int t_pack3(Mac *m, Hlew *h) {
    uint32_t ra = gr32(m, m->a[7]);
    (void)h;
    m->a[7] = (m->a[7] + 10) & 0xFFFFFF; /* return address, selector, pointer */
    m->a[7] = (m->a[7] - 2) & 0xFFFFFF;
    gw16(m, m->a[7], 0);
    m->pc = ra;
    return 0;
}

/* Polygons: the program opens one, adds points with Line/LineTo and closes
 * it.  The handle only has to exist; the points are not drawn yet. */
static int t_openpoly(Mac *m, Hlew *h) {
    (void)h;
    done(m, 0);
    ret32(m, mac_new_handle(m, 1024));
    return 0;
}
static int t_closepoly(Mac *m, Hlew *h) { (void)h; done(m, 0); return 0; }
static int t_killpoly(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_releaseresource(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_loadresource(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_detachresource(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

static int t_getresinfo(Mac *m, Hlew *h) {
    uint32_t namep = ARGL(0), typep = ARGL(4), idp = ARGL(8), res = ARGL(12);
    int i;
    for (i = 0; i < m->nblk; i++) {
        if (m->blk[i].used && m->blk[i].is_handle && m->blk[i].master == res) break;
    }
    if (i < m->nblk) {
        int r;
        for (r = 0; r < m->nres; r++) {
            if (m->res[r].loaded && *(uint32_t *)m->res[r].loaded == res) break;
        }
        if (r < m->nres) {
            gw16(m, idp, (uint32_t)(uint16_t)m->res[r].id);
            memcpy(mac_ptr(m, typep), m->res[r].type, 4);
            if (namep) put_pstr(m, namep, m->res[r].name);
        }
    }
    (void)h;
    done(m, 16);
    return 0;
}

static int t_getstring(Mac *m, Hlew *h) {
    int idx = res_find(m, "STR ", (int16_t)ARG(0));
    (void)h;
    done(m, 2);
    ret32(m, res_handle(m, idx));
    return 0;
}

static int t_curresfile(Mac *m, Hlew *h) { (void)m; (void)h; done(m, 0); ret16(m, 1); return 0; }
static int t_useResFile(Mac *m, Hlew *h) { (void)h; done(m, 2); return 0; }
static int t_countresources(Mac *m, Hlew *h) {
    char type[5];
    type_from_long(type, ARGL(0));
    (void)h;
    done(m, 4);
    ret16(m, res_count_type(m, type));
    return 0;
}

static int t_getindresource(Mac *m, Hlew *h) {
    char type[5];
    int nth = (int)ARG(0);
    type_from_long(type, ARGL(2));
    (void)h;
    done(m, 6);
    ret32(m, res_handle(m, res_nth_type(m, type, nth - 1)));
    return 0;
}

/* --------------------------------------------------------- Memory Mgr */

/* The Memory Manager traps are OS traps: the arguments arrive in D0 and A0
 * and the result goes back in A0 or D0.  The program's glue routines pop the
 * stack arguments into those registers before the trap. */
static int t_newptr(Mac *m, Hlew *h) {
    uint32_t size = m->d[0];
    uint32_t a;
    (void)h;
    a = mac_alloc(m, size);
    if (a && m->nblk < MAC_MAX_HANDLE) {
        MacBlock *b = &m->blk[m->nblk++];
        b->used = 1; b->is_handle = 0; b->addr = a; b->size = size; b->master = 0;
    }
    m->a[0] = a;
    return 0;
}

static int t_newhandle(Mac *m, Hlew *h) {
    uint32_t size = m->d[0];
    (void)h;
    m->a[0] = mac_new_handle(m, size);
    return 0;
}

static int t_disposptr(Mac *m, Hlew *h) { (void)m; (void)h; return 0; }
static int t_disposhandle(Mac *m, Hlew *h) { (void)m; (void)h; return 0; }

static int t_gethandlesize(Mac *m, Hlew *h) {
    (void)h;
    m->d[0] = block_size(m, m->a[0], 1);
    return 0;
}

static int t_getptrsize(Mac *m, Hlew *h) {
    (void)h;
    m->d[0] = block_size(m, m->a[0], 0);
    return 0;
}

static int t_sethandlesize(Mac *m, Hlew *h) { (void)m; (void)h; return 0; }

static int t_blockmove(Mac *m, Hlew *h) {
    uint32_t n = ARGL(0), dst = ARGL(4), src = ARGL(8);
    (void)h;
    /* The program's BlockMove glue pops the return address into D1 and the
     * arguments into A0/A1/D0 before it calls the trap, so the stack holds
     * no arguments.  A code address in D1 marks that form. */
    if ((m->d[1] >= 0x100000 && m->d[1] < 0x1100000) || n == 0 ||
        n > MAC_MEM_SIZE || src >= MAC_MEM_SIZE || dst >= MAC_MEM_SIZE) {
        src = m->a[0]; dst = m->a[1]; n = m->d[0];
        done(m, 0);
    } else {
        done(m, 12);
    }
    if (getenv("MAC_TRACE"))
        fprintf(stderr, "mac: blockmove %06X -> %06X n=%u a5=%06X d0=%08X d1=%08X a0=%06X a1=%06X\n",
                src, dst, n, m->a5, m->d[0], m->d[1], m->a[0], m->a[1]);
    if (src < MAC_MEM_SIZE && dst < MAC_MEM_SIZE && n <= MAC_MEM_SIZE)
        memmove(mac_ptr(m, dst), mac_ptr(m, src), n);
    return 0;
}

static int t_hlocks(Mac *m, Hlew *h) {
    uint32_t hnd = m->a[0];
    int i;
    for (i = 0; i < m->nblk; i++) if (m->blk[i].used && m->blk[i].master == hnd) m->blk[i].locked = 1;
    (void)h;
    return 0;
}

static int t_hunlock(Mac *m, Hlew *h) {
    uint32_t hnd = m->a[0];
    int i;
    for (i = 0; i < m->nblk; i++) if (m->blk[i].used && m->blk[i].master == hnd) m->blk[i].locked = 0;
    (void)h;
    done(m, 0);
    return 0;
}

/* Traps that only have to take their arguments off the stack. */
#define STUB(fn, n) static int fn(Mac *m, Hlew *h) { (void)h; done(m, n); return 0; }
STUB(t_stub0, 0)
STUB(t_stub2, 2)
STUB(t_stub4, 4)
STUB(t_stub8, 8)
STUB(t_stub12, 12)
STUB(t_stub22, 22)
STUB(t_stub24, 24)

static int t_bitops(Mac *m, Hlew *h, int which) {
    uint32_t a = ARGL(0), b = ARGL(4);
    int i, n = (int)(b & 31);
    (void)h;
    switch (which) {
    case 0:  /* BitTst(bit, long *) */
        done(m, 8);
        ret16(m, (gr32(m, b) >> (31 - n)) & 1);
        break;
    case 1: case 2: case 3: case 4: {   /* BitAnd/Or/Xor/Not: on byte arrays */
        uint8_t *pa = mac_ptr(m, a), *pb = mac_ptr(m, b);
        for (i = 0; i < n; i++) {
            if (which == 1) pa[i] &= pb[i];
            else if (which == 2) pa[i] |= pb[i];
            else if (which == 3) pa[i] ^= pb[i];
            else pa[i] = (uint8_t)~pb[i];
        }
        done(m, 8);
        break;
    }
    default: {                          /* BitShift */
        uint32_t count = ARGL(4) & 0xFFFF;
        (void)count;
        done(m, 8);
    }
    }
    return 0;
}

static int t_bittst(Mac *m, Hlew *h) { return t_bitops(m, h, 0); }
static int t_bitand(Mac *m, Hlew *h) { return t_bitops(m, h, 1); }
static int t_bitor(Mac *m, Hlew *h) { return t_bitops(m, h, 2); }
static int t_bitxor(Mac *m, Hlew *h) { return t_bitops(m, h, 3); }
static int t_bitnot(Mac *m, Hlew *h) { return t_bitops(m, h, 4); }
static int t_bitshift(Mac *m, Hlew *h) { return t_bitops(m, h, 5); }

/* -------------------------------------------------------- Event Manager */

static int t_getnextevent(Mac *m, Hlew *h) {
    uint32_t rec = ARGL(0);
    uint16_t mask = (uint16_t)ARG(4);
    if (take_evt(m, mask, rec)) { done(m, 6); ret16(m, 1); return 0; }
    if (mask & 0x01) {                  /* the caller accepts a null event */
        gw16(m, rec, 0);
        gw32(m, rec + 2, 0);
        gw32(m, rec + 6, m->ticks);
        gw16(m, rec + 10, (uint32_t)m->mouse_v);
        gw16(m, rec + 12, (uint32_t)m->mouse_h);
        gw16(m, rec + 14, 0);
        done(m, 6);
        ret16(m, 1);
        return 0;
    }
    (void)h;
    h->state = 0;                       /* wait for input */
    return 1;
}

static int t_waitnextevent(Mac *m, Hlew *h) {
    uint32_t rec = ARGL(0);
    if (take_evt(m, 0xFFFF, rec)) { done(m, 12); ret16(m, 1); return 0; }
    /* A null event lets the game keep drawing while it waits. */
    gw16(m, rec, 0);
    gw32(m, rec + 2, 0);
    gw32(m, rec + 6, m->ticks);
    gw16(m, rec + 10, (uint32_t)m->mouse_v);
    gw16(m, rec + 12, (uint32_t)m->mouse_h);
    gw16(m, rec + 14, 0);
    done(m, 12);
    ret16(m, 1);
    (void)h;
    return 0;
}

static int t_eventavail(Mac *m, Hlew *h) {
    uint32_t rec = ARGL(0);
    if (take_evt(m, 0xFFFF, rec)) { done(m, 6); ret16(m, 1); return 0; }
    (void)h;
    done(m, 6);
    ret16(m, 0);
    return 0;
}

static int t_stilldown(Mac *m, Hlew *h) { (void)h; done(m, 0); ret16(m, m->mouse_down); return 0; }
static int t_button(Mac *m, Hlew *h) { (void)h; done(m, 0); ret16(m, m->mouse_down); return 0; }

static int t_getmouse(Mac *m, Hlew *h) {
    uint32_t p = ARGL(0);
    (void)h;
    gw16(m, p, (uint32_t)m->mouse_v);
    gw16(m, p + 2, (uint32_t)m->mouse_h);
    done(m, 4);
    return 0;
}

static int t_tickcount(Mac *m, Hlew *h) {
    (void)h;
    if (getenv("MAC_TRACE") && m->trap_counts > 55) {
        extern void m68k_trace(int n);
        m68k_trace(250);
    }
    done(m, 0);
    ret32(m, m->ticks);
    return 0;
}

static int t_sysbeep(Mac *m, Hlew *h) { (void)h; done(m, 2); return 0; }

/* ---------------------------------------------------- misc OS utilities */

static int t_random(Mac *m, Hlew *h) {
    m->rand_seed = m->rand_seed * 16807 % 2147483647;
    (void)h;
    done(m, 0);
    ret16(m, (int)((m->rand_seed >> 8) & 0xFFFF));
    return 0;
}

static int t_stripaddress(Mac *m, Hlew *h) {
    uint32_t a = ARGL(0);
    (void)h;
    done(m, 4);
    ret32(m, a & 0xFFFFFF);
    return 0;
}

static int t_getscrap(Mac *m, Hlew *h) { (void)h; done(m, 12); ret32(m, (uint32_t)-1); return 0; }
static int t_zeroscrap(Mac *m, Hlew *h) { (void)h; done(m, 0); ret32(m, 0); return 0; }
static int t_infoscrap(Mac *m, Hlew *h) { (void)h; done(m, 0); ret32(m, 0); return 0; }

static int t_freemem(Mac *m, Hlew *h) { (void)h; m->d[0] = MAC_HEAP_END - m->heap_top; return 0; }

/* GetKeys: the key map pointer is in A0 and no key is down. */
static int t_getkeys(Mac *m, Hlew *h) {
    (void)h;
    if (m->a[0] && m->a[0] < MAC_MEM_SIZE) memset(mac_ptr(m, m->a[0]), 0, 4);
    return 0;
}

static int t_newcontrol(Mac *m, Hlew *h) {
    (void)h;
    done(m, 30);
    ret32(m, mac_new_handle(m, 64));
    return 0;
}
static int t_initcursor(Mac *m, Hlew *h) { (void)h; done(m, 0); return 0; }
static int t_cursor(Mac *m, Hlew *h) { (void)h; done(m, 0); return 0; }


/* -------------------------------------------------------- Dialog Manager */

static int t_initdialogs(Mac *m, Hlew *h) { (void)h; done(m, 0); return 0; }

static int t_getnewdialog(Mac *m, Hlew *h) {
    int id = (int16_t)ARG(8);
    int idx = res_find(m, "DLOG", id);
    uint32_t port = 0;
    if (idx >= 0) {
        uint32_t p = m->res[idx].data;
        int l, t, r, b;
        char title[80];
        get_rect(m, p, &l, &t, &r, &b);
        gstr(m, p + 10, title, sizeof title);
        port = win_new(m, l, t, r, b, title, 1, 0, 1);
    }
    (void)h;
    done(m, 10);
    ret32(m, port);
    return 0;
}

static int t_disposedialog(Mac *m, Hlew *h) {
    int i = win_index(m, ARGL(0));
    if (i >= 0) { m->win[i].visible = 0; m->win[i].used = 0; }
    (void)h;
    done(m, 4);
    return 0;
}

static int t_modaldialog(Mac *m, Hlew *h) {
    (void)m; (void)h;
    done(m, 8);
    ret16(m, 1);                        /* the OK item */
    return 0;
}

static int t_getdialogitem(Mac *m, Hlew *h) {
    uint32_t text = ARGL(0), box = ARGL(4), hand = ARGL(8), kind = ARGL(12);
    (void)h;
    if (kind) gw16(m, kind, 0);
    if (hand) gw32(m, hand, 0);
    if (box) put_rect(m, box, 0, 0, 0, 0);
    if (text) gw32(m, text, 0);
    done(m, 22);
    return 0;
}

static int t_cautionalert(Mac *m, Hlew *h) { (void)h; done(m, 6); ret16(m, 2); return 0; }
static int t_paramtext(Mac *m, Hlew *h) { (void)h; done(m, 16); return 0; }
static int t_setcontrolvalue(Mac *m, Hlew *h) { (void)h; done(m, 6); return 0; }

/* TextEdit: the guest gives us a handle and a record; keep the text in it. */
static int t_exit(Mac *m, Hlew *h) {
    (void)m;
    h->state = 2;
    m->stopped = 1;
    return 0;
}

static int t_newrgn(Mac *m, Hlew *h) {
    uint32_t r = mac_new_handle(m, 10);
    (void)h;
    done(m, 0);
    ret32(m, r);
    return 0;
}

static int t_teinit(Mac *m, Hlew *h) { (void)h; done(m, 0); return 0; }
static int t_tegettext(Mac *m, Hlew *h) { (void)h; done(m, 4); ret32(m, gr32(m, ARGL(0) + 12)); return 0; }
static int t_tecaltext(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_setselect(Mac *m, Hlew *h) { (void)h; done(m, 8); return 0; }
static int t_tekey(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }
static int t_teclick(Mac *m, Hlew *h) { (void)h; done(m, 10); return 0; }
static int t_teidle(Mac *m, Hlew *h) { (void)h; done(m, 4); return 0; }

/* -------------------------------------------------------- File Manager */

static int t_file_error(Mac *m, Hlew *h) {
    uint32_t pb = ARGL(0);
    (void)h;
    gw16(m, pb + 4, 0xFFFF);            /* ioResult = -1: file not found */
    done(m, 4);
    return 0;
}

/* --------------------------------------------------------------- table */

static const MacTrapEntry TRAPS[] = {
    {0xA000, "Open", t_file_error},
    {0xA001, "Close", t_file_error},
    {0xA002, "Read", t_file_error},
    {0xA003, "Write", t_file_error},
    {0xA008, "Create", t_file_error},
    {0xA009, "Delete", t_file_error},
    {0xA00C, "GetFileInfo", t_file_error},
    {0xA00E, "UnmountVol", t_file_error},
    {0xA011, "GetEOF", t_file_error},
    {0xA012, "SetEOF", t_file_error},
    {0xA014, "GetVol", t_file_error},
    {0xA018, "GetFPos", t_file_error},
    {0xA01F, "DisposePtr", t_disposptr},
    {0xA023, "DisposeHandle", t_disposhandle},
    {0xA024, "SetHandleSize", t_sethandlesize},
    {0xA025, "GetHandleSize", t_gethandlesize},
    {0xA029, "HLock", t_hlocks},
    {0xA02A, "HUnlock", t_hunlock},
    {0xA02D, "SetApplLimit", t_stub0},
    {0xA02E, "BlockMove", t_blockmove},
    {0xA04B, "SetGrowZone", t_stub0},
    {0xA036, "MoreMasters", t_stub0},
    {0xA044, "SetFPos", t_file_error},
    {0xA064, "MoveHHi", t_stub0},
    {0xA069, "HGetState", t_stub0},
    {0xA06A, "HSetState", t_stub0},
    {0xA11E, "NewPtr", t_newptr},
    {0xA122, "NewHandle", t_newhandle},
    {0xA01E, "NewPtrLong", t_newptr},
    {0xA022, "NewHandleLong", t_newhandle},
    {0xA021, "GetPtrSize", t_getptrsize},
    {0xA055, "StripAddress", t_stripaddress},
    {0xA063, "MaxApplZone", t_stub0},
    {0xA06D, "InitEvents", t_stub0},
    {0xA851, "SetCursor", t_stub4},
    {0xA01C, "FreeMem", t_freemem},
    {0xA11D, "MaxMem", t_freemem},
    {0xA904, "DrawGrowIcon", t_stub4},
    {0xA954, "NewControl", t_newcontrol},
    {0xA976, "GetKeys", t_getkeys},
    {0xA957, "ShowControl", t_stub4},
    {0xA958, "HideControl", t_stub4},
    {0xA959, "MoveControl", t_stub8},
    {0xA95C, "SizeControl", t_stub8},
    {0xA9B3, "SystemClick", t_stub4},
    {0xA9B4, "SystemTask", t_stub0},
    {0xA9B5, "SystemMenu", t_stub4},
    {0xA852, "HideCursor", t_cursor},
    {0xA853, "ShowCursor", t_cursor},
    {0xA856, "ObscureCursor", t_cursor},
    {0xA850, "InitCursor", t_initcursor},
    {0xA860, "WaitNextEvent", t_waitnextevent},
    {0xA861, "Random", t_random},
    {0xA865, "GetPixel", t_stub4},
    {0xA868, "FixMul", t_fixmul},
    {0xA869, "FixRatio", t_fixratio},
    {0xA86A, "HiWord", t_hiword},
    {0xA86B, "LoWord", t_loword},
    {0xA86D, "InitPort", t_initport},
    {0xA86E, "InitGraf", t_initgraf},
    {0xA8FE, "InitFonts", t_stub0},
    {0xA86F, "OpenPort", t_openport},
    {0xA870, "LocalToGlobal", t_globalpt},
    {0xA871, "GlobalToLocal", t_globalpt},
    {0xA873, "SetPort", t_setport},
    {0xA874, "GetPort", t_getport},
    {0xA878, "SetOrigin", t_setorigin},
    {0xA879, "SetClip", t_setclip},
    {0xA87A, "GetClip", t_getclip},
    {0xA87B, "ClipRect", t_cliprect},
    {0xA87D, "ClosePort", t_closeport},
    {0xA87E, "AddPt", t_addpt},
    {0xA87F, "SubPt", t_subpt},
    {0xA880, "SetPt", t_setpt},
    {0xA881, "EqualPt", t_stub8},
    {0xA883, "DrawChar", t_drawchar},
    {0xA884, "DrawString", t_drawstring},
    {0xA885, "DrawText", t_drawtext},
    {0xA886, "TextWidth", t_textwidth},
    {0xA887, "TextFont", t_textfont},
    {0xA888, "TextFace", t_textface},
    {0xA889, "TextMode", t_textmode},
    {0xA88A, "TextSize", t_textsize},
    {0xA88B, "GetFontInfo", t_getfontinfo},
    {0xA88C, "StringWidth", t_stringwidth},
    {0xA88D, "CharWidth", t_charwidth},
    {0xA891, "LineTo", t_lineto},
    {0xA892, "Line", t_line},
    {0xA893, "MoveTo", t_moveto},
    {0xA896, "HidePen", t_hidepen},
    {0xA897, "ShowPen", t_showpen},
    {0xA898, "GetPenState", t_penstate},
    {0xA899, "SetPenState", t_setpenstate},
    {0xA89A, "GetPen", t_getpen},
    {0xA89B, "PenSize", t_pensize},
    {0xA89C, "PenMode", t_penmode},
    {0xA89D, "PenPat", t_penpat},
    {0xA89E, "PenNormal", t_pennormal},
    {0xA8A1, "FrameRect", t_framerect},
    {0xA8A2, "PaintRect", t_paintrect},
    {0xA8A3, "EraseRect", t_eraserect},
    {0xA8A4, "InverRect", t_invertrect},
    {0xA8A5, "FillRect", t_fillrect},
    {0xA8A6, "EqualRect", t_stub8},
    {0xA8A7, "SetRect", t_setrect},
    {0xA8A8, "OffsetRect", t_offsetrect},
    {0xA8A9, "InsetRect", t_insetrect},
    {0xA8AA, "SectRect", t_sectrect},
    {0xA8AB, "UnionRect", t_unionrect},
    {0xA8AD, "PtInRect", t_ptinrect},
    {0xA8AE, "EmptyRect", t_emptyrect},
    {0xA8B0, "FrameRoundRect", t_framerect},
    {0xA8B1, "PaintRoundRect", t_paintrect},
    {0xA8B7, "FrameOval", t_framerect},
    {0xA8B8, "PaintOval", t_paintrect},
    {0xA8D8, "NewRgn", t_newrgn},
    {0xA8D9, "DisposRgn", t_disposptr},
    {0xA858, "BitAnd", t_bitand},
    {0xA859, "BitXOr", t_bitxor},
    {0xA85A, "BitNot", t_bitnot},
    {0xA85B, "BitOr", t_bitor},
    {0xA85C, "BitShift", t_bitshift},
    {0xA85D, "BitTst", t_bittst},
    {0xA866, "StuffHex", t_stub4},
    {0xA8AC, "Pt2Rect", t_stub12},
    {0xA8C3, "PtToAngle", t_stub12},
    {0xA8DF, "RectRgn", t_stub8},
    {0xA8EC, "CopyBits", t_stub22},
    {0xA8F2, "PicComment", t_stub8},
    {0xA8F3, "OpenPicture", t_stub4},
    {0xA8F4, "ClosePicture", t_stub0},
    {0xA8F6, "DrawPicture", t_stub8},
    {0xA8F9, "MapPt", t_stub12},
    {0xA8EA, "SetStdProcs", t_stub4},
    {0xA8ED, "SeedFill", t_stub24},
    {0xA910, "GetWMgrPort", t_getwmgrport},
    {0xA912, "InitWindows", t_initwindows},
    {0xA913, "NewWindow", t_newwindow},
    {0xA914, "DisposeWindow", t_disposewindow},
    {0xA915, "ShowWindow", t_showwindow},
    {0xA916, "HideWindow", t_hidewindow},
    {0xA919, "GetWTitle", t_gettitle},
    {0xA91A, "SetWTitle", t_settitle},
    {0xA91E, "TrackGoAway", t_trackgoaway},
    {0xA91F, "SelectWindow", t_selectwindow},
    {0xA920, "BringToFront", t_bringtofront},
    {0xA921, "SendBehind", t_sendbehind},
    {0xA922, "BeginUpDate", t_beginupdate},
    {0xA923, "EndUpDate", t_endupdate},
    {0xA924, "FrontWindow", t_frontwindow},
    {0xA925, "DragWindow", t_dragwindow},
    {0xA927, "InvalRect", t_stub4},
    {0xA928, "InvalRgn", t_stub4},
    {0xA92B, "GrowWindow", t_growwindow},
    {0xA92C, "FindWindow", t_findwindow},
    {0xA92E, "SetWindowPic", t_setwindowpic},
    {0xA930, "InitMenus", t_initmenus},
    {0xA931, "NewMenu", t_newmenu},
    {0xA932, "DisposeMenu", t_disposemenu},
    {0xA933, "AppendMenu", t_appendmenu},
    {0xA934, "ClearMenuBar", t_clear_menu_bar},
    {0xA935, "InsertMenu", t_insertmenu},
    {0xA936, "DeleteMenu", t_stub2},
    {0xA937, "DrawMenuBar", t_drawmenubar},
    {0xA938, "HiliteMenu", t_hilitemenu},
    {0xA939, "EnableItem", t_enableitem},
    {0xA93A, "DisableItem", t_disableitem},
    {0xA93C, "SetMenuBar", t_setmenubar},
    {0xA93D, "MenuSelect", t_menuselect},
    {0xA93E, "MenuKey", t_menukey},
    {0xA945, "CheckItem", t_checkitem},
    {0xA946, "GetMenuItemText", t_getmenuitemtext},
    {0xA947, "SetMenuItemText", t_setmenuitemtext},
    {0xA948, "CalcMenuSize", t_stub4},
    {0xA949, "GetMenuHandle", t_getmenuhandle},
    {0xA94A, "SetMFlash", t_stub2},
    {0xA94C, "FlashMenuBar", t_stub2},
    {0xA94D, "AppendResMenu", t_appendresmenu},
    {0xA94E, "PinRect", t_stub12},
    {0xA94F, "DeltaPoint", t_stub8},
    {0xA943, "GetItmMark", t_stub4},
    {0xA944, "SetItmMark", t_stub8},
    {0xA94B, "GetMBarHeight", t_getmbarheight},
    {0xA950, "CountMItems", t_countmitems},
    {0xA951, "InsertResMenu", t_insertresmenu},
    {0xA963, "SetControlValue", t_setcontrolvalue},
    {0xA96D, "Draw1Control", t_stub4},
    {0xA969, "DrawControls", t_stub4},
    {0xA970, "GetNextEvent", t_getnextevent},
    {0xA971, "EventAvail", t_eventavail},
    {0xA972, "GetMouse", t_getmouse},
    {0xA973, "StillDown", t_stilldown},
    {0xA974, "Button", t_button},
    {0xA975, "TickCount", t_tickcount},
    {0xA97B, "InitDialogs", t_initdialogs},
    {0xA97C, "GetNewDialog", t_getnewdialog},
    {0xA983, "DisposeDialog", t_disposedialog},
    {0xA985, "Alert", t_cautionalert},
    {0xA986, "StopAlert", t_cautionalert},
    {0xA987, "NoteAlert", t_cautionalert},
    {0xA988, "CautionAlert", t_cautionalert},
    {0xA98B, "ParamText", t_paramtext},
    {0xA98D, "GetDialogItem", t_getdialogitem},
    {0xA991, "ModalDialog", t_modaldialog},
    {0xA992, "DetachResource", t_detachresource},
    {0xA994, "CurResFile", t_curresfile},
    {0xA995, "InitResources", t_stub0},
    {0xA998, "UseResFile", t_useResFile},
    {0xA99C, "CountResources", t_countresources},
    {0xA99D, "GetIndResource", t_getindresource},
    {0xA9A0, "GetResource", t_getresource},
    {0xA8CB, "OpenPoly", t_openpoly},
    {0xA8CC, "ClosePoly", t_closepoly},
    {0xA8CD, "KillPoly", t_killpoly},
    {0xADEA, "Pack3", t_pack3},
    {0xADED, "Pack6", t_pack6},
    {0xA9A2, "LoadResource", t_loadresource},
    {0xA9A3, "ReleaseResource", t_releaseresource},
    {0xA9A8, "GetResInfo", t_getresinfo},
    {0xA9BA, "GetString", t_getstring},
    {0xA9BD, "GetNewWindow", t_getnewwindow},
    {0xA9BF, "GetMenu", t_getmenu},
    {0xA9C0, "GetNewMBar", t_getnewmbar},
    {0xA9C8, "SysBeep", t_sysbeep},
    {0xA9CC, "TEInit", t_teinit},
    {0xA9CB, "TETextBox", t_stub12},
    {0xA9CD, "TEGetText", t_tegettext},
    {0xA9D2, "TECalText", t_tecaltext},
    {0xA9D4, "TESetSelect", t_setselect},
    {0xA9D7, "TEKey", t_tekey},
    {0xA9DC, "TEClick", t_teclick},
    {0xA9DA, "TEIdle", t_teidle},
    {0xA9E1, "TEDelete", t_stub4},
    {0xA9E2, "TEInsert", t_stub8},
    {0xA9E3, "TEActivate", t_stub4},
    {0xA9E4, "TEDeactivate", t_stub4},
    {0xA9F0, "LoadSeg", NULL},          /* handled inside mac_trap */
    {0xA9F1, "UnLoadSeg", t_stub0},
    {0xA9F4, "ExitToShell", t_exit},
    {0xA9F9, "InfoScrap", t_infoscrap},
    {0xA9FA, "UnloadScrap", t_zeroscrap},
    {0xA9FB, "PutScrap", t_zeroscrap},
    {0xA9FC, "ZeroScrap", t_zeroscrap},
    {0xA9FD, "GetScrap", t_getscrap},
    {0xAA14, "RGBForeColor", t_stub4},
    {0xAA15, "RGBBackColor", t_stub4},
};

int mac_trap(Mac *m, uint16_t trap) {
    size_t i;
    Hlew *h = m->h;

    if (trap == 0xA9F0) {               /* LoadSeg: jump to the routine */
        uint16_t seg = (uint16_t)gr16(m, m->pc);
        m->pc = (m->pc + 2) & 0xFFFFFF;
        if (seg < 32 && m->code[seg]) {
            m->pc = m->code[seg];
        }
        return 0;
    }

    for (i = 0; i < sizeof(TRAPS) / sizeof(TRAPS[0]); i++) {
        if (TRAPS[i].trap == trap) {
            snprintf(m->last_trap, sizeof m->last_trap, "%s", TRAPS[i].name);
            m->trap_counts++;
            if (getenv("MAC_TRACE") && m->trap_counts < 5000)
                fprintf(stderr, "trap %s pc=%06X a5=%06X sp=%06X\n", TRAPS[i].name, m->pc, m->a[5], m->a[7]);
            {
                int r = TRAPS[i].fn ? TRAPS[i].fn(m, h) : 0;
                if (getenv("MAC_TRACE") && m->a5 && gr32(m, m->a5 + 32) != 0x00014EF9) {
                    static int warnedt;
                    if (!warnedt) {
                        warnedt = 1;
                        fprintf(stderr, "mac: jt clobbered after %s: %08X %08X\n", TRAPS[i].name,
                                gr32(m, m->a5 + 32), gr32(m, m->a5 + 36));
                    }
                }
                return r;
            }
        }
    }
    snprintf(m->last_trap, sizeof m->last_trap, "unknown %04X", trap);
    if (getenv("MAC_TRACE")) {
        static int warnedu;
        fprintf(stderr, "unknown trap %04X at %06X\n", trap, m->pc);
        if (!warnedu) { extern void m68k_dump_recent(void); warnedu = 1; m68k_dump_recent(); }
    }
    if (h && h->loglen < 3000) mac_log(h, "unknown trap %04X", trap);
    return 0;
}

/* ------------------------------------------------------------- the app */

static int strip_macbinary(const uint8_t *image, size_t size, uint8_t **rsrc,
                           size_t *rsrc_len, uint8_t **data, size_t *data_len,
                           char *name, size_t name_cap) {
    if (size < 128) return 0;
    if (image[0] == 0 && image[2] == 0x05 && image[3] == 0x16) {
        /* AppleSingle (00) or AppleDouble (07) */
        uint32_t count = rf16(image, 24), i;
        uint32_t table = 26;
        *rsrc = NULL;
        *data = NULL;
        for (i = 0; i < count && table + 12 <= size; i++, table += 12) {
            uint32_t id = rf32(image, table);
            uint32_t off = rf32(image, table + 4);
            uint32_t len = rf32(image, table + 8);
            if (off + len > size) continue;
            if (id == 2) { *rsrc = (uint8_t *)(image + off); *rsrc_len = len; }
            if (id == 1) { *data = (uint8_t *)(image + off); *data_len = len; }
        }
        return *rsrc != NULL;
    }
    if (image[0] != 0) return 0;
    {
        uint32_t dlen = rf32(image, 83), rlen = rf32(image, 87);
        uint32_t rstart = 128 + ((dlen + 127) & ~127u);
        int n;
        if (!rlen || rstart + rlen > size) return 0;
        *rsrc = (uint8_t *)(image + rstart);
        *rsrc_len = rlen;
        *data = (uint8_t *)(image + 128);
        *data_len = dlen;
        n = image[1] <= 63 ? image[1] : 0;
        if (n > (int)name_cap - 1) n = (int)name_cap - 1;
        memcpy(name, image + 2, (size_t)n);
        name[n] = 0;
        return 1;
    }
}

int mac_open(Hlew *h, const uint8_t *image, size_t size) {
    Mac *m;
    uint8_t *rsrc = NULL, *data = NULL;
    size_t rsrc_len = 0, data_len = 0;
    char name[64] = "Mac program";

    if (!strip_macbinary(image, size, &rsrc, &rsrc_len, &data, &data_len, name, sizeof name))
        return 0;

    m = (Mac *)calloc(1, sizeof(Mac));
    if (!m) return 0;
    m->mem = (uint8_t *)calloc(1, MAC_MEM_SIZE);
    m->bits = (uint8_t *)calloc(1, (size_t)MAC_SCREEN_W * MAC_SCREEN_H);
    if (!m->mem || !m->bits) {
        free(m->mem); free(m->bits); free(m);
        return 0;
    }
    m->rsrc = rsrc;
    m->rsrc_size = rsrc_len;
    m->h = h;
    m->heap_top = MAC_HEAP_BASE;
    m->rand_seed = 1;
    snprintf(m->name, sizeof m->name, "%s", name);
    if (!res_load(m)) {
        free(m->mem); free(m->bits); free(m);
        return 0;
    }

    /* CODE 0 holds no code. After a 4-byte length word it has the above-A5
     * size, the below-A5 size, the jump table size and its offset, then the
     * table: for each routine the offset in its segment and the segment
     * number. The other CODE resources hold the code, 4 bytes in. */
    {
        int c0 = res_find(m, "CODE", 0);
        const uint8_t *cd;
        uint32_t above, below, jtsize, jtoff, base, a5, i, seg;
        if (c0 < 0 || m->res[c0].size < 24) return 0;
        cd = m->rsrc + m->res[c0].data;
        above = rf32(cd, 4);
        below = rf32(cd, 8);
        jtsize = rf32(cd, 12);
        jtoff = rf32(cd, 16);
        if (above > 0x200000 || below > 0x200000) return 0;
        if (jtsize > 0x100000 || below < 0x40) return 0;
        (void)jtoff;

        /* Every segment goes into memory once; no segment is ever unloaded. */
        {
            uint32_t at = 0x00100000;
            for (seg = 1; seg < 32; seg++) {
                int idx = res_find(m, "CODE", (int)seg);
                if (idx < 0) continue;
                if (at + m->res[idx].size > MAC_MEM_SIZE) return 0;
                memcpy(mac_ptr(m, at), m->rsrc + m->res[idx].data, m->res[idx].size);
                /* A segment starts with its length, the index of its first
                 * jump table entry and its entry count, then the code. */
                m->code[seg] = at + 8;
                if (getenv("MAC_TRACE")) {
                    char fn[64];
                    FILE *f;
                    fprintf(stderr, "seg %u at %06X size %u\n", seg, at, m->res[idx].size);
                    snprintf(fn, sizeof fn, "/tmp/seg%u.bin", seg);
                    f = fopen(fn, "wb");
                    if (f) { fwrite(m->rsrc + m->res[idx].data, 1, m->res[idx].size, f); fclose(f); }
                }
                at += (m->res[idx].size + 15) & ~15u;
            }
            m->ncode = 31;
        }

        /* A5 world: globals below A5, then the parameters and jump table. */
        base = 0x0060000;
        a5 = base + below;
        m->a5 = a5;
        gw32(m, a5, base);              /* first parameter: QuickDraw globals */
        /* The A5 world header the ROM fills in: sizes and jump table offset.
         * The startup does LINK A5,#0 (A5 = SP-4) and then SUBA.L A5@(16),SP,
         * so with SP at the A5 base it reads the below size at A5+12. */
        gw32(m, a5 + 12, below);
        gw32(m, a5 + 16, above);
        gw32(m, a5 + 20, jtsize);
        gw32(m, a5 + 24, jtoff);
        if (jtsize) memset(mac_ptr(m, a5 + 32), 0, jtsize);

        /* Patch every entry to "segment word + JMP absolute": the guest
         * never has to call LoadSeg, the same way the ROM patches it. */
        for (i = 0; jtsize && i + 8 <= jtsize; i += 8) {
            const uint8_t *e = cd + 20 + i;
            uint16_t off = (uint16_t)((e[0] << 8) | e[1]);
            uint16_t s = (uint16_t)((e[4] << 8) | e[5]);
            uint32_t dst = a5 + 32 + i;
            if (s >= 32 || !m->code[s]) continue;
            gw16(m, dst, s);
            gw8(m, dst + 2, 0x4E);
            gw8(m, dst + 3, 0xF9);
            gw32(m, dst + 4, m->code[s] + off);
            if (getenv("MAC_TRACE") && (i / 8 == 24 || i / 8 == 37 || i / 8 == 41 || i / 8 == 100 || i / 8 == 104 || m->code[s] + off == 0x100402 || m->code[s] + off == 0x10041C))
                fprintf(stderr, "entry %u (a5+%u) -> %06X\n", (unsigned)(i / 8), (unsigned)(32 + i), m->code[s] + off);
        }
        /* AppParmHandle: an empty launch parameter block (message 0, count 0),
         * so a program can tell it was started without a document. */
        {
            uint32_t ph = mac_new_handle(m, 4);
            if (ph) {
                gw16(m, ph, 0);
                gw16(m, ph + 2, 0);
                gw32(m, 0x0AEC, ph);
            }
        }
        if (getenv("MAC_TRACE"))
            fprintf(stderr, "entry0 at %06X: %08X %08X, entry205: %08X %08X\n", a5 + 32,
                    gr32(m, a5 + 32), gr32(m, a5 + 36),
                    gr32(m, a5 + 32 + 8 * 205), gr32(m, a5 + 32 + 8 * 205 + 4));
        gw32(m, 0x904, a5);
        gw32(m, 0x908, base);
        gw32(m, 0x90C, base + below + above);   /* BufPtr */
        put_pstr(m, 0x910, m->name);            /* CurApName */
        gw16(m, 0x0BAA, 20);                    /* MBarHeight */

        m68k_reset(m);
        m->a[5] = a5;
        m->a[7] = base;                 /* the stack starts below the A5 globals */
        m->a[4] = a5 + 32;

        /* Start at the routine of the first jump table entry. */
        if (jtsize >= 8) {
            const uint8_t *e = cd + 20;
            uint16_t off = (uint16_t)((e[0] << 8) | e[1]);
            uint16_t s = (uint16_t)((e[4] << 8) | e[5]);
            if (s < 32 && m->code[s]) m->pc = m->code[s] + off;
        }
        if (!m->pc && m->code[1]) m->pc = m->code[1];
    }

    h->mac = m;
    h->screen_w = MAC_SCREEN_W;
    h->screen_h = MAC_SCREEN_H;
    snprintf(h->title, sizeof h->title, "%s", m->name);
    m->fg = 0x000000;
    m->bg = 0xFFFFFF;
    m->pen_down = 1;
    m->pn_size_h = m->pn_size_v = 1;
    m->size = 12;
    m->font = 0;
    m->ticks = 0;
    snprintf(m->last_trap, sizeof m->last_trap, "start");
    return 1;
}

void mac_close(Hlew *h) {
    Mac *m = (Mac *)h->mac;
    if (!m) return;
    free(m->mem);
    free(m->bits);
    free(m);
    h->mac = NULL;
}

void mac_key(Hlew *h, int vk, int down) {
    Mac *m = (Mac *)h->mac;
    if (!m) return;
    if (vk == 8) m->key_char = 8;
    else if (vk == 13) m->key_char = 13;
    else if (vk == 27) m->key_char = 27;
    else if (vk >= 32 && vk < 127) m->key_char = (uint8_t)vk;
    else return;
    m->key_pending = 1;
    m->key_down = down;
}

int mac_run(Hlew *h, int max_steps) {
    Mac *m = (Mac *)h->mac;
    int i;

    h->state = 1;
    m->ticks = (uint32_t)(h->clock_ms * 60 / 1000);

    /* Mouse: turn the host state into Mac events. */
    {
        int nh = h->mouse_x, nv = h->mouse_y;
        if (nv > MAC_SCREEN_H) nv = MAC_SCREEN_H;
        if (nh > MAC_SCREEN_W) nh = MAC_SCREEN_W;
        m->mouse_h = nh;
        m->mouse_v = nv;
        if (h->mouse_btn && !m->mouse_down) post_evt(m, 1, 0, nh, nv);
        if (!h->mouse_btn && m->mouse_down) post_evt(m, 2, 0, nh, nv);
        m->mouse_down = h->mouse_btn ? 1 : 0;
    }
    if (m->key_pending) {
        post_evt(m, m->key_down ? 3 : 4, (int32_t)(m->key_char << 8) | 0x0C, 0, 0);
        m->key_pending = 0;
    }

    for (i = 0; i < max_steps; i++) {
        if (h->state != 1) break;
        m68k_step(m);
        if (m->stopped) {
            if (getenv("MAC_TRACE")) {
                extern void m68k_dump_recent(void);
                fprintf(stderr, "mac: stopped pc=%06X sr=%04X\n", m->pc, m->sr);
                m68k_dump_recent();
            }
            h->state = 2;
            break;
        }
    }
    if (h->trace || getenv("HLEW_TRACE"))
        fprintf(stderr, "mac: step %d pc=%06X a5=%06X sp=%06X last=%s traps=%d\n",
                i, m->pc, m->a5, m->a[7], m->last_trap, m->trap_counts);
    mac_compose(h);
    return h->state;
}

void mac_compose(Hlew *h) {
    Mac *m = (Mac *)h->mac;
    int i;
    if (!m) return;
    if (m->nbar) draw_menu_bar(m);
    for (i = 0; i < MAC_SCREEN_W * MAC_SCREEN_H; i++) {
        h->fb[i] = m->bits[i] ? 0xFF000000u : 0xFFFFFFFFu;
        h->fb_idx[i] = 0xFF;
    }
    h->dirty = 1;
    h->clear_desktop = 0;
}
