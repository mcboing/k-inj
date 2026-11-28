/* k-inj: launch measurements for A/B tests (kit vs native).
 *
 * While the MEASURE file exists, a thread finds the running game (any process with a
 * non-system title ID) and samples it twice a second until it exits:
 *   - the game's CPU time (kinfo_proc ki_runtime) and its user/system split (ki_rusage),
 *   - block reads, major page faults, context switches (ki_rusage),
 *   - resident memory and thread count,
 *   - the whole console's CPU busy share (kern.cp_time).
 * Marks from the control page split a run into segments; a per-thread CPU snapshot is kept
 * at each mark and at the end. Runs are written under KL_MEASURE as <id>.csv / .marks /
 * .threads / .json. The thread never touches mounts or kits.
 *
 * kinfo_proc offsets are the FreeBSD amd64 ones from the SDK headers (pid 72, comm 447, runtime
 * 328, rssize 264, numthreads 596, tdname 394), except ki_rusage: the console's entries are 1096
 * bytes, with 8 extra bytes before it. kern.cp_time does not exist on the console, so the other
 * processes' CPU is the sum of every process's ki_runtime minus the game's.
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
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>

#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

#include "kl.h"

#define KP_PID         72
#define KP_RSSIZE      264
#define KP_RUNTIME     328
#define KP_TDNAME      394
#define KP_NUMTHREADS  596
#define KP_TID         600
#define KP_RUSAGE      616   /* FreeBSD: 608. The console's entries are 1096 B: 8 extra bytes sit before
                               * ki_rusage (proven by the first run: 608 gave a constant then a usec field) */
#define RU_UTIME       0
#define RU_STIME       16
#define RU_MINFLT      64
#define RU_MAJFLT      72
#define RU_INBLOCK     88
#define RU_NVCSW       128
#define RU_NIVCSW      136

/* Smallest entry that holds every field read here (ru_nivcsw ends at 608 + 144). FreeBSD's is
 * 1088; the console's may be larger, so each entry's own ki_structsize is used to step. */
#define KP_MIN         (KP_RUSAGE + RU_NIVCSW + 8)

#define SAMPLE_MS      500
#define THREADS_MS     5000
#define MAX_RUN_MS     ((uint64_t)KL_RUN_HOURS * 3600 * 1000)
#define MAX_THREADS    512
#define MAX_MARKS      64
#define SEEN_MAX       1024

typedef struct {
    uint64_t runtime_us, utime_us, stime_us;
    long     minflt, majflt, inblock, nvcsw, nivcsw, rss_pages;
    int      threads;
} psample_t;

typedef struct {
    char     name[24];
    int      tid;
    uint64_t runtime_us;
} thr_t;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static kl_measure_live_t g_live;          /* what the control page shows */
static char     g_pending_mark[MAX_MARKS][48];
static uint64_t g_pending_at[MAX_MARKS];  /* kl_now_ms() when pressed */
static int      g_npending_marks;
static uint64_t g_t0;
static char     g_launch_tid[TID_LEN + 1];   /* from the klog: launchApp(<TID>) */
static uint64_t g_launch_at;
static char     g_saves[16][40];             /* save dirs already marked this run */
static int      g_nsaves;

#define KLOG_PORT      3232
#define LAUNCH_MAX_MS  30000ULL   /* a launch request this recent starts the run */

/* ---------- sysctl readers ---------- */

static void log_layout_once(const char *what, int size) {
    static bool done;
    if (!done) {
        done = true;
        kl_log(NULL, "measure: %s entry has an unexpected size (%d bytes, need at least %d)", what, size, KP_MIN);
    }
}

static uint8_t *proc_list(int *mib, u_int n, size_t *len) {
    *len = 0;
    if (sysctl(mib, n, NULL, len, NULL, 0) != 0 || *len == 0) {
        return NULL;
    }
    *len += *len / 4 + 4096;
    uint8_t *buf = malloc(*len);
    if (buf && sysctl(mib, n, buf, len, NULL, 0) != 0) {
        free(buf);
        buf = NULL;
    }
    return buf;
}

