/* k-inj: control page on port 1773 (M5).
 *
 * A small HTTP/1.1 server on its own thread. It serves one embedded page and a
 * JSON API; every change it makes is one of the files k-inj already reads
 * (enabled/<TID>) or a lock/unlock done under the kits mutex.
 * Launch handling stays on the watcher thread and never waits on this one.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

#include "kl.h"

#define REQ_MAX      8192
#define LOG_TAIL_DEF (24 * 1024)
#define LOG_TAIL_MAX (128 * 1024)
#define ICON_MAX     (2 * 1024 * 1024)
#define NAME_CACHE   256

#ifndef KL_USER_APP
#define KL_USER_APP  "/user/app"   /* overridable for the host test build */
#endif

/* The page, embedded at build time from web/index.html. */
__asm__(".section .rodata\n"
        ".global kl_page_html\n"
        "kl_page_html:\n"
        ".incbin \"web/index.html\"\n"
        ".byte 0\n"
        ".previous\n");
extern const char kl_page_html[];

static uint64_t g_started;

/* ---------- growable buffer ---------- */

typedef struct {
    char  *p;
    size_t n, cap;
    bool   oom;
} buf_t;

static void b_put(buf_t *b, const char *s, size_t n) {
    if (b->oom) {
        return;
    }
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (b->n + n + 1 > cap) {
            cap *= 2;
        }
        char *p = realloc(b->p, cap);
        if (!p) {
            b->oom = true;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void b_fmt(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void b_fmt(buf_t *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) {
        b_put(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
    }
}

/* JSON string with quotes. Valid UTF-8 passes through; any byte that is not part of a valid UTF-8
 * sequence (garbled names from a damaged zip, odd bytes in a file name) becomes U+FFFD, so the
 * reply is always valid JSON. */
static void b_str(buf_t *b, const char *s) {
    b_put(b, "\"", 1);
    const unsigned char *p = (const unsigned char *)s;
    while (p && *p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            char e[2] = {'\\', (char)c};
            b_put(b, e, 2);
            p++;
        } else if (c < 0x20 || c == 0x7f) {
            b_fmt(b, "\\u%04x", c);
            p++;
        } else if (c < 0x80) {
            b_put(b, (const char *)p, 1);
            p++;
        } else {
            int len = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
            bool ok = len > 0;
            for (int k = 1; ok && k < len; k++) {
                ok = (p[k] & 0xC0) == 0x80;
            }
            if (ok) {
                b_put(b, (const char *)p, (size_t)len);
                p += len;
            } else {
                b_put(b, "\xEF\xBF\xBD", 3);   /* U+FFFD */
                p++;
            }
        }
    }
    b_put(b, "\"", 1);
}

/* ---------- small file helpers ---------- */

static char *read_file(const char *path, size_t max, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    char *p = malloc(max + 1);
    size_t n = 0;
    if (p) {
        ssize_t r;
        while (n < max && (r = read(fd, p + n, max - n)) > 0) {
            n += (size_t)r;
        }
        p[n] = '\0';
    }
    close(fd);
    if (len) {
        *len = n;
    }
    return p;
}

/* Title name from param.json: the default language's titleName, else the first one. */
static void parse_title_name(const char *js, char *out, size_t len) {
    out[0] = '\0';
    const char *lp = strstr(js, "\"localizedParameters\"");
    char lang[16];
    if (lp && kl_json_string(lp, "defaultLanguage", lang, sizeof(lang))) {
        char pat[24];
        snprintf(pat, sizeof(pat), "\"%s\"", lang);
        const char *q = lp;
        /* skip the "defaultLanguage": "<lang>" value itself */
        while ((q = strstr(q + 1, pat))) {
            const char *r = q + strlen(pat);
            while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') {
                r++;
            }
            if (*r == ':') {
                r++;
                while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') {
                    r++;
                }
                if (*r == '{' && kl_json_string(r, "titleName", out, len)) {
                    return;
                }
            }
        }
    }
    kl_json_string(js, "titleName", out, len);
}

static struct {
    char tid[TID_LEN + 1];
    char name[128];
} g_names[NAME_CACHE];
static int g_nnames;

static const char *title_name(const char *tid) {
    for (int i = 0; i < g_nnames; i++) {
        if (!strcmp(g_names[i].tid, tid)) {
            return g_names[i].name;
        }
    }
    char name[128] = "";
    static const char *fmts[] = {
        KL_APPMETA "/%s/param.json",
        "/system_ex/app/%s/sce_sys/param.json",
        KL_USER_APP "/%s/sce_sys/param.json",
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && !name[0]; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), fmts[i], tid);
        char *js = read_file(p, 65536, NULL);
        if (js) {
            parse_title_name(js, name, sizeof(name));
            free(js);
        }
    }
    if (!name[0]) {
        return "";   /* not cached: the game may be installed later */
    }
    int slot = g_nnames < NAME_CACHE ? g_nnames++ : NAME_CACHE - 1;
    snprintf(g_names[slot].tid, sizeof(g_names[slot].tid), "%s", tid);
    snprintf(g_names[slot].name, sizeof(g_names[slot].name), "%s", name);
    return g_names[slot].name;
}

/* For notifications from any thread (no cache, nothing shared): the game's name, else its title ID. */
void kl_game_label(const char *tid, char *out, size_t len) {
    static const char *fmts[] = {
        KL_APPMETA "/%s/param.json",
        "/system_ex/app/%s/sce_sys/param.json",
        KL_USER_APP "/%s/sce_sys/param.json",
    };
    out[0] = '\0';
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && !out[0]; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), fmts[i], tid);
        char *js = read_file(p, 65536, NULL);
        if (js) {
            parse_title_name(js, out, len);
            free(js);
        }
    }
    if (!out[0]) {
        snprintf(out, len, "%s", tid);
    }
}

/* ---------- file hashes (cached by path, size and mtime) ---------- */

static struct {
    char   path[PATH_MAX];
    off_t  size;
    time_t mtime;
    ino_t  ino;     /* every replace here is a rename: a new inode, even with the same size and second */
    char   hex[65];
    kl_ident_t id;  /* what the file says it is (ident.c) */
} g_hash[128];
static int g_nhash;

static const char *file_sha(const char *path, const struct stat *st) {
    for (int i = 0; i < g_nhash; i++) {
        if (!strcmp(g_hash[i].path, path)) {
            if (g_hash[i].size == st->st_size && g_hash[i].mtime == st->st_mtime && g_hash[i].ino == st->st_ino) {
                return g_hash[i].hex;
            }
            if (kl_sha256_file(path, g_hash[i].hex) != 0) {
                return "";
            }
            kl_ident_file(path, &g_hash[i].id);
            g_hash[i].size = st->st_size;
            g_hash[i].mtime = st->st_mtime;
            g_hash[i].ino = st->st_ino;
            return g_hash[i].hex;
        }
    }
    int slot = g_nhash < 128 ? g_nhash++ : (int)(st->st_mtime % 128);
    snprintf(g_hash[slot].path, sizeof(g_hash[slot].path), "%s", path);
    if (kl_sha256_file(path, g_hash[slot].hex) != 0) {
        g_hash[slot].path[0] = '\0';
        return "";
    }
    kl_ident_file(path, &g_hash[slot].id);
    g_hash[slot].size = st->st_size;
    g_hash[slot].mtime = st->st_mtime;
    g_hash[slot].ino = st->st_ino;
    return g_hash[slot].hex;
}

static const char *library_sha(const kl_part_t *p);
static const kl_part_t *update_for(const char *file, const char *kit_path, const char *kit_sha, char *label, size_t len);

/* The identity cached with a file's hash (file_sha first). */
static const kl_ident_t *file_ident(const char *path) {
    for (int i = 0; i < g_nhash; i++) {
        if (!strcmp(g_hash[i].path, path)) {
            return &g_hash[i].id;
        }
    }
    return NULL;
}

static void ident_json(buf_t *b, const kl_ident_t *id) {
    if (!id || !id->ok) {
        b_fmt(b, "%s", ",\"ident\":null");
        return;
    }
    static const char *keys[] = {"module", "mver", "sdk", "build", "embedded", "exports"};
    const char *vals[] = {id->module, id->mver, id->sdk, id->build, id->embedded, id->exports};
    b_fmt(b, "%s", ",\"ident\":{");
    for (int k = 0; k < 6; k++) {
        b_fmt(b, "%s\"%s\":", k ? "," : "", keys[k]);
        b_str(b, vals[k]);
    }
    b_fmt(b, "%s", "}");
}

/* The sha256 kit.json recorded for name when the kit was made, or "" when it is not listed. */
static void imported_sha(const char *js, const char *name, char out[65]) {
    out[0] = '\0';
    for (const char *p = js ? strstr(js, "\"files\"") : NULL; p && (p = strstr(p, "\"name\"")); p += 6) {
        char n[NAME_MAX + 1];
        if (kl_json_string(p, "name", n, sizeof(n)) && !strcmp(n, name)) {
            kl_json_string(p, "sha256", out, 65);
            return;
        }
    }
}

