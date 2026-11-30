# Changelog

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
