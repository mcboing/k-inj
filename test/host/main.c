/* Host test: the control page alone, plus the launch checks the watcher would run. */
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <stdlib.h>
#include "kl.h"

static void stop(int sig) { (void)sig; exit(0); }   /* lets the sanitizers report at exit */

int main(void) {
    signal(SIGTERM, stop);
    kl_mkdirs(KL_KITS, 0777);
    kl_mkdirs(KL_ENABLED, 0777);
    kl_parts_sync();
    kl_kit_commit_staged();
    kl_web_start();
    kl_runlog_start();
    kl_report_start();
    for (;;) {
        usleep(500 * 1000);
        /* a game "starts": proc/launch holds "pid tid" lines (the watcher does this on the console) */
        FILE *lf = fopen(TEST_ROOT "/proc/launch", "r");
        if (lf) {
            int pid;
            char tid[16];
            while (fscanf(lf, "%d %15s", &pid, tid) == 2) {
                kl_loaded_seen(pid, tid);
            }
            fclose(lf);
            unlink(TEST_ROOT "/proc/launch");
        }
        kl_kit_commit_staged();
        kl_loaded_poll(kl_now_ms());
    }
}