/* ---------- status JSON ---------- */

typedef struct {
    char tid[TID_LEN + 1];
} tid_t;

static int tid_cmp(const void *a, const void *b) {
    return strcmp(((const tid_t *)a)->tid, ((const tid_t *)b)->tid);
}

/* Title IDs found as entries of dir (only names that look like a title ID). Caller frees. */
static int list_tids(const char *dir, tid_t **out) {
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!kl_is_tid(e->d_name)) {
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            tid_t *p = realloc(*out, (size_t)cap * sizeof(tid_t));
            if (!p) {
                break;
            }
            *out = p;
        }
        snprintf((*out)[n++].tid, TID_LEN + 1, "%s", e->d_name);
    }
    closedir(d);
    if (n > 1) {
        qsort(*out, (size_t)n, sizeof(tid_t), tid_cmp);
    }
    return n;
}

static bool tid_in(const tid_t *v, int n, const char *tid) {
    for (int i = 0; i < n; i++) {
        if (!strcmp(v[i].tid, tid)) {
            return true;
        }
    }
    return false;
}

static bool kit_active(const kl_mount_t *m, int nm, const char *tid) {
    for (int i = 0; i < nm; i++) {
        if (kl_is_kit_overlay(&m[i], tid)) {
            return true;
        }
    }
    return false;
}

static void build_json(buf_t *b, const char *tid);

static void kit_json(buf_t *b, const char *tid, const kl_mount_t *m, int nm) {
    bool any_diff = false;   /* a file differs from what kit.json recorded */
    char kit[PATH_MAX], lib[PATH_MAX], p[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    kl_kit_fakelib(tid, lib, sizeof(lib));

    char kver[32] = "", imported[40] = "", by[64] = "", source[48] = "";
    snprintf(p, sizeof(p), "%s/kit.json", kit);
    char *js = read_file(p, 65536, NULL);
    if (js) {
        kl_json_string(js, "content_version", kver, sizeof(kver));
        kl_json_string(js, "imported_at", imported, sizeof(imported));
        kl_json_string(js, "imported_by", by, sizeof(by));
        kl_json_string(js, "source", source, sizeof(source));
    }
    char gver[32] = "";
    bool installed = kl_installed(tid);
    if (installed) {
        kl_content_version(tid, gver, sizeof(gver));
    }
    snprintf(p, sizeof(p), "%s/%s.prev", KL_KITS, tid);
    bool prev = kl_is_dir(p);

    b_put(b, "{\"tid\":", 7);
    b_str(b, tid);
    b_put(b, ",\"name\":", 8);
    b_str(b, title_name(tid));
    b_fmt(b, ",\"installed\":%s,\"ready\":%s,\"enabled\":%s,\"locked\":%s,\"active\":%s,\"has_prev\":%s",
          installed ? "true" : "false", kl_kit_ready(tid) ? "true" : "false",
          kl_enabled(tid) ? "true" : "false", kl_kit_locked(tid) ? "true" : "false",
          kit_active(m, nm, tid) ? "true" : "false", prev ? "true" : "false");
    b_put(b, ",\"kit_version\":", 15);
    b_str(b, kver);
    b_put(b, ",\"game_version\":", 16);
    b_str(b, gver);
    b_put(b, ",\"imported_at\":", 15);
    b_str(b, imported);
    b_put(b, ",\"imported_by\":", 15);
    b_str(b, by);
    b_put(b, ",\"source\":", 10);
    b_str(b, source);
    build_json(b, tid);
    b_put(b, ",\"files\":[", 10);
    DIR *d = opendir(lib);
    int nf = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') {
                continue;
            }
            struct stat st;
            snprintf(p, sizeof(p), "%s/%s", lib, e->d_name);
            if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
                continue;
            }
            b_put(b, nf ? ",{\"name\":" : "{\"name\":", nf ? 9 : 8);
            nf++;
            b_str(b, e->d_name);
            const char *sha = file_sha(p, &st);
            char orig[65];
            imported_sha(js, e->d_name, orig);
            const char *status = !js ? "" : !orig[0] ? "added" : !strcmp(orig, sha) ? "original" : "changed";
            any_diff |= status[0] && strcmp(status, "original") != 0;
            char upd[128];
            b_fmt(b, ",\"size\":%lld,\"on\":%s,\"sha256\":\"%s\",\"status\":\"%s\",\"original_kept\":%s",
                  (long long)st.st_size, kl_file_off(tid, e->d_name) ? "false" : "true", sha, status,
                  kl_kit_has_original(tid, e->d_name) ? "true" : "false");
            const kl_part_t *up = update_for(e->d_name, p, sha, upd, sizeof(upd));
            if (up) {
                b_put(b, ",\"update\":", 10);
                b_str(b, upd);
                b_fmt(b, ",\"update_part\":\"%s\"", up->id);
            }
            ident_json(b, file_ident(p));
            char op[PATH_MAX];
            struct stat ost;
            snprintf(op, sizeof(op), "%s/original/%s", kit, e->d_name);
            if (stat(op, &ost) == 0 && S_ISREG(ost.st_mode)) {
                const char *osha = file_sha(op, &ost);
                b_fmt(b, ",\"original\":{\"sha256\":\"%s\",\"size\":%lld", osha, (long long)ost.st_size);
                ident_json(b, file_ident(op));
                b_put(b, "}", 1);
            }
            b_put(b, "}", 1);
        }
        closedir(d);
    }
    /* files removed by hand whose original is kept: listed so they can be restored */
    char odir[PATH_MAX];
    snprintf(odir, sizeof(odir), "%s/original", kit);
    if ((d = opendir(odir))) {
        struct dirent *e;
        while ((e = readdir(d))) {
            char inkit[PATH_MAX];
            snprintf(inkit, sizeof(inkit), "%s/%s", lib, e->d_name);
            snprintf(p, sizeof(p), "%s/%s", odir, e->d_name);
            struct stat st;
            if (e->d_name[0] == '.' || kl_exists(inkit) || stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
                continue;
            }
            b_put(b, nf ? ",{\"name\":" : "{\"name\":", nf ? 9 : 8);
            nf++;
            b_str(b, e->d_name);
            const char *rsha = file_sha(p, &st);
            b_fmt(b, ",\"size\":%lld,\"on\":false,\"sha256\":\"%s\",\"status\":\"removed\",\"original_kept\":true",
                  (long long)st.st_size, rsha);
            any_diff = true;
            ident_json(b, file_ident(p));
            b_fmt(b, ",\"original\":{\"sha256\":\"%s\",\"size\":%lld", rsha, (long long)st.st_size);
            ident_json(b, file_ident(p));
            b_put(b, "}}", 2);
        }
        closedir(d);
    }
    /* a recorded file that is gone with no original kept (deleted over FTP): listed as missing */
    for (const char *q = js ? strstr(js, "\"files\"") : NULL; q && (q = strstr(q, "\"name\"")); q += 6) {
        char nm[NAME_MAX + 1], fp[PATH_MAX], op[PATH_MAX], sha[65] = "";
        if (!kl_json_string(q, "name", nm, sizeof(nm)) || strchr(nm, '/')) {
            continue;
        }
        snprintf(fp, sizeof(fp), "%s/%s", lib, nm);
        snprintf(op, sizeof(op), "%s/original/%s", kit, nm);
        if (kl_exists(fp) || kl_exists(op)) {
            continue;
        }
        kl_json_string(q, "sha256", sha, sizeof(sha));
        const char *sz = strstr(q, "\"size\"");
        const char *end = strchr(q, '}');
        long long size = sz && (!end || sz < end) ? strtoll(sz + 7 + strspn(sz + 7, ": "), NULL, 10) : 0;
        b_put(b, nf ? ",{\"name\":" : "{\"name\":", nf ? 9 : 8);
        nf++;
        b_str(b, nm);
        b_fmt(b, ",\"size\":%lld,\"on\":false,\"sha256\":", size);
        b_str(b, sha);
        b_fmt(b, ",\"status\":\"missing\",\"original_kept\":false}");
        any_diff = true;
    }
    b_fmt(b, "],\"changed\":%s}", any_diff || !strcmp(source, "test kit") || !strcmp(source, "created kit") ? "true" : "false");
    free(js);
}

