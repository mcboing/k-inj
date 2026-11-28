/* k-inj: what a library file is, read from the file itself.
 *
 * PS5 .sprx files here are SELF files, PS4-style (magic 4F 15 3D 1D: the emulators) or PS5-style
 * (54 14 F5 EE: Sony's own libraries, as the backports carry them, unencrypted), or plain ELF files.
 * A SELF is a table of entries, then an ELF header with its
 * program headers. Segments are stored as the entries flagged "blocks", indexed by program header;
 * other program headers (module param, dynamic table, comment) sit inside those at the same ELF
 * offset. From that:
 *   - the module's own name and version (DT 0x61000043: name offset | major << 32 | minor << 40),
 *   - the SDK it was built against (the module param, magic 0x3C13F4BF at +8, sdk at +0x10: 0xMMmm....),
 *   - the build path the linker leaves in the comment segment (0x6FFFFF00), e.g.
 *     C:/dev/ps5/playgo/out/nolog/libScePlayGo.prx -> "playgo / nolog",
 *   - an embedded "ampr-emu-ng X.Y.Z" version (parts.c),
 *   - the libraries it exports (DT 0x61000047).
 * Anything unreadable is left empty: identity is a help, never a gate.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define MAX_FILE (32 * 1024 * 1024)

static uint16_t u16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t u32(const unsigned char *p) { return (uint32_t)u16(p) | ((uint32_t)u16(p + 2) << 16); }
static uint64_t u64(const unsigned char *p) { return (uint64_t)u32(p) | ((uint64_t)u32(p + 4) << 32); }

typedef struct {
    uint32_t type;
    uint64_t off, vaddr, filesz;
    const unsigned char *data;   /* NULL when not stored */
    size_t   len;
} seg_t;

