/* k-inj: the functions a module imports and exports, read from the file.
 *
 * PS5 modules (SELF, PS4- or PS5-style, or plain ELF) link through a standard dynamic table plus
 * Sony's tags:
 *   0x61000045  a module it imports from:   name offset | version << 32 | id << 48
 *   0x61000049  a library it imports from:  name offset | version << 32 | id << 48
 *   0x61000043  the module itself
 *   0x61000047  a library it exports:       name offset | version << 32 | id << 48
 * Every imported or exported function is a symbol named "NID#L#M": the 11-character NID, then the
 * library and module ids in Sony's base64 digits (A = 0). An import names an import library; an
 * export names an export library and module A (itself).
 *
 * Only the dynamic table, the string table, the symbol table and the hash table's header are read
 * (pread), so a game's eboot.bin of any size costs a few hundred KB. Encrypted or compressed
 * segments cannot be read: why says so.
 *
 * GPL-3.0-or-later, see LICENSE. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kl.h"

#define HDR_MAX   (256 * 1024)
#define DYN_MAX   (1024 * 1024)
#define STR_MAX   (32 * 1024 * 1024)
#define SYM_MAX   (2 * 1024 * 1024)    /* symbols */
#define ID_MAX    4096

static uint16_t u16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t u32(const unsigned char *p) { return (uint32_t)u16(p) | ((uint32_t)u16(p + 2) << 16); }
static uint64_t u64(const unsigned char *p) { return (uint64_t)u32(p) | ((uint64_t)u32(p + 4) << 32); }

typedef struct {
    uint32_t type;
    uint64_t off, va, fsz;   /* as the ELF program header says */
    int64_t  foff;           /* where its bytes are in the file; -1 = not stored */
    uint64_t flen;
    bool     plain;          /* stored neither encrypted nor compressed */
} dseg_t;

static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '-') return 63;
    return -1;
}

/* "AB" -> 1; -1 when not base64 digits or too large. */
static int b64id(const char *s, size_t n) {
    int v = 0;
    if (!n || n > 3) return -1;
    for (size_t i = 0; i < n; i++) {
        int d = b64v(s[i]);
        if (d < 0) return -1;
        v = v * 64 + d;
    }
    return v < ID_MAX ? v : -1;
}

static bool pread_all(int fd, void *buf, size_t n, int64_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (char *)buf + got, n - got, (off_t)(off + (int64_t)got));
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

/* File offset of n bytes at virtual address va, inside a stored, plain loadable segment; -1 if none. */
static int64_t va_file(const dseg_t *s, int ns, uint64_t va, uint64_t n, bool *enc) {
    for (int i = 0; i < ns; i++) {
        if (s[i].type != 1 || s[i].foff < 0 || va < s[i].va || va + n > s[i].va + s[i].fsz) continue;
        if (!s[i].plain) { *enc = true; continue; }
        if (va - s[i].va + n > s[i].flen) continue;
        return s[i].foff + (int64_t)(va - s[i].va);
    }
    return -1;
}

static int cmp_nid(const void *a, const void *b) { return memcmp(a, b, 11); }

void kl_dyn_free(kl_dyn_t *d) {
    free(d->mods);
    free(d->libs);
    free(d->imp);
    free(d->exp);
    d->mods = NULL; d->libs = NULL; d->imp = NULL; d->exp = NULL;
    d->nmods = d->nlibs = d->nimp = d->nexp = 0;
}

bool kl_dyn_exports(const kl_dyn_t *d, const char *nid) {
    return d->nexp && bsearch(nid, d->exp, (size_t)d->nexp, sizeof(d->exp[0]), cmp_nid) != NULL;
}

const char *kl_dyn_modname(const kl_dyn_t *d, int id) {
    return id >= 0 && id < d->nmods && d->mods[id][0] ? d->mods[id] : "?";
}