static uint64_t tv_us(const uint8_t *p) {
    int64_t s, us;
    memcpy(&s, p, 8);
    memcpy(&us, p + 8, 8);
    return (uint64_t)(s * 1000000 + us);
}

/* One process's totals. false when it is gone or the layout does not match. */
static bool proc_sample(pid_t pid, psample_t *out) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    size_t len;
    uint8_t *ki = proc_list(mib, 4, &len);
    if (!ki) {
        return false;
    }
    int size;
    memcpy(&size, ki, 4);
    pid_t p;
    memcpy(&p, ki + KP_PID, 4);
    bool ok = size >= KP_MIN && (size_t)size <= len && p == pid;
    if (!ok) {
        log_layout_once("process sample", size);
    }
    if (ok) {
        memset(out, 0, sizeof(*out));
        memcpy(&out->runtime_us, ki + KP_RUNTIME, 8);
        out->utime_us = tv_us(ki + KP_RUSAGE + RU_UTIME);
        out->stime_us = tv_us(ki + KP_RUSAGE + RU_STIME);
        memcpy(&out->minflt, ki + KP_RUSAGE + RU_MINFLT, 8);
        memcpy(&out->majflt, ki + KP_RUSAGE + RU_MAJFLT, 8);
        memcpy(&out->inblock, ki + KP_RUSAGE + RU_INBLOCK, 8);
        memcpy(&out->nvcsw, ki + KP_RUSAGE + RU_NVCSW, 8);
        memcpy(&out->nivcsw, ki + KP_RUSAGE + RU_NIVCSW, 8);
        memcpy(&out->rss_pages, ki + KP_RSSIZE, 8);
        memcpy(&out->threads, ki + KP_NUMTHREADS, 4);
    }
    free(ki);
    return ok;
}

/* Per-thread CPU time. Returns the count (0 on failure). */
/* Per-thread lists: refused on 13.20 ("kern.proc.pid_td is not approved" in the klog, once per
 * request). After the first refusal nothing more is asked, so a run doesn't fill the klog. */
static bool g_threads_refused;

static int proc_threads(pid_t pid, thr_t *out, int max) {
    if (g_threads_refused) {
        return 0;
    }
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, pid};
    size_t len;
    uint8_t *buf = proc_list(mib, 4, &len);
    if (!buf) {
        g_threads_refused = true;
        kl_log(NULL, "measure: the console refuses per-thread lists (errno=%d); runs are recorded without them",
               errno);
        return 0;
    }
    int n = 0;
    int size = 0;
    for (size_t off = 0; off + KP_MIN <= len && n < max; off += (size_t)size) {
        const uint8_t *ki = buf + off;
        memcpy(&size, ki, 4);
        if (size < KP_MIN || (size_t)size > len - off) {
            log_layout_once("thread list", size);
            break;
        }
        memcpy(out[n].name, ki + KP_TDNAME, 17);
        out[n].name[17] = '\0';
        memcpy(&out[n].tid, ki + KP_TID, 4);
        memcpy(&out[n].runtime_us, ki + KP_RUNTIME, 8);
        n++;
    }
    free(buf);
    return n;
}

/* ki_runtime summed over every process except the CPUs' idle process, and the idle process's own,
 * in microseconds. kern.cp_time does not exist on the console, so console load comes from these. */
#define KP_COMM 447
static bool all_runtime(uint64_t *work, uint64_t *idle) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len;
    uint8_t *buf = proc_list(mib, 4, &len);
    if (!buf) {
        return false;
    }
    uint64_t w = 0, i = 0;
    int size = 0;
    for (size_t off = 0; off + KP_MIN <= len; off += (size_t)size) {
        memcpy(&size, buf + off, 4);
        if (size < KP_MIN || (size_t)size > len - off) {
            break;
        }
        uint64_t rt;
        memcpy(&rt, buf + off + KP_RUNTIME, 8);
        if (!strncmp((const char *)buf + off + KP_COMM, "idle", 5)) {
            i += rt;
        } else {
            w += rt;
        }
    }
    free(buf);
    *work = w;
    *idle = i;
    return true;
}