/* Where a kit could be built from for tid: ,"build":{"from":"backport|package|","queued":bool} */
static void build_json(buf_t *b, const char *tid) {
    kl_game_t g;
    kl_game_find(tid, &g);
    char flag[PATH_MAX];
    snprintf(flag, sizeof(flag), "%s/%s", KL_BUILD, tid);
    const char *from = "";
    if (g.libdir[0]) {
        from = g.backport[0] && !strncmp(g.libdir, g.backport, strlen(g.backport)) ? "backport" : "package";
    } else if (g.eboot[0]) {
        from = "game";
    }
    b_fmt(b, ",\"build\":{\"from\":\"%s\",\"queued\":%s,\"staged\":%s,\"path\":", from, kl_exists(flag) ? "true" : "false",
          kl_kit_staged(tid) ? "true" : "false");
    b_str(b, g.libdir[0] ? g.libdir : g.backport[0] ? g.backport : g.app);
    b_put(b, "}", 1);
}

static void status_json(buf_t *b) {
    kl_mount_t *m = NULL;
    int nm = kl_all_mounts(&m);
    if (nm < 0) {
        nm = 0;
    }
    tid_t *kits = NULL;
    int nk = list_tids(KL_KITS, &kits);

    uint64_t up = (kl_now_ms() - g_started) / 1000;
    b_fmt(b, "{\"name\":\"%s\",\"version\":\"%s\",\"uptime_s\":%llu,\"port\":%d,",
          KL_NAME, KL_VERSION, (unsigned long long)up, KL_WEB_PORT);
    b_fmt(b, "\"sessions\":%d,", kl_active_sessions());
    /* the library: each part file's current build */
    b_put(b, "\"library\":[", 11);
    for (int i = 0; i < kl_nparts; i++) {
        const kl_part_t *p = &kl_parts[i];
        char lab[128] = "", bsha[65] = "";
        const char *cur = library_sha(p);
        if (!kl_build_label(cur, lab, sizeof(lab))) {
            snprintf(lab, sizeof(lab), cur[0] ? "custom %.8s" : "missing", cur);
        }
        (void)bsha;
        b_fmt(b, "%s{\"file\":\"%s\",\"id\":\"%s\",\"bundled_label\":\"%s\",\"sha256\":\"%s\",\"label\":",
              i ? "," : "", p->file, p->id, p->label, cur);
        b_str(b, lab);
        char lpath[PATH_MAX];
        struct stat lst;
        kl_part_store(p, lpath, sizeof(lpath));
        b_fmt(b, ",\"family\":%s", p->family ? "true" : "false");
        b_fmt(b, ",\"bundled\":%s,\"size\":%lld", kl_part_is_bundled(p, cur) ? "true" : "false",
              stat(lpath, &lst) == 0 ? (long long)lst.st_size : 0LL);
        ident_json(b, file_ident(lpath));
        b_put(b, "}", 1);
    }
    b_put(b, "],\"builds\":{", 12);
    FILE *bf = fopen(KL_PARTS "/builds.txt", "r");
    if (bf) {
        char line[512];
        int nb = 0;
        while (fgets(line, sizeof(line), bf)) {
            char *lab = strlen(line) > 66 ? strchr(line + 65, ' ') : NULL;
            if (!lab) {
                continue;
            }
            lab++;
            lab[strcspn(lab, "\r\n")] = '\0';
            line[64] = '\0';
            b_fmt(b, "%s\"%s\":", nb++ ? "," : "", line);
            b_str(b, lab);
        }
        fclose(bf);
    }
    b_put(b, "},\"notes\":{", 11);
    FILE *nf = fopen(KL_PARTS "/notes.txt", "r");
    if (nf) {
        /* the last note per build wins: collect, then emit */
        char (*sh)[65] = NULL, (*tx)[512] = NULL;
        int nn = 0;
        char line[640];
        while (fgets(line, sizeof(line), nf)) {
            if (strlen(line) < 65 || line[64] != ' ') {
                continue;
            }
            line[strcspn(line, "\r\n")] = '\0';
            int k;
            for (k = 0; k < nn && strncmp(sh[k], line, 64); k++) {
            }
            if (k == nn) {
                void *a = realloc(sh, (size_t)(nn + 1) * 65), *c = realloc(tx, (size_t)(nn + 1) * 512);
                if (!a || !c) {
                    if (a) sh = a;
                    if (c) tx = c;
                    break;
                }
                sh = a;
                tx = c;
                snprintf(sh[nn], 65, "%.64s", line);
                nn++;
            }
            snprintf(tx[k], 512, "%s", line + 65);
        }
        fclose(nf);
        for (int k = 0, first = 1; k < nn; k++) {
            if (!tx[k][0]) {
                continue;
            }
            b_fmt(b, "%s\"%s\":", first ? "" : ",", sh[k]);
            b_str(b, tx[k]);
            first = 0;
        }
        free(sh);
        free(tx);
    }
    b_put(b, "},", 2);
    /* bundled parts, one entry per id */
    b_put(b, "\"parts\":[", 9);
    for (int i = 0, first = 1; i < kl_nparts; i++) {
        bool seen = false;
        for (int j = 0; j < i; j++) {
            seen |= !strcmp(kl_parts[j].id, kl_parts[i].id);
        }
        if (seen) {
            continue;
        }
        b_fmt(b, "%s{\"id\":\"%s\",\"label\":\"%s\",\"files\":[", first ? "" : ",", kl_parts[i].id, kl_parts[i].label);
        first = 0;
        for (int j = i, f = 1; j < kl_nparts; j++) {
            if (!strcmp(kl_parts[j].id, kl_parts[i].id)) {
                b_fmt(b, "%s\"%s\"", f ? "" : ",", kl_parts[j].file);
                f = 0;
            }
        }
        b_put(b, "]}", 2);
    }
    b_put(b, "],", 2);

    b_put(b, "\"kits\":[", 8);
    int first = 1;
    for (int i = 0; i < nk; i++) {
        char kit[PATH_MAX];
        snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, kits[i].tid);
        if (!kl_is_dir(kit)) {
            continue;
        }
        if (!first) {
            b_put(b, ",", 1);
        }
        first = 0;
        kit_json(b, kits[i].tid, m, nm);
    }

    b_put(b, "]", 1);

    /* Installed games without a kit. PS4 titles and system apps left out. */
    b_put(b, ",\"others\":[", 11);
    first = 1;
    static const char *roots[] = {KL_USER_APP, "/mnt/ext0/user/app", "/mnt/ext1/user/app"};
    tid_t *seen = NULL;
    int nseen = 0;
    for (size_t r = 0; r < sizeof(roots) / sizeof(roots[0]); r++) {
        tid_t *v = NULL;
        int n = list_tids(roots[r], &v);
        for (int i = 0; i < n; i++) {
            const char *t = v[i].tid;
            if (!strncmp(t, "CUSA", 4) || !strncmp(t, "NPXS", 4) || tid_in(kits, nk, t) ||
                tid_in(seen, nseen, t)) {
                continue;
            }
            tid_t *s = realloc(seen, (size_t)(nseen + 1) * sizeof(tid_t));
            if (!s) {
                break;
            }
            seen = s;
            memcpy(seen[nseen++].tid, t, TID_LEN + 1);
            b_put(b, first ? "{\"tid\":" : ",{\"tid\":", first ? 7 : 8);
            first = 0;
            b_str(b, t);
            b_put(b, ",\"name\":", 8);
            b_str(b, title_name(t));
            build_json(b, t);
            b_put(b, "}", 1);
        }
        free(v);
    }
    b_put(b, "]}", 2);
    free(seen);
    free(kits);
    free(m);
}

/* ---------- measurements ---------- */

static void respond(int fd, int code, const char *type, const char *body, size_t len, const char *extra);
static void respond_text(int fd, int code, const char *text);
static bool query_get(const char *q, const char *name, char *out, size_t len);

static bool run_id_ok(const char *id) {
    size_t n = strlen(id);
    if (n < TID_LEN + 2 || n > 40) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return kl_is_tid((char[TID_LEN + 1]){id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7], id[8], 0});
}

static int str_rcmp(const void *a, const void *b) {
    return -strcmp(*(char *const *)a, *(char *const *)b);
}

static void measure_json(buf_t *b) {
    kl_measure_live_t lv;
    kl_measure_live(&lv);
    b_fmt(b, "{\"on\":%s,\"live\":", kl_exists(KL_MEASURE_ON) ? "true" : "false");
    if (lv.active) {
        b_fmt(b, "{\"id\":\"%s\",\"tid\":\"%s\",\"mode\":\"%s\",\"t_ms\":%llu,\"game_cpu_pct\":%.1f,"
                 "\"sys_busy_pct\":%.1f,\"cpu_s\":%.2f,\"read_ops\":%ld,\"rss_mb\":%.0f,\"threads\":%d}",
              lv.id, lv.tid, lv.kit ? "kit" : "native", (unsigned long long)lv.t_ms, lv.game_cpu_pct,
              lv.sys_busy_pct, lv.cpu_s, lv.read_ops, lv.rss_mb, lv.threads);
    } else {
        b_put(b, "null", 4);
    }
    /* finished runs: their .json summaries, newest first */
    char *names[512];
    int n = 0;
    DIR *d = opendir(KL_MEASURE);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 512) {
            size_t l = strlen(e->d_name);
            if (l > 5 && !strcmp(e->d_name + l - 5, ".json")) {
                names[n] = strdup(e->d_name);
                if (names[n]) {
                    n++;
                }
            }
        }
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof(char *), str_rcmp);
    b_put(b, ",\"runs\":[", 9);
    int first = 1;
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", KL_MEASURE, names[i]);
        char *js = read_file(p, 8192, NULL);
        free(names[i]);
        if (!js) {
            continue;
        }
        char *end = strrchr(js, '}');
        char tid[TID_LEN + 2] = "";
        if (js[0] == '{' && end && kl_json_string(js, "tid", tid, sizeof(tid)) && kl_is_tid(tid)) {
            /* the summary plus the game's name */
            *end = '\0';
            if (!first) {
                b_put(b, ",", 1);
            }
            first = 0;
            b_put(b, js, strlen(js));
            b_put(b, ",\"name\":", 8);
            b_str(b, title_name(tid));
            b_put(b, "}", 1);
        }
        free(js);
    }
    b_put(b, "]}", 2);
}

