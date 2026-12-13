/* DeskHLE internal machine model, shared by the core .c files. */
#ifndef HLEW_INT_H
#define HLEW_INT_H

#include "hlew.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#define RAM_SIZE 0x100000

/* Segment addresses (paragraphs) in the 1 MiB real-mode space. */
#define SEG_GUEST_BASE 0x0100   /* first NE segment */
#define SEL_THUNK      0x00F0   /* API thunk segment: CS==SEL_THUNK -> host call */
#define SEL_CALLBACK   0x00F1   /* return address magic for host->guest calls */

typedef struct {
    char name[16];
    uint16_t base;      /* paragraph */
    uint16_t len;       /* bytes of image */
    uint16_t alloc;     /* bytes allocated */
    uint16_t flags;
    int is_code;
} NeSeg;

typedef struct {
    int16_t left, top, right, bottom;
} RECT16;

/* One entry of the NE resource table. */
typedef struct {
    uint16_t type;      /* RT_* value, the 0x8000 flag is removed */
    uint32_t off;       /* file offset of the data; Solitaire II passes 64 KiB */
    uint32_t len;
    uint16_t flags;
    int name_is_id;
    uint16_t name_id;
    char name[24];
} NeRes;

/* A menu resource. Items form a tree: the children of the root node are the
 * bar titles, and a child list under an item is its submenu. */
typedef struct {
    uint16_t id;
    uint16_t flags;     /* MF_* flags of the item */
    char text[48];
    int first;          /* first child item, -1 = none */
    int next;           /* next item at the same level, -1 = none */
    int x, w;           /* bar geometry, screen space */
} MenuItem;

typedef struct {
    int used;
    int root;           /* node whose children are the bar titles */
    int nnodes;
    MenuItem node[128];
} Menu;

typedef struct {
    uint16_t hwnd;
    uint16_t parent;
    int16_t x, y, cx, cy;
    RECT16 client;              /* screen-space client rect */
    uint32_t style;
    uint16_t menu;              /* HMENU, 0 when the window has no menu bar */
    Menu *menu_data;
    uint16_t wndproc_seg, wndproc_off;
    int visible;
    int dirty;
    int is_dialog;
    uint32_t bg;                /* class background colour */
    int needs_bg;               /* client must be erased before painting */
    int16_t word[16];           /* window words, Get/SetWindowWord */
    char title[128];
} Hwnd;

typedef struct {
    uint16_t id;
    uint16_t parent;
    int16_t x, y, cx, cy;
    char text[128];
    int cls;        /* 1=static 2=button 3=edit 4=listbox */
    int visible;
} Control;

typedef struct {
    uint16_t hdc;
    int used;
    int active;
    uint16_t hwnd;
    int ox, oy;                 /* client origin in screen pixels */
    RECT16 clip;                /* screen space clip */
    uint32_t text_color, bk_color;
    int bk_mode;
    uint16_t pen, brush, font;
    uint16_t pal;       /* palette selected into this DC, 0 = none */
    uint32_t pen_color;
    uint32_t brush_color;
    int pat;            /* pattern bitmap index, 0 = solid */
    int bmp;            /* selected bitmap index+1, 0 = the screen */
    int font_height;    /* pixel height of the selected font, 16 = the built-in */
    int font_bold;
    int cur_x, cur_y;
} Dc;

typedef struct {
    uint16_t hwnd;
    uint16_t message;
    uint16_t wparam;
    int32_t lparam;
    uint32_t time;
} Msg;

typedef struct {
    const char *name;
    int nargs;                  /* bytes of stack arguments */
    int (*fn)(Hlew *h, uint16_t *args);
} WinApi;

typedef struct {
    int w, h, bpp, stride, topdown;
    uint8_t *bits;
    uint32_t fg, bg;
    uint32_t pal[256];          /* colour table of a 4 or 8 bit bitmap */
} GdiBmp;

/* NE module. */
typedef struct {
    int nsegs;
    NeSeg seg[8];
    int nimports;
    const WinApi *import[192];
    int import_ord[192];
    int import_mod[192];
    char import_name[192][40];
    uint16_t entry_ip, entry_cs;
    uint16_t heap_start;        /* first free paragraph above the segments */
    int ne_version;
    int heap_size, stack_size;
    int autodata_seg;
} NeModule;

#define HLEW_CLASS_WORDS 8
#define HLEW_TIMERS 8
/* A program can hold several DCs at once: Brickbuster keeps nine. */
#define HLEW_DCS 32

typedef struct {
    int used;
    uint16_t hwnd;
    int id;
    int elapse;
    uint32_t next;
} Timer;

/* One open host file. The handle the guest sees is the index + 5, so it
 * matches the DOS handle range (0-4 are the standard devices). */
typedef struct {
    int used;
    FILE *fp;
} HostFile;

/* One block of the guest global heap. The block is a run of paragraphs in
 * RAM; GlobalLock returns a far pointer to it. */
