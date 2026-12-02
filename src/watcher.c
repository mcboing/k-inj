/* k-inj: launch watcher.
 *
 * Mounts a title's kit fakelib over its sandbox's <x>/common/lib with a unionfs, before the game
 * process starts, plus nullfs mounts of /data and the USB / extended-storage drives, exactly as
 * Kraken Mount did on the proven installed launch. Ported from Kraken Mount src/launch.rs
 * (a port of ShadowMountPlus sm_fakelib.c and sm_game_lifecycle.c).
 *
 * Order: /mnt/sandbox vnode event (before spawn), NOTE_EXEC fallback, then unmount on NOTE_EXIT
 * (nullfs mounts at once, overlay after a grace) or when the sandbox dir goes.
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
#include <unistd.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "kl.h"

#define MAX_SESSIONS 16
#define MAX_DATA     12
#define MAX_KNOWN    256
#define NAME_LEN     64
#define KQ_TRIES     5       /* kevent failures in a row before the watcher gives up */
#define FAILED_RETRY_MS 5000ULL  /* a failed cleanup: how often what is left is tried again */
#define PID_UNKNOWN_TRIES 20     /* grace checks (RETRY_MS apart) that may extend it when the process list is unreadable */

typedef struct {
    char   path[PATH_MAX];
    fsid_t fsid;
} data_mnt_t;

typedef struct {
    bool       used;
    char       name[NAME_LEN];       /* sandbox dir, e.g. PPSA01494_000 */
    char       tid[TID_LEN + 1];
    char       lib[PATH_MAX];        /* <sandbox>/<x>/common/lib, "" until found */
    char       src[PATH_MAX];        /* kit fakelib */
    bool       overlay;              /* our unionfs is mounted */
    bool       views;                /* drive views only: switched on, but no kit file to mount */
    fsid_t     ofsid;
    data_mnt_t data[MAX_DATA];       /* our nullfs mounts, oldest first */
    int        ndata;
    pid_t      pid;                  /* 0 = not attached */
    uint64_t   grace;                /* 0 = none; after an exit: keep the overlay until then */
    bool       cleanup;
    uint64_t   deadline;             /* busy retries stop here; then MNT_FORCE */
    uint64_t   next;                 /* next cleanup try */
    bool       toasted;
    bool       applied;              /* a "kit applied" was shown: a "kit removed" follows at exit */
    char       verwarn[96];          /* appended to "kit applied" once per run: game updated since the kit */
    bool       dead;                 /* adopted: the game no longer runs in this sandbox */
    bool       failed;               /* cleanup failed: what is left is retried quietly, not forgotten */
    int        unknown;              /* grace checks that couldn't read the process list */
} session_t;

static int       g_kq = -1;
static session_t g_s[MAX_SESSIONS];
static char      g_known[MAX_KNOWN][NAME_LEN];
static uint32_t  g_known_ino[MAX_KNOWN];   /* each folder's inode: a folder recreated under the same
                                            * name is a new sandbox (0: unknown, compare names only) */
static int       g_nknown;

/* Name i of the known list is the same folder as (name, ino) now. */
static bool same_sandbox(int i, const char *name, uint32_t ino) {
    return !strcmp(g_known[i], name) && (!g_known_ino[i] || !ino || g_known_ino[i] == ino);
}
static struct { pid_t pid; uint64_t until; } g_pending[PENDING_MAX];
static int       g_npending;

/* ---------- sessions ---------- */

int kl_active_sessions(void) {
    int n = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        n += g_s[i].used;
    }
    return n;
}

static session_t *find_session(const char *name) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_s[i].used && !strcmp(g_s[i].name, name)) {
            return &g_s[i];
        }
    }
    return NULL;
}

static session_t *find_session_pid(pid_t pid) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_s[i].used && g_s[i].pid == pid) {
            return &g_s[i];
        }
    }
    return NULL;
}

static session_t *new_session(const char *name, const char *tid) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!g_s[i].used) {
            session_t *s = &g_s[i];
            memset(s, 0, sizeof(*s));
            s->used = true;
            snprintf(s->name, sizeof(s->name), "%s", name);
            snprintf(s->tid, sizeof(s->tid), "%s", tid);
            s->views = !kl_managed(tid);
            if (s->views) {
                kl_kit_fakelib(tid, s->src, sizeof(s->src));   /* nothing of it is mounted */
            } else {
                kl_kit_source(tid, s->src, sizeof(s->src));    /* the kit, or its switched-on files */
            }
            return s;
        }
    }
    kl_log(tid, "too many sessions; not tracking %s", name);
    return NULL;
}

static void schedule_cleanup(session_t *s, uint64_t now, uint64_t wait) {
    if (!s->cleanup) {
        s->cleanup = true;
        s->deadline = now + wait + CLEANUP_TIMEOUT_MS;
        s->next = now + (wait < RETRY_MS ? wait : RETRY_MS);
    }
}

/* ---------- stopping ----------
 * Once k-inj is stopping, nothing new is mounted: drive views mounted after the stop took ours out
 * would be left in the sandbox when the process ends. g_mount_mx is held around each mount the
 * watcher makes; kl_mounts_freeze() sets the flag and then takes it for good, so a mount already
 * under way finishes first and none starts after. The watcher only ever tries the lock, never waits. */
static pthread_mutex_t g_mount_mx = PTHREAD_MUTEX_INITIALIZER;
static bool            g_stopping;   /* atomic access */