static void handle_run_file(int fd, const char *q) {
    char id[48] = "", part[12] = "";
    query_get(q, "id", id, sizeof(id));
    query_get(q, "part", part, sizeof(part));
    if (!run_id_ok(id) || (strcmp(part, "csv") && strcmp(part, "marks") && strcmp(part, "threads"))) {
        respond_text(fd, 400, "need id=<run> and part=csv|marks|threads\n");
        return;
    }
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s.%s", KL_MEASURE, id, part);
    size_t n = 0;
    char *data = read_file(p, 8 * 1024 * 1024, &n);
    if (!data) {
        respond_text(fd, 404, "no such run\n");
        return;
    }
    respond(fd, 200, !strcmp(part, "csv") ? "text/csv; charset=utf-8" : "text/plain; charset=utf-8",
            data, n, NULL);
    free(data);
}

/* ---------- HTTP ---------- */

static void send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        p += w;
        n -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *type, const char *body, size_t len, const char *extra) {
    const char *reason = code == 200 ? "OK" : code == 204 ? "No Content" : code == 400 ? "Bad Request" :
                         code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" :
                         code == 409 ? "Conflict" : "Internal Server Error";
    char head[512];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s\r\n",
                     code, reason, type, len, extra ? extra : "Cache-Control: no-store\r\n");
    send_all(fd, head, (size_t)n);
    if (len) {
        send_all(fd, body, len);
    }
}

static void respond_text(int fd, int code, const char *text) {
    respond(fd, code, "text/plain; charset=utf-8", text, strlen(text), NULL);
}

static void respond_json(int fd, int code, const char *json) {
    respond(fd, code, "application/json; charset=utf-8", json, strlen(json), NULL);
}

static void respond_error(int fd, int code, const char *msg) {
    buf_t b = {0};
    b_put(&b, "{\"ok\":false,\"error\":", 20);
    b_str(&b, msg);
    b_put(&b, "}", 1);
    respond_json(fd, code, b.oom ? "{\"ok\":false}" : b.p);
    free(b.p);
}

/* Value of name=... in a query string, %XX and + decoded. */
static bool query_get(const char *q, const char *name, char *out, size_t len) {
    size_t nl = strlen(name);
    while (q && *q) {
        if (!strncmp(q, name, nl) && q[nl] == '=') {
            q += nl + 1;
            size_t o = 0;
            while (*q && *q != '&' && o + 1 < len) {
                if (*q == '%' && q[1] && q[2]) {
                    char hx[3] = {q[1], q[2], 0};
                    out[o++] = (char)strtol(hx, NULL, 16);
                    q += 3;
                } else {
                    out[o++] = *q == '+' ? ' ' : *q;
                    q++;
                }
            }
            out[o] = '\0';
            return true;
        }
        q = strchr(q, '&');
        if (q) {
            q++;
        }
    }
    return false;
}

static const char *header_get(const char *hdrs, const char *name, char *out, size_t len) {
    size_t nl = strlen(name);
    for (const char *l = hdrs; l && *l; ) {
        const char *eol = strstr(l, "\r\n");
        if (!eol || eol == l) {
            break;
        }
        if ((size_t)(eol - l) > nl && !strncasecmp(l, name, nl) && l[nl] == ':') {
            const char *v = l + nl + 1;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            size_t n = (size_t)(eol - v);
            if (n >= len) {
                n = len - 1;
            }
            memcpy(out, v, n);
            out[n] = '\0';
            return out;
        }
        l = eol + 2;
    }
    return NULL;
}

/* Only an IP address or localhost as Host: a web page on some other name (DNS rebinding) is refused. */
static bool host_ok(const char *host) {
    if (!host) {
        return true;   /* HTTP/1.0 without Host */
    }
    char h[64];
    snprintf(h, sizeof(h), "%s", host);
    char *c = strrchr(h, ':');
    if (c && !strchr(h, ']')) {
        *c = '\0';
    }
    if (!strcasecmp(h, "localhost")) {
        return true;
    }
    struct in_addr a;
    return inet_pton(AF_INET, h, &a) == 1;
}

static bool flag_value(const char *q, bool *on) {
    char v[8];
    if (!query_get(q, "on", v, sizeof(v))) {
        return false;
    }
    if (!strcmp(v, "1") || !strcmp(v, "true")) {
        *on = true;
        return true;
    }
    if (!strcmp(v, "0") || !strcmp(v, "false")) {
        *on = false;
        return true;
    }
    return false;
}

static void handle_log(int fd, const char *q) {
    char v[16];
    long want = LOG_TAIL_DEF;
    if (query_get(q, "bytes", v, sizeof(v))) {
        want = strtol(v, NULL, 10);
        if (want <= 0 || want > LOG_TAIL_MAX) {
            want = LOG_TAIL_MAX;
        }
    }
    int lf = open(KL_LOG, O_RDONLY);
    if (lf < 0) {
        respond(fd, 200, "text/plain; charset=utf-8", "", 0, NULL);
        return;
    }
    struct stat st;
    fstat(lf, &st);
    off_t from = st.st_size > want ? st.st_size - want : 0;
    char *p = malloc((size_t)want + 1);
    size_t n = 0;
    if (p) {
        lseek(lf, from, SEEK_SET);
        ssize_t r;
        while (n < (size_t)want && (r = read(lf, p + n, (size_t)want - n)) > 0) {
            n += (size_t)r;
        }
        /* start on a whole line */
        size_t s = 0;
        if (from > 0) {
            while (s < n && p[s] != '\n') {
                s++;
            }
            s = s < n ? s + 1 : 0;
        }
        respond(fd, 200, "text/plain; charset=utf-8", p + s, n - s, NULL);
        free(p);
    } else {
        respond_error(fd, 500, "out of memory");
    }
    close(lf);
}

static void handle_icon(int fd, const char *tid) {
    if (!kl_is_tid(tid)) {
        respond_text(fd, 404, "");
        return;
    }
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/icon0.png", KL_APPMETA, tid);
    size_t n = 0;
    char *png = read_file(p, ICON_MAX, &n);
    if (!png || n == 0) {
        free(png);
        respond_text(fd, 404, "");
        return;
    }
    respond(fd, 200, "image/png", png, n, "Cache-Control: max-age=86400\r\n");
    free(png);
}

/* Request body already read with the headers, and the declared length (POST /api/upload only). */
static const char *g_body;
static size_t      g_body_have;
static long long   g_body_len;

static long long body_to_file_max(int fd, const char *path, long long max);
/* Streams the request body to path. Bytes written, or -1 (and an error response is sent). */
static long long body_to_file(int fd, const char *path) {
    return body_to_file_max(fd, path, KL_UPLOAD_MAX);
}

static long long body_to_file_max(int fd, const char *path, long long max) {
    if (g_body_len <= 0 || g_body_len > max) {
        respond_error(fd, 400, max > KL_UPLOAD_MAX ? "need a file of 1 byte to 512 MB" : "need a file of 1 byte to 64 MB");
        return -1;
    }
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
        respond_error(fd, 500, strerror(errno));
        return -1;
    }
    bool ok = true;
    size_t first = g_body_have > (size_t)g_body_len ? (size_t)g_body_len : g_body_have;
    if (first && write(out, g_body, first) != (ssize_t)first) {
        ok = false;
    }
    long long got = (long long)first;
    char *buf = malloc(65536);
    while (ok && buf && got < g_body_len) {
        size_t want = (size_t)(g_body_len - got) < 65536 ? (size_t)(g_body_len - got) : 65536;
        ssize_t r = recv(fd, buf, want, 0);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0 || write(out, buf, (size_t)r) != r) {
            ok = false;
            break;
        }
        got += r;
    }
    free(buf);
    if (fsync(out) != 0) {
        ok = false;
    }
    close(out);
    if (!ok || got != g_body_len) {
        unlink(path);
        respond_error(fd, 400, "upload incomplete");
        return -1;
    }
    return got;
}

