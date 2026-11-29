/* k-inj: what a running game loaded, and from where.
 *
 * For every game process the watcher sees start (kit or not), the module list is read from the
 * kernel at 5 s, 30 s, 2 min and 10 min after start, then every 10 min while it runs. Each module is
 * classed by where it came from:
 *   kit      a switched-on kit file (the overlay on <sandbox>/<x>/common/lib covers that name)
 *   console  common/lib, not covered by the kit: the console's own copy
 *   game     the game's own /app0 (eboot.bin, sce_module)
 *   system   anything else (system paths)
 * The result goes to loaded/<TID>.json (last run only), and kit files not loaded are logged.
 * While a console copy is loaded, its exports are recorded for the needs report (syslib cache).
 * A kit build queued from the page (build/<TID>) starts at the first check, on its own thread.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define MAX_TRACK   8
#define MAX_MODS    384
#define MAX_KITF    64
#define EVERY_MS    (600ULL * 1000)

static const uint64_t k_first[] = {5000, 30000, 120000, 600000};

typedef struct { char name[64]; char path[200]; char from[8]; int first_s; } lmod_t;

typedef struct {
    bool     used;
    pid_t    pid;
    char     tid[TID_LEN + 1];
    uint64_t t0, next;
    int      probes;
    time_t   wall0;
    bool     kit;                       /* injection was on for this run */
    char     off[512];                  /* kit files switched off */
    int      nkf;
    char     kitf[MAX_KITF][64];        /* switched-on kit files at start */
    int      nm;
    lmod_t  *m;
    int      logged;                    /* modules count at the last log line */
    int      last_s;                    /* seconds after start of the last check that read the list */
} track_t;

static track_t g_t[MAX_TRACK];

static void kit_files(track_t *t) {
    t->nkf = 0;
    if (!t->kit) return;
    char lib[PATH_MAX];
    kl_kit_fakelib(t->tid, lib, sizeof(lib));
    DIR *d = opendir(lib);
    struct dirent *e;
    while (d && (e = readdir(d)) && t->nkf < MAX_KITF) {
        if (e->d_name[0] != '.' && !kl_file_off(t->tid, e->d_name)) {
            snprintf(t->kitf[t->nkf++], 64, "%s", e->d_name);
        }
    }
    if (d) closedir(d);
    kl_files_off(t->tid, t->off, sizeof(t->off));
}

void kl_loaded_seen(pid_t pid, const char *tid) {
    if (!kl_is_tid(tid) || !kl_installed(tid)) return;   /* games only, not system dialogs */
    track_t *t = NULL;
    for (int i = 0; i < MAX_TRACK; i++) {
        if (g_t[i].used && g_t[i].pid == pid) return;
    }
    for (int i = 0; i < MAX_TRACK && !t; i++) {
        if (!g_t[i].used) t = &g_t[i];
    }
    if (!t) {   /* all slots busy: the oldest goes */
        t = &g_t[0];
        for (int i = 1; i < MAX_TRACK; i++) {
            if (g_t[i].t0 < t->t0) t = &g_t[i];
        }
        free(t->m);
    }
    memset(t, 0, sizeof(*t));
    t->m = calloc(MAX_MODS, sizeof(lmod_t));
    if (!t->m) return;
    t->used = true;
    t->pid = pid;
    snprintf(t->tid, sizeof(t->tid), "%s", tid);
    t->t0 = kl_now_ms();
    t->next = t->t0 + k_first[0];
    t->wall0 = time(NULL);
    t->kit = kl_managed(tid);
    kit_files(t);
}

static bool is_kit_file(const track_t *t, const char *name) {
    for (int i = 0; i < t->nkf; i++) {
        if (!strcasecmp(t->kitf[i], name)) return true;
    }
    return false;
}

static void classify(const track_t *t, const char *path, const char *name, char *from) {
    if (strstr(path, "/common/lib/")) {
        snprintf(from, 8, "%s", t->kit && is_kit_file(t, name) ? "kit" : "console");
    } else if (strstr(path, "/app0/")) {
        snprintf(from, 8, "game");
    } else {
        snprintf(from, 8, "system");
    }
}

static void jstr(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(f, "\\%c", *p);
        else if (*p < 0x20 || *p >= 0x7f) fputc('?', f);
        else fputc(*p, f);
    }
    fputc('"', f);
}