bool kl_mounts_freeze(int ms) {
    __atomic_store_n(&g_stopping, true, __ATOMIC_RELEASE);
    for (int i = 0; i <= ms / 10; i++) {
        if (pthread_mutex_trylock(&g_mount_mx) == 0) {
            return true;
        }
        usleep(10 * 1000);
    }
    return false;
}

bool kl_stopping(void) {
    return __atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE);
}

static bool mount_gate(const char *tid, const char *what) {
    if (!kl_stopping() && pthread_mutex_trylock(&g_mount_mx) == 0) {
        if (!kl_stopping()) {
            return true;
        }
        pthread_mutex_unlock(&g_mount_mx);
    }
    kl_log(tid, "stopping: %s not mounted", what);
    return false;
}

static void mount_gate_done(void) {
    pthread_mutex_unlock(&g_mount_mx);
}

/* ---------- mounts ---------- */

static bool top_is_ours(session_t *s) {
    kl_mount_t t;
    return s->lib[0] && kl_top_mount(s->lib, &t) == 0 && !strcmp(t.on, s->lib) &&
           kl_is_our_overlay(&t, s->src);
}

/* Notifications name the game; one per event, nothing for games without a kit. */
static void notify_game(const char *tid, const char *fmt, const char *extra) {
    char name[128];
    kl_game_label(tid, name, sizeof(name));
    kl_notify(fmt, name, extra ? extra : "");
}

static void toast_fail(session_t *s, const char *why) {
    if (!s->toasted) {
        s->toasted = true;
        notify_game(s->tid, KL_NAME ": %s kit NOT applied: %s", why);
    }
}

/* Titles warned about this run: "updated since its kit was made" is said once per game. */
static char g_warned[32][TID_LEN + 1];
static int  g_nwarned;

static void version_check(session_t *s) {
    char kit_json[PATH_MAX], buf[16384], kv[32], iv[32];
    snprintf(kit_json, sizeof(kit_json), "%s/%s/kit.json", KL_KITS, s->tid);
    int fd = open(kit_json, O_RDONLY);
    if (fd < 0) {
        return;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';
    if (kl_json_string(buf, "content_version", kv, sizeof(kv)) && strcmp(kv, "unknown") &&
        kl_content_version(s->tid, iv, sizeof(iv)) && strcmp(kv, iv)) {
        kl_log(s->tid, "WARNING: kit was made for version %s, installed game is %s; applying anyway", kv, iv);
        for (int i = 0; i < g_nwarned; i++) {
            if (!strcmp(g_warned[i], s->tid)) {
                return;
            }
        }
        if (g_nwarned < 32) {
            snprintf(g_warned[g_nwarned++], TID_LEN + 1, "%s", s->tid);
        }
        snprintf(s->verwarn, sizeof(s->verwarn), "\nGame updated since the kit was made (%s, kit %s)", iv, kv);
    }
}

/* The unionfs of the kit over common/lib, then verify it is on top. */
static bool mount_overlay(session_t *s, const char *why) {
    uint64_t t0 = kl_now_ms();
    if (!mount_gate(s->tid, "kit")) {
        return false;
    }
    int mrc = kl_nmount_unionfs(s->src, s->lib);
    int merr = errno;
    mount_gate_done();
    if (mrc != 0) {
        errno = merr;
        int e = errno;
        kl_log(s->tid, "overlay mount FAILED (%s) errno=%d (%s): %s -> %s", why, e, strerror(e), s->src, s->lib);
        char why_s[64];
        snprintf(why_s, sizeof(why_s), "mount failed (errno %d)", e);
        toast_fail(s, why_s);
        return false;
    }
    kl_mount_t t;
    if (kl_top_mount(s->lib, &t) != 0 || strcmp(t.on, s->lib) || strcmp(t.fstype, "unionfs")) {
        kl_log(s->tid, "overlay mounted but not on top at %s (%s from %s)", s->lib, t.fstype, t.from);
        toast_fail(s, "overlay not on top");
        return false;
    }
    s->overlay = true;
    s->ofsid = t.fsid;
    kl_log(s->tid, "overlay MOUNTED (%s, nmount %llu ms): %s -> %s", why,
           (unsigned long long)(kl_now_ms() - t0), s->src, s->lib);
    if (!s->toasted) {
        s->toasted = true;
        s->applied = true;
        notify_game(s->tid, KL_NAME ": %s kit applied%s", s->verwarn);
    }
    return true;
}

/* Mounted /mnt/usbN and /mnt/extN (Kraken storage::mounted_aliases). */
static int mounted_aliases(char out[][16], int max) {
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all), k = 0;
    for (int i = 0; i < n && k < max; i++) {
        const char *on = all[i].on;
        bool usb = !strncmp(on, "/mnt/usb", 8) && on[8] >= '0' && on[8] <= '7' && on[9] == '\0';
        bool ext = !strncmp(on, "/mnt/ext", 8) && (on[8] == '0' || on[8] == '1') && on[9] == '\0';
        if (usb || ext) {
            bool dup = false;
            for (int j = 0; j < k; j++) {
                dup |= !strcmp(out[j], on);
            }
            if (!dup) {
                snprintf(out[k++], 16, "%s", on);
            }
        }
    }
    free(all);
    return k;
}