typedef struct {
    uint16_t para;
    uint32_t size;
    int used;
} GlobalBlock;

struct Hlew {
    /* A Macintosh program keeps its whole machine here; NULL for Windows. */
    void *mac;

    uint8_t ram[RAM_SIZE];
    /* cpu state */
    uint16_t ax, bx, cx, dx, si, di, bp, sp, ip, cs, ds, es, ss;
    uint8_t cf, pf, af, zf, sf, tf, if_, df, of;
    int seg_ovr;

    NeModule m;

    /* scheduler */
    int state;                  /* 0 idle, 1 runnable, 2 ended */
    long steps;
    uint16_t pending_thunk;
    int trace;
    uint32_t clock_ms;

    /* screen */
    int screen_w, screen_h;
    uint32_t fb[HLEW_SCREEN_W * HLEW_SCREEN_H];
    uint8_t fb_idx[HLEW_SCREEN_W * HLEW_SCREEN_H];   /* 0xFF = direct colour */
    int dirty;
    int clear_desktop;          /* desktop must be repainted under the windows */

    /* window system */
    Hwnd win[128];
    int nwin;
    uint16_t next_hwnd;
    Control ctl[64];
    int nctl;
    Dc dc[HLEW_DCS];
    uint16_t next_hdc;
    Msg queue[64];
    int qhead, qtail;
    char title[128];
    char module_name[16];

    /* input */
    int mouse_x, mouse_y, mouse_btn, mouse_btn_prev;
    uint16_t hwnd_active, hwnd_capture;

    /* GDI objects */
    uint32_t brush_color[16];
    uint32_t pen_color[16];
    int brush_used[16];
    int brush_pat[16];          /* 0 = solid, else bitmap index+1 */
    GdiBmp bmp[64];

    /* timers: a program may run several at once (Tetris uses two) */
    Timer timer[HLEW_TIMERS];

    /* host files: the program's data files live next to its EXE */
    char file_root[512];
    HostFile files[16];

    /* global heap: the block table and the first free paragraph belong to
     * this machine, so two machines never share a heap */
    GlobalBlock gheap[128];
    uint16_t gnext;

    /* x87 stack: the game uses floating point for its physics */
    double fpu_st[8];
    int fpu_top;
    uint16_t fpu_ctrl, fpu_status;

    /* class words (GetClassWord/SetClassWord), keyed by offset + 1 */
    int16_t class_word_off[HLEW_CLASS_WORDS];
    int16_t class_word_val[HLEW_CLASS_WORDS];

    /* message box / dialog */
    int mbox_active;
    int mbox_x, mbox_y, mbox_w, mbox_h;
    char mbox_text[400];
    char mbox_cap[64];
    int dlg_active;
    uint16_t dlg_hwnd;
    uint16_t dlg_proc_seg, dlg_proc_off;
    int16_t dlg_result;
    int dlg_done;

    /* module image and its resource table, kept for LoadString/LoadMenu */
    uint8_t *image;
    size_t image_size;
    uint16_t ne_off;
    NeRes res[256];             /* Solitaire II holds more than 64 resources */
    int nres;

    /* menus */
    Menu menus[4];
    uint16_t menu_hwnd;         /* window whose menu popup is open */
    int menu_top;               /* open bar title index, -1 = none */
    int menu_depth;             /* number of open popups */
    int menu_open[4];           /* node of each open popup's parent item */
    int menu_hover;             /* highlighted row in the open popup */
    int menu_swallow_up;        /* a menu press owns the next release */
    int mbox_armed;             /* the box opened under a pressed button */

    char logbuf[4096];
    int loglen;
};

/* memory */
uint8_t mem_r8(Hlew *h, uint16_t seg, uint16_t off);
void mem_w8(Hlew *h, uint16_t seg, uint16_t off, uint8_t v);
uint16_t mem_r16(Hlew *h, uint16_t seg, uint16_t off);
void mem_w16(Hlew *h, uint16_t seg, uint16_t off, uint16_t v);
uint32_t mem_r32(Hlew *h, uint16_t seg, uint16_t off);
void mem_w32(Hlew *h, uint16_t seg, uint16_t off, uint32_t v);
uint8_t *mem_ptr(Hlew *h, uint16_t seg, uint16_t off);
void mem_copyin(Hlew *h, uint16_t seg, uint16_t off, const void *src, int n);
void mem_copyout(Hlew *h, uint16_t seg, uint16_t off, void *dst, int n);
char *mem_cstr(Hlew *h, uint16_t seg, uint16_t off, char *buf, int buflen);

/* cpu */
int cpu_step(Hlew *h);
void cpu_push(Hlew *h, uint16_t v);
uint16_t cpu_pop(Hlew *h);
int32_t call_guest(Hlew *h, uint16_t seg, uint16_t off, int nargs, const int16_t *args);

/* thunks */
int api_dispatch(Hlew *h);

/* NE loader */
int ne_load(Hlew *h, const uint8_t *image, size_t size);
const uint8_t *ne_resource(Hlew *h, int type, int name_id, const char *name, int *len);