/* Whole-console CPU ticks: busy and total. false when kern.cp_time is unavailable. */
static bool cpu_ticks(uint64_t *busy, uint64_t *total) {
    long t[5];
    size_t len = sizeof(t);
    if (sysctlbyname("kern.cp_time", t, &len, NULL, 0) != 0 || len < sizeof(t)) {
        return false;
    }
    *total = 0;
    for (int i = 0; i < 5; i++) {
        *total += (uint64_t)t[i];
    }
    *busy = *total - (uint64_t)t[4];   /* CP_IDLE */
    return true;
}

/* ---------- finding the game ---------- */

static struct {
    pid_t    pid;
    bool     game, known;
    uint64_t first;          /* when first seen without a title ID */
    char     tid[TID_LEN + 1];
} g_seen[SEEN_MAX];
static int g_nseen;
static bool g_scan_logged;   /* one scan summary per arming */

static bool is_game_tid(const char *tid) {
    return kl_is_tid(tid) && strncmp(tid, "NPXS", 4) != 0;
}

/* The running game, if any. Title lookups are cached per pid; pids are rarely reused. */
static pid_t find_game(char tid[TID_LEN + 1]) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len;
    uint8_t *buf = proc_list(mib, 4, &len);
    if (!buf) {
        return -1;
    }
    pid_t found = -1;
    int size = 0, nproc = 0, ntitled = 0;
    for (size_t off = 0; off + KP_MIN <= len; off += (size_t)size) {
        memcpy(&size, buf + off, 4);
        if (size < KP_MIN || (size_t)size > len - off) {
            log_layout_once("process list", size);
            break;
        }
        pid_t pid;
        memcpy(&pid, buf + off + KP_PID, 4);
        int i;
        for (i = 0; i < g_nseen && g_seen[i].pid != pid; i++) {
        }
        if (i == g_nseen) {
            if (g_nseen == SEEN_MAX) {
                g_nseen = 0;   /* start over; lookups are cheap */
                i = 0;
            }
            memset(&g_seen[i], 0, sizeof(g_seen[i]));
            g_seen[i].pid = pid;
            g_seen[i].first = kl_now_ms();
            g_nseen++;
        }
        /* A new game may not have its title ID yet: keep asking for 10 s, then give up on it. */
        if (!g_seen[i].known && kl_now_ms() - g_seen[i].first < 10000) {
            char t[TID_LEN + 1] = "";
            if (kl_title_of(pid, t)) {
                g_seen[i].known = true;
                g_seen[i].game = is_game_tid(t);
                memcpy(g_seen[i].tid, t, sizeof(t));
            }
        }
        nproc++;
        ntitled += g_seen[i].known;
        if (g_seen[i].game) {
            found = pid;
            memcpy(tid, g_seen[i].tid, TID_LEN + 1);
            break;
        }
    }
    free(buf);
    if (!g_scan_logged) {
        g_scan_logged = true;
        kl_log(NULL, "measure: first scan: %d process(es), %d with a title ID, entry size %d B%s",
               nproc, ntitled, size, found > 0 ? "; a game is already running" : "");
    }
    return found;
}

/* ---------- writing a run ---------- */

static bool kit_mounted(const char *tid) {
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    bool used = false;
    for (int i = 0; i < n && !used; i++) {
        used = kl_is_kit_overlay(&all[i], tid);
    }
    free(all);
    return used;
}

static void iso_now(char *out, size_t len, const char *fmt) {
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, len, fmt, &tm);
}

static void write_threads(FILE *f, const char *label, const thr_t *t, int n) {
    if (!f) {
        return;
    }
    for (int i = 0; i < n; i++) {
        fprintf(f, "%s\t%s\t%d\t%llu\n", label, t[i].name, t[i].tid, (unsigned long long)t[i].runtime_us);
    }
    fflush(f);
}

