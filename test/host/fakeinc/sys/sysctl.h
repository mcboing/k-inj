/* Host-only stand-in so measure.c compiles on Linux for the klog parser test. */
#pragma once
#include <stddef.h>
#define CTL_KERN 1
#define KERN_PROC 14
#define KERN_PROC_PROC 8
#define KERN_PROC_PID 1
#define KERN_PROC_INC_THREAD 0x10
static inline int sysctl(const int *m, unsigned n, void *o, size_t *ol, const void *ni, size_t nl) { (void)m; (void)n; (void)o; (void)ol; (void)ni; (void)nl; return -1; }
static inline int sysctlbyname(const char *n, void *o, size_t *ol, const void *ni, size_t nl) { (void)n; (void)o; (void)ol; (void)ni; (void)nl; return -1; }
