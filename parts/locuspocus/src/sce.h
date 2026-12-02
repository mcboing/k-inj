/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE. */
/* LocusPocus: the few libkernel functions we import, bound to their NIDs.
 * Naming scheme (same as Sony-built libraries): "<NID>#<import lib id>#<module id>",
 * here libkernel = import library 0 ('A'), needed module 1 ('B'). mkprx.py writes the
 * matching DT_SCE tables. In the host test build (LP_HOST) these map to POSIX calls.
 */
#ifndef LP_SCE_H
#define LP_SCE_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>

void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

#ifndef LP_HOST
#define LP_IMPORT(nid) __asm__(nid "#A#B")
int sceKernelOpen(const char *path, int flags, int mode) LP_IMPORT("1G3lF1Gg1k8");
int sceKernelClose(int fd) LP_IMPORT("UK2Tl2DWUns");
int sceKernelGetdents(int fd, char *buf, int nbytes) LP_IMPORT("j2AIqSqJP0w");
int sceKernelFstat(int fd, struct stat *sb) LP_IMPORT("kBwCPsYX-m4");
int sceKernelStat(const char *path, struct stat *sb) LP_IMPORT("eV9wAD2riIA");
ssize_t sceKernelPread(int fd, void *buf, size_t n, off_t off) LP_IMPORT("+r3rMFwItV4");
int sceKernelDebugOutText(int channel, const char *text) LP_IMPORT("9JYNqN6jAKI");
#define LP_EXPORT(nid) __attribute__((dllexport)) __asm__(nid "#D#A")
#else
int sceKernelOpen(const char *path, int flags, int mode);
int sceKernelClose(int fd);
int sceKernelGetdents(int fd, char *buf, int nbytes);
int sceKernelFstat(int fd, struct stat *sb);
int sceKernelStat(const char *path, struct stat *sb);
ssize_t sceKernelPread(int fd, void *buf, size_t n, off_t off);
int sceKernelDebugOutText(int channel, const char *text);
#define LP_EXPORT(nid) __attribute__((visibility("default")))
#endif

#endif
