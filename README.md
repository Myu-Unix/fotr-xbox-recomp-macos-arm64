# fotr-xbox-recomp-macos-arm64

![The port running in Bag End](screenie_fotr.png)

Reverse-engineering *The Fellowship of the Ring* (Xbox, 2002, title ID `0x56560005`).

## Goal

A **native port of the game** by static recompilation: the game code in `Default.xbe` recompiled into a
native executable, the Xbox kernel and XDK libraries replaced by a host runtime, running on the unmodified
assets from the original Xbox dump. Target: **macOS on Apple silicon, Vulkan renderer**. See [docs/roadmap.md](docs/roadmap.md).

## Status

**Experimental.** The recompiled game boots, plays its movies and menus, and runs in real-time 3D with sound and
gamepad input: a new game reaches Bag End and Hobbiton, and other areas load. Nobody has played it to the end yet.
It is research code: expect bugs, crashes and missing pieces. Progress and known problems:
[docs/roadmap.md](docs/roadmap.md).

> **Saves are not safe yet.** A truncated or damaged save can stop the game at boot, because the C++ exceptions the
> game uses to recover from it are not handled yet. Keep a copy of `build/hdd/` if your progress matters to you, and
> delete the damaged save (or the whole `build/hdd/`) if the game stops at boot.
>
> **60 FPS is experimental** and off by default: the game runs at its original 30 FPS. The `60fps` setting doubles
> the frame rate, but the gameplay timing at 60 FPS has not been fully tested.

> **No game data is included.** You need your own legally dumped copy of the game. Nothing derived from the game's
> code or assets is in this repository: the function map, the lifted C, the build and the extracted files are made on
> your machine, from your copy, and stay there.
>
> **There are no prebuilt binaries.** The executable contains the recompiled game, so it is built on your machine
> from your own copy and must not be shared.
>
> This project is not affiliated with, endorsed or sponsored by the game's developer or publisher (Vivendi Universal
> Games, Black Label Games), the holders of the rights to *The Lord of the Rings*, or Microsoft. *The Lord of the
> Rings*, *The Fellowship of the Ring* and the names in them are trademarks of their respective owners; Xbox is a
> trademark of Microsoft. They are used here only to name the game this project works with.

## Getting started

This takes about 15 minutes, most of it downloads and compiling. You build the port yourself, from your own copy of
the game: nothing here contains the game.

**You need**

- A Mac with Apple silicon (M1 or later).
- About 4 GB of free disk space: 3 GB for the game files, 200 MB for the build.
- Your own dump of the **PAL (European) release** of *The Fellowship of the Ring* for Xbox (languages
  En/Fr/De/Es/It). Other releases are untested and will probably not work: the port is built against that exact
  `Default.xbe`.

### 1. Install the tools

```sh
xcode-select --install                     # Apple's command line tools (clang, make, git), if not installed yet
```

