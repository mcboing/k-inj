/* Masks the given files (copies) and checks nothing private is left. */
#include "../../src/mask.c"
#include <assert.h>
int main(int argc, char **argv) {
    kl_mask_t m; kl_mask_init(&m);
    char out[512];
    kl_mask_learn(&m, "[libSceSaveData] api_id: 90, userId=0x1a2b3c4d, dirName=x");
    kl_mask_line(&m, "user 1a2b3c4d / 439041101 / 0x1A2B3C4D / /user/home/1a2b3c4d/x / 11a2b3c4d", out, sizeof out);
    puts(out); fflush(stdout);
    assert(!strcmp(out, "user USER / USER / USER / /user/home/USER/x / 11a2b3c4d"));
    kl_mask_line(&m, "web (192.168.50.20): ok 127.0.0.1 1.2.3.4.5 v1.2.3 192.168.50.30:3232 a@b.com x.y@mail.example.org.", out, sizeof out);
    puts(out); fflush(stdout);
    assert(!strcmp(out, "web (IP-1): ok 127.0.0.1 1.2.3.4.5 v1.2.3 IP-2:3232 EMAIL EMAIL."));
    for (int i = 1; i < argc; i++) {   /* learn from every file first, then mask each */
        assert(kl_mask_learn_file(&m, argv[i]) == 0);
    }
    for (int i = 1; i < argc; i++) {
        assert(kl_mask_apply_file(&m, argv[i]) == 0);
    }
    printf("masktest: passed; %d user ID(s), %d IP(s) learned\n", m.nids, m.nips);
    return 0;
}
