/* Host stand-in for procmods.c: processes come from TEST_ROOT/proc/<pid>, one "handle path" per line.
 * A module's exports are read from a real file with dyn.c: TEST_ROOT/proc/<pid>.files/<name> if
 * present (what that process "loaded"), else the console library folder of the fixture. */
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kl.h"

#define PROC TEST_ROOT "/proc"

int kl_proc_modules(pid_t pid, kl_pmod_t *out, int max) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%d", PROC, (int)pid);
    FILE *f = fopen(p, "r");
    if (!f) {
        errno = ESRCH;
        return -1;
    }
    int n = 0;
    char line[512];
    while (n < max && fgets(line, sizeof(line), f)) {
        unsigned h;
        char path[256];
        if (sscanf(line, "%u %255s", &h, path) == 2) {
            out[n].handle = h;
            snprintf(out[n].path, sizeof(out[n].path), "%s", path);
            n++;
        }
    }
    fclose(f);
    return n;
}

static char g_loaded[16][PATH_MAX];   /* kl_sys_load handles 9000.. */

static int file_exports(const char *file, char (**nids)[12], int *count) {
    kl_dyn_t d;
    if (kl_dyn_read(file, &d) != 0) {
        return -1;
    }
    *nids = malloc((size_t)(d.nexp ? d.nexp : 1) * sizeof(**nids));
    if (!*nids) {
        kl_dyn_free(&d);
        return -1;
    }
    memcpy(*nids, d.exp, (size_t)d.nexp * sizeof(**nids));
    *count = d.nexp;
    kl_dyn_free(&d);
    return 0;
}

int kl_proc_exports(pid_t pid, unsigned handle, char (**nids)[12], int *count) {
    *nids = NULL;
    *count = 0;
    if (pid == getpid() && handle >= 9000 && handle < 9016 && g_loaded[handle - 9000][0]) {
        return file_exports(g_loaded[handle - 9000], nids, count);
    }
    kl_pmod_t m[256];
    int n = kl_proc_modules(pid, m, 256);
    for (int i = 0; i < n; i++) {
        if (m[i].handle != handle) continue;
        const char *b = strrchr(m[i].path, '/');
        b = b ? b + 1 : m[i].path;
        char f[PATH_MAX];
        snprintf(f, sizeof(f), "%s/%d.files/%s", PROC, (int)pid, b);
        if (!kl_is_file(f)) snprintf(f, sizeof(f), "%s/%s", KL_SYSTEM_LIB, b);
        return file_exports(f, nids, count);
    }
    errno = ENOENT;
    return -1;
}

int kl_all_pids(pid_t *out, int max) {
    DIR *d = opendir(PROC);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(d))) {
        char *end;
        long v = strtol(e->d_name, &end, 10);
        if (*end == '\0' && v > 0) out[n++] = (pid_t)v;
    }
    closedir(d);
    return n;
}

int kl_sys_load(const char *path, unsigned *handle) {
    if (!kl_is_file(path)) {
        errno = ENOENT;
        return -1;
    }
    if (strstr(path, "Refuse")) {   /* fixture: a library the console will not load */
        errno = EPERM;
        return -1;
    }
    for (int i = 0; i < 16; i++) {
        if (!g_loaded[i][0]) {
            snprintf(g_loaded[i], sizeof(g_loaded[i]), "%s", path);
            *handle = 9000 + (unsigned)i;
            return 0;
        }
    }
    errno = ENOMEM;
    return -1;
}

int kl_sys_unload(unsigned handle) {
    if (handle >= 9000 && handle < 9016) g_loaded[handle - 9000][0] = '\0';
    return 0;
}

bool kl_alive(pid_t pid) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%d", PROC, (int)pid);
    return kl_is_file(p);
}