void kl_ident_file(const char *path, kl_ident_t *id) {
    memset(id, 0, sizeof(*id));
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 0x40 || st.st_size > MAX_FILE) {
        if (fd >= 0) close(fd);
        return;
    }
    size_t n = (size_t)st.st_size;
    unsigned char *b = malloc(n);
    size_t got = 0;
    ssize_t r;
    while (b && got < n && (r = read(fd, b + got, n - got)) > 0) {
        got += (size_t)r;
    }
    close(fd);
    if (!b || got != n) {
        free(b);
        return;
    }
    kl_build_label_in(path, id->embedded, sizeof(id->embedded));

    seg_t seg[64];
    int nseg = 0;
    const unsigned char *E = NULL;
    size_t elen = 0;
    if (u32(b) == 0x1D3D154F || u32(b) == 0xEEF51454) {   /* SELF: PS4-style (emulators) or PS5-style (Sony's libraries) */
        uint16_t ne = u16(b + 0x18);
        size_t eoff = 0x20 + (size_t)ne * 32;
        if (eoff + 0x40 > n || memcmp(b + eoff, "\x7f" "ELF", 4) != 0) {
            free(b);
            return;
        }
        E = b + eoff;
        elen = n - eoff;
        uint64_t phoff = u64(E + 0x20);
        uint16_t phnum = u16(E + 0x38);
        if (phoff + (uint64_t)phnum * 56 > elen) {
            free(b);
            return;
        }
        for (int i = 0; i < phnum && nseg < 64; i++, nseg++) {
            const unsigned char *p = E + phoff + (size_t)i * 56;
            seg[nseg] = (seg_t){u32(p), u64(p + 8), u64(p + 16), u64(p + 32), NULL, 0};
        }
        for (int i = 0; i < ne; i++) {
            const unsigned char *en = b + 0x20 + (size_t)i * 32;
            uint64_t props = u64(en), off = u64(en + 8), fsz = u64(en + 16);
            int idx = (int)((props >> 20) & 0xfff);
            if ((props & 0x800) && !(props & 0xA) && idx < nseg && off + fsz <= n) {
                seg[idx].data = b + off;
                seg[idx].len = (size_t)fsz;
            }
        }
        /* program headers inside a stored segment */
        for (int i = 0; i < nseg; i++) {
            if (seg[i].data) {
                continue;
            }
            for (int j = 0; j < nseg; j++) {
                if (j != i && seg[j].data && seg[j].type != 0 && seg[i].off >= seg[j].off &&
                    seg[i].off + seg[i].filesz <= seg[j].off + seg[j].len) {
                    seg[i].data = seg[j].data + (seg[i].off - seg[j].off);
                    seg[i].len = (size_t)seg[i].filesz;
                    break;
                }
            }
        }
    } else if (!memcmp(b, "\x7f" "ELF", 4) && n >= 0x40) {
        /* a plain ELF (how libraries taken out of firmware are usually saved): segments at their own offsets */
        E = b;
        elen = n;
        uint64_t phoff = u64(E + 0x20);
        uint16_t phnum = u16(E + 0x38);
        if (phoff + (uint64_t)phnum * 56 > elen) {
            free(b);
            return;
        }
        for (int i = 0; i < phnum && nseg < 64; i++, nseg++) {
            const unsigned char *p = E + phoff + (size_t)i * 56;
            seg[nseg] = (seg_t){u32(p), u64(p + 8), u64(p + 16), u64(p + 32), NULL, 0};
            if (seg[nseg].off + seg[nseg].filesz <= n) {
                seg[nseg].data = b + seg[nseg].off;
                seg[nseg].len = (size_t)seg[nseg].filesz;
            }
        }
    } else {
        free(b);
        return;   /* something else: hash and size only */
    }

    for (int i = 0; i < nseg; i++) {
        if (seg[i].type == 0x61000002 && seg[i].data && seg[i].len >= 0x18 && u32(seg[i].data + 8) == 0x3C13F4BF) {
            uint32_t sdk = u32(seg[i].data + 0x10);   /* size(8) magic(4) version(4) sdk(4) */
            snprintf(id->sdk, sizeof(id->sdk), "%x.%02x", sdk >> 24, (sdk >> 16) & 0xff);
        }
        if (seg[i].type == 0x6FFFFF00 && seg[i].data && seg[i].len > 12) {
            /* "PATH", length, length, then the path */
            const char *pth = (const char *)seg[i].data + 12;
            size_t pl = strnlen(pth, seg[i].len - 12);
            char full[256];
            snprintf(full, sizeof(full), "%.*s", (int)pl, pth);
            /* Sony's build servers: W:/Build/J03828141/... -> "Sony build J03828141" (the job number
             * tells builds apart; the module name is shown anyway). Others: project = folder before
             * "/out/", config = folder after it. */
            char *job = strstr(full, "/Build/J");
            char *outp = strstr(full, "/out/");
            if (job) {
                char num[24];
                size_t k = 0;
                for (const char *c = job + 7; *c && *c != '/' && k + 1 < sizeof(num); c++) {
                    num[k++] = *c;
                }
                num[k] = '\0';
                snprintf(id->build, sizeof(id->build), "Sony build %s", num);
            } else if (outp) {
                *outp = '\0';
                char *proj = strrchr(full, '/');
                char *cfg = outp + 5;
                char *slash = strchr(cfg, '/');
                if (slash) {
                    *slash = '\0';
                }
                if (strstr(cfg, ".prx") || strstr(cfg, ".sprx")) {
                    /* written straight to out/: no build configuration folder */
                    snprintf(id->build, sizeof(id->build), "%s (no build configuration)", proj ? proj + 1 : full);
                } else {
                    snprintf(id->build, sizeof(id->build), "%s / %s", proj ? proj + 1 : full, cfg);
                }
            } else {
                snprintf(id->build, sizeof(id->build), "%s", full);
            }
        }
    }
    /* module name and version, exported libraries: dynamic table, strings by virtual address */
    for (int i = 0; i < nseg; i++) {
        if (seg[i].type != 2 || !seg[i].data) {
            continue;
        }
        uint64_t str_va = 0, str_sz = 0;
        for (size_t k = 0; k + 16 <= seg[i].len; k += 16) {
            uint64_t tag = u64(seg[i].data + k), val = u64(seg[i].data + k + 8);
            if (tag == 5) str_va = val;
            if (tag == 10) str_sz = val;
        }
        const unsigned char *strs = NULL;
        for (int j = 0; j < nseg && str_va; j++) {
            if (seg[j].type == 1 && seg[j].data && str_va >= seg[j].vaddr && str_va + str_sz <= seg[j].vaddr + seg[j].len) {
                strs = seg[j].data + (str_va - seg[j].vaddr);
            }
        }
        if (!strs) {
            break;
        }
        for (size_t k = 0; k + 16 <= seg[i].len; k += 16) {
            uint64_t tag = u64(seg[i].data + k), val = u64(seg[i].data + k + 8);
            uint32_t so = (uint32_t)val;
            if (so >= str_sz) {
                continue;
            }
            const char *s = (const char *)strs + so;
            size_t sl = strnlen(s, str_sz - so);
            if (tag == 0x61000043 && !id->module[0]) {
                snprintf(id->module, sizeof(id->module), "%.*s", (int)sl, s);
                snprintf(id->mver, sizeof(id->mver), "%u.%u", (unsigned)((val >> 32) & 0xff), (unsigned)((val >> 40) & 0xff));
            } else if (tag == 0x61000047) {
                size_t u = strlen(id->exports);
                if (u + sl + 3 < sizeof(id->exports)) {
                    snprintf(id->exports + u, sizeof(id->exports) - u, "%s%.*s", u ? ", " : "", (int)sl, s);
                }
            }
        }
        break;
    }
    id->ok = id->module[0] || id->sdk[0] || id->build[0];
    free(b);
}
