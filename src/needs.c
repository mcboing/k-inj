/* k-inj: where a game's own files are, and why each kit file is needed.
 *
 * Game files, in Kraken Mount's (and ShadowMountPlus's) order:
 *   - a backport folder: <root>/backports/<TID>* in /data/homebrew, /data/etaHEN/games, the
 *     extended drives' and USB drives' homebrew folders;
 *   - the installed game's own files: /system_ex/app/<TID> (the system mounts it around a launch),
 *     else the running game's sandbox /app0.
 * The kit is built from the backport's fakelib2 or fakelib, else the installed game's.
 *
 * The report: every function the game (eboot.bin, its sce_module files) and the kit's files import,
 * grouped by the module they come from, checked against what each kit file exports and against
 * what the console's own copy exports (syslib cache: read from memory where some process has the
 * console copy loaded, or loaded into k-inj without starting it when asked).
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define MAX_IMPORTERS 96
#define MAX_PIDS      512
#define MAX_PMODS     512
#define MAX_SHOWN     40      /* missing NIDs listed per library */

/* ---------- small JSON builder ---------- */

typedef struct { char *p; size_t n, cap; bool oom; } jb_t;

static void jb_put(jb_t *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 8192;
        while (cap < b->n + n + 1) cap *= 2;
        char *q = realloc(b->p, cap);
        if (!q) { b->oom = true; return; }
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void jb_fmt(jb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jb_fmt(jb_t *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) jb_put(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

static void jb_str(jb_t *b, const char *s) {
    jb_put(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') { char e[2] = {'\\', (char)*p}; jb_put(b, e, 2); }
        else if (*p < 0x20 || *p >= 0x7f) jb_fmt(b, "\\u%04x", *p < 0x7f ? *p : 0xfffd);
        else jb_put(b, (const char *)p, 1);
    }
    jb_put(b, "\"", 1);
}

/* ---------- where the game's files are ---------- */

static bool find_backport(const char *root, const char *tid, char *out, size_t len) {
    static const char *names[] = {"backports", "Backports"};
    for (size_t k = 0; k < 2; k++) {
        char dir[PATH_MAX], exact[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/%s", root, names[k]);
        snprintf(exact, sizeof(exact), "%s/%s", dir, tid);
        if (kl_is_dir(exact)) {
            snprintf(out, len, "%s", exact);
            return true;
        }
        DIR *d = opendir(dir);
        if (!d) continue;
        char best[NAME_MAX + 1] = "";
        struct dirent *e;
        while ((e = readdir(d))) {
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
            if (!strncmp(e->d_name, tid, TID_LEN) && kl_is_dir(p) && (!best[0] || strcmp(e->d_name, best) < 0)) {
                snprintf(best, sizeof(best), "%s", e->d_name);
            }
        }
        closedir(d);
        if (best[0]) {
            snprintf(out, len, "%s/%s", dir, best);
            return true;
        }
    }
    return false;
}

static bool has_file(const char *dir, const char *name) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return dir[0] && kl_is_file(p);
}

void kl_game_find(const char *tid, kl_game_t *g) {
    memset(g, 0, sizeof(*g));
    static const char *roots[] = {
        "/data/homebrew", "/data/etaHEN/games", "/mnt/ext0/homebrew", "/mnt/ext1/homebrew",
        "/mnt/usb0/homebrew", "/mnt/usb1/homebrew", "/mnt/usb2/homebrew", "/mnt/usb3/homebrew",
        "/mnt/usb4/homebrew", "/mnt/usb5/homebrew", "/mnt/usb6/homebrew", "/mnt/usb7/homebrew",
    };
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]) && !g->backport[0]; i++) {
        char root[PATH_MAX];
        snprintf(root, sizeof(root), "%s%s", KL_PREFIX, roots[i]);
        find_backport(root, tid, g->backport, sizeof(g->backport));
    }
    char app[PATH_MAX];
    snprintf(app, sizeof(app), "%s/%s", KL_SYSTEM_APP, tid);
    if (has_file(app, "eboot.bin")) {
        snprintf(g->app, sizeof(g->app), "%s", app);
    } else {
        char sb[PATH_MAX];
        snprintf(sb, sizeof(sb), "%s%s", KL_PREFIX, SANDBOX_ROOT);
        DIR *d = opendir(sb);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            char a0[PATH_MAX];
            snprintf(a0, sizeof(a0), "%s/%s/app0", sb, e->d_name);
            if (!strncmp(e->d_name, tid, TID_LEN) && e->d_name[TID_LEN] == '_' && has_file(a0, "eboot.bin")) {
                snprintf(g->app, sizeof(g->app), "%s", a0);
                break;
            }
        }
        if (d) closedir(d);
    }
    const char *bases[] = {g->backport, g->app};
    for (int i = 0; i < 2 && !g->libdir[0]; i++) {
        static const char *libs[] = {"fakelib2", "fakelib"};
        for (int k = 0; k < 2 && bases[i][0]; k++) {
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s", bases[i], libs[k]);
            if (kl_dir_has_files(p)) {
                snprintf(g->libdir, sizeof(g->libdir), "%s", p);
                break;
            }
        }
    }
    for (int i = 0; i < 2 && !g->eboot[0]; i++) {
        if (has_file(bases[i], "eboot.bin")) {
            snprintf(g->eboot, sizeof(g->eboot), "%s/eboot.bin", bases[i]);
        }
    }
    g->dlc_ini = has_file(g->backport, "dlc_emu.ini") || has_file(g->app, "dlc_emu.ini");
}

