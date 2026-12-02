"""Builds a fake console tree for the host test: kits, installed games, icons."""
import json, os, shutil, sys
ROOT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/kinj-host"
SONIC_PARAM = sys.argv[2] if len(sys.argv) > 2 else None
shutil.rmtree(ROOT, ignore_errors=True)
J = lambda *p: os.path.join(ROOT, *p)

def param(tid, name, ver, lang_first="de-DE"):
    # Real files list a non-default language before defaultLanguage.
    return {"contentVersion": ver, "titleId": tid,
            "localizedParameters": {lang_first: {"titleName": name + " (DE)"}, "defaultLanguage": "en-US",
                                     "en-US": {"titleName": name}}}

def icon(tid, color):
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        return
    im = Image.new("RGB", (512, 512), color)
    d = ImageDraw.Draw(im)
    d.ellipse((140, 140, 372, 372), outline=(255, 255, 255), width=18)
    im.save(J("user/appmeta", tid, "icon0.png"))

def game(tid, name, ver, color=None, installed=True):
    os.makedirs(J("user/appmeta", tid), exist_ok=True)
    json.dump(param(tid, name, ver), open(J("user/appmeta", tid, "param.json"), "w"))
    if installed:
        os.makedirs(J("user/app", tid), exist_ok=True)
    if color:
        icon(tid, color)

def blob(path, size):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(os.urandom(size))

NG = 706976
def kit(tid, ver, enabled, locked=True, prev=False):
    import hashlib
    k = J("data/k-inj/kits", tid)
    files = []
    for n, sz in (("libSceAmpr.sprx", NG), ("libScePlayGo.sprx", 18150), ("libSceAgc.sprx", 512000)):
        blob(os.path.join(k, "fakelib", n), sz)
        files.append({"name": n, "size": sz, "sha256": hashlib.sha256(open(os.path.join(k, "fakelib", n), "rb").read()).hexdigest()})
    json.dump({"title_id": tid, "content_version": ver, "source": "backport folder",
               "imported_at": "2026-11-27T22:18:04Z", "imported_by": "k-inj 1.0.0-alpha.1",
               "locked": locked, "files": files}, open(os.path.join(k, "kit.json"), "w"), indent=2)
    if locked:
        open(os.path.join(k, "LOCKED"), "w").write("locked by k-inj\n")
    if prev:
        os.makedirs(J("data/k-inj/kits", tid + ".prev", "fakelib"), exist_ok=True)
    if enabled:
        os.makedirs(J("data/k-inj/enabled"), exist_ok=True)
        open(J("data/k-inj/enabled", tid), "w").close()

game("PPSA01494", "Borderlands 4", "01.004.000", (200, 140, 30))
game("PPSA03831", "SONIC FRONTIERS", "01.041.000", (30, 90, 200))
game("PPSA04610", "ELDEN RING", "01.016.000", (120, 100, 60))
game("PPSA28038", "Test Title 28038", "01.000.000", (90, 40, 140))
game("PPSA01325", "ASTRO's PLAYROOM", "01.001.000", (230, 230, 240))
game("PPSA02119", "Hogwarts Legacy", "01.000.000", (60, 50, 40))
game("PPSA01474", "Ratchet & Clank: Rift Apart", "01.002.000", (200, 60, 40))
game("PPSA09999", "Untitled game with \"quotes\" <b>", "01.000.000")
game("CUSA00001", "Some PS4 game", "01.00")
if SONIC_PARAM:
    shutil.copy(SONIC_PARAM, J("user/appmeta/PPSA03831/param.json"))

kit("PPSA01494", "01.004.000", True)
kit("PPSA03831", "01.041.000", True)
kit("PPSA04610", "01.015.000", True, prev=True)   # game updated since the kit was made
kit("PPSA28038", "01.000.000", False, locked=False)
kit("FAKE77031", "01.000", False)                  # not installed
os.makedirs(J("data/k-inj/unlock"), exist_ok=True)
open(J("data/k-inj/k-inj.log"), "w").write(
    "2026-11-27T22:56:12.001Z k-inj 1.0.0-alpha.1 started (host test), pid 1\n")
print("fixture at", ROOT)

