/* k-inj: kits: state (enabled), building, locking, file changes and deletion.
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
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

#include "kl.h"

#define MAX_KIT_FILES 64

/* One lock for every change to kits: builds (the web thread, or a queued build's own thread at a
 * launch), page edits and restores (web thread), staged swaps and building the launch source
 * (watcher). Recursive, because page handlers that hold it call kit functions that take it too.
 *
 * The watcher never waits on it for long: a game's launch can't be held up behind the page. A
 * holder that only reads kits (the page's status, the needs report, a backup, a build while it
 * copies, a restore while it unpacks) says so with kl_kits_reading(true), and a launch then goes
 * ahead without the lock. Every unlock clears it, so a holder that forgets is treated as writing:
 * the launch waits for it, as for any change to kit files. */
static pthread_mutex_t g_kits_mx;
static pthread_once_t  g_kits_once = PTHREAD_ONCE_INIT;
static bool            g_kits_reading;   /* the holder only reads; atomic access */

static void kits_mx_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_kits_mx, &a);
    pthread_mutexattr_destroy(&a);
}

static void kits_lock(void) {
    pthread_once(&g_kits_once, kits_mx_init);
    pthread_mutex_lock(&g_kits_mx);
}

static void kits_unlock(void) {
    __atomic_store_n(&g_kits_reading, false, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_kits_mx);
}

/* Called by the holder of the lock: from here on it only reads kits (true), or it is about to change
 * kit files (false). */
void kl_kits_reading(bool on) {
    __atomic_store_n(&g_kits_reading, on, __ATOMIC_RELEASE);
}

/* For the launch path: wait at most ms for the lock; a game start is never held up behind a
 * long restore. Returns whether the lock was taken. */
static bool kits_lock_wait(int ms) {
    pthread_once(&g_kits_once, kits_mx_init);
    for (int i = 0; i <= ms / 10; i++) {
        if (pthread_mutex_trylock(&g_kits_mx) == 0) {
            return true;
        }
        usleep(10 * 1000);
    }
    return false;
}

/* Stopping: no new kit operation may start, and one under way (a build, restore or copy) gets ms
 * to finish. The lock is never given back: the process exits. */
bool kl_kits_hold(int ms) {
    return kits_lock_wait(ms);
}

/* ---------- state ---------- */

void kl_kit_fakelib(const char *tid, char *out, size_t len) {
    snprintf(out, len, "%s/%s/fakelib", KL_KITS, tid);
}

bool kl_kit_ready(const char *tid) {
    char p[PATH_MAX];
    kl_kit_fakelib(tid, p, sizeof(p));
    return kl_dir_has_files(p);
}

bool kl_enabled(const char *tid) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", KL_ENABLED, tid);
    return kl_exists(p);
}

static int copy_file(const char *from, const char *to);
static void change_log(const char *tid, const char *what, const char *name, const char *sha);

/* ---------- per-file switches ---------- */

static bool safe_name(const char *n) {
    return n && n[0] && n[0] != '.' && !strchr(n, '/') && strlen(n) < NAME_MAX;
}

bool kl_file_off(const char *tid, const char *name) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/%s", KL_DISABLED, tid, name);
    return kl_exists(p);
}

int kl_files_off(const char *tid, char *list, size_t len) {
    char lib[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    if (list && len) {
        list[0] = '\0';
    }
    int n = 0;
    DIR *d = opendir(lib);
    if (!d) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !kl_file_off(tid, e->d_name)) {
            continue;
        }
        if (list && len) {
            size_t u = strlen(list);
            snprintf(list + u, len - u, "%s%s", n ? "," : "", e->d_name);
        }
        n++;
    }
    closedir(d);
    return n;
}

/* Files in the kit that are switched on. */
static int files_on(const char *tid) {
    char lib[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    int n = 0;
    DIR *d = opendir(lib);
    if (!d) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", lib, e->d_name);
        if (e->d_name[0] != '.' && kl_is_file(p) && !kl_file_off(tid, e->d_name)) {
            n++;
        }
    }
    closedir(d);
    return n;
}

/* Files kit.json lists that are not in the kit's fakelib (deleted over FTP, or removed from the
 * page): their names, comma-separated, in out. Returns how many. */
int kl_kit_missing(const char *tid, char *out, size_t len) {
    if (out && len) out[0] = '\0';
    char kj[PATH_MAX], lib[PATH_MAX];
    snprintf(kj, sizeof(kj), "%s/%s/kit.json", KL_KITS, tid);
    kl_kit_fakelib(tid, lib, sizeof(lib));
    int fd = open(kj, O_RDONLY);
    if (fd < 0) return 0;
    char *js = malloc(65536);
    ssize_t n = js ? read(fd, js, 65535) : -1;
    close(fd);
    if (n <= 0) {
        free(js);
        return 0;
    }
    js[n] = '\0';
    int count = 0;
    for (const char *q = strstr(js, "\"files\""); q && (q = strstr(q, "\"name\"")); q += 6) {
        char nm[NAME_MAX + 1], fp[PATH_MAX];
        if (!kl_json_string(q, "name", nm, sizeof(nm)) || strchr(nm, '/')) continue;
        snprintf(fp, sizeof(fp), "%s/%s", lib, nm);
        if (kl_exists(fp)) continue;
        if (out && len) {
            size_t u = strlen(out);
            snprintf(out + u, len - u, "%s%s", u ? ", " : "", nm);
        }
        count++;
    }
    free(js);
    return count;
}

