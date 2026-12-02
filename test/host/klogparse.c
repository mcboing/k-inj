/* Feeds a klog file through measure.c's klog_line() and prints the marks it would place.
 * Build from the repository root, with the host stubs (as the host Makefile's flags):
 *   clang-18 -std=gnu11 -DKL_HOST_MSGBUF -DMNAMELEN=1024 -DMFSNAMELEN=16 -DTEST_ROOT='"/tmp/kinj-host"'
 *     -DKL_ROOT='"/tmp/kinj-host/data/k-inj"' -DKL_APPMETA='"/tmp/kinj-host/user/appmeta"'
 *     -DKL_USER_APP='"/tmp/kinj-host/user/app"' -DKL_PREFIX='"/tmp/kinj-host"' -Itest/host/fakeinc -Isrc
 *     -o klogparse test/host/klogparse.c test/host/stubs.c src/klogbuf.c src/storage.c src/sha256.c -lpthread */

#include "../../src/measure.c"
bool kl_title_of(pid_t pid, char tid[TID_LEN + 1]) { (void)pid; (void)tid; return false; }
void kl_kit_fakelib(const char *tid, char *out, size_t len) { snprintf(out, len, "/k/%s", tid); }
bool kl_file_off(const char *tid, const char *name) { (void)tid; (void)name; return false; }
int kl_files_off(const char *tid, char *list, size_t len) { (void)tid; if (len) list[0] = 0; return 0; }
bool kl_is_kit_overlay(const kl_mount_t *m, const char *tid) { (void)m; (void)tid; return false; }
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "r");
    char line[4096];
    uint64_t now = 0;
    int run = 0;
    while (fgets(line, sizeof(line), f)) {
        now += 1;   /* one "ms" per line */
        line[strcspn(line, "\n")] = 0;
        bool was = g_launch_tid[0];
        klog_line(line, now);
        if (!was && g_launch_tid[0]) { printf("--- launch %d: %s at line %llu\n", ++run, g_launch_tid, (unsigned long long)now); }
        if (strstr(line, "createApp")) {   /* pretend the run starts here, then drain marks */
            pthread_mutex_lock(&g_mx); g_live.active = true; snprintf(g_live.tid, sizeof(g_live.tid), "%s", g_launch_tid); g_launch_tid[0] = 0; pthread_mutex_unlock(&g_mx);
        }
        if (strstr(line, "Kill App") && g_live.active) {
            for (int i = 0; i < g_npending_marks; i++) printf("   mark: %-36s line %llu\n", g_pending_mark[i], (unsigned long long)g_pending_at[i]);
            g_npending_marks = 0; g_live.active = false; g_nsaves = 0;
        }
    }
    return 0;
}
