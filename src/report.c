/* k-inj: error reports ("Error Submission").
 *
 * A tester arms a report for one title before launching it. The report then covers that one whole
 * run, from the launch request to the moment the game process is gone, and is only finished then:
 *
 *   reports/ARMED              armed title, one line: <TID> <unix time armed>
 *   reports/<TID>/partial/     the run being recorded (kept if k-inj stops or the console
 *                              restarts; the next k-inj start finishes it as incomplete)
 *   reports/<TID>/<stamp>/     finished reports, newest 3 per title, 100 MB in all
 *
 * Every report has the same files (see FILES); a part that couldn't be captured says so and why.
 * Nothing in a report changes how the game launches. The kernel log comes from the kernel's own
 * buffer (klogbuf.c); IPs, e-mail addresses and user IDs are masked in every file (mask.c).
 *
 * Copyright (C) 2026 mcboing. GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>
#endif

#include "kl.h"

#define FORMAT          "k-inj-report-1"
#define KEEP_PER_TITLE  3
#define KEEP_TOTAL      (100ULL * 1024 * 1024)
#define KLOG_CAP        (8ULL * 1024 * 1024)
#define LIST_CAP        5000
#define PRE_LAUNCH_MS   3000ULL
#define PRE_MAX         400
#define TICK_US         250000
#define MENU_MS         60000ULL    /* no save this long after the title screen's reads = stuck at a menu */
#define SPLASH_MS       60000ULL
#define EARLY_MS        60000ULL
#define CPU_RING        128         /* 0.5 s samples: a minute of history */

static const char *const FILES =
    "verdict.txt      the result in one line, how the run ended, and hints\n"
    "report.json      the same, for tools\n"
    "run.txt          the run's timeline (launch, on screen, saves, end)\n"
    "kinj.log         k-inj's own log lines for this run\n"
    "kit.txt          the kit: each file, on/off, size, SHA-256, identity, loaded or not\n"
    "game.txt         game version details (param.json fields), eboot SDK, where it was found\n"
    "game-param.json  the game's param.json\n"
    "folder.txt       file names and sizes in the game folder (no contents)\n"
    "loaded.txt       the modules the game loaded, at 5 s, 30 s, 2 min, 10 min\n"
    "imports.json     what the game imports, and why each kit file is needed\n"
    "activity.csv     CPU, memory, threads and wait state over time\n"
    "kernel.log       the console's system log from arming to exit (masked)\n"
    "setup.txt        firmware, k-inj, payloads running, free space, uptime\n"
    "history.txt      earlier reports for this title\n"
    "what-you-saw.txt what the tester saw (added at download, when given)\n";

typedef enum { PH_IDLE, PH_ARMED, PH_RUNNING } phase_t;

static struct {
    pthread_mutex_t mx;
    phase_t  phase;
    char     tid[TID_LEN + 1];
    time_t   armed_at;
    uint64_t arm_ms, launch_ms, pid_ms, last_sample_ms;
    pid_t    pid;
    bool     pid_gone;
    uint64_t gone_ms;
    int      slot;
    FILE    *klog, *timeline, *activity;
    uint64_t klog_bytes;
    bool     klog_trimmed, gap;
    kl_run_t run;
    char     pre[PRE_MAX][256];
    uint64_t pre_at[PRE_MAX];
    int      npre, pre_head;
    int      snaps_done;            /* module snapshots taken (5 s, 30 s, 2 min, 10 min) */
    int      last_mods, mods_at_5s, kit_mods;
    uint64_t mods_changed_ms;
    double   last_cpu_s;
    uint64_t cpu_t[CPU_RING];       /* recent CPU samples, for "CPU near zero" */
    double   cpu_v[CPU_RING];
    int      ncpu, cpu_head;
    char     kit_loaded[512];       /* kit files the game loaded (last module snapshot) */
    bool     mods_seen;             /* at least one module list was read */
    char     crash[96];             /* "# exception: ..." from the game's crash block */
    bool     in_crash, ampr_errors;
    bool     started_collect;
} g = {.mx = PTHREAD_MUTEX_INITIALIZER, .slot = -1};

/* ---------- small helpers ---------- */

static void kl_firmware(char *out, size_t len) {
#ifdef __FreeBSD__
    uint32_t fw = kernel_get_fw_version();
    snprintf(out, len, "%x.%02x (0x%08x)", (fw >> 24) & 0xff, (fw >> 16) & 0xff, fw);
#else
    snprintf(out, len, "host build");
#endif
}

static void close_files(void) {
    FILE **fs[] = {&g.klog, &g.timeline, &g.activity};
    for (size_t i = 0; i < sizeof(fs) / sizeof(fs[0]); i++) {
        if (*fs[i]) {
            fclose(*fs[i]);
            *fs[i] = NULL;
        }
    }
}

/* Game CPU seconds used in the last 30 s of the run (from the activity samples). */
static double recent_cpu(void) {
    if (!g.ncpu) {
        return -1;
    }
    int last = (g.cpu_head + g.ncpu - 1) % CPU_RING;
    for (int k = g.ncpu - 1; k >= 0; k--) {
        int i = (g.cpu_head + k) % CPU_RING;
        if (g.cpu_t[last] - g.cpu_t[i] >= 30000) {
            return g.cpu_v[last] - g.cpu_v[i];
        }
    }
    return -1;   /* the run was shorter than 30 s */
}

static void rdir(char *out, size_t len, const char *tid, const char *leaf) {
    snprintf(out, len, "%s/%s/%s", KL_REPORTS, tid, leaf);
}

static void partial_path(char *out, size_t len, const char *file) {
    snprintf(out, len, "%s/%s/partial/%s", KL_REPORTS, g.tid, file);
}

static FILE *popen_partial(const char *file, const char *mode) {
    char p[PATH_MAX];
    partial_path(p, sizeof(p), file);
    return fopen(p, mode);
}

