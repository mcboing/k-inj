/* k-inj: one record per game run in k-inj.log, kit or no kit.
 *
 * Follows the kernel log (klogbuf.c) and writes, for every game launch:
 *   - the launch request,
 *   - when the game reached the screen (AppScreen),
 *   - the saves it read (one line, written once the reads pause),
 *   - its first save write or save-memory sync of its own after the title screen (a working run
 *     writes its save soon after; a run stuck at a menu never does),
 *   - one closing line: how the run ended (crashed, closed, killed by the system after a hang, or
 *     quit by itself), with times counted from the launch request and the save counts.
 *
 * The parsing is pure (kl_run_line) so the host tests can feed it real klogs.
 *
 * Copyright (C) 2026 mcboing. GPL-3.0-or-later, see LICENSE. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kl.h"

#define READ_FLUSH_MS 2000ULL   /* save reads are written out once they pause this long */
#define AFTER_TITLE_MS 10000ULL /* a save write this long after the first save read = the game went on
                                 * past its title screen (the title screen itself may write once:
                                 * one game wrote its save 0.3 s after reading it, working or not) */

static const char *end_word(kl_run_end_t e) {
    switch (e) {
    case KL_RUN_CRASHED:     return "crashed";
    case KL_RUN_CLOSED:      return "closed by the user";
    case KL_RUN_KILLED_HANG: return "killed by the system (it could not be suspended)";
    case KL_RUN_KILLED:      return "killed by the system";
    case KL_RUN_QUIT:        return "quit by itself";
    case KL_RUN_LOST:        return "end not seen (another launch began)";
    default:                 return "ended";
    }
}

/* The title ID right after `key` in line, if it looks like one. */
static bool tid_after(const char *line, const char *key, char tid[TID_LEN + 1]) {
    const char *p = strstr(line, key);
    if (!p) {
        return false;
    }
    p += strlen(key);
    if (strnlen(p, TID_LEN) < TID_LEN) {
        return false;
    }
    memcpy(tid, p, TID_LEN);
    tid[TID_LEN] = '\0';
    return kl_is_tid(tid) && strncmp(tid, "NPXS", 4) != 0;
}

