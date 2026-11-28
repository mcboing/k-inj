/* k-inj: the modules a running process has loaded, and what a loaded module exports.
 *
 * Read from the kernel's own list (proc->p_dynlib, a chain of loaded objects with their path and
 * symbol tables), with the payload SDK's kernel_copyout. The offsets are the SDK's (crt/kernel.c and
 * crt/kernel.h, used by every payload's own loader on this firmware). Read-only: nothing here
 * changes another process. Every kernel pointer is checked before it is followed, and every walk is
 * bounded, so a process that exits mid-walk ends the walk instead of following freed memory far.
 *
 * Also: loading a console library into k-inj itself WITHOUT starting it (the raw sprx_load system
 * call maps and links a module; module_start runs only from sceKernelStartModule), to read the
 * console copy's exports. Used only when asked from the page.
 *
 * Console only (the host test build has test/host/procmods_stub.c). GPL-3.0-or-later, see LICENSE. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#include "kl.h"

#define P_DYNLIB      0x3e8      /* struct proc -> dynlib (SDK crt/kernel.c) */
#define MAX_OBJS      1024
#define SYS_SPRX_LOAD   594
#define SYS_SPRX_UNLOAD 595

/* From the payload SDK (crt/kernel.h, GPL-3.0-or-later): a loaded object in kernel memory. */
typedef struct {
    unsigned long next;
    unsigned long path;
    unsigned long unknown0[2];
    unsigned int  refcount;
    unsigned long handle;
    unsigned long mapbase;
    unsigned long mapsize;
    unsigned long textsize;
    unsigned long database;
    unsigned long datasize;
    unsigned long unknown1;
    unsigned long unknown1size;
    unsigned long entry;
    unsigned long unknown2;
    unsigned long vaddrbase;
    unsigned int  tlsindex;
    unsigned long tlsinit;
    unsigned long tlsinitsize;
    unsigned long tlssize;
    unsigned long tlsoffset;
    unsigned long tlsalign;
    unsigned long pltgot;
    unsigned long unknown3[6];
    unsigned long init;
    unsigned long fini;
    unsigned long eh_frame_hdr;
    unsigned long eh_frame_hdr_size;
    unsigned long eh_frame;
    unsigned long eh_frame_size;
    int           status;
    int           flags;
    unsigned long unknown4[5];
    unsigned long dynsec;
    unsigned long unknown5[6];
} kobj_t;

/* From the payload SDK (crt/kernel.h): a module's sections in kernel memory. Field for field, so the
 * offsets match (symtab is at +40, after the list link, sysvec, refcount and size). */
typedef struct {
    struct {
        unsigned long le_next;
        unsigned long le_prev;
    } list_entry;
    unsigned long sysvec;
    unsigned int  refcount;
    unsigned long size;
    unsigned long symtab;
    unsigned long symtabsize;
    unsigned long strtab;
    unsigned long strtabsize;
    unsigned long pltrela;
    unsigned long pltrelasize;
    unsigned long rela;
    unsigned long relasize;
    unsigned long hash;
    unsigned long hashsize;
    unsigned long dynamic;
    unsigned long dynamicsize;
    unsigned long sce_comment;
    unsigned long sce_commentsize;
    unsigned long sce_dynlib;
    unsigned long sce_dynlibsize;
    unsigned long unknown1;
    unsigned long unknown1size;
    unsigned long buckets;
    unsigned long bucketssize;
    unsigned int  nbuckets;
    unsigned long chains;
    unsigned long chainssize;
    unsigned int  nchains;
    unsigned long unknown2[7];
} kdynsec_t;

_Static_assert(__builtin_offsetof(kdynsec_t, symtab) == 40, "dynsec layout must match the SDK");
_Static_assert(__builtin_offsetof(kobj_t, handle) == 40, "obj layout must match the SDK");

static bool kptr(unsigned long a) {
    return a >= 0xffff800000000000UL && a < 0xfffffffffffff000UL;
}

static bool kread(unsigned long a, void *buf, size_t n) {
    return kptr(a) && kernel_copyout((intptr_t)a, buf, n) == 0;
}

/* The first object of pid's chain; 0 when none or unreadable. */
static unsigned long first_obj(pid_t pid) {
    intptr_t proc = kernel_get_proc(pid);
    unsigned long dl = 0, o = 0;
    if (!proc || !kread((unsigned long)proc + P_DYNLIB, &dl, sizeof(dl)) || !kread(dl, &o, sizeof(o))) {
        return 0;
    }
    return o;
}

int kl_proc_modules(pid_t pid, kl_pmod_t *out, int max) {
    unsigned long o = first_obj(pid);
    if (!o) {
        errno = ESRCH;
        return -1;
    }
    int n = 0;
    for (int guard = 0; o && guard < MAX_OBJS && n < max; guard++) {
        unsigned long next = 0, path = 0, handle = 0;
        if (!kread(o + __builtin_offsetof(kobj_t, next), &next, sizeof(next)) ||
            !kread(o + __builtin_offsetof(kobj_t, path), &path, sizeof(path)) ||
            !kread(o + __builtin_offsetof(kobj_t, handle), &handle, sizeof(handle))) {
            break;
        }
        char p[sizeof(out[0].path)];
        if (kread(path, p, sizeof(p))) {
            p[sizeof(p) - 1] = '\0';
            snprintf(out[n].path, sizeof(out[n].path), "%s", p);
            out[n].handle = (unsigned)handle;
            n++;
        }
        if (next && !kptr(next)) {
            break;
        }
        o = next;
    }
    return n;
}

