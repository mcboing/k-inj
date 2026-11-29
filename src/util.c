/* k-inj: filesystem, mount-table and process helpers.
 * Mount and process logic after Kraken Mount src/launch.rs and BackPork main.c.
 * GPL-3.0-or-later, see LICENSE. */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/uio.h>

#include "kl.h"

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    char     title_id[14];
    char     unknown2[0x3c];
} app_info_t;

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

/* ---------- names ---------- */

bool kl_is_tid(const char *s) {
    if (!s || strlen(s) != TID_LEN) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (!isupper((unsigned char)s[i])) {
            return false;
        }
    }
    for (int i = 4; i < TID_LEN; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* "<TID>_<digits>" -> TID (Kraken sandbox_tid). */
bool kl_sandbox_tid(const char *name, char tid[TID_LEN + 1]) {
    const char *us = strrchr(name, '_');
    if (!us || us == name || us[1] == '\0') {
        return false;
    }
    for (const char *p = us + 1; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    size_t n = (size_t)(us - name);
    if (n != TID_LEN) {
        return false;
    }
    memcpy(tid, name, n);
    tid[n] = '\0';
    return kl_is_tid(tid);
}

/* ---------- files ---------- */

bool kl_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

bool kl_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool kl_is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool kl_dir_has_files(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        return false;
    }
    struct dirent *e;
    bool any = false;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        if (kl_is_file(p)) {
            any = true;
            break;
        }
    }
    closedir(d);
    return any;
}

int kl_mkdirs(const char *path, int mode) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t n = strlen(tmp);
    if (n && tmp[n - 1] == '/') {
        tmp[n - 1] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

/* Deletes a tree without following symlinks. Only ever called on paths under KL_KITS. */
int kl_rmtree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    chmod(path, 0777);
    DIR *d = opendir(path);
    if (!d) {
        return -1;
    }
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        if (kl_rmtree(p) != 0) {
            rc = -1;
        }
    }
    closedir(d);
    if (rmdir(path) != 0) {
        rc = -1;
    }
    return rc;
}

/* ---------- mounts ---------- */

static void fill(kl_mount_t *m, const struct statfs *fs) {
    memset(m, 0, sizeof(*m));
    snprintf(m->on, sizeof(m->on), "%s", fs->f_mntonname);
    snprintf(m->from, sizeof(m->from), "%s", fs->f_mntfromname);
    snprintf(m->fstype, sizeof(m->fstype), "%s", fs->f_fstypename);
    m->fsid = fs->f_fsid;
    m->rdonly = (fs->f_flags & MNT_RDONLY) != 0;
}

int kl_top_mount(const char *path, kl_mount_t *out) {
    struct statfs fs;
    if (statfs(path, &fs) != 0) {
        return -1;
    }
    fill(out, &fs);
    return 0;
}

int kl_all_mounts(kl_mount_t **out) {
    struct statfs *p = NULL;
    int n = getmntinfo(&p, MNT_NOWAIT);
    *out = NULL;
    if (n <= 0 || !p) {
        return -1;
    }
    kl_mount_t *v = calloc((size_t)n, sizeof(*v));
    if (!v) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        fill(&v[i], &p[i]);
    }
    *out = v;
    return n;
}

bool kl_same_fsid(const fsid_t *a, const fsid_t *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}

/* A unionfs whose source (minus "<above>:") is `src` (ShadowMountPlus sandbox_mount_matches). */
bool kl_is_our_overlay(const kl_mount_t *m, const char *src) {
    if (strcmp(m->fstype, "unionfs") != 0) {
        return false;
    }
    const char *from = m->from;
    if (!strncmp(from, "<above>:", 8)) {
        from += 8;
    }
    return strcmp(from, src) == 0;
}

#define IOV_STR(s) { (void *)(s), strlen(s) + 1 }
#define IOV_NONE   { NULL, 0 }

/* The overlay mount: Kraken Mount's options, flags 0. */
int kl_nmount_unionfs(const char *from, const char *on) {
    struct iovec iov[] = {
        IOV_STR("fstype"),   IOV_STR("unionfs"),
        IOV_STR("from"),     IOV_STR(from),
        IOV_STR("fspath"),   IOV_STR(on),
        IOV_STR("copymode"), IOV_STR("transparent"),
        IOV_STR("notime"),   IOV_NONE,
        IOV_STR("fnodup"),   IOV_NONE,
    };
    return nmount(iov, sizeof(iov) / sizeof(iov[0]), 0);
}