/* The save folder name after "dirName=" (up to the comma), or after "> " at the end of the line. */
static bool word_after(const char *line, const char *key, char *out, size_t cap, const char *stop) {
    const char *p = strstr(line, key);
    if (!p) {
        return false;
    }
    p += strlen(key);
    size_t n = 0;
    while (p[n] && !strchr(stop, p[n]) && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = '\0';
    return n > 0;
}

static double secs(const kl_run_t *r, uint64_t now) {
    return now > r->t0 ? (double)(now - r->t0) / 1000.0 : 0.0;
}

/* Is now far enough past the title screen's save reads (or, with no reads, past AppScreen)? */
static bool after_title(const kl_run_t *r, uint64_t now) {
    uint64_t ref = r->first_read_ms ? r->first_read_ms : r->on_screen_ms;
    return ref && now >= ref + AFTER_TITLE_MS;
}

static void flush_reads(kl_run_t *r, kl_run_sink sink, void *ctx) {
    if (!r->pending_reads[0]) {
        return;
    }
    char msg[512];
    snprintf(msg, sizeof(msg), "save read at %.1f s: %s", secs(r, r->pending_since), r->pending_reads);
    sink(r->tid, msg, ctx);
    r->pending_reads[0] = '\0';
}

static void finish(kl_run_t *r, kl_run_end_t how, uint64_t now, kl_run_sink sink, void *ctx) {
    flush_reads(r, sink, ctx);
    char screen[48] = "never on screen";
    if (r->on_screen_ms) {
        snprintf(screen, sizeof(screen), "on screen at %.1f s", secs(r, r->on_screen_ms));
    }
    char saved[64] = "no save after the title screen";
    if (r->saved_ms) {
        snprintf(saved, sizeof(saved), "saved after the title screen at %.1f s", secs(r, r->saved_ms));
    }
    char msg[512];
    snprintf(msg, sizeof(msg), "run ended at %.1f s: %s; %s; %s; save reads %d, writes %d, game syncs %d",
             secs(r, now), end_word(how), screen, saved, r->reads, r->writes, r->syncs);
    sink(r->tid, msg, ctx);
    r->end = how;
    r->active = false;
}

void kl_run_init(kl_run_t *r) {
    memset(r, 0, sizeof(*r));
}

void kl_run_line(kl_run_t *r, const char *line, uint64_t now, kl_run_sink sink, void *ctx) {
    char tid[TID_LEN + 1], word[64], msg[256];
    if (strstr(line, "[K-INJ]")) {
        return;   /* our own lines, read back from the kernel log */
    }
    if (r->active && r->pending_reads[0] && now - r->pending_since >= READ_FLUSH_MS &&
        now - r->last_read >= READ_FLUSH_MS) {
        flush_reads(r, sink, ctx);
    }
    if (tid_after(line, "[SceLncService] launchApp(", tid)) {
        if (r->active) {
            finish(r, KL_RUN_LOST, now, sink, ctx);
        }
        kl_run_init(r);
        memcpy(r->tid, tid, sizeof(tid));
        r->t0 = now;
        r->active = true;
        sink(r->tid, "launch requested", ctx);
        return;
    }
    if (!r->active) {
        return;
    }
    if (strstr(line, "OnFocusActiveSceneChanged [SplashScreen.") && strstr(line, "-> [AppScreen") &&
        strstr(line, r->tid) && !r->on_screen_ms) {
        r->on_screen_ms = now ? now : 1;
        snprintf(msg, sizeof(msg), "on screen at %.1f s", secs(r, now));
        sink(r->tid, msg, ctx);
        return;
    }
    if (strstr(line, "[libSceSaveData] Mounted > ") && word_after(line, "dirName=", word, sizeof(word), ",\r\n")) {
        r->reads++;
        if (!r->first_read_ms) {
            r->first_read_ms = now ? now : 1;
        }
        /* each folder's first read is logged; later mounts (often for a write) are only counted */
        char key[66];
        snprintf(key, sizeof(key), "|%s|", word);
        if (strstr(r->seen_dirs, key) || strlen(r->seen_dirs) + strlen(key) >= sizeof(r->seen_dirs)) {
            return;
        }
        strcat(r->seen_dirs, key);
        r->last_read = now;
        if (!r->pending_reads[0]) {
            r->pending_since = now;
        }
        size_t have = strlen(r->pending_reads);
        if (have + strlen(word) + 3 < sizeof(r->pending_reads)) {
            snprintf(r->pending_reads + have, sizeof(r->pending_reads) - have, "%s%s", have ? ", " : "", word);
        }
        return;
    }
    if (strstr(line, "[libSceSaveData] Update has finished") && word_after(line, "> ", word, sizeof(word), " \r\n")) {
        flush_reads(r, sink, ctx);
        r->writes++;
        if (!r->saved_ms && after_title(r, now)) {
            r->saved_ms = now;
            snprintf(msg, sizeof(msg), "save written at %.1f s: %s (first write after the title screen)", secs(r, now), word);
            sink(r->tid, msg, ctx);
        }
        return;
    }
    if (strstr(line, "[libSceSaveData] Sync savedata memory") && strstr(line, "has started") &&
        !strstr(line, "at app suspend")) {
        flush_reads(r, sink, ctx);
        r->syncs++;
        if (!r->saved_ms && after_title(r, now)) {
            r->saved_ms = now;
            snprintf(msg, sizeof(msg), "save memory synced by the game at %.1f s (first save after the title screen)", secs(r, now));
            sink(r->tid, msg, ctx);
        }
        return;
    }
    if (tid_after(line, "notifyAppCrash() titleId={", tid) && !strcmp(tid, r->tid)) {
        r->crashed = true;
        return;
    }
    if (strstr(line, "has been timed out") && strstr(line, "sceApplicationSuspend")) {
        r->hung = true;
        return;
    }
    /* the kill of our game: forceKill={0} = a normal close (PS button, Close Game; the requester's
     * app ID changes between sessions, so it isn't checked), forceKill={1} = forced */
    if (strstr(line, "BlockingKill()") && tid_after(line, "titleId={", tid) && !strcmp(tid, r->tid)) {
        if (strstr(line, "forceKill={0}")) {
            r->close_asked = true;
        } else {
            r->forced = true;
        }
        return;
    }
    if (tid_after(line, "ProcessTerm() big/mini app title_id = [", tid) && !strcmp(tid, r->tid)) {
        kl_run_end_t how = r->crashed ? KL_RUN_CRASHED : r->hung ? KL_RUN_KILLED_HANG
                         : r->close_asked ? KL_RUN_CLOSED : r->forced ? KL_RUN_KILLED : KL_RUN_QUIT;
        finish(r, how, now, sink, ctx);
    }
}

/* ---------- always-on subscriber ---------- */

static kl_run_t g_run;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;

static void log_sink(const char *tid, const char *msg, void *ctx) {
    (void)ctx;
    kl_log(tid, "%s", msg);
}

static void on_line(const char *line, uint64_t now, void *ctx) {
    (void)ctx;
    if (!strcmp(line, KL_KLOG_GAP)) {
        kl_log(NULL, "kernel log: lines were lost (more than the kernel's buffer was written at once)");
        return;
    }
    pthread_mutex_lock(&g_mx);
    kl_run_line(&g_run, line, now, log_sink, NULL);
    pthread_mutex_unlock(&g_mx);
}

void kl_runlog_start(void) {
    kl_klog_start();
    if (kl_klog_subscribe(on_line, NULL, false) < 0) {
        kl_log(NULL, "run log: no kernel-log slot free; launches without a kit are not logged");
    }
}

void kl_runlog_current(kl_run_t *out) {
    pthread_mutex_lock(&g_mx);
    *out = g_run;
    pthread_mutex_unlock(&g_mx);
}
