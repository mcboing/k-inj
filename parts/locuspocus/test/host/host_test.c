/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE. */
/* LocusPocus host tests (internal): run the scanner and the PlayGo answers on fake /app0 trees.
 * Build: make -C test/host   (plain, asan, ubsan). Linux only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* ---- the libkernel functions LocusPocus imports, mapped to POSIX ---- */
int sceKernelOpen(const char *p, int f, int m) { int r = open(p, f, m); return r < 0 ? (int)0x80020002 : r; }
int sceKernelClose(int fd) { return close(fd); }
int sceKernelGetdents(int fd, char *b, int n) { return (int)syscall(SYS_getdents64, fd, b, n); }
int sceKernelFstat(int fd, struct stat *sb) { return fstat(fd, sb); }
int sceKernelStat(const char *p, struct stat *sb) { return stat(p, sb) ? (int)0x80020002 : 0; }
ssize_t sceKernelPread(int fd, void *b, size_t n, off_t o) { return pread(fd, b, n, o); }
static char g_log[65536];
int sceKernelDebugOutText(int ch, const char *t) { (void)ch; strncat(g_log, t, sizeof g_log - strlen(g_log) - 1); fputs(t, stdout); return 0; }

/* ---- emulator entry points ---- */
typedef struct { const void *a; uint32_t s, r; } Init;
typedef struct { uint64_t done, total; } Prog;
int32_t lp_Initialize(const Init *); int32_t lp_Terminate(void);
int32_t lp_Open(int32_t *, const void *); int32_t lp_Close(int32_t);
int32_t lp_GetLocus(int32_t, const uint16_t *, uint32_t, int8_t *);
int32_t lp_GetChunkId(int32_t, uint16_t *, uint32_t, uint32_t *);
int32_t lp_GetProgress(int32_t, const uint16_t *, uint32_t, Prog *);
int32_t lp_GetToDoList(int32_t, void *, uint32_t, uint32_t *);
int32_t lp_GetEta(int32_t, const uint16_t *, uint32_t, int64_t *);
void lp_host_reset(void);
int32_t lp_MaskGetA(int32_t, uint32_t, uint64_t *); int32_t lp_MaskGetB(int32_t, uint32_t, uint64_t *);
int32_t lp_MaskSetA(int32_t, uint32_t, const uint64_t *); int32_t lp_MaskSetB(int32_t, uint32_t, const uint64_t *);
int32_t lp_MaskSetGet(int32_t, uint32_t, const uint64_t *, uint64_t *);
int32_t lp_DebugSnapshot(int32_t, const char *); int32_t lp_SetDefaultSpeed(int32_t, int32_t);

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static const char *ROOT;   /* = LP_APP0 from the build */
static void sh(const char *cmd) { if (system(cmd)) { printf("cmd failed: %s\n", cmd); exit(2); } }
static void mkfile(const char *rel, size_t size, const char *head) {
    char p[1024]; snprintf(p, sizeof p, "%s/%s", ROOT, rel);
    FILE *f = fopen(p, "wb"); if (!f) { perror(p); exit(2); }
    size_t w = 0;
    if (head) { fwrite(head, 1, strlen(head), f); w = strlen(head); }
    for (; w < size; w++) fputc(0x11, f);
    fclose(f);
}
static void good_chunk(const char *dir, int n) {            /* valid utoc + pak with footer + ucas */
    char rel[512];
    snprintf(rel, sizeof rel, "%s/pakchunk%d-ps5.utoc", dir, n); mkfile(rel, 64, "-==--==--==--==-");
    snprintf(rel, sizeof rel, "%s/pakchunk%d-ps5.ucas", dir, n); mkfile(rel, 4096, NULL);
    snprintf(rel, sizeof rel, "%s/pakchunk%d-ps5.pak", dir, n);
    char p[1024]; snprintf(p, sizeof p, "%s/%s", ROOT, rel);
    FILE *f = fopen(p, "wb"); for (int i = 0; i < 300; i++) fputc(0, f);
    unsigned char magic[4] = { 0xE1, 0x12, 0x6F, 0x5A }; fwrite(magic, 1, 4, f);
    for (int i = 0; i < 40; i++) fputc(0, f); fclose(f);
}
static void empty_chunk(const char *dir, int n) {
    char rel[512];
    const char *ext[] = { "pak", "utoc", "ucas" };
    for (int i = 0; i < 3; i++) { snprintf(rel, sizeof rel, "%s/pakchunk%d-ps5.%s", dir, n, ext[i]); mkfile(rel, 0, NULL); }
}
static void fresh(void) {
    char c[1200]; snprintf(c, sizeof c, "rm -rf '%s' && mkdir -p '%s/sce_sys'", ROOT, ROOT); sh(c);
    g_log[0] = 0; lp_host_reset();
}
static int32_t h;
static void start(void) { Init ip = { 0, 0, 0 }; CHECK(lp_Initialize(&ip) == 0); CHECK(lp_Open(&h, NULL) == 0); }
static int locus(int id, int8_t *out) { uint16_t c = (uint16_t)id; return lp_GetLocus(h, &c, 1, out); }

