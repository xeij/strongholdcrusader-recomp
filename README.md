# strongholdcrusader-recomp

A port of the Windows strategy game *Stronghold Crusader HD* (Firefly Studios,
2002; the Steam HD edition) to Apple silicon Macs by static recompilation. The
game's 32-bit x86 machine code is translated to C++ at build time and compiled to
native arm64, and the parts of Windows it calls are native code. There is no
emulator or Wine at run time.

> This project is not affiliated with, endorsed by or connected to Firefly
> Studios. *Stronghold* is a trademark of Firefly Studios. **No game files are
> in this repository**: a legally obtained copy of the game from Steam is needed.

## Status

**It runs, and is lightly tested.** It has been played by hand briefly on one
Mac; the detailed checks were scripted runs. They covered:

- the intro video, the menus, the help pages and the player name screen;
- a skirmish with seven computer lords, left running for about six minutes;
- the first Crusader trail mission, the first historical campaign mission and
  the castle builder, each entered and looked at, not played through;
- placing buildings, selecting and moving troops, saving and loading;
- changing the resolution during a game (1920x1200 to 2560x1440), and quitting.

In the skirmish the game ran at 60 frames a second, the cap the port sets, at
1920x1200 on an Apple M5. The music was compared with the game's own file and matched, with no
dropouts.

Known limits:

- Multiplayer is greyed out: DirectPlay is not implemented.
- Windows file dialogs (open, save) are not shown and count as cancelled.
- A Windows exception inside the game ends it (`RtlUnwind` is not implemented).
  None came up in the runs above.
- Above 800x600, the map scrolls past its right and bottom borders onto land
  where nothing can be built (measured at 1920x1200: about 290 and 170 pixels).
  At 800x600 the view stops at the buildable area. The game computes that limit
  itself; it has not been compared with a Windows PC.
- Nothing has been played to the end.

Tested on an Apple M5, macOS 26.6.2. Intel Macs are not supported.

## Getting the game

The game is Windows-only on Steam (app 40970), so the Mac client does not
install it. With the game owned, the Steam console (`steam://open/console`)
downloads its two depots, the base game and the English files:

```
download_depot 40970 40971
download_depot 40970 40977
```

Steam prints where it put them. The build expects both merged into
`../steam_depot/40970/game`:

```bash
mkdir -p ../steam_depot/40970/game
cp -cR "<steam content folder>/app_40970/depot_40971/." ../steam_depot/40970/game/
cp -cR "<steam content folder>/app_40970/depot_40977/." ../steam_depot/40970/game/
```

## Building and running

Requirements: an Apple silicon Mac, the Xcode command-line tools, CMake 3.20 or
later, Python 3, and from Homebrew `zydis` (the x86 decoder) and `ffmpeg` (Bink
video). `unicorn` is optional, for one test. Tested with CMake 4.5, Python 3.15,
Zydis 4.1, FFmpeg 9.1 and Unicorn 2.1.

```bash
brew install cmake zydis ffmpeg unicorn
cmake -S . -B build
cmake --build build -j 10
build/shc
```

`build/shc FOLDER` runs the game from another folder; `cmake -DSHC_GAME=FOLDER`
builds from one. Control-Command-F switches to full screen. Saves, maps and
settings go to
`~/Library/Application Support/scimitar-recomp/shc/d/My Documents/Stronghold Crusader`.

Without the game files the build makes the engine and its tests only. The tests
use synthetic data:

```bash
ctest --test-dir build --output-on-failure
```

## How it works

**Translation.** The executable and its sound library (Miles, `Mss32.dll`) are
first joined into one image by `tools/prelink.py`, which does at build time what
the Windows loader does at run time. The translator (`engine/recomp`) then finds
every function and writes C++ for it. Game registers live in a struct and game
memory keeps its 32-bit addresses. Coverage, from `scimitar-analyze --coverage`:
5,837 of 5,838 functions; the last one is data that looks like code.

**Finding the code is the hard part.** The executable carries no relocation
table, so nothing in the file says which numbers are addresses. Functions
reached only through pointers are found from what surrounds them, and a missed
one stops the game the moment it is called. Three cases needed new rules:

- The inner loops that draw sprites are hand-written assembly that fills its own
  jump tables the first time it runs. The tables are empty in the file, so the
  translator takes the labels the function stores as the possible targets.
- Some `switch` statements check a copy of the index (`index - 1`) and look up
  with the original. The first campaign mission crashed on one of these.
- Small loader stubs sit back to back with no padding between them.

`tests/test_discovery.py` rebuilds each case in a synthetic executable.

**Drawing.** The game draws in software: it composes 16-bit pictures in memory
and uses DirectDraw 1 only to copy and flip them. `ddraw.mm` implements those
surfaces in guest memory. The game keeps using a surface's address after
unlocking it, so a surface never moves. Each flip hands the newest picture to a
separate thread, which converts it and shows it through Metal.

**Input.** The map scrolls only when the pointer is on the outermost pixel of the
screen, which a pointer in a Mac window almost never hits. The port counts the
window's last point, and a margin of 40 points outside it, as that pixel. The
game also looks at the mouse buttons once a frame, while a trackpad tap presses
and releases at the same moment, so a release is held back for two frames.

**Driving it without a person.** With `SCIMITAR_CONTROL=FILE` the game carries
out the lines appended to a file (`click X Y`, `tap`, `drag`, `key`, `shot FILE.ppm`),
which is how the runs above were made. `SCIMITAR_HIDDEN=1` and `SCIMITAR_MUTE=1`
keep such a run off the screen and silent; `SCIMITAR_TRACE_WIN32=1` logs the
Windows calls.

## Layout

| Path | What |
|---|---|
| `src/main.cpp` | the port's entry point: loads the image and starts the game |
| `tools/prelink.py` | joins the executable and its DLL into one image |
| `engine/recomp/` | the x86-to-C++ translator and its coverage tool |
| `engine/runtime/` | guest memory, x87 and SSE arithmetic, calls between translated and native code |
| `engine/platform/win32/` | the Windows layer: DirectDraw, DirectSound, windows, files, timers, cursors |
| `engine/platform/src/` | Bink video, audio, Metal |
| `tests/` | tests on synthetic data |
| `docs/CRUSADER_WINDOWS.md` | facts about the game's files and how it uses Windows |

The engine also holds a Direct3D 9 layer, which this game does not use.

## Origin and license

The engine is copied from
[stronghold2-recomp](https://github.com/xeij/stronghold2-recomp), the same kind of
port of *Stronghold 2*, which took it from
[scimitar-recomp](https://github.com/T01iK/scimitar-recomp). [NOTICE](NOTICE)
lists what was changed at each step. The license is the GNU General Public
License, version 2 or later ([LICENSE](LICENSE)). The game is not covered by it.
