/* k-inj: entry point.
 * GPL-3.0-or-later, see LICENSE. */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <ps5/kernel.h>

#include "kl.h"

/* The Payload Manager stops a payload with SIGTERM, then SIGKILL 1.5 s later. A running game is
 * left alone: its kit stays mounted until the next k-inj adopts and tidies it, or until reboot.
 * Closing the game instead would cost unsaved progress, and leftover mounts don't crash anything.
 *
 * Order matters, because the time is short:
 *  1. nothing new is mounted from now on (a mount under way finishes first);
 *  2. our drive views come out of every game sandbox at once, whether or not a kit is still mounted
 *     there: the console's teardown can reach a drive through one (see kl_release_drives). That
 *     needs no kit lock, so it never waits behind a build or restore;
 *  3. a kit operation under way gets its moment to finish its step (the lock is kept for good);
 *  4. log and notify, then exit.
 * The same runs when the watcher gives up (main below) and when the control page's power button is
 * used (web.c, after its answer has been sent). Only the first caller runs it. */
static int g_shutting_down;   /* atomic access */

void kl_shut_down(const char *why, bool asked) {
    if (__atomic_exchange_n(&g_shutting_down, 1, __ATOMIC_ACQ_REL)) {
        for (;;) {
            pause();   /* the first caller exits the process */
        }
    }
    uint64_t t0 = kl_now_ms();
    bool frozen = kl_mounts_freeze(300);
    char drives[256];
    int nd = kl_release_drives(drives, sizeof(drives));
    bool held = kl_kits_hold(1000);   /* lets a build or restore under way finish its step */
    char tids[256];
    int n = kl_mounted_kits(tids, sizeof(tids));
    kl_log(NULL, "stop: %s; %s; drive views %s; %s; %s, exiting after %llu ms", why,
           frozen ? "no new mounts" : "a mount was still under way",
           nd > 0 ? drives : nd == 0 ? "none in game sandboxes" : "mount table unreadable",
           held ? "no kit operation under way" : "a kit operation was still running",
           n > 0 ? tids : n == 0 ? "no kit mounted" : "mount table unreadable",
           (unsigned long long)(kl_now_ms() - t0));
    if (n > 0) {
        kl_log(NULL, "stop: %d kit(s) left mounted (%s); the next k-inj adopts them, or reboot", n, tids);
        char names[256] = "";
        char *save = NULL;
        for (char *t = strtok_r(tids, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
            char name[128];
            kl_game_label(t, name, sizeof(name));
            size_t u = strlen(names);
            snprintf(names + u, sizeof(names) - u, "%s%s", u ? ", " : "", name);
        }
        kl_notify(KL_NAME " closed while a kit was mounted (%s).\nRun " KL_NAME " again or reboot as soon as possible.",
                  names);
    } else {
        kl_notify(KL_NAME " stopped%s", asked ? "" : ", see log");
    }
    _exit(0);
}

static void *stop_thread(void *arg) {
    sigset_t *set = arg;
    int sig = 0;
    while (sigwait(set, &sig) != 0) {
    }
    char why[32];
    snprintf(why, sizeof(why), "signal %d", sig);
    kl_shut_down(why, true);
    return NULL;
}

int main(void) {
    syscall(SYS_thr_set_name, -1, KL_PROC_NAME);
    signal(SIGPIPE, SIG_IGN);   /* a browser closing early must not end the payload */

    /* Never beside another copy, the other variant, or another tool that mounts game libraries. */
    char why[256];
    if (kl_guard(why, sizeof(why))) {
        kl_log(NULL, "not started: %s", why);
        kl_notify(KL_NAME " not started: %s", why);
        return 0;
    }
    kl_log_init();

    /* SIGTERM goes to stop_thread alone: blocked here, before any other thread starts. */
    static sigset_t stop_set;
    sigemptyset(&stop_set);
    sigaddset(&stop_set, SIGTERM);
    sigaddset(&stop_set, SIGINT);
    pthread_sigmask(SIG_BLOCK, &stop_set, NULL);
    pthread_t st;
    if (pthread_create(&st, NULL, stop_thread, &stop_set) == 0) {
        pthread_detach(st);
    } else {
        kl_log(NULL, "stop thread not started errno=%d; a stop will be a plain kill", errno);
        pthread_sigmask(SIG_UNBLOCK, &stop_set, NULL);
    }

    kl_mkdirs(KL_KITS, 0777);
    kl_mkdirs(KL_ENABLED, 0777);

    /* Firmware as BCD, 0xMMmm0000 (13.20 = 0x13200000), so every log says what it ran on. */
    uint32_t fw = kernel_get_fw_version();
    kl_log(NULL, "%s %s started (built %s %s), pid %d, firmware %x.%02x (0x%08x)", KL_NAME, KL_VERSION,
           __DATE__, __TIME__, getpid(), (fw >> 24) & 0xff, (fw >> 16) & 0xff, fw);
    kl_parts_sync();
    kl_kit_commit_staged();   /* a rebuild staged before a restart */

    char old_off[PATH_MAX];
    snprintf(old_off, sizeof(old_off), "%s/OFF", KL_ROOT);
    if (unlink(old_off) == 0) {
        kl_log(NULL, "removed the OFF file: there is no global switch any more; each game's own switch decides");
    }
    char old_unlock[PATH_MAX];
    snprintf(old_unlock, sizeof(old_unlock), "%s/unlock", KL_ROOT);
    if (kl_is_dir(old_unlock)) {
        kl_rmtree(old_unlock);
        kl_log(NULL, "removed the unlock folder: kits are unlocked on the control page now");
    }
    int enabled = 0;
    int kits = kl_count_kits(&enabled);
    kl_log(NULL, "%d kit(s), %d enabled", kits, enabled);
    kl_web_start();
    kl_runlog_start();
    kl_report_start();
    kl_measure_start();
    char web[48] = "";
    if (!kl_exists(KL_NOWEB)) {
        snprintf(web, sizeof(web), "\nControl page on port %d", KL_WEB_PORT);
    }
    kl_notify(KL_NAME " %s: %d kit(s), %d enabled%s", KL_VERSION, kits, enabled, web);

    kl_watch();

    kl_log(NULL, "watcher stopped; exiting");
    kl_shut_down("the launch watcher stopped", false);
    return 1;
}
