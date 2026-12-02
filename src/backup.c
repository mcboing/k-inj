/* k-inj: kit backups and restores (zip, stored).
 *
 * A backup is a plain zip (no compression: kit libraries barely compress) written by k-inj:
 *   backup.json                    manifest: format, k-inj version, time, each kit's summary and
 *                                  the SHA-256 of every file in the zip
 *   <TID>/kit/...                  the kit folder as is (fakelib/, kit.json, LOCKED, changes.log, original/)
 *   <TID>/enabled                  present when the game's injection is switched on
 *   <TID>/disabled/<file>          one per kit file switched off
 *   library/<file>                 the library (parts/), in a backup of everything only
 *
 * A restore accepts only such a zip (backup.json with format k-inj-backup-1, stored entries, every
 * file's SHA-256 matching the manifest). Everything is extracted and checked first; only then is
 * each kit swapped in (the current one kept as <TID>.prev) and its switches set. Nothing changes
 * if any check fails, and nothing at all while a game in the backup is running with its kit.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define FORMAT      "k-inj-backup-1"
#define MANIFEST    "backup.json"
#define MAX_ENTRIES 4096
#define MAX_RESTORE (512LL * 1024 * 1024)

struct kl_zent {
    char     name[512];        /* path in the zip */
    char     path[PATH_MAX];   /* file on the console, or "" for inline data */
    char    *data;             /* inline data (flags, manifest) */
    size_t   len;
    uint32_t crc;
    uint16_t dtime, ddate;
    uint32_t off;              /* local header offset */
};

/* ---------- crc32 ---------- */

static uint32_t g_crc_tab[256];

static void crc_init(void) {
    if (g_crc_tab[1]) {
        return;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        g_crc_tab[i] = c;
    }
}

static uint32_t crc_upd(uint32_t crc, const unsigned char *p, size_t n) {
    crc = ~crc;
    while (n--) {
        crc = g_crc_tab[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

static void dos_time(time_t t, uint16_t *dt, uint16_t *dd) {
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year < 80) {
        tm.tm_year = 80;
    }
    *dt = (uint16_t)((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    *dd = (uint16_t)(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
}

/* ---------- building a backup ---------- */

typedef struct {
    kl_zent_t *e;
    int        n, cap;
    bool       oom;
} list_t;

static kl_zent_t *add(list_t *l, const char *name) {
    if (l->oom || l->n >= MAX_ENTRIES) {
        l->oom = true;
        return NULL;
    }
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 64;
        kl_zent_t *e = realloc(l->e, (size_t)cap * sizeof(*e));
        if (!e) {
            l->oom = true;
            return NULL;
        }
        l->e = e;
        l->cap = cap;
    }
    kl_zent_t *z = &l->e[l->n++];
    memset(z, 0, sizeof(*z));
    snprintf(z->name, sizeof(z->name), "%s", name);
    return z;
}

static void add_file(list_t *l, const char *name, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return;
    }
    kl_zent_t *z = add(l, name);
    if (z) {
        snprintf(z->path, sizeof(z->path), "%s", path);
        z->len = (size_t)st.st_size;
        dos_time(st.st_mtime, &z->dtime, &z->ddate);
    }
}

static void add_inline(list_t *l, const char *name, const char *data) {
    kl_zent_t *z = add(l, name);
    if (z) {
        z->len = strlen(data);
        z->data = strdup(data);
        if (!z->data) {
            l->oom = true;
        }
        dos_time(time(NULL), &z->dtime, &z->ddate);
    }
}

/* Every regular file under dir (two levels: fakelib/, original/), as prefix/<rel>. */
static void add_tree(list_t *l, const char *dir, const char *prefix, int depth) {
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[PATH_MAX], name[512];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        snprintf(name, sizeof(name), "%s/%s", prefix, e->d_name);
        if (kl_is_dir(p)) {
            if (depth > 0) {
                add_tree(l, p, name, depth - 1);
            }
        } else {
            add_file(l, name, p);
        }
    }
    closedir(d);
}

static void add_kit(list_t *l, const char *tid) {
    char kit[PATH_MAX], prefix[64], name[512];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(prefix, sizeof(prefix), "%s/kit", tid);
    add_tree(l, kit, prefix, 2);
    if (kl_enabled(tid)) {
        snprintf(name, sizeof(name), "%s/enabled", tid);
        add_inline(l, name, "");
    }
    char dis[PATH_MAX];
    snprintf(dis, sizeof(dis), "%s/%s", KL_DISABLED, tid);
    DIR *d = opendir(dis);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] != '.') {
            snprintf(name, sizeof(name), "%s/disabled/%s", tid, e->d_name);
            add_inline(l, name, "");
        }
    }
    if (d) {
        closedir(d);
    }
}