int kl_nmount_nullfs(const char *from, const char *on, int flags) {
    struct iovec iov[] = {
        IOV_STR("fstype"), IOV_STR("nullfs"),
        IOV_STR("from"),   IOV_STR(from),
        IOV_STR("fspath"), IOV_STR(on),
    };
    return nmount(iov, sizeof(iov) / sizeof(iov[0]), flags);
}

/* unmount("FSID:<a>:<b>", MNT_BYFSID): selects only that mount (ShadowMountPlus). */
int kl_unmount_fsid(const fsid_t *fsid, int flags) {
    char spec[64];
    snprintf(spec, sizeof(spec), "FSID:%d:%d", fsid->val[0], fsid->val[1]);
    return unmount(spec, (int)(MNT_BYFSID | (uint64_t)flags));
}

/* ---------- processes ---------- */

typedef bool (*proc_pred)(pid_t pid, const char *tdname, const void *arg);

/* The process list, with headroom; a few tries when it grows between sizing and reading (ENOMEM).
 * NULL when it can't be read: callers must tell that apart from "not running". */
static uint8_t *proc_list(size_t *out_len) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    for (int tries = 0; tries < 3; tries++) {
        size_t len = 0;
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0) {
            continue;
        }
        len += len / 4 + 4096;
        uint8_t *buf = malloc(len);
        if (!buf) {
            return NULL;
        }
        if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
            *out_len = len;
            return buf;
        }
        free(buf);
    }
    return NULL;
}

/* The first pid matching f; -1 when none does, KL_PID_UNKNOWN when the list can't be read. */
static pid_t proc_find(proc_pred f, const void *arg, pid_t not_this) {
    size_t len = 0;
    uint8_t *buf = proc_list(&len);
    if (!buf) {
        return KL_PID_UNKNOWN;
    }
    pid_t found = -1;
    size_t off = 0;
    while (len - off >= 4) {
        int size = *(int *)(buf + off);
        if (size <= KINFO_TDNAME_OFFSET || (size_t)size > len - off) {
            break;
        }
        uint8_t *ki = buf + off;
        pid_t pid = *(pid_t *)(ki + KINFO_PID_OFFSET);
        char td[64];
        size_t room = (size_t)size - KINFO_TDNAME_OFFSET;
        size_t n = room < sizeof(td) - 1 ? room : sizeof(td) - 1;
        memcpy(td, ki + KINFO_TDNAME_OFFSET, n);
        td[n] = '\0';
        if (pid != not_this && f(pid, td, arg)) {
            found = pid;
            break;
        }
        off += (size_t)size;
    }
    free(buf);
    return found;
}

static bool by_name(pid_t pid, const char *td, const void *arg) {
    (void)pid;
    return strcmp(td, (const char *)arg) == 0;
}

pid_t kl_find_pid(const char *tdname, pid_t not_this) {
    return proc_find(by_name, tdname, not_this);
}

typedef struct {
    kl_proc_match f;
    char *why;
    size_t len;
} match_arg_t;

static bool by_match(pid_t pid, const char *td, const void *arg) {
    const match_arg_t *m = arg;
    return m->f(pid, td, m->why, m->len);
}

pid_t kl_find_pid_matching(kl_proc_match f, pid_t not_this, char *why, size_t len) {
    match_arg_t m = {f, why, len};
    return proc_find(by_match, &m, not_this);
}

/* sceKernelGetAppInfo(pid).title_id; false while it is empty (ShadowMountPlus resolve_game_title_id). */
bool kl_title_of(pid_t pid, char tid[TID_LEN + 1]) {
    app_info_t info;
    memset(&info, 0, sizeof(info));
    if (sceKernelGetAppInfo(pid, &info) != 0) {
        return false;
    }
    size_t n = strnlen(info.title_id, sizeof(info.title_id));
    if (n != TID_LEN) {
        return false;
    }
    memcpy(tid, info.title_id, TID_LEN);
    tid[TID_LEN] = '\0';
    return kl_is_tid(tid);
}

static bool by_title(pid_t pid, const char *td, const void *arg) {
    (void)td;
    char t[TID_LEN + 1];
    return kl_title_of(pid, t) && strcmp(t, (const char *)arg) == 0;
}

pid_t kl_find_title_pid(const char *tid) {
    return proc_find(by_title, tid, -1);
}