static void write_partial(const char *file, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void write_partial(const char *file, const char *fmt, ...) {
    FILE *f = popen_partial(file, "a");
    if (!f) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static double since(uint64_t from, uint64_t now) {
    return from && now > from ? (double)(now - from) / 1000.0 : 0.0;
}

static void iso(time_t t, char *out, size_t len) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---------- the process (console only) ---------- */

typedef struct {
    bool   ok;
    double cpu_s;
    double rss_mb;
    int    threads;
    char   state[12];
    char   wmesg[12];
} psample_t;

static void sample(pid_t pid, psample_t *s) {
    memset(s, 0, sizeof(*s));
#ifdef __FreeBSD__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    unsigned char buf[2048];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len < sizeof(struct kinfo_proc) - 64) {
        return;
    }
    const struct kinfo_proc *k = (const void *)buf;
    s->ok = true;
    s->cpu_s = (double)k->ki_runtime / 1e6;
    s->rss_mb = (double)k->ki_rssize * (double)getpagesize() / (1024.0 * 1024.0);
    s->threads = k->ki_numthreads;
    static const char *const st[] = {"?", "idle", "running", "sleeping", "stopped", "zombie", "waiting", "locked"};
    snprintf(s->state, sizeof(s->state), "%s", k->ki_stat >= 0 && k->ki_stat <= 7 ? st[(int)k->ki_stat] : "?");
    memcpy(s->wmesg, k->ki_wmesg, sizeof(s->wmesg) - 1);
    s->wmesg[sizeof(s->wmesg) - 1] = '\0';
#else
    (void)pid;
#endif
}

/* Payload processes (".elf", not Sony's own) with their memory, one per line. */
static void payloads(FILE *f) {
#ifdef __FreeBSD__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0) {
        fprintf(f, "payloads: not available (process list refused, errno=%d)\n", errno);
        return;
    }
    len += len / 4;
    unsigned char *b = malloc(len);
    if (!b || sysctl(mib, 4, b, &len, NULL, 0) != 0) {
        free(b);
        fprintf(f, "payloads: not available (process list unreadable)\n");
        return;
    }
    static const char *const sys[] = {"SceSysCore.elf", "SceSysAvControl.elf", "orbis_audiod.elf",
                                      "AgcCompositor.elf", "fs_cleaner.elf", NULL};
    fprintf(f, "payloads running (name, memory):\n");
    int size = 0;
    for (size_t off = 0; off + 616 <= len; off += (size_t)size) {
        memcpy(&size, b + off, 4);
        if (size < 616 || (size_t)size > len - off) {
            break;
        }
        const struct kinfo_proc *k = (const void *)(b + off);
        char comm[24];
        snprintf(comm, sizeof(comm), "%s", k->ki_comm);
        size_t n = strlen(comm);
        bool skip = n < 5 || strcmp(comm + n - 4, ".elf") != 0;
        for (int i = 0; !skip && sys[i]; i++) {
            skip = !strcmp(comm, sys[i]);
        }
        if (!skip) {
            fprintf(f, "  %-24s %6.1f MB\n", comm, (double)k->ki_rssize * (double)getpagesize() / (1024.0 * 1024.0));
        }
    }
    free(b);
#else
    fprintf(f, "payloads: not available (host build)\n");
#endif
}

/* ---------- kernel log subscriber ---------- */

static bool important(const char *l) {
    static const char *const keys[] = {"[K-INJ]", "launchApp(", "AppScreen", "SplashScreen", "libSceSaveData",
                                       "notifyAppCrash", "fatal signal", "BlockingKill", "KillApp", "ProcessTerm",
                                       "has been timed out", "frozen", "No heart beat", "FsReadErrorScene",
                                       "[rtld]", "LocusPocus", "ampr", "dlc_emu", "APR_", "coredump", NULL};
    for (int i = 0; keys[i]; i++) {
        if (strstr(l, keys[i])) {
            return true;
        }
    }
    return false;
}

static void put_klog(const char *line, uint64_t at) {
    if (!g.klog) {
        return;
    }
    if (g.klog_bytes >= KLOG_CAP && !important(line)) {
        if (!g.klog_trimmed) {
            g.klog_trimmed = true;
            fprintf(g.klog, "+%.3f [report] kernel log reached %llu MB: from here only k-inj lines, "
                    "markers, crash blocks, save lines and the exit are kept\n",
                    since(g.launch_ms ? g.launch_ms : g.arm_ms, at), KLOG_CAP / (1024 * 1024));
        }
        return;
    }
    double t = g.launch_ms && at >= g.launch_ms ? since(g.launch_ms, at) : -since(at, g.launch_ms);
    int n = fprintf(g.klog, "%+.3f %s\n", t, line);   /* seconds from the launch request */
    if (n > 0) {
        g.klog_bytes += (uint64_t)n;
    }
}

static void timeline_sink(const char *tid, const char *msg, void *ctx) {
    (void)ctx;
    if (g.timeline && !strcmp(tid, g.tid)) {
        fprintf(g.timeline, "%s %s\n", tid, msg);
        fflush(g.timeline);
    }
}

static void on_klog(const char *line, uint64_t now, void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&g.mx);
    if (g.phase == PH_ARMED && !strcmp(line, KL_KLOG_GAP)) {
        /* lost lines before the launch don't matter */
    } else if (g.phase == PH_ARMED) {
        /* keep the last few seconds before the launch */
        int i = (g.pre_head + g.npre) % PRE_MAX;
        if (g.npre == PRE_MAX) {
            g.pre_head = (g.pre_head + 1) % PRE_MAX;
            i = (g.pre_head + PRE_MAX - 1) % PRE_MAX;
        } else {
            g.npre++;
        }
        snprintf(g.pre[i], sizeof(g.pre[i]), "%s", line);
        g.pre_at[i] = now;
        char key[48];
        snprintf(key, sizeof(key), "launchApp(%s)", g.tid);
        if (strstr(line, key) && !strstr(line, "[K-INJ]")) {
            g.phase = PH_RUNNING;
            g.launch_ms = now;
            for (int k = 0; k < g.npre; k++) {
                int j = (g.pre_head + k) % PRE_MAX;
                if (now - g.pre_at[j] <= PRE_LAUNCH_MS) {
                    put_klog(g.pre[j], g.pre_at[j]);
                }
            }
            g.npre = 0;
            kl_run_init(&g.run);
            kl_run_line(&g.run, line, now, timeline_sink, NULL);
        }
    } else if (g.phase == PH_RUNNING) {
        if (!strcmp(line, KL_KLOG_GAP)) {
            g.gap = true;
            if (g.klog) {
                fprintf(g.klog, "+%.3f [report] lines were lost here (the kernel's buffer overflowed)\n", since(g.launch_ms, now));
            }
        } else {
            put_klog(line, now);
            if (strstr(line, "A user thread receives a fatal signal")) {
                g.in_crash = true;
            } else if (g.in_crash && !g.crash[0] && strstr(line, "# exception:")) {
                const char *x = strstr(line, "# exception:") + 12;
                while (*x == ' ') {
                    x++;
                }
                snprintf(g.crash, sizeof(g.crash), "%s", x);
            }
            if (strstr(line, "SCE_AMPR_ERROR") || strstr(line, "Apr read failure")) {
                g.ampr_errors = true;
            }
            if (g.run.active) {
                kl_run_line(&g.run, line, now, timeline_sink, NULL);
            }
        }
    }
    pthread_mutex_unlock(&g.mx);
}

/* ---------- what is collected during the run ---------- */

