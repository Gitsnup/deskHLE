/* DeskHLE host runner: runs a 16-bit Windows EXE with the core and writes
 * frames as PNG. Used to check the emulator on a desktop.
 *
 * usage: hostrun <exe> <out.png> [script]
 *   script: comma separated steps, e.g. "run=40,click=320,300,run=20"
 */
#include "hlew_int.h"
#include <stdlib.h>

static uint32_t crc_table[256];
static void crc_init(void) {
    uint32_t c;
    int n, k;
    for (n = 0; n < 256; n++) {
        c = (uint32_t)n;
        for (k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
static uint32_t crc32_of(const uint8_t *buf, size_t len, uint32_t c) {
    size_t n;
    c = c ^ 0xFFFFFFFFu;
    for (n = 0; n < len; n++) c = crc_table[(c ^ buf[n]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static int write_chunk(FILE *f, const char *type, const uint8_t *data, size_t len) {
    uint8_t hdr[8];
    uint8_t crcbuf[4];
    uint32_t crc;
    size_t i;
    put32(hdr, (uint32_t)len);
    memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
    crc = crc32_of(hdr + 4, 4, 0);
    {
        /* crc covers type and data */
        crc = 0xFFFFFFFFu;
        for (i = 0; i < 4; i++) crc = crc_table[(crc ^ type[i]) & 0xFF] ^ (crc >> 8);
        for (i = 0; i < len; i++) crc = crc_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
        crc ^= 0xFFFFFFFFu;
    }
    put32(crcbuf, crc);
    fwrite(crcbuf, 1, 4, f);
    return 1;
}

int save_png(const char *path, const uint32_t *fb, int w, int h) {
    FILE *f = fopen(path, "wb");
    uint8_t ihdr[13];
    uint8_t *raw, *z;
    size_t rawlen = (size_t)(w * 4 + 1) * (size_t)h;
    size_t zlen, pos = 0, off = 0;
    uint32_t a = 1, b = 0;
    int y, x;

    if (!f) return 0;
    crc_init();
    raw = (uint8_t *)malloc(rawlen);
    if (!raw) { fclose(f); return 0; }
    for (y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (w * 4 + 1);
        row[0] = 0;
        for (x = 0; x < w; x++) {
            uint32_t p = fb[y * w + x];
            row[1 + x * 4 + 0] = (uint8_t)(p >> 16);
            row[1 + x * 4 + 1] = (uint8_t)(p >> 8);
            row[1 + x * 4 + 2] = (uint8_t)p;
            row[1 + x * 4 + 3] = 0xFF;
        }
    }
    /* zlib stream with stored deflate blocks */
    zlen = rawlen + rawlen / 65535 * 5 + 64;
    z = (uint8_t *)malloc(zlen);
    if (!z) { free(raw); fclose(f); return 0; }
    z[pos++] = 0x78; z[pos++] = 0x01;
    while (off < rawlen) {
        size_t n = rawlen - off;
        int final;
        if (n > 65535) n = 65535;
        final = (off + n >= rawlen);
        z[pos++] = (uint8_t)(final ? 1 : 0);
        z[pos++] = (uint8_t)(n & 0xFF);
        z[pos++] = (uint8_t)(n >> 8);
        z[pos++] = (uint8_t)(~n & 0xFF);
        z[pos++] = (uint8_t)((~n >> 8) & 0xFF);
        memcpy(z + pos, raw + off, n);
        pos += n;
        off += n;
    }
    for (x = 0; x < (int)rawlen; x++) {
        a = (a + raw[x]) % 65521;
        b = (b + a) % 65521;
    }
    z[pos++] = (uint8_t)(b >> 8); z[pos++] = (uint8_t)b;
    z[pos++] = (uint8_t)(a >> 8); z[pos++] = (uint8_t)a;

    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    put32(ihdr, (uint32_t)w); put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    write_chunk(f, "IHDR", ihdr, 13);
    write_chunk(f, "IDAT", z, pos);
    write_chunk(f, "IEND", NULL, 0);
    free(z);
    free(raw);
    fclose(f);
    return 1;
}

int main(int argc, char **argv) {
    FILE *f;
    uint8_t *img;
    long size;
    Hlew *h;
    const char *script = argc > 3 ? argv[3] : "run=60";
    char buf[256];
    int frame = 0;

    if (argc < 3) {
        fprintf(stderr, "usage: %s exe out.png [script]\n", argv[0]);
        return 1;
    }
    f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    img = (uint8_t *)malloc((size_t)size);
    if (fread(img, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "read\n"); return 1; }
    fclose(f);

    h = hlew_open(img, (size_t)size);
    if (!h) { fprintf(stderr, "load failed\n"); return 1; }
    {
        char root[512];
        char *slash;
        snprintf(root, sizeof(root), "%s", argv[1]);
        slash = strrchr(root, '/');
        if (slash) *slash = 0;
        else snprintf(root, sizeof(root), ".");
        hlew_set_file_root(h, root);
    }
    printf("DS=%04x data@0x10=%04x 0x14=%04x cs=%04x sp=%04x si=%04x di=%04x\n",
           h->ds, mem_r16(h, h->ds, 0x10), mem_r16(h, h->ds, 0x14), h->cs, h->sp, h->si, h->di);
    { int i; printf("data:"); for (i = 0; i < 40; i++) printf(" %02x", mem_r8(h, h->ds, (uint16_t)i)); printf("\n"); }
    printf("loaded: module=%s title='%s' state=%d cs:ip=%04x:%04x\n",
           h->module_name, h->title, h->state, h->cs, h->ip);

    {
        char *p = (char *)script;
        while (*p) {
            if (strncmp(p, "run=", 4) == 0) {
                int n = atoi(p + 4);
                int k;
                /* One hlew_run call is one frame. An idle program that waits on
                 * a timer is woken by the next frame, so keep going until the
                 * program ends or the frames run out. */
                for (k = 0; k < n; k++) {
                    int r = hlew_run(h, 2000000);
                    if (r == 2) { printf("program ended after %ld steps\n", h->steps); break; }
                }
            } else if (strncmp(p, "steps=", 6) == 0) {
                int n = atoi(p + 6);
                printf("run %d steps -> %d\n", n, hlew_run(h, n));
            } else if (strncmp(p, "click=", 6) == 0) {
                int x, y;
                if (sscanf(p + 6, "%d,%d", &x, &y) == 2) {
                    printf("click %d,%d\n", x, y);
                    hlew_mouse(h, x, y, 1);
                    hlew_run(h, 2000000);
                    hlew_mouse(h, x, y, 0);
                    hlew_run(h, 2000000);
                }
                while (*p && *p != ',') p++;
            } else if (strncmp(p, "rclick=", 7) == 0) {
                int x, y;
                if (sscanf(p + 7, "%d,%d", &x, &y) == 2) {
                    printf("rclick %d,%d\n", x, y);
                    hlew_mouse(h, x, y, 2);
                    hlew_run(h, 2000000);
                    hlew_mouse(h, x, y, 0);
                    hlew_run(h, 2000000);
                }
                while (*p && *p != ',') p++;
            } else if (strncmp(p, "save=", 5) == 0) {
                char path[256];
                int i = 0;
                p += 5;
                while (*p && *p != ',' && i < 255) path[i++] = *p++;
                path[i] = 0;
                ui_compose(h);
                save_png(path, h->fb, h->screen_w, h->screen_h);
                printf("saved %s\n", path);
                while (*p && *p != ',') p++;
            } else if (strncmp(p, "key=", 4) == 0) {
                int vk = (int)strtol(p + 4, NULL, 0);
                if (vk > 0) {
                    printf("key %d\n", vk);
                    hlew_key(h, vk, 1);
                    hlew_run(h, 2000000);
                    hlew_key(h, vk, 0);
                    hlew_run(h, 2000000);
                }
                while (*p && *p != ',') p++;
            } else if (strncmp(p, "menus", 5) == 0) {
                int mi;
                for (mi = 0; mi < (int)(sizeof(h->menus) / sizeof(h->menus[0])); mi++) {
                    Menu *m = &h->menus[mi];
                    int c;
                    if (!m->used) continue;
                    printf("menu %d:\n", mi);
                    for (c = m->node[m->root].first; c >= 0; c = m->node[c].next) {
                        int s;
                        printf("  [%d] '%s'\n", c, m->node[c].text);
                        for (s = m->node[c].first; s >= 0; s = m->node[s].next) {
                            printf("    id=%u flags=%04x '%s'%s\n", m->node[s].id,
                                   m->node[s].flags, m->node[s].text,
                                   m->node[s].first >= 0 ? " (submenu)" : "");
                        }
                    }
                }
                while (*p && *p != ',') p++;
            } else if (strncmp(p, "move=", 5) == 0) {
                int x, y;
                if (sscanf(p + 5, "%d,%d", &x, &y) == 2) {
                    hlew_mouse(h, x, y, 0);
                    hlew_run(h, 500000);
                }
                while (*p && *p != ',') p++;
            }
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
            frame++;
        }
    }

    snprintf(buf, sizeof(buf), "%s", argv[2]);
    ui_compose(h);
    if (!save_png(buf, h->fb, h->screen_w, h->screen_h)) {
        fprintf(stderr, "png write failed\n");
        return 1;
    }
    printf("state=%d steps=%ld windows=%d title='%s'\n", h->state, h->steps, h->nwin, h->title);
    if (h->loglen) printf("--- log ---\n%s\n", h->logbuf);
    hlew_close(h);
    free(img);
    return 0;
}
/* debug dump helper (temporary) */
