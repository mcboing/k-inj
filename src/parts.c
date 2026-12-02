/* k-inj: bundled emulator libraries ("parts") for building kits.
 *
 *   ampr-emu-ng v0.5.1  libSceAmpr.sprx                              GPL-3.0-or-later
 *   pgo_stub 0.6        libScePlayGo.sprx                            GPL-3.0
 *   dlc_emu 0.3         libSceAppContent.sprx, libSceNpEntitlementAccess.sprx,
 *                       libSceGameUpdate.sprx                        GPL-3.0
 *   LocusPocus 0.1.0    libScePlayGo.sprx (PlayGo for Unreal dumps)  GPL-3.0-or-later, built from
 *                       parts/locuspocus in this repository
 *
 * A part with a family (LocusPocus) is a second build of a file another part already provides. It
 * is kept apart (KL_PARTS/<id>/<file>), never added to a kit automatically, and a kit file belongs
 * to it when the build's embedded name says so: its updates come from it, not from the main part.
 *
 * The released binaries, byte for byte (vendor/<part>/SHA256SUMS); sources are listed in NOTICE.
 * KL_PARTS is a library the user can update (upload a newer build, reset to the bundled one).
 * At start each bundled file is written when missing, or when the file there is still the bundled
 * copy an older k-inj wrote (KL_PARTS/.bundled) and this k-inj bundles a different one. A file the
 * user uploaded is never overwritten. KL_PARTS/builds.txt remembers every build that has been in
 * the library ("<sha256> <file> <label>"): kits holding an older one are offered the current build.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define BLOB(sym, path)                                   \
    __asm__(".section .rodata\n"                          \
            ".balign 16\n"                                \
            ".global " #sym "\n" #sym ":\n"               \
            ".incbin \"" path "\"\n"                      \
            ".global " #sym "_end\n" #sym "_end:\n"       \
            ".previous\n");                               \
    extern const unsigned char sym[], sym##_end[];

BLOB(kl_part_ampr, "vendor/ampr-emu-ng/libSceAmpr.sprx")
BLOB(kl_part_pgo, "vendor/pgo_stub/libScePlayGo.sprx")
BLOB(kl_part_dlc_ac, "vendor/dlc_emu/libSceAppContent.sprx")
BLOB(kl_part_dlc_np, "vendor/dlc_emu/libSceNpEntitlementAccess.sprx")
BLOB(kl_part_dlc_gu, "vendor/dlc_emu/libSceGameUpdate.sprx")
BLOB(kl_part_lp, "vendor/locuspocus/libScePlayGo.sprx")

const kl_part_t kl_parts[] = {
    {"ampr", "ampr-emu-ng 0.5.1", "libSceAmpr.sprx", kl_part_ampr, kl_part_ampr_end, NULL},
    {"playgo", "PlayGo stub 0.6", "libScePlayGo.sprx", kl_part_pgo, kl_part_pgo_end, NULL},
    {"dlc", "DLC emulator 0.3", "libSceAppContent.sprx", kl_part_dlc_ac, kl_part_dlc_ac_end, NULL},
    {"dlc", "DLC emulator 0.3", "libSceNpEntitlementAccess.sprx", kl_part_dlc_np, kl_part_dlc_np_end, NULL},
    {"dlc", "DLC emulator 0.3", "libSceGameUpdate.sprx", kl_part_dlc_gu, kl_part_dlc_gu_end, NULL},
    {"locuspocus", "LocusPocus 0.1.0", "libScePlayGo.sprx", kl_part_lp, kl_part_lp_end, "LocusPocus"},
};
const int kl_nparts = (int)(sizeof(kl_parts) / sizeof(kl_parts[0]));

static bool same_as(const char *path, const unsigned char *data, size_t n) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    bool same = fstat(fd, &st) == 0 && (size_t)st.st_size == n;
    unsigned char *buf = malloc(65536);
    size_t off = 0;
    same = same && buf;
    while (same && off < n) {
        ssize_t r = read(fd, buf, 65536);
        if (r <= 0 || memcmp(buf, data + off, (size_t)r) != 0) {
            same = false;
            break;
        }
        off += (size_t)r;
    }
    free(buf);
    close(fd);
    return same;
}

int kl_write_blob(const char *path, const unsigned char *data, size_t n) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0) {
        return -1;
    }
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w <= 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    int rc = fsync(fd);
    close(fd);
    if (rc != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    chmod(path, 0777);   /* the PS5 loader refuses a module file without execute permission */
    return 0;
}