static void collect_kit(void) {
    FILE *f = popen_partial("kit.txt", "w");
    if (!f) {
        return;
    }
    char fakelib[PATH_MAX];
    kl_kit_fakelib(g.tid, fakelib, sizeof(fakelib));
    bool ready = kl_kit_ready(g.tid), enabled = kl_enabled(g.tid);
    int nfiles = 0, noff = 0;
    DIR *dc = ready ? opendir(fakelib) : NULL;
    struct dirent *ec;
    while (dc && (ec = readdir(dc))) {
        if (ec->d_name[0] != '.') {
            nfiles++;
            noff += kl_file_off(g.tid, ec->d_name);
        }
    }
    if (dc) {
        closedir(dc);
    }
    /* Switched on with a kit folder = drive views at least; the kit's files only when one is on. */
    bool exists = kl_kit_exists(g.tid), views = enabled && exists;
    const char *mounted = !views ? " (nothing mounted)"
                          : !ready ? " (drive views only: /data and the mounted drives, no libraries)"
                          : nfiles && noff == nfiles ? "; every file switched off (drive views only: /data and the "
                                                       "mounted drives, no libraries)"
                          : "";
    fprintf(f, "kit: %s; injection %s%s\n", ready ? "present" : exists ? "present, no files" : "none",
            enabled ? "on" : "off", mounted);
    DIR *d = ready ? opendir(fakelib) : NULL;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char p[PATH_MAX], sha[65] = "?";
        snprintf(p, sizeof(p), "%s/%s", fakelib, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        kl_sha256_file(p, sha);
        kl_ident_t id;
        kl_ident_file(p, &id);
        char label[96] = "";
        kl_build_label_in(p, label, sizeof(label));
        fprintf(f, "  %-34s %-3s %9lld B sha256=%s module=%s %s sdk=%s %s%s%s\n", e->d_name,
                kl_file_off(g.tid, e->d_name) ? "OFF" : "on", (long long)st.st_size, sha,
                id.module[0] ? id.module : "?", id.mver, id.sdk[0] ? id.sdk : "?",
                id.embedded[0] ? id.embedded : id.build, label[0] ? " label=" : "", label);
    }
    if (d) {
        closedir(d);
    }
    if (!ready) {
        fprintf(f, "  (%s: the game runs with the console's own libraries)\n",
                exists ? "the kit has no files" : "no kit for this title");
    }
    fclose(f);
}

static void list_tree(FILE *f, const char *dir, const char *rel, int depth, int *count, bool full) {
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[PATH_MAX], r[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        snprintf(r, sizeof(r), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        struct stat st;
        if (lstat(p, &st) != 0) {
            continue;
        }
        bool paks = !strcasecmp(e->d_name, "Paks");
        if (S_ISDIR(st.st_mode)) {
            if (*count < LIST_CAP || full) {
                fprintf(f, "%s/\n", r);
            }
            if (depth > 0 || paks || full) {
                list_tree(f, p, r, depth - 1, count, full || paks);
            }
            continue;
        }
        (*count)++;
        if (*count <= LIST_CAP || full) {
            fprintf(f, "%12lld  %s%s\n", (long long)st.st_size, r, st.st_size == 0 ? "   <-- EMPTY" : "");
        }
    }
    closedir(d);
}

static void collect_game(void) {
    kl_game_t gm;
    kl_game_find(g.tid, &gm);
    FILE *f = popen_partial("game.txt", "w");
    if (f) {
        fprintf(f, "title: %s\n", g.tid);
        fprintf(f, "game files: %s\n", gm.app[0] ? gm.app : "not readable");
        fprintf(f, "backport folder: %s\n", gm.backport[0] ? gm.backport : "none");
        fprintf(f, "fakelib in the game: %s\n", gm.libdir[0] ? gm.libdir : "none");
        fprintf(f, "dlc_emu.ini: %s\n", gm.dlc_ini ? "present" : "absent");
        if (gm.eboot[0]) {
            kl_dyn_t dy;
            memset(&dy, 0, sizeof(dy));
            bool readable = kl_dyn_read(gm.eboot, &dy) == 0;
            fprintf(f, "eboot.bin: %s\n", readable ? "readable (fake-signed)" : dy.why[0] ? dy.why : "not readable");
            if (readable) {
                fprintf(f, "eboot imports %d functions from %d libraries\n", dy.nimp, dy.nlibs);
            }
            kl_dyn_free(&dy);
            static const char *const svc[] = {"libScePlayGo", "libSceAppContent", "libSceNpEntitlementAccess",
                                              "libSceAmpr", "libSceGameUpdate", NULL};
            fprintf(f, "eboot imports:");
            for (int i = 0; svc[i]; i++) {
                fprintf(f, " %s=%s", svc[i], kl_imports_module(gm.eboot, svc[i]) ? "yes" : "no");
            }
            fprintf(f, "\n");
        } else {
            fprintf(f, "eboot.bin: not found\n");
        }
        fclose(f);
    }
    char src[PATH_MAX], dst[PATH_MAX];
    snprintf(src, sizeof(src), "%s/%s/param.json", KL_APPMETA, g.tid);
    partial_path(dst, sizeof(dst), "game-param.json");
    FILE *in = fopen(src, "r"), *out = in ? fopen(dst, "w") : NULL;
    char buf[8192];
    size_t n;
    while (in && out && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        fwrite(buf, 1, n, out);
    }
    if (in) {
        fclose(in);
    }
    if (out) {
        fclose(out);
    } else {
        write_partial("game.txt", "param.json: not available (%s)\n", strerror(errno));
    }
    f = popen_partial("folder.txt", "w");
    if (f) {
        if (gm.app[0]) {
            int count = 0;
            fprintf(f, "%s (three folder levels; the Unreal Paks folder in full; sizes in bytes)\n", gm.app);
            list_tree(f, gm.app, "", 2, &count, false);
            if (count > LIST_CAP) {
                fprintf(f, "... %d more files not listed (limit %d)\n", count - LIST_CAP, LIST_CAP);
            }
        } else {
            fprintf(f, "not available: the game's files were not readable\n");
        }
        fclose(f);
    }
}

static void collect_setup(void) {
    FILE *f = popen_partial("setup.txt", "w");
    if (!f) {
        return;
    }
    char fw[32] = "?";
    kl_firmware(fw, sizeof(fw));
    fprintf(f, "k-inj %s\nfirmware %s\n", KL_VERSION, fw);
    fprintf(f, "uptime: %.0f min\n", (double)kl_now_ms() / 60000.0);
    struct statvfs sv;
    if (statvfs(KL_ROOT, &sv) == 0) {
        fprintf(f, "free space on /data: %.1f GB\n", (double)sv.f_bavail * (double)sv.f_frsize / 1e9);
    }
    payloads(f);
    fprintf(f, "kstuff/elfldr versions: not available (their start-up lines are gone from the kernel log by now)\n");
    fclose(f);
}

static void snapshot_modules(uint64_t now, bool only_if_changed) {
    kl_pmod_t *mods = calloc(512, sizeof(*mods));
    if (!mods) {
        return;
    }
    int n = kl_proc_modules(g.pid, mods, 512);
    if (only_if_changed && n >= 0 && n == g.last_mods) {
        free(mods);
        return;
    }
    FILE *f = popen_partial("loaded.txt", "a");
    if (f) {
        if (n < 0) {
            fprintf(f, "== at %.0f s: not available (module list refused)\n", since(g.launch_ms, now));
        } else {
            /* kit files show up in the sandbox's common/lib like the console's own: match by name
             * against the kit files that are switched on */
            char fakelib[PATH_MAX];
            kl_kit_fakelib(g.tid, fakelib, sizeof(fakelib));
            bool mounted = kl_enabled(g.tid) && kl_kit_ready(g.tid);
            int kit = 0;
            g.kit_loaded[0] = '\0';
            for (int i = 0; mounted && i < n; i++) {
                const char *base = strrchr(mods[i].path, '/');
                base = base ? base + 1 : mods[i].path;
                char kp[PATH_MAX];
                snprintf(kp, sizeof(kp), "%s/%s", fakelib, base);
                if (strstr(mods[i].path, "/common/lib/") && kl_is_file(kp) && !kl_file_off(g.tid, base)) {
                    kit++;
                    size_t have = strlen(g.kit_loaded);
                    snprintf(g.kit_loaded + have, sizeof(g.kit_loaded) - have, "%s%s", have ? ", " : "", base);
                }
            }
            fprintf(f, "== at %.0f s: %d modules\n", since(g.launch_ms, now), n);
            for (int i = 0; i < n; i++) {
                fprintf(f, "  %s\n", mods[i].path);
            }
            if (g.last_mods != n) {
                g.mods_changed_ms = now;
            }
            if (now - g.launch_ms >= 5000 && !g.mods_at_5s) {
                g.mods_at_5s = n;
            }
            g.mods_seen = true;
            g.last_mods = n;
            g.kit_mods = kit;
        }
        fclose(f);
    }
    free(mods);
}

static void collect_imports(void) {
    char *js = kl_needs_json(g.tid);
    if (js) {
        write_partial("imports.json", "%s\n", js);
        free(js);
    } else {
        write_partial("imports.json", "{\"available\": false, \"why\": \"no memory or no game files\"}\n");
    }
}

/* ---------- finishing ---------- */

static void kinj_excerpt(const char *dir) {
    char out[PATH_MAX], from[32];
    snprintf(out, sizeof(out), "%s/kinj.log", dir);
    iso(g.armed_at, from, sizeof(from));
    FILE *w = fopen(out, "w");
    if (!w) {
        return;
    }
    const char *logs[] = {KL_LOG_OLD, KL_LOG};
    char line[1400];
    for (int i = 0; i < 2; i++) {
        FILE *r = fopen(logs[i], "r");
        while (r && fgets(line, sizeof(line), r)) {
            if (strncmp(line, from, 19) >= 0) {   /* ISO stamps sort as text */
                fputs(line, w);
            }
        }
        if (r) {
            fclose(r);
        }
    }
    fclose(w);
}

static void history(const char *dir) {
    char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/%s", KL_REPORTS, g.tid);
    FILE *w;
    char out[PATH_MAX];
    snprintf(out, sizeof(out), "%s/history.txt", dir);
    if (!(w = fopen(out, "w"))) {
        return;
    }
    DIR *d = opendir(root);
    struct dirent *e;
    int n = 0;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "partial")) {
            continue;
        }
        char v[PATH_MAX], line[512] = "";
        snprintf(v, sizeof(v), "%s/%s/verdict.txt", root, e->d_name);
        FILE *r = fopen(v, "r");
        if (r) {
            if (fgets(line, sizeof(line), r)) {
                line[strcspn(line, "\n")] = '\0';
            }
            fclose(r);
            fprintf(w, "%s: %s\n", e->d_name, line);
            n++;
        }
    }
    if (d) {
        closedir(d);
    }
    if (!n) {
        fprintf(w, "no earlier reports for this title on this console\n");
    }
    fclose(w);
}

