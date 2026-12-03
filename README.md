# k-inj 1.1.0-beta

**In plain words:** k-inj is a helper you load on a jailbroken PS5. It gives backported games the extra system files they need to run, and lets each game you turn on see your console's `/data` folder and your USB and extended-storage drives, which homebrew apps need to load their files. You choose which games use it from a simple web page on your phone or PC. It never changes your games or your console, and everything it does is undone when the game closes. To use it: load `k-inj.elf`, open `http://<console IP>:1773` in a browser, find your game, press **Build kit** (for a backported game) or **Create kit** (for a homebrew app), switch the game on, and launch it.

k-inj is a background payload for a jailbroken PS5. For each game you switch on, it does two things when the game launches, and undoes both when the game closes:

- **Kit:** it lays the game's **kit** (replacement system libraries) over the system library folder the game loads from, so the game gets those files instead of the console's copies; everything else in the folder stays as it was.
- **Drive views:** it makes `/data` and your mounted USB and extended-storage drives visible inside the game's sandbox. This happens even when the kit has no files, so homebrew apps installed as a title can read their own files under `/data`.

The installed game and the console's files are never changed. A control page in your browser lets you build or create kits, switch single files on and off, see what the game actually loaded, measure what a kit costs, and record an error report of a launch for a tester to send.

> **Beta.** So far tested only on firmware 13.20 with kstuff 1.15 test3, on installed fake-package games. Keep backups of your kits, and use it with games you can afford to reinstall.

## What it is for

A backported game expects some libraries that the console's firmware lacks, or has in another version. Backports ship those libraries in a `fakelib` folder. k-inj is a workbench for that folder. Use it to find out:

- which libraries a game really needs;
- whether the console's own copy will do instead;
- which build of a library works best;
- what a kit costs in loading time, CPU and memory.

Once a game's kit is settled, keep it locked (kits built from a game start locked) and the game keeps running that way.

It also gives homebrew apps installed as a title their drive views: **Create kit** makes an empty kit, and switching the app on is enough for it to see `/data`, with no libraries changed.

**What it is not**

- It does not make games installable or launchable; that is still the job of your jailbreak payloads.
- It does not run games straight from a folder. It handles **installed** games only.
- It does not emulate hardware. It only puts files where the game looks for them.

## Requirements

