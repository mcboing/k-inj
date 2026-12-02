#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE.
"""LocusPocus: wrap a PS5 PRX (plain ELF) in a fake-signed SELF, laid out like the emulator
libraries k-inj bundles (magic 4F 15 3D 1D, unencrypted, uncompressed, zero digests).

  python3 -I mkself.py IN.prx OUT.sprx

Layout (checked against a Sony-toolchain fake SELF, 2026-11-30):
  0x00  header: magic, version 0, mode 1, endian 1, attr 0x12, key type 0x101,
        header size, metadata size, file size, entry count, flags 0x22
  0x20  entries, two per LOAD segment: a 32-byte digest entry (props 0x10004, points at the next
        entry) and the data entry (props 0x2804: signed, blocked, 16 KiB blocks; bits 20+ = the
        program header index)
        ELF header + program headers (copied; section headers dropped)
        extended info 0x40: program authority ID 0x3100000000000002, program type 1 (fake),
        app version 0, firmware version 0, SHA-256 of the ELF
        control block 0x30: type 3, rest zero
        metadata, all zero: entries*0x50 + 0x150 bytes
        segment data (digests first), each at 16-byte alignment
"""
import hashlib
import struct
import sys

PT_LOAD = 1


def align(x, a):
    return (x + a - 1) & ~(a - 1)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    elf = open(sys.argv[1], "rb").read()
    if elf[:4] != b"\x7fELF" or struct.unpack_from("<H", elf, 16)[0] != 0xFE18:
        sys.exit("input must be a PS5 PRX ELF (e_type 0xfe18): run mkprx.py first")
    e_phoff, = struct.unpack_from("<Q", elf, 32)
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 54)
    phs = [struct.unpack_from("<IIQQQQQQ", elf, e_phoff + i * e_phentsize) for i in range(e_phnum)]
    # LOAD segments and SCE_COMMENT get entries (as in the reference); SCE_VERSION goes after the
    # SELF body (file size excludes it), also as in the reference
    loads = [(i, p) for i, p in enumerate(phs) if p[0] in (PT_LOAD, 0x6FFFFF00) and p[5] > 0]
    version = next((elf[p[2]:p[2] + p[5]] for p in phs if p[0] == 0x6FFFFF01 and p[5] > 0), b"")

    n = 2 * len(loads)
    header_size = align(0x20 + n * 0x20 + 0x40 + e_phnum * 0x38, 0x10) + 0x40 + 0x30
    meta_size = n * 0x50 + 0x150

    # data: digest (32 zero bytes) then segment bytes, for each LOAD
    entries, blobs = [], []
    off = header_size + meta_size
    for k, (idx, p) in enumerate(loads):
        data_entry = 2 * k + 1
        entries.append(((data_entry << 20) | 0x10004, off, 0x20, 0x20))
        blobs.append((off, b"\0" * 0x20))
        off = align(off + 0x20, 0x10)
        seg = elf[p[2]:p[2] + p[5]]
        entries.append(((idx << 20) | 0x2804, off, len(seg), len(seg)))
        blobs.append((off, seg))
        off = align(off + len(seg), 0x10)
    file_size = off

    out = bytearray(file_size)
    struct.pack_into("<IBBBBIHHQHHI", out, 0, 0x1D3D154F, 0, 1, 1, 0x12, 0x101,
                     header_size, meta_size, file_size, n, 0x22, 0)
    for k, e in enumerate(entries):
        struct.pack_into("<QQQQ", out, 0x20 + k * 0x20, *e)
    eo = 0x20 + n * 0x20
    ehdr = bytearray(elf[:64])
    struct.pack_into("<Q", ehdr, 40, 0)              # e_shoff
    struct.pack_into("<HHH", ehdr, 58, 64, 0, 0)     # e_shentsize, e_shnum, e_shstrndx
    out[eo:eo + 64] = ehdr
    out[eo + 64:eo + 64 + e_phnum * 0x38] = elf[e_phoff:e_phoff + e_phnum * 0x38]
    xo = align(eo + 64 + e_phnum * 0x38, 0x10)
    struct.pack_into("<QQQQ", out, xo, 0x3100000000000002, 1, 0, 0)
    out[xo + 0x20:xo + 0x40] = hashlib.sha256(elf).digest()
    out[xo + 0x40] = 3                               # control block type 3
    for o, b in blobs:
        out[o:o + len(b)] = b
    out += version
    open(sys.argv[2], "wb").write(out)
    print("%s: fake SELF, %d entries for %d segments, header %#x, metadata %#x, %d bytes" % (
        sys.argv[2], n, len(loads), header_size, meta_size, file_size))


if __name__ == "__main__":
    main()