/* The verdict, from the run and the activity. */
static void verdict(char *out, size_t len, bool incomplete, double ran_s) {
    const kl_run_t *r = &g.run;
    double screen = r->on_screen_ms ? since(g.launch_ms, r->on_screen_ms) : 0;
    if (incomplete) {
        snprintf(out, len, "Incomplete: k-inj stopped or the console restarted before the game ended");
    } else if (r->end == KL_RUN_CRASHED) {
        snprintf(out, len, "Crashed at %.1f s%s", ran_s, r->on_screen_ms ? "" : ", before reaching the screen");
    } else if (r->end == KL_RUN_KILLED_HANG || r->hung) {
        snprintf(out, len, "Can't be suspended: the game hung and the system killed it at %.1f s", ran_s);
    } else if (!r->on_screen_ms && ran_s * 1000 >= SPLASH_MS) {
        snprintf(out, len, "Stuck at splash: never reached the screen in %.0f s", ran_s);
    } else if (r->on_screen_ms && g.mods_at_5s && g.last_mods == g.mods_at_5s && !r->first_read_ms &&
               ran_s >= 60 && recent_cpu() >= 0 && recent_cpu() < 1.0) {
        snprintf(out, len, "Stopped loading at about 5 s: on screen at %.1f s, no modules or saves since, game CPU near zero", screen);
    } else if (r->saved_ms) {
        snprintf(out, len, "Reached the game: saved after the title screen at %.1f s", since(g.launch_ms, r->saved_ms));
    } else if (r->first_read_ms && g.launch_ms + (uint64_t)(ran_s * 1000) >= r->first_read_ms + MENU_MS) {
        snprintf(out, len, "Stuck at a menu: saves listed at %.1f s, nothing saved in the %.0f s after",
                 since(g.launch_ms, r->first_read_ms), ran_s - since(g.launch_ms, r->first_read_ms));
    } else if (r->end == KL_RUN_CLOSED && r->on_screen_ms && ran_s - screen < EARLY_MS / 1000.0) {
        snprintf(out, len, "Closed early: closed by the tester %.0f s after the screen came up; result may be incomplete", ran_s - screen);
    } else {
        snprintf(out, len, "Ran, outcome unknown: %.0f s, %s", ran_s, r->on_screen_ms ? "reached the screen" : "never on screen");
    }
}