static void mount_dir(session_t *s, const char *path, const char *from, int flags) {
    kl_mount_t t;
    if (kl_top_mount(path, &t) == 0 && !strcmp(t.on, path) && !strcmp(t.fstype, "nullfs") &&
        (!strcmp(t.from, from) || (!strcmp(from, "/data") && !strcmp(t.from, "/user/data")))) {
        kl_log(s->tid, "sandbox %s already mounted from %s", from, t.from);
        return;
    }
    if (s->ndata >= MAX_DATA) {
        kl_log(s->tid, "sandbox %s: too many mounts; skipped", from);
        return;
    }
    if (kl_mkdirs(path, 0777) != 0) {
        kl_log(s->tid, "sandbox %s mkdir %s FAILED errno=%d (%s)", from, path, errno, strerror(errno));
        return;
    }
    if (!mount_gate(s->tid, from)) {
        return;
    }
    int mrc = kl_nmount_nullfs(from, path, flags);
    int merr = errno;
    mount_gate_done();
    if (mrc != 0) {
        errno = merr;
        kl_log(s->tid, "sandbox %s mount FAILED errno=%d (%s): %s", from, errno, strerror(errno), path);
        return;
    }
    if (kl_top_mount(path, &t) == 0 && !strcmp(t.on, path) && !strcmp(t.fstype, "nullfs")) {
        snprintf(s->data[s->ndata].path, PATH_MAX, "%s", path);
        s->data[s->ndata].fsid = t.fsid;
        s->ndata++;
        kl_log(s->tid, "sandbox %s MOUNTED: %s -> %s", from, from, path);
    } else {
        kl_log(s->tid, "sandbox %s mounted but not visible at %s", from, path);
    }
}

/* /data and every mounted drive alias into the sandbox. Never into /app0. */
static void mount_data(session_t *s) {
    char root[PATH_MAX], path[PATH_MAX];
    snprintf(root, sizeof(root), "%s/%s", SANDBOX_ROOT, s->name);
    snprintf(path, sizeof(path), "%s/data", root);
    mount_dir(s, path, "/data", 0);
    char al[12][16];
    int n = mounted_aliases(al, 12);
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s%s", root, al[i]);
        mount_dir(s, path, al[i], 0);
    }
}

/* Our nullfs mounts, newest first. Returns the errno of the first that stays, else 0. */
static int unmount_data(session_t *s, int flags) {
    int first = 0;
    data_mnt_t kept[MAX_DATA];
    int nk = 0;
    while (s->ndata > 0) {
        data_mnt_t *d = &s->data[--s->ndata];
        kl_mount_t t;
        int rc;
        if (kl_top_mount(d->path, &t) == 0 && !strcmp(t.on, d->path) && kl_same_fsid(&t.fsid, &d->fsid)) {
            rc = unmount(d->path, flags);
        } else {
            rc = kl_unmount_fsid(&d->fsid, flags);
        }
        if (rc == 0) {
            kl_log(s->tid, "sandbox nullfs UNMOUNTED: %s", d->path);
            /* Our mount point: an empty folder the console's teardown doesn't know ("remains in
             * FsSandbox root"). rmdir takes only an empty folder that nothing is mounted on. */
            rmdir(d->path);
            char *slash = strrchr(d->path, '/');
            if (slash && slash - d->path > 4 && !strncmp(slash - 4, "/mnt", 4)) {
                *slash = '\0';
                rmdir(d->path);   /* <sandbox>/mnt, once its last drive view is gone */
            }
        } else if (errno != ENOENT && errno != EINVAL) {
            if (!first) {
                first = errno;
            }
            kept[nk++] = *d;
        }
    }
    for (int i = nk - 1; i >= 0; i--) {
        s->data[s->ndata++] = kept[i];
    }
    return first;
}

/* One cleanup pass: nullfs mounts, then the overlay. errno of the first that stays, else 0. */
static int unmount_pass(session_t *s, bool force) {
    int flags = force ? MNT_FORCE : 0;
    int first = unmount_data(s, flags);
    if (!s->overlay) {
        return first;
    }
    kl_mount_t t;
    int rc;
    if (!s->lib[0]) {
        rc = kl_unmount_fsid(&s->ofsid, flags);
    } else if (kl_top_mount(s->lib, &t) != 0) {
        rc = (errno == ENOENT || errno == ENOTDIR) ? kl_unmount_fsid(&s->ofsid, flags) : -1;
    } else if (!strcmp(t.on, s->lib) && kl_same_fsid(&t.fsid, &s->ofsid)) {
        rc = unmount(s->lib, flags);
    } else {
        rc = kl_unmount_fsid(&s->ofsid, flags);
    }
    if (rc == 0) {
        kl_log(s->tid, "overlay UNMOUNTED%s: %s", force ? " (MNT_FORCE)" : "", s->lib);
        s->overlay = false;
    } else if (errno == ENOENT || errno == EINVAL) {
        kl_log(s->tid, "overlay already gone: %s", s->lib);
        s->overlay = false;
    } else if (!first) {
        first = errno ? errno : EIO;
    }
    return first;
}

/* ---------- fast path: sandbox seen ---------- */

/* Switched on, but no kit file to mount: why, once per launch. The sandbox gets the drive views alone. */
static void note_views_only(const char *tid) {
    char gone[512];
    int nmiss = kl_kit_missing(tid, gone, sizeof(gone));
    const char *why = !kl_kit_ready(tid) ? "the kit has no files" : "every kit file is switched off";
    if (nmiss) {
        kl_log(tid, "%s (missing: %s); drive views only", why, gone);
    } else {
        kl_log(tid, "%s; drive views only", why);
    }
}