static void write_json(const track_t *t, int elapsed_s, bool running) {
    kl_mkdirs(KL_LOADED, 0777);
    char p[PATH_MAX], tmp[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s.json", KL_LOADED, t->tid);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    struct tm tm;
    gmtime_r(&t->wall0, &tm);
    fprintf(f, "{\n  \"tid\": \"%s\",\n  \"pid\": %d,\n  \"started\": \"%04d-%02d-%02dT%02d:%02d:%02dZ\",\n"
               "  \"checked_s\": %d,\n  \"running\": %s,\n  \"kit\": %s,\n  \"files_off\": ",
            t->tid, (int)t->pid, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
            elapsed_s, running ? "true" : "false", t->kit ? "true" : "false");
    jstr(f, t->off);
    fprintf(f, ",\n  \"kit_files\": [");
    for (int i = 0; i < t->nkf; i++) {
        fprintf(f, "%s", i ? ", " : "");
        jstr(f, t->kitf[i]);
    }
    fprintf(f, "],\n  \"modules\": [\n");
    for (int i = 0; i < t->nm; i++) {
        fprintf(f, "    {\"name\": ");
        jstr(f, t->m[i].name);
        fprintf(f, ", \"from\": \"%s\", \"first_s\": %d, \"path\": ", t->m[i].from, t->m[i].first_s);
        jstr(f, t->m[i].path);
        fprintf(f, "}%s\n", i + 1 < t->nm ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
    bool ok = fflush(f) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, p) != 0) unlink(tmp);
}

/* A file name some kit carries (or a library part): only those console copies are worth recording. */
static bool in_some_kit(const char *name) {
    if (kl_part_by_file(name)) return true;
    DIR *d = opendir(KL_KITS);
    struct dirent *e;
    bool yes = false;
    while (d && !yes && (e = readdir(d))) {
        if (!kl_is_tid(e->d_name)) continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s/fakelib/%s", KL_KITS, e->d_name, name);
        yes = kl_is_file(p);
    }
    if (d) closedir(d);
    return yes;
}

/* Console copies loaded right now: record their exports once per console file version. */
static void harvest(const track_t *t, const kl_pmod_t *pm, int n) {
    for (int i = 0; i < n; i++) {
        const char *b = strrchr(pm[i].path, '/');
        if (!b || !strstr(pm[i].path, "/common/lib/")) continue;
        b++;
        if ((t->kit && is_kit_file(t, b)) || !in_some_kit(b)) continue;
        char (*v)[12] = NULL;
        int k = 0;
        char src[400];
        if (kl_syslib_cached(b, &v, &k, src, sizeof(src)) == 0) {
            free(v);
            continue;
        }
        if (kl_proc_exports(t->pid, pm[i].handle, &v, &k) == 0 && k > 0) {
            char s[96];
            snprintf(s, sizeof(s), "read from %s, pid %d", t->tid, (int)t->pid);
            kl_syslib_put(b, v, k, s);
        }
        free(v);
    }
}

/* A kit build queued from the page runs on its own thread: copying and hashing take seconds, and
 * the watcher (this module's caller) must stay free to take a kit off the moment its game exits.
 * One at a time; another queued build waits for its game's next launch. */
static int g_qbuild;   /* a queued build is running; atomic access */

static void queued_build(const char *tid) {
    char msg[256], flag[PATH_MAX];
    int rc = kl_kit_build(tid, true, msg, sizeof(msg));
    if (rc != 1) {
        snprintf(flag, sizeof(flag), "%s/%s", KL_BUILD, tid);
        unlink(flag);
        kl_log(tid, "queued kit build at launch: %s", msg);
        if (rc == 0) {
            char name[128];
            kl_game_label(tid, name, sizeof(name));
            kl_notify(KL_NAME ": kit built for %s; switch it on to use it", name);
        }
    }
}

static void *queued_build_main(void *arg) {
    char tid[TID_LEN + 1];
    snprintf(tid, sizeof(tid), "%s", (const char *)arg);
    free(arg);
    queued_build(tid);
    __atomic_store_n(&g_qbuild, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void start_queued_build(const char *tid) {
    if (__atomic_exchange_n(&g_qbuild, 1, __ATOMIC_ACQ_REL)) {
        kl_log(tid, "queued kit build: another build is still running; this one runs at the next launch");
        return;
    }
    char *arg = strdup(tid);
    pthread_attr_t at;
    pthread_t th;
    int rc = -1;
    if (arg && pthread_attr_init(&at) == 0) {
        pthread_attr_setstacksize(&at, 1024 * 1024);   /* the same call chain as a build from the page */
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        rc = pthread_create(&th, &at, queued_build_main, arg);
        pthread_attr_destroy(&at);
    }
    if (rc != 0) {
        free(arg);
        kl_log(tid, "queued kit build: no thread (errno=%d); building on the watcher", rc);
        queued_build(tid);
        __atomic_store_n(&g_qbuild, 0, __ATOMIC_RELEASE);
    }
}

static void probe(track_t *t, uint64_t now) {
    int el = (int)((now - t->t0) / 1000);
    kl_pmod_t *pm = malloc(512 * sizeof(kl_pmod_t));
    int n = pm ? kl_proc_modules(t->pid, pm, 512) : -1;
    if (n < 0) {
        kl_log(t->tid, "loaded: module list of pid=%d unreadable errno=%d", (int)t->pid, errno);
        free(pm);
        return;
    }
    for (int i = 0; i < n; i++) {
        const char *b = strrchr(pm[i].path, '/');
        b = b ? b + 1 : pm[i].path;
        bool known = false;
        for (int k = 0; k < t->nm && !known; k++) known = !strcmp(t->m[k].name, b) && !strcmp(t->m[k].path, pm[i].path);
        if (known || t->nm >= MAX_MODS) continue;
        lmod_t *m = &t->m[t->nm++];
        snprintf(m->name, sizeof(m->name), "%s", b);
        snprintf(m->path, sizeof(m->path), "%s", pm[i].path);
        classify(t, pm[i].path, b, m->from);
        m->first_s = el;
    }
    t->last_s = el;
    write_json(t, el, true);
    harvest(t, pm, n);
    free(pm);

    if (t->nm != t->logged) {
        int nk = 0, nc = 0, ng = 0;
        char notl[512] = "";
        for (int k = 0; k < t->nm; k++) {
            nk += !strcmp(t->m[k].from, "kit");
            nc += !strcmp(t->m[k].from, "console");
            ng += !strcmp(t->m[k].from, "game");
        }
        for (int f = 0; f < t->nkf; f++) {
            bool seen = false;
            for (int k = 0; k < t->nm && !seen; k++) seen = !strcasecmp(t->m[k].name, t->kitf[f]) && !strcmp(t->m[k].from, "kit");
            if (!seen) {
                size_t u = strlen(notl);
                snprintf(notl + u, sizeof(notl) - u, "%s%s", u ? ", " : "", t->kitf[f]);
            }
        }
        kl_log(t->tid, "loaded at %d s: %d modules (%d from the kit, %d console libraries, %d of the game's own)%s%s",
               el, t->nm, nk, nc, ng, notl[0] ? "; kit files not loaded so far: " : "", notl);
        t->logged = t->nm;
    }

    if (t->probes == 0) {
        kl_needs_save_game(t->tid);   /* the game's files are readable now; later they are not */
    }

    char flag[PATH_MAX];
    snprintf(flag, sizeof(flag), "%s/%s", KL_BUILD, t->tid);
    if (t->probes == 0 && kl_exists(flag)) {
        start_queued_build(t->tid);
    }
}

uint64_t kl_loaded_poll(uint64_t now) {
    uint64_t wait = UINT64_MAX;
    for (int i = 0; i < MAX_TRACK; i++) {
        track_t *t = &g_t[i];
        if (!t->used) continue;
        if (now >= t->next) {
            if (!kl_alive(t->pid)) {
                if (t->probes) write_json(t, t->last_s, false);   /* "checked up to" = the last real check */
                free(t->m);
                memset(t, 0, sizeof(*t));
                continue;
            }
            probe(t, now);
            t->probes++;
            t->next = t->probes < (int)(sizeof(k_first) / sizeof(k_first[0])) ? t->t0 + k_first[t->probes] : now + EVERY_MS;
        }
        uint64_t d = t->next > now ? t->next - now : 0;
        if (d < wait) wait = d;
    }
    return wait;
}