- A jailbroken PS5 that can load payloads (elfldr on port 9021, or a payload manager) and install and run fake packages.
- An FTP server, for putting backport folders on the console and fetching the log.
- The game installed as a fake package. Its backport folder, if it has one, in `backports/<TID>` (`<TID>` is the game's title ID, such as `PPSA01474`) under `/data/homebrew`, `/data/etaHEN/games`, or a drive's `homebrew` folder. If the package carries its own `fakelib`, no backport folder is needed.
- **Not** another fakelib mounter at the same time (Kraken Mount, BackPork, ShadowMount). Two tools mounting over the same folder clash, so k-inj refuses to start while one runs, or while another tool's libraries are mounted on a game, and its notification names what it found.

### Firmware

k-inj has only been tested on firmware **13.20** with **kstuff 1.15 test3**. It isn't tied to that version on purpose, but nothing else is confirmed yet:

- **1.00 to 14.22:** it should start, because the payload SDK this build uses supports them. Whether it then works also depends on your jailbreak supporting fake packages, and on how that firmware lays out a game's sandbox. Untested.
- **Above 14.22:** it won't start until it is rebuilt with a newer SDK.

Reports from other firmware are welcome. The first line k-inj writes to its log records the firmware it is running on; include the log with any report.

## Quick start

1. **Load k-inj**, after your usual payloads, in either of these ways:
   - **Over the network:** send `k-inj.elf` to elfldr on port 9021.
   - **From a USB drive with a payload manager:** copy `k-inj.elf` to the USB drive (or to the console), wherever your payload manager looks for payloads, and start it from the payload manager's list.

   A notification shows the version, the number of kits and the control page's port. Only one copy runs at a time: a second one refuses to start.
2. **Open the control page** in a browser on your PC or phone at `http://<console IP>:1773` (for example `http://192.168.1.50:1773`). Use the IP address, not a host name.
3. **Make a kit.** Open **Games without a kit** at the bottom of the page.
   - **A backported game:** press **Build kit**. If the button says **Build at next launch**, the game's files are only readable while it runs: press it, start the game, wait a few seconds, and close it. The kit is built during that launch.
   - **A homebrew app that needs `/data`:** press **Create kit**. It makes an empty kit; nothing else is needed.
4. **Switch the game on** with its switch in the Kits list. A new kit is always off until you do.
5. **Launch the game.** The log shows `overlay MOUNTED` for a kit with files, `drive views only` for an empty one, and `sandbox /data MOUNTED` for both. Close the game normally when you're done.

If something goes wrong, open **Log** at the bottom of the page, or fetch `/data/k-inj/k-inj.log` over FTP.

## The control page

- **Kits:** one row per kit, with an on/off switch and tags such as *Running*, *Locked*/*Unlocked*, *Not installed*, *Game updated since the kit was made* and *No files: drive views only*. The arrow opens the kit's files and actions.
- **Error report:** records one launch of a game from start to finish, for you to download and send (below).
- **Library:** the libraries k-inj bundles for kits: ampr-emu-ng, the PlayGo stub, the DLC emulator and LocusPocus (a PlayGo emulator for Unreal dumps). Upload a newer build to update one; kits with another build of it then offer **Update to library build**, and **Apply to kits** updates every unlocked kit at once. The PlayGo stub and LocusPocus are both `libScePlayGo.sprx` but separate entries: a kit holding one is only ever offered updates of that one.
- **Measure:** recorded game launches for comparisons (below).
- **Games without a kit:** installed PS5 games with no kit yet, each with **Build kit**, **Create kit** and **Error report…**.
- **Log:** the end of `k-inj.log`, following new lines. Every launch is logged, kit or no kit, with one closing line saying how the run ended.
- **Storage:** what k-inj keeps on the console (log, Measure runs, kits, their `.prev` copies, the library), with **Clear log** and **Delete all runs**.
- **Power button** (top right): stops k-inj the same way a payload manager does, after asking. If a game is running with its kit, the question says so (see Safety).

Changes apply the next time a game starts. The page refreshes itself, and reloads when k-inj is updated. If the console's network drops, for example after rest mode, the page reopens by itself within a few seconds.

There is no password: anyone on your network can use the page, as with elfldr and FTP. To turn the page off, create `/data/k-inj/NOWEB`, then reboot and load k-inj again (it checks for the file when it starts).

## Notifications

k-inj shows a console notification for each of these, once per event. Games without a kit, and games that get only their drive views (no kit files on), get none:

- started (version, kits, control page port), or why it refused to start;
- a game's kit applied at launch, with a note when the game was updated since the kit was made (once per game while k-inj runs);
- a game's kit removed when the game closes;
- a kit that couldn't be applied, and why;
- a kit built at launch, or a rebuild moved in when the game closed;
- stopped, or stopped while a game had its kit mounted (see Safety);
- leftovers from an earlier stop taken over or tidied up.

## Kits

### Building a kit from the game

**Build kit** (a game without a kit) and **Rebuild from game** (an unlocked kit) take:

1. **The game's libraries:** from the game's backport folder if it has one (its `fakelib2` if present, else its `fakelib`), otherwise from the installed game's own `fakelib`. `libkernel.sprx` never goes in.
2. **The PlayGo stub**, when the game uses PlayGo and ships no stub. (LocusPocus is never added by a build: for an Unreal dump that crashes on empty `pakchunk` files, add it yourself with **Add from k-inj → LocusPocus**.)
3. **The DLC emulator**, when the game has a `dlc_emu.ini`.

Every file is copied and checked byte for byte. The new kit is locked, and stays off until you switch the game on. Files are kept as the game ships them; when an emulator in the kit is older than the library's, the page offers **Update to library build**. The kit's details say which source it was built from.

Because a backport folder wins over the package, it doubles as a staging area: put different files in `backports/<TID>/fakelib` (or in `fakelib2`, which wins over `fakelib`) and press **Rebuild from game** to try them, without repacking or reinstalling the game.

An installed game's own files can only be read while it starts or runs, so:

- **Build at next launch** / **Rebuild at next launch** queues the build. It runs a few seconds into the next launch; that launch still uses the old kit, or none, and the new kit is used from the launch after.
- **Rebuild from game** while the game is running builds right away. A kit can't change while it's mounted, so the new one is held aside (**Rebuilt: replaces the kit when the game closes**, with **Discard**) and moved in the moment the game closes.

The kit it replaces is kept as `<TID>.prev`.

### Drive views and created kits

A game's sandbox normally can't see `/data` or your drives. A game that is switched on gets them as *drive views*: `/data` and every mounted `/mnt/usbN` and `/mnt/extN` appear inside its sandbox at the same paths, from just before it starts until it closes. This happens whenever the game is switched on and has a kit, even when the kit has no files or every file is switched off; the libraries are mounted only when at least one file is on. Nothing is ever mounted into the game's own folder (`/app0`).

Homebrew installed as a title, for example an app that keeps its data or models under `/data`, needs this: without the views it can't open `/data` at all.

**Create kit** makes a new, unlocked, empty kit for a game without a kit. Switch the game on and it gets the drive views alone, with no libraries changed. Build on it with **Add from k-inj** (ampr-emu-ng, PlayGo stub, LocusPocus, DLC emulator), **Add a file** and **Replace**. Measure counts a drive-views-only run as **Native**, and an error report says *drive views only*.

### Locking

A locked kit's files can't be changed from the page, and they are read-only on the console, so an FTP client can't change or delete them by accident either. File switches still work on a locked kit. **Unlock** to add, replace, remove, rebuild or delete; **Lock** again when done.

### File switches

Each file in a kit has its own switch. A file switched off is left out of the mount from the next launch; the kit itself isn't changed. Use it to find out what a game really needs, for example by switching off `libSceAmpr.sprx` so the game uses the console's own Ampr. Switches are kept by file name, so they survive rebuilds.

### Changing files

On an unlocked kit, with the game closed:

- **Add a file**, **Replace** and **Remove** change the kit. The first time a file is replaced or removed, its original is kept, and **Restore original** puts it back. Every change goes into `kits/<TID>/changes.log` with its SHA-256.
- A kit that differs from how it was built is tagged *Changed by hand*; the tag clears once every file matches again.
- Files copied in over FTP are hashed and marked too, but no original is kept for them. A file deleted over FTP is listed as *missing*.

### Deleting a kit

**Delete kit** (bottom right of an unlocked kit's details, with the game closed) removes the kit and its `.prev` from the console, along with any queued or held-aside rebuild. It can't be undone, so download a backup first if you might want it back. The game's switch and file switches are kept, so a kit built later picks them up; if the game is no longer installed, they are removed too.

### Identity of every file

Every library file shows what it is, read from the file itself: module name and version, SDK, build path and hash. **Name…** gives any build a name and a note that show wherever that exact file appears. Before every replacement (**Replace**, **Update to library build**) you see *now → after* side by side, with a warning when a file is a different library than the name it would load as.

### Backups

**Download backup** (one kit) or **Back up all** saves a zip named by title ID, kit version and time. **Restore from backup** puts kits back exactly, switches included, keeping the replaced kit as `.prev`. It accepts only k-inj's own backups and checks every file's hash before changing anything.

## What the game loaded, and why each file is needed

Two buttons in a kit's details:

- **What it loaded:** at 5 s, 30 s, 2 min and 10 min into every launch of an installed game, with or without its kit (then every 10 min), k-inj reads the list of modules the game has loaded and where each came from: the kit, the console, or the game itself. Kit files the game never opened are pointed out. Nothing in the game is changed.
- **Why each file is needed:** compares the functions the game imports from each kit file with what the kit file and the console's own copy provide:
  - *needed*: the console's copy lacks some of them, or there is no console copy;
  - *maybe not needed*: the console's copy has them all, so switch the file off and test;
  - *emulator*: the PlayGo stub, ampr-emu-ng and the DLC emulator mirror the console on purpose, so the report explains why each is there instead;
  - *nothing imports it*: no import comes from it (a game can still load a library by name; *What it loaded* shows what happened);
  - *missing functions*: the kit's file lacks functions the game imports.

The game's files can only be read while it runs, so the report needs one launch with k-inj loaded; the imports are saved then, and the report works after the game has closed. The console's own copy of a library is read from memory wherever something has it loaded; **Read console copy** loads it into k-inj briefly to read it. Only unencrypted (fake-signed) files can be read.

## Measure

Records a game from launch until it closes, so a run with a kit can be compared with a run without one.

1. Turn on **Record game launches**.
2. Launch the game. Only launches after switching it on are recorded; a game already running is left out. The page shows it live, and whether a kit is mounted (**Kit**) or not (**Native**).
3. Play the same steps each run. **On screen** and **Save loaded: <save>** are marked automatically (k-inj reads the kernel log itself; klogsrv is not needed); press **Mark** for anything else.
4. Close the game, then tick two runs to compare them. The first one ticked is the baseline (**A**). You get a chart over time, each stretch between marks, and totals. Each run can also be downloaded as a CSV.

Twice a second it records the game's CPU time, reads, major page faults, memory and thread count, and the whole console's CPU share. For a fair comparison, use the same save and steps, alternate the runs (off, on, off, on), and compare more than one pair. A few percent either way is noise. Frame rate and GPU load are not measured, and neither are single threads: 13.20 doesn't let a payload list a game's threads.

A run stops recording after 2 hours (the game keeps running). Runs are kept under 50 MB altogether, about 600 KB per hour of play; the oldest go first. **Delete all runs** under Storage clears them.

## Error reports

When a game doesn't work, an error report records one launch of it, start to finish, in one zip a tester can send. Every report captures the same things, so reports from different people and k-inj versions can be compared.

1. Press **Error report…** next to the game: in its kit's details, or under **Games without a kit**. The dialog lists what the report captures. Press **Arm report**. The button then reads **Report armed · Cancel**.
2. Launch the game and try to reach the problem. If it errors or hangs, leave it there for about a minute.
3. Close the game. The report is finished when the game process is gone (closed, crashed or killed), not before.
4. Press **Download** (in the **Error report** card, or **Download report** next to the game). A short **What did you see?** box asks what happened on screen and the exact message; it is optional and goes into the zip as `what-you-saw.txt`.

A report never changes how the game launches. Launching another game first doesn't use it up. If k-inj is stopped or the console restarts before the game ends, the next k-inj start finishes the report and marks it incomplete.

**What it captures:** a one-line verdict (for example *Reached the game*, *Stuck at a menu*, *Crashed at 3.6 s*, *Stuck at splash*, *Closed early*) with how the run ended, the crash reason and hints; k-inj's own log lines for the run; the kit (each file on or off, size, SHA-256, identity, and whether the game loaded it, or that the game got only its drive views); the game's version details, where it was found and what its eboot imports; file names and sizes in the game folder (no contents; the Unreal `Paks` folder in full, empty files flagged); the modules it loaded; CPU, memory, threads and wait state over time; every save read and write; the system log from arming to exit; firmware, payloads running and free space; and earlier reports for the same game.

**What it leaves out:** IP addresses, e-mail addresses and console account IDs are removed from every file (`IP-1`, `EMAIL`, `USER`). No save contents and no game or library files go in. The zip holds plain text files, so a tester can open it before sending it.

Limits: 8 MB of system log per report (after that only k-inj lines, crash blocks, save lines and markers are kept), 5,000 entries in the folder listing, 10 MB per report. The last 3 reports per game are kept, 100 MB in all.

## Safety

- **Off by default.** Nothing is mounted for a game, not even its drive views, until you switch it on.
- **Stopping k-inj while a game runs** (from a payload manager or the page's power button) is safe but leaves work undone. The game keeps running with its kit and its `/data` view; k-inj takes its views of your USB and extended-storage drives out of the game's sandbox (an app reading from those loses them) and, when a kit was mounted, shows *k-inj closed while a kit was mounted*. A game with drive views only gets the plain *k-inj stopped*, but the advice below is the same. **Load k-inj again before you close the game**: it takes the game over and cleans up when it closes. If the game closes first, the console can't tidy the game's sandbox and leaves it behind; the next k-inj you load removes it. Nothing is unstable meanwhile: the next launch of that game simply uses a fresh sandbox.
- **After a crash of k-inj,** or anything else that ends it without the normal stop, do the same: load k-inj again before closing the game. A crash can't take the drive views out, and closing the game without k-inj then lets the console's cleanup remove *empty* folders on your drives through them (folders with anything in them are never touched).
- **Close games before rest mode.** Rest mode with k-inj loaded and no game running is fine; with a game suspended it hasn't been tested.
- **Each game's switch is the only control.** Switch a game off and its next launch is stock. To run everything stock, simply don't load k-inj.
- k-inj writes a kit by building a complete copy beside it and swapping it in at the end, so an interrupted build or a power cut leaves the old kit in place. A half-written copy (`<TID>.tmp`) can be deleted.

## Updating and removing

- **Update:** with no game running, stop k-inj (the page's power button, or your payload manager) and load the new `k-inj.elf` (or reboot and load it). Kits, switches, backups and recorded runs live in `/data/k-inj` and carry over. Only one copy runs at a time; a second one refuses to start.
- **Remove:** stop loading it. To remove everything it stored, delete `/data/k-inj` over FTP (download any kit backups you want first).

## Files on the console

```
/data/k-inj/
  k-inj.log                log (rotates at 1 MiB to k-inj.log.1, so 2 MiB at most)
  NOWEB                    optional: no control page
  MEASURE                  present while Record game launches is on
  enabled/<TID>            the game's switch is on
  disabled/<TID>/<file>    that kit file is switched off
  kits/<TID>/
    fakelib/               the files mounted for the game (empty for a created kit)
    kit.json               where the kit came from, versions, sizes and SHA-256
    LOCKED                 present while the kit is locked
    original/              originals of files replaced or removed from the page
    changes.log            every change made from the page
  kits/<TID>.prev/         the kit replaced by the last rebuild or restore
  active/<TID>/            built at launch when files are switched off: the files in use
  build/<TID>              a build queued for the next launch
  build/<TID>.ready/       a kit built while the game ran, moved in when it closes
  parts/                   the library (bundled builds and your uploads; LocusPocus in parts/locuspocus/)
  loaded/<TID>.json        what the game loaded on its last run
  loaded/<TID>.imports     the game's imports, saved at each launch
  syslib/<file>            the functions the console's own copy of a library provides
  measure/                 recorded runs (kept under 50 MB, oldest deleted first)
  reports/ARMED            the game an error report is armed for
  reports/<TID>/partial/   the report being recorded
  reports/<TID>/<stamp>/   finished reports (3 per game, 100 MB in all)
```

The page does everything; the files are there for FTP access and for when the page is off. To turn a game on or off without the page, create or delete `enabled/<TID>` (an empty file).

## Log lines worth knowing

| Line | Meaning |
| --- | --- |
| `overlay MOUNTED (sandbox, ...)` | the kit was in place before the game started |
| `overlay MOUNTED (exec fallback, after exec ...)` | the kit went in late; it may be too late for that launch |
| `kit present but not enabled` | the game has a kit but its switch is off: nothing mounted |
| `file switches: mounting N file(s), left out: ...` | some kit files are switched off |
| `kit files listed in kit.json but not in the kit: ...` | files were removed or deleted from the kit; the rest is mounted |
| `the kit has no files; drive views only` / `every kit file is switched off; drive views only` | the game's switch is on, but no kit file is: only `/data` and the drives go into its sandbox |
| `sandbox /data MOUNTED` / `sandbox /mnt/usbN MOUNTED` | a drive view went into the game's sandbox |
| `exec pid=N ...: drive views only` | the game started; no libraries for it, only drive views |
| `kit created, empty` | **Create kit** made an empty kit |
| `common/lib occupied by unionfs from ...` | another tool already mounted there |
| `cleanup done at exit` | everything was removed the moment the game closed |
| `cleanup FAILED` | something stayed mounted: send the log |
| `loaded at N s: ...` | what the game had loaded by then, and kit files it hadn't |
| `build: kit BUILT and LOCKED` / `REPLACED` | a kit was built from the game |
| `build: new kit staged` / `staged kit moved in` | a rebuild made while the game ran, and its swap at close |
| `kit DELETED` | a kit was deleted from the page |
| `WARNING: kit was made for version X` | the game was updated since the kit was made |
| `not started: ...` | another copy, or another mounting tool, was found; the line says which |
| `stop: ...` | k-inj was stopped (by a signal, the page's power button, or a failed watcher); whether a kit was still mounted, and which drive views it took out |
| `adopted ...: overlay on ..., pid=N` | a restarted k-inj took over a running game's kit |
| `adopted ...: the game no longer runs in it` / `tidy ...: removed` | leftovers of an earlier stop, cleaned up |
| `web: accept failed ...; reopening port` | the network dropped (after rest mode, say); the page came back by itself |
| `launch requested` / `on screen at N s` | a game launch, kit or no kit, and when it reached the screen |
| `save read at ...` / `save written at ... (first write after the title screen)` | the game read its saves; then saved again past the title screen (a sign it got into the game) |
| `run ended at N s: <how>; ...` | how the run ended (crashed, closed by the user, killed by the system, quit by itself), with screen and save summary |
| `report armed` / `report finished: <verdict>` | an error report was armed, then finished |
| `kernel log: lines were lost ...` | more than the kernel's log buffer was written at once; a few lines are missing |

## Building from source

Needs the ps5-payload-sdk and clang/lld 18.

```
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make                 # k-inj.elf
make debug           # k-inj-debug.elf with symbols
make test PS5_HOST=<console IP>   # build and send it to elfldr on the console
```

`test/host` builds the control page and kit handling for a PC against a fake console tree (`fixture.py`), with AddressSanitizer and ThreadSanitizer variants.

LocusPocus is built separately (`make -C parts/locuspocus`, `make -C parts/locuspocus test`); copy `parts/locuspocus/out/libScePlayGo.sprx` to `vendor/locuspocus/` with its SHA256SUMS line to bundle a new build.

## Thanks

Thank you to:

- **quer3q**, for Kraken Mount, the launch design k-inj's mounting is ported from (when and how the kit goes over the game's library folder, the mount settings and timings, the cleanup when the game exits, and the rules for building a kit from a game), and for ampr-emu-ng, the Ampr emulator k-inj bundles.
- **drakmor**, for ShadowMountPlus, where that overlay and game-lifecycle approach began; for ampr_emu, the original Ampr emulator that ampr-emu-ng grew from; and for pgo_stub and dlc_emu, the PlayGo stub and DLC emulator k-inj bundles. pgo_stub was also the reference for the file layout of LocusPocus (no code was taken from it).
- **BestPig**, for BackPork, the skeleton k-inj started from: watching for game launches, finding the game's process, and console notifications.
- **John Törnblom** and **ps5-payload-dev**, for ps5-payload-sdk, the toolchain and libraries k-inj is built with, and the headers and NID tool LocusPocus is built with.
- **The shadPS4 project**, whose PlayGo code the PlayGo stub is based on.

Their licences and source links are in `NOTICE`.

## License

GPL-3.0-or-later; see `LICENSE`.