static void fast_mount(const char *name, const char *tid) {
    uint64_t t0 = kl_now_ms();
    kl_log(tid, "sandbox seen: %s/%s", SANDBOX_ROOT, name);
    session_t *old = find_session(name);
    if (old) {
        kl_log(tid, "stale session on %s, unmounting it first", name);
        unmount_pass(old, false);
        old->used = false;
    }
    session_t *s = new_session(name, tid);
    if (!s) {
        return;
    }
    if (s->views) {
        note_views_only(tid);
    } else {
        version_check(s);
    }
    char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/%s", SANDBOX_ROOT, name);
    bool done = false;
    for (;;) {
        uint64_t waited = kl_now_ms() - t0;
        if (!s->lib[0]) {
            kl_find_lib(name, s->lib, sizeof(s->lib));
        }
        if (s->lib[0]) {
            kl_mount_t t;
            if (kl_top_mount(s->lib, &t) == 0 && !strcmp(t.on, s->lib)) {
                if (s->views) {
                    /* Same moment as with a kit: the sandbox is set up once common/lib is mounted. */
                    kl_log(tid, "common/lib ready after %llu ms; drive views only", (unsigned long long)waited);
                    mount_data(s);
                } else if (kl_is_our_overlay(&t, s->src)) {
                    kl_log(tid, "common/lib already has our overlay: %s", s->lib);
                    s->overlay = true;
                    s->applied = true;
                    s->ofsid = t.fsid;
                } else if (!strcmp(t.fstype, "unionfs")) {
                    kl_log(tid, "common/lib occupied by unionfs from %s; not mounting (another tool owns it)", t.from);
                    toast_fail(s, "common/lib used by another tool");
                } else {
                    kl_log(tid, "common/lib ready after %llu ms (%s from %s): %s",
                           (unsigned long long)waited, t.fstype, t.from, s->lib);
                    if (mount_overlay(s, "sandbox")) {
                        mount_data(s);
                    }
                }
                done = true;
            }
        }
        if (done) {
            break;
        }
        if (waited >= READY_WAIT_MS) {
            kl_log(tid, "common/lib not a mount point after %llu ms (lib=%s); waiting for exec",
                   (unsigned long long)waited, s->lib[0] ? s->lib : "not found");
            break;
        }
        if (!kl_is_dir(root)) {
            kl_log(tid, "sandbox vanished while waiting: %s", root);
            if (!s->overlay && !s->ndata) {
                s->used = false;
                return;
            }
            schedule_cleanup(s, kl_now_ms(), 0);
            break;
        }
        usleep(1000);
    }
}

static void note_unmanaged(const char *tid) {
    if (kl_kit_exists(tid)) {
        kl_log(tid, "kit present but not enabled (no %s/%s); not mounting", KL_ENABLED, tid);
    }   /* no kit: not ours, say nothing */
}

static void on_sandbox_change(void) {
    char now[MAX_KNOWN][NAME_LEN];
    uint32_t now_ino[MAX_KNOWN];
    int nnow = 0;
    DIR *d = opendir(SANDBOX_ROOT);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) && nnow < MAX_KNOWN) {
        if (e->d_name[0] != '.') {
            now_ino[nnow] = e->d_fileno;
            snprintf(now[nnow++], NAME_LEN, "%s", e->d_name);
        }
    }
    closedir(d);

    /* Gone: clean up any session of ours there. Events arriving together are merged, so a sandbox
     * removed and created again under the same name shows only as a new inode. */
    for (int i = 0; i < g_nknown; i++) {
        bool still = false;
        for (int j = 0; j < nnow && !still; j++) {
            still = same_sandbox(i, now[j], now_ino[j]);
        }
        session_t *s = still ? NULL : find_session(g_known[i]);
        if (s) {
            kl_log(s->tid, "sandbox gone: %s", s->name);
            s->grace = 0;
            schedule_cleanup(s, kl_now_ms(), 0);
            if (s->failed) {
                s->next = kl_now_ms();   /* what was left can usually go now */
            }
        }
    }
    /* New: the fast path for managed titles. */
    char fresh[MAX_KNOWN][NAME_LEN];
    int nfresh = 0;
    for (int j = 0; j < nnow; j++) {
        bool seen = false;
        for (int i = 0; i < g_nknown && !seen; i++) {
            seen = same_sandbox(i, now[j], now_ino[j]);
        }
        if (!seen) {
            bool renewed = false;
            for (int i = 0; i < g_nknown && !renewed; i++) {
                renewed = !strcmp(g_known[i], now[j]);
            }
            if (renewed) {
                char tid[TID_LEN + 1];
                kl_log(kl_sandbox_tid(now[j], tid) ? tid : NULL, "sandbox %s was removed and created again", now[j]);
            }
            snprintf(fresh[nfresh++], NAME_LEN, "%s", now[j]);
        }
    }
    memcpy(g_known, now, sizeof(now[0]) * (size_t)nnow);
    memcpy(g_known_ino, now_ino, sizeof(now_ino[0]) * (size_t)nnow);
    g_nknown = nnow;
    for (int j = 0; j < nfresh; j++) {
        char tid[TID_LEN + 1];
        if (!kl_sandbox_tid(fresh[j], tid)) {
            continue;
        }
        if (kl_switched_on(tid)) {
            fast_mount(fresh[j], tid);
        } else {
            note_unmanaged(tid);
        }
    }
}

/* ---------- exec fallback ---------- */

static void watch_exit(session_t *s, pid_t pid) {
    struct kevent k;
    /* EV_ADD replaces the tracked knote's fflags (ShadowMountPlus register_game_exit_watch). */
    EV_SET(&k, pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR, NOTE_EXIT, 0, NULL);
    if (kevent(g_kq, &k, 1, NULL, 0, NULL) != 0) {
        kl_log(s->tid, "exit watch pid=%d failed errno=%d", pid, errno);
        if (!kl_alive(pid)) {
            kl_log(s->tid, "pid=%d already exited; cleaning up: %s", pid, s->name);
            schedule_cleanup(s, kl_now_ms(), 0);
        }
    }
}

