/* Host stand-in for measure.c: a fake live run while TEST_ROOT/live exists. */
#include <stdio.h>
#include <string.h>
#include "kl.h"

void kl_measure_start(void) {}

void kl_measure_live(kl_measure_live_t *o) {
    memset(o, 0, sizeof(*o));
    if (!kl_exists(TEST_ROOT "/live")) return;
    o->active = true;
    o->kit = true;
    snprintf(o->id, sizeof(o->id), "PPSA01474-20261127-235900");
    snprintf(o->tid, sizeof(o->tid), "PPSA01474");
    o->t_ms = 42500; o->game_cpu_pct = 312.4; o->sys_busy_pct = 41.0; o->cpu_s = 96.2;
    o->read_ops = 18240; o->rss_mb = 11840; o->threads = 118; o->samples = 85;
}

int kl_measure_mark(const char *label) {
    if (!kl_exists(TEST_ROOT "/live")) return -1;
    kl_log("PPSA01474", "measure: mark \"%s\"", label);
    return 0;
}
