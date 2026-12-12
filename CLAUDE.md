# Working rules for this repository

## Publishing
- Meant to be public. Push, add remotes or publish only when asked.
- Nothing personal or machine-specific: no home paths, device IDs or email
  addresses. Use placeholders in docs.

## Game files never enter the repo
- Never commit Firefly's, RAD's, Microsoft's or anyone else's binaries, data,
  generated code or disassembly dumps. `.gitignore` blocks the usual names.
- Tests run from synthetic data alone (`tests/`), so they pass without the game.
- Work that needs the game reads it from outside the repository: by default
  `../steam_depot/40970/game`, Steam depots 40971 (base) and 40977 (English) of
  app 40970, merged into one folder.

## The engine
- `engine/` holds the translator, runtime, Windows layer and Direct3D 9 on
  Metal, copied from stronghold2-recomp, which took it from scimitar-recomp
  (GPL-2.0-or-later). This repository is standalone. Keep NOTICE current when
  the engine changes.

## Target (reference facts)
- `Stronghold Crusader.exe`: PE32, MSVC 2005, image base 0x400000, no
  relocations, SHA-1 `012e9d55dac04b23ed9a334c975d3a5b6287020b`. More in
  docs/CRUSADER_WINDOWS.md.
- To drive a run without a person: `SCIMITAR_HIDDEN=1 SCIMITAR_MUTE=1
  SCIMITAR_CONTROL=FILE build/shc`, then append lines (`click X Y`, `key CODE`,
  `shot FILE.ppm`) to FILE; engine/platform/win32/input.cpp lists them.

## Check
```bash
cmake -S . -B build && cmake --build build -j 10 && ctest --test-dir build --output-on-failure
```
