# Miin

Miin is an SKSE plugin that tells you what was going on when Skyrim crashed or froze. A crash logger shows the code
that failed. Miin adds the story around it: where you were, what was loading, which menu was open, and what happened in
the seconds before.

*Miin* is "eye" in the dragon language.

```
=== Miin crash report ===
Raw:         code=C0000005 at=00007FF91A2B4C1A
When:        2026-01-05 21:47:48
What:        bad memory access, reading 00000000 (close to zero: usually an empty pointer)
Where:       SomePlugin.dll+4C1A, on a background thread
Mod:         Some Mod, version 1.2.0
Seen before: yes, 3 kept reports end in the same place, from 2025-12-28 20:11:03 to 2026-01-04 19:32:40
Last place:  Whiterun, outdoors (cell 00009655 Skyrim.esm), entered 13.2 s before
Loading:     no, the last loading screen closed 12.0 s before
Last menu:   Menu closed: InventoryMenu, 2.4 s before
--- What happened before the crash (oldest first) ---
  -13.266 s  21:47:35.041  Cells loaded: Wilderness x16, WhiterunExterior03 and 7 more; last (00009655 Skyrim.esm)
  -12.016 s  21:47:36.291  Menu closed: Loading Menu
  -4.910 s  21:47:43.397  Menu opened: InventoryMenu
  -2.402 s  21:47:45.905  Menu closed: InventoryMenu
--- Code that was running (crash first, then its callers) ---
  SomePlugin.dll+4C1A
  ...
--- Whose code that is ---
  SomePlugin.dll: from the mod "Some Mod", version 1.2.0 [build 65A1B2C3-00123000]
  ...
  Compared by: SomePlugin.dll+4C1A
--- Functions (added at the next launch, from the mods' own .pdb files) ---
  SomePlugin.dll+4C1A = SomePlugin::UpdateTarget+2A, Update.cpp line 88
```