static void run_game(pid_t pid, const char *tid) {
    char id[48], path[PATH_MAX], started[32];
    char stamp[24];
    iso_now(stamp, sizeof(stamp), "%Y%m%d-%H%M%S");
    iso_now(started, sizeof(started), "%Y-%m-%dT%H:%M:%SZ");
    snprintf(id, sizeof(id), "%s-%s", tid, stamp);
    kl_mkdirs(KL_MEASURE, 0777);

    snprintf(path, sizeof(path), "%s/%s.csv", KL_MEASURE, id);
    FILE *csv = fopen(path, "w");
    snprintf(path, sizeof(path), "%s/%s.marks", KL_MEASURE, id);
    FILE *marks = fopen(path, "w");
    snprintf(path, sizeof(path), "%s/%s.threads", KL_MEASURE, id);
    FILE *thr = fopen(path, "w");
    if (!csv || !marks || !thr) {
        kl_log(tid, "measure: cannot write %s errno=%d; run skipped", KL_MEASURE, errno);
        if (csv) fclose(csv);
        if (marks) fclose(marks);
        if (thr) fclose(thr);
        return;
    }
    fprintf(csv, "t_ms,sys_busy_pct,game_cpu_pct,cpu_s,user_s,sys_s,read_ops,major_faults,rss_mb,threads,vol_cs,invol_cs,"
                 "others_cpu_pct,minor_faults\n");

    thr_t *threads = calloc(MAX_THREADS, sizeof(thr_t));
    int nthreads = 0;
    long page = sysconf(_SC_PAGESIZE);
    uint64_t t0 = kl_now_ms(), last_thr = 0;
    bool from_launch = false;
    pthread_mutex_lock(&g_mx);
    if (!strcmp(g_launch_tid, tid) && t0 - g_launch_at < LAUNCH_MAX_MS) {
        t0 = g_launch_at;   /* the run starts when the game was launched, not when its process was found */
        from_launch = true;
    }
    if (!from_launch) {
        g_nsaves = 0;
    }
    pthread_mutex_unlock(&g_mx);
    uint64_t prev_t = kl_now_ms(), prev_busy = 0, prev_total = 0, prev_rt = 0;
    bool have_cpu = cpu_ticks(&prev_busy, &prev_total);
    bool kit = kit_mounted(tid);
    psample_t s = {0}, first = {0};
    int samples = 0, nmarks = 0;
    double busy_sum = 0, peak_rss = 0, peak_game = 0, others_sum_s = 0;
    int busy_n = 0;
    uint64_t prev_all = 0, prev_idle = 0;
    bool have_all = all_runtime(&prev_all, &prev_idle);
    bool layout_ok = proc_sample(pid, &first);
    if (!layout_ok) {
        kl_log(tid, "measure: process data unreadable for pid %d (layout?); run skipped", pid);
        fclose(csv);
        fclose(marks);
        fclose(thr);
        free(threads);
        return;
    }
    prev_rt = first.runtime_us;
    {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
        size_t l;
        uint8_t *ki = proc_list(mib, 4, &l);
        int ss = 0;
        if (ki) {
            memcpy(&ss, ki, 4);
            free(ki);
        }
        /* runtime should be close to user + system; rss and threads should look plausible */
        kl_log(tid, "measure: layout check: entry %d B, runtime %.3f s, user %.3f s + sys %.3f s, rss %ld pages, "
               "%d threads, faults %ld minor %ld major, reads %ld, cs %ld vol %ld invol",
               ss, (double)first.runtime_us / 1e6, (double)first.utime_us / 1e6, (double)first.stime_us / 1e6,
               first.rss_pages, first.threads, first.minflt, first.majflt, first.inblock, first.nvcsw, first.nivcsw);
    }

    /* Count everything from the process's start, not from the moment recording began: with a kit the
     * recording starts at the mount (right after the process is created), without one a moment later
     * when the process is found, so differences from "first" would not compare. */
    first.runtime_us = first.utime_us = first.stime_us = 0;
    first.inblock = first.majflt = first.minflt = first.nvcsw = first.nivcsw = 0;

    pthread_mutex_lock(&g_mx);
    memset(&g_live, 0, sizeof(g_live));
    g_live.active = true;
    g_live.pid = pid;
    snprintf(g_live.id, sizeof(g_live.id), "%s", id);
    snprintf(g_live.tid, sizeof(g_live.tid), "%s", tid);
    g_live.kit = kit;
    if (!from_launch) {
        g_npending_marks = 0;
    }
    g_launch_tid[0] = '\0';   /* the launch now belongs to this run */
    g_t0 = t0;
    pthread_mutex_unlock(&g_mx);
    kl_log(tid, "measure: recording run %s (pid %d, %s; time 0 = %s)", id, pid, kit ? "kit mounted" : "native, no kit",
           from_launch ? "launch request" : "process found");

    for (;;) {
        usleep(SAMPLE_MS * 1000);
        uint64_t now = kl_now_ms();
        if (!proc_sample(pid, &s)) {
            break;
        }
        if (now - t0 > MAX_RUN_MS) {
            kl_log(tid, "measure: run %s reached %d hours; recording stops here (the game keeps running)",
                   id, KL_RUN_HOURS);
            break;
        }
        if (!kit && now - t0 < 10000) {
            kit = kit_mounted(tid);   /* the exec fallback can mount a moment late */
        }
        double dt = (double)(now - prev_t);
        double game = dt > 0 ? (double)(s.runtime_us - prev_rt) / (dt * 10.0) : 0;   /* % of one core */
        double busy = -1;
        uint64_t b, t;
        if (have_cpu && cpu_ticks(&b, &t) && t > prev_total) {
            busy = 100.0 * (double)(b - prev_busy) / (double)(t - prev_total);
            prev_busy = b;
            prev_total = t;
            busy_sum += busy;
            busy_n++;
        }
        double others = -1;
        uint64_t all, idl;
        if (have_all && all_runtime(&all, &idl)) {
            /* a process that exited drops out of the sum: clamp instead of going negative */
            uint64_t d_all = all > prev_all ? all - prev_all : 0;
            uint64_t d_idle = idl > prev_idle ? idl - prev_idle : 0;
            uint64_t d_game = s.runtime_us - prev_rt;
            uint64_t d_oth = d_all > d_game ? d_all - d_game : 0;
            others = dt > 0 ? (double)d_oth / (dt * 10.0) : 0;
            others_sum_s += (double)d_oth / 1e6;
            if (busy < 0 && d_all + d_idle > 0) {
                busy = 100.0 * (double)d_all / (double)(d_all + d_idle);   /* % of every CPU thread */
                busy_sum += busy;
                busy_n++;
            }
            prev_all = all;
            prev_idle = idl;
        }
        double rss = (double)s.rss_pages * (double)page / 1048576.0;
        if (rss > peak_rss) peak_rss = rss;
        if (game > peak_game) peak_game = game;
        uint64_t tm = now - t0;
        fprintf(csv, "%llu,%.1f,%.1f,%.3f,%.3f,%.3f,%ld,%ld,%.0f,%d,%ld,%ld,%.1f,%ld\n",
                (unsigned long long)tm, busy, game,
                (double)(s.runtime_us - first.runtime_us) / 1e6,
                (double)(s.utime_us - first.utime_us) / 1e6, (double)(s.stime_us - first.stime_us) / 1e6,
                s.inblock - first.inblock, s.majflt - first.majflt, rss, s.threads,
                s.nvcsw - first.nvcsw, s.nivcsw - first.nivcsw, others, s.minflt - first.minflt);
        fflush(csv);
        samples++;
        prev_t = now;
        prev_rt = s.runtime_us;

        if (threads && now - last_thr >= THREADS_MS) {
            nthreads = proc_threads(pid, threads, MAX_THREADS);
            last_thr = now;
        }

        /* marks queued by the control page */
        char pend[MAX_MARKS][48];
        uint64_t pat[MAX_MARKS];
        int np;
        pthread_mutex_lock(&g_mx);
        np = g_npending_marks;
        memcpy(pend, g_pending_mark, sizeof(pend));
        memcpy(pat, g_pending_at, sizeof(pat));
        g_npending_marks = 0;
        g_live.t_ms = tm;
        g_live.kit = kit;
        g_live.game_cpu_pct = game;
        g_live.sys_busy_pct = busy;
        g_live.cpu_s = (double)(s.runtime_us - first.runtime_us) / 1e6;
        g_live.read_ops = s.inblock - first.inblock;
        g_live.rss_mb = rss;
        g_live.threads = s.threads;
        g_live.samples = samples;
        pthread_mutex_unlock(&g_mx);
        for (int i = 0; i < np && nmarks < MAX_MARKS; i++) {
            nmarks++;
            uint64_t at = pat[i] > t0 ? pat[i] - t0 : 0;
            fprintf(marks, "%llu\t%.3f\t%s\n", (unsigned long long)at,
                    (double)(s.runtime_us - first.runtime_us) / 1e6, pend[i]);
            fflush(marks);
            if (threads) {
                nthreads = proc_threads(pid, threads, MAX_THREADS);
                last_thr = now;
                char lab[16];
                snprintf(lab, sizeof(lab), "mark%d", nmarks);
                write_threads(thr, lab, threads, nthreads);
            }
            kl_log(tid, "measure: mark %d \"%s\" at %.1f s", nmarks, pend[i], (double)at / 1000.0);
        }
    }

    uint64_t dur = prev_t > t0 ? prev_t - t0 : 0;
    write_threads(thr, "end", threads, nthreads);   /* last snapshot before the exit */
    fclose(csv);
    fclose(marks);
    fclose(thr);
    free(threads);

    char ver[32] = "", off[512] = "";
    kl_content_version(tid, ver, sizeof(ver));
    char hashes[1024] = "";
    if (kit) {
        kl_files_off(tid, off, sizeof(off));   /* switches as they are now: set before the launch */
        /* which build of each mounted file was used: name=first 8 hex of sha256 (edits are refused
         * while the game runs, so the files are the ones the run had) */
        char lib[PATH_MAX];
        kl_kit_fakelib(tid, lib, sizeof(lib));
        DIR *d = opendir(lib);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            char f[PATH_MAX], h[65];
            snprintf(f, sizeof(f), "%s/%s", lib, e->d_name);
            if (e->d_name[0] == '.' || !kl_is_file(f) || kl_file_off(tid, e->d_name) || kl_sha256_file(f, h) != 0) {
                continue;
            }
            size_t u = strlen(hashes);
            snprintf(hashes + u, sizeof(hashes) - u, "%s%s=%.8s", u ? "," : "", e->d_name, h);
        }
        if (d) {
            closedir(d);
        }
    }
    snprintf(path, sizeof(path), "%s/%s.json", KL_MEASURE, id);
    FILE *js = fopen(path, "w");
    if (js) {
        fprintf(js,
                "{\"id\":\"%s\",\"tid\":\"%s\",\"mode\":\"%s\",\"started\":\"%s\",\"game_version\":\"%s\","
                "\"duration_s\":%.1f,\"samples\":%d,\"marks\":%d,\"cpu_s\":%.3f,\"user_s\":%.3f,\"sys_s\":%.3f,"
                "\"read_ops\":%ld,\"major_faults\":%ld,\"minor_faults\":%ld,\"vol_cs\":%ld,\"invol_cs\":%ld,"
                "\"others_cpu_s\":%.3f,\"avg_sys_busy_pct\":%.1f,\"peak_game_cpu_pct\":%.1f,"
                "\"peak_rss_mb\":%.0f,\"files_off\":\"%s\",\"kit_files\":\"%s\",\"counts_from\":\"process start\",\"by\":\"%s %s\"}\n",
                id, tid, kit ? "kit" : "native", started, ver, (double)dur / 1000.0, samples, nmarks,
                (double)(s.runtime_us - first.runtime_us) / 1e6, (double)(s.utime_us - first.utime_us) / 1e6,
                (double)(s.stime_us - first.stime_us) / 1e6, s.inblock - first.inblock, s.majflt - first.majflt,
                s.minflt - first.minflt, s.nvcsw - first.nvcsw, s.nivcsw - first.nivcsw, others_sum_s,
                busy_n ? busy_sum / busy_n : -1.0, peak_game, peak_rss, off, hashes, KL_NAME, KL_VERSION);
        fclose(js);
    }
    pthread_mutex_lock(&g_mx);
    g_live.active = false;
    pthread_mutex_unlock(&g_mx);
    kl_log(tid, "measure: run %s saved: %.1f s, %d samples, %d marks, game CPU %.1f s",
           id, (double)dur / 1000.0, samples, nmarks, (double)(s.runtime_us - first.runtime_us) / 1e6);
    kl_runs_prune(KL_RUNS_MAX);
}

