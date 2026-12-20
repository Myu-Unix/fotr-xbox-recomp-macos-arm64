# Setup and local layout

## Unpacking the disc

`unpackedISO/` holds the game files: the Xbox file system (XDVDFS) of your own dump, extracted. A Redump-style image
has a DVD-Video partition first, which is all macOS mounts; convert it to an `.xiso.iso` (for example with
<https://xiso.antangelo.com/>), then extract it with a tool such as `extract-xiso`. `ISO/` is a git-ignored place to
keep the image. Once `unpackedISO/` exists it is only read: nothing here writes to it.

## Derived output

- `extracted/textures/`: PNGs from every `.xpr`, mirroring the `unpackedISO/` paths, with a
  `manifest.json` per pack (index, name, format, size, file offset). Rebuild:
  `python3 tools/xpr_extract.py unpackedISO --root unpackedISO -o extracted/textures`
  (pure Python; takes several minutes for the whole disc).

## Python

The tools in `tools/` need only the standard library. `analyze_xbe.py` needs `capstone`, which
lives in a git-ignored virtualenv:

    python3 -m venv .venv && .venv/bin/pip install capstone
    .venv/bin/python analyze_xbe.py      # ~20 s; rewrites function-map/

## Third-party signature database

`tools/match_xdk.py` reads XbSymbolDatabase (Cxbx-Reloaded project, MIT code, ODbL signature data). It is a
git-ignored shallow clone; its code is never built or run, only its signature files are parsed:

    git clone https://github.com/Cxbx-Reloaded/XbSymbolDatabase.git third_party/XbSymbolDatabase
    git -C third_party/XbSymbolDatabase checkout 20eced544726f5558c5a408458f38a086cc4e543

Used at commit `20eced544726f5558c5a408458f38a086cc4e543` (2025-08-23). The pipeline, which `make map` runs (and
`make port`/`make test` when `function-map/functions.json` is missing or older than the analyzer, the matcher,
`symbols/manual.json` or the XBE):

    .venv/bin/python analyze_xbe.py     # function map
    python3 tools/match_xdk.py          # library-symbols.json (classifies matches against the map)
    .venv/bin/python analyze_xbe.py     # again, seeding the matched functions and labelling names

`function-map/` is git-ignored: it is derived from the game's code, and `library-symbols.json` from the signature
data (ODbL-1.0, see the README's Licence section).

## Dear ImGui (the settings menu)

The port's settings menu (`runtime/settings_ui.cpp`) uses Dear ImGui (MIT) with its SDL3 and SDL_Renderer3
backends, compiled by `make port`. A git-ignored shallow clone:

    git clone --depth 1 --branch v1.93.1 https://github.com/ocornut/imgui.git third_party/imgui

Used at v1.93.1, commit `1ddd7ee13d12cf2663ca175141e38398fab39711` (2026-11-26).

## Homebrew libraries

`make port` links Homebrew's SDL3, MoltenVK, glslang and Vulkan headers (`brew install sdl3 molten-vk glslang
vulkan-headers pkgconf`; the Makefile finds Homebrew with `brew --prefix`).

## Lifter and its tests

The `Makefile` drives `tools/lift.py` (capstone, so `.venv/bin/python`) and clang. Everything it produces goes under
`build/`, which is git-ignored: the lifted C is a translation of the game's code and is never committed.

| | |
|---|---|
| `build/recomp/` | Lifted C: the test units and `all.c`, the whole program |
| `build/obj/` | Object files (`all.o`) |
| `build/bin/` | The test programs; later the port's executable |

    make test        # CRT integer, CRT x87 math and SSE/MMX tests: expect "0 failures" three times (tools/test_lift.sh does the same)
    make census      # untranslated instructions over all functions (~25 s)
    make recomp      # whole program: lift (~30 s), clang -O1 (~50 s) -> build/obj/all.o
    make clean       # remove build/
    .venv/bin/python tools/lift.py --closure --names sqrt -o build/recomp/sqrt.c   # a function and its callees

The Makefile rebuilds a lifted unit when `tools/lift.py`, the function map or `symbols/manual.json` changes. It
compiles with `-ffp-contract=off`, because clang on arm64 would otherwise fuse multiplies and adds that x86 rounds
separately.

The analyzer also reads `symbols/manual.json`, the library functions named by hand (checked in, edited by
hand). A change there needs only the last step.