It runs beside a crash logger and does not replace one. Keep [Crash Logger SSE AE
VR](https://www.nexusmods.com/skyrimspecialedition/mods/59818) or similar for the full call stack with names.

## What you get

| | Default | File |
|---|---|---|
| **Crash report**: the summary, the last events, and the code that was running | on | `Miin_crash.log` |
| **Freeze capture**: press F11 while the game hangs, and see where its threads are stuck (512 at most) | on | `Miin_dump.log` |
| **Freeze log**: when the game stopped drawing, for how long, and whether it was loading | on | `Miin_stalls.log` |
| **Frame timing**: slow frames shortly before a crash; with a freeze capture also a trace for [ui.perfetto.dev](https://ui.perfetto.dev) | on | `Miin_frames.json` |
| **Stutter details**: hints on what the main thread and the game were doing during a slow frame | off | `Miin_stalls.log` |
| **Script errors**: Papyrus errors, repeats counted, with where you were | off | `Miin_papyrus.jsonl` |
| **Frame statistics**: one line a minute | off | `Miin_framestats.csv` |
| **Near misses**: the last access errors before the crash | off | in the crash report |

Everything is written to SKSE's log folder, normally `Documents\My Games\Skyrim Special Edition\SKSE`; Miin's own log there
is `Miin.log`. The freeze log, freeze captures and frame statistics grow from session to session, and one over 8 MB is
started afresh. The next launch renames a crash report to
`Miin_crash-<date>-<time>.log`, and the newest 20 are kept.

## Install

1. You need [SKSE](https://skse.silverlock.org/) and [Address Library for SKSE
   Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444), and the current [Visual C++ runtime
   (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe) if you do not have it.
2. Download `Miin-<version>.zip` from the [releases](https://github.com/WraithFallen/Miin/releases) and install it with your
   mod manager, or build it yourself (see below).
3. By hand: put `Miin.dll` in `Data\SKSE\Plugins`. `Miin.ini` is optional: it lists every setting at its default, with an
   explanation. Keep `Miin.pdb` beside the DLL if you want crash logs to name Miin's own functions.

**Tested on Skyrim 1.6.1170 only**, on one machine, with a large modlist. The code also has the numbers for 1.5.97, but
the current version has not been run there. On every other version Miin leaves the frame hook out and says so in
`Miin.log`; the freeze log and frame timing are then off. The rest is meant to work there but is untested, VR included, and
needs the Address Library file for exactly your version: without it the game stops at startup.

## Reading "Mod", "Seen before" and "Functions"

- **Mod** is where the DLL that failed comes from. With Mod Organizer 2 that is the name of its folder. When every mod is
  installed into one Data folder, the line is **Plugin**, the name the plugin gives itself, or **File** when it gives none.
- **Seen before** compares places, not causes, with the kept reports (the newest 20). The same place in the same build of the
  same file counts as the same crash; builds are told apart by the file's link time and size. Reports from before 0.1.14 do
  not say which build it was, so on their own they only make it "probably". A crash inside Windows or the C++ runtime is
  compared by the first code outside them. If the game was already closing, the report says so: such a crash is untidy, but
  it did not end your play.
- **Functions** are added when you start the game again, for mods that ship a `.pdb` file beside their DLL. Miin opens only
  that file, and only when it is the one the DLL was built with. It sets up no download. A DLL that changed since the crash is
  skipped, because its names would be wrong.

## What it cannot do

- It records what happened. It does not name the guilty mod: "Mod" is where the crash surfaced, which is often not where it
  began, and being near a crash does not make something its cause.
- A crash can be so sudden that no plugin gets to write anything, for example when the process is killed from outside.
- "Code that was running" is read from the crashed thread. When nothing but the crash itself can be read, Miin says so and
  lists addresses found on the stack, if there are any. When the list breaks off later, Miin says that too if it noticed.
- A freeze capture is one look at each thread, taken one after the other, with threads at the same place grouped together. The freeze key works while another window is
  in front too, so pick a key you do not use elsewhere (`HangDumpKey`).
- With the game window in the background the game may stop drawing on purpose. The freeze log notes whether the window
  had focus and does not hide such entries.
- If another plugin replaces Miin's frame hook without passing the call on, Miin stops reporting freezes and says so.

## How it catches crashes

Windows keeps one last-chance crash handler, and the last plugin to register wins. The game sets its own at startup, and
some crash loggers put theirs back on every error. So Miin registers again at the moment of the error, writes its report
first, and passes the crash on to the handler that was there before. In our tests with Crash Logger 1.29.2 both reports
were written for a bad memory access and for a simulated fail-fast error; for a stack overflow only Miin's was. A real
fail-fast ends the process without asking anybody, so neither can record it.

The report is written without allocating memory or calling the game: names, plugins and cells are copied while the game
is healthy.

Some crashes reach no handler at all. Windows looks for one by walking back through the callers, and code that a plugin
wrote at run time often lacks the data for that walk. The game then vanishes without any crash log. Miin makes the same
walk first, and writes its report when it finds that nobody will be asked. That is a prediction, and such a report says so:
if the game went on, the error was handled after all. Miin writes at most three of these in a session. "Seen before" counts them apart, as "only predicted". When the walk gives no clear answer Miin stays silent, so some of these
crashes still leave nothing.

## MiinWatch (optional)

`MiinWatch.exe` is a small separate program for hard freezes. It watches Miin's heartbeat from outside the game, so it needs
`StallWatch=1` and `FrameProfiler=1` (the defaults). When the
game stops, it writes which thread waits for which (Windows' Wait Chain Traversal) and a minidump.

```
MiinWatch.exe --wait SkyrimSE.exe --out <folder>
```

It reacts to a freeze that Miin reports, or when Miin itself has been silent for 10 seconds (longer during a load). In one
run it writes at most five reports and tries at most two minidumps.

A minidump contains pieces of the game's memory. Look at it before you share it.

## Building

You need Visual Studio 2022 or its Build Tools (C++ workload), CMake 3.21 or newer (Visual Studio's own will do), git, and
[vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.

```powershell
.\build.ps1            # fetches CommonLibSSE-NG at the pinned commit, builds build\Release\Miin.dll
.\build_core_test.ps1  # the offline tests; no game needed
MiinWatch\build.cmd    # optional: MiinWatch\dist\MiinWatch.exe
```

## Adding your own module

A module derives from `IDiagnosticModule` (`src/IDiagnosticModule.h`). Create `src/LocalModules.h`:

```cpp
#pragma once
#include "MyModule.h"

namespace miin {
inline void registerLocalModules(DiagnosticCore& core) noexcept {
    core.registerModule(&MyModule::Get());
}
}
```

and a `local.cmake` that adds your sources with `target_sources(${PROJECT_NAME} PRIVATE ...)`. Both are picked up when they
exist and are ignored by git.

Other plugins can read Miin's counters through the exported `Miin_Stats(char* buffer, int length)`. It writes JSON and
returns the length it needs without the closing zero, or -1 after an error (see `src/main.cpp`). [Conduit](https://github.com/WraithFallen/Conduit) and
[Oculory](https://github.com/WraithFallen/Oculory) use Miin when it is there; neither is needed.

## Licence

Copyright (C) 2026 WraithFallen. GPL-3.0-or-later, see [LICENSE](LICENSE). The source of every download, the libraries
it is linked with included, stands beside it on the [releases](https://github.com/WraithFallen/Miin/releases) page as
`Miin-<version>-source.zip`. Credits and third-party notices: [NOTICE.md](NOTICE.md).

This is a snapshot of a personal project, written with AI assistance and shared as is.