static void handle_upload(int fd, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "", name[NAME_MAX + 1] = "", msg[160];
    query_get(q, "tid", tid, sizeof(tid));
    query_get(q, "name", name, sizeof(name));
    long long got = body_to_file(fd, KL_UPLOAD_TMP);
    if (got < 0) {
        return;
    }
    if (kl_kit_put_file(tid, name, KL_UPLOAD_TMP, msg, sizeof(msg)) != 0) {
        unlink(KL_UPLOAD_TMP);
        kl_log(kl_is_tid(tid) ? tid : NULL, "web (%s): upload of %s refused: %s", peer, name, msg);
        respond_error(fd, 409, msg);
        return;
    }
    buf_t b = {0};
    b_fmt(&b, "{\"ok\":true,\"size\":%lld,\"sha256\":\"%s\"}", got, msg);
    respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
    free(b.p);
}

static void handle_part_upload(int fd, const char *q, const char *peer) {
    char file[NAME_MAX + 1] = "", id[32] = "", label[96] = "", msg[160];
    query_get(q, "file", file, sizeof(file));
    query_get(q, "id", id, sizeof(id));
    query_get(q, "label", label, sizeof(label));
    const kl_part_t *part = kl_part_find(id, file);
    if (!part) {
        respond_error(fd, 400, "not a library file");
        return;
    }
    if (body_to_file(fd, KL_UPLOAD_TMP) < 0) {
        return;
    }
    kl_kits_lock();
    int prc = kl_part_upload(part, KL_UPLOAD_TMP, label, msg, sizeof(msg));
    kl_kits_unlock();
    if (prc != 0) {
        unlink(KL_UPLOAD_TMP);
        respond_error(fd, 409, msg);
        return;
    }
    kl_log(NULL, "web (%s): library %s replaced with %s", peer, file, msg);
    buf_t b = {0};
    b_put(&b, "{\"ok\":true,\"label\":", 19);
    b_str(&b, msg);
    b_put(&b, "}", 1);
    respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
    free(b.p);
}

