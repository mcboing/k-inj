/* k-inj: a small launch-time library-kit loader for installed PS5 games.
 *
 * Copyright (C) 2026 mcboing
 *
 * Launch logic ported from Kraken Mount (GPL-3.0-or-later), itself a port of
 * ShadowMountPlus (sm_fakelib.c, sm_game_lifecycle.c). C skeleton after
 * BackPork (GPL-3.0). See NOTICE.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version. See LICENSE.
 */
#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/mount.h>

#define KL_NAME        "k-inj"
#define KL_PROC_NAME   "k-inj.elf"
#ifndef KL_VERSION
#define KL_VERSION     "1.1.0-beta"
#endif

/* Everything k-inj owns lives under ROOT. Overridable for the host test build. */
#ifndef KL_ROOT
#define KL_ROOT        "/data/k-inj"
#endif
#define KL_KITS        KL_ROOT "/kits"
#define KL_ENABLED     KL_ROOT "/enabled"
#define KL_NOWEB       KL_ROOT "/NOWEB"      /* present = no control page */
#define KL_MEASURE     KL_ROOT "/measure"    /* recorded runs */
#define KL_DISABLED    KL_ROOT "/disabled"   /* disabled/<TID>/<file>: that kit file is left out */
#define KL_PARTS       KL_ROOT "/parts"      /* bundled emulators, written at start (parts.c) */
#define KL_UPLOAD_TMP  KL_ROOT "/upload.tmp"
#define KL_UPLOAD_MAX  (64LL * 1024 * 1024)
#define KL_ACTIVE      KL_ROOT "/active"     /* active/<TID>: hard links of the kit's switched-on files */
#define KL_MEASURE_ON  KL_ROOT "/MEASURE"    /* present = record game launches */
#define KL_LOADED      KL_ROOT "/loaded"     /* loaded/<TID>.json: what the game loaded on its last run */
#define KL_SYSLIB      KL_ROOT "/syslib"     /* syslib/<file>: the console copy's exported NIDs */
#define KL_BUILD       KL_ROOT "/build"      /* build/<TID>: build the kit at the next launch */
#define KL_REPORTS     KL_ROOT "/reports"    /* error reports (report.c) */
#define KL_LOG         KL_ROOT "/k-inj.log"
#define KL_LOG_OLD     KL_ROOT "/k-inj.log.1"
#define KL_LOG_MAX     (1024 * 1024)
#define KL_RUNS_MAX    (50ULL * 1024 * 1024)   /* Measure runs altogether; the oldest go first */
#define KL_RUN_HOURS   2                       /* one run stops recording after this */

/* Read-only to k-inj. */
#ifndef KL_APPMETA
#define KL_APPMETA     "/user/appmeta"        /* param.json and icon0.png per title */
#endif

/* Console paths k-inj only reads. KL_PREFIX puts them under a fake tree in the host test build. */
#ifndef KL_PREFIX
#define KL_PREFIX      ""
#endif
#define KL_SYSTEM_APP  KL_PREFIX "/system_ex/app"      /* an installed game's files, mounted around a launch */
#define KL_SYSTEM_LIB  KL_PREFIX "/system/common/lib"  /* the console's own libraries */

/* Control page (web.c). */
#define KL_WEB_PORT    1773
#define SANDBOX_ROOT   "/mnt/sandbox"

/* Timings, from Kraken Mount. */
#define READY_WAIT_MS       3000ULL   /* fast path: wait for common/lib */
#define RETRY_MS            250ULL    /* busy unmount retry interval */
#define CLEANUP_TIMEOUT_MS  10000ULL  /* busy retries stop; then one MNT_FORCE */
#define EXIT_GRACE_MS       3000ULL   /* overlay outlives an exit this long */
#define PENDING_MAX         32
#define PENDING_TIMEOUT_MS  11000ULL
#define PENDING_POLL_MS     10ULL
#define IDLE_WAIT_MS        1000ULL   /* idle wake-up */

/* PS5 kinfo_proc offsets (as used by Kraken Mount and ShadowMountPlus). */
#define KINFO_PID_OFFSET    72
#define KINFO_TDNAME_OFFSET 447

#define TID_LEN 9   /* e.g. PPSA01494 */