int kl_set_file(const char *tid, const char *name, bool on) {
    char lib[PATH_MAX], f[PATH_MAX], dir[PATH_MAX], flag[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    snprintf(f, sizeof(f), "%s/%s", lib, name);
    if (!kl_is_tid(tid) || !safe_name(name) || !kl_is_file(f)) {
        errno = ENOENT;
        return -1;
    }
    snprintf(dir, sizeof(dir), "%s/%s", KL_DISABLED, tid);
    snprintf(flag, sizeof(flag), "%s/%s", dir, name);
    if (on) {
        return unlink(flag) == 0 || errno == ENOENT ? 0 : -1;
    }
    if (kl_mkdirs(dir, 0777) != 0) {
        return -1;
    }
    int fd = open(flag, O_WRONLY | O_CREAT, 0666);
    return fd < 0 ? -1 : close(fd);
}

bool kl_is_kit_overlay(const kl_mount_t *m, const char *tid) {
    char a[PATH_MAX], b[PATH_MAX];
    kl_kit_fakelib(tid, a, sizeof(a));
    snprintf(b, sizeof(b), "%s/%s", KL_ACTIVE, tid);
    return kl_is_our_overlay(m, a) || kl_is_our_overlay(m, b);
}

static bool active_in_use(const char *tid) {
    char b[PATH_MAX];
    snprintf(b, sizeof(b), "%s/%s", KL_ACTIVE, tid);
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    bool used = false;
    for (int i = 0; i < n && !used; i++) {
        used = kl_is_our_overlay(&all[i], b);
    }
    free(all);
    return used;
}

/* The folder to mount for this title. With every file switched on: the kit's own fakelib (the
 * proven path, unchanged). Otherwise active/<TID>, rebuilt now as hard links of the switched-on
 * files, so it always matches the kit and the switches at launch. 0 ok, -1 failed (out = kit). */
static int kit_source_locked(const char *tid, char *out, size_t len);

int kl_kit_source(const char *tid, char *out, size_t len) {
    pthread_once(&g_kits_once, kits_mx_init);
    if (pthread_mutex_trylock(&g_kits_mx) == 0) {
        int rc = kit_source_locked(tid, out, len);
        kits_unlock();
        return rc;
    }
    if (__atomic_load_n(&g_kits_reading, __ATOMIC_ACQUIRE)) {
        /* Only reading (the page, a backup, a build copying files): no kit file changes under us. */
        return kit_source_locked(tid, out, len);
    }
    bool held = kits_lock_wait(1500);
    if (!held) {
        kl_log(tid, "launch: kits busy (restore or edit in progress); building the mount source anyway");
    }
    int rc = kit_source_locked(tid, out, len);
    if (held) {
        kits_unlock();
    }
    return rc;
}

static int kit_source_locked(const char *tid, char *out, size_t len) {
    kl_kit_fakelib(tid, out, len);
    char act[PATH_MAX];
    snprintf(act, sizeof(act), "%s/%s", KL_ACTIVE, tid);
    char gone[512];
    if (kl_kit_missing(tid, gone, sizeof(gone))) {
        kl_log(tid, "kit files listed in kit.json but not in the kit: %s; mounting the rest", gone);
    }
    if (kl_files_off(tid, NULL, 0) == 0) {
        if (!active_in_use(tid)) {
            kl_rmtree(act);   /* nothing switched off: no copy needed */
        }
        return 0;
    }
    if (active_in_use(tid)) {
        snprintf(out, len, "%s", act);   /* a run of this title still has it mounted: reuse */
        return 0;
    }
    char lib[PATH_MAX];
    kl_kit_fakelib(tid, lib, sizeof(lib));
    kl_rmtree(act);
    if (kl_mkdirs(act, 0777) != 0) {
        kl_log(tid, "file switches: cannot create %s errno=%d; mounting the whole kit", act, errno);
        return -1;
    }
    DIR *d = opendir(lib);
    if (!d) {
        return -1;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/%s", lib, e->d_name);
        if (e->d_name[0] == '.' || !kl_is_file(from) || kl_file_off(tid, e->d_name)) {
            continue;
        }
        snprintf(to, sizeof(to), "%s/%s", act, e->d_name);
        if (link(from, to) != 0 && copy_file(from, to) != 0) {
            kl_log(tid, "file switches: cannot place %s errno=%d; mounting the whole kit", e->d_name, errno);
            closedir(d);
            kl_kit_fakelib(tid, out, len);
            return -1;
        }
        n++;
    }
    closedir(d);
    char off[512];
    kl_files_off(tid, off, sizeof(off));
    kl_log(tid, "file switches: mounting %d file(s), left out: %s", n, off);
    snprintf(out, len, "%s", act);
    return 0;
}

bool kl_managed(const char *tid) {
    return kl_enabled(tid) && kl_kit_ready(tid) && files_on(tid) > 0;
}

bool kl_kit_locked(const char *tid) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/LOCKED", KL_KITS, tid);
    return kl_exists(p);
}

int kl_count_kits(int *enabled) {
    int n = 0, en = 0;
    DIR *d = opendir(KL_KITS);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (kl_is_tid(e->d_name) && kl_kit_ready(e->d_name)) {
                n++;
                en += kl_enabled(e->d_name);
            }
        }
        closedir(d);
    }
    if (enabled) {
        *enabled = en;
    }
    return n;
}

/* ---------- helpers ---------- */

/* Any live unionfs mount whose source is this title's kit: never rename or replace it then. */
static bool kit_in_use(const char *tid) {
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    bool used = false;
    for (int i = 0; i < n && !used; i++) {
        used = kl_is_kit_overlay(&all[i], tid);
    }
    free(all);
    return used;
}

static int copy_file(const char *from, const char *to) {
    int in = open(from, O_RDONLY);
    if (in < 0) {
        return -1;
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (out < 0) {
        close(in);
        return -1;
    }
    char *buf = malloc(65536);   /* heap: this runs inside deep call chains on the web thread */
    ssize_t n = 0;
    int rc = buf ? 0 : -1;
    while (buf && (n = read(in, buf, 65536)) > 0) {
        char *p = buf;
        while (n > 0) {
            ssize_t w = write(out, p, (size_t)n);
            if (w <= 0) {
                rc = -1;
                break;
            }
            p += w;
            n -= w;
        }
        if (rc) {
            break;
        }
    }
    if (n < 0) {
        rc = -1;
    }
    if (fsync(out) != 0) {
        rc = -1;
    }
    free(buf);
    close(in);
    close(out);
    chmod(to, 0777);
    return rc;
}

static int write_text(const char *path, const char *text, int mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        return -1;
    }
    size_t n = strlen(text);
    int rc = write(fd, text, n) == (ssize_t)n ? 0 : -1;
    close(fd);
    chmod(path, mode);
    return rc;
}

