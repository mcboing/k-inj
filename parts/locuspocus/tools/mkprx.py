#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE.
"""LocusPocus: turn an lld-built shared object into a PS5 PRX (plain ELF) like Sony-built libraries.

  python3 -I mkprx.py IN.so OUT.sprx --module libScePlayGo --import-module libkernel

Expects the link to have been made with -soname=<module> and -rpath=<import module> (those two
strings are reused for Sony's module/library tags), --hash-style=sysv, and tools/prx.ld (which
leaves room after .dynamic). Writes, in the reference library's order:
  0x61000045 needed module   (id 1, version 1.1)   0x61000049 import library (id 0, version 0.1)
  0x61000019 import lib attr (9)                    0x61000043 module info    (version 1.1)
  0x61000011 module attr (0)                        0x61000041 original file name
  0x61000047 export library  (id 3, version 0.1)   0x61000017 export lib attr (1)
  then the standard tags, zero init/fini arrays, 0x6100003f symtab size, 0x6100003d hash size.
Sets e_type 0xfe18 (PRX), EI_OSABI 9 (FreeBSD), EI_ABIVERSION 2, e_entry 0.
"""
import argparse
import struct
import sys

DT_NULL, DT_NEEDED, DT_HASH, DT_STRTAB, DT_SYMTAB = 0, 1, 4, 5, 6
DT_SONAME, DT_RPATH, DT_RUNPATH, DT_FLAGS = 14, 15, 29, 30
DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ = 25, 26, 27, 28
DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ = 32, 33
PT_LOAD, PT_DYNAMIC = 1, 2


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--module", required=True)
    ap.add_argument("--import-module", required=True)
    ap.add_argument("--label", default="", help="name written in SCE_VERSION, e.g. LocusPocus")
    ap.add_argument("--build-path", default="", help="path in the SCE_COMMENT record; k-inj shows "
                    "'<project>/out/<config>/<file>' as 'project / config' (e.g. LocusPocus/out/0.1.0/libScePlayGo.prx)")
    a = ap.parse_args()

    d = bytearray(open(a.inp, "rb").read())
    if d[:4] != b"\x7fELF" or d[4] != 2:
        sys.exit("not an ELF64 file")
    e_phoff, = struct.unpack_from("<Q", d, 32)
    e_shoff, = struct.unpack_from("<Q", d, 40)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", d, 54)
    phs = [list(struct.unpack_from("<IIQQQQQQ", d, e_phoff + i * e_phentsize)) for i in range(e_phnum)]

    def v2o(va):
        for p in phs:
            if p[0] == PT_LOAD and p[3] <= va < p[3] + p[5]:
                return p[2] + va - p[3]
        raise SystemExit("address %#x not in any LOAD segment" % va)

    dynph = next(p for p in phs if p[0] == PT_DYNAMIC)
    dyn_off = dynph[2]
    # room: up to the end of the LOAD segment that holds .dynamic
    holder = next(p for p in phs if p[0] == PT_LOAD and p[2] <= dyn_off < p[2] + p[5])
    room_end = holder[2] + holder[5]

    tags = []
    o = dyn_off
    while True:
        t, v = struct.unpack_from("<qQ", d, o)
        o += 16
        if t == DT_NULL:
            break
        tags.append((t, v))
    T = {}
    for t, v in tags:
        T.setdefault(t, []).append(v)

    strtab = v2o(T[DT_STRTAB][0])

    def s(off):
        e = d.index(b"\0", strtab + off)
        return d[strtab + off:e].decode()

    if DT_SONAME not in T or s(T[DT_SONAME][0]) != a.module:
        sys.exit("link with -soname=%s" % a.module)
    rp = T.get(DT_RUNPATH, T.get(DT_RPATH))
    if not rp or s(rp[0]) != a.import_module:
        sys.exit("link with -rpath=%s" % a.import_module)
    if DT_HASH not in T:
        sys.exit("link with --hash-style=sysv")
    mod_off = T[DT_SONAME][0]
    imp_off = rp[0]

    # add the original file name ("<module>.prx") in the room tools/prx.ld leaves after .dynstr
    strsz = T[10][0]
    fname = (a.module + ".prx").encode() + b"\0"
    pad = None
    shstr_off0 = struct.unpack_from("<Q", d, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    for i in range(e_shnum):
        nm, typ, flg, addr, off, size = struct.unpack_from("<IIQQQQ", d, e_shoff + i * e_shentsize)
        e = d.index(b"\0", shstr_off0 + nm)
        if d[shstr_off0 + nm:e] == b".dynstrpad":
            pad = (off, size)
    if not pad or pad[0] != strtab + strsz or pad[1] < len(fname):
        sys.exit("tools/prx.ld must put .dynstrpad right after .dynstr")
    fname_off = strsz
    d[strtab + strsz:strtab + strsz + len(fname)] = fname
    tags = [(t, (strsz + len(fname)) if t == 10 else v) for t, v in tags]

    # sizes Sony's loader reads from its own tags
    sh = {}
    shstr_off = struct.unpack_from("<Q", d, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    for i in range(e_shnum):
        nm, typ, flg, addr, off, size = struct.unpack_from("<IIQQQQ", d, e_shoff + i * e_shentsize)
        e = d.index(b"\0", shstr_off + nm)
        sh[d[shstr_off + nm:e].decode()] = (addr, off, size)
    symtab_size = sh[".dynsym"][2]
    hash_size = sh[".hash"][2]

    # check the symbol names follow the NID scheme
    exports, imports = [], []
    for k in range(symtab_size // 24):
        nm, info, other, shndx, val, size = struct.unpack_from("<IBBHQQ", d, sh[".dynsym"][1] + k * 24)
        if not nm:
            continue
        name = s(nm)
        if shndx == 0:
            imports.append(name)
        else:
            exports.append(name)
    bad = [n for n in exports if not n.endswith("#D#A")] + [n for n in imports if not n.endswith("#A#B")]
    if bad:
        sys.exit("symbols outside the NID scheme: %s" % ", ".join(bad))

    # Rebuild the SysV hash table the way Sony's linker does: each symbol is keyed by the ELF hash
    # of "<NID>#<library name>#<module name>" (the real names, not the "#D#A" letters stored in
    # the symbol). Checked on a Sony-built libScePlayGo: all 24 exports sit in exactly those
    # buckets; lld's hash of the stored name put none of them there.
    def elfhash(b):
        h = 0
        for c in b:
            h = (h << 4) + c
            g = h & 0xF0000000
            if g:
                h ^= g >> 24
            h &= ~g
        return h & 0xFFFFFFFF
    lib_names = {"A": a.import_module, "D": a.module}      # library ids: 0 = import, 3 = export
    mod_names = {"A": a.module, "B": a.import_module}      # module ids: 0 = this module, 1 = import
    hoff = v2o(T[DT_HASH][0])
    nbucket, nchain = struct.unpack_from("<II", d, hoff)
    nsym = symtab_size // 24
    if nchain != nsym:
        sys.exit("unexpected hash table: nchain %d, symbols %d" % (nchain, nsym))
    buckets = [0] * nbucket
    chains = [0] * nchain
    for k in range(nsym - 1, 0, -1):          # insert in reverse so chains run in symbol order
        nm = struct.unpack_from("<I", d, sh[".dynsym"][1] + k * 24)[0]
        nid, lib, mod = s(nm).split("#")
        key = ("%s#%s#%s" % (nid, lib_names[lib], mod_names[mod])).encode()
        b = elfhash(key) % nbucket
        chains[k] = buckets[b]
        buckets[b] = k
    struct.pack_into("<II%dI%dI" % (nbucket, nchain), d, hoff, nbucket, nchain, *(buckets + chains))

    new = []
    for t, v in tags:                       # DT_NEEDED first, as in the reference
        if t == DT_NEEDED:
            new.append((t, v))
    new += [
        (0x61000045, (1 << 48) | (0x0101 << 32) | imp_off),
        (0x61000049, (0 << 48) | (0x0001 << 32) | imp_off),
        (0x61000019, (0 << 48) | 9),
        (0x61000043, (0x0101 << 32) | mod_off),
        (0x61000011, 0),
        (0x61000041, fname_off),
        (0x61000047, (3 << 48) | (0x0001 << 32) | mod_off),
        (0x61000017, (3 << 48) | 1),
    ]
    skip = {DT_NEEDED, DT_SONAME, DT_RPATH, DT_RUNPATH, DT_FLAGS}
    new += [(t, v) for t, v in tags if t not in skip]
    for t in (DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ):
        if t not in T:
            new.append((t, 0))
    new += [(0x6100003F, symtab_size), (0x6100003D, hash_size), (DT_NULL, 0)]

    size = len(new) * 16
    if dyn_off + size > room_end:
        sys.exit("not enough room after .dynamic: need %d bytes, have %d" % (size, room_end - dyn_off))
    for i, (t, v) in enumerate(new):
        struct.pack_into("<qQ", d, dyn_off + i * 16, t, v)
    dynph[5] = dynph[6] = size
    # the reference's table segment ends exactly at the end of .dynamic: drop the unused room
    for p in phs:
        if p[0] == PT_LOAD and p[2] <= dyn_off < p[2] + p[5]:
            p[5] = p[6] = dyn_off + size - p[2]
    # an empty PT_TLS sits right after the module parameter block, as in the reference
    param = next((p for p in phs if p[0] == 0x61000002), None)
    for p in phs:
        if p[0] == 7 and p[6] == 0 and param:   # PT_TLS, empty
            p[2] = param[2] + param[5]
            p[3] = p[4] = param[3] + param[5]
            p[7] = 1
    # file-only headers, filled like the reference: SCE_COMMENT (a PATH record), SCE_VERSION
    # (toolchain component table), a second NOTE of 0x18 bytes. All flags 0, address 0.
    import os
    name = (a.build_path or (a.module + ".prx")).encode() + b"\0"
    padded = name + b"\0" * (-len(name) % 4)
    comment = b"PATH" + struct.pack("<II", 4 + len(padded), len(name)) + padded
    # SCE_VERSION: our own component table in the record format Sony's toolchain writes:
    #   00 00 <len> 00 | 08 <name>: <8 bytes> <8 bytes>   (len = record size - 4)
    # The two 8-byte fields are copied from Sony records (02 00 00 09 00 00 00 01); their meaning
    # is not known. One record, naming this module.
    def version_record(name):
        body = b"\x08" + name.encode() + b":" + bytes.fromhex("0200000900000001") * 2
        return bytes([0, 0, len(body), 0]) + body
    version = version_record(a.module.replace("libSce", "") + "-" + a.label if a.label else a.module)
    def append(blob, al):
        d.extend(b"\0" * (-len(d) % al))
        o = len(d)
        d.extend(blob)
        return o
    for p in phs:
        if p[0] == 0x6FFFFF00 and p[5] == 0:
            p[1:8] = [0, append(comment, 0x10), 0, 0, len(comment), 0, 0x10]
        elif p[0] == 0x6FFFFF01 and p[5] == 0:
            p[1:8] = [0, append(version, 1), 0, 0, len(version), len(version), 1]
        elif p[0] == 4 and p[5] == 0:
            p[1:8] = [0, append(b"\0" * 0x18, 4), 0, 0, 0x18, 0, 4]
    for i, p in enumerate(phs):
        struct.pack_into("<IIQQQQQQ", d, e_phoff + i * e_phentsize, *p)

    d[7] = 9                                 # EI_OSABI FreeBSD
    d[8] = 2                                 # EI_ABIVERSION
    struct.pack_into("<H", d, 16, 0xFE18)    # e_type: PRX
    struct.pack_into("<Q", d, 24, 0)         # e_entry
    open(a.out, "wb").write(d)
    print("%s: module %s, %d exports, %d imports from %s, %d dynamic tags" % (
        a.out, a.module, len(exports), len(imports), a.import_module, len(new)))


if __name__ == "__main__":
    main()