/* JSON string escape into a fixed buffer (names here are title names and file names). */
static void jesc(char *out, size_t len, const char *s) {
    size_t o = 0;
    for (; s && *s && o + 7 < len; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            o += (size_t)snprintf(out + o, len - o, "\\u%04x", c);
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

static void cat(char **buf, size_t *n, size_t *cap, const char *s) {
    size_t l = strlen(s);
    if (!*buf) {
        return;
    }
    if (*n + l + 1 > *cap) {
        size_t c = *cap * 2 + l;
        char *b = realloc(*buf, c);
        if (!b) {
            free(*buf);
            *buf = NULL;
            return;
        }
        *buf = b;
        *cap = c;
    }
    memcpy(*buf + *n, s, l + 1);
    *n += l;
}

/* crc and sizes, then offsets; hands the entries to the caller. */
static int finalize(list_t *l, kl_zent_t **out, int *count, uint64_t *size) {
    /* crc and sizes, then offsets */
    uint64_t off = 0, cd = 0;
    unsigned char *buf = malloc(65536);
    for (int i = 0; i < l->n; i++) {
        kl_zent_t *z = &l->e[i];
        if (z->data) {
            z->crc = crc_upd(0, (const unsigned char *)z->data, z->len);
        } else {
            int fd = open(z->path, O_RDONLY);
            uint32_t c = 0;
            size_t got = 0;
            ssize_t r;
            while (fd >= 0 && buf && (r = read(fd, buf, 65536)) > 0) {
                c = crc_upd(c, buf, (size_t)r);
                got += (size_t)r;
            }
            if (fd >= 0) {
                close(fd);
            }
            z->crc = c;
            z->len = got;   /* what will be sent */
        }
        z->off = (uint32_t)off;
        size_t nl = strlen(z->name);
        off += 30 + nl + z->len;
        cd += 46 + nl;
    }
    free(buf);
    *out = l->e;
    *count = l->n;
    *size = off + cd + 22;
    if (*size >= 0xFFFFFFFFull) {
        kl_backup_free(l->e, l->n);
        errno = EFBIG;
        return -1;
    }
    return 0;
}

int kl_backup_build(const char *tid, const char *(*namefn)(const char *), kl_zent_t **out, int *count, uint64_t *size) {
    crc_init();
    list_t l = {0};
    char tids[256][TID_LEN + 1];
    int nt = 0;
    if (tid) {
        char kit[PATH_MAX];
        snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
        if (!kl_is_tid(tid) || !kl_is_dir(kit)) {
            errno = ENOENT;
            return -1;
        }
        snprintf(tids[nt++], TID_LEN + 1, "%s", tid);
    } else {
        DIR *d = opendir(KL_KITS);
        struct dirent *e;
        while (d && (e = readdir(d)) && nt < 256) {
            char kit[PATH_MAX];
            snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, e->d_name);
            if (kl_is_tid(e->d_name) && kl_is_dir(kit)) {
                snprintf(tids[nt++], TID_LEN + 1, "%s", e->d_name);
            }
        }
        if (d) {
            closedir(d);
        }
    }
    kl_kits_lock();   /* a consistent snapshot: no build or edit while the list and hashes are taken */
    kl_kits_reading(true);   /* only reads: a game launching meanwhile doesn't wait for the hashing */
    for (int i = 0; i < nt; i++) {
        add_kit(&l, tids[i]);
    }
    if (!tid) {
        add_tree(&l, KL_PARTS, "library", 0);
    }

    /* manifest: per kit summary, then every file's sha256 */
    size_t mn = 0, mcap = 8192;
    char *m = malloc(mcap), line[1024], esc[512], when[32];
    if (m) {
        m[0] = '\0';
    }
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(line, sizeof(line), "{\n  \"format\": \"" FORMAT "\",\n  \"k-inj\": \"%s\",\n  \"created\": \"%s\",\n  \"kits\": [",
             KL_VERSION, when);
    cat(&m, &mn, &mcap, line);
    for (int i = 0; i < nt; i++) {
        char kj[PATH_MAX], ver[48] = "", off[512] = "";
        snprintf(kj, sizeof(kj), "%s/%s/kit.json", KL_KITS, tids[i]);
        FILE *f = fopen(kj, "r");
        char *buf = f ? malloc(16384) : NULL;
        if (f && buf) {
            size_t r = fread(buf, 1, 16383, f);
            buf[r] = '\0';
            kl_json_string(buf, "content_version", ver, sizeof(ver));
        }
        free(buf);
        if (f) {
            fclose(f);
        }
        kl_files_off(tids[i], off, sizeof(off));
        jesc(esc, sizeof(esc), namefn ? namefn(tids[i]) : "");
        snprintf(line, sizeof(line),
                 "%s\n    {\"tid\": \"%s\", \"name\": \"%s\", \"kit_version\": \"%s\", \"enabled\": %s, \"locked\": %s, \"files_off\": \"%s\"}",
                 i ? "," : "", tids[i], esc, ver, kl_enabled(tids[i]) ? "true" : "false",
                 kl_kit_locked(tids[i]) ? "true" : "false", off);
        cat(&m, &mn, &mcap, line);
    }
    cat(&m, &mn, &mcap, "\n  ],\n  \"files\": {");
    int nf = 0;
    for (int i = 0; i < l.n && !l.oom; i++) {
        char sha[65];
        if (!l.e[i].path[0] || kl_sha256_file(l.e[i].path, sha) != 0) {
            continue;
        }
        jesc(esc, sizeof(esc), l.e[i].name);
        snprintf(line, sizeof(line), "%s\n    \"%s\": \"%s\"", nf++ ? "," : "", esc, sha);
        cat(&m, &mn, &mcap, line);
    }
    cat(&m, &mn, &mcap, "\n  }\n}\n");
    kl_kits_unlock();
    if (!m || l.oom) {
        free(m);
        kl_backup_free(l.e, l.n);
        errno = ENOMEM;
        return -1;
    }
    /* the manifest goes first, so a person opening the zip sees it at the top */
    add_inline(&l, MANIFEST, m);
    free(m);
    if (l.oom) {
        kl_backup_free(l.e, l.n);
        errno = ENOMEM;
        return -1;
    }
    kl_zent_t last = l.e[l.n - 1];
    memmove(&l.e[1], &l.e[0], (size_t)(l.n - 1) * sizeof(kl_zent_t));
    l.e[0] = last;

    return finalize(&l, out, count, size);
}

static void le16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void le32(unsigned char *p, uint32_t v) {
    le16(p, (uint16_t)v);
    le16(p + 2, (uint16_t)(v >> 16));
}

int kl_backup_stream(kl_zent_t *e, int n, bool (*put)(void *ctx, const void *p, size_t len), void *ctx) {
    unsigned char h[46];
    unsigned char *buf = malloc(65536);
    if (!buf) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        kl_zent_t *z = &e[i];
        size_t nl = strlen(z->name);
        memset(h, 0, 30);
        le32(h, 0x04034b50);
        le16(h + 4, 20);
        le16(h + 6, 0x0800);   /* names are UTF-8 */
        le16(h + 10, z->dtime);
        le16(h + 12, z->ddate);
        le32(h + 14, z->crc);
        le32(h + 18, (uint32_t)z->len);
        le32(h + 22, (uint32_t)z->len);
        le16(h + 26, (uint16_t)nl);
        if (!put(ctx, h, 30) || !put(ctx, z->name, nl)) {
            free(buf);
            return -1;
        }
        if (z->data) {
            if (z->len && !put(ctx, z->data, z->len)) {
                free(buf);
                return -1;
            }
        } else {
            int fd = open(z->path, O_RDONLY);
            size_t sent = 0;
            ssize_t r;
            while (fd >= 0 && sent < z->len && (r = read(fd, buf, z->len - sent < 65536 ? z->len - sent : 65536)) > 0) {
                if (!put(ctx, buf, (size_t)r)) {
                    close(fd);
                    free(buf);
                    return -1;
                }
                sent += (size_t)r;
            }
            if (fd >= 0) {
                close(fd);
            }
            /* the file shrank since the crc pass: pad so the zip stays well formed (and fails its crc) */
            memset(buf, 0, 65536);
            while (sent < z->len) {
                size_t k = z->len - sent < 65536 ? z->len - sent : 65536;
                if (!put(ctx, buf, k)) {
                    free(buf);
                    return -1;
                }
                sent += k;
            }
        }
    }
    uint32_t cd_off = n ? e[n - 1].off + 30 + (uint32_t)strlen(e[n - 1].name) + (uint32_t)e[n - 1].len : 0, cd_len = 0;
    for (int i = 0; i < n; i++) {
        kl_zent_t *z = &e[i];
        size_t nl = strlen(z->name);
        memset(h, 0, 46);
        le32(h, 0x02014b50);
        le16(h + 4, 0x0314);   /* made by: Unix, 2.0 */
        le16(h + 6, 20);
        le16(h + 8, 0x0800);
        le16(h + 12, z->dtime);
        le16(h + 14, z->ddate);
        le32(h + 16, z->crc);
        le32(h + 20, (uint32_t)z->len);
        le32(h + 24, (uint32_t)z->len);
        le16(h + 28, (uint16_t)nl);
        le32(h + 38, (uint32_t)0100644 << 16);
        le32(h + 42, z->off);
        if (!put(ctx, h, 46) || !put(ctx, z->name, nl)) {
            free(buf);
            return -1;
        }
        cd_len += 46 + (uint32_t)nl;
    }
    memset(h, 0, 22);
    le32(h, 0x06054b50);
    le16(h + 8, (uint16_t)n);
    le16(h + 10, (uint16_t)n);
    le32(h + 12, cd_len);
    le32(h + 16, cd_off);
    free(buf);
    return put(ctx, h, 22) ? 0 : -1;
}