/* Sets the kit's permissions: locked = read+exec only (sprx files stay loadable), unlocked = 0777. */
static void set_modes(const char *kit, bool locked) {
    char lib[PATH_MAX];
    snprintf(lib, sizeof(lib), "%s/fakelib", kit);
    chmod(kit, 0777);
    chmod(lib, 0777);
    DIR *d = opendir(lib);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') {
                continue;
            }
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s", lib, e->d_name);
            chmod(p, locked ? 0555 : 0777);
        }
        closedir(d);
    }
    char js[PATH_MAX];
    snprintf(js, sizeof(js), "%s/kit.json", kit);
    chmod(js, locked ? 0444 : 0666);
    if (locked) {
        chmod(lib, 0555);
        chmod(kit, 0555);
    }
}

/* Rewrites kit.json's "locked" value in place (provenance only; the LOCKED file is the lock). */
static void json_set_locked(const char *kit, bool locked) {
    char js[PATH_MAX];
    snprintf(js, sizeof(js), "%s/kit.json", kit);
    int fd = open(js, O_RDONLY);
    if (fd < 0) {
        return;
    }
    char *buf = malloc(16384), *out = malloc(16400);
    ssize_t n = buf && out ? read(fd, buf, 16383) : -1;
    close(fd);
    if (n > 0) {
        buf[n] = '\0';
        const char *from = locked ? "\"locked\": false" : "\"locked\": true";
        const char *to = locked ? "\"locked\": true" : "\"locked\": false";
        char *p = strstr(buf, from);
        if (p) {
            snprintf(out, 16400, "%.*s%s%s", (int)(p - buf), buf, to, p + strlen(from));
            write_text(js, out, 0666);
        }
    }
    free(buf);
    free(out);
}

