/* DeskHLE - NE (New Executable) loader.
 *
 * Loads a 16-bit Windows 3.x module into the emulated 1 MiB address space,
 * applies its fixups, and binds every imported API call site to a thunk in
 * SEL_THUNK. The guest then reaches the host by far-calling the thunk.
 */
#include "hlew_int.h"
#include <stdlib.h>

#define NE_MAXIMG (16u * 1024u * 1024u)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------- resources */

/* Names in the resource table are offsets from the start of the resource
 * table itself, not from the NE header. */
static void res_name(Hlew *h, size_t names, uint16_t nameoff, NeRes *r) {
    if (nameoff & 0x8000) {
        r->name_is_id = 1;
        r->name_id = (uint16_t)(nameoff & 0x7FFF);
        return;
    }
    {
        size_t p = names + nameoff;
        int ln;
        if (p >= h->image_size) return;
        ln = h->image[p];
        if (ln > 0 && ln < (int)sizeof(r->name) && p + 1 + (size_t)ln <= h->image_size) {
            memcpy(r->name, h->image + p + 1, (size_t)ln);
            r->name[ln] = 0;
        }
    }
}

/* The resource table starts with the alignment shift, then one block per
 * type: type, item count, four reserved bytes, then 12-byte entries. */
static void load_resources(Hlew *h) {
    uint16_t ne = h->ne_off;
    const uint8_t *image = h->image;
    size_t size = h->image_size;
    size_t p, names = 0;
    int shift;

    if ((size_t)ne + 0x26 > size) return;
    p = (size_t)ne + rd16(image + ne + 0x24);
    if (p + 2 > size) return;
    names = p;
    shift = rd16(image + p);
    p += 2;
    if (shift < 0 || shift > 16) shift = 4;
    for (;;) {
        uint16_t type, count;
        int i;
        if (p + 8 > size) break;
        type = rd16(image + p);
        count = rd16(image + p + 2);
        if (!type) break;
        p += 8;
        for (i = 0; i < count; i++) {
            NeRes *r;
            if (p + 12 > size || h->nres >= 64) return;
            r = &h->res[h->nres];
            memset(r, 0, sizeof(*r));
            r->type = (uint16_t)(type & 0x7FFF);
            r->off = (uint16_t)(rd16(image + p) << shift);
            r->len = (uint16_t)(rd16(image + p + 2) << shift);
            r->flags = rd16(image + p + 4);
            res_name(h, names, rd16(image + p + 6), r);
            h->nres++;
            p += 12;
        }
    }
}

/* A Win 3 build of an old module may number its resources and keep the names
 * in a small list: length, type, 0x8000|id, one byte, then the name. Attach
 * those names to the resources that have only an id, so that a lookup by name
 * finds them as it does in the older build. */
static void load_names(Hlew *h) {
    size_t i;
    for (i = 0; i + 2 <= h->image_size; i++) {
        const uint8_t *p = h->image + i;
        int len = rd16(p), type, id, n, k;
        if (len < 9 || len > 40 || i + (size_t)len > h->image_size) continue;
        type = rd16(p + 2) & 0x7FFF;
        if (type < 1 || type > 0x10) continue;
        id = rd16(p + 4);
        if (!(id & 0x8000) || p[6] != 0) continue;
        id &= 0x7FFF;
        n = len - 8;
        for (k = 0; k < n; k++) {
            int c = p[7 + k];
            if (c < 32 || c > 126) break;
        }
        if (k != n || p[7 + n] != 0) continue;
        for (k = 0; k < h->nres; k++) {
            NeRes *r = &h->res[k];
            int cn;
            if (r->type != (uint16_t)type || !r->name_is_id) continue;
            if (r->name_id != (uint16_t)id) continue;
            cn = n;
            if (cn >= (int)sizeof(r->name)) cn = (int)sizeof(r->name) - 1;
            memcpy(r->name, p + 7, (size_t)cn);
            r->name[cn] = 0;
            r->name_is_id = 0;
            break;
        }
    }
}