/* ---------- build history and labels ---------- */

#define BUILDS   KL_PARTS "/builds.txt"
#define BUNDLED  KL_PARTS "/.bundled"

static void sha_of(const unsigned char *data, size_t n, char hex[65]) {
    /* hash an in-memory blob by writing it nowhere: reuse the file hasher on a temp copy */
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/.hash.tmp", KL_PARTS);
    hex[0] = '\0';
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        return;
    }
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w <= 0) {
            break;
        }
        off += (size_t)w;
    }
    close(fd);
    if (off == n) {
        kl_sha256_file(tmp, hex);
    }
    unlink(tmp);
}

/* The label a build carries inside, e.g. "ampr-emu-ng 0.5.6" (ampr-emu-ng embeds it). */
bool kl_build_label_in(const char *path, char *out, size_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    static const char key[] = "ampr-emu-ng ";
    enum { BUFSZ = 65536 + 64 };
    char *buf = malloc(BUFSZ);   /* heap: called from the web thread through the identity reader */
    size_t keep = 0;
    bool found = false;
    ssize_t r;
    while (buf && !found && (r = read(fd, buf + keep, BUFSZ - 1 - keep)) > 0) {
        size_t n = keep + (size_t)r;
        for (size_t i = 0; i + sizeof(key) - 1 < n && !found; i++) {
            if (memcmp(buf + i, key, sizeof(key) - 1) != 0) {
                continue;
            }
            size_t j = i + sizeof(key) - 1, k = 0;
            char ver[24];
            while (j < n && k + 1 < sizeof(ver) && ((buf[j] >= '0' && buf[j] <= '9') || buf[j] == '.' || buf[j] == '-' ||
                                                    (buf[j] >= 'a' && buf[j] <= 'z'))) {
                ver[k++] = buf[j++];
            }
            ver[k] = '\0';
            if (k >= 3 && ver[0] >= '0' && ver[0] <= '9') {
                snprintf(out, len, "ampr-emu-ng %s", ver);
                found = true;
            }
        }
        keep = n > 64 ? 64 : n;   /* carry the tail over so a string split across reads is still found */
        memmove(buf, buf + n - keep, keep);
    }
    free(buf);
    close(fd);
    return found;
}

/* Label of a known build ("" if never seen). */
bool kl_build_label(const char *sha, char *out, size_t len) {
    FILE *f = fopen(BUILDS, "r");
    if (!f) {
        return false;
    }
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, sha, 64) && line[64] == ' ') {
            char *lab = strchr(line + 65, ' ');
            if (lab) {
                lab++;
                lab[strcspn(lab, "\r\n")] = '\0';
                snprintf(out, len, "%s", lab);
                found = true;
            }
        }
    }
    fclose(f);
    return found;
}

/* Was this build ever in the library under that file name? */
bool kl_build_known(const char *sha, const char *file) {
    FILE *f = fopen(BUILDS, "r");
    if (!f) {
        return false;
    }
    char line[512];
    bool found = false;
    size_t fl = strlen(file);
    while (!found && fgets(line, sizeof(line), f)) {
        found = !strncmp(line, sha, 64) && line[64] == ' ' && !strncasecmp(line + 65, file, fl) && line[65 + fl] == ' ';
    }
    fclose(f);
    return found;
}