/* GDI (gdi.c) */
void gdi_fill(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color);
void gdi_rect(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color, int thickness);
void gdi_text(Hlew *h, Dc *dc, int x, int y, const char *s, uint32_t color, int bold);
int gdi_text_width(const char *s, int bold);
int gdi_text_dc_width(Dc *dc, const char *s);
int gdi_font_scale(const Dc *dc);
void gdi_line(Hlew *h, Dc *dc, int x0, int y0, int x1, int y1, uint32_t color);
void gdi_bitblt(Hlew *h, Dc *dc, int dx, int dy, int w, int hgt, const uint8_t *bits, int stride);
void gdi_bmp_draw(Hlew *h, Dc *dc, const GdiBmp *bmp, int x, int y, int w, int hgt);
void gdi_bmp_fill(GdiBmp *bmp, uint32_t color);
uint32_t gdi_dc_px(Hlew *h, Dc *dc, int x, int y);
void gdi_dc_put(Hlew *h, Dc *dc, int x, int y, uint32_t color);
uint32_t pal_index_rgb(Hlew *h, int index);
extern const unsigned char hlew_font8x16[96 * 16];
extern const unsigned char hlew_font8x16_bold[96 * 16];

/* window manager (ui.c) */
void ui_init(Hlew *h);
void ui_compose(Hlew *h);
void ui_invalidate(Hlew *h, uint16_t hwnd);
void ui_post(Hlew *h, uint16_t hwnd, uint16_t msg, uint16_t wp, int32_t lp);
int ui_next_msg(Hlew *h, Msg *m);
int ui_peek_msg(Hlew *h, uint16_t hwnd, uint16_t min, uint16_t max, Msg *m, int *index);
void ui_remove_msg(Hlew *h, int index);
Hwnd *ui_find(Hlew *h, uint16_t hwnd);
Hwnd *ui_window_at(Hlew *h, int x, int y, int *cx, int *cy);
void ui_move_window(Hlew *h, Hwnd *w, int x, int y, int cx, int cy);
uint16_t ui_create_window(Hlew *h, uint16_t parent, const char *cls, const char *title,
                          int x, int y, int cx, int cy, uint32_t style, uint16_t menu);
uint16_t ui_get_dc(Hlew *h, uint16_t hwnd);
uint16_t ui_create_mem_dc(Hlew *h);
void ui_release_dc(Hlew *h, uint16_t hdc);
Dc *ui_dc(Hlew *h, uint16_t hdc);
void ui_set_wndproc(Hlew *h, uint16_t hwnd, uint16_t seg, uint16_t off);
int ui_register_class(Hlew *h, const char *name, uint16_t seg, uint16_t off, uint32_t bg,
                      const char *menu_name, int menu_id);
int ui_find_class(Hlew *h, const char *name, uint16_t *seg, uint16_t *off);
uint32_t ui_class_bg(Hlew *h, const char *name);
void ui_add_control(Hlew *h, uint16_t parent, int cls, int x, int y, int cx, int cy,
                    uint16_t id, const char *text);
void draw_controls(Hlew *h, Hwnd *w);
int ui_dialog_run(Hlew *h, uint16_t inst, uint16_t tseg, uint16_t toff,
                  uint16_t parent, uint16_t pseg, uint16_t poff);
void ui_show_message(Hlew *h, const char *text, const char *caption);
void ui_close_message(Hlew *h);

/* menus (ui.c) */
uint16_t ui_load_menu(Hlew *h, int name_id, const char *name);
uint16_t ui_class_menu(Hlew *h, const char *cls);
Menu *ui_menu(Hlew *h, uint16_t handle);
void ui_set_window_menu(Hlew *h, Hwnd *w, uint16_t handle);
int ui_menu_click(Hlew *h, int x, int y, int buttons);
void ui_menu_close(Hlew *h);
uint16_t ui_menu_check_item(Hlew *h, Menu *m, uint16_t id, uint16_t flags);
uint16_t ui_menu_enable_item(Hlew *h, Menu *m, uint16_t id, uint16_t flags);
void ui_repaint_all(Hlew *h);

/* host file I/O (fileio.c) */
void hlew_set_file_root(Hlew *h, const char *dir);
int fileio_open(Hlew *h, const char *path, int mode);
int fileio_close(Hlew *h, int fd);
int fileio_read(Hlew *h, int fd, void *buf, int n);
int fileio_write(Hlew *h, int fd, const void *buf, int n);
long fileio_seek(Hlew *h, int fd, long off, int whence);
long fileio_size(Hlew *h, int fd);
int fileio_delete(Hlew *h, const char *path);

/* API registry */
const WinApi *win16_lookup(const char *module, int ordinal);
const WinApi *win16_lookup_name(const char *module, const char *name);
const char *win16_name_for(const char *module, int ordinal);
void user_timers(Hlew *h);
void win16_log(Hlew *h, const char *fmt, ...);

#endif