Then install [Homebrew](https://brew.sh) if you don't have it, and the libraries the port uses:

```sh
brew install sdl3 molten-vk glslang vulkan-headers pkgconf cmake
```

(`cmake` is only for building `extract-xiso` in step 3. A Homebrew outside `/opt/homebrew` is found through
`brew --prefix`, or pass `make BREW=...`.)

### 2. Get this repository and its helpers

```sh
git clone https://github.com/Myu-Unix/fotr-xbox-recomp-macos-arm64.git
cd fotr-xbox-recomp-macos-arm64                              # every command below runs from this folder

python3 -m venv .venv && .venv/bin/pip install capstone
git clone --depth 1 --branch v1.93.1 https://github.com/ocornut/imgui.git third_party/imgui
git clone https://github.com/Cxbx-Reloaded/XbSymbolDatabase.git third_party/XbSymbolDatabase
git -C third_party/XbSymbolDatabase checkout 20eced544726f5558c5a408458f38a086cc4e543
```

Capstone decodes x86 for the recompiler. Dear ImGui draws the settings menu. XbSymbolDatabase is only read: its
signature files name the Xbox library functions inside your `Default.xbe`.

### 3. Extract the game files

The port reads the game's files from a plain folder, `unpackedISO/` in this repository. macOS can't open an Xbox
disc image itself (it only sees a small video partition), so extract it with
[extract-xiso](https://github.com/XboxDev/extract-xiso):

```sh
git clone https://github.com/XboxDev/extract-xiso.git ../extract-xiso
git -C ../extract-xiso checkout 0a18705fee3db479e5d640b33096e0a560acdf7f      # the version tested here (v2.7.1+)
cmake -S ../extract-xiso -B ../extract-xiso/build && cmake --build ../extract-xiso/build
../extract-xiso/build/extract-xiso -x -d unpackedISO "path/to/your image.iso"
```

It reads a full disc image (Redump style) or an `.xiso`; `-l` instead of `-x` only lists the files (592, 3.19 GB for
this release).

Then check that you have the right game, and that it is complete:

```sh
shasum -a 256 unpackedISO/Default.xbe
# expected: 5615476b0ab924fdf8845edbfe81d4fbcf7b8aea6c131df51a67315841e5a8d9
ls unpackedISO/Scenes/Media/Music*.xpa    # expected: Music1.xpa Music2.xpa Music3.xpa
```

A different hash means a different release or a modified game: the build may fail or the game may crash.
Missing `Music*.xpa` files (one extraction lost them) mean a game without music: extract again.

The port never writes to `unpackedISO/`.

### 4. Build

```sh
make map      # analyses your Default.xbe (about a minute): finds every function, writes function-map/
make port     # recompiles the game to C and builds it with the runtime (a few minutes): build/bin/fotr
```

A successful build ends with a `clang ... -o build/bin/fotr` line and no error. `make test` (optional) runs the
recompiler's own tests; each line should say `0 failures`.

### 5. Play

```sh
build/bin/fotr
```

Run it from the repository's folder: the settings file `fotr.ini` and the Xbox hard disk (saves) are kept relative
to the current folder. To start it from the Dock instead, `make app` makes `~/Applications/FOTR.app`, a
launcher that runs `build/bin/fotr` from this folder (its output goes to `build/fotr.log`); drag it to the Dock.
For an icon, put a PNG at `fotr-icon.png` in the repository root (git-ignored) before `make app`, for instance
[Icon Lord of the Rings - Fellowship of the Ring](https://www.deviantart.com/alexielios/art/Icon-Lord-of-the-Rings---Fellowship-of-the-Ring-522149568)
by Alexielios (log in to DeviantArt to download it). It is not included here: it is the artist's work, with no
licence given. A window opens; the logo movies play (`skip_movies = 1` in `fotr.ini` skips them), then the
main menu. The first run writes `fotr.ini` with every setting commented; the F2 menu changes the common ones
while you play.

Saves go to `build/hdd/`. **Back that folder up** if your progress matters (see Status above), and keep it when
you rebuild: `make clean` deletes all of `build/`, saves included.

### Controls

| | |
|---|---|
| Gamepad | Any pad SDL3 knows (Xbox, PlayStation, Switch Pro, ...), mapped as an Xbox controller |
| Keyboard (when no gamepad is connected) | Left stick WASD, right stick arrows, D-pad T F G H; A Space, B E, X Q, Y R, Black C, White Z; triggers Left Shift and Right Shift (or Tab); Start Return, Back Escape or Backspace; stick clicks V and B |
| F1 | Info overlay: frame rate, GPU, renderer, audio output |
| F2, or Back+Start on a pad (Share+Options), or the touchpad click on a PlayStation pad | Settings menu |
| Ctrl-C in the terminal, or closing the window | Quit |

### Settings (`fotr.ini`)

Read at start; the F2 menu saves its changes there. Each line can be overridden for one run by an environment
variable `FOTR_<KEY>`, e.g. `FOTR_SKIP_MOVIES=1 build/bin/fotr`.

| Key | Values | |
|---|---|---|
| `disc` | path | The extracted disc (default `unpackedISO`) |
| `hdd` | path | The Xbox hard disk: saves and the game's cache (default `build/hdd`) |
| `lang` | `en`, `de`, `fr`, `es`, `it` | The console language: subtitles, voices, menus and movies. At the next start |
| `60fps` | `0`, `1` | The original 30 FPS (default), or 60 FPS (experimental: gameplay timing at 60 is not fully tested) |
| `widescreen` | `0`, `1` | The game's own 16:9 mode |
| `skip_movies` | `0`, `1` | Skip the logo movies and cutscenes |
| `bilbo` | `0`, `1` | For fun: play as Bilbo (Frodo with Bilbo's model, from Rivendell). Run `make bilbo` once first. He has only his own few animations, so he walks through attacks and jumps. At the next start |
| `overlay`, `debuglog` | `1`, `0` | The F1 overlay and the game's debug log panel |

Developer switches (tracing, warps, scripted input) are environment variables only: [docs/runtime.md](docs/runtime.md).

## Troubleshooting

| Problem | What to do |
|---|---|
| `make map`: `unpackedISO/Default.xbe not found` | Step 3: the game files must be in `unpackedISO/` in this folder, with `Default.xbe` at its top. |
| `make map`: `third_party/XbSymbolDatabase not found`, or `make port`: `imgui.h` not found | Step 2: the clones go in `third_party/`, from the repository's folder. |
| `make map`: `No module named 'capstone'` | Step 2: create `.venv` and install `capstone` in it. |
| `make port`: `SDL3/SDL.h` or `vulkan/vulkan.h` not found | Step 1: the Homebrew packages. Check that `pkg-config --cflags sdl3` prints something. |
| The game stops at boot, or right after loading a save | A damaged save (saves are not safe yet). Move `build/hdd/` away and start again; keep the copy to report it. |
| No music in the menus or in Bag End | `Music1.xpa` to `Music3.xpa` are missing from `unpackedISO/Scenes/Media/`: extract the disc again. |
| The window closes at once, the terminal says `HalReturnToFirmware` | The game could not find its files or its hard disk: run from the repository's folder, or give the disc's path (`build/bin/fotr path/to/unpackedISO`). |
| Short stutters when entering a new area | Known: shaders are compiled the first time they are used, and not cached yet. |
| The game is too fast or misbehaves at 60 FPS | Set `60fps = 0` in `fotr.ini` (the default), or in F2. 60 FPS is experimental. |

### Reporting a bug

Say what you did and what happened, and attach:

- the terminal output (the port prints its log there; `build/bin/fotr 2>&1 | tee fotr.log` saves a copy),
- any `build/hang-*.log`: when the picture freezes for more than 10 seconds the port writes a report there,
- your `fotr.ini`, and your Mac's model and macOS version,
- for a crash or freeze at a given place, a save from just before it (`build/hdd/`), if you can.

### Known issues

- Nobody has played the game to the end on the port yet: later areas may have problems no one has seen.
- Saves are not safe (see Status). A damaged save stops the game at boot.
- Short stutters (20-180 ms) the first time an area or effect is drawn.
- The renderer draws at the game's own resolution only (640x480, scaled to the window).

## Licence

Copyright (C) 2026 Myu-Unix

This project is free software: you can redistribute it and/or modify it under the terms of the
**GNU General Public License as published by the Free Software Foundation, either version 2 of the
License, or (at your option) any later version** (GPL-2.0-or-later). The licence text is in [`LICENSE`](LICENSE).

**A built `fotr` falls under GPLv3.** It links components that are not compatible with GPLv2-only: MoltenVK and
parts of glslang (Apache-2.0). GPL-2.0-or-later allows that combination under version 3; the GPLv3 text is in
[`COPYING.GPLv3`](COPYING.GPLv3). In any case a built `fotr` contains the recompiled game and must not be
distributed (see above).

Third-party components keep their own licences. None of them is included in this repository: they are fetched or
installed by the steps above.

| Component | Used for | Licence |
|---|---|---|
| [Dear ImGui](https://github.com/ocornut/imgui) (`third_party/imgui`, compiled in) | The F2 settings menu | MIT |
| [SDL3](https://libsdl.org) (Homebrew, linked dynamically) | Window, input, audio output | zlib |
| [MoltenVK](https://github.com/KhronosGroup/MoltenVK) (Homebrew, linked dynamically) | Vulkan on Metal | Apache-2.0 |
| [glslang](https://github.com/KhronosGroup/glslang) (Homebrew, linked dynamically) | GLSL to SPIR-V for the renderer's shaders | BSD-3-Clause, Apache-2.0 and others (its `LICENSE.txt`) |
| [Vulkan headers](https://github.com/KhronosGroup/Vulkan-Headers) (Homebrew) | The Vulkan API | Apache-2.0 or MIT |
| [Capstone](https://www.capstone-engine.org) (pip, build tools only) | x86 decoding in the analyzer and the lifter | BSD-3-Clause |
| [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) (`third_party/XbSymbolDatabase`, read at build time) | Names of the Xbox library functions | Code MIT; signature data ODbL-1.0 |

**XbSymbolDatabase attribution.** `make map` writes `function-map/library-symbols.json`, a database derived from
XbSymbolDatabase's signature data (© the XbSymbolDatabase authors, the Cxbx-Reloaded project), which is made
available under the [Open Database License (ODbL) v1.0](https://opendatacommons.org/licenses/odbl/1-0/). The derived
file is made on your machine and is not part of this repository; if you share it, the ODbL applies to it.

**Acknowledgement.** The port's own GPU and audio emulation (`runtime/gpu/`, `runtime/audio/`) were written with
[xemu](https://xemu.app)'s source code as a reference for the hardware's behaviour (register layouts and their
meaning). They contain no code from xemu.

The game itself is not covered by any of this: no game data is distributed, and everything in `function-map/`,
`extracted/` and `build/` is derived from your own copy.

## Start here (research documents)

| Doc | What |
|---|---|
| [docs/roadmap.md](docs/roadmap.md) | **Goal, milestones, progress and current focus.** Read this first |
| [docs/file-index.md](docs/file-index.md) | Inventory of the unpacked disc, by extension, folder and scene (generated) |
| [docs/formats.md](docs/formats.md) | File format notes: `.xpr` (decoded), `.xpb`, others |
| [docs/recompilation.md](docs/recompilation.md) | Port target (macOS arm64, Vulkan), lifter design, CRT validation results, census of untranslated instructions |
| [docs/runtime.md](docs/runtime.md) | The runtime that replaces the Xbox kernel and hardware (GPU registers, input, sound), the port executable (`make port`), how far the game runs |
| [docs/xbe-analysis.md](docs/xbe-analysis.md) | Static analysis of `Default.xbe`: header, sections, imports, strings |
| `function-map/report.md` | Function map, generated by `make map` from your `Default.xbe`: entry sources, exception handling, no-return functions, coverage per section, gap classes |
| [docs/setup.md](docs/setup.md) | Unpacking the disc, the third-party checkouts, the local layout |
| [metadata/abbreviations.md](metadata/abbreviations.md) | Glossary |

## Tools

| Script | Purpose |
|---|---|
| `tools/xpr_extract.py` | XPR0 texture packs → PNG + `manifest.json` (pure Python) |
| `tools/lua_dis.py` | Lists and disassembles the Lua 4.1-work scripts in a scene's `lua.bin` (pure Python) |
| `tools/dialog_text.py` | Dumps `dialog/*.bin` subtitle/HUD text: id, voice cue, text (pure Python) |
| `tools/build_index.py` | Regenerates `docs/file-index.md` |
| `tools/match_xdk.py` | Names XDK library functions and kernel imports with XbSymbolDatabase signatures → `function-map/library-symbols.json` (see [setup.md](docs/setup.md)) |
| `tools/disasm.py` | Disassembles `Default.xbe` at an address with signature, hand and kernel names labelled; `--callers` (needs `capstone`: `.venv/bin/python`) |
| `tools/lift.py` | Lifts functions of `Default.xbe` to C (`--names strlen …`, `--closure`, `--all`, `--census`); output in `build/recomp/` (needs `capstone`) |
| `Makefile` | Builds into `build/` (git-ignored): `make test` lifts the tested functions and runs `tests/*_test.c` against host semantics; `make recomp` lifts and compiles the whole program; `make port` links it with the runtime into `build/bin/fotr`; `make census`. `tools/test_lift.sh` = `make test` |
| `runtime/` | Host side of lifted code: x86 integer (`x86.h`), x87 (`x87.h`) and SSE/MMX (`simd.h`) semantics, guest memory and XBE loading (`guest.c`), the Xbox kernel replaced (`kernel.c`), replaced XAPI functions (`xapi.c`), trapped device registers (`mmio.c`), the NV2A GPU under D3D (`nv2a.c`, `gpu/`), the audio processor (`apu.c`, `audio/`), XInput replaced (`xinput.c`), the port's `main.c` |
| `symbols/manual.json` | Library functions named by hand where signatures miss (game-facing entry points and the whole C runtime), with evidence and confidence; `analyze_xbe.py` labels and seeds them |
| `analyze_xbe.py` | Builds `function-map/` from `Default.xbe`: code discovery and coverage (needs `capstone` in `.venv`, see [setup.md](docs/setup.md)) |
| `scan.py` | Ad-hoc string → XPR0 block lookup in a `.xpb`: `python3 scan.py <file.xpb> <word>` |

`ISO/`, `unpackedISO/`, `extracted/`, `function-map/` and `build/` are git-ignored (game data, and what is derived
from it: assets, the function map, the lifted program).