/* Rewrites the stored name of a build (bundled builds: their name in this k-inj wins). */
static void relabel(const char *sha, const char *file, const char *label) {
    FILE *f = fopen(BUILDS, "r");
    if (!f) {
        return;
    }
    char *out = NULL;
    size_t n = 0, cap = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char nl[512];
        size_t fl = file ? strlen(file) : 0;
        if (!strncmp(line, sha, 64) && line[64] == ' ' &&
            (!file || (!strncasecmp(line + 65, file, fl) && line[65 + fl] == ' '))) {
            char lf[NAME_MAX + 1];
            if (file) {
                snprintf(lf, sizeof(lf), "%s", file);
            } else {
                snprintf(lf, sizeof(lf), "%s", line + 65);
                lf[strcspn(lf, " ")] = '\0';
            }
            snprintf(nl, sizeof(nl), "%s %s %s\n", sha, lf, label);
        } else {
            snprintf(nl, sizeof(nl), "%s", line);
        }
        size_t l = strlen(nl);
        if (n + l + 1 > cap) {
            cap = (cap + l + 1) * 2;
            char *b = realloc(out, cap);
            if (!b) {
                free(out);
                fclose(f);
                return;
            }
            out = b;
        }
        memcpy(out + n, nl, l + 1);
        n += l;
    }
    fclose(f);
    if (out) {
        kl_write_blob(BUILDS, (const unsigned char *)out, n);
        chmod(BUILDS, 0666);
        free(out);
    }
}

static void remember_build(const char *sha, const char *file, const char *label) {
    char have[128];
    if (!sha[0] || (kl_build_known(sha, file) && kl_build_label(sha, have, sizeof(have)))) {
        return;
    }
    FILE *f = fopen(BUILDS, "a");
    if (f) {
        fprintf(f, "%s %s %s\n", sha, file, label);
        fclose(f);
    }
}

static char g_bundled_sha[16][65];   /* this k-inj's bundled builds, filled at start */

bool kl_part_is_bundled(const kl_part_t *p, const char *sha) {
    int i = (int)(p - kl_parts);
    return i >= 0 && i < kl_nparts && i < 16 && g_bundled_sha[i][0] && !strcmp(g_bundled_sha[i], sha);
}

/* The name a part's mark and storage go by: "<file>", or "<id>/<file>" for a family build. */
static void slot_of(const kl_part_t *p, char *out, size_t len) {
    if (p->family) {
        snprintf(out, len, "%s/%s", p->id, p->file);
    } else {
        snprintf(out, len, "%s", p->file);
    }
}

void kl_part_store(const kl_part_t *p, char *out, size_t len) {
    char slot[NAME_MAX * 2];
    slot_of(p, slot, sizeof(slot));
    snprintf(out, len, "%s/%s", KL_PARTS, slot);
}

static void read_bundled_mark(const char *file, char sha[65]) {
    sha[0] = '\0';
    FILE *f = fopen(BUNDLED, "r");
    if (!f) {
        return;
    }
    char line[256];
    size_t fl = strlen(file);
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, file, fl) && line[fl] == ' ') {
            snprintf(sha, 65, "%.64s", line + fl + 1);
        }
    }
    fclose(f);
}

static void write_bundled_marks(char shas[][65]) {
    FILE *f = fopen(BUNDLED, "w");
    if (!f) {
        return;
    }
    for (int i = 0; i < kl_nparts; i++) {
        char slot[NAME_MAX * 2];
        slot_of(&kl_parts[i], slot, sizeof(slot));
        fprintf(f, "%s %s\n", slot, shas[i]);
    }
    fclose(f);
}

/* The main library build of file (not a family build). */
const kl_part_t *kl_part_by_file(const char *file) {
    for (int i = 0; i < kl_nparts; i++) {
        if (!kl_parts[i].family && !strcasecmp(kl_parts[i].file, file)) {
            return &kl_parts[i];
        }
    }
    return NULL;
}