static int ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        int ca = (unsigned char)*a++, cb = (unsigned char)*b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

const uint8_t *ne_resource(Hlew *h, int type, int name_id, const char *name, int *len) {
    int i;
    if (!h || !h->image) return NULL;
    for (i = 0; i < h->nres; i++) {
        const NeRes *r = &h->res[i];
        if (r->type != type) continue;
        if (name) {
            if (r->name_is_id || !ci_equal(r->name, name)) continue;
        } else {
            if (!r->name_is_id || r->name_id != (uint16_t)name_id) continue;
        }
        if ((size_t)r->off + r->len > h->image_size) return NULL;
        if (len) *len = r->len;
        return h->image + r->off;
    }
    return NULL;
}

/* Guest byte pointer for a paragraph:offset pair. */
static uint8_t *gptr(Hlew *h, uint16_t seg, uint16_t off) {
    uint32_t a = (((uint32_t)seg << 4) + off) & 0xFFFFF;
    return &h->ram[a];
}

/* Copy of a GUEST word/byte, wrapping inside the 64 KiB segment like the CPU. */
static void gw16(Hlew *h, uint16_t seg, uint16_t off, uint16_t v) {
    *gptr(h, seg, off) = (uint8_t)(v & 0xFF);
    *gptr(h, seg, (uint16_t)(off + 1)) = (uint8_t)(v >> 8);
}

static char *copy_str(char *dst, size_t cap, const uint8_t *src, size_t len) {
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
    return dst;
}

/* Patch one chained fixup. The word at each site holds the offset of the next
 * site of the same target; 0xFFFF (or an offset outside the segment) ends it. */
static void patch_chain(Hlew *h, NeSeg *s, int type, uint16_t addr,
                        uint16_t tgt_off, uint16_t tgt_seg) {
    uint16_t cur = addr;
    int guard = 0;
    while (cur != 0xFFFF && guard++ < 4096) {
        uint16_t next = mem_r16(h, s->base, cur);
        if (type == 3) {
            gw16(h, s->base, cur, tgt_off);
            gw16(h, s->base, (uint16_t)(cur + 2), tgt_seg);
        } else if (type == 5) {
            gw16(h, s->base, cur, tgt_off);
        } else if (type == 2) {
            gw16(h, s->base, cur, tgt_seg);
        } else if (type == 0) {
            mem_w8(h, s->base, cur, (uint8_t)tgt_off);
        }
        if (next == 0 || next >= s->len) break;
        cur = next;
    }
}