/* Copies the library's current build of a part into a kit (unlocked, game not running). */
static int apply_part(const char *tid, const kl_part_t *p, char *msg, size_t len) {
    char from[PATH_MAX], name[NAME_MAX + 1];
    if (!p || !kl_part_path(p, from, sizeof(from))) {
        snprintf(msg, len, "no such library build");
        return -1;
    }
    /* keep the kit's own spelling of the name */
    snprintf(name, sizeof(name), "%s", p->file);
    char lib[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    DIR *d = opendir(lib);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcasecmp(e->d_name, p->file)) {
            snprintf(name, sizeof(name), "%s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    int in = open(from, O_RDONLY), out = open(KL_UPLOAD_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    char *buf = malloc(65536);
    bool ok = in >= 0 && out >= 0 && buf;
    ssize_t r;
    while (ok && (r = read(in, buf, 65536)) > 0) {
        ok = write(out, buf, (size_t)r) == r;
    }
    free(buf);
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    if (!ok) {
        unlink(KL_UPLOAD_TMP);
        snprintf(msg, len, "cannot copy %s (errno %d)", from, errno);
        return -1;
    }
    if (kl_kit_put_file(tid, name, KL_UPLOAD_TMP, msg, len) != 0) {
        unlink(KL_UPLOAD_TMP);
        return -1;
    }
    return 0;
}

/* The library's current sha256 of a part ("" if missing). */
static const char *library_sha(const kl_part_t *p) {
    char path[PATH_MAX];
    struct stat st;
    kl_part_store(p, path, sizeof(path));
    return stat(path, &st) == 0 ? file_sha(path, &st) : "";
}

/* A kit file that is an older build of its library part: that part (its current label in label),
 * else NULL. The part is chosen by the build itself, so a LocusPocus build is never offered the
 * PlayGo stub and the other way round. */
static const kl_part_t *update_for(const char *file, const char *kit_path, const char *kit_sha, char *label, size_t len) {
    const kl_part_t *p = kl_part_of_build(file, kit_path);
    if (!p || !kit_sha[0]) {
        return NULL;
    }
    const char *cur = library_sha(p);
    if (!cur[0] || !strcmp(cur, kit_sha) || !kl_build_known(kit_sha, p->file)) {
        return NULL;
    }
    if (!kl_build_label(cur, label, len)) {
        snprintf(label, len, "build %.8s", cur);
    }
    return p;
}

static bool put_sock(void *ctx, const void *p, size_t n) {
    int fd = *(int *)ctx;
    const char *c = p;
    while (n > 0) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        c += w;
        n -= (size_t)w;
    }
    return true;
}

/* GET /api/backup?tid=<TID>&stamp=<local time from the page>: one kit; without tid: everything. */
static void handle_backup(int fd, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "", stamp[24] = "", clean[24], fname[96];
    query_get(q, "tid", tid, sizeof(tid));
    query_get(q, "stamp", stamp, sizeof(stamp));
    size_t o = 0;
    for (const char *c = stamp; *c && o + 1 < sizeof(clean); c++) {
        if ((*c >= '0' && *c <= '9') || *c == '-') {
            clean[o++] = *c;
        }
    }
    clean[o] = '\0';
    if (!clean[0]) {
        time_t now = time(NULL);
        struct tm tm;
        gmtime_r(&now, &tm);
        strftime(clean, sizeof(clean), "%Y%m%d-%H%M", &tm);
    }
    bool one = tid[0] != '\0';
    if (one && !kl_is_tid(tid)) {
        respond_error(fd, 400, "bad title ID");
        return;
    }
    if (one) {
        char kj[PATH_MAX], ver[48] = "", vclean[48];
        snprintf(kj, sizeof(kj), "%s/%s/kit.json", KL_KITS, tid);
        char *js = read_file(kj, 65536, NULL);
        if (js) {
            kl_json_string(js, "content_version", ver, sizeof(ver));
            free(js);
        }
        o = 0;
        for (const char *c = ver; *c && o + 1 < sizeof(vclean); c++) {
            if ((*c >= '0' && *c <= '9') || *c == '.') {
                vclean[o++] = *c;
            }
        }
        vclean[o] = '\0';
        snprintf(fname, sizeof(fname), "%s%s%s_%s.zip", tid, vclean[0] ? "_v" : "", vclean, clean);
    } else {
        snprintf(fname, sizeof(fname), "k-inj_all-kits_%s.zip", clean);
    }
    kl_zent_t *e = NULL;
    int n = 0;
    uint64_t size = 0;
    if (kl_backup_build(one ? tid : NULL, title_name, &e, &n, &size) != 0) {
        respond_error(fd, errno == ENOENT ? 404 : 500, errno == ENOENT ? "no kit for this title" : strerror(errno));
        return;
    }
    char head[512];
    int hl = snprintf(head, sizeof(head),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/zip\r\nContent-Length: %llu\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\nCache-Control: no-store\r\n"
                      "Connection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n",
                      (unsigned long long)size, fname);
    int sfd = fd;
    bool ok = put_sock(&sfd, head, (size_t)hl) && kl_backup_stream(e, n, put_sock, &sfd) == 0;
    kl_backup_free(e, n);
    kl_log(one ? tid : NULL, "web (%s): backup %s (%llu bytes, %d entries)%s", peer, fname,
           (unsigned long long)size, n, ok ? "" : " ABORTED (connection closed)");
}

/* ---------- error reports (report.c) ---------- */

/* GET /api/report_download?tid=<TID>: the newest finished report as a zip (what the tester saw,
 * POST /api/report_saw, is in it as what-you-saw.txt). */
static void handle_report_download(int fd, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "", dir[PATH_MAX], fname[96];
    query_get(q, "tid", tid, sizeof(tid));
    if (!kl_is_tid(tid)) {
        respond_error(fd, 400, "need tid=<TITLE ID>");
        return;
    }
    if (!kl_report_latest(tid, dir, sizeof(dir))) {
        respond_error(fd, 404, "no finished report for this title");
        return;
    }
    snprintf(fname, sizeof(fname), "k-inj-report_%s_%s.zip", tid, strrchr(dir, '/') + 1);
    kl_zent_t *e = NULL;
    int n = 0;
    uint64_t size = 0;
    if (kl_zip_tree(dir, 0, NULL, NULL, &e, &n, &size) != 0) {
        respond_error(fd, 500, strerror(errno));
        return;
    }
    char head[512];
    int hl = snprintf(head, sizeof(head),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/zip\r\nContent-Length: %llu\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\nCache-Control: no-store\r\n"
                      "Connection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n",
                      (unsigned long long)size, fname);
    int sfd = fd;
    bool ok = put_sock(&sfd, head, (size_t)hl) && kl_backup_stream(e, n, put_sock, &sfd) == 0;
    kl_backup_free(e, n);
    kl_log(tid, "web (%s): report downloaded: %s (%llu bytes)%s", peer, fname, (unsigned long long)size,
           ok ? "" : " ABORTED (connection closed)");
}

/* POST /api/report_saw?tid=<TID>, body = what the tester saw (plain text, at most 2,000 characters):
 * added to the newest report as what-you-saw.txt (masked like the rest). */
static void handle_report_saw(int fd, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "", dir[PATH_MAX], tmp[PATH_MAX], saw[PATH_MAX];
    query_get(q, "tid", tid, sizeof(tid));
    if (!kl_is_tid(tid) || !kl_report_latest(tid, dir, sizeof(dir))) {
        respond_error(fd, kl_is_tid(tid) ? 404 : 400, kl_is_tid(tid) ? "no finished report for this title" : "need tid=<TITLE ID>");
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s/.what-you-saw.tmp", dir);
    snprintf(saw, sizeof(saw), "%s/what-you-saw.txt", dir);
    if (body_to_file_max(fd, tmp, 2000) < 0) {
        unlink(tmp);
        return;
    }
    kl_mask_t m;
    kl_mask_init(&m);
    if (kl_mask_apply_file(&m, tmp) != 0 || rename(tmp, saw) != 0) {
        unlink(tmp);
        respond_error(fd, 500, strerror(errno));
        return;
    }
    kl_log(tid, "web (%s): what the tester saw was added to the report", peer);
    respond_json(fd, 200, "{\"ok\":true}");
}

/* POST /api/report_arm|report_cancel?tid=<TID> */
static void handle_report_post(int fd, const char *path, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "", msg[256], js[400];
    query_get(q, "tid", tid, sizeof(tid));
    bool arm = !strcmp(path, "/api/report_arm");
    int rc = arm ? kl_report_arm(tid, msg, sizeof(msg)) : kl_report_cancel(tid, msg, sizeof(msg));
    if (rc != 0) {
        respond_error(fd, 409, msg);
        return;
    }
    kl_log(tid, "web (%s): report %s", peer, arm ? "armed" : "cancelled");
    snprintf(js, sizeof(js), "{\"ok\":true}");
    respond_json(fd, 200, js);
}

static void handle_restore(int fd, const char *peer) {
    char zip[PATH_MAX], msg[1200];
    snprintf(zip, sizeof(zip), "%s/restore.zip", KL_ROOT);
    if (body_to_file_max(fd, zip, 512LL * 1024 * 1024) < 0) {
        return;
    }
    int rc = kl_restore_zip(zip, msg, sizeof(msg));
    unlink(zip);
    kl_log(NULL, "web (%s): restore from backup: %s%s", peer, rc ? "REFUSED: " : "", msg);
    buf_t b = {0};
    b_fmt(&b, "{\"ok\":%s,\"%s\":", rc ? "false" : "true", rc ? "error" : "message");
    b_str(&b, msg);
    b_put(&b, "}", 1);
    respond_json(fd, rc ? 409 : 200, b.oom ? "{\"ok\":false}" : b.p);
    free(b.p);
}

static void handle_post_locked(int fd, const char *path, const char *q, const char *peer);

/* Every page change runs under the kits lock, so it never interleaves with a build or a launch
 * building its mount source. Answers are small and fit the socket buffer. */
static void handle_post(int fd, const char *path, const char *q, const char *peer) {
    kl_kits_lock();
    handle_post_locked(fd, path, q, peer);
    kl_kits_unlock();
}

static void handle_post_locked(int fd, const char *path, const char *q, const char *peer) {
    char tid[TID_LEN + 2] = "";
    bool on = false;
    query_get(q, "tid", tid, sizeof(tid));

    if (!strcmp(path, "/api/enable") || !strcmp(path, "/api/lock")) {
        char kit[PATH_MAX];
        snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
        if (!kl_is_tid(tid) || !flag_value(q, &on)) {
            respond_error(fd, 400, "need tid=<TITLE ID> and on=0|1");
            return;
        }
        if (!kl_is_dir(kit)) {
            respond_error(fd, 404, "no kit for this title");
            return;
        }
        int rc;
        if (path[5] == 'e') {
            rc = kl_set_enabled(tid, on);
            if (!rc) {
                kl_log(tid, "web (%s): injection %s", peer, on ? "ENABLED" : "disabled");
            }
        } else {
            rc = kl_kit_set_locked(tid, on);
            if (!rc) {
                kl_log(tid, "web (%s): kit %s", peer, on ? "LOCKED" : "UNLOCKED; its files can be changed and it can be rebuilt");
            }
        }
        if (rc) {
            char msg[96];
            snprintf(msg, sizeof(msg), "failed: %s", strerror(errno));
            kl_log(tid, "web (%s): %s %s", peer, path + 5, msg);
            respond_error(fd, 500, msg);
            return;
        }
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/file")) {
        char name[NAME_MAX + 1] = "";
        query_get(q, "name", name, sizeof(name));
        if (!kl_is_tid(tid) || !name[0] || !flag_value(q, &on)) {
            respond_error(fd, 400, "need tid=<TITLE ID>, name=<file> and on=0|1");
            return;
        }
        if (kl_set_file(tid, name, on) != 0) {
            respond_error(fd, errno == ENOENT ? 404 : 500, errno == ENOENT ? "no such file in this kit" : strerror(errno));
            return;
        }
        kl_log(tid, "web (%s): kit file %s switched %s (from the next launch)", peer, name, on ? "ON" : "OFF");
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/label")) {
        char sha[72] = "", file[NAME_MAX + 1] = "", label[96] = "", note[480] = "";
        query_get(q, "sha", sha, sizeof(sha));
        query_get(q, "file", file, sizeof(file));
        query_get(q, "label", label, sizeof(label));
        bool has_note = query_get(q, "note", note, sizeof(note));
        if (!file[0] || strchr(file, ' ') || strchr(file, '/') || kl_build_set(sha, file, label, has_note ? note : NULL) != 0) {
            respond_error(fd, 400, "need sha=<sha256>, file=<name>, label and/or note");
            return;
        }
        kl_log(NULL, "web (%s): build %.12s named \"%s\"%s%s", peer, sha, label, has_note ? ", note: " : "", has_note ? note : "");
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/part_reset")) {
        char file[NAME_MAX + 1] = "", id[32] = "", msg[160];
        query_get(q, "file", file, sizeof(file));
        query_get(q, "id", id, sizeof(id));
        if (kl_part_reset(kl_part_find(id, file), msg, sizeof(msg)) != 0) {
            respond_error(fd, 409, msg);
            return;
        }
        kl_log(NULL, "web (%s): library %s reset to the bundled %s", peer, file, msg);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/part_apply")) {
        char file[NAME_MAX + 1] = "", id[32] = "", msg[160];
        query_get(q, "file", file, sizeof(file));
        query_get(q, "id", id, sizeof(id));
        if (apply_part(tid, kl_part_find(id, file), msg, sizeof(msg)) != 0) {
            respond_error(fd, 409, msg);
            return;
        }
        kl_log(tid, "web (%s): %s updated to the library build", peer, file);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/part_apply_all")) {
        /* every kit holding an older library build of file: unlocked ones are updated */
        char file[NAME_MAX + 1] = "", id[32] = "", msg[160], done[512] = "", skipped[512] = "";
        query_get(q, "file", file, sizeof(file));
        query_get(q, "id", id, sizeof(id));
        const kl_part_t *p = kl_part_find(id, file);
        if (!p) {
            respond_error(fd, 400, "not a library file");
            return;
        }
        tid_t *kits = NULL;
        int nk = list_tids(KL_KITS, &kits), nd = 0, ns = 0;
        for (int i = 0; i < nk; i++) {
            char lib[PATH_MAX], f[PATH_MAX], upd[128];
            kl_kit_fakelib(kits[i].tid, lib, sizeof(lib));
            DIR *d = opendir(lib);
            struct dirent *e;
            f[0] = '\0';
            while (d && (e = readdir(d))) {
                if (!strcasecmp(e->d_name, p->file)) {
                    snprintf(f, sizeof(f), "%s/%s", lib, e->d_name);
                }
            }
            if (d) {
                closedir(d);
            }
            struct stat st;
            if (!f[0] || stat(f, &st) != 0 || update_for(p->file, f, file_sha(f, &st), upd, sizeof(upd)) != p) {
                continue;   /* not an older build of THIS part */
            }
            char *list = kl_kit_locked(kits[i].tid) ? skipped : done;
            if (list == done && apply_part(kits[i].tid, p, msg, sizeof(msg)) != 0) {
                list = skipped;
            }
            size_t u = strlen(list);
            snprintf(list + u, 512 - u, "%s%s", u ? ", " : "", kits[i].tid);
            if (list == done) {
                nd++;
            } else {
                ns++;
            }
        }
        free(kits);
        kl_log(NULL, "web (%s): library %s applied: %d kit(s) updated (%s), %d not (%s; locked or in use)",
               peer, p->file, nd, done, ns, skipped);
        buf_t b = {0};
        b_fmt(&b, "{\"ok\":true,\"updated\":%d,\"skipped\":%d,\"skipped_list\":", nd, ns);
        b_str(&b, skipped);
        b_put(&b, "}", 1);
        respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
        free(b.p);
        return;
    }
    if (!strcmp(path, "/api/addpart")) {
        char id[16] = "", msg[160] = "";
        query_get(q, "part", id, sizeof(id));
        int n = kl_kit_add_part(tid, id, msg, sizeof(msg));
        if (n < 0) {
            respond_error(fd, 409, msg);
            return;
        }
        kl_log(tid, "web (%s): added bundled part %s (%d file(s))", peer, id, n);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/file_remove") || !strcmp(path, "/api/file_restore")) {
        char name[NAME_MAX + 1] = "", msg[160] = "";
        query_get(q, "name", name, sizeof(name));
        bool restore = !strcmp(path, "/api/file_restore");
        int rc = restore ? kl_kit_restore_file(tid, name, msg, sizeof(msg)) : kl_kit_remove_file(tid, name, msg, sizeof(msg));
        if (rc != 0) {
            respond_error(fd, 409, msg);
            return;
        }
        kl_log(tid, "web (%s): %s %s", peer, restore ? "restored" : "removed", name);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/measure")) {
        if (!flag_value(q, &on)) {
            respond_error(fd, 400, "need on=0|1");
            return;
        }
        int rc = 0;
        if (on && !kl_exists(KL_MEASURE_ON)) {
            kl_mkdirs(KL_MEASURE, 0777);
            int f = open(KL_MEASURE_ON, O_WRONLY | O_CREAT, 0666);
            rc = f < 0 ? -1 : close(f);
        } else if (!on && unlink(KL_MEASURE_ON) != 0 && errno != ENOENT) {
            rc = -1;
        }
        if (rc) {
            respond_error(fd, 500, strerror(errno));
            return;
        }
        kl_log(NULL, "web (%s): recording %s", peer, on ? "ON for the next game launches" : "off");
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/mark")) {
        char label[64] = "";
        query_get(q, "label", label, sizeof(label));
        if (kl_measure_mark(label) != 0) {
            respond_error(fd, 409, "no game is being recorded");
            return;
        }
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/run_delete")) {
        char id[48] = "";
        query_get(q, "id", id, sizeof(id));
        kl_measure_live_t lv;
        kl_measure_live(&lv);
        if (!run_id_ok(id) || (lv.active && !strcmp(lv.id, id))) {
            respond_error(fd, 400, "unknown or still recording");
            return;
        }
        static const char *ext[] = {"json", "csv", "marks", "threads"};
        for (size_t i = 0; i < 4; i++) {
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s.%s", KL_MEASURE, id, ext[i]);
            unlink(p);
        }
        kl_log(NULL, "web (%s): run %s deleted", peer, id);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/runs_delete_all")) {
        int gone = kl_runs_delete_all();
        if (gone < 0) {
            respond_error(fd, 500, "out of memory");
            return;
        }
        kl_log(NULL, "web (%s): all runs deleted (%d)", peer, gone);
        char js[48];
        snprintf(js, sizeof(js), "{\"ok\":true,\"deleted\":%d}", gone);
        respond_json(fd, 200, js);
        return;
    }
    if (!strcmp(path, "/api/log_clear")) {
        kl_log_clear();
        kl_log(NULL, "web (%s): log cleared", peer);
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/build")) {
        char msg[400];
        if (!kl_is_tid(tid)) {
            respond_error(fd, 400, "need tid=<TITLE ID>");
            return;
        }
        int rc = kl_kit_build(tid, true, msg, sizeof(msg));
        kl_log(tid, "web (%s): build kit: %s", peer, msg);
        if (rc < 0) {
            respond_error(fd, 409, msg);
            return;
        }
        buf_t b = {0};
        b_fmt(&b, "{\"ok\":true,\"queued\":%s,\"message\":", rc == 1 ? "true" : "false");
        b_str(&b, msg);
        b_put(&b, "}", 1);
        respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
        free(b.p);
        return;
    }
    if (!strcmp(path, "/api/kit_delete")) {
        char msg[200];
        if (!kl_is_tid(tid)) {
            respond_error(fd, 400, "need tid=<TITLE ID>");
            return;
        }
        int rc = kl_kit_delete(tid, msg, sizeof(msg));
        kl_log(tid, "web (%s): delete kit: %s", peer, msg);
        if (rc != 0) {
            respond_error(fd, 409, msg);
            return;
        }
        buf_t b = {0};
        b_fmt(&b, "{\"ok\":true,\"message\":");
        b_str(&b, msg);
        b_put(&b, "}", 1);
        respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
        free(b.p);
        return;
    }
    if (!strcmp(path, "/api/build_cancel")) {
        char flag[PATH_MAX];
        if (!kl_is_tid(tid)) {
            respond_error(fd, 400, "need tid=<TITLE ID>");
            return;
        }
        (void)flag;
        int had = kl_kit_cancel_build(tid);
        kl_log(tid, "web (%s): %s", peer, had & 2 ? "staged rebuild discarded; the current kit stays" : "queued kit build cancelled");
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/syslib")) {
        char file[80] = "", msg[200];
        query_get(q, "file", file, sizeof(file));
        int rc = kl_syslib_read_now(file, msg, sizeof(msg));
        kl_log(NULL, "web (%s): read console copy: %s", peer, msg);
        if (rc != 0) {
            respond_error(fd, 409, msg);
            return;
        }
        buf_t b = {0};
        b_fmt(&b, "{\"ok\":true,\"message\":");
        b_str(&b, msg);
        b_put(&b, "}", 1);
        respond_json(fd, 200, b.oom ? "{\"ok\":true}" : b.p);
        free(b.p);
        return;
    }
    if (!strcmp(path, "/api/createkit")) {
        char msg[160];
        if (!kl_is_tid(tid)) {
            respond_error(fd, 400, "need tid=<TITLE ID>");
            return;
        }
        if (kl_make_empty_kit(tid, msg, sizeof(msg)) != 0) {
            kl_log(tid, "web (%s): kit not created: %s", peer, msg);
            respond_error(fd, 409, msg);
            return;
        }
        respond_json(fd, 200, "{\"ok\":true}");
        return;
    }
    respond_error(fd, 404, "unknown action");
}

/* The end of the headers in the first n bytes (the console's libc has no memmem). */
static char *find_crlfcrlf(char *p, size_t n) {
    for (size_t i = 0; i + 4 <= n; i++) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
            return p + i;
        }
    }
    return NULL;
}