static void attach(pid_t pid, const char *tid) {
    session_t *s = find_session_pid(pid);
    if (!s) {
        char name[NAME_LEN];
        int rc = kl_resolve_sandbox(tid, name, sizeof(name));
        if (rc != 0) {
            kl_log(tid, "exec pid=%d: no sandbox (%s)", pid, rc == -EBUSY ? "two live sandboxes" : "not found");
            return;
        }
        s = find_session(name);
        if (!s) {
            s = new_session(name, tid);
            if (!s) {
                return;
            }
            if (s->views) {
                note_views_only(tid);
            } else {
                version_check(s);
            }
        }
    }
    if (!s->lib[0]) {
        kl_find_lib(s->name, s->lib, sizeof(s->lib));
    }
    bool on_top = !s->views && top_is_ours(s);
    kl_log(tid, "exec pid=%d sandbox=%s: %s", pid, s->name,
           s->views ? "drive views only" : on_top ? "overlay already there" : "overlay MISSING");
    s->grace = 0;
    if (s->cleanup) {
        s->cleanup = false;
        kl_log(tid, "pending cleanup cancelled by exec%s", s->failed ? " (it had failed; the game runs here again)" : "");
    }
    s->failed = false;
    if (s->views) {
        mount_data(s);   /* mount_dir keeps what is already there */
    } else if (!s->lib[0]) {
        kl_log(tid, "exec pid=%d: no <x>/common/lib in %s", pid, s->name);
        toast_fail(s, "no common/lib in sandbox");
    } else if (on_top) {
        mount_data(s);   /* a reused session: mount_dir keeps what is still there */
    } else {
        kl_mount_t t;
        if (kl_top_mount(s->lib, &t) == 0 && !strcmp(t.on, s->lib) && !strcmp(t.fstype, "unionfs")) {
            kl_log(tid, "common/lib occupied by unionfs from %s; not mounting (another tool owns it)", t.from);
            toast_fail(s, "common/lib used by another tool");
        } else if (mount_overlay(s, "exec fallback, after exec: may be too late for this launch")) {
            mount_data(s);
        }
    }
    if (s->pid != pid) {
        s->pid = pid;
        watch_exit(s, pid);
    }
}

static bool pending_has(pid_t pid) {
    for (int i = 0; i < g_npending; i++) {
        if (g_pending[i].pid == pid) {
            return true;
        }
    }
    return false;
}

static void on_exec(pid_t pid) {
    if (pending_has(pid)) {
        return;
    }
    char tid[TID_LEN + 1];
    if (kl_title_of(pid, tid)) {
        if (kl_switched_on(tid)) {
            attach(pid, tid);
        }
        kl_loaded_seen(pid, tid);   /* after the mount: what it loads is checked from 5 s on */
    } else if (kl_alive(pid) && g_npending < PENDING_MAX) {
        g_pending[g_npending].pid = pid;
        g_pending[g_npending].until = kl_now_ms() + PENDING_TIMEOUT_MS;
        g_npending++;
    }
}

static void poll_pending(void) {
    uint64_t now = kl_now_ms();
    for (int i = 0; i < g_npending;) {
        char tid[TID_LEN + 1];
        pid_t pid = g_pending[i].pid;
        bool found = kl_title_of(pid, tid);
        if (found || now >= g_pending[i].until || !kl_alive(pid)) {
            g_pending[i] = g_pending[--g_npending];
            if (found && kl_switched_on(tid)) {
                attach(pid, tid);
            }
            if (found) {
                kl_loaded_seen(pid, tid);
            }
            continue;
        }
        i++;
    }
}

/* ---------- exit and cleanup ---------- */

static void on_exit_pid(pid_t pid, int status) {
    for (int i = 0; i < g_npending; i++) {
        if (g_pending[i].pid == pid) {
            g_pending[i] = g_pending[--g_npending];
            break;
        }
    }
    uint64_t now = kl_now_ms();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session_t *s = &g_s[i];
        if (!s->used || s->pid != pid) {
            continue;
        }
        kl_log(s->tid, "exit pid=%d sandbox=%s status=0x%x", pid, s->name, status);
        /* Everything of ours goes at once, nullfs mounts first, then the overlay. Leaving the
         * overlay for ShellCore to take down makes its teardown hit EBUSY on common/lib and leave
         * the sandbox dir behind. A re-exec of the same title in this sandbox gets the overlay
         * back through the exec fallback (attach). */
        int code = unmount_pass(s, false);
        s->grace = 0;
        if (!code) {
            kl_log(s->tid, "cleanup done at exit: %s", s->name);
            if (s->applied) {
                notify_game(s->tid, KL_NAME ": %s kit removed%s", NULL);
            }
            s->used = false;
            continue;
        }
        kl_log(s->tid, "busy on exit errno=%d; retrying: %s", code, s->name);
        schedule_cleanup(s, now, 0);
    }
}

static bool newest_sandbox(const char *name, const char *tid);

/* A sandbox the console gave up on (Bug#20507 when a game closed with no k-inj running) holds, once
 * our mounts are gone, only the console's own read-only /system/common/lib on common/lib and empty
 * folders. That mount goes, then a fixed list of folders, deepest first, one rmdir each: nothing is
 * searched or followed, and rmdir takes only an empty folder nothing is mounted on, so a drive can't
 * be reached. Whatever is left stays until reboot. */