static void *measure_main(void *arg) {
    (void)arg;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), KL_PROC_NAME);
#endif
    pid_t last_done = -1;
    bool armed = false;
    kl_runs_prune(KL_RUNS_MAX);   /* runs left from before the limit */
    for (;;) {
        if (!kl_exists(KL_MEASURE_ON)) {
            armed = false;
            sleep(1);
            continue;
        }
        char tid[TID_LEN + 1];
        if (!armed) {
            armed = true;
            g_scan_logged = false;
            kl_log(NULL, "measure: armed; waiting for a game to start");
            /* A game already running when recording is switched on started before anything was
             * watched: its counts and the run's clock would not match. Only new launches count. */
            pid_t early = find_game(tid);
            if (early > 0 && early != last_done) {
                last_done = early;
                kl_log(tid, "measure: already running when recording was switched on; not recorded "
                            "(close it and launch it again to record it)");
            }
        }
        pid_t pid = find_game(tid);
        if (pid > 0 && pid != last_done) {
            run_game(pid, tid);
            last_done = pid;   /* never record the same process twice */
            continue;
        }
        usleep(SAMPLE_MS * 1000);
    }
    return NULL;
}

/* ---------- API for web.c ---------- */

static void *klog_main(void *arg);

void kl_measure_start(void) {
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 512 * 1024);
    int rc = pthread_create(&t, &at, measure_main, NULL);
    int rc2 = pthread_create(&t, &at, klog_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0 || rc2 != 0) {
        kl_log(NULL, "measure: thread start failed (%d, %d)", rc, rc2);
    }
}