int main(void) {
    ROOT = LP_APP0;

    printf("== test 1: lowercase layout from a real dump (data 0,1,9,10,11; empty 2-8,12-18; lowercase folders)\n");
    fresh();
    { char c[1200]; snprintf(c, sizeof c, "mkdir -p '%s/mygame/content/paks'", ROOT); sh(c); }
    int data[] = { 0, 1, 9, 10, 11 };
    for (int i = 0; i < 5; i++) good_chunk("mygame/content/paks", data[i]);
    for (int n = 2; n <= 8; n++) empty_chunk("mygame/content/paks", n);
    for (int n = 12; n <= 18; n++) empty_chunk("mygame/content/paks", n);
    mkfile("mygame/content/paks/global.utoc", 64, "-==--==--==--==-");      /* not a pakchunk: ignored */
    start();
    int8_t l;
    for (int i = 0; i < 5; i++) { CHECK(locus(data[i], &l) == 0); CHECK(l == 3); }
    for (int n = 2; n <= 8; n++) { CHECK(locus(n, &l) == 0); CHECK(l == 0); }
    for (int n = 12; n <= 18; n++) { CHECK(locus(n, &l) == 0); CHECK(l == 0); }
    CHECK(locus(19, &l) == (int32_t)0x80B2000C);          /* ends Unreal's chunk enumeration */
    CHECK(locus(32, &l) == (int32_t)0x80B2000C);
    CHECK(locus(1000, &l) == (int32_t)0x80B2000C);
    CHECK(locus(65535, &l) == (int32_t)0x80B2000C);
    uint32_t cnt = 0; CHECK(lp_GetChunkId(h, NULL, 0, &cnt) == 0); CHECK(cnt == 19);
    uint32_t todo = 9; CHECK(lp_GetToDoList(h, NULL, 0, &todo) == 0); CHECK(todo == 0);
    uint16_t ids[] = { 0, 2 }; Prog p; CHECK(lp_GetProgress(h, ids, 2, &p) == 0); CHECK(p.done == p.total && p.total > 0);
    int64_t eta = 5; CHECK(lp_GetEta(h, ids, 2, &eta) == 0); CHECK(eta == 0);
    CHECK(strstr(g_log, "chunks with data (installed): 0-1,9-11; empty (not downloaded): 2-8,12-18") != NULL);

    printf("== test 2: damaged utoc and partly empty chunk -> not downloaded, with warnings\n");
    fresh();
    { char c[1200]; snprintf(c, sizeof c, "mkdir -p '%s/Game/Content/Paks'", ROOT); sh(c); }
    good_chunk("Game/Content/Paks", 0);
    good_chunk("Game/Content/Paks", 1);
    mkfile("Game/Content/Paks/pakchunk1-ps5.utoc", 64, "garbage-not-utoc");     /* cut short / wrong */
    good_chunk("Game/Content/Paks", 2);
    mkfile("Game/Content/Paks/pakchunk2optional-ps5.ucas", 0, NULL);          /* one empty file in a data chunk */
    start();
    CHECK(locus(0, &l) == 0 && l == 3);
    CHECK(locus(1, &l) == 0 && l == 0);
    CHECK(locus(2, &l) == 0 && l == 0);
    CHECK(strstr(g_log, "damaged or partly empty (not downloaded): 1-2") != NULL);
    CHECK(strstr(g_log, "warning: chunk 2: 1 empty and 0 damaged of 4 files") != NULL);

    printf("== test 3: chunk 0 empty is still reported installed (with a warning)\n");
    fresh();
    { char c[1200]; snprintf(c, sizeof c, "mkdir -p '%s/X/Content/Paks'", ROOT); sh(c); }
    empty_chunk("X/Content/Paks", 0);
    good_chunk("X/Content/Paks", 1);
    start();
    CHECK(locus(0, &l) == 0 && l == 3);
    CHECK(strstr(g_log, "warning: chunk 0 is empty") != NULL);

    printf("== test 4: no paks folder at all -> only chunk 0 known\n");
    fresh();
    start();
    CHECK(locus(0, &l) == 0 && l == 3);
    CHECK(locus(1, &l) == (int32_t)0x80B2000C);
    CHECK(strstr(g_log, "no Content/Paks folder") != NULL);

    printf("== test 5: API misuse\n");
    fresh();
    CHECK(lp_Open(&h, NULL) == (int32_t)0x80B20005);                     /* before Initialize */
    start();
    Init ip = { 0, 0, 0 };
    CHECK(lp_Initialize(&ip) == (int32_t)0x80B20006);
    CHECK(lp_GetLocus(h, NULL, 1, &l) == (int32_t)0x80B2000A);
    uint16_t z = 0; CHECK(lp_GetLocus(h, &z, 0, &l) == (int32_t)0x80B2000B);
    CHECK(lp_GetLocus(7, &z, 1, &l) == (int32_t)0x80B20009);
    CHECK(lp_Close(h) == 0);
    CHECK(lp_GetLocus(h, &z, 1, &l) == (int32_t)0x80B20009);
    CHECK(lp_Terminate() == 0);

    printf("== test 6: PS5-era functions (names unknown): checks and answers\n");
    fresh();
    { char c[1200]; snprintf(c, sizeof c, "mkdir -p '%s/G/Content/Paks'", ROOT); sh(c); }
    good_chunk("G/Content/Paks", 0);
    start();
    uint64_t m = 0, in = 0x5, outm = 0;
    CHECK(lp_MaskGetA(h, 0, &m) == 0 && m == ~0ULL);
    CHECK(lp_MaskGetB(h, 2, &m) == 0 && m == ~0ULL);
    CHECK(lp_MaskGetA(h, 3, &m) == (int32_t)0x80B20024);
    CHECK(lp_MaskGetA(h, 0, NULL) == (int32_t)0x80B2000A);
    CHECK(lp_MaskGetA(9, 0, &m) == (int32_t)0x80B20009);
    CHECK(lp_MaskSetA(h, 1, &in) == 0 && lp_MaskSetB(h, 0, &in) == 0);
    CHECK(lp_MaskSetGet(h, 0, &in, &outm) == 0 && outm == 5);
    CHECK(lp_MaskSetGet(h, 0, &in, NULL) == (int32_t)0x80B2000A);
    CHECK(lp_DebugSnapshot(h, "/x") == 0);
    CHECK(lp_SetDefaultSpeed(0, 1) == 0 && lp_SetDefaultSpeed(1, 1) == (int32_t)0x80B20004 && lp_SetDefaultSpeed(0, 3) == (int32_t)0x80B2000D);

    printf(g_fail ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", g_fail);
    return g_fail != 0;
}