/* ---- log.c ---- */
void     kl_log_init(void);
void     kl_log_clear(void);   /* empties the log and its rotated copy */
void     kl_log(const char *tid, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void     kl_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t kl_now_ms(void);   /* monotonic */

/* ---- web.c (also for notifications) ---- */
void kl_game_label(const char *tid, char *out, size_t len);   /* the game's name, else its title ID */

/* ---- guard.c ---- */
bool kl_guard(char *why, size_t len);   /* true: something k-inj must not run beside; why says what */
int  kl_mounted_kits(char *list, size_t len);   /* our kits mounted now; -1: mount table unreadable */
int  kl_release_drives(char *list, size_t len); /* stop: our drive views out of game sandboxes */

/* ---- util.c ---- */
typedef struct {
    char   on[MNAMELEN];
    char   from[MNAMELEN];
    char   fstype[MFSNAMELEN];
    fsid_t fsid;
    bool   rdonly;
} kl_mount_t;

bool  kl_is_tid(const char *s);
bool  kl_sandbox_tid(const char *name, char tid[TID_LEN + 1]);
bool  kl_exists(const char *path);
bool  kl_is_dir(const char *path);
bool  kl_is_file(const char *path);
bool  kl_dir_has_files(const char *path);
int   kl_mkdirs(const char *path, int mode);
int   kl_rmtree(const char *path);
int   kl_top_mount(const char *path, kl_mount_t *out);
int   kl_all_mounts(kl_mount_t **out);   /* caller frees; count or -1 */
bool  kl_same_fsid(const fsid_t *a, const fsid_t *b);
bool  kl_is_our_overlay(const kl_mount_t *m, const char *src);
int   kl_nmount_unionfs(const char *from, const char *on);
int   kl_nmount_nullfs(const char *from, const char *on, int flags);
int   kl_unmount_fsid(const fsid_t *fsid, int flags);
pid_t kl_find_pid(const char *tdname, pid_t not_this);
/* The first process (not not_this) f accepts; f fills why. */
typedef bool (*kl_proc_match)(pid_t pid, const char *tdname, char *why, size_t len);
pid_t kl_find_pid_matching(kl_proc_match f, pid_t not_this, char *why, size_t len);
bool  kl_title_of(pid_t pid, char tid[TID_LEN + 1]);
#define KL_PID_UNKNOWN (-2)   /* the process list couldn't be read: not the same as "not running" */
pid_t kl_find_title_pid(const char *tid);   /* > 0 found, -1 not running, KL_PID_UNKNOWN */
bool  kl_alive(pid_t pid);
bool  kl_find_lib(const char *sandbox, char *out, size_t len);
int   kl_resolve_sandbox(const char *tid, char *out, size_t len);
bool  kl_installed(const char *tid);
bool  kl_content_version(const char *tid, char *out, size_t len);
bool  kl_json_string(const char *json, const char *key, char *out, size_t len);

/* ---- kits.c ---- */
void kl_kit_fakelib(const char *tid, char *out, size_t len);
bool kl_kit_ready(const char *tid);     /* kit fakelib exists and is non-empty */
bool kl_enabled(const char *tid);       /* enabled/<TID> flag present */
bool kl_managed(const char *tid);       /* kit ready && enabled && a file switched on: the overlay */
bool kl_kit_exists(const char *tid);    /* kits/<TID> exists, even with an empty fakelib */
bool kl_switched_on(const char *tid);   /* enabled && a kit exists: the drive views */
bool kl_file_off(const char *tid, const char *name);
int  kl_set_file(const char *tid, const char *name, bool on);
int  kl_files_off(const char *tid, char *list, size_t len);   /* count, names comma-separated */
int  kl_kit_source(const char *tid, char *out, size_t len);   /* what to mount: kit or active dir */
bool kl_is_kit_overlay(const kl_mount_t *m, const char *tid); /* either form of this title's kit */
int  kl_kit_put_file(const char *tid, const char *name, const char *tmp, char *msg, size_t len); /* msg = sha */
int  kl_kit_remove_file(const char *tid, const char *name, char *msg, size_t len);
int  kl_kit_restore_file(const char *tid, const char *name, char *msg, size_t len);
bool kl_kit_has_original(const char *tid, const char *name);
bool kl_kit_changed(const char *tid);                         /* changes.log present */
int  kl_count_kits(int *enabled);
bool kl_kit_locked(const char *tid);
bool kl_kits_hold(int ms);   /* stop: take the kit lock for good, waiting at most ms for a kit operation */
int  kl_kit_set_locked(const char *tid, bool locked);   /* 0 ok; -1 errno set */
int  kl_set_enabled(const char *tid, bool on);
int  kl_make_empty_kit(const char *tid, char *msg, size_t len); /* new unlocked kit, empty fakelib; 0 ok */

/* ---- sha256.c ---- */
int  kl_sha256_file(const char *path, char hex[65]);

/* ---- kits.c, for backup.c ---- */
void kl_kits_lock(void);
void kl_kits_unlock(void);
void kl_kits_reading(bool on);   /* the lock holder only reads kits from here on (true), or now changes them (false) */
void kl_kit_apply_modes(const char *tid);
bool kl_kit_in_use(const char *tid);

/* ---- backup.c ---- */
typedef struct kl_zent kl_zent_t;
/* A backup of one kit (tid) or of everything (tid NULL). name(tid) gives a title's name for the manifest. */
int  kl_backup_build(const char *tid, const char *(*name)(const char *), kl_zent_t **out, int *n, uint64_t *size);
int  kl_backup_stream(kl_zent_t *e, int n, bool (*put)(void *ctx, const void *p, size_t len), void *ctx);
void kl_backup_free(kl_zent_t *e, int n);
/* A zip of every file under dir (depth folder levels), plus one inline file when extra_name is set. */
int  kl_zip_tree(const char *dir, int depth, const char *extra_name, const char *extra_data,
                 kl_zent_t **out, int *count, uint64_t *size);
int  kl_restore_zip(const char *zip, char *msg, size_t len);

/* ---- parts.c ---- */
typedef struct {
    const char          *id;      /* ampr, playgo, dlc */
    const char          *label;   /* e.g. "ampr-emu-ng v0.5.1" */
    const char          *file;    /* name in fakelib */
    const unsigned char *data, *end;
    const char          *family;  /* NULL: the library's main build of file; else a second build of
                                   * the same file kept apart, recognised by this name inside it
                                   * (e.g. "LocusPocus" for a libScePlayGo.sprx) */
} kl_part_t;
extern const kl_part_t kl_parts[];
extern const int       kl_nparts;
void kl_parts_sync(void);
bool kl_part_path(const kl_part_t *p, char *out, size_t len);
int  kl_write_blob(const char *path, const unsigned char *data, size_t n);
int  kl_kit_add_part(const char *tid, const char *id, char *msg, size_t len);   /* files added, -1 error */
const kl_part_t *kl_part_by_file(const char *file);
bool kl_build_label(const char *sha, char *out, size_t len);    /* label of a build seen in the library */
bool kl_build_known(const char *sha, const char *file);         /* ever in the library as that file */
bool kl_build_label_in(const char *path, char *out, size_t len);/* version embedded in the file */
int  kl_part_upload(const kl_part_t *p, const char *tmp, const char *label, char *msg, size_t len);
int  kl_part_reset(const kl_part_t *p, char *msg, size_t len);
void kl_part_store(const kl_part_t *p, char *out, size_t len);   /* where the library keeps it */
const kl_part_t *kl_part_find(const char *id, const char *file);  /* id may be "" (main build of file) */
const kl_part_t *kl_part_of_build(const char *file, const char *path); /* the part a kit file's build belongs to */
bool kl_part_is_bundled(const kl_part_t *p, const char *sha);   /* the library file is this k-inj's own */
int  kl_build_set(const char *sha, const char *file, const char *label, const char *note); /* name/note a build */
bool kl_build_note(const char *sha, char *out, size_t len);

/* ---- ident.c ---- */
typedef struct {
    bool ok;
    char module[48], mver[12];   /* the module's own name and version, e.g. libScePlayGo 1.1 */
    char sdk[12];                /* SDK it was built against, e.g. 8.05 */
    char build[96];              /* project / configuration from the linker's build path */
    char embedded[48];           /* version text inside the file, e.g. ampr-emu-ng 0.5.1 */
    char exports[256];           /* libraries it exports */
} kl_ident_t;
void kl_ident_file(const char *path, kl_ident_t *id);

/* ---- dyn.c: imports and exports read from a module file ---- */
typedef struct { uint16_t mod, lib; char nid[12]; } kl_imp_t;
typedef struct {
    char      why[72];          /* "" when read; else why not (encrypted, other format, ...) */
    char      module[48];       /* the module's own name */
    int       nmods, nlibs;     /* names by id */
    char    (*mods)[48];
    char    (*libs)[48];
    int       nimp;             /* imported functions: NID, library id, module id */
    kl_imp_t *imp;
    int       nexp;             /* exported NIDs, sorted, unique */
    char    (*exp)[12];
} kl_dyn_t;
int         kl_dyn_read(const char *path, kl_dyn_t *d);   /* 0 ok; -1 and d->why */
void        kl_dyn_free(kl_dyn_t *d);
bool        kl_dyn_exports(const kl_dyn_t *d, const char *nid);
const char *kl_dyn_modname(const kl_dyn_t *d, int id);

/* ---- procmods.c (console) / procmods_stub.c (host): loaded modules of a running process ---- */
typedef struct { char path[200]; unsigned handle; } kl_pmod_t;
int kl_proc_modules(pid_t pid, kl_pmod_t *out, int max);                      /* count, -1 */
int kl_proc_exports(pid_t pid, unsigned handle, char (**nids)[12], int *n);   /* sorted; caller frees */
int kl_all_pids(pid_t *out, int max);
int kl_sys_load(const char *path, unsigned *handle);   /* into k-inj, NOT started */
int kl_sys_unload(unsigned handle);

/* ---- needs.c: where a game's files are, why each kit file is needed ---- */
typedef struct {
    char backport[PATH_MAX];   /* backports/<TID>* folder in a homebrew root, "" if none */
    char app[PATH_MAX];        /* the installed game's files (system mount or running sandbox), "" if not readable now */
    char libdir[PATH_MAX];     /* fakelib2 or fakelib to build a kit from, "" if none */
    char eboot[PATH_MAX];      /* eboot.bin to read imports from, "" if none */
    bool dlc_ini;              /* dlc_emu.ini present: the game uses the DLC emulator */
} kl_game_t;
void  kl_game_find(const char *tid, kl_game_t *g);
bool  kl_imports_module(const char *path, const char *module);   /* does this file import from module */
char *kl_needs_json(const char *tid);
void  kl_needs_save_game(const char *tid);              /* keep the game's imports while readable */                   /* malloc'd JSON report; NULL on no memory */
int   kl_syslib_cached(const char *file, char (**nids)[12], int *n, char *src, size_t srclen); /* no scan */
int   kl_syslib_get(const char *file, char (**nids)[12], int *n, char *src, size_t srclen); /* 0 known */
void  kl_syslib_put(const char *file, char (*nids)[12], int n, const char *src);
int   kl_syslib_read_now(const char *file, char *msg, size_t len);   /* load the console copy (not started) */

/* ---- loaded.c: what a running game loaded ---- */
void     kl_loaded_seen(pid_t pid, const char *tid);   /* a game process started */
uint64_t kl_loaded_poll(uint64_t now);                 /* ms until the next check is due */

/* ---- kits.c: kits built from the game itself ---- */
int  kl_kit_build(const char *tid, bool explicit_run, char *msg, size_t len);  /* 0 built, 1 queued, -1 */
int  kl_kit_delete(const char *tid, char *msg, size_t len);    /* 0 deleted, -1 refused (msg) */
int  kl_kit_missing(const char *tid, char *out, size_t len);   /* kit.json files not in the kit */
int  kl_kit_commit_staged(void);         /* swap in builds staged while the game ran: 0 none left, 1 one waits for its game to close, 2 kits busy (try again soon) */
bool kl_kit_staged(const char *tid);
int  kl_kit_cancel_build(const char *tid);  /* bit 1 queued flag removed, bit 2 staged kit removed */

/* ---- measure.c ---- */
typedef struct {
    bool     active, kit;
    pid_t    pid;
    char     id[48];
    char     tid[TID_LEN + 1];
    uint64_t t_ms;
    double   game_cpu_pct, sys_busy_pct, cpu_s, rss_mb;
    long     read_ops;
    int      threads, samples;
} kl_measure_live_t;
void kl_measure_start(void);
void kl_measure_live(kl_measure_live_t *out);
int  kl_measure_mark(const char *label);     /* -1 when nothing is recording */

/* ---- storage.c ---- */
uint64_t kl_du(const char *path);                 /* bytes under a file or tree */
void     kl_runs_usage(int *count, uint64_t *bytes);
int      kl_runs_prune(uint64_t max);             /* oldest runs out until max; returns how many went */
int      kl_runs_delete_all(void);                /* all but the one recording; -1 out of memory */
int      kl_storage_json(char *out, size_t len);

/* ---- web.c ---- */
void kl_web_start(void);                /* control page thread on KL_WEB_PORT */

/* ---- main.c ---- */
/* The one stop path (signal, the page's power button, a failed watcher). asked: someone chose to
 * stop k-inj, so the toast doesn't point at the log. Only the first caller runs it; it never returns. */
void kl_shut_down(const char *why, bool asked) __attribute__((noreturn));

/* ---- watcher.c ---- */
int  kl_watch(void);                    /* never returns unless kqueue fails */
int  kl_active_sessions(void);
bool kl_mounts_freeze(int ms);          /* stopping: no new mounts; waits at most ms for one under way */
bool kl_stopping(void);

/* ---- klogbuf.c: the kernel log, read from the kernel's own buffer (kern.msgbuf) ---- */
#define KL_KLOG_GAP "\x01gap"   /* passed as a line: lines were lost since the last one */
typedef void (*kl_klog_fn)(const char *line, uint64_t now_ms, void *ctx);
typedef struct {
    char   tail[512];   /* the last bytes of the previous snapshot */
    size_t ntail;
    bool   primed;
} kl_kbuf_t;
void   kl_klog_start(void);                          /* reader thread; reads only while subscribed */
int    kl_klog_subscribe(kl_klog_fn fn, void *ctx, bool fast);   /* slot or -1; fast = 4 reads a second */
void   kl_klog_unsubscribe(int slot);
int    kl_msgbuf_read(char *buf, size_t *len);        /* sysctl kern.msgbuf; the host build fakes it */
void   kl_kbuf_init(kl_kbuf_t *st);
size_t kl_kbuf_new_text(kl_kbuf_t *st, const char *snap, size_t len, bool take_backlog,
                        const char **out, bool *gap);
void   kl_kbuf_lines(const char *text, size_t n, char *carry, size_t *ncarry, size_t carry_cap,
                     void (*emit)(const char *line, void *arg), void *arg);

/* ---- runlog.c: one record per game run in k-inj.log (kit or no kit) ---- */
typedef enum { KL_RUN_NONE, KL_RUN_CRASHED, KL_RUN_CLOSED, KL_RUN_KILLED_HANG, KL_RUN_KILLED, KL_RUN_QUIT, KL_RUN_LOST } kl_run_end_t;
typedef struct {
    bool     active;
    char     tid[TID_LEN + 1];
    uint64_t t0;                 /* the launch request (kl_now_ms) */
    uint64_t on_screen_ms;       /* AppScreen, 0 = not yet */
    int      reads, writes, syncs;
    bool     crashed, hung, close_asked, forced;
    kl_run_end_t end;
    uint64_t first_read_ms;      /* the first save read (the title screen's save list) */
    uint64_t saved_ms;           /* first write or game sync AFTER_TITLE_MS past that, 0 = none */
    char     seen_dirs[256];     /* "|dir|" for each save folder already logged */
    char     pending_reads[256]; /* save folders read since the last flush */
    uint64_t pending_since, last_read;
} kl_run_t;
typedef void (*kl_run_sink)(const char *tid, const char *msg, void *ctx);
void kl_run_init(kl_run_t *r);
void kl_run_line(kl_run_t *r, const char *line, uint64_t now, kl_run_sink sink, void *ctx);
void kl_runlog_start(void);                 /* subscribes to the kernel log for good */
void kl_runlog_current(kl_run_t *out);

/* ---- mask.c: IPs, e-mail and user IDs out of report files ---- */
#define KL_MASK_IDS 8
#define KL_MASK_IPS 64
typedef struct {
    uint32_t ids[KL_MASK_IDS];
    int      nids;
    char     ips[KL_MASK_IPS][16];
    int      nips;
} kl_mask_t;
void kl_mask_init(kl_mask_t *m);
void kl_mask_learn(kl_mask_t *m, const char *line);
void kl_mask_line(kl_mask_t *m, const char *in, char *out, size_t cap);
int  kl_mask_learn_file(kl_mask_t *m, const char *path);
int  kl_mask_apply_file(kl_mask_t *m, const char *path);

/* ---- report.c: error reports, one whole armed run each ---- */
void  kl_report_start(void);
int   kl_report_arm(const char *tid, char *msg, size_t len);      /* 0 armed, -1 refused (msg) */
int   kl_report_cancel(const char *tid, char *msg, size_t len);
bool  kl_report_latest(const char *tid, char *dir, size_t len);  /* newest finished report folder */
char *kl_report_status_json(const char *tid);                     /* malloc'd */
char *kl_reports_json(void);                                       /* malloc'd: state + newest report per title */
