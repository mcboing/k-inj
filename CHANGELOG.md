# Changelog

## 1.1.0-beta

**Drive views without a kit**
- A game switched on now gets `/data` and the mounted drives in its sandbox even when its kit has no files, or every file is switched off. Before, they went in only together with a kit, so homebrew with no kit couldn't see `/data`.
- **Test kit** is now **Create kit**: it makes an empty, unlocked kit instead of one holding ampr-emu-ng. Add ampr-emu-ng with **Add from k-inj** if you want it. The API call is now `/api/createkit` (was `/api/testkit`).
- The switch of a kit with no files can be turned on.
- Adding a file to a kit restored from a backup with no files works (the zip held no empty `fakelib` folder).
- Error reports say so too: `kit.txt` reads *drive views only* for a game switched on with no kit files on, instead of *nothing mounted*.
- New log lines: `the kit has no files; drive views only`, `every kit file is switched off; drive views only`, and `exec pid=…: drive views only`. No notification is shown in this mode.
- First beta. Tested on firmware 13.20.

## 1.1.0-alpha

**Error reports**
- **Error report…** next to a game (in its kit's details, or under *Games without a kit*) records that game's next launch, start to finish, in one zip to download and send. It is armed before the launch and finished only when the game process is gone; it never changes how the game launches.
- Every report has the same parts: a one-line verdict (*Reached the game*, *Stuck at a menu*, *Stuck at splash*, *Stopped loading*, *Can't be suspended*, *Crashed at N s*, *Closed early*, *Incomplete*) with how the run ended, the crash reason and hints; k-inj's log lines for the run; the kit (on/off, size, SHA-256, identity, loaded or not); game version details and imports; file names and sizes in the game folder; modules loaded (from 1 s on); CPU, memory, threads and wait state; save activity; the system log from arming to exit; firmware, payloads and free space; and earlier reports for the game.
- IP addresses, e-mail addresses and console account IDs are masked in every file. No save contents and no game or library files go in.
- **What did you see?** at download adds the tester's own words to the zip.
- If k-inj stops or the console restarts mid-run, the next start finishes the report as incomplete.
- New API: `/api/reports`, `/api/report`, `/api/report_arm`, `/api/report_cancel`, `/api/report_saw`, `/api/report_download`.

**Every launch is logged, kit or no kit**
- `k-inj.log` now records each game launch: launch request, on screen, saves read, the first save after the title screen, and one closing line with how the run ended (crashed, closed by the user, killed by the system, quit by itself). Before, a launch with nothing mounted left no trace.

**Kernel log without klogsrv**
- k-inj reads the kernel's own log buffer instead of connecting to klogsrv. Measure's automatic marks (*On screen*, *Save loaded*) no longer stop when klogsrv stalls, which can happen for every client at once. It reads once a second, or four times a second while Measure or a report records.

**LocusPocus**
- New bundled library: LocusPocus 0.1.0, a PlayGo emulator for Unreal Engine dumps whose `pakchunk` placeholders are empty (the game otherwise crashes right after the splash screen). It answers PlayGo from the game's own pak files. Source in `parts/locuspocus` (GPL-3.0-or-later).
- It has its own Library entry and is never added to a kit by itself: use **Add from k-inj → LocusPocus**. The Library now keeps two builds of the same file apart: a kit holding LocusPocus is offered LocusPocus updates, never the PlayGo stub, and the other way round.

## 1.0.2-alpha

**Power button on the control page**
- A power button in the top right corner stops k-inj from the page, after asking. It runs the same stop as the payload manager: no new mounts, the drive views come out of every game, a kit change under way gets its moment to finish, then k-inj exits with a log line (`stop: power button on the control page`) and a notification.
- If a game is running with its kit, the question says so: the game keeps running, and its kit stays mounted until k-inj runs again or the console restarts.
- Once stopped, the page says so and stops refreshing. Send k-inj again and reload the page to bring it back.
- The button uses `POST /api/shutdown`, which needs the page's `X-KInj: 1` header like every other change.

## 1.0.1-alpha

Fixes in how the launch watcher, stopping k-inj and kit changes share the console. What a game gets mounted, the control page, the API and the kit format are unchanged.

**Launches no longer wait**
- A game launch no longer waits while the control page reads kit information (status, Why each file is needed, a backup). It still waits behind an actual change to a kit, as before.
- "Build at next launch" now runs on its own thread, one build at a time. Before, it ran on the launch watcher, and other launches waited until it finished.

**A kit is never swapped under a running game**
- If a game starts with its kit while that kit is being rebuilt, the new kit is staged and moves in when the game closes. Before, the rebuild could replace the kit under the running game.
- If a game starts with its kit while a backup of it is being restored, the restore is refused and nothing is changed.

**Stopping is cleaner**
- On stop, k-inj first blocks new mounts, then takes the drive views out of every game, waits up to a second for a build in progress, and exits. The log line says what it did.
- If the launch watcher itself fails, k-inj goes through the same stop instead of just ending.

**Failures are retried**
- An error from the launch watcher is retried a few times before k-inj stops.
- If taking a game's mounts off fails when it closes, it is retried every 5 seconds, and the log says when it is done.
- If the process list can't be read, a game counts as unknown, not closed, so its mounts are not taken off while it may still run.
- A game's sandbox that is removed and created again under the same name is recognized as new.

## 1.0.0-alpha

First release.