void kl_measure_live(kl_measure_live_t *out) {
    pthread_mutex_lock(&g_mx);
    *out = g_live;
    pthread_mutex_unlock(&g_mx);
}

static int queue_mark(const char *label, uint64_t at) {
    int rc = -1;
    pthread_mutex_lock(&g_mx);
    /* while a launch is pending (run not started yet) marks wait for the run */
    if ((g_live.active || g_launch_tid[0]) && g_npending_marks < MAX_MARKS) {
        char clean[48];
        size_t o = 0;
        for (const char *p = label; *p && o + 1 < sizeof(clean); p++) {
            unsigned char c = (unsigned char)*p;
            clean[o++] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;   /* no tabs or newlines in the file */
        }
        clean[o] = '\0';
        g_pending_at[g_npending_marks] = at;
        snprintf(g_pending_mark[g_npending_marks++], 48, "%s", o ? clean : "mark");
        rc = 0;
    }
    pthread_mutex_unlock(&g_mx);
    return rc;
}

int kl_measure_mark(const char *label) {
    return queue_mark(label, kl_now_ms());
}

/* ---------- automatic marks from the kernel log ----------
 * klogsrv sends /dev/klog to every client on port 3232; this thread is one more client, and only
 * while recording is on. It must keep reading: klogsrv writes to its clients one after another,
 * so a client that stops reading would hold up the others. */

