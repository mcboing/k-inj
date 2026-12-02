#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 mcboing. LocusPocus, part of k-inj: see LICENSE and NOTICE.
"""Inspect a PS5 library (fake-signed SELF or plain ELF PRX) the way the game's loader sees it,
and optionally compare its structure with a reference library that is known to load.

  python3 -I prx_inspect.py FILE                 full report
  python3 -I prx_inspect.py FILE --ref REF       report + structural differences against REF
  python3 -I prx_inspect.py FILE --to-elf OUT    also write the plain ELF (segments at their offsets)

Checks what the PS5 loader is known to care about (proven 2026-11-30, see SKILL.md):
  SELF wrapper, program header set (incl. SCE_COMMENT / SCE_VERSION / NOTE), Sony dynamic tags,
  NID symbol names, export visibility, and whether exports sit in the hash buckets of
  ELF-hash("NID#<library name>#<module name>") (Sony's scheme).
Read-only. Run with python3 -I; pass untrusted files as arguments only.
"""
import argparse
import struct
import sys

B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
PT = {0: "NULL", 1: "LOAD", 2: "DYNAMIC", 4: "NOTE", 7: "TLS", 0x61000002: "SCE_PROCPARAM(module param)",
      0x61000001: "SCE_DYNLIBDATA", 0x61000010: "SCE_MODULE_PARAM", 0x6474E550: "GNU_EH_FRAME",
      0x6474E552: "GNU_RELRO", 0x6FFFFF00: "SCE_COMMENT", 0x6FFFFF01: "SCE_VERSION"}
DT = {1: "NEEDED", 2: "PLTRELSZ", 3: "PLTGOT", 4: "HASH", 5: "STRTAB", 6: "SYMTAB", 7: "RELA", 8: "RELASZ",
      9: "RELAENT", 10: "STRSZ", 11: "SYMENT", 12: "INIT", 13: "FINI", 14: "SONAME", 15: "RPATH", 20: "PLTREL",
      23: "JMPREL", 25: "INIT_ARRAY", 26: "FINI_ARRAY", 27: "INIT_ARRAYSZ", 28: "FINI_ARRAYSZ", 29: "RUNPATH",
      30: "FLAGS", 32: "PREINIT_ARRAY", 33: "PREINIT_ARRAYSZ", 0x6FFFFFF9: "RELACOUNT",
      0x61000011: "SCE_MODULE_ATTR", 0x61000017: "SCE_EXPORT_LIB_ATTR", 0x61000019: "SCE_IMPORT_LIB_ATTR",
      0x6100003D: "SCE_HASHSZ", 0x6100003F: "SCE_SYMTABSZ", 0x61000041: "SCE_ORIGINAL_FILENAME",
      0x61000043: "SCE_MODULE_INFO", 0x61000045: "SCE_NEEDED_MODULE", 0x61000047: "SCE_EXPORT_LIB",
      0x61000049: "SCE_IMPORT_LIB"}


def elfhash(b):
    h = 0
    for c in b:
        h = (h << 4) + c
        g = h & 0xF0000000
        if g:
            h ^= g >> 24
        h &= ~g
    return h & 0xFFFFFFFF