static void hints(FILE *f) {
    char game[PATH_MAX];
    snprintf(game, sizeof(game), "%s/%s/partial/game.txt", KL_REPORTS, g.tid);
    FILE *r = fopen(game, "r");
    char line[512], kit[PATH_MAX];
    bool playgo = false, appc = false, ampr = false;
    while (r && fgets(line, sizeof(line), r)) {
        if (!strncmp(line, "eboot imports:", 14)) {
            playgo = strstr(line, "libScePlayGo=yes") != NULL;
            appc = strstr(line, "libSceAppContent=yes") != NULL;
            ampr = strstr(line, "libSceAmpr=yes") != NULL;
        }
    }
    if (r) {
        fclose(r);
    }
    kl_kit_fakelib(g.tid, kit, sizeof(kit));
    struct {
        bool imports;
        const char *file, *what;
    } h[] = {
        {playgo, "libScePlayGo.sprx", "the game imports PlayGo and no PlayGo emulator was on: fake packages have no real "
                                       "PlayGo data; try the PlayGo stub (LocusPocus for an Unreal game)"},
        {appc, "libSceAppContent.sprx", "the game imports AppContent and no DLC emulator was on: try the DLC emulator"},
        {ampr && g.ampr_errors, "libSceAmpr.sprx", "AMPR read errors in the kernel log (see kernel.log): the game read a "
                                                     "file that is empty or missing in the dump. For an Unreal game with empty "
                                                     "pakchunk files, LocusPocus answers PlayGo for them; an AMPR emulator "
                                                     "(ampr-emu-ng) is another option"},
    };
    for (size_t i = 0; i < sizeof(h) / sizeof(h[0]); i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", kit, h[i].file);
        bool on = kl_enabled(g.tid) && kl_is_file(p) && !kl_file_off(g.tid, h[i].file);
        if (h[i].imports && !on) {
            fprintf(f, "hint: %s\n", h[i].what);
        }
    }
}

static const char *end_word(kl_run_end_t e) {
    switch (e) {
    case KL_RUN_CRASHED: return "crashed";
    case KL_RUN_CLOSED: return "closed by the tester";
    case KL_RUN_KILLED_HANG: return "killed by the system (could not be suspended)";
    case KL_RUN_KILLED: return "killed by the system";
    case KL_RUN_QUIT: return "quit by itself";
    default: return "end not seen";
    }
}

static void prune(void) {
    /* newest KEEP_PER_TITLE per title, then KEEP_TOTAL in all (oldest first) */
    DIR *top = opendir(KL_REPORTS);
    struct dirent *t;
    typedef struct { char path[PATH_MAX]; char stamp[32]; uint64_t size; } rep_t;
    rep_t *all = NULL;
    int n = 0, cap = 0;
    while (top && (t = readdir(top))) {
        if (!kl_is_tid(t->d_name)) {
            continue;
        }
        char tdir[PATH_MAX];
        snprintf(tdir, sizeof(tdir), "%s/%s", KL_REPORTS, t->d_name);
        DIR *d = opendir(tdir);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, "partial")) {
                continue;
            }
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                rep_t *x = realloc(all, (size_t)cap * sizeof(*x));
                if (!x) {
                    break;
                }
                all = x;
            }
            snprintf(all[n].path, sizeof(all[n].path), "%s/%s", tdir, e->d_name);
            snprintf(all[n].stamp, sizeof(all[n].stamp), "%s", e->d_name);
            all[n].size = 0;
            DIR *f = opendir(all[n].path);
            struct dirent *fe;
            while (f && (fe = readdir(f))) {
                char p[PATH_MAX];
                struct stat st;
                snprintf(p, sizeof(p), "%s/%s", all[n].path, fe->d_name);
                if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
                    all[n].size += (uint64_t)st.st_size;
                }
            }
            if (f) {
                closedir(f);
            }
            n++;
        }
        if (d) {
            closedir(d);
        }
    }
    if (top) {
        closedir(top);
    }
    /* newest first by stamp (YYYYmmdd-HHMMSS sorts as text) */
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0 && strcmp(all[j].stamp, all[j - 1].stamp) > 0; j--) {
            rep_t x = all[j];
            all[j] = all[j - 1];
            all[j - 1] = x;
        }
    }
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        char *slash = strrchr(all[i].path, '/');
        int same = 0;
        for (int j = 0; j < i; j++) {
            char *s2 = strrchr(all[j].path, '/');
            same += (slash - all[i].path == s2 - all[j].path) && !strncmp(all[i].path, all[j].path, (size_t)(slash - all[i].path));
        }
        total += all[i].size;
        if (same >= KEEP_PER_TITLE || total > KEEP_TOTAL) {
            kl_rmtree(all[i].path);
        }
    }
    free(all);
}