/* Set by POST /api/shutdown; web_main stops k-inj once the answer is out and the socket closed. */
static char g_stop_by[INET_ADDRSTRLEN + 1];

static void handle(int fd, const char *peer) {
    char *req = malloc(REQ_MAX + 1);
    if (!req) {
        return;
    }
    size_t n = 0;
    char *end = NULL;
    while (n < REQ_MAX) {
        ssize_t r = recv(fd, req + n, REQ_MAX - n, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        n += (size_t)r;
        req[n] = '\0';
        /* search the bytes received, not a C string: a zero byte must not hide the end of the headers */
        end = find_crlfcrlf(req, n);
        if (end) {
            break;
        }
        if (memchr(req, '\0', n)) {
            break;   /* zero bytes in a request line or headers: not HTTP; answered with 400 below */
        }
    }
    if (!end || memchr(req, '\0', (size_t)(end - req))) {
        if (n) {
            respond_text(fd, 400, "bad request\n");
        }
        free(req);
        return;
    }
    end[2] = '\0';   /* keep the last header's CRLF for header_get */

    char method[8] = "", target[1024] = "";
    if (sscanf(req, "%7s %1023s", method, target) != 2) {
        respond_text(fd, 400, "bad request\n");
        free(req);
        return;
    }
    const char *hdrs = strstr(req, "\r\n");
    hdrs = hdrs ? hdrs + 2 : "";
    char host[96];
    if (!host_ok(header_get(hdrs, "Host", host, sizeof(host)))) {
        respond_text(fd, 403, "open the page with the console's IP address\n");
        free(req);
        return;
    }
    char *q = strchr(target, '?');
    if (q) {
        *q++ = '\0';
    } else {
        q = "";
    }
    const char *path = target;

    if (!strcmp(method, "GET")) {
        if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
            respond(fd, 200, "text/html; charset=utf-8", kl_page_html, strlen(kl_page_html), NULL);
        } else if (!strcmp(path, "/api/status")) {
            buf_t b = {0};
            kl_kits_lock();      /* never a half-swapped kit mid-build (the answer is sent after) */
            kl_kits_reading(true);   /* a game launching meanwhile doesn't wait for the page */
            status_json(&b);
            kl_kits_unlock();
            if (b.oom) {
                respond_error(fd, 500, "out of memory");
            } else {
                respond_json(fd, 200, b.p);
            }
            free(b.p);
        } else if (!strcmp(path, "/api/loaded")) {
            /* what the game loaded on its last run (loaded.c) */
            char tid[16] = "", lp[PATH_MAX];
            query_get(q, "tid", tid, sizeof(tid));
            snprintf(lp, sizeof(lp), "%s/%s.json", KL_LOADED, tid);
            char *js = kl_is_tid(tid) ? read_file(lp, 512 * 1024, NULL) : NULL;
            respond_json(fd, 200, js ? js : "{\"none\":true}");
            free(js);
        } else if (!strcmp(path, "/api/needs")) {
            /* why each kit file is needed (needs.c) */
            char tid[16] = "";
            query_get(q, "tid", tid, sizeof(tid));
            if (!kl_is_tid(tid)) {
                respond_error(fd, 400, "need tid=<TITLE ID>");
            } else {
                kl_kits_lock();
                kl_kits_reading(true);
                char *js = kl_needs_json(tid);
                kl_kits_unlock();
                if (js) {
                    respond_json(fd, 200, js);
                } else {
                    respond_error(fd, 500, "out of memory");
                }
                free(js);
            }
        } else if (!strcmp(path, "/api/measure")) {
            buf_t b = {0};
            measure_json(&b);
            if (b.oom) {
                respond_error(fd, 500, "out of memory");
            } else {
                respond_json(fd, 200, b.p);
            }
            free(b.p);
        } else if (!strcmp(path, "/api/storage")) {
            char js[512];
            kl_storage_json(js, sizeof(js));
            respond_json(fd, 200, js);
        } else if (!strcmp(path, "/api/backup")) {
            handle_backup(fd, q, peer);
        } else if (!strcmp(path, "/api/run")) {
            handle_run_file(fd, q);
        } else if (!strcmp(path, "/api/log")) {
            handle_log(fd, q);
        } else if (!strcmp(path, "/api/report")) {
            char tid[16] = "";
            query_get(q, "tid", tid, sizeof(tid));
            char *js = kl_is_tid(tid) ? kl_report_status_json(tid) : NULL;
            if (js) {
                respond_json(fd, 200, js);
            } else {
                respond_error(fd, kl_is_tid(tid) ? 500 : 400, kl_is_tid(tid) ? "out of memory" : "need tid=<TITLE ID>");
            }
            free(js);
        } else if (!strcmp(path, "/api/reports")) {
            char *js = kl_reports_json();
            if (js) {
                respond_json(fd, 200, js);
            } else {
                respond_error(fd, 500, "out of memory");
            }
            free(js);
        } else if (!strcmp(path, "/api/report_download")) {
            handle_report_download(fd, q, peer);
        } else if (!strncmp(path, "/icon/", 6)) {
            handle_icon(fd, path + 6);
        } else if (!strcmp(path, "/favicon.ico")) {
            respond_text(fd, 204, "");
        } else {
            respond_text(fd, 404, "not found\n");
        }
    } else if (!strcmp(method, "POST")) {
        /* A custom header cannot be sent cross-site without a CORS preflight, which is never answered. */
        char x[8];
        if (!header_get(hdrs, "X-KInj", x, sizeof(x)) || strcmp(x, "1")) {
            respond_error(fd, 403, "missing X-KInj header");
        } else if (!strcmp(path, "/api/shutdown")) {
            /* Not under the kits lock: the stop takes it itself, after the mounts are frozen. */
            kl_log(NULL, "web (%s): stop asked from the control page", peer);
            respond_json(fd, 200, "{\"ok\":true}");
            snprintf(g_stop_by, sizeof(g_stop_by), "%s", peer);
        } else if (!strcmp(path, "/api/report_arm") || !strcmp(path, "/api/report_cancel")) {
            /* not under the kits lock: a report only reads kits, later, on its own thread */
            handle_report_post(fd, path, q, peer);
        } else if (!strcmp(path, "/api/report_saw")) {
            char cl[24];
            g_body = end + 4;
            g_body_have = n - (size_t)(end + 4 - req);
            g_body_len = header_get(hdrs, "Content-Length", cl, sizeof(cl)) ? strtoll(cl, NULL, 10) : -1;
            handle_report_saw(fd, q, peer);
        } else if (!strcmp(path, "/api/restore")) {
            char cl[24];
            g_body = end + 4;
            g_body_have = n - (size_t)(end + 4 - req);
            g_body_len = header_get(hdrs, "Content-Length", cl, sizeof(cl)) ? strtoll(cl, NULL, 10) : -1;
            handle_restore(fd, peer);
        } else if (!strcmp(path, "/api/upload") || !strcmp(path, "/api/part_upload")) {
            char cl[24];
            g_body = end + 4;
            g_body_have = n - (size_t)(end + 4 - req);
            g_body_len = header_get(hdrs, "Content-Length", cl, sizeof(cl)) ? strtoll(cl, NULL, 10) : -1;
            if (path[5] == 'u') {
                handle_upload(fd, q, peer);
            } else {
                handle_part_upload(fd, q, peer);
            }
        } else {
            handle_post(fd, path, q, peer);
        }
    } else {
        respond_text(fd, 405, "method not allowed\n");
    }
    free(req);
}