static int lock_kit(const char *tid) {
    char kit[PATH_MAX], marker[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(marker, sizeof(marker), "%s/LOCKED", kit);
    chmod(kit, 0777);
    json_set_locked(kit, true);
    if (write_text(marker, "locked by " KL_NAME "\n", 0444) != 0) {
        return -1;
    }
    set_modes(kit, true);
    return 0;
}

static int unlock_kit(const char *tid) {
    char kit[PATH_MAX], marker[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(marker, sizeof(marker), "%s/LOCKED", kit);
    set_modes(kit, false);
    json_set_locked(kit, false);
    if (unlink(marker) != 0 && errno != ENOENT) {
        return -1;
    }
    return 0;
}

/* ---------- kit install (builds) ---------- */

typedef enum { IMP_NEW, IMP_REPLACED, IMP_FAILED, IMP_STAGED } imp_t;

/* A build made while the game runs with the kit is staged as build/<TID>.ready and replaces the
 * kit once nothing has it mounted (kl_kit_commit_staged). */
static volatile bool g_staged = true;   /* true: scan once at start */

typedef struct {
    char name[NAME_MAX + 1];
    char from[PATH_MAX];      /* where the file is copied from */
    long long size;
    char sha[65];
} kit_file_t;

static bool kit_changed(const char *tid);

/* Copies files[] into a new kit for tid (temp dir, checked byte for byte, then renamed into place;
 * the old kit is kept as .prev), writes kit.json with the source, locks it. extra: more kit.json
 * members, each starting with "\n  " (or ""). The caller frees files. */
static imp_t install_kit(const char *tid, kit_file_t *files, int nf, const char *source, const char *src,
                         const char *extra, bool had, bool defer) {
    const char *verb = "build";
    char kit[PATH_MAX], tmp[PATH_MAX], prev[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(tmp, sizeof(tmp), "%s/%s.tmp", KL_KITS, tid);
    snprintf(prev, sizeof(prev), "%s/%s.prev", KL_KITS, tid);
    kl_rmtree(tmp);
    char tmplib[PATH_MAX];
    snprintf(tmplib, sizeof(tmplib), "%s/fakelib", tmp);
    if (kl_mkdirs(tmplib, 0777) != 0) {
        kl_log(tid, "%s FAILED: mkdir %s errno=%d", verb, tmplib, errno);
        return IMP_FAILED;
    }
    for (int i = 0; i < nf; i++) {
        char from[PATH_MAX], to[PATH_MAX], hs[65], hd[65];
        struct stat sf, sd;
        snprintf(from, sizeof(from), "%s", files[i].from);
        snprintf(to, sizeof(to), "%s/%s", tmplib, files[i].name);
        if (copy_file(from, to) != 0 || stat(from, &sf) != 0 || stat(to, &sd) != 0 ||
            sf.st_size != sd.st_size || kl_sha256_file(from, hs) != 0 ||
            kl_sha256_file(to, hd) != 0 || strcmp(hs, hd) != 0) {
            kl_log(tid, "%s FAILED: copy or verify of %s errno=%d; nothing changed", verb, files[i].name, errno);
            kl_rmtree(tmp);
            return IMP_FAILED;
        }
        files[i].size = (long long)sd.st_size;
        memcpy(files[i].sha, hd, sizeof(hd));
    }

    char ver[32] = "unknown";
    kl_content_version(tid, ver, sizeof(ver));
    size_t cap = 1024 + (size_t)nf * 256;
    char *js = malloc(cap);
    if (!js) {
        kl_rmtree(tmp);
        return IMP_FAILED;
    }
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    size_t o = (size_t)snprintf(js, cap,
        "{\n  \"title_id\": \"%s\",\n  \"content_version\": \"%s\",\n"
        "  \"source\": \"%s\",\n  \"source_path\": \"%s\",%s\n"
        "  \"imported_at\": \"%04d-%02d-%02dT%02d:%02d:%02dZ\",\n"
        "  \"imported_by\": \"" KL_NAME " " KL_VERSION "\",\n  \"locked\": false,\n  \"files\": [\n",
        tid, ver, source, src, extra, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int i = 0; i < nf && o < cap; i++) {
        o += (size_t)snprintf(js + o, cap - o, "    {\"name\": \"%s\", \"size\": %lld, \"sha256\": \"%s\"}%s\n",
                              files[i].name, files[i].size, files[i].sha, i + 1 < nf ? "," : "");
    }
    if (o < cap) {
        snprintf(js + o, cap - o, "  ]\n}\n");
    }
    char jpath[PATH_MAX];
    snprintf(jpath, sizeof(jpath), "%s/kit.json", tmp);
    int wrc = write_text(jpath, js, 0666);
    free(js);
    if (wrc != 0) {
        kl_log(tid, "%s FAILED: write kit.json errno=%d; nothing changed", verb, errno);
        kl_rmtree(tmp);
        return IMP_FAILED;
    }

    /* From here kit folders change: a launch waits for the lock again. A game may have started with
     * the current kit while the files were copied (a launch doesn't wait for a build that only reads):
     * then the new kit is staged like any build made while the game runs, never renamed under it. */
    kl_kits_reading(false);
    if (!defer && had && kit_in_use(tid)) {
        kl_log(tid, "%s: the game started with this kit while it was built; staging the new kit instead", verb);
        defer = true;
    }
    if (defer) {
        char ready[PATH_MAX];
        snprintf(ready, sizeof(ready), "%s/%s.ready", KL_BUILD, tid);
        kl_mkdirs(KL_BUILD, 0777);
        kl_rmtree(ready);
        if (rename(tmp, ready) != 0) {
            kl_log(tid, "%s FAILED: stage the new kit errno=%d; nothing changed", verb, errno);
            kl_rmtree(tmp);
            return IMP_FAILED;
        }
        for (int i = 0; i < nf; i++) {
            kl_log(tid, "%s:   %s %lld B sha256=%s", verb, files[i].name, files[i].size, files[i].sha);
        }
        kl_log(tid, "%s: new kit staged (%d files, content version %s); it replaces the current kit when the game closes",
               verb, nf, ver);
        g_staged = true;
        return IMP_STAGED;
    }
    if (had) {
        kl_rmtree(prev);
        if (rename(kit, prev) != 0) {
            kl_log(tid, "%s FAILED: rename old kit to .prev errno=%d; nothing changed", verb, errno);
            kl_rmtree(tmp);
            return IMP_FAILED;
        }
    }
    if (rename(tmp, kit) != 0) {
        kl_log(tid, "%s FAILED: rename temp kit errno=%d", verb, errno);
        if (had) {
            rename(prev, kit);
        }
        kl_rmtree(tmp);
        return IMP_FAILED;
    }
    if (lock_kit(tid) != 0) {
        kl_log(tid, "%s: kit copied but LOCK FAILED errno=%d", verb, errno);
    }
    for (int i = 0; i < nf; i++) {
        kl_log(tid, "%s:   %s %lld B sha256=%s", verb, files[i].name, files[i].size, files[i].sha);
    }
    kl_log(tid, "%s: kit %s and LOCKED (%d files, content version %s); injection is %s",
           verb, had ? "REPLACED (old kit kept as .prev)" : "BUILT", nf, ver,
           kl_enabled(tid) ? "ON (enabled flag present)" : "OFF until enabled/<TID> exists");
    return had ? IMP_REPLACED : IMP_NEW;
}


/* ---------- kits built from the game itself ----------
 * The usual backport rules for an installed game: the libraries of the backport's fakelib2 or fakelib
 * (else the installed game's own), then the PlayGo stub when eboot.bin imports libScePlayGo and
 * ships none, and the DLC emulator when the game has a dlc_emu.ini. libkernel.sprx never goes in.
 * Files are kept as shipped (an older emulator build shows "Update to library build" on the page). */
static bool has_name(kit_file_t *f, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (!strcasecmp(f[i].name, name)) return true;
    }
    return false;
}

static int build_locked(const char *tid, bool explicit_run, char *msg, size_t len) {
    if (!kl_is_tid(tid) || !kl_installed(tid)) {
        snprintf(msg, len, "not an installed game");
        return -1;
    }
    if (!strncmp(tid, "CUSA", 4) || !strncmp(tid, "NPXS", 4)) {
        snprintf(msg, len, "k-inj builds kits for PS5 games only");
        return -1;
    }
    char kit[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    bool had = kl_is_dir(kit);
    if (had && kl_kit_locked(tid)) {
        snprintf(msg, len, "this game already has a locked kit; unlock it first to rebuild");
        return -1;
    }
    if (had && !explicit_run && kit_changed(tid)) {
        snprintf(msg, len, "the kit was changed by hand; not replaced");
        return -1;
    }
    /* Running with this kit is when the game's files are readable: build now, swap at exit. */
    bool defer = had && kit_in_use(tid);
    kl_game_t g;
    kl_game_find(tid, &g);
    if (!g.libdir[0] && !g.eboot[0]) {
        if (!g.app[0] && !g.backport[0]) {
            kl_mkdirs(KL_BUILD, 0777);
            char flag[PATH_MAX];
            snprintf(flag, sizeof(flag), "%s/%s", KL_BUILD, tid);
            int fd = open(flag, O_WRONLY | O_CREAT, 0666);
            if (fd >= 0) close(fd);
            snprintf(msg, len, "the game's own files are readable only while it starts: launch it once and the kit "
                               "is built then (injection stays off until you switch it on)");
            kl_log(tid, "build: game files not readable now; queued for the next launch");
            return 1;
        }
        snprintf(msg, len, "nothing to build: no fakelib folder and no eboot.bin found (%s)", g.backport[0] ? g.backport : g.app);
        return -1;
    }
    kit_file_t *files = calloc(MAX_KIT_FILES, sizeof(*files));
    if (!files) {
        snprintf(msg, len, "out of memory");
        return -1;
    }
    int nf = 0;
    DIR *d = g.libdir[0] ? opendir(g.libdir) : NULL;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", g.libdir, e->d_name);
        if (e->d_name[0] == '.' || !kl_is_file(p) || !strcasecmp(e->d_name, "libkernel.sprx")) continue;
        if (nf == MAX_KIT_FILES) {
            closedir(d);
            free(files);
            snprintf(msg, len, "more than %d files in %s", MAX_KIT_FILES, g.libdir);
            return -1;
        }
        snprintf(files[nf].name, sizeof(files[0].name), "%s", e->d_name);
        snprintf(files[nf].from, sizeof(files[0].from), "%s", p);
        nf++;
    }
    if (d) closedir(d);
    int shipped = nf;
    char added[512] = "", extra[1024] = "";
    if (!has_name(files, nf, "libScePlayGo.sprx") && g.eboot[0] && kl_imports_module(g.eboot, "libScePlayGo")) {
        for (int i = 0; i < kl_nparts && nf < MAX_KIT_FILES; i++) {
            if (strcmp(kl_parts[i].id, "playgo") || !kl_part_path(&kl_parts[i], files[nf].from, sizeof(files[0].from))) continue;
            snprintf(files[nf++].name, sizeof(files[0].name), "%s", kl_parts[i].file);
            snprintf(added, sizeof(added), "\"PlayGo stub (the game imports libScePlayGo and ships none)\"");
        }
    }
    if (g.dlc_ini) {
        bool any = false;
        for (int i = 0; i < kl_nparts && nf < MAX_KIT_FILES; i++) {
            if (strcmp(kl_parts[i].id, "dlc") || has_name(files, nf, kl_parts[i].file) ||
                !kl_part_path(&kl_parts[i], files[nf].from, sizeof(files[0].from))) continue;
            snprintf(files[nf++].name, sizeof(files[0].name), "%s", kl_parts[i].file);
            any = true;
        }
        if (any) {
            size_t u = strlen(added);
            snprintf(added + u, sizeof(added) - u, "%s\"DLC emulator (the game has dlc_emu.ini)\"", u ? ", " : "");
        }
    }
    if (nf == 0) {
        free(files);
        snprintf(msg, len, "nothing to build: the game has no fakelib folder and needs no emulator");
        return -1;
    }
    bool bp = g.libdir[0] && g.backport[0] && !strncmp(g.libdir, g.backport, strlen(g.backport));
    const char *source = !g.libdir[0] ? "emulators only" : bp ? "backport folder" : "game package";
    snprintf(extra, sizeof(extra), "\n  \"eboot\": \"%s\",\n  \"added\": [%s],", g.eboot, added);
    imp_t r = install_kit(tid, files, nf, source, g.libdir[0] ? g.libdir : g.eboot, extra, had, defer);
    free(files);
    if (r == IMP_STAGED) {
        snprintf(msg, len, "built: %d file(s) from the %s%s%s; it replaces the current kit when the game closes "
                 "(old kit kept as .prev), locked, injection %s", shipped, !g.libdir[0] ? "game (none shipped)" : source,
                 added[0] ? ", added: " : "", added[0] ? added : "", kl_enabled(tid) ? "on" : "off until you switch it on");
        for (char *q = msg; *q; q++) {
            if (*q == '"') *q = '\'';
        }
        return 0;
    }
    if (r != IMP_NEW && r != IMP_REPLACED) {
        snprintf(msg, len, "building the kit failed; see the log");
        return -1;
    }
    snprintf(msg, len, "%s: %d file(s) from the %s%s%s; locked, injection %s", r == IMP_REPLACED ? "rebuilt (old kit kept as .prev)" : "built",
             shipped, !g.libdir[0] ? "game (none shipped)" : source, added[0] ? ", added: " : "", added[0] ? added : "",
             kl_enabled(tid) ? "on" : "off until you switch it on");
    for (char *q = msg; *q; q++) {
        if (*q == '"') *q = '\'';
    }
    return 0;
}

int kl_kit_build(const char *tid, bool explicit_run, char *msg, size_t len) {
    kits_lock();
    kl_kits_reading(true);   /* reading the game and copying into <TID>.tmp; install_kit clears it */
    int rc = build_locked(tid, explicit_run, msg, len);
    kits_unlock();
    return rc;
}

/* Swap in staged builds (build/<TID>.ready) whose kit nothing has mounted any more. */
static void commit_one(const char *tid, const char *ready) {
    char kit[PATH_MAX], prev[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(prev, sizeof(prev), "%s/%s.prev", KL_KITS, tid);
    bool had = kl_is_dir(kit);
    if (had && kl_kit_locked(tid)) {
        kl_rmtree(ready);
        kl_log(tid, "build: staged kit dropped: the current kit was locked since it was built");
        return;
    }
    if (had) {
        kl_rmtree(prev);
        if (rename(kit, prev) != 0) {
            kl_log(tid, "build FAILED: rename old kit to .prev errno=%d; staged kit kept for the next try", errno);
            return;
        }
    }
    if (rename(ready, kit) != 0) {
        kl_log(tid, "build FAILED: move the staged kit in errno=%d; old kit put back", errno);
        if (had) rename(prev, kit);
        return;
    }
    if (lock_kit(tid) != 0) {
        kl_log(tid, "build: kit moved in but LOCK FAILED errno=%d", errno);
    }
    kl_log(tid, "build: staged kit moved in: kit %s and LOCKED; injection is %s", had ? "REPLACED (old kit kept as .prev)" : "BUILT",
           kl_enabled(tid) ? "ON (enabled flag present)" : "OFF until enabled/<TID> exists");
    char name[128];
    kl_game_label(tid, name, sizeof(name));
    kl_notify(KL_NAME ": rebuilt kit for %s is in place", name);
}

int kl_kit_commit_staged(void) {
    if (!g_staged) return 0;
    pthread_once(&g_kits_once, kits_mx_init);
    if (pthread_mutex_trylock(&g_kits_mx) != 0) {
        return 2;   /* the page or a build holds the kits: the watcher doesn't wait, it tries again soon */
    }
    g_staged = false;
    DIR *d = opendir(KL_BUILD);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n != TID_LEN + 6 || strcmp(e->d_name + TID_LEN, ".ready")) continue;
        char tid[TID_LEN + 1], ready[PATH_MAX];
        memcpy(tid, e->d_name, TID_LEN);
        tid[TID_LEN] = 0;
        snprintf(ready, sizeof(ready), "%s/%s", KL_BUILD, e->d_name);
        if (!kl_is_tid(tid) || !kl_is_dir(ready)) continue;
        if (kit_in_use(tid)) {
            g_staged = true;   /* still mounted: try again later */
            continue;
        }
        commit_one(tid, ready);
    }
    if (d) closedir(d);
    bool waiting = g_staged;
    kits_unlock();
    return waiting ? 1 : 0;
}

bool kl_kit_staged(const char *tid) {
    char ready[PATH_MAX];
    snprintf(ready, sizeof(ready), "%s/%s.ready", KL_BUILD, tid);
    return kl_is_dir(ready);
}

int kl_kit_cancel_build(const char *tid) {
    kits_lock();
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", KL_BUILD, tid);
    int had = kl_exists(p);
    unlink(p);
    snprintf(p, sizeof(p), "%s/%s.ready", KL_BUILD, tid);
    if (kl_is_dir(p)) {
        kl_rmtree(p);
        had |= 2;
    }
    kits_unlock();
    return had;
}

/* Deletes a kit and its .prev, and any queued or staged rebuild. The game's switch and file
 * switches are kept for a future kit, unless the game is no longer installed. 0 ok, -1 refused. */
int kl_kit_delete(const char *tid, char *msg, size_t len) {
    kits_lock();
    int rc = -1;
    char kit[PATH_MAX], prev[PATH_MAX], p[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(prev, sizeof(prev), "%s/%s.prev", KL_KITS, tid);
    if (!kl_is_tid(tid) || !kl_is_dir(kit)) {
        snprintf(msg, len, "no kit for this title");
    } else if (kl_kit_locked(tid)) {
        snprintf(msg, len, "the kit is locked; unlock it first");
    } else if (kit_in_use(tid)) {
        snprintf(msg, len, "the game is running with this kit; close it first");
    } else {
        snprintf(p, sizeof(p), "%s/%s", KL_BUILD, tid);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%s.ready", KL_BUILD, tid);
        kl_rmtree(p);
        bool had_prev = kl_is_dir(prev);
        if (had_prev) {
            set_modes(prev, false);
            kl_rmtree(prev);
        }
        set_modes(kit, false);
        kl_rmtree(kit);
        if (kl_is_dir(kit)) {
            snprintf(msg, len, "could not delete the kit (errno %d)", errno);
            kl_log(tid, "delete FAILED errno=%d: %s", errno, kit);
        } else {
            if (!active_in_use(tid)) {
                snprintf(p, sizeof(p), "%s/%s", KL_ACTIVE, tid);
                kl_rmtree(p);
            }
            bool gone = !kl_installed(tid);
            if (gone) {
                snprintf(p, sizeof(p), "%s/%s", KL_ENABLED, tid);
                unlink(p);
                snprintf(p, sizeof(p), "%s/%s", KL_DISABLED, tid);
                kl_rmtree(p);
            }
            snprintf(msg, len, "kit deleted%s; %s", had_prev ? " with its .prev" : "",
                     gone ? "the game is not installed, so its switches were removed too"
                          : "its switch and file switches are kept for a future kit");
            kl_log(tid, "kit DELETED%s; %s", had_prev ? " (and its .prev)" : "",
                   gone ? "game not installed: switches removed" : "switches kept");
            rc = 0;
        }
    }
    kits_unlock();
    return rc;
}

/* ---------- control page actions (web.c) ---------- */

int kl_kit_set_locked(const char *tid, bool locked) {
    char kit[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    if (!kl_is_tid(tid) || !kl_is_dir(kit)) {
        errno = ENOENT;
        return -1;
    }
    kits_lock();
    int rc = 0;
    if (locked != kl_kit_locked(tid)) {
        rc = locked ? lock_kit(tid) : unlock_kit(tid);
    }
    int err = errno;
    kits_unlock();
    errno = err;
    return rc;
}

int kl_set_enabled(const char *tid, bool on) {
    if (!kl_is_tid(tid)) {
        errno = EINVAL;
        return -1;
    }
    char p[PATH_MAX];
    kl_mkdirs(KL_ENABLED, 0777);
    snprintf(p, sizeof(p), "%s/%s", KL_ENABLED, tid);
    if (on) {
        return kl_exists(p) ? 0 : write_text(p, "", 0666);
    }
    return unlink(p) == 0 || errno == ENOENT ? 0 : -1;
}

/* A test kit: a new, unlocked kit holding the bundled ampr-emu-ng (parts.c), for games without a
 * kit. Edit it from the page (Add a file, Add from k-inj, Replace). */
int kl_make_test_kit(const char *tid, char *msg, size_t len) {
    char kit[PATH_MAX], tmp[PATH_MAX], tmplib[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    snprintf(tmp, sizeof(tmp), "%s/%s.tmp", KL_KITS, tid);
    snprintf(tmplib, sizeof(tmplib), "%s/fakelib", tmp);
    if (!kl_is_tid(tid) || !kl_installed(tid)) {
        snprintf(msg, len, "game not installed");
        return -1;
    }
    if (kl_exists(kit)) {
        snprintf(msg, len, "this game already has a kit");
        return -1;
    }
    const kl_part_t *ampr = NULL;
    for (int i = 0; i < kl_nparts && !ampr; i++) {
        if (!strcmp(kl_parts[i].id, "ampr")) {
            ampr = &kl_parts[i];
        }
    }
    char from[PATH_MAX], to[PATH_MAX], sha[65] = "";
    if (!ampr || !kl_part_path(ampr, from, sizeof(from))) {
        snprintf(msg, len, "cannot write the bundled ampr-emu-ng to %s (errno %d)", KL_PARTS, errno);
        return -1;
    }
    kits_lock();
    int rc = -1;
    kl_rmtree(tmp);
    snprintf(to, sizeof(to), "%s/%s", tmplib, ampr->file);
    if (kl_mkdirs(tmplib, 0777) != 0 || copy_file(from, to) != 0 || kl_sha256_file(to, sha) != 0) {
        snprintf(msg, len, "cannot create the kit (errno %d)", errno);
        kl_rmtree(tmp);
        goto out;
    }
    struct stat st;
    stat(to, &st);
    char ver[32] = "unknown", when[32], js[2048], jpath[PATH_MAX];
    kl_content_version(tid, ver, sizeof(ver));
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(js, sizeof(js),
             "{\n  \"title_id\": \"%s\",\n  \"content_version\": \"%s\",\n"
             "  \"source\": \"test kit\",\n  \"source_path\": \"%s\",\n"
             "  \"imported_at\": \"%s\",\n  \"imported_by\": \"" KL_NAME " " KL_VERSION "\",\n"
             "  \"locked\": false,\n  \"files\": [\n"
             "    {\"name\": \"%s\", \"size\": %lld, \"sha256\": \"%s\"}\n  ]\n}\n",
             tid, ver, from, when, ampr->file, (long long)st.st_size, sha);
    snprintf(jpath, sizeof(jpath), "%s/kit.json", tmp);
    if (write_text(jpath, js, 0666) != 0 || rename(tmp, kit) != 0) {
        snprintf(msg, len, "cannot write the kit (errno %d)", errno);
        kl_rmtree(tmp);
        goto out;
    }
    set_modes(kit, false);
    kits_unlock();
    change_log(tid, "created", "test kit with", ampr->label);
    kl_log(tid, "test kit: created with %s (unlocked; injection is %s)", ampr->label,
           kl_enabled(tid) ? "ON" : "OFF until enabled");
    snprintf(msg, len, "test kit made with %s", ampr->label);
    return 0;
out:
    kits_unlock();
    return rc;
}

/* Copies a bundled part (every file of it) into an unlocked kit, like an upload. */
int kl_kit_add_part(const char *tid, const char *id, char *msg, size_t len) {
    int n = 0;
    for (int i = 0; i < kl_nparts; i++) {
        const kl_part_t *p = &kl_parts[i];
        char from[PATH_MAX];
        if (strcmp(p->id, id) != 0) {
            continue;
        }
        if (!kl_part_path(p, from, sizeof(from)) || copy_file(from, KL_UPLOAD_TMP) != 0) {
            snprintf(msg, len, "cannot read %s (errno %d)", from, errno);
            return -1;
        }
        if (kl_kit_put_file(tid, p->file, KL_UPLOAD_TMP, msg, len) != 0) {
            unlink(KL_UPLOAD_TMP);
            return -1;
        }
        n++;
    }
    if (!n) {
        snprintf(msg, len, "no such part: %s", id);
        return -1;
    }
    return n;
}

/* ---------- hand-made changes: upload, remove, restore (development) ----------
 * Only on unlocked kits. The first time a file is replaced or removed, the original goes to
 * kits/<TID>/original/<name>, so it can be restored. Every change is appended to
 * kits/<TID>/changes.log with its SHA-256. */

/* Changed by hand = the kit's files differ from what kit.json recorded when it was made (a file replaced,
 * added or removed). Restoring every file makes it unchanged again; changes.log is history only.
 * A test kit counts as hand-made whatever its files: it was not built from the game. A kit whose
 * kit.json lists no files cannot be judged and counts as unchanged. */
static bool kit_changed(const char *tid) {
    char kj[PATH_MAX], lib[PATH_MAX];
    snprintf(kj, sizeof(kj), "%s/%s/kit.json", KL_KITS, tid);
    kl_kit_fakelib(tid, lib, sizeof(lib));
    int fd = open(kj, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    char *js = malloc(65536);
    ssize_t n = js ? read(fd, js, 65535) : -1;
    close(fd);
    if (n <= 0) {
        free(js);
        return false;
    }
    js[n] = '\0';
    char source[48] = "";
    kl_json_string(js, "source", source, sizeof(source));
    if (!strcmp(source, "test kit")) {
        free(js);
        return true;
    }
    /* every recorded file must be there with its recorded hash */
    int listed = 0;
    bool changed = false;
    const char *files = strstr(js, "\"files\"");
    for (const char *p = files; p && !changed && (p = strstr(p, "\"name\"")); p += 6) {
        char name[NAME_MAX + 1], want[65] = "", got[65], f[PATH_MAX];
        if (!kl_json_string(p, "name", name, sizeof(name)) || !kl_json_string(p, "sha256", want, sizeof(want))) {
            continue;
        }
        listed++;
        snprintf(f, sizeof(f), "%s/%s", lib, name);
        changed = kl_sha256_file(f, got) != 0 || strcmp(got, want) != 0;
    }
    /* and nothing else may have been added */
    if (!changed && listed) {
        DIR *d = opendir(lib);
        struct dirent *e;
        while (d && !changed && (e = readdir(d))) {
            char pat[NAME_MAX + 16];
            if (e->d_name[0] == '.') {
                continue;
            }
            snprintf(pat, sizeof(pat), "\"name\": \"%s\"", e->d_name);
            changed = strstr(files, pat) == NULL;
        }
        if (d) {
            closedir(d);
        }
    }
    free(js);
    return listed > 0 && changed;
}

static void change_log(const char *tid, const char *what, const char *name, const char *sha) {
    char p[PATH_MAX], line[512], when[32];
    snprintf(p, sizeof(p), "%s/%s/changes.log", KL_KITS, tid);
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        int n = snprintf(line, sizeof(line), "%s %s %s %s\n", when, what, name, sha ? sha : "-");
        if (write(fd, line, (size_t)n) != n) {
            kl_log(tid, "changes.log write failed errno=%d", errno);
        }
        close(fd);
    }
}

static bool lib_name_ok(const char *n) {
    size_t l = n ? strlen(n) : 0;
    return safe_name(n) && l > 5 && (!strcasecmp(n + l - 5, ".sprx") || (l > 4 && !strcasecmp(n + l - 4, ".prx"))) &&
           strcasecmp(n, "libkernel.sprx") != 0;
}

/* Was name part of the kit as made (listed in kit.json)? A kit.json without a file list
 * (made by hand) counts every file as original. */
static bool recorded_in_kit(const char *tid, const char *name) {
    char kj[PATH_MAX];
    snprintf(kj, sizeof(kj), "%s/%s/kit.json", KL_KITS, tid);
    int fd = open(kj, O_RDONLY);
    if (fd < 0) {
        return true;
    }
    char *js = malloc(65536);
    ssize_t n = js ? read(fd, js, 65535) : -1;
    close(fd);
    if (n <= 0) {
        free(js);
        return true;
    }
    js[n] = '\0';
    const char *files = strstr(js, "\"files\"");
    char pat[NAME_MAX + 16];
    snprintf(pat, sizeof(pat), "\"name\": \"%s\"", name);
    bool rec = !files || !strstr(files, "\"name\"") || strstr(files, pat) != NULL;
    free(js);
    return rec;
}

/* Keeps the kit's original of name, once: only for files kit.json recorded (an added file has
 * no original; removing it simply takes it away again). */
static void keep_original(const char *tid, const char *name) {
    if (!recorded_in_kit(tid, name)) {
        return;
    }
    char from[PATH_MAX], dir[PATH_MAX], to[PATH_MAX];
    snprintf(from, sizeof(from), "%s/%s/fakelib/%s", KL_KITS, tid, name);
    snprintf(dir, sizeof(dir), "%s/%s/original", KL_KITS, tid);
    snprintf(to, sizeof(to), "%s/%s", dir, name);
    if (kl_is_file(from) && !kl_exists(to) && kl_mkdirs(dir, 0777) == 0) {
        copy_file(from, to);
    }
}

static int dev_check(const char *tid, const char *name, char *msg, size_t len) {
    char kit[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    if (!kl_is_tid(tid) || !kl_is_dir(kit)) {
        snprintf(msg, len, "no kit for this title");
        return -1;
    }
    if (!lib_name_ok(name)) {
        snprintf(msg, len, "file name must end in .sprx or .prx (and cannot be libkernel.sprx)");
        return -1;
    }
    if (kl_kit_locked(tid)) {
        snprintf(msg, len, "the kit is locked; unlock it first");
        return -1;
    }
    if (kit_in_use(tid)) {
        snprintf(msg, len, "the game is running with this kit; close it first");
        return -1;
    }
    return 0;
}

int kl_kit_put_file(const char *tid, const char *name, const char *tmp, char *msg, size_t len) {
    kits_lock();
    int rc = dev_check(tid, name, msg, len);
    if (rc == 0) {
        char to[PATH_MAX], sha[65] = "", was[65] = "";
        snprintf(to, sizeof(to), "%s/%s/fakelib/%s", KL_KITS, tid, name);
        bool replaced = kl_is_file(to);
        if (replaced) {
            kl_sha256_file(to, was);
        }
        keep_original(tid, name);
        kl_sha256_file(tmp, sha);
        if (rename(tmp, to) != 0) {
            snprintf(msg, len, "cannot place the file (errno %d)", errno);
            rc = -1;
        } else {
            chmod(to, 0777);
            char what[96];
            snprintf(what, sizeof(what), "%s%.8s", replaced ? "replaced (was " : "added", replaced ? was : "");
            if (replaced) {
                strcat(what, ")");
            }
            change_log(tid, what, name, sha);
            kl_log(tid, "kit file %s %s, sha256=%s%s%.12s", name, replaced ? "REPLACED" : "ADDED", sha,
                   replaced ? " (was " : "", replaced ? was : "");
            snprintf(msg, len, "%s", sha);
        }
    }
    kits_unlock();
    return rc;
}

int kl_kit_remove_file(const char *tid, const char *name, char *msg, size_t len) {
    kits_lock();
    int rc = dev_check(tid, name, msg, len);
    if (rc == 0) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s/fakelib/%s", KL_KITS, tid, name);
        keep_original(tid, name);
        if (unlink(p) != 0) {
            snprintf(msg, len, "cannot remove (errno %d)", errno);
            rc = -1;
        } else {
            change_log(tid, "removed", name, NULL);
            kl_log(tid, "kit file %s REMOVED", name);
        }
    }
    kits_unlock();
    return rc;
}

int kl_kit_restore_file(const char *tid, const char *name, char *msg, size_t len) {
    kits_lock();
    int rc = dev_check(tid, name, msg, len);
    if (rc == 0) {
        char from[PATH_MAX], to[PATH_MAX], sha[65] = "";
        snprintf(from, sizeof(from), "%s/%s/original/%s", KL_KITS, tid, name);
        snprintf(to, sizeof(to), "%s/%s/fakelib/%s", KL_KITS, tid, name);
        if (!kl_is_file(from)) {
            snprintf(msg, len, "no original kept for %s", name);
            rc = -1;
        } else if (copy_file(from, to) != 0) {
            snprintf(msg, len, "cannot restore (errno %d)", errno);
            rc = -1;
        } else {
            unlink(from);
            kl_sha256_file(to, sha);
            change_log(tid, "restored", name, sha);
            kl_log(tid, "kit file %s RESTORED to the original, sha256=%s", name, sha);
        }
    }
    kits_unlock();
    return rc;
}

bool kl_kit_has_original(const char *tid, const char *name) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/original/%s", KL_KITS, tid, name);
    return kl_is_file(p);
}

bool kl_kit_changed(const char *tid) {
    return kit_changed(tid);
}

/* ---------- for backup.c ---------- */

void kl_kits_lock(void) {
    kits_lock();
}

void kl_kits_unlock(void) {
    kits_unlock();
}

/* Permissions after a restore: as locked or unlocked, by the LOCKED marker. */
void kl_kit_apply_modes(const char *tid) {
    char kit[PATH_MAX];
    snprintf(kit, sizeof(kit), "%s/%s", KL_KITS, tid);
    set_modes(kit, kl_kit_locked(tid));
}

bool kl_kit_in_use(const char *tid) {
    return kit_in_use(tid);
}