/* Closes the run and turns partial/ into a finished report. Called without g.mx held. */
static void finish(bool incomplete) {
    pthread_mutex_lock(&g.mx);
    int slot = g.slot;
    g.slot = -1;
    pthread_mutex_unlock(&g.mx);
    kl_klog_unsubscribe(slot);   /* no more on_klog calls after this */

    pthread_mutex_lock(&g.mx);
    if (g.run.active && !incomplete) {
        g.run.end = g.run.crashed ? KL_RUN_CRASHED : g.run.hung ? KL_RUN_KILLED_HANG
                  : g.run.close_asked ? KL_RUN_CLOSED : KL_RUN_NONE;
    }
    close_files();
    char part[PATH_MAX], stamp[32], dir[PATH_MAX];
    rdir(part, sizeof(part), g.tid, "partial");
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    rdir(dir, sizeof(dir), g.tid, stamp);
    uint64_t end_ms = g.gone_ms ? g.gone_ms : kl_now_ms();
    double ran = since(g.launch_ms, end_ms);
    char v[256];
    verdict(v, sizeof(v), incomplete, ran);

    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/verdict.txt", part);
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "%s\n", v);
        fprintf(f, "how it ended: %s\n", incomplete ? "unknown (report incomplete)" : end_word(g.run.end));
        fprintf(f, "title %s; k-inj %s; ran %.1f s from the launch request\n", g.tid, KL_VERSION, ran);
        if (g.run.on_screen_ms) {
            fprintf(f, "on screen at %.1f s\n", since(g.launch_ms, g.run.on_screen_ms));
        }
        fprintf(f, "save reads %d, writes %d, game syncs %d\n", g.run.reads, g.run.writes, g.run.syncs);
        if (g.crash[0]) {
            fprintf(f, "crash: %s\n", g.crash);
        }
        if (g.mods_seen) {
            if (g.mods_at_5s) {
                fprintf(f, "kit modules loaded: %d%s%s%s; modules at 5 s: %d, at the end: %d\n", g.kit_mods,
                        g.kit_mods ? " (" : "", g.kit_loaded, g.kit_mods ? ")" : "", g.mods_at_5s, g.last_mods);
            } else {
                fprintf(f, "kit modules loaded: %d%s%s%s; %d modules when it ended (before the 5 s check)\n", g.kit_mods,
                        g.kit_mods ? " (" : "", g.kit_loaded, g.kit_mods ? ")" : "", g.last_mods);
            }
        } else {
            fprintf(f, "modules: not captured (the game ended before the first check at 1 s)\n");
        }
        if (g.gap || g.klog_trimmed) {
            fprintf(f, "note: kernel log %s\n", g.gap ? "has a gap (lines were lost)" : "was trimmed at the size limit");
        }
        if (strncmp(v, "Reached the game", 16) != 0) {   /* hints are for runs that failed */
            hints(f);
        }
        fclose(f);
    }
    char armed[32], fw[32] = "?";
    iso(g.armed_at, armed, sizeof(armed));
    kl_firmware(fw, sizeof(fw));
    snprintf(p, sizeof(p), "%s/report.json", part);
    if ((f = fopen(p, "w"))) {
        fprintf(f, "{\n  \"format\": \"%s\",\n  \"kinj\": \"%s\",\n  \"firmware\": \"%s\",\n  \"title\": \"%s\",\n"
                   "  \"armed\": \"%s\",\n  \"incomplete\": %s,\n  \"verdict\": \"%s\",\n  \"ended\": \"%s\",\n"
                   "  \"ran_s\": %.1f,\n  \"on_screen_s\": %.1f,\n  \"first_save_read_s\": %.1f,\n"
                   "  \"saved_after_title_s\": %.1f,\n  \"save_reads\": %d,\n  \"save_writes\": %d,\n  \"game_syncs\": %d,\n"
                   "  \"modules_5s\": %d,\n  \"modules_end\": %d,\n  \"kit_modules\": %d,\n  \"kernel_log_gap\": %s,\n"
                   "  \"kernel_log_trimmed\": %s\n}\n",
                FORMAT, KL_VERSION, fw, g.tid, armed, incomplete ? "true" : "false", v,
                incomplete ? "unknown" : end_word(g.run.end), ran,
                g.run.on_screen_ms ? since(g.launch_ms, g.run.on_screen_ms) : -1.0,
                g.run.first_read_ms ? since(g.launch_ms, g.run.first_read_ms) : -1.0,
                g.run.saved_ms ? since(g.launch_ms, g.run.saved_ms) : -1.0, g.run.reads, g.run.writes, g.run.syncs,
                g.mods_at_5s, g.last_mods, g.kit_mods, g.gap ? "true" : "false", g.klog_trimmed ? "true" : "false");
        fclose(f);
    }
    snprintf(p, sizeof(p), "%s/README.txt", part);
    if ((f = fopen(p, "w"))) {
        fprintf(f, "k-inj error report (%s) for %s\n\n%s", FORMAT, g.tid, FILES);
        fclose(f);
    }
    /* parts never captured say why */
    static const char *const need[] = {"kit.txt", "game.txt", "folder.txt", "loaded.txt", "imports.json",
                                       "activity.csv", "setup.txt", "run.txt", "kernel.log", NULL};
    for (int i = 0; need[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", part, need[i]);
        if (!kl_exists(p) && (f = fopen(p, "w"))) {
            fprintf(f, "not available: %s\n", incomplete ? "the report was cut short (k-inj stopped or the console restarted)"
                                                         : g.pid ? "not captured during this run"
                                                                 : "the game process was never found");
            fclose(f);
        }
    }
    snprintf(p, sizeof(p), "%s/kit.txt", part);
    if (g.snaps_done && (f = fopen(p, "a"))) {
        fprintf(f, "kit files the game loaded (last module check): %s\n", g.kit_loaded[0] ? g.kit_loaded : "none");
        fclose(f);
    }
    kinj_excerpt(part);
    history(part);
    char tid[TID_LEN + 1];
    snprintf(tid, sizeof(tid), "%s", g.tid);
    g.phase = PH_IDLE;
    g.pid = 0;
    pthread_mutex_unlock(&g.mx);

    /* mask every file: learn IDs from all first, then apply */
    kl_mask_t m;
    kl_mask_init(&m);
    DIR *d = opendir(part);
    struct dirent *e;
    for (int pass = 0; pass < 2 && d; pass++) {
        rewinddir(d);
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') {
                continue;
            }
            snprintf(p, sizeof(p), "%s/%s", part, e->d_name);
            if (pass == 0) {
                kl_mask_learn_file(&m, p);
            } else if (kl_mask_apply_file(&m, p) != 0) {
                unlink(p);   /* never keep an unmasked file */
            }
        }
    }
    if (d) {
        closedir(d);
    }
    if (rename(part, dir) != 0) {
        kl_log(tid, "report: could not finish (%s)", strerror(errno));
    }
    char armedf[PATH_MAX];
    snprintf(armedf, sizeof(armedf), "%s/ARMED", KL_REPORTS);
    unlink(armedf);
    prune();
    kl_log(tid, "report finished: %s", v);
}

/* ---------- arming ---------- */

static bool start_partial(void) {
    char part[PATH_MAX];
    rdir(part, sizeof(part), g.tid, "partial");
    kl_rmtree(part);
    if (kl_mkdirs(part, 0777) != 0) {
        return false;
    }
    g.klog = popen_partial("kernel.log", "w");
    g.timeline = popen_partial("run.txt", "w");
    g.activity = popen_partial("activity.csv", "w");
    if (g.activity) {
        fprintf(g.activity, "t_s,cpu_s,rss_mb,threads,state,wait\n");
    }
    g.klog_bytes = 0;
    g.klog_trimmed = g.gap = false;
    g.npre = g.pre_head = 0;
    g.launch_ms = g.pid_ms = g.last_sample_ms = g.gone_ms = 0;
    g.pid = 0;
    g.pid_gone = false;
    g.snaps_done = g.last_mods = g.mods_at_5s = g.kit_mods = 0;
    g.mods_changed_ms = 0;
    g.last_cpu_s = 0;
    g.ncpu = g.cpu_head = 0;
    g.mods_seen = g.in_crash = g.ampr_errors = false;
    g.crash[0] = '\0';
    g.started_collect = false;
    kl_run_init(&g.run);
    return g.klog && g.timeline && g.activity;
}

