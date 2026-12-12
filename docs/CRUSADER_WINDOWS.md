# Stronghold Crusader HD (Windows): notes

Facts about the Steam release and how it uses Windows, for work on the port.

## Files

- Steam app 40970, depots 40971 (base) and 40977 (English), build 23642120.
- `Stronghold Crusader.exe`: PE32, 8,376,320 bytes, SHA-1
  `012e9d55dac04b23ed9a334c975d3a5b6287020b`; linker 8.0 (MSVC 2005) with the C
  runtime linked in; image base 0x400000; no relocations, no TLS, no DRM. The
  menu shows version 1.41.
- `Mss32.dll` (Miles, 2001) has relocations. The prelinker puts it at 0x03000000.
- `binkw32.dll` is replaced by native code over FFmpeg. `shfolder.dll` and
  `unicows.dll` are not needed.

## Translation

- 5,837 of 5,838 functions translate, with 645 jump tables. `sub_0053004d` is
  data that decodes as code.
- `sub_0044d3d0` and `sub_0044fbf0` are the sprite loops. Their jump tables
  (0xc9a510, 0xd7d250, 0xc9a490, 0xb98710) are in zero-filled memory; the
  functions fill them on first use, and 0x44cc30 clears them.
- 0x57c815 to 0x57c8ce are loader stubs of the Unicode layer (`push`...,
  `call`, `jmp [slot]`) with no padding between them. Only words in `.data` point
  at them, one of them the last word of the section's file data, which is why the
  prelinker keeps whole words when it trims trailing zeros.
- Words in `.rdata` that look like code addresses and are not functions are
  mostly UTF-16 text, plus the C runtime's exception handlers, which only run
  when an exception unwinds.

## Display

- DirectDraw 1, 16-bit. The primary surface has one back buffer (caps 0x218).
  There are two system-memory surfaces (0x840): one of the screen's size, and one
  of 4056x2076.
- The game takes its full-screen path when the desktop is not 16-bit, so
  `GetDeviceCaps` reports 32.
- On start it makes an 800x600 window, then sets the display mode (1920x1200
  by default) and the window follows. `set_display_mode` makes
  `GetSystemMetrics` report the mode.
- It creates its window visible and waits for the activation messages before it
  draws, so `CreateWindowExA` must show and activate it.

## Input

- Buttons, moves and the wheel come as window messages; arrow and modifier keys
  are polled with `GetAsyncKeyState`. The window class does not ask for double
  clicks.
- WM_LBUTTONDOWN and the others only set bits (0x468030), which the game reads
  once a frame (0x468100): a press and release pumped together are lost.
  `PeekMessageA` holds a release back for two frames.
- In the army panel, a left click on a troop type keeps only that type and a
  right click removes it (manual, "Army Interface Panel"). A right click on the
  lord does nothing.
- The map scrolls at x = 0, y = 0 and the last column and row only.

## Map borders

Where the building preview appears, sampled on a grid with the view in the
bottom-right corner of *A Mighty Oasis* (woodcutter's hut):

| Screen | View's right and bottom limit | Buildable |
|---|---|---|
| 800x600 | reference | everywhere on screen |
| 1920x1200 | about 290 and 170 pixels further | not in the outer strip (from x 1400-1600, y 900-1000) |

At the top-left corner the preview appears to within 100 pixels of the edge at
1920x1200. The limit comes from the game's own code; the routine was not found.

## Sound

- Miles plays through DirectSound. A 50 ms `timeSetEvent` callback (0x47b510)
  feeds it.
- `fx/music/*.raw` is 16-bit stereo PCM without a header. `astrongspice.raw` was
  measured at 22,050 Hz: captured output matched the file with a correlation of
  0.995 to 1.000 at six points over 28 seconds, at a constant offset.
- The game asks for `fx\wind_short4wav`, a typo of its own. The open fails, as on
  Windows.

## Saves

- `My Documents\Stronghold Crusader`: `crusader.cfg`, `Saves`, `Maps`. The
  path goes through `GetShortPathNameW`.
- The load list shows times in UTC: the game does not convert them.
