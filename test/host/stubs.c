/* Host (Linux) stand-ins for the PS5-only parts of util.c, log.c and watcher.c.
 * Only for test/host: the console build never compiles this file. */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

uint64_t kl_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void kl_log(const char *tid, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    FILE *f = fopen(KL_LOG, "a");
    if (f) {
        fprintf(f, "%04d-%02d-%02dT%02d:%02d:%02d.000Z %s%s%s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                tm.tm_hour, tm.tm_min, tm.tm_sec, tid ? tid : "", tid ? " " : "", msg);
        fclose(f);
    }
    printf("[K-INJ] %s%s%s\n", tid ? tid : "", tid ? " " : "", msg);
    fflush(stdout);
}

void kl_log_clear(void) {
    unlink(KL_LOG_OLD);
    FILE *f = fopen(KL_LOG, "w");
    if (f) {
        fclose(f);
    }
}

void kl_notify(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    printf("[TOAST] %s\n", msg);
    fflush(stdout);
}

/* main.c's stop: no mounts here, so log and exit (exit, not _exit, so the sanitizers report). */
void kl_shut_down(const char *why, bool asked) {
    kl_log(NULL, "stop: %s; exiting", why);
    kl_notify(KL_NAME " stopped%s", asked ? "" : ", see log");
    exit(0);
}

bool kl_is_tid(const char *s) {
    if (!s || strlen(s) != TID_LEN) return false;
    for (int i = 0; i < 4; i++) if (!isupper((unsigned char)s[i])) return false;
    for (int i = 4; i < TID_LEN; i++) if (!isdigit((unsigned char)s[i])) return false;
    return true;
}
bool kl_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
bool kl_is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
bool kl_is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }

bool kl_dir_has_files(const char *path) {
    DIR *d = opendir(path);
    if (!d) return false;
    struct dirent *e;
    bool any = false;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        if (kl_is_file(p)) { any = true; break; }
    }
    closedir(d);
    return any;
}

int kl_mkdirs(const char *path, int mode) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return mkdir(tmp, mode) != 0 && errno != EEXIST ? -1 : 0;
}

int kl_rmtree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    chmod(path, 0777);
    DIR *d = opendir(path);
    if (!d) return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        if (kl_rmtree(p) != 0) rc = -1;
    }
    closedir(d);
    return rmdir(path) != 0 ? -1 : rc;
}

/* Fake mount table: TEST_ROOT/mounts.txt, one "fstype from on" per line. */
int kl_all_mounts(kl_mount_t **out) {
    *out = NULL;
    FILE *f = fopen(TEST_ROOT "/mounts.txt", "r");
    if (!f) return 0;
    kl_mount_t *v = calloc(64, sizeof(*v));
    int n = 0;
    char fs[64], from[1024], on[1024];
    while (n < 64 && fscanf(f, "%63s %1023s %1023s", fs, from, on) == 3) {
        snprintf(v[n].fstype, sizeof(v[n].fstype), "%s", fs);
        snprintf(v[n].from, sizeof(v[n].from), "%s", from);
        snprintf(v[n].on, sizeof(v[n].on), "%s", on);
        n++;
    }
    fclose(f);
    *out = v;
    return n;
}

bool kl_is_our_overlay(const kl_mount_t *m, const char *src) {
    if (strcmp(m->fstype, "unionfs") != 0) return false;
    const char *from = m->from;
    if (!strncmp(from, "<above>:", 8)) from += 8;
    return strcmp(from, src) == 0;
}

bool kl_installed(const char *tid) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", KL_USER_APP, tid);
    return kl_is_dir(p);
}

bool kl_json_string(const char *json, const char *key, char *out, size_t len) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p++ != ':') {
        return false;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p++ != '"') {
        return false;
    }
    /* Decodes \" \\ \/ \n \t and \uXXXX (to UTF-8; surrogate pairs become '?'). */
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < len) {
        if (*p != '\\') {
            out[n++] = *p++;
            continue;
        }
        if (n + 4 > len) {
            break;   /* no room for a decoded character */
        }
        p++;
        if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
            isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
            char hx[5] = {p[1], p[2], p[3], p[4], 0};
            unsigned c = (unsigned)strtoul(hx, NULL, 16);
            p += 5;
            if (c >= 0xd800 && c <= 0xdfff) {
                out[n++] = '?';
            } else if (c < 0x80) {
                out[n++] = (char)c;
            } else if (c < 0x800) {
                out[n++] = (char)(0xc0 | (c >> 6));
                out[n++] = (char)(0x80 | (c & 0x3f));
            } else {
                out[n++] = (char)(0xe0 | (c >> 12));
                out[n++] = (char)(0x80 | ((c >> 6) & 0x3f));
                out[n++] = (char)(0x80 | (c & 0x3f));
            }
        } else if (*p) {
            out[n++] = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p;
            p++;
        }
    }
    out[n] = '\0';
    return *p == '"';
}

bool kl_content_version(const char *tid, char *out, size_t len) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/param.json", KL_APPMETA, tid);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return kl_json_string(buf, "contentVersion", out, len);
}

int kl_active_sessions(void) {
    return kl_exists(TEST_ROOT "/mounts.txt") ? 1 : 0;
}

/* klogbuf.c on the host: the "kernel buffer" is a file the test writes ($ROOT/msgbuf). */
int kl_msgbuf_read(char *buf, size_t *len) {
    FILE *f = fopen(TEST_ROOT "/msgbuf", "r");
    if (!f) {
        *len = 0;
        return -1;
    }
    size_t n = fread(buf, 1, *len, f);
    fclose(f);
    *len = n;
    return 0;
}

/* A running game on the host: $ROOT/proc/running holds "<TID> <pid>" while it "runs". */
pid_t kl_find_title_pid(const char *tid) {
    FILE *f = fopen(TEST_ROOT "/proc/running", "r");
    if (!f) {
        return -1;
    }
    char t[16] = "";
    int pid = -1;
    int got = fscanf(f, "%15s %d", t, &pid);
    fclose(f);
    return got == 2 && !strcmp(t, tid) ? pid : -1;
}