static void tidy_dead(session_t *s) {
    char root[PATH_MAX], p[PATH_MAX];
    snprintf(root, sizeof(root), "%s/%s", SANDBOX_ROOT, s->name);
    pid_t pid = kl_find_title_pid(s->tid);
    if (pid > 0 && newest_sandbox(s->name, s->tid)) {
        kl_log(s->tid, "tidy %s: the game is running again; left alone", s->name);
        return;
    }
    if (pid == KL_PID_UNKNOWN && newest_sandbox(s->name, s->tid)) {
        kl_log(s->tid, "tidy %s: the process list can't be read, so the game may be running; left alone", s->name);
        return;
    }
    if (s->lib[0]) {
        kl_mount_t t;
        if (kl_top_mount(s->lib, &t) == 0 && !strcmp(t.on, s->lib)) {
            if (strcmp(t.fstype, "nullfs") || strcmp(t.from, "/system/common/lib")) {
                kl_log(s->tid, "tidy %s: %s on common/lib is not the console's library view; left alone",
                       s->name, t.fstype);
                return;
            }
            if (unmount(s->lib, 0) != 0) {
                kl_log(s->tid, "tidy %s: console library view stays (errno=%d %s); left until reboot",
                       s->name, errno, strerror(errno));
                return;
            }
        }
        snprintf(p, sizeof(p), "%s", s->lib);
        for (int up = 0; up < 3; up++) {   /* common/lib, common, the random folder */
            rmdir(p);
            char *slash = strrchr(p, '/');
            if (!slash || (size_t)(slash - p) <= strlen(root)) {
                break;
            }
            *slash = '\0';
        }
    }
    snprintf(p, sizeof(p), "%s/data", root);
    rmdir(p);
    snprintf(p, sizeof(p), "%s/mnt", root);
    DIR *d = opendir(p);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] != '.') {
                char q[PATH_MAX];
                snprintf(q, sizeof(q), "%s/%s", p, e->d_name);
                rmdir(q);   /* an empty drive-view folder; a mounted or non-empty one stays */
            }
        }
        closedir(d);
        rmdir(p);
    }
    if (rmdir(root) == 0) {
        kl_log(s->tid, "tidy %s: removed; the console left it behind when the game closed", s->name);
        notify_game(s->tid, KL_NAME ": tidied up after %s%s", " (left from an earlier stop)");
    } else {
        kl_log(s->tid, "tidy %s: partly removed, the rest stays until reboot (errno=%d %s)", s->name, errno,
               strerror(errno));
    }
}

static void poll_cleanups(void) {
    uint64_t now = kl_now_ms();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        session_t *s = &g_s[i];
        if (!s->used || !s->cleanup || now < s->next) {
            continue;
        }
        if (s->failed) {
            /* Kept after a failed cleanup: a drive view left in a sandbox the console tears down later
             * is the danger (see kl_release_drives). Retried every few seconds, and at once when the
             * sandbox goes; a mount that is gone (ENOENT, EINVAL) is dropped. One line when done. */
            if (unmount_pass(s, false) == EBUSY) {
                unmount_pass(s, true);
            }
            if (!s->ndata && !s->overlay) {
                kl_log(s->tid, "cleanup done after the earlier failure: %s", s->name);
                if (s->dead) {
                    tidy_dead(s);
                }
                s->used = false;
            } else {
                s->next = now + FAILED_RETRY_MS;
            }
            continue;
        }
        if (s->grace) {
            if (!s->pid && now < s->grace) {
                /* Adopted with no pid: a game still starting gets the grace to show up. */
                pid_t pid = kl_find_title_pid(s->tid);
                if (pid > 0) {
                    kl_log(s->tid, "adopted session: game pid=%d found; watching it", pid);
                    attach(pid, s->tid);
                    continue;
                }
                if (pid == KL_PID_UNKNOWN && s->unknown < PID_UNKNOWN_TRIES) {
                    /* Couldn't check: don't let the grace run out on that, up to a limit. */
                    if (s->unknown++ == 0) {
                        kl_log(s->tid, "adopted session: process list unreadable; waiting before cleaning up");
                    }
                    s->grace += RETRY_MS;
                }
                s->next = now + RETRY_MS;
                continue;
            }
            /* A real exit: the teardown takes common/lib and our overlay with it. A spawn keeps it. */
            if (now < s->grace && s->overlay && top_is_ours(s)) {
                s->next = now + RETRY_MS;
                continue;
            }
            kl_log(s->tid, "no exec after exit (%s); cleaning up: %s",
                   now < s->grace ? "overlay taken down" : "wait over", s->name);
            s->grace = 0;
            s->deadline = now + CLEANUP_TIMEOUT_MS;
        }
        bool first = s->deadline - now + RETRY_MS > CLEANUP_TIMEOUT_MS;
        int code = unmount_pass(s, false);
        if (!code) {
            kl_log(s->tid, "cleanup done: %s", s->name);
            if (s->dead) {
                tidy_dead(s);
            } else if (s->applied) {
                notify_game(s->tid, KL_NAME ": %s kit removed%s", NULL);
            }
            s->used = false;
        } else if (code == EBUSY && now < s->deadline) {
            if (first) {
                kl_log(s->tid, "busy, retrying for %llu ms: %s", (unsigned long long)CLEANUP_TIMEOUT_MS, s->name);
            }
            s->next = now + RETRY_MS;
        } else {
            int forced = code == EBUSY ? unmount_pass(s, true) : code;
            if (!forced) {
                kl_log(s->tid, "cleanup done after MNT_FORCE: %s", s->name);
                if (s->dead) {
                    tidy_dead(s);
                }
                s->used = false;
            } else {
                kl_log(s->tid, "cleanup FAILED errno=%d; overlay=%d, %d nullfs mount(s) left in %s; "
                               "trying again every %llu s", forced, s->overlay, s->ndata, s->name,
                       (unsigned long long)(FAILED_RETRY_MS / 1000));
                notify_game(s->tid, KL_NAME ": %s cleanup FAILED, see log%s", NULL);
                s->failed = true;
                s->pid = 0;   /* the game is gone: a later process with this pid is not ours */
                s->next = now + FAILED_RETRY_MS;
            }
        }
    }
}

