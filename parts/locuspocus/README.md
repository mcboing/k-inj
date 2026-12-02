# LocusPocus

A PlayGo emulator for Unreal Engine dumps on a jailbroken PS5, loaded through a k-inj kit as
`libScePlayGo.sprx`.

## What it fixes

Dumps made from a retail install keep **empty (0-byte) placeholder files** for PlayGo chunks the
console never downloaded (often language packs). Repackaged as a fake package, the PlayGo data
only knows chunk 0, so the console answers "bad chunk ID" for every other chunk. Unreal then treats
every `pakchunk*` file on disk as usable, mounts the empty ones and crashes right after the splash
screen (in the klog: an AMPR `INVALIDFILEOFFSET` read error and `APR_FATAL_ERROR_ASYNC`, or
"Apr read failure" with an AMPR emulator).

LocusPocus answers PlayGo from the game's own files instead. When the game opens PlayGo it looks
at `/app0/<Project>/Content/Paks` and reports, per chunk:

| `pakchunk<N>-*` files | Answer |
|---|---|
| present, with data | installed |
| present but empty, damaged or only partly there | not downloaded (Unreal skips them) |
| none with that number | unknown chunk (ends Unreal's chunk list) |
| chunk 0 | always installed |

Everything else PlayGo can be asked (to-do list, progress, ETA, install speed, language masks)
describes a finished install, so nothing waits for chunks that will never arrive. Content that was
really missing from the dump stays missing (for example a language whose files were empty).

## Use (k-inj)

LocusPocus is bundled with k-inj (1.1.0-alpha and later) and listed in the **Library**. k-inj never
adds it by itself: the PlayGo stub stays the default for games that import PlayGo.

1. On the control page, open the game's kit and unlock it.
2. **Add from k-inj → LocusPocus 0.1.0**. It replaces the kit's `libScePlayGo.sprx` (the original is
   kept and can be restored). Other emulators are usually not needed for this problem (an AMPR
   emulator was not needed in testing once the empty chunks were skipped).
3. Switch the kit on and launch the game. The klog shows lines tagged `[LocusPocus]`: the version,
   the Paks folder found, and which chunks were reported installed / not downloaded.

A newer LocusPocus build can be uploaded to its own Library entry; kits holding an older LocusPocus
build are then offered the update. They are never offered the PlayGo stub instead, and the other way
round.

## Build

Needs clang/lld 18, Python 3 and the ps5-payload-sdk headers (`SDK=/opt/ps5-payload-sdk`).

```
make            # out/libScePlayGo.sprx (fake-signed SELF)
make test       # host tests on fake game trees, plain + address/undefined sanitizers
```

The k-inj build embeds `vendor/locuspocus/libScePlayGo.sprx`; after changing the source, rebuild
here and copy `out/libScePlayGo.sprx` there (with its SHA256SUMS line).

```
```

The library is built with the open toolchain: `tools/mkprx.py` turns the lld output into a PS5
PRX (Sony dynamic tags, NID symbol names, Sony-style symbol hash, extra program headers) and
`tools/mkself.py` wraps it in a fake-signed SELF.

## Status

Experimental. Tested on one Unreal title (firmware 13.20): reached the menu, played, saved and quit
with only this file in the kit. Seven PS5-era PlayGo functions whose names are not known are
implemented from observed behaviour and not yet seen called by a game.

## Thanks

- pgo_stub (drakmor): the Sony-built PlayGo stub bundled with k-inj served as the reference for
  the file layout the PS5 loader accepts. No code was taken from it.
- John Törnblom, ps5-payload-sdk: headers and NID tool.