const kl_part_t *kl_part_find(const char *id, const char *file) {
    if (!id || !id[0]) {
        return kl_part_by_file(file);
    }
    for (int i = 0; i < kl_nparts; i++) {
        if (!strcmp(kl_parts[i].id, id) && !strcasecmp(kl_parts[i].file, file)) {
            return &kl_parts[i];
        }
    }
    return NULL;
}

/* A kit file's build belongs to the family part its embedded name names, else to the main part. */
const kl_part_t *kl_part_of_build(const char *file, const char *path) {
    if (path) {
        kl_ident_t id;
        kl_ident_file(path, &id);   /* LocusPocus names itself in its build path and embedded text */
        for (int i = 0; id.ok && i < kl_nparts; i++) {
            if (kl_parts[i].family && !strcasecmp(kl_parts[i].file, file) &&
                (strstr(id.build, kl_parts[i].family) || strstr(id.embedded, kl_parts[i].family))) {
                return &kl_parts[i];
            }
        }
    }
    return kl_part_by_file(file);
}

void kl_parts_sync(void) {
    kl_mkdirs(KL_PARTS, 0777);
    int wrote = 0, upgraded = 0;
    char marks[16][65];
    for (int i = 0; i < kl_nparts && i < 16; i++) {
        const kl_part_t *p = &kl_parts[i];
        size_t n = (size_t)(p->end - p->data);
        char path[PATH_MAX], cur[65] = "", was[65], slot[NAME_MAX * 2];
        kl_part_store(p, path, sizeof(path));
        slot_of(p, slot, sizeof(slot));
        if (p->family) {
            char dir[PATH_MAX];
            snprintf(dir, sizeof(dir), "%s/%s", KL_PARTS, p->id);
            kl_mkdirs(dir, 0777);
        }
        sha_of(p->data, n, marks[i]);
        remember_build(marks[i], p->file, p->label);   /* every bundled build is a known library build */
        /* names earlier k-inj builds gave their bundled files are corrected; a name you chose is kept */
        static const char *old_auto[] = {"ampr-emu-ng v0.5.1", "PlayGo stub 0.6",
                                          "PlayGo stub (Kraken Mount build, labelled 0.6)"};
        char stored[128];
        if (kl_build_label(marks[i], stored, sizeof(stored))) {
            for (size_t k = 0; k < sizeof(old_auto) / sizeof(old_auto[0]); k++) {
                if (!strcmp(stored, old_auto[k]) && strcmp(stored, p->label) != 0) {
                    relabel(marks[i], p->file, p->label);
                }
            }
        }
        snprintf(g_bundled_sha[i], 65, "%s", marks[i]);
        read_bundled_mark(slot, was);
        if (!kl_exists(path)) {
            if (kl_write_blob(path, p->data, n) == 0) {
                wrote++;
            } else {
                kl_log(NULL, "parts: cannot write %s errno=%d", path, errno);
            }
            continue;
        }
        if (same_as(path, p->data, n)) {
            continue;
        }
        kl_sha256_file(path, cur);
        if (was[0] && !strcmp(cur, was)) {
            /* still the copy an older k-inj bundled: move it to this k-inj's bundled build */
            if (kl_write_blob(path, p->data, n) == 0) {
                upgraded++;
                kl_log(NULL, "parts: %s updated to the bundled %s", p->file, p->label);
            }
        } else {
            char lab[128] = "";
            kl_build_label(cur, lab, sizeof(lab));
            kl_log(NULL, "parts: %s is %s, not the bundled %s; keeping it (Reset to bundled on the page restores it)",
                   p->file, lab[0] ? lab : "your own build", p->label);
        }
    }
    write_bundled_marks(marks);
    if (wrote || upgraded) {
        kl_log(NULL, "parts: wrote %d bundled file(s) to %s, updated %d", wrote, KL_PARTS, upgraded);
    }
}

