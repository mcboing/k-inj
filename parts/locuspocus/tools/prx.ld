/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE. */
/* LocusPocus: segment layout copied from a Sony-built replacement library (libScePlayGo, pgo_stub):
 * execute-only code, read-only data (+ unwind tables), RW data with the module parameter block
 * (RELRO, empty TLS), RW .data/.bss, then the dynamic-linking tables in a LOAD segment with no
 * access flags. 16 KiB pages.
 * The game's loader builds "per-file info" from the special program headers: without
 * PT_GNU_EH_FRAME / PT_TLS / PT_GNU_RELRO it refused the library ("Acquiring PerFileInfo fails 8"),
 * while the reference (which has them) loaded. */
PHDRS {
    text     PT_LOAD FLAGS(1);
    rodata   PT_LOAD FLAGS(4);
    relro    PT_LOAD FLAGS(6);
    gnurelro PT_GNU_RELRO FLAGS(4);
    data     PT_LOAD FLAGS(6);
    param    0x61000002 FLAGS(4);
    dynamic  PT_DYNAMIC FLAGS(6);
    tls      PT_TLS FLAGS(4);
    ehframe  PT_GNU_EH_FRAME FLAGS(4);
    dynlib   PT_LOAD FLAGS(0);
    /* bisection 2026-11-30: the reference without these four failed exactly like our builds
     * (preprocess_dt_entries / "Acquiring PerFileInfo fails 8"); mkprx.py fills comment,
     * version and note2, the linker fills note (GNU build-id, just before .dynamic) */
    comment  0x6fffff00 FLAGS(0);
    version  0x6fffff01 FLAGS(0);
    note     PT_NOTE FLAGS(0);
    note2    PT_NOTE FLAGS(0);
}

SECTIONS {
    . = 0;
    .text    : { *(.text .text.*) } :text
    .plt     : { *(.plt .plt.*) } :text

    . = ALIGN(0x4000);
    .eh_frame_hdr : { *(.eh_frame_hdr) } :rodata :ehframe
    .eh_frame     : { KEEP(*(.eh_frame)) } :rodata
    .rodata  : { *(.rodata .rodata.*) } :rodata

    . = ALIGN(0x4000);
    .sce_process_param : { KEEP(*(.sce_process_param)) } :relro :gnurelro :param
    .tdata   : { *(.tdata .tdata.*) } :relro :gnurelro :tls
    .got     : { *(.got) } :relro :gnurelro
    .got.plt : { *(.got.plt) } :relro :gnurelro

    . = ALIGN(0x4000);
    .data    : { *(.data .data.*) } :data
    .bss     : { *(.bss .bss.*) *(COMMON) } :data

    /* dynamic-linking tables: no access flags, starting exactly where .bss ends (no page
     * alignment), string table first, then symbols, JMPREL, RELA, hash, dynamic: the reference's
     * order. The loader reads this segment from the file ("per-file info"). */
    .dynstr  : { *(.dynstr) } :dynlib
    /* room for strings mkprx.py adds (original file name) */
    .dynstrpad : { BYTE(0); . += 0x7f; } :dynlib
    .dynsym  : { *(.dynsym) } :dynlib
    .rela.plt : { *(.rela.plt) } :dynlib
    .rela.dyn : { *(.rela.dyn) } :dynlib
    .hash    : { *(.hash) } :dynlib
    . = ALIGN(4);
    .note.gnu.build-id : { *(.note.gnu.build-id) } :dynlib :note
    . = ALIGN(8);
    .dynamic : { *(.dynamic) } :dynlib :dynamic
    /* room for the Sony tags mkprx.py appends after the last standard entry */
    .dynpad  : { BYTE(0); . = ALIGN(8); . += 0x180; } :dynlib

    /DISCARD/ : { *(.comment) *(.note.GNU-stack) *(.gnu.hash) }
}