static void klog_line(const char *l, uint64_t now) {
    const char *p;
    static const char launch[] = "launchApp(";
    if ((p = strstr(l, launch))) {
        char t[TID_LEN + 1];
        p += sizeof(launch) - 1;
        if (strnlen(p, TID_LEN + 1) < TID_LEN + 1) {
            return;
        }
        memcpy(t, p, TID_LEN);
        t[TID_LEN] = '\0';
        if (is_game_tid(t) && p[TID_LEN] == ')') {
            pthread_mutex_lock(&g_mx);
            if (!g_live.active) {
                memcpy(g_launch_tid, t, sizeof(t));
                g_launch_at = now;
                g_npending_marks = 0;   /* anything left from a launch that never started */
                g_nsaves = 0;
            }
            pthread_mutex_unlock(&g_mx);
        }
        return;
    }
    static const char splash[] = "OnFocusActiveSceneChanged [SplashScreen.";
    if ((p = strstr(l, splash)) && strstr(p, "-> [AppScreen")) {
        char t[TID_LEN + 1];
        p += sizeof(splash) - 1;
        if (strnlen(p, TID_LEN) < TID_LEN) {
            return;
        }
        memcpy(t, p, TID_LEN);
        t[TID_LEN] = '\0';
        pthread_mutex_lock(&g_mx);
        bool ours = (g_live.active && !strcmp(g_live.tid, t)) || (!g_live.active && !strcmp(g_launch_tid, t));
        pthread_mutex_unlock(&g_mx);
        if (ours) {
            queue_mark("On screen", now);
        }
        return;
    }
    if ((p = strstr(l, "[libSceSaveData] Mounted > ")) && (p = strstr(p, "dirName="))) {
        char dir[40];
        size_t n = 0;
        p += 8;
        while (p[n] && p[n] != ',' && p[n] != '\r' && p[n] != '\n' && n + 1 < sizeof(dir)) {
            dir[n] = p[n];
            n++;
        }
        dir[n] = '\0';
        if (!n) {
            return;
        }
        pthread_mutex_lock(&g_mx);
        bool fresh = g_live.active || g_launch_tid[0];
        for (int i = 0; fresh && i < g_nsaves; i++) {
            fresh = strcmp(g_saves[i], dir) != 0;
        }
        if (fresh && g_nsaves < 16) {
            snprintf(g_saves[g_nsaves++], sizeof(g_saves[0]), "%s", dir);
        }
        pthread_mutex_unlock(&g_mx);
        if (fresh) {
            char label[48];
            snprintf(label, sizeof(label), "Save loaded: %s", dir);
            queue_mark(label, now);
        }
    }
}