class Lib:
    def __init__(self, path):
        d = open(path, "rb").read()
        self.path, self.self_hdr, self.entries, self.tail = path, None, [], b""
        magic = struct.unpack_from("<I", d, 0)[0]
        if d[:4] == b"\x7fELF":
            self.kind, elf = "plain ELF", d
            self.seg_src = None
        elif magic in (0x1D3D154F, 0xEEF51454):
            self.kind = "SELF %08x" % magic
            h = struct.unpack_from("<IBBBBIHHQHHI", d, 0)
            self.self_hdr = dict(version=h[1], mode=h[2], endian=h[3], attr=h[4], key_type=h[5], header_size=h[6],
                                 meta_size=h[7], file_size=h[8], entries=h[9], flags=h[10])
            n = h[9]
            for i in range(n):
                props, off, fs, ms = struct.unpack_from("<QQQQ", d, 0x20 + i * 32)
                self.entries.append(dict(props=props, off=off, size=fs, seg=(props >> 20) & 0xFFF,
                                         blocked=(props >> 11) & 1, encrypted=(props >> 1) & 1,
                                         compressed=(props >> 3) & 1, digest=(props >> 16) & 1))
            eo = 0x20 + n * 32
            phoff = struct.unpack_from("<Q", d, eo + 32)[0]
            phnum = struct.unpack_from("<H", d, eo + 56)[0]
            phs = [struct.unpack_from("<IIQQQQQQ", d, eo + phoff + i * 56) for i in range(phnum)]
            size = max([p[2] + p[5] for p in phs] + [eo + 64 + phnum * 56])
            elf = bytearray(size)
            elf[0:64] = d[eo:eo + 64]
            elf[phoff:phoff + phnum * 56] = d[eo + phoff:eo + phoff + phnum * 56]
            for e in self.entries:
                if e["blocked"] and e["seg"] < len(phs):
                    p = phs[e["seg"]]
                    elf[p[2]:p[2] + e["size"]] = d[e["off"]:e["off"] + e["size"]]
            self.tail = d[h[8]:]
            ext = (eo + 64 + phnum * 56 + 15) & ~15
            self.ext = struct.unpack_from("<QQQQ", d, ext)
            for i, p in enumerate(phs):           # SCE_VERSION lives after the SELF body
                if p[0] == 0x6FFFFF01 and self.tail[:p[5]]:
                    elf[p[2]:p[2] + p[5]] = self.tail[:p[5]]
            elf = bytes(elf)
        else:
            sys.exit("%s: not a SELF or ELF (magic %08x)" % (path, magic))
        self.elf = elf
        self.e_type = struct.unpack_from("<H", elf, 16)[0]
        self.ident = elf[:16]
        phoff = struct.unpack_from("<Q", elf, 32)[0]
        phnum = struct.unpack_from("<H", elf, 56)[0]
        self.phs = [struct.unpack_from("<IIQQQQQQ", elf, phoff + i * 56) for i in range(phnum)]
        self._dynamic()

    def v2o(self, va):
        for p in self.phs:
            if p[0] == 1 and p[3] <= va < p[3] + p[5]:
                return p[2] + va - p[3]
        return None

    def _dynamic(self):
        self.tags, self.T = [], {}
        dyn = [p for p in self.phs if p[0] == 2]
        if not dyn:
            return
        o = dyn[0][2]
        while o + 16 <= len(self.elf):
            t, v = struct.unpack_from("<qQ", self.elf, o)
            o += 16
            t &= 0xFFFFFFFFFFFFFFFF
            if t == 0:
                break
            self.tags.append((t, v))
            self.T.setdefault(t, []).append(v)
        st = self.v2o(self.T[5][0]) if 5 in self.T else None
        self.str = lambda off: self.elf[st + off:self.elf.index(b"\0", st + off)].decode("latin1") if st is not None else "?"
        self.libs = {v >> 48: self.str(v & 0xFFFFFFFF) for t, v in self.tags if t in (0x61000047, 0x61000049)}
        self.mods = {v >> 48: self.str(v & 0xFFFFFFFF) for t, v in self.tags if t == 0x61000045}
        if 0x61000043 in self.T:
            self.mods[0] = self.str(self.T[0x61000043][0] & 0xFFFFFFFF)
        self.syms = []
        if 6 in self.T:
            so = self.v2o(self.T[6][0])
            n = (self.T.get(0x6100003F, [0])[0] // 24) or 0
            for k in range(n):
                nm, info, other, shndx, val, size = struct.unpack_from("<IBBHQQ", self.elf, so + k * 24)
                self.syms.append(dict(name=self.str(nm) if nm else "", info=info, other=other, shndx=shndx, value=val))

    def hash_check(self):
        if 4 not in self.T:
            return None
        ho = self.v2o(self.T[4][0])
        nb, nc = struct.unpack_from("<II", self.elf, ho)
        buckets = struct.unpack_from("<%dI" % nb, self.elf, ho + 8)
        chains = struct.unpack_from("<%dI" % nc, self.elf, ho + 8 + 4 * nb)
        where = {}
        for b in range(nb):
            k, guard = buckets[b], 0
            while k and guard < nc:
                where[k] = b
                k, guard = chains[k], guard + 1
        ok = bad = 0
        for i, s in enumerate(self.syms):
            if not s["shndx"] or "#" not in s["name"]:
                continue
            nid, l, m = s["name"].split("#")
            key = "%s#%s#%s" % (nid, self.libs.get(B64.index(l), "?"), self.mods.get(B64.index(m), "?"))
            if where.get(i) == elfhash(key.encode()) % nb:
                ok += 1
            else:
                bad += 1
        return nb, nc, ok, bad


def report(L):
    print("== %s: %s, e_type %#x, OSABI %d, ABIVERSION %d" % (L.path, L.kind, L.e_type, L.ident[7], L.ident[8]))
    if L.self_hdr:
        h = L.self_hdr
        print("SELF: mode %d endian %d attr %#x key type %#x flags %#x header %#x metadata %#x file size %#x, "
              "%d entries, %d bytes after the body" % (h["mode"], h["endian"], h["attr"], h["key_type"], h["flags"],
                                                        h["header_size"], h["meta_size"], h["file_size"], h["entries"], len(L.tail)))
        print("      ext: authority ID %#x, program type %d" % (L.ext[0], L.ext[1]))
        for i, e in enumerate(L.entries):
            print("  entry %2d props %#010x seg %2d %s%s%s size %#x" % (
                i, e["props"], e["seg"], "data" if e["blocked"] else "digest",
                " ENCRYPTED" if e["encrypted"] else "", " COMPRESSED" if e["compressed"] else "", e["size"]))
    print("program headers (%d):" % len(L.phs))
    for i, p in enumerate(L.phs):
        print("  %2d %-28s flags %d off %#8x va %#8x filesz %#7x memsz %#8x align %#x" % (
            i, PT.get(p[0], hex(p[0])), p[1], p[2], p[3], p[5], p[6], p[7]))
    print("dynamic tags (%d):" % len(L.tags))
    for t, v in L.tags:
        extra = ""
        if t in (1, 14, 15, 29) or t in (0x61000041,):
            extra = "  '%s'" % L.str(v & 0xFFFFFFFF)
        elif t in (0x61000043, 0x61000045, 0x61000047, 0x61000049):
            extra = "  id %d ver %#06x '%s'" % (v >> 48, (v >> 32) & 0xFFFF, L.str(v & 0xFFFFFFFF))
        print("  %-24s %#x%s" % (DT.get(t, hex(t)), v, extra))
    exp = [s for s in L.syms if s["shndx"] and s["name"]]
    imp = [s for s in L.syms if not s["shndx"] and s["name"]]
    badname = [s["name"] for s in L.syms if s["name"] and s["name"].count("#") != 2]
    print("symbols: %d exports, %d imports; names outside the NID#lib#mod scheme: %s" % (len(exp), len(imp), badname or "none"))
    vis = sorted({s["other"] & 3 for s in exp})
    print("export visibility (st_other & 3): %s  (Sony-built: 3 = protected)" % vis)
    hc = L.hash_check()
    if hc:
        print("hash: nbucket %d nchain %d; exports in Sony-scheme buckets: %d ok, %d wrong" % hc)
    print("libraries %s; modules %s" % (L.libs, L.mods))


def compare(A, R):
    print("\n== differences against reference %s" % R.path)
    at = sorted({PT.get(p[0], hex(p[0])) for p in A.phs})
    rt = sorted({PT.get(p[0], hex(p[0])) for p in R.phs})
    print("program header types only in reference: %s" % (sorted(set(rt) - set(at)) or "none"))
    print("program header types only in this file: %s" % (sorted(set(at) - set(rt)) or "none"))
    ad, rd = {t for t, _ in A.tags}, {t for t, _ in R.tags}
    print("dynamic tags only in reference: %s" % ([DT.get(t, hex(t)) for t in sorted(rd - ad)] or "none"))
    print("dynamic tags only in this file: %s" % ([DT.get(t, hex(t)) for t in sorted(ad - rd)] or "none"))
    if A.self_hdr and R.self_hdr:
        for k in ("attr", "key_type", "flags", "mode"):
            if A.self_hdr[k] != R.self_hdr[k]:
                print("SELF %s differs: %#x vs reference %#x" % (k, A.self_hdr[k], R.self_hdr[k]))
    ha, hr = A.hash_check(), R.hash_check()
    if ha and ha[3]:
        print("hash: %d exports are NOT in Sony-scheme buckets (reference: %d)" % (ha[3], hr[3] if hr else -1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--ref")
    ap.add_argument("--to-elf")
    a = ap.parse_args()
    L = Lib(a.file)
    report(L)
    if a.ref:
        compare(L, Lib(a.ref))
    if a.to_elf:
        open(a.to_elf, "wb").write(L.elf)
        print("wrote", a.to_elf)


if __name__ == "__main__":
    main()
