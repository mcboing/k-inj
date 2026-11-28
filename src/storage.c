/* k-inj: what k-inj keeps on the console, and keeping Measure's runs in bounds.
 * Measure runs are <id>.json/.csv/.marks/.threads in KL_MEASURE; they are kept to KL_RUNS_MAX
 * altogether, oldest run first out. The log caps itself (log.c).
 * GPL-3.0-or-later, see LICENSE. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

/* Bytes under path (a file or a tree); links are not followed. */
uint64_t kl_du(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        return S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0;
    }
    uint64_t sum = 0;
    DIR *d = opendir(path);
    if (!d) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        sum += kl_du(p);
    }
    closedir(d);
    return sum;
}

/* ---------- Measure runs ---------- */

#define MAX_RUNS 1024

typedef struct {
    char     id[48];
    uint64_t bytes;
    time_t   oldest;   /* earliest mtime among its files: when it was recorded */
} run_t;

static const char *RUN_EXT[] = {"json", "csv", "marks", "threads"};

/* The run id of a file name, or false for anything that isn't a run's file. */
static bool run_of(const char *name, char id[48]) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || (size_t)(dot - name) >= 48) {
        return false;
    }
    for (size_t i = 0; i < sizeof(RUN_EXT) / sizeof(RUN_EXT[0]); i++) {
        if (!strcmp(dot + 1, RUN_EXT[i])) {
            snprintf(id, 48, "%.*s", (int)(dot - name), name);
            return true;
        }
    }
    return false;
}

static int list_runs(run_t *runs, int max) {
    int n = 0;
    DIR *d = opendir(KL_MEASURE);
    if (!d) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        char id[48], p[PATH_MAX];
        struct stat st;
        if (!run_of(e->d_name, id)) {
            continue;
        }
        snprintf(p, sizeof(p), "%s/%s", KL_MEASURE, e->d_name);
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        int i = 0;
        while (i < n && strcmp(runs[i].id, id)) {
            i++;
        }
        if (i == n) {
            if (n == max) {
                continue;
            }
            snprintf(runs[n].id, sizeof(runs[n].id), "%s", id);
            runs[n].bytes = 0;
            runs[n].oldest = st.st_mtime;
            n++;
        }
        runs[i].bytes += (uint64_t)st.st_size;
        if (st.st_mtime < runs[i].oldest) {
            runs[i].oldest = st.st_mtime;
        }
    }
    closedir(d);
    return n;
}

static void delete_run(const char *id) {
    for (size_t i = 0; i < sizeof(RUN_EXT) / sizeof(RUN_EXT[0]); i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s.%s", KL_MEASURE, id, RUN_EXT[i]);
        unlink(p);
    }
}

static bool recording(const char *id) {
    kl_measure_live_t lv;
    kl_measure_live(&lv);
    return lv.active && !strcmp(lv.id, id);
}

void kl_runs_usage(int *count, uint64_t *bytes) {
    run_t *runs = calloc(MAX_RUNS, sizeof(run_t));
    int n = runs ? list_runs(runs, MAX_RUNS) : 0;
    *count = n;
    *bytes = 0;
    for (int i = 0; i < n; i++) {
        *bytes += runs[i].bytes;
    }
    free(runs);
}

/* Deletes the oldest runs until all of them fit in max bytes; never the one being recorded. */
int kl_runs_prune(uint64_t max) {
    run_t *runs = calloc(MAX_RUNS, sizeof(run_t));
    if (!runs) {
        return 0;
    }
    int n = list_runs(runs, MAX_RUNS), gone = 0;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        total += runs[i].bytes;
    }
    while (total > max) {
        int old = -1;
        for (int i = 0; i < n; i++) {
            if (runs[i].id[0] && !recording(runs[i].id) && (old < 0 || runs[i].oldest < runs[old].oldest)) {
                old = i;
            }
        }
        if (old < 0) {
            break;
        }
        delete_run(runs[old].id);
        kl_log(NULL, "measure: run %s deleted to keep runs under %llu MB", runs[old].id,
               (unsigned long long)(max >> 20));
        total -= runs[old].bytes;
        runs[old].id[0] = '\0';
        gone++;
    }
    free(runs);
    return gone;
}

/* Every run but the one being recorded; returns how many went. */
int kl_runs_delete_all(void) {
    run_t *runs = calloc(MAX_RUNS, sizeof(run_t));
    if (!runs) {
        return -1;
    }
    int n = list_runs(runs, MAX_RUNS), gone = 0;
    for (int i = 0; i < n; i++) {
        if (!recording(runs[i].id)) {
            delete_run(runs[i].id);
            gone++;
        }
    }
    free(runs);
    return gone;
}

/* ---------- the page's Storage section ---------- */

/* Kits and their .prev copies, apart. */
static void kits_usage(uint64_t *kits, uint64_t *prev) {
    *kits = *prev = 0;
    DIR *d = opendir(KL_KITS);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", KL_KITS, e->d_name);
        size_t l = strlen(e->d_name);
        if (l > 5 && !strcmp(e->d_name + l - 5, ".prev")) {
            *prev += kl_du(p);
        } else {
            *kits += kl_du(p);
        }
    }
    closedir(d);
}

int kl_storage_json(char *out, size_t len) {
    uint64_t kits, prev, runs_b;
    int runs;
    kits_usage(&kits, &prev);
    kl_runs_usage(&runs, &runs_b);
    uint64_t log = kl_du(KL_LOG) + kl_du(KL_LOG_OLD);
    uint64_t lib = kl_du(KL_PARTS);
    /* active/ holds hard links to kit files: no space of its own, so it isn't counted */
    uint64_t other = kl_du(KL_LOADED) + kl_du(KL_SYSLIB) + kl_du(KL_BUILD) + kl_du(KL_ENABLED) + kl_du(KL_DISABLED);
    return snprintf(out, len,
                    "{\"log\":%llu,\"log_max\":%llu,\"runs\":%d,\"runs_bytes\":%llu,\"runs_max\":%llu,"
                    "\"run_hours\":%d,\"kits\":%llu,\"prev\":%llu,\"library\":%llu,\"other\":%llu}",
                    (unsigned long long)log, (unsigned long long)(2ULL * KL_LOG_MAX), runs,
                    (unsigned long long)runs_b, (unsigned long long)KL_RUNS_MAX, KL_RUN_HOURS,
                    (unsigned long long)kits, (unsigned long long)prev, (unsigned long long)lib,
                    (unsigned long long)other);
}