/* ---------- adoption ---------- */

/* The sandbox number: PPSA01494_002 -> 2. */
static int sandbox_num(const char *name) {
    const char *us = strrchr(name, '_');
    return us ? atoi(us + 1) : -1;
}

/* Whether name is the newest sandbox of its title. When a game's sandbox can't be taken down, the
 * console leaves it and starts the next launch in a new one (_000 stuck -> _001): only the newest
 * can hold the running game. */
static bool newest_sandbox(const char *name, const char *tid) {
    int mine = sandbox_num(name);
    for (int k = 0; k < g_nknown; k++) {
        char t[TID_LEN + 1];
        if (kl_sandbox_tid(g_known[k], t) && !strcmp(t, tid) && sandbox_num(g_known[k]) > mine) {
            return false;
        }
    }
    return true;
}

/* Our mounts left by an earlier k-inj, in each sandbox. Three cases:
 *  - the game still runs in it: watch it and clean up at its exit (stopped mid-game, restarted);
 *  - no game yet, newest sandbox: give a starting game the grace, then clean up;
 *  - an older sandbox of the title (the game closed while k-inj was off): nothing runs there any
 *    more, so our mounts go now. The console's own teardown of such a sandbox takes our overlay
 *    off common/lib but stops at its own mount under it (Bug#20507 in the klog) and leaves the
 *    sandbox, our /data and drive mounts included, until reboot. */
static void adopt(void) {
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    if (n < 0) {
        kl_log(NULL, "adopt: mount table unreadable errno=%d", errno);
        return;
    }
    char al[12][16];
    int nal = mounted_aliases(al, 12);
    for (int k = 0; k < g_nknown; k++) {
        const char *name = g_known[k];
        char tid[TID_LEN + 1], lib[PATH_MAX] = "", src[PATH_MAX] = "", root[PATH_MAX];
        if (!kl_sandbox_tid(name, tid)) {
            continue;
        }
        kl_find_lib(name, lib, sizeof(lib));   /* may be gone in a half torn-down sandbox */
        snprintf(root, sizeof(root), "%s/%s", SANDBOX_ROOT, name);
        bool overlay = false;
        fsid_t ofsid;
        memset(&ofsid, 0, sizeof(ofsid));
        for (int i = 0; i < n; i++) {
            if (lib[0] && !strcmp(all[i].on, lib) && kl_is_kit_overlay(&all[i], tid)) {
                overlay = true;
                ofsid = all[i].fsid;
                snprintf(src, sizeof(src), "%s", all[i].from + (strncmp(all[i].from, "<above>:", 8) ? 0 : 8));
            }
        }
        /* Ours only: from == the alias itself (the system's own /data is from /user/data). */
        data_mnt_t data[MAX_DATA];
        int ndata = 0;
        for (int a = -1; a < nal; a++) {
            const char *from = a < 0 ? "/data" : al[a];
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s%s", root, from);
            for (int i = 0; i < n && ndata < MAX_DATA; i++) {
                if (!strcmp(all[i].on, path) && !strcmp(all[i].fstype, "nullfs") && !strcmp(all[i].from, from)) {
                    snprintf(data[ndata].path, PATH_MAX, "%s", path);
                    data[ndata].fsid = all[i].fsid;
                    ndata++;
                }
            }
        }
        /* Data mounts alone count only where a kit of ours exists: anything else mounting /data into
         * a sandbox isn't ours to take. */
        if (!overlay && (!ndata || !kl_kit_exists(tid))) {
            continue;
        }
        session_t *s = new_session(name, tid);
        if (!s) {
            break;
        }
        snprintf(s->lib, sizeof(s->lib), "%s", lib);
        if (src[0]) {
            snprintf(s->src, sizeof(s->src), "%s", src);   /* what is mounted, kit or active dir */
        }
        s->overlay = overlay;
        s->views = !overlay;
        s->ofsid = ofsid;
        s->toasted = true;
        memcpy(s->data, data, sizeof(data));
        s->ndata = ndata;
        uint64_t now = kl_now_ms();
        pid_t pid = kl_find_title_pid(tid);
        /* Dead: an older sandbox of the title, or no game and the overlay already gone (the console
         * takes it down when the game closes; a game still starting would have it). A process list
         * that can't be read proves nothing: such a sandbox gets the grace, which checks again. */
        if (!newest_sandbox(name, tid) || (pid == -1 && !overlay)) {
            kl_log(tid, "adopted %s: the game no longer runs in it (overlay %s, %d data mount(s)); "
                        "removing them now", name, overlay ? "still on" : "already off", ndata);
            s->cleanup = true;
            s->dead = true;
            s->deadline = now + CLEANUP_TIMEOUT_MS;
            s->next = now;
            continue;
        }
        if (pid > 0) {
            s->pid = pid;
            s->applied = overlay;
            watch_exit(s, pid);
            if (overlay) {
                notify_game(tid, KL_NAME ": took over %s%s", "'s kit from the earlier k-inj");
            }
        } else if (s->ndata) {
            kl_log(tid, "adopted %s: no game process, %d sandbox mount(s) left; cleaning up after the grace", name, s->ndata);
            s->grace = now + EXIT_GRACE_MS;
            s->cleanup = true;
            s->deadline = now + EXIT_GRACE_MS + CLEANUP_TIMEOUT_MS;
            s->next = now + RETRY_MS;
        } else {
            kl_log(tid, "adopted %s: no game process; keeping the overlay until the sandbox goes", name);
        }
        kl_log(tid, "adopted %s: overlay %s%s, %d data mount(s), pid=%d", name, overlay ? "on " : "off",
               overlay ? lib : "", s->ndata, pid);
    }
    free(all);
}