bool kl_imports_module(const char *path, const char *module) {
    kl_dyn_t d;
    if (kl_dyn_read(path, &d) != 0) return false;
    bool yes = false;
    for (int i = 0; i < d.nimp && !yes; i++) {
        yes = !strcmp(kl_dyn_modname(&d, d.imp[i].mod), module);
    }
    kl_dyn_free(&d);
    return yes;
}

/* ---------- the console copy's exports (syslib cache) ---------- */

/* Stamp of the console's file: a cache entry holds only while the file is unchanged. */
static bool sys_stamp(const char *file, long long *size, long long *mtime) {
    char p[PATH_MAX];
    struct stat st;
    snprintf(p, sizeof(p), "%s/%s", KL_SYSTEM_LIB, file);
    if (stat(p, &st) != 0) return false;
    *size = (long long)st.st_size;
    *mtime = (long long)st.st_mtime;
    return true;
}

static bool safe_name(const char *f) {
    return f && f[0] && f[0] != '.' && !strchr(f, '/') && strlen(f) < 64;
}

void kl_syslib_put(const char *file, char (*nids)[12], int n, const char *src) {
    long long sz, mt;
    if (!safe_name(file) || !sys_stamp(file, &sz, &mt)) return;
    kl_mkdirs(KL_SYSLIB, 0777);
    char p[PATH_MAX], tmp[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", KL_SYSLIB, file);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "k-inj-syslib 1 %lld %lld %s\n", sz, mt, src);
    for (int i = 0; i < n; i++) fprintf(f, "%.11s\n", nids[i]);
    bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (ok && rename(tmp, p) == 0) {
        kl_log(NULL, "console copy of %s: %d exported functions recorded (%s)", file, n, src);
    } else {
        unlink(tmp);
    }
}

static int cache_get(const char *file, char (**nids)[12], int *n, char *src, size_t srclen) {
    long long sz, mt, csz = -1, cmt = -1;
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", KL_SYSLIB, file);
    FILE *f = safe_name(file) && sys_stamp(file, &sz, &mt) ? fopen(p, "r") : NULL;
    if (!f) return -1;
    char line[512];
    char s[400] = "";
    if (!fgets(line, sizeof(line), f) || sscanf(line, "k-inj-syslib 1 %lld %lld %399[^\n]", &csz, &cmt, s) < 2 ||
        csz != sz || cmt != mt) {
        fclose(f);
        return -1;
    }
    int cap = 256, k = 0;
    char (*v)[12] = malloc((size_t)cap * sizeof(*v));
    while (v && fgets(line, sizeof(line), f)) {
        if (strlen(line) < 11) continue;
        if (k == cap) {
            char (*w)[12] = realloc(v, (size_t)cap * 2 * sizeof(*v));
            if (!w) { free(v); v = NULL; break; }
            v = w;
            cap *= 2;
        }
        memcpy(v[k], line, 11);
        v[k][11] = '\0';
        k++;
    }
    fclose(f);
    if (!v) return -1;
    *nids = v;
    *n = k;
    if (src) snprintf(src, srclen, "%s", s);
    return 0;
}

/* One pass over every process for the console copies of want[]: a module loaded from the system's
 * own library folder is the console copy (games load it through their sandbox, where a kit could
 * cover it, so only system paths count). */
static void syslib_scan(char (*want)[64], int nw) {
    if (nw <= 0) return;
    pid_t *pids = malloc(MAX_PIDS * sizeof(pid_t));
    kl_pmod_t *m = malloc(MAX_PMODS * sizeof(kl_pmod_t));
    bool *done = calloc((size_t)nw, sizeof(bool));
    int np = pids ? kl_all_pids(pids, MAX_PIDS) : -1;
    int left = nw;
    for (int i = 0; m && done && i < np && left > 0; i++) {
        if (pids[i] == getpid() || pids[i] <= 0) continue;
        int n = kl_proc_modules(pids[i], m, MAX_PMODS);
        for (int j = 0; j < n && left > 0; j++) {
            const char *b = strrchr(m[j].path, '/');
            if (!b || strncmp(m[j].path, "/system/common/lib/", 19) || strchr(m[j].path + 19, '/')) continue;
            b++;
            for (int w = 0; w < nw; w++) {
                if (done[w] || strcasecmp(want[w], b)) continue;
                char (*nids)[12] = NULL;
                int k = 0;
                if (kl_proc_exports(pids[i], m[j].handle, &nids, &k) == 0 && k > 0) {
                    char src[96];
                    snprintf(src, sizeof(src), "read from system process %d", (int)pids[i]);
                    kl_syslib_put(want[w], nids, k, src);
                    done[w] = true;
                    left--;
                }
                free(nids);
            }
        }
    }
    free(pids);
    free(m);
    free(done);
}

int kl_syslib_cached(const char *file, char (**nids)[12], int *n, char *src, size_t srclen) {
    *nids = NULL;
    *n = 0;
    return cache_get(file, nids, n, src, srclen);
}

int kl_syslib_get(const char *file, char (**nids)[12], int *n, char *src, size_t srclen) {
    *nids = NULL;
    *n = 0;
    if (cache_get(file, nids, n, src, srclen) == 0) return 0;
    char want[1][64];
    snprintf(want[0], sizeof(want[0]), "%s", file);
    syslib_scan(want, 1);
    return cache_get(file, nids, n, src, srclen);
}

int kl_syslib_read_now(const char *file, char *msg, size_t len) {
    char p[PATH_MAX];
    if (!safe_name(file)) {
        snprintf(msg, len, "not a library file name");
        return -1;
    }
    snprintf(p, sizeof(p), "%s/%s", KL_SYSTEM_LIB, file);
    if (!kl_is_file(p)) {
        snprintf(msg, len, "the console has no %s", file);
        return -1;
    }
    unsigned h = 0;
    if (kl_sys_load(p, &h) != 0) {
        snprintf(msg, len, "the console would not load %s for reading (errno %d)", file, errno);
        kl_log(NULL, "console copy of %s: load for reading refused errno=%d", file, errno);
        return -1;
    }
    char (*nids)[12] = NULL;
    int n = 0;
    int rc = kl_proc_exports(getpid(), h, &nids, &n);
    kl_sys_unload(h);
    if (rc != 0 || n <= 0) {
        free(nids);
        snprintf(msg, len, "loaded %s but could not read its exports (%s; details in the log)", file, rc ? strerror(errno) : "none found");
        return -1;
    }
    kl_syslib_put(file, nids, n, "read by k-inj, loaded without starting");
    free(nids);
    snprintf(msg, len, "%s: %d exported functions read from the console's copy", file, n);
    return 0;
}

static bool sys_has(const char *file) {
    long long sz, mt;
    return sys_stamp(file, &sz, &mt);
}

/* ---------- the report ---------- */

typedef struct {
    char name[NAME_MAX + 1];
    char path[PATH_MAX];
    char kind[8];             /* game, kit */
    bool on;                  /* kit file switched on */
    int  nimp;
    char why[72];
    bool cached;              /* imports come from the saved copy, not the file */
    kl_dyn_t dyn;
} who_t;

typedef struct { char mod[48]; char nid[12]; short who; } need_t;

static int cmp_need(const void *a, const void *b) {
    const need_t *x = a, *y = b;
    int c = strcasecmp(x->mod, y->mod);
    if (c) return c;
    c = memcmp(x->nid, y->nid, 11);
    return c ? c : x->who - y->who;
}

static bool in_sorted(char (*v)[12], int n, const char *nid) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = memcmp(v[mid], nid, 11);
        if (!c) return true;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return false;
}

