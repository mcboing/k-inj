/* Feeds klog files through runlog.c's kl_run_line() and prints the k-inj.log lines it would write.
 * Lines may start with the lab recorder's "[hh:mm:ss.mmm] " stamp; without one, each line is 10 ms. */
#include "../../src/runlog.c"
#include <ctype.h>

void kl_log(const char *tid, const char *fmt, ...) { (void)tid; (void)fmt; }
void kl_klog_start(void) {}
int kl_klog_subscribe(kl_klog_fn fn, void *ctx, bool fast) { (void)fn; (void)ctx; (void)fast; return 0; }
bool kl_is_tid(const char *s) {
    for (int i = 0; i < 4; i++) if (!isupper((unsigned char)s[i])) return false;
    for (int i = 4; i < 9; i++) if (!isdigit((unsigned char)s[i])) return false;
    return true;
}
static void print_sink(const char *tid, const char *msg, void *ctx) { (void)ctx; printf("  %s %s\n", tid, msg); }

int main(int argc, char **argv) {
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "r");
        if (!f) { perror(argv[a]); return 1; }
        printf("== %s\n", argv[a]);
        kl_run_t r; kl_run_init(&r);
        char line[8192]; uint64_t now = 0;
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            const char *l = line;
            int h, m, s, ms;
            if (sscanf(line, "[%d:%d:%d.%d]", &h, &m, &s, &ms) == 4 && line[13] == ']') {
                now = ((uint64_t)h * 3600 + m * 60 + s) * 1000 + ms;
                l = line + 15;
            } else {
                now += 10;
            }
            kl_run_line(&r, l, now, print_sink, NULL);
        }
        if (r.active) printf("  (log ends with %s still running)\n", r.tid);
        fclose(f);
    }
    return 0;
}