/* ---------- main loop ---------- */

int kl_watch(void) {
    g_kq = kqueue();
    if (g_kq < 0) {
        kl_log(NULL, "kqueue failed errno=%d", errno);
        return -1;
    }
    struct kevent k;
    pid_t syscore = kl_find_pid("SceSysCore.elf", -1);
    if (syscore > 0) {
        EV_SET(&k, syscore, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR, NOTE_FORK | NOTE_EXEC | NOTE_TRACK, 0, NULL);
        if (kevent(g_kq, &k, 1, NULL, 0, NULL) == 0) {
            kl_log(NULL, "watching SceSysCore pid=%d (NOTE_FORK|NOTE_EXEC|NOTE_TRACK)", syscore);
        } else {
            kl_log(NULL, "SceSysCore pid=%d proc watch failed errno=%d; no exec fallback", syscore, errno);
        }
    } else {
        kl_log(NULL, "SceSysCore.elf not found; no exec fallback");
    }
    int fd = open(SANDBOX_ROOT, O_RDONLY);
    bool vnode_ok = false;
    if (fd >= 0) {
        EV_SET(&k, fd, EVFILT_VNODE, EV_ADD | EV_ENABLE | EV_CLEAR,
               NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0, NULL);
        vnode_ok = kevent(g_kq, &k, 1, NULL, 0, NULL) == 0;
        if (!vnode_ok) {
            kl_log(NULL, "%s vnode watch failed errno=%d", SANDBOX_ROOT, errno);
        }
    } else {
        kl_log(NULL, "open %s failed errno=%d", SANDBOX_ROOT, errno);
    }
    kl_log(NULL, "watching %s (%s)", SANDBOX_ROOT, vnode_ok ? "EVFILT_VNODE" : "polling every 250 ms");

    /* Initial listing: existing sandboxes are not "new" (they are adopted instead). */
    DIR *d = opendir(SANDBOX_ROOT);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && g_nknown < MAX_KNOWN) {
            if (e->d_name[0] != '.') {
                g_known_ino[g_nknown] = e->d_fileno;
                snprintf(g_known[g_nknown++], NAME_LEN, "%s", e->d_name);
            }
        }
        closedir(d);
    }
    adopt();
    poll_cleanups();

    struct kevent ev[16];
    int kq_fail = 0;
    for (;;) {
        uint64_t now = kl_now_ms();
        uint64_t wait = vnode_ok ? IDLE_WAIT_MS : RETRY_MS;
        if (g_npending && wait > PENDING_POLL_MS) {
            wait = PENDING_POLL_MS;
        }
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (g_s[i].used && g_s[i].cleanup) {
                uint64_t dd = g_s[i].next > now ? g_s[i].next - now : 0;
                if (dd < wait) {
                    wait = dd;
                }
            }
        }
        int staged = kl_kit_commit_staged();
        if (staged == 2 && wait > 1000) {
            wait = 1000;   /* the kits were busy: never wait for them, look again in a second */
        } else if (staged == 1 && wait > 5000) {
            wait = 5000;   /* a rebuild waits for its game to close: look again soon */
        }
        uint64_t lw = kl_loaded_poll(now);
        if (lw < wait) {
            wait = lw;
        }
        struct timespec ts = {(time_t)(wait / 1000), (long)((wait % 1000) * 1000000)};
        int n = kevent(g_kq, NULL, 0, ev, 16, &ts);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            /* A one-off error shouldn't end the payload: a few tries, then main() takes our drive
             * views out before exiting, as a stop does. */
            if (++kq_fail < KQ_TRIES) {
                kl_log(NULL, "kevent wait failed errno=%d; trying again (%d of %d)", errno, kq_fail, KQ_TRIES - 1);
                usleep(200 * 1000);
                continue;
            }
            kl_log(NULL, "kevent wait failed errno=%d %d times in a row; watcher stops", errno, kq_fail);
            break;
        }
        kq_fail = 0;
        /* The sandbox dir is the earlier signal: handle it before execs from the same batch. */
        bool vn = !vnode_ok;
        for (int i = 0; i < n; i++) {
            vn |= ev[i].filter == EVFILT_VNODE;
        }
        if (vn) {
            on_sandbox_change();
        }
        for (int i = 0; i < n; i++) {
            if (ev[i].filter != EVFILT_PROC) {
                continue;
            }
            pid_t pid = (pid_t)ev[i].ident;
            if (ev[i].fflags & NOTE_TRACKERR) {
                kl_log(NULL, "NOTE_TRACKERR pid=%d", pid);
            }
            if (ev[i].fflags & NOTE_EXEC) {
                on_exec(pid);
            }
            if (ev[i].fflags & NOTE_EXIT) {
                on_exit_pid(pid, (int)ev[i].data);
            }
        }
        poll_pending();
        poll_cleanups();
    }
    if (fd >= 0) {
        close(fd);
    }
    close(g_kq);
    return -1;
}