/* Every regular file under dir (depth levels of folders), names relative to dir. For reports. */
int kl_zip_tree(const char *dir, int depth, const char *extra_name, const char *extra_data,
                kl_zent_t **out, int *count, uint64_t *size) {
    crc_init();
    list_t l = {0};
    add_tree(&l, dir, "", depth);
    for (int i = 0; i < l.n; i++) {   /* add_tree names start with "/" when prefix is "" */
        if (l.e[i].name[0] == '/') {
            memmove(l.e[i].name, l.e[i].name + 1, strlen(l.e[i].name));
        }
    }
    if (extra_name && extra_data) {
        add_inline(&l, extra_name, extra_data);
    }
    if (l.oom || !l.n) {
        kl_backup_free(l.e, l.n);
        errno = l.oom ? ENOMEM : ENOENT;
        return -1;
    }
    return finalize(&l, out, count, size);
}

void kl_backup_free(kl_zent_t *e, int n) {
    for (int i = 0; i < n; i++) {
        free(e[i].data);
    }
    free(e);
}

/* ---------- restoring ---------- */

typedef struct {
    char     name[512];
    uint32_t crc, len, off;   /* off: data start */
} rent_t;

static uint16_t rd16(const unsigned char *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16);
}

/* Only names this file format writes: <TID>/kit/<a>[/<b>], <TID>/enabled, <TID>/disabled/<f>,
 * library/<f>, backup.json. No empty, dot or dot-dot components. */