int kl_report_arm(const char *tid, char *msg, size_t len) {
    if (!kl_is_tid(tid)) {
        snprintf(msg, len, "bad title ID");
        return -1;
    }
    pid_t running = kl_find_title_pid(tid);
    if (running > 0) {
        snprintf(msg, len, "%s is running: close it first, then arm the report and launch it", tid);
        return -1;
    }
    pthread_mutex_lock(&g.mx);
    if (g.phase != PH_IDLE) {
        snprintf(msg, len, "a report for %s is already %s", g.tid, g.phase == PH_ARMED ? "armed (cancel it first)" : "recording");
        pthread_mutex_unlock(&g.mx);
        return -1;
    }
    snprintf(g.tid, sizeof(g.tid), "%s", tid);
    g.armed_at = time(NULL);
    g.arm_ms = kl_now_ms();
    if (kl_mkdirs(KL_REPORTS, 0777) != 0 || !start_partial()) {
        snprintf(msg, len, "could not create the report folder: %s", strerror(errno));
        pthread_mutex_unlock(&g.mx);
        return -1;
    }
    char armedf[PATH_MAX];
    snprintf(armedf, sizeof(armedf), "%s/ARMED", KL_REPORTS);
    FILE *f = fopen(armedf, "w");
    if (f) {
        fprintf(f, "%s %lld\n", tid, (long long)g.armed_at);
        fclose(f);
    }
    g.phase = PH_ARMED;
    pthread_mutex_unlock(&g.mx);
    int slot = kl_klog_subscribe(on_klog, NULL, true);
    pthread_mutex_lock(&g.mx);
    g.slot = slot;
    pthread_mutex_unlock(&g.mx);
    if (slot < 0) {
        kl_log(tid, "report: no kernel-log slot free; the report will have no kernel log");
    }
    kl_log(tid, "report armed: it records the next launch of this game, start to finish");
    snprintf(msg, len, "armed");
    return 0;
}

int kl_report_cancel(const char *tid, char *msg, size_t len) {
    pthread_mutex_lock(&g.mx);
    if (g.phase != PH_ARMED || strcmp(g.tid, tid) != 0) {
        snprintf(msg, len, g.phase == PH_RUNNING && !strcmp(g.tid, tid) ? "the game is running: the report finishes when it closes"
                                                                         : "no report armed for this title");
        pthread_mutex_unlock(&g.mx);
        return -1;
    }
    int slot = g.slot;
    g.slot = -1;
    g.phase = PH_IDLE;
    pthread_mutex_unlock(&g.mx);
    kl_klog_unsubscribe(slot);
    pthread_mutex_lock(&g.mx);
    close_files();
    char part[PATH_MAX], armedf[PATH_MAX];
    rdir(part, sizeof(part), tid, "partial");
    kl_rmtree(part);
    snprintf(armedf, sizeof(armedf), "%s/ARMED", KL_REPORTS);
    unlink(armedf);
    pthread_mutex_unlock(&g.mx);
    kl_log(tid, "report cancelled");
    snprintf(msg, len, "cancelled");
    return 0;
}

/* ---------- the report thread ---------- */

static void tick(void) {
    uint64_t now = kl_now_ms();
    pthread_mutex_lock(&g.mx);
    if (g.phase != PH_RUNNING) {
        pthread_mutex_unlock(&g.mx);
        return;
    }
    char tid[TID_LEN + 1];
    snprintf(tid, sizeof(tid), "%s", g.tid);
    pid_t pid = g.pid;
    pthread_mutex_unlock(&g.mx);

    pid_t found = kl_find_title_pid(tid);
    pthread_mutex_lock(&g.mx);
    if (found > 0 && !g.pid) {
        g.pid = found;
        g.pid_ms = now;
        pid = found;
    }
    bool first = g.pid && !g.started_collect;
    g.started_collect |= first;
    pthread_mutex_unlock(&g.mx);

    if (first) {
        collect_kit();
        collect_game();
        collect_imports();   /* now: the game's files are readable, and it may not live long */
        collect_setup();
    }
    if (pid > 0 && found == pid) {
        /* samples: every 0.5 s for 10 min, then every 2 s */
        uint64_t every = now - g.launch_ms < 600000 ? 500 : 2000;
        if (now - g.last_sample_ms >= every) {
            psample_t s;
            sample(pid, &s);
            pthread_mutex_lock(&g.mx);
            g.last_sample_ms = now;
            if (s.ok && g.activity) {
                fprintf(g.activity, "%.1f,%.2f,%.1f,%d,%s,%s\n", since(g.launch_ms, now), s.cpu_s, s.rss_mb, s.threads,
                        s.state, s.wmesg);
                fflush(g.activity);
                g.last_cpu_s = s.cpu_s;
                int i = (g.cpu_head + g.ncpu) % CPU_RING;
                if (g.ncpu == CPU_RING) {
                    g.cpu_head = (g.cpu_head + 1) % CPU_RING;
                } else {
                    g.ncpu++;
                }
                g.cpu_t[i] = now;
                g.cpu_v[i] = s.cpu_s;
            }
            pthread_mutex_unlock(&g.mx);
        }
        /* 1, 2, 3 s (kept only when the list changed: a game can crash before 5 s), then 5 s,
         * 30 s, 2 min, 10 min */
        static const uint64_t at[] = {1000, 2000, 3000, 5000, 30000, 120000, 600000};
        int nat = (int)(sizeof(at) / sizeof(at[0]));
        if (g.snaps_done < nat && now - g.launch_ms >= at[g.snaps_done]) {
            snapshot_modules(now, at[g.snaps_done] < 5000);
            g.snaps_done++;
        }
    }
    /* the end: the run ended (or the process is gone) and the process stays gone */
    pthread_mutex_lock(&g.mx);
    bool ended = !g.run.active || (g.pid && found == -1);
    if (ended && found == -1) {
        if (!g.gone_ms) {
            g.gone_ms = now;
        }
    } else {
        g.gone_ms = 0;
    }
    bool done = g.gone_ms && now - g.gone_ms >= 1500 && (g.pid || !g.run.active);
    pthread_mutex_unlock(&g.mx);
    if (done) {
        finish(false);
    }
}

static void *report_main(void *arg) {
    (void)arg;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), KL_PROC_NAME);
#endif
    /* a report left over from before k-inj stopped: finish it as incomplete */
    char armedf[PATH_MAX];
    snprintf(armedf, sizeof(armedf), "%s/ARMED", KL_REPORTS);
    FILE *f = fopen(armedf, "r");
    if (f) {
        char tid[16] = "";
        long long at = 0;
        if (fscanf(f, "%15s %lld", tid, &at) >= 1 && kl_is_tid(tid)) {
            char part[PATH_MAX];
            snprintf(part, sizeof(part), "%s/%s/partial", KL_REPORTS, tid);
            pthread_mutex_lock(&g.mx);
            snprintf(g.tid, sizeof(g.tid), "%s", tid);
            g.armed_at = (time_t)at;
            bool launched = false;
            char rt[PATH_MAX];
            snprintf(rt, sizeof(rt), "%s/run.txt", part);
            FILE *r = fopen(rt, "r");
            if (r) {
                launched = fgetc(r) != EOF;
                fclose(r);
            }
            g.phase = launched ? PH_RUNNING : PH_IDLE;
            pthread_mutex_unlock(&g.mx);
            if (launched) {
                kl_log(tid, "report: the run was cut short (k-inj stopped or the console restarted); finishing it as incomplete");
                finish(true);
            } else {
                kl_rmtree(part);
                unlink(armedf);
                kl_log(tid, "report: was armed when k-inj stopped; arm it again to record the next launch");
            }
        }
        fclose(f);
    }
    for (;;) {
        tick();
        usleep(TICK_US);
    }
    return NULL;
}

