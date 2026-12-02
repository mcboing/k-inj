/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE. */
/* LocusPocus: PlayGo emulator for Unreal Engine dumps.
 *
 * Problem it solves: a dump of a retail install keeps 0-byte placeholders for PlayGo chunks the
 * console never downloaded (often language chunks), and the fake package's PlayGo data defines
 * only chunk 0. The console then answers "bad chunk ID" for every other chunk, Unreal treats
 * that as "not managed by PlayGo", mounts every pakchunk on disk, and dies reading an empty one.
 *
 * What it does: at scePlayGoOpen it looks at the game's own pak files and answers from them:
 *   chunk files with data           -> success, locus LOCAL_FAST (installed)
 *   chunk files present but empty   -> success, locus NOT_DOWNLOADED (Unreal skips them)
 *   no files with that chunk number -> SCE_PLAYGO_ERROR_BAD_CHUNK_ID (ends Unreal's chunk list)
 *   chunk 0                         -> always installed
 * Everything else (to-do list, progress, ETA, speed, language mask) describes a finished
 * install, so nothing waits for chunks that will never arrive.
 *
 * Proven on one title with in-memory patches that gave exactly these answers (2026-11-30).
 * Freestanding: imports only a few libkernel functions (see sce.h).
 */
#include "sce.h"

#define LP_VERSION "0.1.0"
#ifndef LP_APP0
#define LP_APP0 "/app0"
#endif

/* PlayGo error codes (same values as the console returns) */
#define E_NOT_INITIALIZED     0x80B20005
#define E_ALREADY_INITIALIZED 0x80B20006
#define E_BAD_HANDLE          0x80B20009
#define E_BAD_POINTER         0x80B2000A
#define E_BAD_SIZE            0x80B2000B
#define E_BAD_CHUNK_ID        0x80B2000C
#define E_BAD_SPEED           0x80B2000D
#define E_INVALID_ARGUMENT    0x80B20004
#define E_BAD_MASK            0x80B20021   /* bits outside the supported set (seen in a Sony-built stub) */
#define E_BAD_KIND            0x80B20024   /* "kind" argument above 2 (same) */

#define LOCUS_NOT_DOWNLOADED 0
#define LOCUS_LOCAL_FAST     3

enum { ST_UNKNOWN = 0, ST_DATA, ST_EMPTY, ST_DAMAGED };

#define MAX_CHUNKS 1024
#define HANDLE     1

typedef struct { const void *bufAddr; uint32_t bufSize; uint32_t reserved; } PlayGoInitParams;
typedef struct { uint16_t chunkId; int8_t locus; int8_t reserved; } PlayGoToDo;
typedef struct { uint64_t progressSize; uint64_t totalSize; } PlayGoProgress;

static volatile int g_init;
static volatile int g_open;
static volatile int g_scan_state;          /* 0 not done, 1 running, 2 done */
static int g_speed = 2;                     /* FULL */
static uint64_t g_lang_mask = ~0ULL;
static uint8_t g_state[MAX_CHUNKS];
static uint64_t g_size[MAX_CHUNKS];
static int g_max_known = -1;
static char g_paks_dir[256];

/* ---------- tiny freestanding helpers ---------- */

#ifndef LP_HOST
__attribute__((visibility("hidden"))) void *memset(void *d, int c, size_t n) {
    unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}
__attribute__((visibility("hidden"))) void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *a = d;
    const unsigned char *b = s;
    while (n--) *a++ = *b++;
    return d;
}
#endif
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static int ieq(const char *a, const char *b) {
    while (*a && *b) { if (lower(*a) != lower(*b)) return 0; a++; b++; }
    return *a == *b;
}
static int iprefix(const char *s, const char *p) {
    while (*p) { if (lower(*s) != lower(*p)) return 0; s++; p++; }
    return 1;
}