static bool name_ok(const char *n) {
    if (!n[0] || n[0] == '/' || strchr(n, '\\') || strstr(n, "//")) {
        return false;
    }
    for (const char *p = n; p; p = strchr(p, '/') ? strchr(p, '/') + 1 : NULL) {
        if (p[0] == '.' && (p[1] == '/' || p[1] == '\0' || (p[1] == '.' && (p[2] == '/' || p[2] == '\0')))) {
            return false;
        }
        if (!*p) {
            return false;
        }
    }
    if (!strcmp(n, MANIFEST)) {
        return true;
    }
    if (!strncmp(n, "library/", 8)) {
        return !strchr(n + 8, '/');
    }
    char t[TID_LEN + 1];
    memcpy(t, n, TID_LEN);
    t[TID_LEN] = '\0';
    if (!kl_is_tid(t) || n[TID_LEN] != '/') {
        return false;
    }
    const char *r = n + TID_LEN + 1;
    if (!strcmp(r, "enabled")) {
        return true;
    }
    if (!strncmp(r, "disabled/", 9)) {
        return !strchr(r + 9, '/');
    }
    if (!strncmp(r, "kit/", 4)) {
        int slashes = 0;
        for (const char *p = r + 4; *p; p++) {
            slashes += *p == '/';
        }
        return slashes <= 1;
    }
    return false;
}