void kl_report_start(void) {
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 512 * 1024);
    int rc = pthread_create(&t, &at, report_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        kl_log(NULL, "report: thread failed to start (%d)", rc);
    }
}

/* ---------- for the page ---------- */

/* The newest finished report folder for tid (its stamp in out). false when none. */
bool kl_report_latest(const char *tid, char *dir, size_t len) {
    char root[PATH_MAX], best[32] = "";
    snprintf(root, sizeof(root), "%s/%s", KL_REPORTS, tid);
    DIR *d = opendir(root);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] != '.' && strcmp(e->d_name, "partial") && !strchr(e->d_name, '.') &&
            strcmp(e->d_name, best) > 0 &&
            strlen(e->d_name) < sizeof(best)) {
            snprintf(best, sizeof(best), "%s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    if (!best[0]) {
        return false;
    }
    snprintf(dir, len, "%s/%s", root, best);
    return true;
}

/* {"state": idle|armed|recording, "title", "since_s", "latest": {"stamp","verdict"} | null} */
char *kl_report_status_json(const char *tid) {
    char state[16] = "idle", latest[PATH_MAX], v[300] = "", esc[600];
    double secs = 0;
    pthread_mutex_lock(&g.mx);
    if (g.phase != PH_IDLE && !strcmp(g.tid, tid)) {
        snprintf(state, sizeof(state), "%s", g.phase == PH_ARMED ? "armed" : "recording");
        secs = since(g.phase == PH_ARMED ? g.arm_ms : g.launch_ms, kl_now_ms());
    }
    bool other = g.phase != PH_IDLE && strcmp(g.tid, tid) != 0;
    char other_tid[TID_LEN + 1];
    snprintf(other_tid, sizeof(other_tid), "%s", g.tid);
    pthread_mutex_unlock(&g.mx);
    bool have = kl_report_latest(tid, latest, sizeof(latest));
    if (have) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/verdict.txt", latest);
        FILE *f = fopen(p, "r");
        if (f) {
            if (fgets(v, sizeof(v), f)) {
                v[strcspn(v, "\n")] = '\0';
            }
            fclose(f);
        }
    }
    size_t o = 0;
    for (const char *c = v; *c && o + 2 < sizeof(esc); c++) {
        if (*c == '"' || *c == '\\') {
            esc[o++] = '\\';
        }
        esc[o++] = (unsigned char)*c < 0x20 ? ' ' : *c;
    }
    esc[o] = '\0';
    char *out = malloc(2048);
    if (!out) {
        return NULL;
    }
    char lat[1024] = "null";
    if (have) {
        snprintf(lat, sizeof(lat), "{\"stamp\": \"%s\", \"verdict\": \"%s\"}", strrchr(latest, '/') + 1, esc);
    }
    snprintf(out, 2048, "{\"title\": \"%s\", \"state\": \"%s\", \"since_s\": %.0f, \"busy_with\": %s%s%s, \"latest\": %s}",
             tid, state, secs, other ? "\"" : "", other ? other_tid : "null", other ? "\"" : "", lat);
    return out;
}

static void jesc_into(char *out, size_t cap, const char *s) {
    size_t o = 0;
    for (; *s && o + 2 < cap; s++) {
        if (*s == '"' || *s == '\\') {
            out[o++] = '\\';
        }
        out[o++] = (unsigned char)*s < 0x20 ? ' ' : *s;
    }
    out[o] = '\0';
}

/* Everything the page's Error report card shows:
 * {"state": idle|armed|recording, "title": <TID>|null, "since_s": n,
 *  "reports": [{"tid", "stamp", "verdict"}, ...]}   newest report per title, newest first */
char *kl_reports_json(void) {
    char state[16] = "idle", tid[TID_LEN + 1] = "";
    double secs = 0;
    pthread_mutex_lock(&g.mx);
    if (g.phase != PH_IDLE) {
        snprintf(state, sizeof(state), "%s", g.phase == PH_ARMED ? "armed" : "recording");
        snprintf(tid, sizeof(tid), "%s", g.tid);
        secs = since(g.phase == PH_ARMED ? g.arm_ms : g.launch_ms, kl_now_ms());
    }
    pthread_mutex_unlock(&g.mx);
    typedef struct { char tid[TID_LEN + 1]; char stamp[32]; char verdict[300]; } row_t;
    row_t *rows = NULL;
    int n = 0, cap = 0;
    DIR *d = opendir(KL_REPORTS);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char dir[PATH_MAX];
        if (!kl_is_tid(e->d_name) || !kl_report_latest(e->d_name, dir, sizeof(dir))) {
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            row_t *x = realloc(rows, (size_t)cap * sizeof(*x));
            if (!x) {
                break;
            }
            rows = x;
        }
        row_t *r = &rows[n++];
        snprintf(r->tid, sizeof(r->tid), "%s", e->d_name);
        snprintf(r->stamp, sizeof(r->stamp), "%s", strrchr(dir, '/') + 1);
        r->verdict[0] = '\0';
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/verdict.txt", dir);
        FILE *f = fopen(p, "r");
        if (f) {
            if (fgets(r->verdict, sizeof(r->verdict), f)) {
                r->verdict[strcspn(r->verdict, "\n")] = '\0';
            }
            fclose(f);
        }
    }
    if (d) {
        closedir(d);
    }
    for (int i = 1; i < n; i++) {   /* newest first */
        for (int j = i; j > 0 && strcmp(rows[j].stamp, rows[j - 1].stamp) > 0; j--) {
            row_t x = rows[j];
            rows[j] = rows[j - 1];
            rows[j - 1] = x;
        }
    }
    size_t outcap = 256 + (size_t)n * 420;
    char *out = malloc(outcap);
    if (!out) {
        free(rows);
        return NULL;
    }
    int o = snprintf(out, outcap, "{\"state\": \"%s\", \"title\": %s%s%s, \"since_s\": %.0f, \"reports\": [", state,
                     tid[0] ? "\"" : "", tid[0] ? tid : "null", tid[0] ? "\"" : "", secs);
    for (int i = 0; i < n && o > 0 && (size_t)o < outcap; i++) {
        char v[620];
        jesc_into(v, sizeof(v), rows[i].verdict);
        o += snprintf(out + o, outcap - (size_t)o, "%s{\"tid\": \"%s\", \"stamp\": \"%s\", \"verdict\": \"%s\"}",
                      i ? ", " : "", rows[i].tid, rows[i].stamp, v);
    }
    if (o > 0 && (size_t)o < outcap) {
        snprintf(out + o, outcap - (size_t)o, "]}");
    }
    free(rows);
    return out;
}