int ne_load(Hlew *h, const uint8_t *image, size_t size) {
    size_t ne;
    uint16_t entry_ip, entry_cs, entry_sp, entry_ss;
    int segcount, modcount, sectorshift, segtab, modreftab, impnames, restab;
    int autodata, heap, stack;
    char modnames[32][16];
    struct { int segno; uint16_t off; } ent[512];
    int nentries = 0;
    int i;

    if (!h || !image || size < 0x40) return 0;
    if (image[0] != 'M' || image[1] != 'Z') return 0;
    ne = rd32(image + 0x3C);
    if (ne + 0x40 > size) return 0;
    if (image[ne] != 'N' || image[ne + 1] != 'E') return 0;

    free(h->image);
    memset(h, 0, sizeof(*h));
    h->ne_off = (uint16_t)ne;
    memset(h->m.seg, 0, sizeof(h->m.seg));

    segcount = rd16(image + ne + 0x1C);
    modcount = rd16(image + ne + 0x1E);
    segtab = rd16(image + ne + 0x22);
    impnames = rd16(image + ne + 0x2A);
    restab = rd16(image + ne + 0x26);
    modreftab = rd16(image + ne + 0x28);
    sectorshift = image[ne + 0x32];
    autodata = rd16(image + ne + 0x0E);
    heap = rd16(image + ne + 0x10);
    stack = rd16(image + ne + 0x12);
    entry_ip = rd16(image + ne + 0x14);
    entry_cs = rd16(image + ne + 0x16);
    entry_sp = rd16(image + ne + 0x18);
    entry_ss = rd16(image + ne + 0x1A);

    if (segcount <= 0 || segcount > 8) return 0;
    if (sectorshift < 0 || sectorshift > 16) return 0;

    h->m.ne_version = 1;
    h->m.nsegs = segcount;
    h->m.heap_size = heap;
    h->m.stack_size = stack;
    h->m.autodata_seg = autodata;

    /* ---- segments ---- */
    {
    uint16_t next_base = SEG_GUEST_BASE;
    for (i = 0; i < segcount; i++) {
        size_t se = (size_t)ne + segtab + (size_t)i * 8;
        uint16_t off, len, flags, minalloc;
        size_t fileoff;
        NeSeg *s = &h->m.seg[i];
        int alloclen;

        if (se + 8 > size) return 0;
        off = rd16(image + se);
        len = rd16(image + se + 2);
        flags = rd16(image + se + 4);
        minalloc = rd16(image + se + 6);

        fileoff = (size_t)((uint32_t)off << sectorshift);
        s->len = len ? len : 0xFFFFu;
        s->flags = flags;
        s->is_code = (flags & 1) ? 0 : 1;
        if (i + 1 == autodata) {
            /* DGROUP: data + local heap + stack live in one 64 KiB segment. */
            alloclen = (int)len + heap + stack + 0x100;
        } else if (s->is_code) {
            /* Code is read-only: its minimum allocation is not needed. */
            alloclen = (int)(len ? len : 0xFFFFu);
        } else {
            alloclen = (int)(len ? len : 0xFFFFu);
            if (minalloc > alloclen) alloclen = minalloc;
        }
        if (alloclen > 0xFFF0) alloclen = 0xFFF0;
        if (alloclen < 0x10) alloclen = 0x10;
        s->alloc = (uint16_t)alloclen;
        s->base = next_base;
        next_base = (uint16_t)(next_base + (alloclen + 15) / 16 + 1);

        if (s->is_code) {
            snprintf(s->name, sizeof(s->name), "CODE%d", i + 1);
        } else {
            snprintf(s->name, sizeof(s->name), "DATA%d", i + 1);
        }

        if (fileoff > size || fileoff + s->len > size) {
            /* Truncated image: load what is there, zero the rest. */
            if (fileoff > size) return 0;
            memcpy(gptr(h, s->base, 0), image + fileoff, size - fileoff);
        } else {
            memcpy(gptr(h, s->base, 0), image + fileoff, s->len);
        }
    }
    h->m.heap_start = next_base;
    if (h->trace) {
        fprintf(stderr, "segments: heap_start=%04x\n", h->m.heap_start);
        for (i = 0; i < segcount; i++)
            fprintf(stderr, "  seg %d %s base=%04x len=%04x alloc=%04x flags=%04x\n",
                    i + 1, h->m.seg[i].name, h->m.seg[i].base, h->m.seg[i].len,
                    h->m.seg[i].alloc, h->m.seg[i].flags);
    }
    }

    /* ---- module name ---- */
    if ((size_t)ne + restab < size) {
        const uint8_t *p = image + ne + restab;
        int ln = p[0];
        if (ln > 0 && ln < 16 && (size_t)(p - image) + 1 + ln <= size)
            copy_str(h->module_name, sizeof(h->module_name), p + 1, (size_t)ln);
    }
    if (!h->module_name[0]) snprintf(h->module_name, sizeof(h->module_name), "APP");
    copy_str(h->title, sizeof(h->title), (const uint8_t *)h->module_name,
             strlen(h->module_name));

    /* ---- module references (imported DLL names) ---- */
    for (i = 0; i < modcount && i < 32; i++) {
        size_t mo = (size_t)ne + modreftab + (size_t)i * 2;
        int nameoff;
        modnames[i][0] = 0;
        if (mo + 2 > size) continue;
        nameoff = rd16(image + mo);
        if ((size_t)ne + impnames + nameoff < size) {
            const uint8_t *p = image + ne + impnames + nameoff;
            int ln = p[0];
            if (ln > 0 && ln < 16 && (size_t)(p - image) + 1 + ln <= size)
                copy_str(modnames[i], sizeof(modnames[i]), p + 1, (size_t)ln);
        }
    }

    /* ---- entry table (needed for the loader's own function pointers) ---- */
    /* A bundle is [count][segment]; segment 0xFF marks movable entries, which
     * are 6 bytes: flags, INT 3Fh, segment number, offset. Fixed entries are
     * 3 bytes: flags, offset. A bundle with segment 0 holds unused entries:
     * they still take an ordinal, but they have no bytes. */
    {
        int etab = rd16(image + ne + 0x04);
        int elen = rd16(image + ne + 0x06);
        size_t p = (size_t)ne + etab, end = p + (size_t)elen;
        while (p < end && p < size) {
            int count = image[p++];
            int seg;
            if (count == 0) break;
            if (p >= size) break;
            seg = image[p++];
            if (seg == 0) {
                int k;
                for (k = 0; k < count; k++) {
                    if (nentries < (int)(sizeof(ent) / sizeof(ent[0]))) {
                        ent[nentries].segno = 0;
                        ent[nentries].off = 0;
                        nentries++;
                    }
                }
            } else if (seg == 0xFF) {
                int k;
                for (k = 0; k < count && p + 6 <= size; k++) {
                    int snum = image[p + 3];
                    uint16_t off = rd16(image + p + 4);
                    if (nentries < (int)(sizeof(ent) / sizeof(ent[0]))) {
                        ent[nentries].segno = snum;
                        ent[nentries].off = off;
                        nentries++;
                    }
                    p += 6;
                }
            } else {
                int k;
                for (k = 0; k < count && p + 3 <= size; k++) {
                    uint16_t off = rd16(image + p + 1);
                    if (nentries < (int)(sizeof(ent) / sizeof(ent[0]))) {
                        ent[nentries].segno = seg;
                        ent[nentries].off = off;
                        nentries++;
                    }
                    p += 3;
                }
            }
        }
    }

    /* ---- relocation tables ----
     *
     * A relocation record names one site per target. The other sites that
     * need the same value are chained through the patched words themselves:
     * the word at a site holds the offset of the next site of that target,
     * and 0xFFFF ends the chain. */
    h->m.nimports = 0;
    for (i = 0; i < segcount; i++) {
        NeSeg *s = &h->m.seg[i];
        size_t se = (size_t)ne + segtab + (size_t)i * 8;
        uint16_t off, len, flags;
        size_t taboff, p;
        int count, k;

        if (se + 8 > size) return 0;
        off = rd16(image + se);
        len = rd16(image + se + 2);
        flags = rd16(image + se + 4);
        if (!(flags & 0x100)) continue;

        taboff = (size_t)((uint32_t)off << sectorshift) + (len ? len : 0x10000u);
        if (taboff + 2 > size) return 0;
        count = rd16(image + taboff);
        p = taboff + 2;
        for (k = 0; k < count; k++) {
            int type, rflags;
            uint16_t addr, m1, m2;

            if (p + 8 > size) return 0;
            type = image[p];
            rflags = image[p + 1];
            addr = rd16(image + p + 2);
            m1 = rd16(image + p + 4);
            m2 = rd16(image + p + 6);
            p += 8;

            /* Target type 3 is an OS fixup: the floating-point emulator
             * patches its own code there. It is not an import, and its
             * additive sites hold a value, not a chain. */
            if ((rflags & 0x03) == 3) continue;

            if ((rflags & 0x03) == 0) {
                /* Internal reference: m1 is the target segment number, or
                 * 0xFF for a movable segment with m2 as the entry ordinal. */
                uint16_t tbase, toff;
                int sn;
                if (m1 == 0xFF) {
                    if (m2 < 1 || m2 > (uint16_t)nentries) continue;
                    sn = ent[m2 - 1].segno;
                    toff = ent[m2 - 1].off;
                } else {
                    sn = m1 & 0xFF;
                    toff = m2;
                }
                if (sn < 1 || sn > segcount) continue;
                tbase = h->m.seg[sn - 1].base;
                patch_chain(h, s, type, addr, toff, tbase);
                continue;
            }

            if (m1 >= 1 && m1 <= (uint16_t)modcount) {
                /* Imported DLL function: one thunk per target, every site of
                 * the chain is bound to it. */
                int idx = h->m.nimports;
                const char *modname = modnames[m1 - 1];
                char nm[40];
                int ordinal = (int)m2;

                if (idx >= 190) continue;
                if ((rflags & 0x03) == 2) {
                    size_t no = (size_t)ne + impnames + m2;
                    char full[64];
                    size_t l;
                    nm[0] = 0;
                    if (no < size) {
                        int ln = image[no];
                        if (ln > 0 && ln < 30 && no + 1 + ln <= size)
                            copy_str(nm, sizeof(nm), image + no + 1, (size_t)ln);
                    }
                    snprintf(full, sizeof(full), "%s.%s", modname, nm);
                    l = strlen(full);
                    if (l >= sizeof(h->m.import_name[idx])) l = sizeof(h->m.import_name[idx]) - 1;
                    memcpy(h->m.import_name[idx], full, l);
                    h->m.import_name[idx][l] = 0;
                    h->m.import_ord[idx] = -1;
                    h->m.import[idx] = win16_lookup_name(modname, nm);
                } else {
                    char full[48];
                    size_t l;
                    snprintf(full, sizeof(full), "%s.%d", modname, ordinal);
                    l = strlen(full);
                    if (l >= sizeof(h->m.import_name[idx])) l = sizeof(h->m.import_name[idx]) - 1;
                    memcpy(h->m.import_name[idx], full, l);
                    h->m.import_name[idx][l] = 0;
                    h->m.import_ord[idx] = ordinal;
                    h->m.import[idx] = win16_lookup(modname, ordinal);
                }
                h->m.import_mod[idx] = m1;
                h->m.nimports = idx + 1;

                patch_chain(h, s, type, addr, (uint16_t)idx, SEL_THUNK);
                continue;
            }
        }
    }

    /* ---- entry point and initial registers ---- */
    if (entry_cs < 1 || entry_cs > (uint16_t)segcount) return 0;
    h->m.entry_ip = entry_ip;
    h->m.entry_cs = h->m.seg[entry_cs - 1].base;

    h->cs = h->m.entry_cs;
    h->ip = entry_ip;
    if (entry_ss >= 1 && entry_ss <= (uint16_t)segcount) {
        NeSeg *ss = &h->m.seg[entry_ss - 1];
        h->ss = ss->base;
        /* Real Windows puts the stack at the top of the loadable segment. */
        h->sp = entry_ss == autodata ? (uint16_t)((ss->alloc - 2) & 0xFFFE)
                                     : (uint16_t)((entry_sp - 1) & 0xFFFE);
        if (h->sp < 0x200) h->sp = (uint16_t)((ss->alloc - 2) & 0xFFFE);
    } else {
        h->ss = h->m.seg[0].base;
        h->sp = 0xFFF0;
    }
    if (autodata >= 1 && autodata <= (uint16_t)segcount) {
        h->ds = h->m.seg[autodata - 1].base;
        h->es = h->ds;
    } else {
        h->ds = h->es = h->m.seg[0].base;
    }
    h->bp = 0;

    /* Keep the image: the resource table lives in the file, not in the
     * loaded segments, and LoadString/LoadMenu read it at run time. */
    h->image = (uint8_t *)malloc(size ? size : 1);
    if (h->image) {
        memcpy(h->image, image, size);
        h->image_size = size;
        load_resources(h);
        load_names(h);
    }
    return 1;
}

int ne_imports_count(Hlew *h) { return h ? h->m.nimports : 0; }
