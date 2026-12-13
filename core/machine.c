/* DeskHLE - machine: public API, run loop, guest callbacks, API thunks. */
#include "hlew_int.h"
#include "macint.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define MAX_ARGS 24

void win16_log(Hlew *h, const char *fmt, ...) {
    va_list ap;
    char tmp[256];
    int n;
    if (!h) return;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (h->loglen > 0 && h->loglen < (int)sizeof(h->logbuf) - 1) {
        h->logbuf[h->loglen++] = '\n';
    }
    if (h->loglen + n >= (int)sizeof(h->logbuf)) {
        /* keep the last lines only */
        memmove(h->logbuf, h->logbuf + h->loglen / 2, (size_t)(h->loglen - h->loglen / 2));
        h->loglen -= h->loglen / 2;
    }
    memcpy(h->logbuf + h->loglen, tmp, (size_t)n);
    h->loglen += n;
    h->logbuf[h->loglen] = 0;
}

/* ------------------------------------------------------- host -> guest call
 *
 * Pushes the arguments (PASCAL order: first argument deepest) and a return
 * address in SEL_CALLBACK. cpu_step() stops when it reaches that address.
 */
int32_t call_guest(Hlew *h, uint16_t seg, uint16_t off, int nargs, const int16_t *args) {
    uint16_t save_cs = h->cs, save_ip = h->ip, save_sp = h->sp;
    int i;
    uint16_t ret_seg;

    if (!seg) return 0;

    /* PASCAL order used by the Windows 3.x compilers: the first argument is
     * pushed first and so sits at the highest address of the argument block;
     * the return address is pushed last, right above the arguments. */
    for (i = 0; i < nargs / 2; i++) cpu_push(h, (uint16_t)args[i]);
    cpu_push(h, SEL_CALLBACK);
    cpu_push(h, 0xFFF0);

    h->cs = seg;
    h->ip = off;

    for (i = 0; i < 4000000; i++) {
        int r = cpu_step(h);
        if (r == 2) break;
        if (h->state == 2) break;
        if (h->state == 0) break;   /* the guest waits: do not spin on it */
        if (h->cs == SEL_CALLBACK) break;
    }
    ret_seg = h->cs;
    (void)ret_seg;
    {
        int32_t rc = (int32_t)(int16_t)h->ax;
        h->cs = save_cs;
        h->ip = save_ip;
        h->sp = save_sp;
        return rc;
    }
}

/* ------------------------------------------------------------ API dispatch
 *
 * The guest reaches the host by far-calling SEL_THUNK:index where index is the
 * import slot. On entry the stack holds [ret_ip][ret_cs][args...].
 */
int api_dispatch(Hlew *h) {
    int idx = h->ip;
    const WinApi *api;
    int nargs, nwords, i;
    uint16_t args[MAX_ARGS];
    uint16_t ret_ip, ret_cs;
    int handled = 0;

    if (idx < 0 || idx >= h->m.nimports || idx >= 192 || !h->m.import[idx]) {
        win16_log(h, "unbound thunk %d (%s)", idx, idx < 192 ? h->m.import_name[idx] : "?");
        /* Unknown: pop the frame and return 0 so the guest can continue. */
        ret_ip = mem_r16(h, h->ss, h->sp);
        ret_cs = mem_r16(h, h->ss, (uint16_t)(h->sp + 2));
        h->sp = (uint16_t)(h->sp + 4);
        h->ip = ret_ip;
        h->cs = ret_cs;
        h->ax = 0;
        return 1;
    }
    api = h->m.import[idx];
    nargs = api->nargs;
    if (nargs < 0) {
        /* A C convention function with a variable argument list. The caller
         * pops the arguments, so only the return address is removed. Every
         * word of the frame goes to the handler, which starts at args[0]. */
        ret_ip = mem_r16(h, h->ss, h->sp);
        ret_cs = mem_r16(h, h->ss, (uint16_t)(h->sp + 2));
        for (i = 0; i < MAX_ARGS; i++)
            args[i] = mem_r16(h, h->ss, (uint16_t)(h->sp + 4 + 2 * i));
        handled = api->fn(h, args);
        if (!handled) {
            h->cs = SEL_THUNK;
            h->ip = (uint16_t)idx;
            h->state = 0;
            h->pending_thunk = (uint16_t)idx;
            return 0;
        }
        h->sp = (uint16_t)(h->sp + 4);
        h->ip = ret_ip;
        h->cs = ret_cs;
        return 1;
    }
    nwords = nargs / 2;
    if (nwords > MAX_ARGS) nwords = MAX_ARGS;

    ret_ip = mem_r16(h, h->ss, h->sp);
    ret_cs = mem_r16(h, h->ss, (uint16_t)(h->sp + 2));
    if (h->trace)
        fprintf(stderr, "CALL %s (%s.%d) from %04x:%04x\n", api->name,
                h->m.import_name[idx], h->m.import_ord[idx], ret_cs, ret_ip);

    /* Normalise to declaration order: the first declared argument is the
     * deepest on the stack for the PASCAL convention. */
    for (i = 0; i < nwords; i++) {
        args[i] = mem_r16(h, h->ss, (uint16_t)(h->sp + 4 + 2 * (nwords - 1 - i)));
    }

    /* Registers BX, CX, DX, SI, DI, DS, ES and BP are preserved across a
     * Windows API call; the handler sets AX (and DX for 32-bit results). */
    handled = api->fn(h, args);

    if (!handled) {
        /* The call blocks (message wait). Leave CS:IP at the thunk and the
         * stack untouched so the call is retried when input arrives. */
        h->cs = SEL_THUNK;
        h->ip = (uint16_t)idx;
        h->state = 0;
        h->pending_thunk = (uint16_t)idx;
        return 0;
    }

    h->sp = (uint16_t)(h->sp + 4 + nargs);
    h->ip = ret_ip;
    h->cs = ret_cs;
    if (h->trace)
        fprintf(stderr, "  -> return to %04x:%04x sp=%04x\n", h->cs, h->ip, h->sp);
    return 1;
}