/* The listening socket on KL_WEB_PORT, or -1 with errno set. */
static int open_listener(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(KL_WEB_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(s, 8) == 0) {
        return s;
    }
    int err = errno;
    close(s);
    errno = err;
    return -1;
}

/* Opens the port, retrying until it works: 5 s apart, then once a minute. After rest mode the
 * console's network can come back slowly, so the page never gives up for good. reopen: the page
 * had been up and its socket failed. */
static int listen_until_open(bool reopen) {
    uint64_t t0 = kl_now_ms();
    bool told = false;
    for (int attempt = 0;; attempt++) {
        int s = open_listener();
        if (s >= 0) {
            if (attempt) {
                kl_log(NULL, "web: port %d open after %llu s", KL_WEB_PORT,
                       (unsigned long long)((kl_now_ms() - t0) / 1000));
            }
            return s;
        }
        int err = errno;
        if (attempt == 0) {
            kl_log(NULL, "web: port %d not open (errno=%d); retrying", KL_WEB_PORT, err);
        } else if (attempt == 12) {
            kl_log(NULL, "web: port %d still not open (errno=%d); retrying once a minute", KL_WEB_PORT, err);
            if (!reopen && !told) {
                kl_notify(KL_NAME ": control page can't open port %d yet; still trying", KL_WEB_PORT);
                told = true;
            }
        } else if (attempt > 12 && attempt % 30 == 0) {
            kl_log(NULL, "web: port %d still not open after %llu min (errno=%d)", KL_WEB_PORT,
                   (unsigned long long)((kl_now_ms() - t0) / 60000), err);
        }
        sleep(attempt < 12 ? 5 : 60);
    }
}

static void *web_main(void *arg) {
    (void)arg;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), KL_PROC_NAME);
#endif
    int s = listen_until_open(false);
    kl_log(NULL, "web: control page on port %d", KL_WEB_PORT);

    int quick_fails = 0;
    uint64_t opened = kl_now_ms();
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(s, (struct sockaddr *)&peer, &pl);
        if (c < 0) {
            int err = errno;
            if (err == EINTR || err == ECONNABORTED) {
                continue;
            }
            /* The socket is broken (seen after rest mode): build a new one. A socket that fails again
             * straight away waits longer each time, so a dead network doesn't spin. */
            close(s);
            quick_fails = kl_now_ms() - opened < 10000 ? quick_fails + 1 : 0;
            kl_log(NULL, "web: accept failed errno=%d; reopening port %d", err, KL_WEB_PORT);
            sleep(quick_fails < 6 ? (unsigned)(1 << quick_fails) : 60);
            s = listen_until_open(true);
            opened = kl_now_ms();
            kl_log(NULL, "web: control page back on port %d", KL_WEB_PORT);
            continue;
        }
        quick_fails = 0;
        struct timeval tv = {5, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        handle(c, ip);
        close(c);
        if (g_stop_by[0]) {
            char why[64];
            snprintf(why, sizeof(why), "power button on the control page (%s)", g_stop_by);
            close(s);   /* no more requests while stopping */
            kl_shut_down(why, true);
        }
    }
    return NULL;
}

void kl_web_start(void) {
    g_started = kl_now_ms();
    if (kl_exists(KL_NOWEB)) {
        kl_log(NULL, "web: NOWEB file present; control page off");
        return;
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 1024 * 1024);   /* deep call chains (swap -> keep original -> copy) */
    int rc = pthread_create(&t, &at, web_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        kl_log(NULL, "web: thread start failed (%d); control page off", rc);
    }
}
