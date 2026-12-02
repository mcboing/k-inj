/* Unit test for klogbuf.c's pure parts: new text between snapshots of a ring buffer, and lines. */
#define KL_HOST_MSGBUF
#include "../../src/klogbuf.c"
#include <assert.h>
#include <stdarg.h>

void kl_log(const char *tid, const char *fmt, ...) { (void)tid; (void)fmt; }
uint64_t kl_now_ms(void) { return 0; }
int kl_msgbuf_read(char *buf, size_t *len) { (void)buf; *len = 0; return -1; }

static char ring[4096]; static size_t rlen;
#define RING_CAP 2048   /* the fake kernel buffer keeps only the last 2 KB */
static void klog(const char *s) {
    size_t n = strlen(s);
    memcpy(ring + rlen, s, n); rlen += n;
    if (rlen > RING_CAP) { memmove(ring, ring + rlen - RING_CAP, RING_CAP); rlen = RING_CAP; }
}
static char got[1 << 16]; static size_t ngot;
static void take(kl_kbuf_t *st, bool expect_gap) {
    const char *t; bool gap;
    size_t n = kl_kbuf_new_text(st, ring, rlen, false, &t, &gap);
    assert(gap == expect_gap);
    memcpy(got + ngot, t, n); ngot += n; got[ngot] = 0;
}
static char lines[64][256]; static int nlines;
static void emit(const char *l, void *a) { (void)a; snprintf(lines[nlines++], 256, "%s", l); }

int main(void) {
    kl_kbuf_t st; kl_kbuf_init(&st);
    klog("old line 1\nold line 2\n");
    take(&st, false);                       /* priming: nothing */
    assert(ngot == 0);
    klog("new A\nnew B\n");
    take(&st, false);
    assert(!strcmp(got, "new A\nnew B\n"));
    /* wrap the ring: 1.5 KB of chatter between two snapshots, still under the 2 KB ring */
    ngot = 0;
    char big[160];
    for (int i = 0; i < 10; i++) { snprintf(big, sizeof big, "FMEM line %03d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\n", i); klog(big); }
    take(&st, false);
    assert(ngot == 10 * strlen(big));
    assert(!strncmp(got, "FMEM line 000", 13));
    /* identical chatter repeated: the last occurrence of the old tail is the right one */
    ngot = 0;
    klog("same\n"); take(&st, false); assert(!strcmp(got, "same\n"));
    ngot = 0; klog("same\n"); take(&st, false); assert(!strcmp(got, "same\n"));
    /* more than the whole ring in one go: gap, and the whole snapshot */
    ngot = 0;
    for (int i = 0; i < 30; i++) { snprintf(big, sizeof big, "burst %03d yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy\n", i); klog(big); }
    take(&st, true);
    assert(ngot == RING_CAP);
    /* lines: an unfinished line waits for the rest */
    char carry[64]; size_t nc = 0;
    kl_kbuf_lines("one\ntw", 6, carry, &nc, sizeof carry, emit, NULL);
    assert(nlines == 1 && !strcmp(lines[0], "one"));
    kl_kbuf_lines("o\r\nthree\n", 9, carry, &nc, sizeof carry, emit, NULL);
    assert(nlines == 3 && !strcmp(lines[1], "two") && !strcmp(lines[2], "three"));
    /* an over-long line is cut, not overflowed */
    char longl[200]; memset(longl, 'z', 150); longl[150] = '\n';
    kl_kbuf_lines(longl, 151, carry, &nc, sizeof carry, emit, NULL);
    assert(nlines == 4 && strlen(lines[3]) == sizeof carry - 1);
    puts("kbuftest: all passed");
    return 0;
}
