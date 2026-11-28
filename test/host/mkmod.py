"""Test modules for the host fixture: small plain-ELF files with chosen imports and exports, laid out
the way PS5 modules link (Sony's 0x61000043/45/47/49 tags, symbols named NID#lib#module), plus a
reader for the exports of real modules (SELF or ELF), so test imports can use real NIDs."""
import struct

B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"

def b64(n):
    s = ""
    while True:
        s = B64[n % 64] + s
        n //= 64
        if not n:
            return s

def make(path, name, imports=(), exports=()):
    """imports: [(module, library, [nid, ...])]; exports: [(library, [nid, ...])]."""
    strs = bytearray(b"\0")
    def S(s):
        o = len(strs); strs.extend(s.encode() + b"\0"); return o
    dyn = []
    syms = [(0, 0, 0, 0)]                                  # name, info, shndx, value
    dyn.append((0x61000043, S(name) | (1 << 32)))           # the module itself, id 0
    mods, libs = {}, {}
    for mod, lib, nids in imports:
        if mod not in mods:
            mods[mod] = len(mods) + 1
            dyn.append((0x61000045, S(mod) | (0x0101 << 32) | (mods[mod] << 48)))
        if lib not in libs:
            libs[lib] = len(libs)
            dyn.append((0x61000049, S(lib) | (1 << 32) | (libs[lib] << 48)))
        for n in nids:
            syms.append((S(f"{n}#{b64(libs[lib])}#{b64(mods[mod])}"), 0x12, 0, 0))
    for lib, nids in exports:
        lid = len(libs) + 8
        libs[lib] = lid
        dyn.append((0x61000047, S(lib) | (1 << 32) | (lid << 48)))
        for i, n in enumerate(nids):
            syms.append((S(f"{n}#{b64(lid)}#A"), 0x12, 1, 0x1000 + 16 * i))
    # layout: ELF header, 2 program headers, strtab, symtab, hash, dynamic (va == file offset)
    off = 64 + 2 * 56
    str_off = off; off += len(strs); off = (off + 7) & ~7
    sym_off = off; off += 24 * len(syms)
    hash_off = off; off += 8 + 4 + 4 * len(syms)
    off = (off + 15) & ~15
    dyn += [(5, str_off), (10, len(strs)), (6, sym_off), (11, 24), (4, hash_off), (0, 0)]
    dyn_off = off; off += 16 * len(dyn)
    b = bytearray(off)
    b[0:16] = b"\x7fELF\x02\x01\x01" + bytes(9)
    struct.pack_into("<HHIQQQIHHHHHH", b, 16, 0xFE18, 0x3E, 1, 0, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    struct.pack_into("<IIQQQQQQ", b, 64, 1, 5, 0, 0, 0, off, off, 0x4000)                 # PT_LOAD: everything
    struct.pack_into("<IIQQQQQQ", b, 120, 2, 6, dyn_off, dyn_off, dyn_off, 16 * len(dyn), 16 * len(dyn), 8)
    b[str_off:str_off + len(strs)] = strs
    for i, (nm, info, shn, val) in enumerate(syms):
        struct.pack_into("<IBBHQQ", b, sym_off + 24 * i, nm, info, 0, shn, val, 0)
    struct.pack_into("<II", b, hash_off, 1, len(syms))
    for i, (t, v) in enumerate(dyn):
        struct.pack_into("<QQ", b, dyn_off + 16 * i, t, v)
    open(path, "wb").write(b)

def exports_of(path):
    """The NIDs a real module exports (SELF, PS4- or PS5-style, or ELF)."""
    b = open(path, "rb").read()
    segs = []
    if struct.unpack_from("<I", b, 0)[0] in (0x1D3D154F, 0xEEF51454):
        ne = struct.unpack_from("<H", b, 0x18)[0]; E = 0x20 + ne * 32
        phoff = struct.unpack_from("<Q", b, E + 0x20)[0]; phnum = struct.unpack_from("<H", b, E + 0x38)[0]
        for i in range(phnum):
            t, fl, off, va, pa, fsz, msz, al = struct.unpack_from("<IIQQQQQQ", b, E + phoff + i * 56)
            segs.append(dict(type=t, off=off, va=va, fsz=fsz, data=None))
        for i in range(ne):
            props, off, fsz, msz = struct.unpack_from("<QQQQ", b, 0x20 + i * 32)
            idx = (props >> 20) & 0xFFF
            if props & 0x800 and not props & 0xA and idx < len(segs):
                segs[idx]["data"] = b[off:off + fsz]
        for s in segs:
            if s["data"] is None:
                for t in segs:
                    if t is not s and t["data"] is not None and t["type"] and t["off"] <= s["off"] and s["off"] + s["fsz"] <= t["off"] + len(t["data"]):
                        s["data"] = t["data"][s["off"] - t["off"]:s["off"] - t["off"] + s["fsz"]]
                        break
    else:
        phoff = struct.unpack_from("<Q", b, 0x20)[0]; phnum = struct.unpack_from("<H", b, 0x38)[0]
        for i in range(phnum):
            t, fl, off, va, pa, fsz, msz, al = struct.unpack_from("<IIQQQQQQ", b, phoff + i * 56)
            segs.append(dict(type=t, off=off, va=va, fsz=fsz, data=b[off:off + fsz]))
    def rd(va, n):
        for s in segs:
            if s["type"] == 1 and s["data"] is not None and s["va"] <= va < s["va"] + len(s["data"]):
                o = va - s["va"]; return s["data"][o:o + n]
    dyn = [s for s in segs if s["type"] == 2][0]["data"]
    D, explib = {}, set()
    for k in range(0, len(dyn), 16):
        t, v = struct.unpack_from("<QQ", dyn, k)
        if t == 0: break
        D.setdefault(t, []).append(v)
        if t == 0x61000047: explib.add(v >> 48)
    st = rd(D[5][0], D[10][0])
    nc = struct.unpack("<II", rd(D[4][0], 8))[1]
    sym = rd(D[6][0], nc * 24)
    out = set()
    for i in range(1, nc):
        nm, info, oth, shn, val, sz = struct.unpack_from("<IBBHQQ", sym, i * 24)
        n = st[nm:st.index(b"\0", nm)].decode("latin1")
        p = n.split("#")
        if len(p) == 3 and len(p[0]) == 11 and p[2] == "A" and shn and B64.index(p[1][-1]) + 64 * (B64.index(p[1][0]) if len(p[1]) > 1 else 0) in explib:
            out.add(p[0])
    return sorted(out)