static void add_dir(who_t *w, int *nw, const char *dir, const char *kind) {
    DIR *d = dir[0] ? opendir(dir) : NULL;
    struct dirent *e;
    while (d && (e = readdir(d)) && *nw < MAX_IMPORTERS) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.' || l < 5 || (strcasecmp(e->d_name + l - 4, ".prx") && (l < 6 || strcasecmp(e->d_name + l - 5, ".sprx")))) continue;
        bool dup = false;
        for (int i = 0; i < *nw; i++) dup |= !strcasecmp(w[i].name, e->d_name) && !strcmp(w[i].kind, kind);
        if (dup) continue;
        who_t *x = &w[(*nw)++];
        memset(x, 0, sizeof(*x));
        snprintf(x->name, sizeof(x->name), "%s", e->d_name);
        snprintf(x->path, sizeof(x->path), "%s/%s", dir, e->d_name);
        snprintf(x->kind, sizeof(x->kind), "%s", kind);
        x->on = true;
    }
    if (d) closedir(d);
}

/* ---------- the game's imports, kept for when its files are not readable ----------
 * loaded/<TID>.imports:
 *   k-inj-imports 1 <unix time> <eboot path>
 *   W <imports> <name>            one per game file (eboot.bin, sce_module files)
 *   I <file index> <module> <NID> one per imported function */
