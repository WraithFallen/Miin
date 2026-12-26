# Notices

Miin and MiinWatch, Copyright (C) 2026 WraithFallen. Miin as a whole is licensed under the GNU General Public License v3.0 or later (see [LICENSE](LICENSE)). This repository
contains no third-party source and no binaries. The projects below are fetched when you build, or were a source of facts
and ideas. The download under Releases carries the licence texts of the linked libraries in its `Docs` folder. `Miin-<version>-source.zip` beside it holds the matching source of
Miin, MiinWatch and those libraries. If you hand out a built `Miin.dll`, include the licence texts of the libraries it is linked with and
offer the matching source.

## Linked into the plugin

| Project | Licence |
|---|---|
| [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG), commit b93280e | [MIT](https://github.com/CharmedBaryon/CommonLibSSE-NG/blob/b93280e832f263dbef44e44cbe2936622a02f91a/LICENSE), Copyright (c) 2018 Ryan-rsm-McKenzie |
| [spdlog](https://github.com/gabime/spdlog) | [MIT](https://github.com/gabime/spdlog/blob/v1.x/LICENSE) |
| [{fmt}](https://github.com/fmtlib/fmt) | [MIT with an exception for binaries](https://github.com/fmtlib/fmt/blob/master/LICENSE) |
| [rapidcsv](https://github.com/d99kris/rapidcsv) | [BSD-3-Clause](https://github.com/d99kris/rapidcsv/blob/master/LICENSE) |

## Facts and ideas

- **[hdtSMP64 (FSMP)](https://github.com/DaymareOn/hdtSMP64)**, GPL-3.0: `src/Hooks.h` publishes the Address Library ids
  and offsets of the `Main::Update` call that Miin's frame timing uses.
- **TheWatcher** and **Hitch Hunter** (Nexus Mods): the ideas of watching for frames that stop coming, sampling the main
  thread during a freeze, and splitting a slow frame into running and waiting. Miin's code for these is its own.
- **[CrashLoggerSSE](https://github.com/alandtse/CrashLoggerSSE)**: reading how it keeps its crash handler installed
  showed how to work beside it.
