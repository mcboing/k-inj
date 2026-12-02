/* k-inj: the kernel log, read from the kernel's own message buffer.
 *
 * kern.msgbuf hands back the last 128 KB of the kernel log, oldest first, to any process that asks
 * (proven on 13.20). Reading it needs no klog server: klogsrv on port 3232 can stall for every
 * client while still accepting connections, and then a client sees nothing at all.
 *
 * A reader thread takes a snapshot once a second while anyone is subscribed, finds where the last
 * snapshot ended (its final bytes, searched for in the new one), and hands each new complete line
 * to the subscribers. When those bytes can't be found, more than a whole buffer was written in one
 * second (or the buffer was cleared): the subscribers are told about the gap and get the whole
 * snapshot.
 *
 * Copyright (C) 2026 mcboing. GPL-3.0-or-later, see LICENSE. */
#include <errno.h>
#include <pthread.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#ifndef KL_HOST_MSGBUF
#include <sys/sysctl.h>
#endif

#include "kl.h"

#define SNAP_MAX   (256 * 1024)   /* the buffer is 128 KB on 13.20; room if a firmware grows it */
#define SUBS_MAX   4
#define POLL_FAST_US 250000   /* while a report or Measure records: marks land within ~0.25 s */
#define POLL_SLOW_US 1000000  /* only the always-on run log listening: once a second is plenty */

/* ---------- pure part (host-tested) ---------- */

void kl_kbuf_init(kl_kbuf_t *st) {
    memset(st, 0, sizeof(*st));
}

/* The text in snap that came after the previous snapshot. The first call primes the state and
 * returns nothing (what is already in the buffer belongs to before the reader started), unless
 * take_backlog is set. *gap = true when the previous snapshot's end can't be found. */
size_t kl_kbuf_new_text(kl_kbuf_t *st, const char *snap, size_t len, bool take_backlog,
                        const char **out, bool *gap) {
    *gap = false;
    *out = snap + len;
    size_t start = len;
    if (!st->primed) {
        st->primed = true;
        start = take_backlog ? 0 : len;
    } else if (st->ntail && st->ntail <= len) {
        /* the last place the old tail occurs: repeated chatter can make it occur more than once.
         * (The SDK declares memmem but no library provides it.) */
        const char *hit = NULL;
        for (size_t i = len - st->ntail + 1; i-- > 0;) {
            if (snap[i] == st->tail[0] && !memcmp(snap + i, st->tail, st->ntail)) {
                hit = snap + i;
                break;
            }
        }
        if (hit) {
            start = (size_t)(hit - snap) + st->ntail;
        } else {
            *gap = true;
            start = 0;
        }
    } else {
        *gap = true;   /* the buffer shrank below what we kept: treat it as lost lines */
        start = 0;
    }
    size_t keep = len < sizeof(st->tail) ? len : sizeof(st->tail);
    memcpy(st->tail, snap + len - keep, keep);
    st->ntail = keep;
    *out = snap + start;
    return len - start;
}

/* ---------- reader thread ---------- */

typedef struct {
    kl_klog_fn fn;
    void *ctx;
    bool fast;
} sub_t;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static sub_t g_subs[SUBS_MAX];
static bool g_started;

/* Lines the buffer already held when a subscriber joined are not handed to it: a report is armed
 * before its launch, and Measure only wants what happens while it records. */
int kl_klog_subscribe(kl_klog_fn fn, void *ctx, bool fast) {
    int slot = -1;
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < SUBS_MAX; i++) {
        if (!g_subs[i].fn) {
            g_subs[i] = (sub_t){fn, ctx, fast};
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_mx);
    return slot;
}

void kl_klog_unsubscribe(int slot) {
    if (slot < 0 || slot >= SUBS_MAX) {
        return;
    }
    pthread_mutex_lock(&g_mx);
    memset(&g_subs[slot], 0, sizeof(g_subs[slot]));
    pthread_mutex_unlock(&g_mx);
}