static void game_files(const kl_game_t *g, who_t *w, int *nw) {
    if (g->eboot[0]) {
        snprintf(w[0].name, sizeof(w[0].name), "eboot.bin");
        snprintf(w[0].path, sizeof(w[0].path), "%s", g->eboot);
        snprintf(w[0].kind, sizeof(w[0].kind), "game");
        w[0].on = true;
        *nw = 1;
    }
    char sm[PATH_MAX];
    if (g->backport[0]) { snprintf(sm, sizeof(sm), "%s/sce_module", g->backport); add_dir(w, nw, sm, "game"); }
    if (g->app[0]) { snprintf(sm, sizeof(sm), "%s/sce_module", g->app); add_dir(w, nw, sm, "game"); }
}

void kl_needs_save_game(const char *tid) {
    kl_game_t g;
    kl_game_find(tid, &g);
    if (!g.eboot[0]) return;
    who_t *w = calloc(MAX_IMPORTERS, sizeof(who_t));
    if (!w) return;
    int nw = 0;
    game_files(&g, w, &nw);
    kl_mkdirs(KL_LOADED, 0777);
    char p[PATH_MAX], tmp[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s.imports", KL_LOADED, tid);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    int total = 0;
    if (f) {
        fprintf(f, "k-inj-imports 1 %lld %s\n", (long long)time(NULL), g.eboot);
        int wi = 0;   /* index among the files written */
        for (int i = 0; i < nw; i++) {
            if (kl_dyn_read(w[i].path, &w[i].dyn) != 0) {
                if (i == 0) break;   /* no eboot imports: keep the old copy */
                continue;
            }
            fprintf(f, "W %d %s\n", w[i].dyn.nimp, w[i].name);
            for (int k = 0; k < w[i].dyn.nimp; k++) {
                fprintf(f, "I %d %s %.11s\n", wi, kl_dyn_modname(&w[i].dyn, w[i].dyn.imp[k].mod), w[i].dyn.imp[k].nid);
            }
            total += w[i].dyn.nimp;
            wi++;
        }
        bool ok = total > 0 && fflush(f) == 0;
        ok = fclose(f) == 0 && ok;
        if (ok && rename(tmp, p) == 0) {
            kl_log(tid, "game imports saved: %d functions from %d file(s), for Why each file is needed", total, nw);
        } else {
            unlink(tmp);
        }
    }
    for (int i = 0; i < nw; i++) kl_dyn_free(&w[i].dyn);
    free(w);
}

/* What the last run's loaded/<TID>.json says about a file: "kit", "console", "" (not seen), NULL (no record). */
static const char *loaded_from(const char *lj, const char *file) {
    if (!lj) return NULL;
    char key[NAME_MAX + 16];
    snprintf(key, sizeof(key), "\"name\": \"%s\"", file);
    const char *p = strstr(lj, key);
    if (!p) return "";
    const char *f = strstr(p, "\"from\": \"");
    if (!f) return "";
    f += 9;
    if (!strncmp(f, "kit\"", 4)) return "kit";
    if (!strncmp(f, "console\"", 8)) return "console";
    if (!strncmp(f, "game\"", 5)) return "game";
    return "system";
}

static char *read_small(const char *path, size_t max) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    char *b = malloc(max + 1);
    ssize_t n = b ? read(fd, b, max) : -1;
    close(fd);
    if (n <= 0) { free(b); return NULL; }
    b[n] = '\0';
    return b;
}

