/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE. */
/* Link-time stand-in for libkernel: gives the linker the NID-named symbols LocusPocus imports
 * and the DT_NEEDED name "libkernel.prx". Never shipped. */
#define F(name, nid) __attribute__((dllexport)) void name(void) __asm__(nid "#A#B"); void name(void) {}
F(k_open,   "1G3lF1Gg1k8")
F(k_close,  "UK2Tl2DWUns")
F(k_dents,  "j2AIqSqJP0w")
F(k_fstat,  "kBwCPsYX-m4")
F(k_stat,   "eV9wAD2riIA")
F(k_pread,  "+r3rMFwItV4")
F(k_dbgout, "9JYNqN6jAKI")