static int cmp_nid(const void *a, const void *b) { return memcmp(a, b, 11); }

int kl_proc_exports(pid_t pid, unsigned handle, char (**nids)[12], int *count) {
    *nids = NULL;
    *count = 0;
    unsigned long o = first_obj(pid);
    for (int guard = 0; o && guard < MAX_OBJS; guard++) {
        unsigned long h = 0, next = 0;
        if (!kread(o + __builtin_offsetof(kobj_t, handle), &h, sizeof(h)) ||
            !kread(o + __builtin_offsetof(kobj_t, next), &next, sizeof(next))) {
            return -1;
        }
        if ((unsigned)h == handle) {
            break;
        }
        o = next && kptr(next) ? next : 0;
    }
    unsigned long ds = 0;
    kdynsec_t sec;
    if (!o) {
        kl_log(NULL, "exports: handle %u not found in pid %d", handle, (int)pid);
        errno = ENOENT;
        return -1;
    }
    if (!kread(o + __builtin_offsetof(kobj_t, dynsec), &ds, sizeof(ds)) || !kread(ds, &sec, sizeof(sec))) {
        kl_log(NULL, "exports: section table of handle %u in pid %d unreadable (at 0x%lx)", handle, (int)pid, ds);
        errno = EIO;
        return -1;
    }
    if (sec.symtabsize == 0 || sec.symtabsize > 64UL * 1024 * 1024 || sec.strtabsize == 0 ||
        sec.strtabsize > 64UL * 1024 * 1024 || !kptr(sec.symtab) || !kptr(sec.strtab)) {
        kl_log(NULL, "exports: handle %u in pid %d: odd tables (symtab 0x%lx size %lu, strtab 0x%lx size %lu)",
               handle, (int)pid, sec.symtab, sec.symtabsize, sec.strtab, sec.strtabsize);
        errno = ERANGE;
        return -1;
    }
    unsigned char *sym = malloc(sec.symtabsize);
    char *str = malloc(sec.strtabsize + 1);
    size_t nsym = sec.symtabsize / 24;
    char (*v)[12] = calloc(nsym ? nsym : 1, sizeof(*v));
    if (!sym || !str || !v || !kread(sec.symtab, sym, sec.symtabsize) || !kread(sec.strtab, str, sec.strtabsize)) {
        free(sym);
        free(str);
        free(v);
        errno = EIO;
        return -1;
    }
    str[sec.strtabsize] = '\0';
    int n = 0;
    for (size_t i = 1; i < nsym; i++) {
        uint32_t nm;
        uint64_t val;
        memcpy(&nm, sym + i * 24, 4);
        memcpy(&val, sym + i * 24 + 8, 8);
        if (!val || nm >= sec.strtabsize) {
            continue;
        }
        const char *s = str + nm;
        const char *h1 = strchr(s, '#');
        /* an export: "NID#lib#A" (module A = itself), or a bare 11-character NID */
        bool exp = false;
        if (h1 && h1 - s == 11) {
            const char *h2 = strchr(h1 + 1, '#');
            exp = h2 && !strcmp(h2 + 1, "A");
        } else if (!h1 && strlen(s) == 11) {
            exp = true;
        }
        if (exp) {
            memcpy(v[n], s, 11);
            v[n][11] = '\0';
            n++;
        }
    }
    free(sym);
    free(str);
    qsort(v, (size_t)n, sizeof(*v), cmp_nid);
    int u = 0;
    for (int i = 0; i < n; i++) {
        if (!u || memcmp(v[u - 1], v[i], 11)) {
            memcpy(v[u++], v[i], 12);
        }
    }
    *nids = v;
    *count = u;
    return 0;
}

int kl_all_pids(pid_t *out, int max) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) {
        return -1;
    }
    len += len / 4;
    unsigned char *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    int n = 0;
    for (size_t off = 0; off + KINFO_PID_OFFSET + 4 <= len && n < max;) {
        int size;
        memcpy(&size, buf + off, 4);
        if (size < KINFO_PID_OFFSET + 4 || off + (size_t)size > len) {
            break;
        }
        pid_t p;
        memcpy(&p, buf + off + KINFO_PID_OFFSET, sizeof(p));
        out[n++] = p;
        off += (size_t)size;
    }
    free(buf);
    return n;
}

int kl_sys_load(const char *path, unsigned *handle) {
    int h = -1;
    long rc = syscall(SYS_SPRX_LOAD, path, 0, &h, 0);
    if (rc != 0 || h < 0) {
        if (rc > 0) errno = (int)rc;
        return -1;
    }
    *handle = (unsigned)h;
    return 0;
}

int kl_sys_unload(unsigned handle) {
    return syscall(SYS_SPRX_UNLOAD, (int)handle) == 0 ? 0 : -1;
}