bool kl_alive(pid_t pid) {
    return kill(pid, 0) == 0 || errno == EPERM;
}

/* ---------- sandboxes ---------- */

/* The first <x> (not app0) of the sandbox with a <x>/common/lib directory. */
bool kl_find_lib(const char *sandbox, char *out, size_t len) {
    char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/%s", SANDBOX_ROOT, sandbox);
    DIR *d = opendir(root);
    if (!d) {
        return false;
    }
    bool ok = false;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "app0")) {
            continue;
        }
        char lib[PATH_MAX];
        snprintf(lib, sizeof(lib), "%s/%s/common/lib", root, e->d_name);
        if (kl_is_dir(lib)) {
            snprintf(out, len, "%s", lib);
            ok = true;
            break;
        }
    }
    closedir(d);
    return ok;
}

/* The one live "<tid>_<n>" sandbox with an app0 dir. 0, -ENOENT or -EBUSY (two live ones). */
int kl_resolve_sandbox(const char *tid, char *out, size_t len) {
    DIR *d = opendir(SANDBOX_ROOT);
    if (!d) {
        return -ENOENT;
    }
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char t[TID_LEN + 1];
        if (!kl_sandbox_tid(e->d_name, t) || strcmp(t, tid) != 0) {
            continue;
        }
        char app0[PATH_MAX];
        snprintf(app0, sizeof(app0), "%s/%s/app0", SANDBOX_ROOT, e->d_name);
        if (!kl_is_dir(app0)) {
            continue;
        }
        if (found++) {
            closedir(d);
            return -EBUSY;
        }
        snprintf(out, len, "%s", e->d_name);
    }
    closedir(d);
    return found ? 0 : -ENOENT;
}

/* ---------- installed titles ---------- */

/* Installed when /user/app/<TID> or /mnt/ext{0,1}/user/app/<TID> exists; only ENOENT/ENOTDIR count as absent. */
bool kl_installed(const char *tid) {
    static const char *roots[] = {"/user/app", "/mnt/ext0/user/app", "/mnt/ext1/user/app"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        char p[PATH_MAX];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", roots[i], tid);
        if (stat(p, &st) == 0 || (errno != ENOENT && errno != ENOTDIR)) {
            return true;
        }
    }
    return false;
}

/* Minimal JSON lookup: the string value of the first "key". Enough for param.json / kit.json. */
bool kl_json_string(const char *json, const char *key, char *out, size_t len) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p++ != ':') {
        return false;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p++ != '"') {
        return false;
    }
    /* Decodes \" \\ \/ \n \t and \uXXXX (to UTF-8; surrogate pairs become '?'). */
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < len) {
        if (*p != '\\') {
            out[n++] = *p++;
            continue;
        }
        if (n + 4 > len) {
            break;   /* no room for a decoded character */
        }
        p++;
        if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
            isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
            char hx[5] = {p[1], p[2], p[3], p[4], 0};
            unsigned c = (unsigned)strtoul(hx, NULL, 16);
            p += 5;
            if (c >= 0xd800 && c <= 0xdfff) {
                out[n++] = '?';
            } else if (c < 0x80) {
                out[n++] = (char)c;
            } else if (c < 0x800) {
                out[n++] = (char)(0xc0 | (c >> 6));
                out[n++] = (char)(0x80 | (c & 0x3f));
            } else {
                out[n++] = (char)(0xe0 | (c >> 12));
                out[n++] = (char)(0x80 | ((c >> 6) & 0x3f));
                out[n++] = (char)(0x80 | (c & 0x3f));
            }
        } else if (*p) {
            out[n++] = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p;
            p++;
        }
    }
    out[n] = '\0';
    return *p == '"';
}

static bool read_small(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    return true;
}

/* The installed game's contentVersion, from whichever param.json copy is readable. */
bool kl_content_version(const char *tid, char *out, size_t len) {
    static const char *fmts[] = {
        "/user/appmeta/%s/param.json",
        "/system_ex/app/%s/sce_sys/param.json",
        "/user/app/%s/sce_sys/param.json",
    };
    char *buf = malloc(65536);
    if (!buf) {
        return false;
    }
    bool ok = false;
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && !ok; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), fmts[i], tid);
        ok = read_small(p, buf, 65536) && kl_json_string(buf, "contentVersion", out, len);
    }
    free(buf);
    return ok;
}