static void *klog_main(void *arg) {
    (void)arg;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), KL_PROC_NAME);
#endif
    int fd = -1;
    bool told = false;
    char buf[4096];
    size_t have = 0;
    for (;;) {
        if (!kl_exists(KL_MEASURE_ON)) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
            }
            told = false;
            sleep(1);
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in a;
            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            a.sin_port = htons(KLOG_PORT);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
                if (!told) {
                    told = true;
                    kl_log(NULL, "measure: no klog server on port %d; automatic marks off (Mark still works)", KLOG_PORT);
                }
                if (fd >= 0) {
                    close(fd);
                }
                fd = -1;
                sleep(5);
                continue;
            }
            struct timeval tv = {1, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            have = 0;
            told = false;
            kl_log(NULL, "measure: reading the kernel log for automatic marks (launch, on screen, save loaded)");
        }
        ssize_t r = recv(fd, buf + have, sizeof(buf) - 1 - have, 0);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        if (r <= 0) {
            close(fd);
            fd = -1;
            sleep(1);
            continue;
        }
        uint64_t now = kl_now_ms();
        have += (size_t)r;
        buf[have] = '\0';
        char *start = buf, *nl;
        while ((nl = strchr(start, '\n'))) {
            *nl = '\0';
            klog_line(start, now);
            start = nl + 1;
        }
        have = (size_t)(buf + have - start);
        if (have == sizeof(buf) - 1) {
            have = 0;   /* a line longer than the buffer: drop it */
        }
        memmove(buf, start, have);
    }
    return NULL;
}