static bool extract(int fd, const rent_t *r, const char *to) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", to);
    char *sl = strrchr(dir, '/');
    if (sl) {
        *sl = '\0';
        kl_mkdirs(dir, 0777);
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (out < 0) {
        return false;
    }
    unsigned char *buf = malloc(65536);
    uint32_t done = 0, crc = 0;
    bool ok = buf != NULL;
    while (ok && done < r->len) {
        size_t k = r->len - done < 65536 ? r->len - done : 65536;
        ssize_t n = pread(fd, buf, k, (off_t)r->off + done);
        if (n <= 0 || write(out, buf, (size_t)n) != n) {
            ok = false;
            break;
        }
        crc = crc_upd(crc, buf, (size_t)n);
        done += (uint32_t)n;
    }
    free(buf);
    close(out);
    chmod(to, 0777);
    return ok && crc == r->crc;
}

static bool manifest_sha(const char *m, const char *name, char sha[65]) {
    char pat[600];
    snprintf(pat, sizeof(pat), "\"%s\": \"", name);
    const char *p = strstr(m, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    if (strlen(p) < 64) {
        return false;
    }
    memcpy(sha, p, 64);
    sha[64] = '\0';
    return p[64] == '"';
}

int kl_restore_zip(const char *zip, char *msg, size_t len) {
    crc_init();
    int fd = open(zip, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 22 || st.st_size > MAX_RESTORE) {
        if (fd >= 0) {
            close(fd);
        }
        snprintf(msg, len, "not a k-inj backup (cannot read the zip)");
        return -1;
    }
    /* end of central directory: in the last 22 + 65535 bytes */
    size_t tail = st.st_size < 65557 ? (size_t)st.st_size : 65557;
    unsigned char *t = malloc(tail);
    rent_t *ents = NULL;
    char *manifest = NULL;
    int ne = 0, rc = -1;
    char tids[256][TID_LEN + 1];
    int nt = 0;
    if (!t || pread(fd, t, tail, st.st_size - (off_t)tail) != (ssize_t)tail) {
        snprintf(msg, len, "not a k-inj backup (cannot read the zip)");
        goto out;
    }
    long eocd = -1;
    for (long i = (long)tail - 22; i >= 0; i--) {
        if (rd32(t + i) == 0x06054b50) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) {
        snprintf(msg, len, "not a zip file");
        goto out;
    }
    uint16_t count = rd16(t + eocd + 10);
    uint32_t cd_len = rd32(t + eocd + 12), cd_off = rd32(t + eocd + 16);
    if (!count || count > MAX_ENTRIES || (off_t)cd_off + cd_len > st.st_size) {
        snprintf(msg, len, "not a k-inj backup (bad zip directory)");
        goto out;
    }
    unsigned char *cd = malloc(cd_len);
    ents = calloc(count, sizeof(*ents));
    if (!cd || !ents || pread(fd, cd, cd_len, cd_off) != (ssize_t)cd_len) {
        free(cd);
        snprintf(msg, len, "cannot read the zip directory");
        goto out;
    }
    for (uint32_t p = 0; ne < count && p + 46 <= cd_len; ne++) {
        if (rd32(cd + p) != 0x02014b50) {
            break;
        }
        uint16_t flags = rd16(cd + p + 8), method = rd16(cd + p + 10);
        uint32_t csize = rd32(cd + p + 20), usize = rd32(cd + p + 24), lho = rd32(cd + p + 42);
        uint16_t nl = rd16(cd + p + 28), xl = rd16(cd + p + 30), cl = rd16(cd + p + 32);
        if (p + 46 + nl > cd_len || nl >= sizeof(ents[0].name)) {
            break;
        }
        rent_t *r = &ents[ne];
        memcpy(r->name, cd + p + 46, nl);
        r->name[nl] = '\0';
        if (method != 0 || (flags & 1) || csize != usize) {
            free(cd);
            snprintf(msg, len, "this zip was repacked or compressed by another program; restore takes k-inj's own backups only");
            goto out;
        }
        if (!name_ok(r->name)) {
            free(cd);
            snprintf(msg, len, "not a k-inj backup (unexpected entry %.80s)", r->name);
            goto out;
        }
        unsigned char lh[30];
        if (pread(fd, lh, 30, lho) != 30 || rd32(lh) != 0x04034b50) {
            free(cd);
            snprintf(msg, len, "not a k-inj backup (bad entry %.80s)", r->name);
            goto out;
        }
        r->off = lho + 30 + rd16(lh + 26) + rd16(lh + 28);
        r->len = usize;
        r->crc = rd32(cd + p + 16);
        if ((off_t)r->off + r->len > st.st_size) {
            free(cd);
            snprintf(msg, len, "the zip is cut short");
            goto out;
        }
        p += 46 + nl + xl + cl;
    }
    free(cd);
    if (ne != count) {
        snprintf(msg, len, "not a k-inj backup (bad zip directory)");
        goto out;
    }

    /* the manifest */
    for (int i = 0; i < ne; i++) {
        if (!strcmp(ents[i].name, MANIFEST) && ents[i].len < 4 * 1024 * 1024) {
            manifest = malloc(ents[i].len + 1);
            if (manifest && pread(fd, manifest, ents[i].len, ents[i].off) == (ssize_t)ents[i].len &&
                crc_upd(0, (const unsigned char *)manifest, ents[i].len) == ents[i].crc) {
                manifest[ents[i].len] = '\0';
            } else {
                free(manifest);
                manifest = NULL;
            }
        }
    }
    if (!manifest || !strstr(manifest, "\"format\": \"" FORMAT "\"")) {
        snprintf(msg, len, "not a k-inj backup (no backup.json from k-inj)");
        goto out;
    }

    /* titles in the backup; none may be running with its kit */
    for (int i = 0; i < ne; i++) {
        if (!strcmp(ents[i].name, MANIFEST) || !strncmp(ents[i].name, "library/", 8)) {
            continue;
        }
        char t9[TID_LEN + 1];
        memcpy(t9, ents[i].name, TID_LEN);
        t9[TID_LEN] = '\0';
        bool seen = false;
        for (int k = 0; k < nt && !seen; k++) {
            seen = !strcmp(tids[k], t9);
        }
        if (!seen && nt < 256) {
            memcpy(tids[nt++], t9, TID_LEN + 1);
        }
    }
    kl_kits_lock();
    for (int k = 0; k < nt; k++) {
        if (kl_kit_in_use(tids[k])) {
            kl_kits_unlock();
            snprintf(msg, len, "%s is running with its kit; close it first (nothing restored)", tids[k]);
            goto out;
        }
    }
    kl_kits_reading(true);   /* phase 1 writes only to restore.tmp: launches don't wait for it */

    /* phase 1: extract everything to temporary places and check every hash */
    char tmproot[PATH_MAX];
    snprintf(tmproot, sizeof(tmproot), "%s/restore.tmp", KL_ROOT);
    kl_rmtree(tmproot);
    bool ok = kl_mkdirs(tmproot, 0777) == 0;
    int nlib = 0;
    for (int i = 0; ok && i < ne; i++) {
        const rent_t *r = &ents[i];
        if (!strcmp(r->name, MANIFEST)) {
            continue;
        }
        const char *rel = r->name;
        bool is_file = !strncmp(rel, "library/", 8) || !strncmp(rel + TID_LEN, "/kit/", 5);
        char to[PATH_MAX];
        snprintf(to, sizeof(to), "%s/%s", tmproot, rel);
        if (!extract(fd, r, to)) {
            snprintf(msg, len, "%s is damaged (checksum)", rel);
            ok = false;
            break;
        }
        if (is_file) {
            char want[65], got[65];
            if (!manifest_sha(manifest, rel, want)) {
                snprintf(msg, len, "%s is not listed in backup.json", rel);
                ok = false;
            } else if (kl_sha256_file(to, got) != 0 || strcmp(want, got) != 0) {
                snprintf(msg, len, "%s does not match its SHA-256 in backup.json", rel);
                ok = false;
            }
            nlib += !strncmp(rel, "library/", 8);
        }
    }
    if (!ok) {
        kl_rmtree(tmproot);
        kl_kits_unlock();
        goto out;
    }

    /* A game may have started with one of these kits while phase 1 ran (launches don't wait for it):
     * then nothing is swapped, as when it was running at the start. */
    kl_kits_reading(false);
    for (int k = 0; k < nt; k++) {
        if (kl_kit_in_use(tids[k])) {
            kl_rmtree(tmproot);
            kl_kits_unlock();
            kl_log(tids[k], "restore: the game started with its kit while the backup was checked; nothing restored");
            snprintf(msg, len, "%s was started with its kit meanwhile; close it first (nothing restored)", tids[k]);
            goto out;
        }
    }

    /* phase 2: swap each kit in (the current one becomes .prev), set its switches; then the library */
    char done[1024] = "";
    for (int k = 0; k < nt; k++) {
        char from[PATH_MAX], kit[PATH_MAX], prev[PATH_MAX], p[PATH_MAX];
        snprintf(from, sizeof(from), "%s/%s/kit", tmproot, tids[k]);
        snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tids[k]);
        snprintf(prev, sizeof(prev), "%s/%s.prev", KL_KITS, tids[k]);
        if (kl_is_dir(from)) {
            if (kl_is_dir(kit)) {
                kl_rmtree(prev);
                chmod(kit, 0777);
                if (rename(kit, prev) != 0) {
                    kl_log(tids[k], "restore: cannot move the current kit aside errno=%d; skipped", errno);
                    continue;
                }
            }
            if (rename(from, kit) != 0) {
                kl_log(tids[k], "restore: cannot place the kit errno=%d", errno);
                if (kl_is_dir(prev)) {
                    rename(prev, kit);
                }
                continue;
            }
            kl_kit_apply_modes(tids[k]);
        }
        /* switches exactly as in the backup */
        snprintf(p, sizeof(p), "%s/%s/enabled", tmproot, tids[k]);
        kl_set_enabled(tids[k], kl_exists(p));
        char dis[PATH_MAX], bdis[PATH_MAX];
        snprintf(dis, sizeof(dis), "%s/%s", KL_DISABLED, tids[k]);
        snprintf(bdis, sizeof(bdis), "%s/%s/disabled", tmproot, tids[k]);
        kl_rmtree(dis);
        if (kl_is_dir(bdis)) {
            kl_mkdirs(KL_DISABLED, 0777);
            rename(bdis, dis);
        }
        size_t u = strlen(done);
        snprintf(done + u, sizeof(done) - u, "%s%s", u ? ", " : "", tids[k]);
        kl_log(tids[k], "restore: kit and switches restored from backup%s", kl_is_dir(prev) ? " (the previous kit is kept as .prev)" : "");
    }
    if (nlib) {
        char lib[PATH_MAX];
        snprintf(lib, sizeof(lib), "%s/library", tmproot);
        DIR *d = opendir(lib);
        struct dirent *e;
        kl_mkdirs(KL_PARTS, 0777);
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
                continue;
            }
            char a[PATH_MAX], b[PATH_MAX];
            snprintf(a, sizeof(a), "%s/%s", lib, e->d_name);
            snprintf(b, sizeof(b), "%s/%s", KL_PARTS, e->d_name);
            rename(a, b);
        }
        if (d) {
            closedir(d);
        }
        kl_log(NULL, "restore: library restored (%d file(s))", nlib);
    }
    kl_rmtree(tmproot);
    kl_kits_unlock();
    snprintf(msg, len, "restored %d kit(s)%s%s%s", nt, nt ? ": " : "", done, nlib ? "; library restored" : "");
    rc = 0;
out:
    free(t);
    free(ents);
    free(manifest);
    close(fd);
    return rc;
}
