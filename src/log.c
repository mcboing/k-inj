/* k-inj: log file, kernel log mirror and console notifications .
 * GPL-3.0-or-later, see LICENSE. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <ps5/klog.h>

#include "kl.h"

typedef struct notify_request {
    char unused[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static pthread_mutex_t g_log_mx = PTHREAD_MUTEX_INITIALIZER;   /* watcher and web threads */

uint64_t kl_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void stamp(char *out, size_t len) {
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t t = ts.tv_sec;
    gmtime_r(&t, &tm);
    snprintf(out, len, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
}

static void rotate_if_needed(void) {
    struct stat st;
    if (stat(KL_LOG, &st) == 0 && st.st_size >= KL_LOG_MAX) {
        unlink(KL_LOG_OLD);
        rename(KL_LOG, KL_LOG_OLD);
    }
}

void kl_log_init(void) {
    kl_mkdirs(KL_ROOT, 0777);
    rotate_if_needed();
}

void kl_log_clear(void) {
    pthread_mutex_lock(&g_log_mx);
    unlink(KL_LOG_OLD);
    int fd = open(KL_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        close(fd);
    }
    pthread_mutex_unlock(&g_log_mx);
}

void kl_log(const char *tid, const char *fmt, ...) {
    char msg[1024];
    char ts[40];
    char line[1200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    stamp(ts, sizeof(ts));
    int n = snprintf(line, sizeof(line), "%s %s%s%s\n", ts,
                     tid ? tid : "", tid ? " " : "", msg);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        n = sizeof(line) - 1;
        line[n - 1] = '\n';
    }

    pthread_mutex_lock(&g_log_mx);
    rotate_if_needed();
    int fd = open(KL_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, line, (size_t)n);
        close(fd);
    }
    pthread_mutex_unlock(&g_log_mx);
    klog_printf("[K-INJ] %s%s%s\n", tid ? tid : "", tid ? " " : "", msg);
    printf("[K-INJ] %s", line);
}

void kl_notify(const char *fmt, ...) {
    notify_request_t req;
    va_list ap;

    memset(&req, 0, sizeof(req));
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message) - 1, fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