/* buffer writer for log lines */
typedef struct { char *b; size_t n, cap; } W;
static void wc(W *w, char c) { if (w->n + 1 < w->cap) w->b[w->n++] = c; }
static void ws(W *w, const char *s) { while (*s) wc(w, *s++); }
static void wu(W *w, uint64_t v) {
    char t[24]; int i = 0;
    do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (i) wc(w, t[--i]);
}
static void wx(W *w, uint64_t v) {
    char t[20]; int i = 0;
    do { int d = (int)(v & 15); t[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; } while (v);
    ws(w, "0x");
    while (i) wc(w, t[--i]);
}
static void wend(W *w) { wc(w, '\n'); w->b[w->n < w->cap ? w->n : w->cap - 1] = 0; }
static void out(W *w) { wend(w); sceKernelDebugOutText(0, w->b); }
#define LOGW(name) char name##_buf[512]; W name = { name##_buf, 0, sizeof name##_buf }; ws(&name, "[LocusPocus] ")

/* "2-8,12-18" style list of chunks in a given state */
static void wlist(W *w, int state) {
    int first = 1;
    for (int i = 0; i <= g_max_known; i++) {
        if (g_state[i] != state) continue;
        int j = i;
        while (j + 1 <= g_max_known && g_state[j + 1] == state) j++;
        if (!first) wc(w, ',');
        first = 0;
        wu(w, (uint64_t)i);
        if (j > i) { wc(w, '-'); wu(w, (uint64_t)j); }
        i = j;
    }
    if (first) ws(w, "none");
}

/* ---------- looking at the game's pak files ---------- */

static int join(char *dst, size_t cap, const char *a, const char *b) {
    size_t la = slen(a), lb = slen(b);
    if (la + 1 + lb + 1 > cap) return -1;
    memcpy(dst, a, la);
    dst[la] = '/';
    memcpy(dst + la + 1, b, lb + 1);
    return 0;
}

/* a non-empty file that does not look like what its extension says = damaged (e.g. cut short) */
static int file_valid(const char *path, const char *ext, uint64_t size) {
    int fd = sceKernelOpen(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    int ok = 1;
    if (ieq(ext, "utoc")) {                           /* IoStore table of contents magic */
        static const char magic[16] = "-==--==--==--==-";
        char b[16];
        ok = sceKernelPread(fd, b, 16, 0) == 16;
        for (int i = 0; ok && i < 16; i++) ok = b[i] == magic[i];
    } else if (ieq(ext, "pak")) {                     /* pak footer magic 0x5A6F12E1 near the end */
        unsigned char b[256];
        uint64_t n = size < sizeof b ? size : sizeof b;
        ok = 0;
        if (sceKernelPread(fd, b, n, (off_t)(size - n)) == (ssize_t)n) {
            for (uint64_t i = 0; i + 4 <= n; i++) {
                if (b[i] == 0xE1 && b[i + 1] == 0x12 && b[i + 2] == 0x6F && b[i + 3] == 0x5A) { ok = 1; break; }
            }
        }
    }                                                 /* .ucas: no header to check */
    sceKernelClose(fd);
    return ok;
}

/* per-chunk tallies while scanning */
static uint16_t t_files[MAX_CHUNKS], t_zero[MAX_CHUNKS], t_bad[MAX_CHUNKS];

static void scan_paks_dir(const char *dir) {
    int fd = sceKernelOpen(dir, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return;
    static char buf[16384];
    int n;
    while ((n = sceKernelGetdents(fd, buf, sizeof buf)) > 0) {
        for (int off = 0; off < n;) {
            struct dirent *de = (struct dirent *)(buf + off);
            if (de->d_reclen == 0) break;
            off += de->d_reclen;
            const char *name = de->d_name;
            if (!iprefix(name, "pakchunk")) continue;
            const char *p = name + 8;
            if (*p < '0' || *p > '9') continue;
            int id = 0;
            while (*p >= '0' && *p <= '9') { id = id * 10 + (*p - '0'); if (id >= MAX_CHUNKS) break; p++; }
            if (id >= MAX_CHUNKS) continue;
            const char *dot = 0;
            for (const char *q = name; *q; q++) if (*q == '.') dot = q;
            if (!dot) continue;
            const char *ext = dot + 1;
            if (!ieq(ext, "pak") && !ieq(ext, "utoc") && !ieq(ext, "ucas")) continue;
            char path[512];
            struct stat sb;
            if (join(path, sizeof path, dir, name) || sceKernelStat(path, &sb)) continue;
            uint64_t size = (uint64_t)sb.st_size;
            t_files[id]++;
            g_size[id] += size;
            if (size == 0) t_zero[id]++;
            else if (!file_valid(path, ext, size)) t_bad[id]++;
            if (id > g_max_known) g_max_known = id;
        }
    }
    sceKernelClose(fd);
}

/* Unreal keeps paks in /app0/<Project>/Content/Paks (case varies between dumps) */
static void find_and_scan(void) {
    int fd = sceKernelOpen(LP_APP0, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return;
    static char buf[8192];
    int n;
    while ((n = sceKernelGetdents(fd, buf, sizeof buf)) > 0) {
        for (int off = 0; off < n;) {
            struct dirent *de = (struct dirent *)(buf + off);
            if (de->d_reclen == 0) break;
            off += de->d_reclen;
            if (de->d_type != DT_DIR || de->d_name[0] == '.') continue;
            if (ieq(de->d_name, "sce_sys") || ieq(de->d_name, "sce_module")) continue;
            static const char *subs[] = { "content/paks", "Content/Paks", "Content/paks", "content/Paks" };
            for (int i = 0; i < 4; i++) {
                char base[256], dir[256];
                struct stat sb;
                if (join(base, sizeof base, LP_APP0, de->d_name) || join(dir, sizeof dir, base, subs[i])) continue;
                if (sceKernelStat(dir, &sb) == 0 && S_ISDIR(sb.st_mode)) {
                    if (!g_paks_dir[0]) memcpy(g_paks_dir, dir, slen(dir) + 1);
                    scan_paks_dir(dir);
                    break;                     /* one spelling per project folder */
                }
            }
        }
    }
    sceKernelClose(fd);
}

static void scan_once(void) {
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_scan_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_scan_state, __ATOMIC_ACQUIRE) != 2) { }
        return;
    }
    find_and_scan();
    for (int i = 0; i <= g_max_known; i++) {
        if (!t_files[i]) g_state[i] = ST_UNKNOWN;
        else if (t_zero[i] == t_files[i]) g_state[i] = ST_EMPTY;
        else if (t_zero[i] || t_bad[i]) g_state[i] = ST_DAMAGED;
        else g_state[i] = ST_DATA;
    }
    if (g_max_known < 0) g_max_known = 0;
    if (g_state[0] != ST_DATA) {
        LOGW(w);
        ws(&w, "warning: chunk 0 is ");
        ws(&w, g_state[0] == ST_UNKNOWN ? "not on disk" : g_state[0] == ST_EMPTY ? "empty" : "damaged");
        ws(&w, "; reporting it installed anyway (the game cannot run without it)");
        out(&w);
        g_state[0] = ST_DATA;
    }
    {
        LOGW(w);
        ws(&w, "paks: ");
        ws(&w, g_paks_dir[0] ? g_paks_dir : "(no Content/Paks folder found under /app0)");
        out(&w);
    }
    {
        LOGW(w);
        ws(&w, "chunks with data (installed): ");
        wlist(&w, ST_DATA);
        ws(&w, "; empty (not downloaded): ");
        wlist(&w, ST_EMPTY);
        ws(&w, "; damaged or partly empty (not downloaded): ");
        wlist(&w, ST_DAMAGED);
        out(&w);
    }
    for (int i = 0; i <= g_max_known; i++) {
        if (g_state[i] != ST_DAMAGED) continue;
        LOGW(w);
        ws(&w, "warning: chunk ");
        wu(&w, (uint64_t)i);
        ws(&w, ": ");
        wu(&w, t_zero[i]);
        ws(&w, " empty and ");
        wu(&w, t_bad[i]);
        ws(&w, " damaged of ");
        wu(&w, t_files[i]);
        ws(&w, " files; its content will be missing in game");
        out(&w);
    }
    __atomic_store_n(&g_scan_state, 2, __ATOMIC_RELEASE);
}

/* ---------- answers ---------- */

static int known(uint32_t id) { return id < MAX_CHUNKS && (int)id <= g_max_known && g_state[id] != ST_UNKNOWN; }
static int8_t locus_of(uint32_t id) { return g_state[id] == ST_DATA ? LOCUS_LOCAL_FAST : LOCUS_NOT_DOWNLOADED; }

static int check_open(int32_t handle) {
    if (!g_init) return (int)E_NOT_INITIALIZED;
    if (!g_open || handle != HANDLE) return (int)E_BAD_HANDLE;
    return 0;
}

/* log the first few calls of each function, then stay quiet */
static int g_calls[32];
static void trace(int slot, const char *what, int32_t ret, int detail_on, uint64_t detail) {
    if (g_calls[slot]++ >= 4) return;
    LOGW(w);
    ws(&w, what);
    if (detail_on) { ws(&w, " "); wu(&w, detail); }
    ws(&w, " -> ");
    wx(&w, (uint32_t)ret);
    if (g_calls[slot] == 4) ws(&w, " (further calls not logged)");
    out(&w);
}

int32_t lp_Initialize(const PlayGoInitParams *p) LP_EXPORT("ts6GlZOKRrE");
int32_t lp_Initialize(const PlayGoInitParams *p) {
    int32_t r;
    if (!p) r = (int32_t)E_BAD_POINTER;
    else if (g_init) r = (int32_t)E_ALREADY_INITIALIZED;
    else {
        g_init = 1;
        r = 0;
        LOGW(w);
        ws(&w, "LocusPocus " LP_VERSION " (PlayGo emulator for Unreal dumps) initialized");
        out(&w);
    }
    trace(0, "Initialize", r, 0, 0);
    return r;
}

int32_t lp_Terminate(void) LP_EXPORT("MPe0EeBGM-E");
int32_t lp_Terminate(void) {
    int32_t r = g_init ? 0 : (int32_t)E_NOT_INITIALIZED;
    g_init = 0;
    g_open = 0;
    trace(1, "Terminate", r, 0, 0);
    return r;
}

int32_t lp_Open(int32_t *out_handle, const void *param) LP_EXPORT("M1Gma1ocrGE");
int32_t lp_Open(int32_t *out_handle, const void *param) {
    (void)param;
    int32_t r;
    if (!g_init) r = (int32_t)E_NOT_INITIALIZED;
    else if (!out_handle) r = (int32_t)E_BAD_POINTER;
    else {
        scan_once();
        g_open = 1;
        *out_handle = HANDLE;
        r = 0;
    }
    trace(2, "Open", r, 0, 0);
    return r;
}

int32_t lp_Close(int32_t handle) LP_EXPORT("Uco1I0dlDi8");
int32_t lp_Close(int32_t handle) {
    int32_t r = check_open(handle);
    if (!r) g_open = 0;
    trace(3, "Close", r, 0, 0);
    return r;
}

int32_t lp_GetLocus(int32_t handle, const uint16_t *ids, uint32_t n, int8_t *loci) LP_EXPORT("uWIYLFkkwqk");
int32_t lp_GetLocus(int32_t handle, const uint16_t *ids, uint32_t n, int8_t *loci) {
    int32_t r = check_open(handle);
    if (!r && (!ids || !loci)) r = (int32_t)E_BAD_POINTER;
    if (!r && n == 0) r = (int32_t)E_BAD_SIZE;
    for (uint32_t i = 0; !r && i < n; i++) {
        if (!known(ids[i])) r = (int32_t)E_BAD_CHUNK_ID;
        else loci[i] = locus_of(ids[i]);
    }
    /* one line per chunk asked about: this is the call that decides what Unreal mounts */
    if (g_calls[4]++ < 64) {
        LOGW(w);
        ws(&w, "GetLocus");
        for (uint32_t i = 0; ids && i < n && i < 8; i++) {
            ws(&w, " chunk ");
            wu(&w, ids[i]);
            ws(&w, known(ids[i]) ? (g_state[ids[i]] == ST_DATA ? "=installed" : "=not-downloaded") : "=unknown");
        }
        ws(&w, " -> ");
        wx(&w, (uint32_t)r);
        out(&w);
    }
    return r;
}

int32_t lp_GetChunkId(int32_t handle, uint16_t *list, uint32_t n, uint32_t *out_n) LP_EXPORT("73fF1MFU8hA");
int32_t lp_GetChunkId(int32_t handle, uint16_t *list, uint32_t n, uint32_t *out_n) {
    int32_t r = check_open(handle);
    if (!r && !out_n) r = (int32_t)E_BAD_POINTER;
    if (!r) {
        uint32_t k = 0, total = 0;
        for (int i = 0; i <= g_max_known; i++) {
            if (g_state[i] == ST_UNKNOWN) continue;
            if (list && k < n) list[k++] = (uint16_t)i;
            total++;
        }
        *out_n = list ? k : total;
    }
    trace(5, "GetChunkId", r, 0, 0);
    return r;
}

int32_t lp_GetEta(int32_t handle, const uint16_t *ids, uint32_t n, int64_t *eta) LP_EXPORT("v6EZ-YWRdMs");
int32_t lp_GetEta(int32_t handle, const uint16_t *ids, uint32_t n, int64_t *eta) {
    int32_t r = check_open(handle);
    if (!r && (!ids || !eta)) r = (int32_t)E_BAD_POINTER;
    if (!r && n == 0) r = (int32_t)E_BAD_SIZE;
    for (uint32_t i = 0; !r && i < n; i++) if (!known(ids[i])) r = (int32_t)E_BAD_CHUNK_ID;
    if (!r) *eta = 0;
    trace(6, "GetEta", r, 1, n);
    return r;
}

int32_t lp_GetProgress(int32_t handle, const uint16_t *ids, uint32_t n, PlayGoProgress *p) LP_EXPORT("-RJWNMK3fC8");
int32_t lp_GetProgress(int32_t handle, const uint16_t *ids, uint32_t n, PlayGoProgress *p) {
    int32_t r = check_open(handle);
    if (!r && (!ids || !p)) r = (int32_t)E_BAD_POINTER;
    if (!r && n == 0) r = (int32_t)E_BAD_SIZE;
    uint64_t total = 0;
    for (uint32_t i = 0; !r && i < n; i++) {
        if (!known(ids[i])) r = (int32_t)E_BAD_CHUNK_ID;
        else if (g_state[ids[i]] == ST_DATA) total += g_size[ids[i]];
    }
    if (!r) { p->progressSize = total; p->totalSize = total; }   /* finished: nothing left to fetch */
    trace(7, "GetProgress", r, 1, n);
    return r;
}

int32_t lp_GetToDoList(int32_t handle, PlayGoToDo *list, uint32_t n, uint32_t *out_n) LP_EXPORT("Nn7zKwnA5q0");
int32_t lp_GetToDoList(int32_t handle, PlayGoToDo *list, uint32_t n, uint32_t *out_n) {
    (void)list; (void)n;
    int32_t r = check_open(handle);
    if (!r && !out_n) r = (int32_t)E_BAD_POINTER;
    if (!r) *out_n = 0;                                         /* nothing pending */
    trace(8, "GetToDoList", r, 0, 0);
    return r;
}

int32_t lp_SetToDoList(int32_t handle, const PlayGoToDo *list, uint32_t n) LP_EXPORT("gUPGiOQ1tmQ");
int32_t lp_SetToDoList(int32_t handle, const PlayGoToDo *list, uint32_t n) {
    int32_t r = check_open(handle);
    if (!r && n && !list) r = (int32_t)E_BAD_POINTER;
    for (uint32_t i = 0; !r && i < n; i++) if (!known(list[i].chunkId)) r = (int32_t)E_BAD_CHUNK_ID;
    trace(9, "SetToDoList", r, 1, n);
    return r;
}

int32_t lp_Prefetch(int32_t handle, const uint16_t *ids, uint32_t n, int8_t min_locus) LP_EXPORT("-Q1-u1a7p0g");
int32_t lp_Prefetch(int32_t handle, const uint16_t *ids, uint32_t n, int8_t min_locus) {
    (void)min_locus;
    int32_t r = check_open(handle);
    if (!r && n && !ids) r = (int32_t)E_BAD_POINTER;
    for (uint32_t i = 0; !r && i < n; i++) if (!known(ids[i])) r = (int32_t)E_BAD_CHUNK_ID;
    trace(10, "Prefetch", r, 1, n);
    return r;
}

int32_t lp_GetInstallSpeed(int32_t handle, int32_t *speed) LP_EXPORT("rvBSfTimejE");
int32_t lp_GetInstallSpeed(int32_t handle, int32_t *speed) {
    int32_t r = check_open(handle);
    if (!r && !speed) r = (int32_t)E_BAD_POINTER;
    if (!r) *speed = g_speed;
    trace(11, "GetInstallSpeed", r, 0, 0);
    return r;
}

int32_t lp_SetInstallSpeed(int32_t handle, int32_t speed) LP_EXPORT("4AAcTU9R3XM");
int32_t lp_SetInstallSpeed(int32_t handle, int32_t speed) {
    int32_t r = check_open(handle);
    if (!r && (speed < 0 || speed > 2)) r = (int32_t)E_BAD_SPEED;
    if (!r) g_speed = speed;
    trace(12, "SetInstallSpeed", r, 1, (uint64_t)(uint32_t)speed);
    return r;
}

int32_t lp_GetLanguageMask(int32_t handle, uint64_t *mask) LP_EXPORT("3OMbYZBaa50");
int32_t lp_GetLanguageMask(int32_t handle, uint64_t *mask) {
    int32_t r = check_open(handle);
    if (!r && !mask) r = (int32_t)E_BAD_POINTER;
    if (!r) *mask = g_lang_mask;
    trace(13, "GetLanguageMask", r, 0, 0);
    return r;
}

int32_t lp_SetLanguageMask(int32_t handle, uint64_t mask) LP_EXPORT("LosLlHOpNqQ");
int32_t lp_SetLanguageMask(int32_t handle, uint64_t mask) {
    int32_t r = check_open(handle);
    if (!r) g_lang_mask = mask;
    trace(14, "SetLanguageMask", r, 0, 0);
    return r;
}

int32_t lp_GetInstallChunkId(int32_t handle, uint16_t *list, uint32_t n, uint32_t *out_n) LP_EXPORT("8-e7E989rCU");
int32_t lp_GetInstallChunkId(int32_t handle, uint16_t *list, uint32_t n, uint32_t *out_n) {
    (void)list; (void)n;
    int32_t r = check_open(handle);
    if (!r && !out_n) r = (int32_t)E_BAD_POINTER;
    if (!r) *out_n = 0;                                         /* nothing being installed */
    trace(15, "GetInstallChunkId", r, 0, 0);
    return r;
}

int32_t lp_RequestNextChunk(int32_t handle, uint16_t id) LP_EXPORT("RHXYK0iDICM");
int32_t lp_RequestNextChunk(int32_t handle, uint16_t id) {
    int32_t r = check_open(handle);
    if (!r && !known(id)) r = (int32_t)E_BAD_CHUNK_ID;
    trace(16, "RequestNextChunk", r, 1, id);
    return r;
}

/* ---------- PS5 additions, names not known yet ----------
 * Exported by the Sony-toolchain PlayGo stub with these checks (read from its code, 2026-11-30;
 * behaviour unverified on a game that calls them). Language-mask style functions take a "kind"
 * 0..2; we report everything available and accept any mask. */

static int32_t kind_check(int32_t handle, uint32_t kind, const void *ptr) {
    int32_t r = check_open(handle);
    if (!r && !ptr) r = (int32_t)E_BAD_POINTER;
    if (!r && kind > 2) r = (int32_t)E_BAD_KIND;
    return r;
}

int32_t lp_MaskGetA(int32_t handle, uint32_t kind, uint64_t *mask) LP_EXPORT("g4AZyxpSAlA");
int32_t lp_MaskGetA(int32_t handle, uint32_t kind, uint64_t *mask) {
    int32_t r = kind_check(handle, kind, mask);
    if (!r) *mask = kind == 0 ? g_lang_mask : ~0ULL;
    trace(17, "g4AZyxpSAlA (mask get)", r, 1, kind);
    return r;
}

int32_t lp_MaskGetB(int32_t handle, uint32_t kind, uint64_t *mask) LP_EXPORT("IfiN+-oeVWI");
int32_t lp_MaskGetB(int32_t handle, uint32_t kind, uint64_t *mask) {
    int32_t r = kind_check(handle, kind, mask);
    if (!r) *mask = kind == 0 ? g_lang_mask : ~0ULL;
    trace(18, "IfiN+-oeVWI (mask get)", r, 1, kind);
    return r;
}

int32_t lp_MaskSetA(int32_t handle, uint32_t kind, const uint64_t *mask) LP_EXPORT("HVAa744ecdw");
int32_t lp_MaskSetA(int32_t handle, uint32_t kind, const uint64_t *mask) {
    int32_t r = kind_check(handle, kind, mask);
    trace(19, "HVAa744ecdw (mask set)", r, 1, kind);
    return r;
}

int32_t lp_MaskSetB(int32_t handle, uint32_t kind, const uint64_t *mask) LP_EXPORT("qpX47CJNMj4");
int32_t lp_MaskSetB(int32_t handle, uint32_t kind, const uint64_t *mask) {
    int32_t r = kind_check(handle, kind, mask);
    trace(20, "qpX47CJNMj4 (mask set)", r, 1, kind);
    return r;
}

int32_t lp_MaskSetGet(int32_t handle, uint32_t kind, const uint64_t *in, uint64_t *out) LP_EXPORT("SLoxcijCsK0");
int32_t lp_MaskSetGet(int32_t handle, uint32_t kind, const uint64_t *in, uint64_t *out) {
    int32_t r = kind_check(handle, kind, in);
    if (!r && !out) r = (int32_t)E_BAD_POINTER;
    if (!r) *out = *in;
    trace(21, "SLoxcijCsK0 (mask set/get)", r, 1, kind);
    return r;
}

int32_t lp_DebugSnapshot(int32_t handle, const char *path) LP_EXPORT("D6HEAnaC9zQ");
int32_t lp_DebugSnapshot(int32_t handle, const char *path) {
    (void)path;                                  /* the stub writes a text snapshot; we only log */
    int32_t r = check_open(handle);
    trace(22, "D6HEAnaC9zQ (debug snapshot, not written)", r, 0, 0);
    return r;
}

int32_t lp_SetDefaultSpeed(int32_t zero, int32_t speed) LP_EXPORT("6CokMGjaC3o");
int32_t lp_SetDefaultSpeed(int32_t zero, int32_t speed) {
    int32_t r = 0;
    if (!g_init) r = (int32_t)E_NOT_INITIALIZED;
    else if (zero != 0) r = (int32_t)E_INVALID_ARGUMENT;
    else if (speed < 0 || speed > 2) r = (int32_t)E_BAD_SPEED;
    else g_speed = speed;
    trace(23, "6CokMGjaC3o (install speed)", r, 1, (uint64_t)(uint32_t)speed);
    return r;
}

#ifdef LP_HOST
/* host tests reach the scanner directly */
void lp_host_reset(void) {
    g_init = g_open = g_scan_state = 0;
    g_max_known = -1;
    g_paks_dir[0] = 0;
    memset(g_state, 0, sizeof g_state); memset(g_size, 0, sizeof g_size);
    memset(t_files, 0, sizeof t_files); memset(t_zero, 0, sizeof t_zero); memset(t_bad, 0, sizeof t_bad);
    memset(g_calls, 0, sizeof g_calls);
}
#endif

#ifndef LP_HOST
/* DT_INIT / DT_FINI, same contract as Sony-built libraries: the loader passes (args, argp, fn);
 * a library with no constructors and no module_start/module_stop just forwards to fn if given. */
typedef int (*lp_start_fn)(size_t, const void *);
int lp_init(size_t args, const void *argp, lp_start_fn fn);
int lp_fini(size_t args, const void *argp, lp_start_fn fn);
int lp_init(size_t args, const void *argp, lp_start_fn fn) { return fn ? fn(args, argp) : 0; }
int lp_fini(size_t args, const void *argp, lp_start_fn fn) { return fn ? fn(args, argp) : 0; }
#endif