# Two fake measured runs of Ratchet & Clank: native, then with an emulator-only kit.
import math, random
random.seed(7)
mdir = J("data/k-inj/measure"); os.makedirs(mdir, exist_ok=True)
def run(rid, mode, slow):
    rows, cpu, user, sysc, reads, flt = [], 0.0, 0.0, 0.0, 0, 0
    marks = [(2400, "On screen"), (6100, "Save loaded: i29-prefs"), (9000, "Save loaded: i29slot0-s-autosave"),
             (21500 if mode == "native" else 22600, "In control")] + ([(48000, "Mark 1")] if mode == "kit" else [])
    t = 0
    while t <= 70000:
        load = 1 if (9000 < t < marks[1][0] or 48000 < t < marks[3][0]) else 0
        g = (180 + 380 * load) * slow + random.uniform(-15, 15)
        dt = 0.5
        cpu += g / 100 * dt; user += g / 100 * dt * (0.86 if mode == "native" else 0.78); sysc = cpu - user
        reads += int((40 if mode == "native" else 900) * load * dt + 3)
        flt += random.randint(0, 3)
        rows.append(f"{t},{30 + 25 * load + random.uniform(-3, 3):.1f},{g:.1f},{cpu:.3f},{user:.3f},{sysc:.3f},{reads},{flt},{11800 + t / 200:.0f},118,{t // 7},{t // 40}")
        t += 500
    open(f"{mdir}/{rid}.csv", "w").write("t_ms,sys_busy_pct,game_cpu_pct,cpu_s,user_s,sys_s,read_ops,major_faults,rss_mb,threads,vol_cs,invol_cs\n" + "\n".join(rows) + "\n")
    def cpu_at(tm): return float(rows[min(len(rows) - 1, tm // 500)].split(",")[3])
    open(f"{mdir}/{rid}.marks", "w").write("".join(f"{tm}\t{cpu_at(tm):.3f}\t{lab}\n" for tm, lab in marks))
    th = [("eboot.bin", 30.1), ("RenderThread", 41.2), ("StreamingIO", 12.5), ("AudioMix", 6.2)]
    if mode == "kit": th += [("ampr-io-0", 4.4), ("ampr-io-1", 3.9)]
    open(f"{mdir}/{rid}.threads", "w").write("".join(f"end\t{n}\t{100 + i}\t{int(s * 1e6 * slow)}\n" for i, (n, s) in enumerate(th)))
    last = rows[-1].split(",")
    json.dump({"id": rid, "tid": "PPSA01474", "mode": mode, "started": "2026-11-27T23:4%d:00Z" % (1 if mode == "native" else 5),
               "game_version": "01.002.000", "duration_s": 70.0, "samples": len(rows), "marks": len(marks),
               "cpu_s": float(last[3]), "user_s": float(last[4]), "sys_s": float(last[5]), "read_ops": int(last[6]),
               "major_faults": int(last[7]), "avg_sys_busy_pct": 37.5 + (2 if mode == "kit" else 0),
               "peak_game_cpu_pct": 560 * slow, "peak_rss_mb": 12150, "by": "k-inj 1.0.0-alpha.1"}, open(f"{mdir}/{rid}.json", "w"))
run("PPSA01474-20261127-234100", "native", 1.0)
run("PPSA01474-20261127-234500", "kit", 1.06)

# ---- what the game loaded, why each file is needed, kits built from the game ----
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkmod
HERE = os.path.dirname(os.path.abspath(__file__))
VENDOR = os.path.join(HERE, "..", "..", "vendor")
REAL = os.environ.get("KINJ_REAL_LIBS", "/tmp/bk/PPSA01474/kit/fakelib")
def mk(path, *a, **k):
    os.makedirs(os.path.dirname(path), exist_ok=True); mkmod.make(path, *a, **k)
if os.path.isfile(os.path.join(REAL, "libSceAgc.sprx")):
    LIBS = {n: os.path.join(REAL, n) for n in ("libSceAgc.sprx", "libSceAgcDriver.sprx", "libScePsml.sprx")}
else:   # no real Sony files here: stand-ins with made-up NIDs
    tmp = J("tmp-libs"); os.makedirs(tmp, exist_ok=True)
    mk(os.path.join(tmp, "libSceAgc.sprx"), "libSceAgc", [("libSceAgcDriver", "libSceAgcDriver", ["D%010d" % i for i in range(20)])],
       [("libSceAgc", ["A%010d" % i for i in range(249)])])
    mk(os.path.join(tmp, "libSceAgcDriver.sprx"), "libSceAgcDriver", [], [("libSceAgcDriver", ["D%010d" % i for i in range(40)])])
    mk(os.path.join(tmp, "libScePsml.sprx"), "libScePsml", [("libSceAgc", "libSceAgc", ["A%010d" % i for i in range(100, 150)])],
       [("libScePsml", ["P%010d" % i for i in range(41)])])
    LIBS = {n: os.path.join(tmp, n) for n in ("libSceAgc.sprx", "libSceAgcDriver.sprx", "libScePsml.sprx")}
agc = mkmod.exports_of(LIBS["libSceAgc.sprx"])
psml = mkmod.exports_of(LIBS["libScePsml.sprx"])
pgo = mkmod.exports_of(os.path.join(VENDOR, "pgo_stub", "libScePlayGo.sprx"))
kern = ["K%010d" % i for i in range(60)]
def eboot(path, playgo=True):
    imp = [("libSceAgc", "libSceAgc", agc[:30]), ("libScePsml", "libScePsml", psml[:5]),
           ("libkernel", "libkernel", kern[:40]), ("libSceVideoOut", "libSceVideoOut", ["V%010d" % i for i in range(8)])]
    if playgo:
        imp.append(("libScePlayGo", "libScePlayGo", pgo[:3]))
    mk(path, "eboot", imp)

# The console's own copies: Agc lacks 12 of the 30 functions the game imports; PlayGo has all.
mk(J("system/common/lib/libSceAgc.sprx"), "libSceAgc", [], [("libSceAgc", [n for n in agc if n not in agc[18:30]])])
mk(J("system/common/lib/libScePlayGo.sprx"), "libScePlayGo", [], [("libScePlayGo", pgo)])
mk(J("system/common/lib/libkernel.sprx"), "libkernel", [], [("libkernel", kern)])
mk(J("system/common/lib/libSceVideoOut.sprx"), "libSceVideoOut", [], [("libSceVideoOut", ["V%010d" % i for i in range(8)])])

# PPSA05501: a backport folder, eboot imports PlayGo and ships no stub.
game("PPSA05501", "Backport Test", "01.000.000", (40, 160, 90))
bp = J("data/homebrew/backports/PPSA05501-v1.00")
for n, src in LIBS.items():
    os.makedirs(os.path.join(bp, "fakelib"), exist_ok=True); shutil.copy(src, os.path.join(bp, "fakelib", n))
eboot(os.path.join(bp, "eboot.bin"))
mk(os.path.join(bp, "sce_module", "libGameHelper.prx"), "libGameHelper", [("libSceAgc", "libSceAgc", agc[40:45])])

# PPSA05502: the installed package carries fakelib and dlc_emu.ini (readable under /system_ex/app now).
game("PPSA05502", "Package Test", "01.002.000", (160, 60, 160))
app = J("system_ex/app/PPSA05502")
os.makedirs(os.path.join(app, "fakelib"), exist_ok=True)
shutil.copy(LIBS["libSceAgc.sprx"], os.path.join(app, "fakelib", "libSceAgc.sprx"))
eboot(os.path.join(app, "eboot.bin"))
open(os.path.join(app, "dlc_emu.ini"), "w").write("[dlc]\n")

# PPSA05503: installed, nothing readable now: the build waits for a launch (test puts a sandbox there).
game("PPSA05503", "Queued Test", "01.000.000", (90, 90, 90))

# A system process with the console's libSceAgc loaded (its exports are read from memory there).
os.makedirs(J("proc"), exist_ok=True)
open(J("proc/100"), "w").write("1 /system/common/lib/libkernel.sprx\n5 /system/common/lib/libSceAgc.sprx\n")
print("0.7 fixture: backport, package and queued titles; console libs; process 100")

# the host build's stand-in for the kernel's log buffer (klogbuf.c reads it; tests append lines)
with open(J("msgbuf"), "w") as f:
    f.write("fixture: kernel log starts here\n")
