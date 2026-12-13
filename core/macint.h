/* DeskHLE - Macintosh HLE machine, shared by mac.c and m68k.c.
 *
 * A Macintosh program is 68000 code in the resource fork of its file, so the
 * core needs two things Windows does not: a small 68k interpreter and a host
 * copy of the Mac Toolbox. The guest code runs unchanged; each A-line trap in
 * it calls a host routine here, the same way the Windows core answers a thunk.
 */
#ifndef MACINT_H
#define MACINT_H

#include "hlew.h"
#include <stdint.h>

#define MAC_MEM_SIZE 0x1000000         /* 16 MiB, the whole 24-bit space */
#define MAC_SCREEN_W 512
#define MAC_SCREEN_H 342

#define MAC_CODE_BASE 0x002000         /* segment 0 and the jump table */
#define MAC_A5_WORLD  0x020000
#define MAC_A5_SIZE   0x010000
#define MAC_STACK_TOP 0x048000
#define MAC_HEAP_BASE 0x070000
#define MAC_HEAP_END  0x700000

#define MAC_MAX_WIN 32
#define MAC_MAX_MENU 16
#define MAC_MAX_RES 512
#define MAC_MAX_HANDLE 1024

typedef struct {
    uint32_t addr;          /* guest address of the block */
    uint32_t size;
    uint32_t master;        /* address of the master pointer (handles only) */
    int used;
    int is_handle;
    int locked;
    int res;                /* resource index + 1, 0 = plain memory */
} MacBlock;

typedef struct {
    uint16_t id;
    char name[64];
    char type[5];
    uint32_t data;          /* offset in the resource fork */
    uint32_t size;
    uint8_t *loaded;        /* the bytes, kept apart from the guest copy */
} MacRes;

typedef struct {
    int used;
    uint32_t port;          /* WindowPtr the port belongs to, 0 = screen */
    int16_t left, top, right, bottom;   /* content rectangle, screen space */
    int16_t dleft, dtop, dright, dbottom;   /* frame including the title bar */
    int visible;
    int active;
    int goaway;
    int is_dialog;
    uint32_t refcon;
    char title[64];
    uint32_t res;           /* handle of the guest WindowRecord copy */
} MacWin;

typedef struct {
    int used;
    uint32_t handle;        /* address of the guest MenuInfo */
    int16_t id;
    char title[32];
    int nitems;
    char item[32][48];
    uint8_t mark[32];
    uint8_t enabled[32];
    int16_t cmd[32];
} MacMenu;

typedef struct {
    Hlew *h;                /* the machine this Mac belongs to */

    /* cpu */
    uint32_t d[8], a[8];
    uint32_t pc;
    uint16_t sr;
    int stopped;

    /* memory */
    uint8_t *mem;

    /* application */
    uint8_t *rsrc;          /* resource fork */
    size_t rsrc_size;
    MacRes res[MAC_MAX_RES];
    int nres;
    char name[64];
    uint32_t code[32];      /* first code byte of each CODE segment */
    int ncode;
    uint32_t a5;

    /* heap */
    MacBlock blk[MAC_MAX_HANDLE];
    int nblk;
    uint32_t heap_top;

    /* screen and drawing */
    uint8_t *bits;          /* 1 byte per pixel: 0 = background, 1 = ink */
    uint32_t fg, bg;
    int16_t pen_h, pen_v;
    int16_t font, size, face;
    int16_t txfont, txsize, txface;
    int16_t pn_size_h, pn_size_v;
    int pen_down;
    int16_t clip_left, clip_top, clip_right, clip_bottom;
    int32_t rand_seed;
    uint32_t ticks;

    /* windows and menus */
    MacWin win[MAC_MAX_WIN];
    MacMenu menu[MAC_MAX_MENU];
    int nmenu;
    uint32_t wmgr_port;
    uint32_t cur_port;
    uint32_t mbar[MAC_MAX_MENU];    /* MenuHandle of each bar title */
    int nbar;

    /* events */
    uint16_t evt_what[16];
    int32_t evt_msg[16];
    int16_t evt_where[16][2];
    int evt_head, evt_tail;
    int32_t mouse_h, mouse_v;
    int mouse_down;
    int mouse_was_down;
    int key_pending;
    uint8_t key_char;
    uint8_t key_code;
    int key_down;

    /* pending click for the menu tracking loop */
    int menu_tracking;
    uint32_t menu_track_handle;
    int menu_track_title;

    char last_trap[48];
    int trap_counts;
} Mac;

/* m68k.c */
void m68k_reset(Mac *m);
int m68k_step(Mac *m);
int mac_trap(Mac *m, uint16_t trap);     /* 0 = done, 1 = wait for input */

/* mac.c */
int mac_open(Hlew *h, const uint8_t *image, size_t size);
void mac_close(Hlew *h);
int mac_run(Hlew *h, int max_steps);
void mac_compose(Hlew *h);
void mac_key(Hlew *h, int vk, int down);
uint32_t mac_alloc(Mac *m, uint32_t size);
uint32_t mac_new_handle(Mac *m, uint32_t size);
uint8_t *mac_ptr(Mac *m, uint32_t addr);
void mac_log(Hlew *h, const char *fmt, ...);

#endif
