/* DeskHLE - host file I/O for the guest program.
 *
 * The guest uses DOS and KERNEL file calls with plain names such as
 * "brikpart.bmp". The files sit next to the EXE, so a relative name is
 * resolved against h->file_root. Windows file names are not case sensitive,
 * but the host file system may be, so a missing name is looked up again with
 * a case-insensitive directory scan.
 */
#include "hlew_int.h"
#include <ctype.h>
#include <stdlib.h>
#ifdef _WIN32
#include <io.h>
#else
#include <dirent.h>
#endif

void hlew_set_file_root(Hlew *h, const char *dir) {
    if (!h || !dir) return;
    snprintf(h->file_root, sizeof(h->file_root), "%s", dir);
}

static int ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static void to_slash(char *s) {
    for (; *s; s++) if (*s == '\\') *s = '/';
}

/* Look in dir for a name that differs from base only in case. Returns 1 and
 * the full path when found. Windows has no dirent.h, so it uses _findfirst. */
static int find_ci(const char *dir, const char *base, char *out, size_t cap) {
    const char *d = dir[0] ? dir : ".";
#ifdef _WIN32
    struct _finddata_t fd;
    intptr_t h;
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s/*", d);
    h = _findfirst(pattern, &fd);
    if (h == -1) return 0;
    do {
        if (ci_equal(fd.name, base)) {
            snprintf(out, cap, "%s/%s", d, fd.name);
            _findclose(h);
            return 1;
        }
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
    return 0;
#else
    DIR *dp = opendir(d);
    struct dirent *e;
    if (!dp) return 0;
    while ((e = readdir(dp)) != NULL) {
        if (ci_equal(e->d_name, base)) {
            snprintf(out, cap, "%s/%s", d, e->d_name);
            closedir(dp);
            return 1;
        }
    }
    closedir(dp);
    return 0;
#endif
}

/* Build the host path. Returns 1 when the file exists, 0 when it does not.
 * For a create call the caller passes must_exist = 0 and gets the plain
 * path even when the file is new. */
static int resolve(Hlew *h, const char *path, char *out, size_t cap, int must_exist) {
    char p[512];
    char dir[512], base[512];
    char *slash;
    FILE *f;

    snprintf(p, sizeof(p), "%s", path);
    to_slash(p);
    if (p[0] && p[1] == ':') memmove(p, p + 2, strlen(p + 2) + 1);
    if (p[0] == '/') snprintf(out, cap, "%s", p);
    else snprintf(out, cap, "%s/%s", h->file_root[0] ? h->file_root : ".", p);

    f = fopen(out, "rb");
    if (f) { fclose(f); return 1; }
    if (!must_exist) return 0;

    /* Split the path and scan the folder for a name that differs only in
     * case. This is what Windows does and what the game expects. */
    snprintf(dir, sizeof(dir), "%s", out);
    slash = strrchr(dir, '/');
    if (slash) {
        snprintf(base, sizeof(base), "%s", slash + 1);
        *slash = 0;
    } else {
        snprintf(base, sizeof(base), "%s", dir);
        snprintf(dir, sizeof(dir), ".");
    }
    return find_ci(dir, base, out, cap);
}

static int alloc_file(Hlew *h, FILE *fp) {
    int i;
    for (i = 0; i < 16; i++) {
        if (!h->files[i].used) {
            h->files[i].used = 1;
            h->files[i].fp = fp;
            return i + 5;
        }
    }
    fclose(fp);
    return -1;
}

static FILE *get_file(Hlew *h, int fd) {
    int i = fd - 5;
    if (i < 0 || i >= 16 || !h->files[i].used) return NULL;
    return h->files[i].fp;
}

int fileio_open(Hlew *h, const char *path, int mode) {
    char full[1024];
    const char *fm;
    FILE *fp;

    if (!h || !path) return -1;
    if (mode == 1) {
        /* Create: keep the case of an existing file, else use the plain
         * name the guest gave. */
        if (!resolve(h, path, full, sizeof(full), 1))
            resolve(h, path, full, sizeof(full), 0);
        fm = "wb";
    } else if (mode == 2) {
        if (!resolve(h, path, full, sizeof(full), 1)) return -1;
        fm = "r+b";
    } else {
        if (!resolve(h, path, full, sizeof(full), 1)) return -1;
        fm = "rb";
    }
    fp = fopen(full, fm);
    if (!fp) return -1;
    return alloc_file(h, fp);
}

int fileio_close(Hlew *h, int fd) {
    int i = fd - 5;
    if (i < 0 || i >= 16 || !h->files[i].used) return -1;
    fclose(h->files[i].fp);
    h->files[i].used = 0;
    h->files[i].fp = NULL;
    return 0;
}

int fileio_read(Hlew *h, int fd, void *buf, int n) {
    FILE *fp = get_file(h, fd);
    size_t r;
    if (!fp || n < 0) return -1;
    r = fread(buf, 1, (size_t)n, fp);
    return (int)r;
}

int fileio_write(Hlew *h, int fd, const void *buf, int n) {
    FILE *fp = get_file(h, fd);
    size_t r;
    if (!fp || n < 0) return -1;
    r = fwrite(buf, 1, (size_t)n, fp);
    return (int)r;
}

long fileio_seek(Hlew *h, int fd, long off, int whence) {
    FILE *fp = get_file(h, fd);
    if (!fp) return -1;
    if (whence < 0 || whence > 2) return -1;
    if (fseek(fp, off, whence) != 0) return -1;
    return ftell(fp);
}

long fileio_size(Hlew *h, int fd) {
    FILE *fp = get_file(h, fd);
    long pos, end;
    if (!fp) return -1;
    pos = ftell(fp);
    if (fseek(fp, 0, SEEK_END) != 0) return -1;
    end = ftell(fp);
    fseek(fp, pos, SEEK_SET);
    return end;
}

int fileio_delete(Hlew *h, const char *path) {
    char full[1024];
    if (!h || !path) return -1;
    if (!resolve(h, path, full, sizeof(full), 1)) return -1;
    return remove(full);
}