/* One snapshot of the kernel's buffer; NULs (seen between records) become newlines. */
static size_t snapshot(char *buf, size_t cap) {
    size_t len = cap;
    if (kl_msgbuf_read(buf, &len) != 0) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (!buf[i]) {
            buf[i] = '\n';
        }
    }
    return len;
}

/* Under the lock, so a subscriber that has unsubscribed gets no further call. Callbacks must not
 * subscribe or unsubscribe themselves. */
static void fan_out(const char *line, uint64_t now) {
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < SUBS_MAX; i++) {
        if (g_subs[i].fn) {
            g_subs[i].fn(line, now, g_subs[i].ctx);
        }
    }
    pthread_mutex_unlock(&g_mx);
}

/* Cuts text into complete lines; an unfinished last line waits in carry for the next snapshot. */
void kl_kbuf_lines(const char *text, size_t n, char *carry, size_t *ncarry, size_t carry_cap,
                   void (*emit)(const char *line, void *arg), void *arg) {
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        if (c == '\n' || c == '\r') {
            if (*ncarry) {
                carry[*ncarry < carry_cap ? *ncarry : carry_cap - 1] = '\0';
                emit(carry, arg);
                *ncarry = 0;
            }
        } else if (*ncarry + 1 < carry_cap) {
            carry[(*ncarry)++] = c;
        }
    }
}

static void emit_line(const char *line, void *arg) {
    fan_out(line, *(const uint64_t *)arg);
}

static void *reader_main(void *arg) {
    (void)arg;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), KL_PROC_NAME);
#endif
    char *snap = malloc(SNAP_MAX);
    static kl_kbuf_t st;
    static char carry[2048];
    size_t ncarry = 0;
    bool told = false, idle = true, partial = false;
    if (!snap) {
        kl_log(NULL, "kernel log: no memory for the reader");
        return NULL;
    }
    for (;;) {
        int n = 0;
        bool fast = false;
        pthread_mutex_lock(&g_mx);
        for (int i = 0; i < SUBS_MAX; i++) {
            n += g_subs[i].fn != NULL;
            fast |= g_subs[i].fn && g_subs[i].fast;
        }
        pthread_mutex_unlock(&g_mx);
        useconds_t poll = fast ? POLL_FAST_US : POLL_SLOW_US;
        if (!n) {
            idle = true;   /* nobody listening: start over from the next snapshot */
            sleep(1);
            continue;
        }
        size_t len = snapshot(snap, SNAP_MAX);
        if (!len) {
            if (!told) {
                told = true;
                kl_log(NULL, "kernel log: the console refused kern.msgbuf (errno=%d); automatic marks off", errno);
            }
            sleep(5);
            continue;
        }
        told = false;
        bool priming = idle;
        if (idle) {
            kl_kbuf_init(&st);
            ncarry = 0;
            idle = false;
        }
        const char *text;
        bool gap;
        size_t nt = kl_kbuf_new_text(&st, snap, len, false, &text, &gap);
        if (priming) {
            /* the line being written when we started is only half ours: skip to its end */
            partial = snap[len - 1] != '\n';
            usleep(poll);
            continue;
        }
        if (partial && nt) {
            const char *nl = memchr(text, '\n', nt);
            size_t skip = nl ? (size_t)(nl - text) + 1 : nt;
            text += skip;
            nt -= skip;
            partial = nl == NULL;
        }
        uint64_t now = kl_now_ms();
        if (gap) {
            ncarry = 0;
            fan_out(KL_KLOG_GAP, now);
        }
        kl_kbuf_lines(text, nt, carry, &ncarry, sizeof(carry), emit_line, &now);
        usleep(poll);
    }
    return NULL;
}

void kl_klog_start(void) {
    pthread_mutex_lock(&g_mx);
    bool go = !g_started;
    g_started = true;
    pthread_mutex_unlock(&g_mx);
    if (!go) {
        return;
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    int rc = pthread_create(&t, &at, reader_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        kl_log(NULL, "kernel log: reader thread failed to start (%d)", rc);
    }
}

#ifndef KL_HOST_MSGBUF
int kl_msgbuf_read(char *buf, size_t *len) {
    return sysctlbyname("kern.msgbuf", buf, len, NULL, 0);
}
#endif