char *kl_needs_json(const char *tid) {
    kl_game_t g;
    kl_game_find(tid, &g);
    who_t *w = calloc(MAX_IMPORTERS, sizeof(who_t));
    need_t *nd = NULL;
    size_t nn = 0, ncap = 0;
    jb_t b = {0};
    if (!w) return NULL;
    int nw = 0;
    game_files(&g, w, &nw);
    if (g.eboot[0]) {
        kl_needs_save_game(tid);   /* readable now: keep a copy for later */
    }
    /* not readable now: the imports saved the last time they were */
    long long saved_at = 0;
    char ip[PATH_MAX];
    snprintf(ip, sizeof(ip), "%s/%s.imports", KL_LOADED, tid);
    FILE *imf = !g.eboot[0] ? fopen(ip, "r") : NULL;
    if (imf) {
        char line[512];
        int base = nw;
        if (fgets(line, sizeof(line), imf) && sscanf(line, "k-inj-imports 1 %lld", &saved_at) == 1) {
            while (fgets(line, sizeof(line), imf)) {
                line[strcspn(line, "\r\n")] = '\0';
                int a;
                char m[64], n[16];
                if (line[0] == 'W' && nw < MAX_IMPORTERS && sscanf(line, "W %d", &a) == 1 && strchr(line + 2, ' ')) {
                    who_t *x = &w[nw++];
                    memset(x, 0, sizeof(*x));
                    snprintf(x->name, sizeof(x->name), "%s", strchr(line + 2, ' ') + 1);
                    snprintf(x->kind, sizeof(x->kind), "game");
                    x->on = x->cached = true;
                    x->nimp = a;
                } else if (line[0] == 'I' && sscanf(line, "I %d %63s %15s", &a, m, n) == 3 && a >= 0 && base + a < nw &&
                           strlen(n) == 11) {
                    if (nn == ncap) {
                        size_t cap = ncap ? ncap * 2 : 4096;
                        need_t *q = realloc(nd, cap * sizeof(*nd));
                        if (!q) break;
                        nd = q;
                        ncap = cap;
                    }
                    snprintf(nd[nn].mod, sizeof(nd[nn].mod), "%s", m);
                    memcpy(nd[nn].nid, n, 12);
                    nd[nn].who = (short)(base + a);
                    nn++;
                }
            }
        }
        fclose(imf);
        if (nw == base) saved_at = 0;
    }
    int first_kit = nw;
    char lib[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    add_dir(w, &nw, lib, "kit");
    for (int i = first_kit; i < nw; i++) w[i].on = !kl_file_off(tid, w[i].name);

    for (int i = 0; i < nw; i++) {
        if (w[i].cached) continue;
        if (kl_dyn_read(w[i].path, &w[i].dyn) != 0) {
            snprintf(w[i].why, sizeof(w[i].why), "%s", w[i].dyn.why);
            continue;
        }
        w[i].nimp = w[i].dyn.nimp;
        for (int k = 0; k < w[i].dyn.nimp; k++) {
            if (nn == ncap) {
                size_t cap = ncap ? ncap * 2 : 4096;
                need_t *q = realloc(nd, cap * sizeof(*nd));
                if (!q) goto oom;
                nd = q;
                ncap = cap;
            }
            snprintf(nd[nn].mod, sizeof(nd[nn].mod), "%s", kl_dyn_modname(&w[i].dyn, w[i].dyn.imp[k].mod));
            memcpy(nd[nn].nid, w[i].dyn.imp[k].nid, 12);
            nd[nn].who = (short)i;
            nn++;
        }
    }
    if (nn) qsort(nd, nn, sizeof(*nd), cmp_need);

    /* modules the game side imports from, and the kit files: one pass for every unknown console copy */
    char (*want)[64] = calloc(256, 64);
    int nwant = 0;
    for (int i = first_kit; want && i < nw && nwant < 256; i++) {
        char (*v)[12] = NULL;
        int k = 0;
        if (cache_get(w[i].name, &v, &k, NULL, 0) != 0) snprintf(want[nwant++], 64, "%s", w[i].name);
        free(v);
    }
    syslib_scan(want, nwant);
    free(want);

    char lpath[PATH_MAX];
    snprintf(lpath, sizeof(lpath), "%s/%s.json", KL_LOADED, tid);
    char *lj = read_small(lpath, 256 * 1024);

    jb_fmt(&b, "{\"tid\":\"%s\",\"game\":{\"backport\":", tid);
    jb_str(&b, g.backport);
    jb_put(&b, ",\"app\":", 7);
    jb_str(&b, g.app);
    jb_put(&b, ",\"eboot\":", 9);
    jb_str(&b, g.eboot);
    jb_fmt(&b, ",\"saved_at\":%lld,\"last_run\":%s},\"importers\":[", saved_at, lj ? "true" : "false");
    for (int i = 0; i < nw; i++) {
        jb_fmt(&b, "%s{\"name\":", i ? "," : "");
        jb_str(&b, w[i].name);
        jb_fmt(&b, ",\"kind\":\"%s\",\"imports\":%d,\"why\":", w[i].kind, w[i].nimp);
        jb_str(&b, w[i].why);
        jb_put(&b, "}", 1);
    }
    jb_put(&b, "],\"files\":[", 11);
    bool game_read = (g.eboot[0] && !w[0].why[0]) || saved_at > 0;
    for (int i = first_kit; i < nw; i++) {
        who_t *x = &w[i];
        char modname[64];
        if (x->dyn.module[0]) snprintf(modname, sizeof(modname), "%s", x->dyn.module);
        else {
            snprintf(modname, sizeof(modname), "%s", x->name);
            char *dot = strrchr(modname, '.');
            if (dot) *dot = '\0';
        }
        /* everything imported from this module by anyone but itself, unique NIDs */
        int need = 0, kit_missing = 0, con_missing = 0;
        int per[MAX_IMPORTERS] = {0};
        char shown_k[MAX_SHOWN][12], shown_c[MAX_SHOWN][12];
        int nsk = 0, nsc = 0;
        char (*cv)[12] = NULL;
        int cn = 0;
        char csrc[400] = "";
        bool con_known = cache_get(x->name, &cv, &cn, csrc, sizeof(csrc)) == 0;
        const char *last = NULL;
        for (size_t k = 0; k < nn; k++) {
            if (strcasecmp(nd[k].mod, modname) || nd[k].who == i) continue;
            per[nd[k].who]++;
            if (last && !memcmp(last, nd[k].nid, 11)) continue;
            last = nd[k].nid;
            need++;
            if (!x->why[0] && !kl_dyn_exports(&x->dyn, nd[k].nid)) {
                if (nsk < MAX_SHOWN) memcpy(shown_k[nsk++], nd[k].nid, 12);
                kit_missing++;
            }
            if (con_known && !in_sorted(cv, cn, nd[k].nid)) {
                if (nsc < MAX_SHOWN) memcpy(shown_c[nsc++], nd[k].nid, 12);
                con_missing++;
            }
        }
        bool emu = kl_part_by_file(x->name) != NULL;
        const char *status, *verdict;
        char vbuf[400];
        if (x->why[0]) {
            status = "unknown";
            snprintf(vbuf, sizeof(vbuf), "This file could not be read (%s).", x->why);
            verdict = vbuf;
        } else if (need == 0) {
            status = game_read ? "unused" : "unknown";
            verdict = game_read
                ? "Nothing the game or the other kit files import comes from this file. The game may still load it by name: see what the game loaded."
                : "Not imported by the other kit files. The game's own files were not readable, so what the game imports is unknown: check again while the game runs, or after it was started once.";
        } else if (kit_missing) {
            status = "broken";
            snprintf(vbuf, sizeof(vbuf), "This file lacks %d of the %d function(s) imported from it: the game may fail to start with it.", kit_missing, need);
            verdict = vbuf;
        } else if (!con_known && !sys_has(x->name)) {
            status = "needed";
            verdict = "Needed: the console has no copy of this library.";
        } else if (!con_known) {
            status = "unknown";
            verdict = "The console's copy has not been read yet: press Read console copy, or run the game once with this file switched off.";
        } else if (con_missing) {
            status = "needed";
            snprintf(vbuf, sizeof(vbuf), "Needed: the console's copy lacks %d of the %d function(s) imported from it.", con_missing, need);
            verdict = vbuf;
        } else if (emu) {
            /* An emulator mirrors the console's whole interface on purpose: matching functions say nothing
             * about whether it is needed. Its reason to exist is what it does instead. */
            const kl_part_t *pt = kl_part_by_file(x->name);
            status = "emulator";
            if (pt && !strcmp(pt->id, "playgo")) {
                verdict = "Emulator: fake packages install no PlayGo data, so a game that asks PlayGo about its chunks can get no proper answer from the console's own copy; the stub answers instead. Some games need it, others run on the console's copy: a run with this file switched off shows which. (The console's copy has the same functions, as every emulator does by design.)";
            } else if (pt && !strcmp(pt->id, "ampr")) {
                verdict = "Emulator: replaces the console's Ampr with one that reads the game's files directly. The console's copy has every function the game imports; whether the console's own Ampr works for this game is shown only by a run with this file switched off.";
            } else if (pt && !strcmp(pt->id, "dlc")) {
                verdict = "Emulator: answers add-on content and entitlement queries for content the console does not know about. The console's copy has the same functions, as every emulator does by design.";
            } else {
                verdict = "Emulator: it replaces what these functions do, so having the same functions as the console's copy says nothing about whether it is needed.";
            }
        } else {
            status = "maybe";
            verdict = "The console's copy has every imported function: the game may run without this file. Switch it off and test.";
        }
        jb_fmt(&b, "%s{\"name\":", i > first_kit ? "," : "");
        jb_str(&b, x->name);
        jb_put(&b, ",\"module\":", 10);
        jb_str(&b, modname);
        jb_fmt(&b, ",\"console_has\":%s,\"on\":%s,\"emulator\":%s,\"functions\":%d,\"exports\":%d,\"kit_missing\":%d,",
               sys_has(x->name) ? "true" : "false", x->on ? "true" : "false", emu ? "true" : "false", need, x->dyn.nexp, kit_missing);
        if (con_known) {
            jb_fmt(&b, "\"console\":{\"exports\":%d,\"missing\":%d,\"source\":", cn, con_missing);
            jb_str(&b, csrc);
            jb_put(&b, "},", 2);
        } else {
            jb_put(&b, "\"console\":null,", 15);
        }
        const char *lf = loaded_from(lj, x->name);
        jb_put(&b, "\"loaded\":", 9);
        if (lf) jb_str(&b, lf); else jb_put(&b, "null", 4);
        jb_fmt(&b, ",\"status\":\"%s\",\"verdict\":", status);
        jb_str(&b, verdict);
        jb_put(&b, ",\"needed_by\":[", 14);
        bool any = false;
        for (int k = 0; k < nw; k++) {
            if (!per[k]) continue;
            jb_fmt(&b, "%s{\"name\":", any ? "," : "");
            jb_str(&b, w[k].name);
            jb_fmt(&b, ",\"kind\":\"%s\",\"n\":%d}", w[k].kind, per[k]);
            any = true;
        }
        jb_put(&b, "],\"missing_kit\":[", 17);
        for (int k = 0; k < nsk; k++) jb_fmt(&b, "%s\"%s\"", k ? "," : "", shown_k[k]);
        jb_put(&b, "],\"missing_console\":[", 21);
        for (int k = 0; k < nsc; k++) jb_fmt(&b, "%s\"%s\"", k ? "," : "", shown_c[k]);
        jb_put(&b, "]}", 2);
        free(cv);
    }
    /* what the game side imports from modules the kit does not carry: the console provides them */
    jb_put(&b, "],\"console_libs\":[", 18);
    bool anyc = false;
    for (size_t k = 0; k < nn;) {
        size_t j = k;
        int game_n = 0;
        const char *last = NULL;
        while (j < nn && !strcasecmp(nd[j].mod, nd[k].mod)) {
            if (nd[j].who < first_kit && (!last || memcmp(last, nd[j].nid, 11))) { game_n++; last = nd[j].nid; }
            j++;
        }
        bool in_kit = false;
        for (int i = first_kit; i < nw && !in_kit; i++) {
            char stem[64];
            snprintf(stem, sizeof(stem), "%s", w[i].dyn.module[0] ? w[i].dyn.module : w[i].name);
            char *dot = strrchr(stem, '.');
            if (!w[i].dyn.module[0] && dot) *dot = '\0';
            in_kit = !strcasecmp(stem, nd[k].mod);
        }
        if (game_n && !in_kit) {
            jb_fmt(&b, "%s{\"module\":", anyc ? "," : "");
            jb_str(&b, nd[k].mod);
            jb_fmt(&b, ",\"functions\":%d}", game_n);
            anyc = true;
        }
        k = j;
    }
    jb_put(&b, "]}", 2);
    free(lj);
oom:
    for (int i = 0; i < nw; i++) kl_dyn_free(&w[i].dyn);
    free(w);
    free(nd);
    if (b.oom) {
        free(b.p);
        return NULL;
    }
    return b.p;
}