/* Puts an uploaded build into the library. label may be empty: found inside, else "custom <sha8>". */
int kl_part_upload(const kl_part_t *p, const char *tmp, const char *label, char *msg, size_t len) {
    if (!p) {
        snprintf(msg, len, "not a library file");
        return -1;
    }
    char sha[65] = "", lab[128] = "", path[PATH_MAX];
    kl_sha256_file(tmp, sha);
    if (!kl_build_label_in(tmp, lab, sizeof(lab))) {
        if (label && label[0]) {
            snprintf(lab, sizeof(lab), "%s", label);
        } else if (!kl_build_label(sha, lab, sizeof(lab))) {
            snprintf(lab, sizeof(lab), "custom %.8s", sha);
        }
    }
    kl_part_store(p, path, sizeof(path));
    if (rename(tmp, path) != 0) {
        snprintf(msg, len, "cannot place it (errno %d)", errno);
        return -1;
    }
    chmod(path, 0777);
    remember_build(sha, p->file, lab);
    kl_log(NULL, "parts: library %s is now %s, sha256=%s", p->file, lab, sha);
    snprintf(msg, len, "%s", lab);
    return 0;
}

int kl_part_reset(const kl_part_t *p, char *msg, size_t len) {
    char path[PATH_MAX];
    if (!p) {
        snprintf(msg, len, "not a library file");
        return -1;
    }
    kl_part_store(p, path, sizeof(path));
    if (kl_write_blob(path, p->data, (size_t)(p->end - p->data)) != 0) {
        snprintf(msg, len, "cannot write it (errno %d)", errno);
        return -1;
    }
    kl_log(NULL, "parts: library %s reset to the bundled %s", p->file, p->label);
    snprintf(msg, len, "%s", p->label);
    return 0;
}

/* Path of a part on the console, writing the bundled copy first if it is missing. */
bool kl_part_path(const kl_part_t *p, char *out, size_t len) {
    kl_part_store(p, out, len);
    if (kl_is_file(out)) {
        return true;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", out);
    *strrchr(dir, '/') = '\0';
    kl_mkdirs(dir, 0777);
    return kl_write_blob(out, p->data, (size_t)(p->end - p->data)) == 0;
}

/* ---------- names and notes the user gives a build ---------- */

#define NOTES KL_PARTS "/notes.txt"

bool kl_build_note(const char *sha, char *out, size_t len) {
    FILE *f = fopen(NOTES, "r");
    if (!f) {
        return false;
    }
    char line[640];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, sha, 64) && line[64] == ' ') {
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(out, len, "%s", line + 65);
            found = true;   /* the last line for a build wins */
        }
    }
    fclose(f);
    return found;
}

/* label (may be empty: keep) and note (NULL: keep, "": clear) for a build. Any file name is fine:
 * a build is its hash, wherever it sits. */
int kl_build_set(const char *sha, const char *file, const char *label, const char *note) {
    if (strlen(sha) != 64 || strspn(sha, "0123456789abcdef") != 64) {
        return -1;
    }
    kl_mkdirs(KL_PARTS, 0777);
    if (label && label[0]) {
        char clean[96];
        size_t o = 0;
        for (const char *c = label; *c && o + 1 < sizeof(clean); c++) {
            clean[o++] = (*c == '\n' || *c == '\r') ? ' ' : *c;
        }
        clean[o] = '\0';
        char have[128];
        if (kl_build_label(sha, have, sizeof(have))) {
            relabel(sha, NULL, clean);   /* every line of this build, whatever file name it was seen as */
        } else {
            remember_build(sha, file, clean);
        }
    }
    if (note) {
        FILE *f = fopen(NOTES, "a");
        if (f) {
            char clean[512];
            size_t o = 0;
            for (const char *c = note; *c && o + 1 < sizeof(clean); c++) {
                clean[o++] = (*c == '\n' || *c == '\r') ? ' ' : *c;
            }
            clean[o] = '\0';
            fprintf(f, "%s %s\n", sha, clean);
            fclose(f);
        }
    }
    return 0;
}