/* ------------------------------------------------------------------ public */

Hlew *hlew_open(const uint8_t *image, size_t size) {
    Hlew *h;
    if (!image || size < 0x40) return NULL;
    h = (Hlew *)calloc(1, sizeof(Hlew));
    if (!h) return NULL;

    /* A Mac file starts with a zero byte (MacBinary) or the AppleSingle
     * magic. Try that first; anything else goes to the NE loader. */
    if (image[0] == 0 && mac_open(h, image, size)) {
        h->state = 1;
        h->trace = getenv("HLEW_TRACE") ? 1 : 0;
        return h;
    }

    if (!ne_load(h, image, size)) {
        free(h);
        return NULL;
    }
    /* Windows 3.x startup registers: DI = hInstance, SI = hPrevInstance,
     * ES:BX = lpCmdLine, DX = nCmdShow. The C runtime of the program copies
     * them into its globals and calls WinMain with them. */
    h->di = h->m.seg[0].base;
    h->si = 0;
    h->es = h->ds;
    h->bx = h->m.seg[h->m.autodata_seg - 1].len;
    if (h->m.autodata_seg >= 1 && h->m.autodata_seg <= h->m.nsegs)
        mem_w8(h, h->m.seg[h->m.autodata_seg - 1].base, h->bx, 0);
    h->dx = 1;
    if (getenv("HLEW_TRACE"))
        fprintf(stderr, "startup: cs:ip=%04x:%04x ds=%04x di=%04x si=%04x es=%04x bx=%04x dx=%d\n",
                h->cs, h->ip, h->ds, h->di, h->si, h->es, h->bx, (int)h->dx);

    h->seg_ovr = -1;
    h->fpu_ctrl = 0x037F;
    h->fpu_top = 0;
    h->screen_w = HLEW_DESKTOP_W;
    h->screen_h = HLEW_DESKTOP_H;
    h->state = 1;
    h->qhead = h->qtail = 0;
    h->next_hwnd = 0x1000;
    h->next_hdc = 0x2000;
    h->clock_ms = 0;
    h->trace = getenv("HLEW_TRACE") ? 1 : 0;
    ui_init(h);
    return h;
}

void hlew_close(Hlew *h) {
    int i;
    if (!h) return;
    if (h->mac) mac_close(h);
    for (i = 0; i < 16; i++) {
        if (h->files[i].used) {
            fclose(h->files[i].fp);
            h->files[i].used = 0;
            h->files[i].fp = NULL;
        }
    }
    free(h);
}

int hlew_run(Hlew *h, int max_steps) {
    int i;
    if (!h) return 2;
    if (h->state == 2) return 2;
    if (h->mac) {
        mac_run(h, max_steps);
        return h->state;
    }

    /* One call is one 16 ms frame. A program that waits in GetMessage is still
     * woken by its timers, which is how a game advances without input. */
    h->clock_ms += 16;
    user_timers(h);
    if (h->state == 0) return 0;

    for (i = 0; i < max_steps; i++) {
        if (h->state != 1) break;
        if (!cpu_step(h)) {
            h->steps++;
        }
        if (h->state != 1) break;
    }
    if (h->state == 2) return 2;
    if (h->state == 0) return 0;
    return 1;
}

const uint32_t *hlew_screen(Hlew *h) { return h ? h->fb : NULL; }
int hlew_screen_w(Hlew *h) { return h ? h->screen_w : 0; }
int hlew_screen_h(Hlew *h) { return h ? h->screen_h : 0; }
const char *hlew_log(Hlew *h) { return h ? h->logbuf : ""; }
const char *hlew_title(Hlew *h) { return h ? h->title : ""; }

int hlew_take_dirty(Hlew *h) {
    int d;
    if (!h) return 0;
    d = h->dirty;
    h->dirty = 0;
    return d;
}