int kl_dyn_read(const char *path, kl_dyn_t *d) {
    memset(d, 0, sizeof(*d));
    unsigned char *hdr = NULL, *dyn = NULL, *sym = NULL;
    char *str = NULL;
    bool *explib = NULL, *implib = NULL;
    int rc = -1;
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        snprintf(d->why, sizeof(d->why), "cannot open");
        goto out;
    }
    size_t hn = st.st_size < HDR_MAX ? (size_t)st.st_size : HDR_MAX;
    hdr = malloc(hn ? hn : 1);
    if (!hdr || hn < 0x40 || !pread_all(fd, hdr, hn, 0)) {
        snprintf(d->why, sizeof(d->why), "too short or unreadable");
        goto out;
    }

    dseg_t seg[96];
    int ns = 0;
    uint32_t magic = u32(hdr);
    if (magic == 0x1D3D154F || magic == 0xEEF51454) {
        uint16_t ne = u16(hdr + 0x18);
        size_t eoff = 0x20 + (size_t)ne * 32;
        if (eoff + 0x40 > hn || memcmp(hdr + eoff, "\x7f" "ELF", 4) != 0) {
            snprintf(d->why, sizeof(d->why), "not a readable module (no ELF header)");
            goto out;
        }
        const unsigned char *E = hdr + eoff;
        uint64_t phoff = u64(E + 0x20);
        uint16_t phnum = u16(E + 0x38);
        if (eoff + phoff + (uint64_t)phnum * 56 > hn) {
            snprintf(d->why, sizeof(d->why), "program headers out of range");
            goto out;
        }
        for (int i = 0; i < phnum && ns < 96; i++, ns++) {
            const unsigned char *p = E + phoff + (size_t)i * 56;
            seg[ns] = (dseg_t){u32(p), u64(p + 8), u64(p + 16), u64(p + 32), -1, 0, false};
        }
        for (int i = 0; i < ne; i++) {
            const unsigned char *en = hdr + 0x20 + (size_t)i * 32;
            uint64_t props = u64(en), off = u64(en + 8), fsz = u64(en + 16);
            int idx = (int)((props >> 20) & 0xfff);
            if ((props & 0x800) && idx < ns && off + fsz <= (uint64_t)st.st_size) {
                seg[idx].foff = (int64_t)off;
                seg[idx].flen = fsz;
                seg[idx].plain = !(props & 0xA);   /* 0x2 encrypted, 0x8 compressed */
            }
        }
        /* program headers inside a stored segment (the dynamic table sits inside a loadable one) */
        for (int i = 0; i < ns; i++) {
            if (seg[i].foff >= 0) continue;
            for (int j = 0; j < ns; j++) {
                if (j != i && seg[j].foff >= 0 && seg[j].type != 0 && seg[i].off >= seg[j].off &&
                    seg[i].off + seg[i].fsz <= seg[j].off + seg[j].flen) {
                    seg[i].foff = seg[j].foff + (int64_t)(seg[i].off - seg[j].off);
                    seg[i].flen = seg[i].fsz;
                    seg[i].plain = seg[j].plain;
                    break;
                }
            }
        }
    } else if (!memcmp(hdr, "\x7f" "ELF", 4)) {
        uint64_t phoff = u64(hdr + 0x20);
        uint16_t phnum = u16(hdr + 0x38);
        if (phoff + (uint64_t)phnum * 56 > hn) {
            snprintf(d->why, sizeof(d->why), "program headers out of range");
            goto out;
        }
        for (int i = 0; i < phnum && ns < 96; i++, ns++) {
            const unsigned char *p = hdr + phoff + (size_t)i * 56;
            seg[ns] = (dseg_t){u32(p), u64(p + 8), u64(p + 16), u64(p + 32), -1, 0, true};
            if (seg[ns].off + seg[ns].fsz <= (uint64_t)st.st_size) {
                seg[ns].foff = (int64_t)seg[ns].off;
                seg[ns].flen = seg[ns].fsz;
            }
        }
    } else {
        snprintf(d->why, sizeof(d->why), "not a module (unknown format)");
        goto out;
    }

    int di = -1;
    for (int i = 0; i < ns; i++) {
        if (seg[i].type == 2) { di = i; break; }
    }
    if (di < 0 || seg[di].foff < 0) {
        snprintf(d->why, sizeof(d->why), di < 0 ? "no dynamic table" : "dynamic table not stored");
        goto out;
    }
    if (!seg[di].plain) {
        snprintf(d->why, sizeof(d->why), "encrypted or compressed (not a fake-signed file)");
        goto out;
    }
    size_t dn = seg[di].flen < DYN_MAX ? (size_t)seg[di].flen : DYN_MAX;
    dn -= dn % 16;
    dyn = malloc(dn ? dn : 1);
    if (!dyn || !pread_all(fd, dyn, dn, seg[di].foff)) {
        snprintf(d->why, sizeof(d->why), "dynamic table unreadable");
        goto out;
    }
    uint64_t str_va = 0, str_sz = 0, sym_va = 0, hash_va = 0;
    bool ps4 = false;
    for (size_t k = 0; k + 16 <= dn; k += 16) {
        uint64_t t = u64(dyn + k), v = u64(dyn + k + 8);
        if (t == 0) break;
        if (t == 5) str_va = v;
        if (t == 10) str_sz = v;
        if (t == 6) sym_va = v;
        if (t == 4) hash_va = v;
        if (t == 0x6100000F || t == 0x61000035) ps4 = true;   /* PS4 dynlib data tags */
    }
    if (!str_va || !sym_va || !str_sz || str_sz > STR_MAX) {
        snprintf(d->why, sizeof(d->why), ps4 ? "PS4 module format (not read)" : "no symbol tables");
        goto out;
    }
    bool enc = false;
    int64_t sfo = va_file(seg, ns, str_va, str_sz, &enc);
    if (sfo < 0) {
        snprintf(d->why, sizeof(d->why), enc ? "encrypted or compressed (not a fake-signed file)" : "string table not stored");
        goto out;
    }
    str = malloc((size_t)str_sz + 1);
    if (!str || !pread_all(fd, str, (size_t)str_sz, sfo)) {
        snprintf(d->why, sizeof(d->why), "string table unreadable");
        goto out;
    }
    str[str_sz] = '\0';

    /* symbol count: the hash table's nchain, else up to the end of the symbol table's segment */
    uint64_t nsym = 0;
    unsigned char hh[8];
    int64_t hfo = hash_va ? va_file(seg, ns, hash_va, 8, &enc) : -1;
    if (hfo >= 0 && pread_all(fd, hh, 8, hfo)) {
        nsym = u32(hh + 4);
    } else {
        for (int i = 0; i < ns; i++) {
            if (seg[i].type == 1 && sym_va >= seg[i].va && sym_va < seg[i].va + seg[i].fsz) {
                nsym = (seg[i].va + seg[i].fsz - sym_va) / 24;
            }
        }
    }
    if (!nsym || nsym > SYM_MAX) {
        snprintf(d->why, sizeof(d->why), "symbol table size unknown");
        goto out;
    }
    int64_t yfo = va_file(seg, ns, sym_va, nsym * 24, &enc);
    sym = yfo >= 0 ? malloc((size_t)nsym * 24) : NULL;
    if (!sym || !pread_all(fd, sym, (size_t)nsym * 24, yfo)) {
        snprintf(d->why, sizeof(d->why), "symbol table unreadable");
        goto out;
    }

    /* names of modules and libraries, by id */
    explib = calloc(ID_MAX, sizeof(bool));
    implib = calloc(ID_MAX, sizeof(bool));
    if (!explib || !implib) goto out;
    int maxmod = -1, maxlib = -1;
    for (size_t k = 0; k + 16 <= dn; k += 16) {
        uint64_t t = u64(dyn + k), v = u64(dyn + k + 8);
        if (t == 0) break;
        int id = (int)(v >> 48);
        if ((t == 0x61000045 || t == 0x61000043) && id < ID_MAX && id > maxmod) maxmod = id;
        if ((t == 0x61000049 || t == 0x61000047) && id < ID_MAX && id > maxlib) maxlib = id;
    }
    d->nmods = maxmod + 1;
    d->nlibs = maxlib + 1;
    d->mods = calloc((size_t)(d->nmods ? d->nmods : 1), sizeof(d->mods[0]));
    d->libs = calloc((size_t)(d->nlibs ? d->nlibs : 1), sizeof(d->libs[0]));
    if (!d->mods || !d->libs) goto out;
    for (size_t k = 0; k + 16 <= dn; k += 16) {
        uint64_t t = u64(dyn + k), v = u64(dyn + k + 8);
        if (t == 0) break;
        uint32_t so = (uint32_t)v;
        int id = (int)(v >> 48);
        if (so >= str_sz || id >= ID_MAX) continue;
        const char *s = str + so;
        if (t == 0x61000043) {
            snprintf(d->module, sizeof(d->module), "%s", s);
            if (id < d->nmods) snprintf(d->mods[id], sizeof(d->mods[0]), "%s", s);
        } else if (t == 0x61000045 && id < d->nmods) {
            snprintf(d->mods[id], sizeof(d->mods[0]), "%s", s);
        } else if (t == 0x61000049 && id < d->nlibs) {
            snprintf(d->libs[id], sizeof(d->libs[0]), "%s", s);
            implib[id] = true;
        } else if (t == 0x61000047 && id < d->nlibs) {
            snprintf(d->libs[id], sizeof(d->libs[0]), "%s", s);
            explib[id] = true;
        }
    }

    d->imp = calloc((size_t)nsym, sizeof(d->imp[0]));
    d->exp = calloc((size_t)nsym, sizeof(d->exp[0]));
    if (!d->imp || !d->exp) goto out;
    for (uint64_t i = 1; i < nsym; i++) {
        const unsigned char *y = sym + i * 24;
        uint32_t nm = u32(y);
        uint16_t shn = u16(y + 6);
        if (nm >= str_sz) continue;
        const char *n = str + nm;
        const char *h1 = strchr(n, '#');
        if (!h1 || h1 - n != 11) continue;
        const char *h2 = strchr(h1 + 1, '#');
        if (!h2) continue;
        int lib = b64id(h1 + 1, (size_t)(h2 - h1 - 1));
        int mod = b64id(h2 + 1, strlen(h2 + 1));
        if (lib < 0 || mod < 0) continue;
        if (implib[lib]) {
            kl_imp_t *e = &d->imp[d->nimp++];
            memcpy(e->nid, n, 11);
            e->nid[11] = '\0';
            e->lib = (uint16_t)lib;
            e->mod = (uint16_t)mod;
        } else if (explib[lib] && mod == 0 && shn != 0) {
            memcpy(d->exp[d->nexp], n, 11);
            d->exp[d->nexp][11] = '\0';
            d->nexp++;
        }
    }
    qsort(d->exp, (size_t)d->nexp, sizeof(d->exp[0]), cmp_nid);
    int u = 0;
    for (int i = 0; i < d->nexp; i++) {
        if (!u || memcmp(d->exp[u - 1], d->exp[i], 11)) memcpy(d->exp[u++], d->exp[i], 12);
    }
    d->nexp = u;
    rc = 0;
out:
    if (rc != 0) kl_dyn_free(d);
    if (fd >= 0) close(fd);
    free(hdr);
    free(dyn);
    free(str);
    free(sym);
    free(explib);
    free(implib);
    return rc;
}
