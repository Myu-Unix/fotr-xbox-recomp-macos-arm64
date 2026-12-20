# Runtime: the kernel and the hardware replaced, and how far the game runs

_Started 2026-12-14. Milestone 5: what replaces the Xbox kernel and the hardware-facing libraries, and how far the
recompiled program runs on it. Progress is tracked in [roadmap.md](roadmap.md); the lifter is in
[recompilation.md](recompilation.md)._

## The port executable

`make port` links the whole lifted program (`build/obj/all.o`, from `make recomp`) with `runtime/` into
`build/bin/fotr`:

Settings come from `./fotr.ini` (`runtime/config.c`, 2026-12-15), written with commented defaults on the first run
and updated by the F2 menu: `disc`, `hdd`, `lang`, `60fps`, `widescreen`, `skip_movies`, `bilbo`,
`overlay`, `debuglog` (the table is in the [README](../README.md#settings-fotrini)). Each key `k` is exported at start as
`FOTR_<K>` unless that variable is already set, so the environment overrides the file for one run and the runtime keeps
reading its settings with `getenv`. The language and player rows in F2 only edit the file (they apply at the next
start). The switches below that are not in that list stay environment-only.

    build/bin/fotr [unpackedISO]          # FOTR_TRACE=1 logs threads, file opens, directory reads (and lookups that find nothing), DSOUND/XInput
                                          #   objects; 2 every kernel call; 3 also their results
                                          # FOTR_HDD=dir: the hard disk (default build/hdd)
                                          # FOTR_WINDOW=0: no window; FOTR_SHOT=dir[:s]: a BMP every s seconds
                                          # FOTR_SHOT_AT=900,1200-3000/300: shots after those Swaps (dir/sNNNNNN.bmp)
                                          # FOTR_FIXED_STEP=1: 1/30 s a frame, seed 0: runs repeat (frame comparison)
                                          # FOTR_NV2A_DEBUG=1: scan-out parameters once a second
                                          # FOTR_NV2A=1-3: the GPU's method census
                                          #   and new surfaces; FOTR_NV2A_TINT=1: its colour clears in a colour per
                                          #   surface shape (shows the path works while every clear is black)
                                          # FOTR_DEBUGLOG=1: debug log panel
                                          # in the window: F1 overlay, F2 or pad Back+Start / touchpad click settings menu (scale, frame rate, widescreen, debug log, arena)
                                          # FOTR_PAD="poll:buttons,...": scripted gamepad (below)
                                          # FOTR_APU=1: log APU and AC'97 register accesses; FOTR_APU_DEBUG=1:
                                          #   the voices played once a second (list, format, mixbins, volumes), the GP mailbox
                                          # FOTR_AUDIO_WAV=file: what is played, also written to a WAV file
                                          # FOTR_ARENA=1-3: warp to a combat test arena at the next area change
                                          #   (FOTR_ARENA_AT=n: at the n-th frame instead)
                                          # FOTR_WARP=area,region,text: the same for any area, e.g. 2nd_Hall,Moria,Trans_Rivendell_Moria
                                          # FOTR_GIVE=item,...: AddToInventory just before an FOTR_ARENA_AT warp (Ring: the One Ring)
                                          # FOTR_RINGLOG=1: the player's Ring targets (hidden areas), their distance and positions
                                          # FOTR_TELEPORT=x,y,z: move the player there, 100 Ring updates after the first area loads
                                          # FOTR_GOTO=g:x,y;p:bits:n;w:n: autopilot (walk to, hold buttons, wait); FOTR_WHERE=name,...
                                          # FOTR_SKIP_MOVIES=1: the logos and cutscenes are absent and skipped; the main menu's
                                          #   movies (start_menu.xmv: its music; attract.xmv) still play
                                          # FOTR_BILBO=1: play as Bilbo; disc files with a copy under build/mods/bilbo
                                          #   (`make bilbo`, tools/bilbo_mod.py) are read from there (kernel.c mod_path)
                                          # FOTR_LANG=en|de|fr|es|it: the system language the game reads (default en)
                                          # FOTR_60FPS=1: present every vertical blank (60 FPS, experimental) instead of
                                          #   every second one (30 FPS, the original; the default again since 2026-12-20)
                                          # FOTR_WIDESCREEN=1: the game's own 16:9 mode from boot (also in F2);
                                          #   FOTR_WIDESCREEN_AT=n: switch at the n-th frame (tests)
                                          # FOTR_FPSLOG=1: swap rate and frame time split every 5 s on stderr;
                                          #   frames over 70 ms (FOTR_FPSLOG_MS) with host time per kind, stall stacks
                                          # FOTR_DIRTY_HASH=1: video memory dirty tests hash every page (the pre-write-tracking
                                          #   path, for comparisons)
                                          # FOTR_WATCHDOG=s: a freeze report after s seconds without a frame
                                          #   (default 10, 0 off); Ctrl-C quits, with a report if it cannot
                                          # sound plays through SDL3's default output device

`runtime/main.c` reserves the 4 GiB guest space, copies the XBE header and sections to their addresses, installs
the kernel (below), the GPU (`nv2a_init`) and the APU, runs the XBE entry point (`0x751A6`, `mainCRTStartup`) on a
guest thread, and shows the picture in a window on the main thread (`runtime/display.c`). It stops at the
first kernel function the runtime does not provide, or at a guest fault, and prints the kernel calls that led there
and the chain of lifted functions on the host stack (`guest_backtrace`: lifted functions are host functions named
`f_XXXXXXXX`, so the innermost-first list of addresses is the guest call chain, tail calls excepted).

**Window settings (2026-12-15, `runtime/display.c`, `runtime/settings_ui.cpp`).** F2, or on a gamepad Back+Start
or the touchpad click (PlayStation pads; not Guide, which macOS takes for Game Center even when it is off), opens the settings menu: a Dear ImGui window (third_party/imgui, MIT, its SDL3 and SDL_Renderer
backends) drawn over the frame before the present, with the game's letterboxed logical presentation switched off
meanwhile. Each setting is a row "label < value >" (no drop-down lists: three presses each on a gamepad); the row
takes left/right from ImGui's navigation (`SetKeyOwner`). Gamepad: up/down choose, left/right change, A steps to the
next value, B closes; keyboard: arrows, Space or Return, Escape; mouse: the arrows or the row. The focused row's
description shows under the rows. ImGui runs only while the menu is open. The game gets no input while it
is open, nor after it closes until every button and key is released, so the B that closes it does not reach the game.
Back+Start: whichever is pressed first reaches the game for those frames. The items:
- *Resolution scale* 1x-4x: xemu's surface scale (`nv2a_set_surface_scale_factor`). The game's surfaces are rendered
  at n times their size. At 1x the window shows the surface downloaded into guest memory, as before. Above 1x the
  download would come back at native size, so xemu's display pass (`vk/display.c`, `render_display`: the scanned-out
  surface with the PVIDEO overlay) renders at the scaled size and its image is copied into the staging buffer in the
  same command buffer, then read back for the window (`nv2a_host_scaled_frame`). That image is made for OpenGL
  (bottom row first); the copy flips it. Observed: menus and the 3D river backdrop at 2x (1280x960) and 3x
  (1920x1440), sharper text; the white band at the top of the in-game pause menu shows at 1x too (not from scaling).
  The native renderer, the only one since 2026-12-20, shows "1x (native: 1x only)" with both arrows dimmed: the native renderer has no
  scale yet (it used to offer 2x-4x and snap back to 1x, which looked like the gamepad misbehaving).
- *Debug log*: `OutputDebugStringA` (`0x71C47`, which issues `int 0x2D`) is replaced in `runtime/xapi.c`; it and the
  kernel's `DbgPrint` go to `runtime/debuglog.c`, which always prints to stderr and keeps the last lines for a panel
  at the bottom of the window. The retail build has no chatty debug output: the 12 game call sites report errors
  ("Invalid particle file.", "Invalid object name in save game.", "Failed to find start area.", ...), plus the CRT's
  runtime error banner. No compiled-out print stubs were found (tiny functions with many callers: none passes a
  format string). Before this, reaching one of those call sites stopped the port at the untranslated `int 0x2D`.

- *Arena warp* off / Frodo / Aragorn / Gandalf: the game's next area change goes to the chosen unused combat
  test arena (`Rivendell\CombatRange`, `CombatRange1`, `CombatRange2`; [formats.md](formats.md)), once.
  `runtime/cheats.c` wraps the script function `TransitionToArea` (`0x112F30`) and swaps its Lua arguments for
  `("CombatRange…", "Rivendell", "Trans_Weathertop_Rivendell")`, the region-changing form the game uses to enter
  Rivendell. A region change shows the world map first (press A), then the arena loads: confirmed by play
  (2026-12-15) and by an unattended run. `FOTR_ARENA=1-3` asks for it from the start; `FOTR_ARENA_AT=n` makes it
  happen at the n-th frame (`D3DDevice_Swap`, also wrapped), for runs that cannot walk to a door. The world map
  draws wrong in the port: a white square where the map should be, garbage on the right.

- *Any area, items, Ring targets* (environment only, 2026-12-15): `FOTR_WARP=area,region,text` replaces the next
  `TransitionToArea` call's arguments with any area (region and loading text as in the game's own calls into that
  region). `FOTR_GIVE=item,...` calls the script function `AddToInventory` (`0x9E920`) with the same stand-in
  `lua_State` just before an `FOTR_ARENA_AT` warp; it looks the item up by name in the current scene, so it must be
  there (the One Ring, `Ring`, is in Bag End). `FOTR_RINGLOG=1` wraps `0xB4670`, the player's nearest Ring target, and
  logs the target list, positions and the nearest one in range.
  Observed: `FOTR_GIVE=Ring FOTR_WARP=2nd_Hall,Moria,Trans_Rivendell_Moria FOTR_ARENA_AT=1200` with the new-game pad
  script puts Frodo, with the Ring in his HUD slot, at the pillar hall's entry. Writing the player's position (the
  Placement translation, also what vtable `+0xAC` returns) alone does not move him: guest memory holds about 32
  copies of the position (character controller, collision and render data). `FOTR_TELEPORT=x,y,z` finds every
  float triple equal to the player's position in the first 64 MiB and writes the target into all of them for 30 Ring
  updates (`0xB4670` calls, every few frames), 100 updates after the first area with a player loads: that moves him,
  confirmed in the Moria pillar hall from a save. `FOTR_GOTO` steers the left stick toward world points, learning the
  camera's angle from the player's motion; in a cluttered level it gets stuck (it does not path-find). `FOTR_WHERE`
  (object positions by name through `0xFC0E0`) finds nothing yet: the call or its arguments are not right.

The overlay (F1) shows the first two settings, and a line each for the renderer (backend and graphics API) and the
audio (backend, SDL audio driver and output device).

**Freeze watchdog and Ctrl-C (2026-12-15, `runtime/watchdog.c`).** A freeze used to leave nothing: the window
stopped, Ctrl-C did nothing (SDL turns SIGINT into a quit event, which a stuck main thread never reads) and only
`kill -9` ended it. Now, when no frame has been presented for `FOTR_WATCHDOG` seconds (default 10), a report goes to
`build/hang-<date>-<time>.log`, and its path and the GPU part to stderr; once per freeze, and the game is left
running. Ctrl-C (SIGINT, SIGTERM; SDL's handlers are off) quits as closing the window does; if the process is still
there 2 s later the report is written and it exits (130); a second Ctrl-C exits at once. The report holds: the
renderer's state (native: the pusher's GET/PUT and call state, why the graphics engine is stalled, the last 16 jumps,
calls and returns, the words around GET; xemu: nothing yet), each guest thread's registers and top of stack (also
`kill -USR1`), the last 32 kernel calls, and every host thread's call stack, read by suspending one thread at a time
and walking its frame records (lifted functions as guest addresses; guest threads named `guest N`, `guest DPC`).
Observed with `FOTR_WATCHDOG=0.05` (reports on ordinary long frames): 141 lines, the game thread caught mid-frame.

## Design of the kernel (observed in `runtime/kernel.c`, `runtime/xapi.c`, `runtime/guest.c`)

- **Kernel imports.** The XBE imports 120 kernel exports through its thunk table at `0x1C6D00` (header `0x158`,
  XOR `0x5B6D40B6`). `kernel_init` overwrites each slot. A *function* import gets a fake code address,
  `0xFF000000 + 16·ordinal`. Lifted code reaches it through `call [thunk]` → `guest_call`, which sends that range to
  `kernel_call`. That shim reads its stdcall arguments from the guest stack, sets `eax` and pops them. A *variable*
  import (13 of them: `KeTickCount`, `XboxKrnlVersion`, `LaunchDataPage`, …) gets the address of a block in guest
  memory holding its Xbox layout. 82 of the 107 functions have shims today. The other 25 stop the run with
  `missing kernel function: <name>`.
- **Wrapping a game function.** A runtime file that needs the original as well lists its address in
  `runtime/wrap.list`; `tools/lift.py --wrap` then names the translation `f_X_lifted` too, and the runtime's `f_X`
  calls it (`runtime/cheats.c`).
- **Replacing library functions.** Every lifted function is a weak definition (`LIFTED` in `runtime/x86.h`). A
  runtime file that defines `f_XXXXXXXX` replaces it for direct calls, indirect calls and `g_lifted` alike, with no
  lifter option. Weak definitions are not inlined, which costs some speed in lifted code. `runtime/xapi.c` uses this
  once so far (below). The D3D, DSOUND and XInput replacements will use the same mechanism.
- **Threads.** A guest thread is a host pthread (256 MiB host stack, since guest calls nest as host calls) with its
  own `Cpu`. Each also gets, in guest memory: a stack (at least 256 KiB, from the virtual-memory arena), a KPCR
  (`fs`: `ExceptionList` 0, `StackBase` 4, `StackLimit` 8, `Prcb` 0x20, `Irql` 0x24, `CurrentThread` 0x28) and an ETHREAD
  (dispatcher type 6, `TlsData` 0x28, `UniqueThread` 0x12C). The TLS area sits at the top of the stack, as XAPI
  expects: `_tls_index` is negative (`-TlsDataSize/4`, set by `mainCRTStartup`), so `[StackBase + 4·_tls_index]` is
  `TlsData`, and `XapiThreadStartup` copies the TLS template there.
- **One guest thread at a time.** A global lock (the *guest lock*) is held while guest code runs. It is released only
  inside kernel shims that block: waits, `KeDelayExecutionThread`, `NtYieldExecution`, critical sections, stalls.
  Guest code therefore never runs concurrently, which is what the Xbox's single CPU guaranteed too. So the
  `lock`-prefixed instructions and the arm64 memory model don't matter yet. *Inferred risk:* a guest thread that
  spins on memory without entering the kernel would never let another one run. None has been seen yet.
- **Dispatcher objects live in guest memory.** Waits test the `DISPATCHER_HEADER` of the object
  (`Type` byte 0, `SignalState` dword 4), so a `KEVENT` embedded in a game structure works like one from
  `NtCreateEvent`. Synchronization events, semaphores and mutants are consumed on a satisfied wait. Every change
  a waiter could be waiting for broadcasts one condition variable, whose mutex is the guest lock. Critical sections
  use the Xbox `RTL_CRITICAL_SECTION` fields (`LockCount` 0x10, `RecursionCount` 0x14, `OwningThread` 0x18).
- **Timers and DPCs.** `KeSetTimer` arms a host-side list entry. A dedicated DPC thread (a guest thread with its own
  stack and KPCR) signals the `KTIMER` when it expires and runs queued DPCs as `routine(Dpc, Context, Arg1, Arg2)` at
  `DISPATCH_LEVEL`. `KeTickCount` is a guest dword that a host ticker thread rewrites every millisecond.
- **Guest address space.**

  | Range | Use |
  |---|---|
  | `0x00010000`-`0x00204200` | XBE header and sections |
  | `0x00300000`-`0x7FFF0000` | `NtAllocateVirtualMemory` (64 KiB reservations, first fit), thread stacks |
  | `0x80100000`-`0x84000000` | `MmAllocateContiguousMemory(Ex)`: `0x80000000` + a physical address in 1-64 MiB, as on the Xbox |
  | `0xD0000000`-`0xE0000000` | `ExAllocatePool(WithTag)` |
  | `0xFE000000`-`0xFE800000` | kernel variables, KPCRs, ETHREADs (never freed) |
  | `0xFD000000`-`0xFE000000` | NV2A registers (trapped, `runtime/nv2a.c`) and PRAMIN `0xFD700000`-`0xFD800000` (plain) |
  | `0xFF000000`-`0xFF002000` | fake code addresses of the kernel functions (never read or written) |
  | `0xFF100000`-`0xFF104000` | fake code addresses of host functions in runtime vtables (`guest_host_fn`) |

  Released virtual memory is zeroed by remapping its whole host pages (16 KiB). Physical addresses are
  `address & 0x7FFFFFFF` for contiguous memory.
- **Files.** Object names are mapped onto the host. `\Device\CdRom0` is the disc directory (read-only: create,
  overwrite and supersede are refused). `\Device\Harddisk0\PartitionN` is the directory `<hdd>/partitionN`.
  `Partition0`, the raw disk, is a sparse 8 MiB file `<hdd>/partition0.raw`; XAPI keeps its cache partition table at
  offset 0x800. `\??\X:` names go through the symbolic links XAPI creates (`D:` is preset to `\Device\CdRom0`, as
  the kernel sets it for the launched XBE). Names relative to a `RootDirectory` handle are joined to that handle's
  name. Reads and writes are synchronous; the event, if any, is signaled after.
- **Hard disk formatting.** `XMountUtilityDrive` formats a cache partition (`Z:`) through
  `XapiFormatFATVolume` (`0x75CD0`, named in `symbols/manual.json`), which writes FATX structures with disk
  IOCTLs. Partitions are host directories, so `runtime/xapi.c` replaces that function: it empties the directory
  and records the cluster size in `<hdd>/partitionN.cluster`. `NtQueryVolumeInformationFile` reports that cluster
  size back, because XAPI checks it (`0x7553B`) and otherwise fails with `STATUS_UNRECOGNIZED_VOLUME`.
- **DVD authentication.** XAPI sends `MODE SENSE(10)` page `0x3E` through `IOCTL_SCSI_PASS_THROUGH_DIRECT` at start-up
  and checks bytes 10-12 of the reply (`0x75AD2`). The shim answers as for an authenticated disc.
- **Settings and identity.** Kernel version 1.0.5838.1 (newer than every version `0x762B5` patches for, so that
  kernel patch with `cli`/`sti` is skipped). Language English, AV region NTSC-M 60 Hz, game region North America.
- **`rdtsc`** is a 733 MHz counter from the host's monotonic clock (`guest_rdtsc`); `cli`/`sti` are no-ops (no
  interrupts exist for the guest).

## Graphics: D3D lifted, on xemu's NV2A (`runtime/nv2a.c`, `runtime/display.c`, 2026-12-15)

**History.** xemu's NV2A and APU backends were removed on 2026-12-20 (the port's own renderer was accepted on
2026-12-16, its audio on 2026-12-20); the files named in this section and in [Audio: DSOUND lifted, on xemu's
APU](#audio-dsound-lifted-on-xemus-apu-fotr_audioxemu-2026-12-15) (`runtime/xemu/`, `runtime/nv2a_xemu.c`,
`runtime/apu_xemu.c`, `runtime/xemu_glue.c`) are no longer in the repository. The findings about D3D, the game and the
hardware still hold; the native renderer, [below](#the-ports-own-nv2a-fotr_renderernative-runtimegpu-2026-12-15), is
what runs.

**Two GPU backends since 2026-12-15, chosen at start-up** (`runtime/nv2a.c`, interface `runtime/nv2a_backend.h`):
`FOTR_RENDERER=xemu` (xemu's NV2A, `runtime/nv2a_xemu.c`, everything this section describes; the default until
2026-12-15, and since then built only by `make port XEMU=1`) and `FOTR_RENDERER=native` (the port's own NV2A,
`runtime/gpu/`, no xemu code, the default: [below](#the-ports-own-nv2a-fotr_renderernative-runtimegpu-2026-12-15)).
Both sit behind the same trapped registers and read the same push buffer, so nothing above them knows which one
runs. Shared in `runtime/nv2a.c`: the 60 Hz vertical blank thread, the frame size from the AV mode, the overlay
composited on the CPU. The plan for the native renderer is in [recompilation.md](recompilation.md#native-renderer-plan-2026-12-15).

**Decision: D3D runs as lifted code; the GPU under it is emulated.** The plan was to replace D3D's entry points with
host functions. That does not cover what game code does with the GPU itself: 3 game functions write NV2A methods into
the push buffer inline, 17 call sites run prebuilt push buffers (`D3DDevice_RunPushBuffer`), and game code reads
D3D's device structure directly (inlined wrappers). A renderer therefore has to understand NV2A methods whichever way
D3D is handled. Given that, D3D's own 210 functions are kept: they build the push buffer exactly as on the Xbox, and
only the hardware under them is replaced.

**The hardware is xemu's NV2A** (`runtime/xemu/hw/xbox/nv2a`, GPL, [README](../runtime/xemu/README.md)), as for the
APU: PMC, PFIFO with its puller thread, PGRAPH with xemu's Vulkan renderer on MoltenVK, PCRTC, PTIMER, the VGA
aliases. It replaced the first `runtime/nv2a.c` (registers that read as idle, a synchronous pusher, only the fence
semaphore executed).
- **Registers are trapped** (`runtime/mmio.c`): D3D keeps the register base (`0xFD000000`) in its miniport
  structure, so register accesses are ordinary loads and stores in lifted code. `mmio_map` makes the register pages
  `PROT_NONE`; the `SIGSEGV`/`SIGBUS` handler decodes the faulting arm64 load or store, calls the device and resumes.
  Mapped: `0xFD000000`-`0xFD700000` and the channel areas `0xFD800000`-`0xFE000000`, passed to xemu's register blocks
  unchanged (`nv2a_host_read`/`write`, with the guest lock as QEMU's big lock). PRAMIN (`0xFD700000`, 1 MiB) is plain
  memory and is xemu's RAMIN; video memory is guest contiguous memory (`g_mem + 0x80000000`, 64 MiB).
- **The push buffer runs on xemu's PFIFO thread**, as on hardware. D3D's waits on GPU progress (`D3D_BlockOnTime`
  on the fence, KickOff's idle wait) are loops that do not enter the kernel; the lifter's back-edge barriers make them
  re-read memory ([recompilation.md](recompilation.md)).
- **Vertical blank**: a host thread calls `nv2a_host_vblank` at 60 Hz (PCRTC interrupt, bus level 3), on an absolute
  schedule (2026-12-15). It used to sleep 16.667 ms after each one, which added the wait for the guest lock to every
  period: measured 51.6 Hz, so the game ran at 25.7 FPS instead of 30.
- **Changes to xemu for Metal** (all under `FOTR_PORT`):
  - MoltenVK has no geometry shaders and no logic ops. xemu draws every triangle through a geometry shader, which
    gives the pixel shader the triangle's three vertices to compute depth. The port draws without it: the pixel
    shader takes depth from the rasterizer (screen z, or `1/gl_FragCoord.w` when w-buffered), and the slope-scaled
    depth offset is not applied. Quads and quad strips become indexed triangle lists (`quad_indices`, `vk/draw.c`).
    *Inferred risk*: z-fighting where xemu's exact per-pixel depth mattered; the point and line polygon modes are
    drawn filled.
  - No OpenGL: the display image is not exported to GL. The frame shown is downloaded into guest memory by
    xemu's surface download (`nv2a_get_framebuffer_surface`), then read by the window.
  - Device: the first compatible one; `VK_KHR_portability_subset` instead of the external memory extensions; VMA uses
    MoltenVK's exported functions (no volk). xemu's CPU vertex-shader emulator (`nv2a_vsh_cpu`, used for a
    carry-over cache and `LAUNCH_TRANSFORM_PROGRAM`) is not built: the cache is off and the method warns once.
  - Video memory dirty tracking (`runtime/xemu_glue.c`, `runtime/guest.c` `phys_track_*`, 2026-12-15): QEMU tracks
    CPU writes, and so does the port. A page xemu tests is write-protected in both views of physical memory
    (`0x80000000`, `0xF0000000`; per 16 KiB host page). The first write faults: the handler (`runtime/mmio.c`) marks
    its 4 KiB pages dirty for every client and makes it writable again. A written page is then hashed, and reported
    dirty only if its content changed since that client's last test (vertex data is often rewritten unchanged, and an
    upload costs a GPU wait). The kernel's file reads unprotect their buffer first (`read()` would fail with EFAULT).
    Until 2026-12-15 every page was hashed at every test (`FOTR_DIRTY_HASH=1` still does).
- **The window** (`runtime/display.c`): SDL3 on the main thread (macOS requires it; the guest boots on another
  thread). About 60 times a second it takes the scanned-out frame (PCRTC start) and shows it letterboxed.
  `AvSetDisplayMode` does not program the CRTC, so size and depth come from the mode it was given (format `0x12`
  `LIN_A8R8G8B8`, pitch 2560: 640x480). `FOTR_WINDOW=0` runs headless; `FOTR_SHOT=dir[:s]` writes a BMP every s seconds. The window is titled FOTR-RE-RESEARCH; an overlay
  shows that name, the game's frame rate (flips of the scanned-out buffer per second), the GPU and rendering path
  (from the Vulkan device xemu selects; MoltenVK's driverVersion is its own version) and the platform (macOS version,
  architecture and CPU from `sysctl`); F1 toggles it.
- **First pixels (2026-12-15)**: the title logo over a flat green (0,128,0) background: an all-zero YUY2 texture.
  XMV decodes each movie frame into the **write-combined view of physical memory at `0xF0000000`**, and the port had
  that range as separate memory. `guest_init` now maps `0x80000000` and `0xF0000000` (64 MiB each) onto one shared
  memory object, as on the Xbox. With that, the logo movies, the menu's background movie, the start menu and the
  attract-mode demo (Frodo in Hobbiton, in 3D with the HUD) all show.
- **The overlay** (PVIDEO) is composited on the CPU (`nv2a_compose`, `runtime/nv2a.c`), as xemu's display shader
  does (YUY2, scaling, colour key). FOTR does not use it so far (its movies are YUY2 textures drawn by D3D): on the
  native backend, D3D only initializes the PVIDEO registers and never starts the overlay (observed 2026-12-15).

**Performance (2026-12-15, profiled with `sample` in Bag End and the menus).** Three fixes:
- **Lock hand-off.** The PFIFO thread needs the guest lock to raise the GPU's interrupts (`NO_OPERATION`
  notifications); D3D meanwhile spins on GPU progress holding it, yielding only every 65536 passes, and an unfair
  mutex let it take the lock straight back. Device threads now announce that they are waiting (`kernel_lock`), and a
  spinning guest hands the lock over every 1024 passes (`guest_spin_yield`). Before: 32% of the PFIFO thread waited.
- **Vertex data uploaded only when it changed** (the content-hash dirty tracking above). With every range reported
  dirty, each draw re-copied its vertex memory and that forced a full GPU wait (`pgraph_vk_finish`) per draw: 65%
  of the PFIFO thread in Bag End. After: the PFIFO thread is idle 80% of the time.
- Audio starts before the GPU (`runtime/main.c`): CoreAudio failed to start (`AudioQueueStart`, error 'what') when
  opened while MoltenVK was creating its device on the PFIFO thread.

What remains: one GPU wait per frame (`FLIP_STALL`), the scanned-out surface downloaded and copied each frame for the
window (a Vulkan swapchain would avoid both copies), and page hashing of large static vertex buffers per draw.

**Interrupts (kernel).** `HalGetInterruptVector` gives vector `0x30 + level`. `KeInitializeInterrupt` and
`KeConnectInterrupt` record the `KINTERRUPT` per bus level. `kernel_interrupt(level)` marks it pending; the DPC
thread then runs the service routine (stdcall `(Interrupt, ServiceContext)`) at the interrupt's IRQL before its DPCs.
D3D's ISR (`0x198700`) masks PMC_INTR_EN and queues its DPC (`0x198820`). The DPC handles the vblank (`0x1989C0`:
flips, the `KeSetEvent` `D3DDevice_Swap` waits for) and re-enables. `KeSynchronizeExecution` calls the routine at
once: ISRs run on the DPC thread, which cannot run while the caller holds the guest lock. `HalReadWritePCISpace`
reads zeros. `MmClaimGpuInstanceMemory` returns the top of the 64 MiB (`0x84000000`) with no padding and keeps those
pages out of the contiguous allocator. `AvSetDisplayMode` keeps the format and pitch for the window and returns 0 (D3D loops over its steps until 0).

**I/O ports.** `in`/`out` go to `guest_port_in`/`guest_port_out` (`runtime/guest.c`): reads give 0. D3D's miniport
writes `1` to port `0x80C0` at start-up and its ISR reads it (inferred: an MCPX ACPI/SMC register).

### The port's own NV2A (`FOTR_RENDERER=native`, `runtime/gpu/`, 2026-12-15)

The first step of the native renderer ([plan](recompilation.md#native-renderer-plan-2026-12-15)): the hardware D3D
talks to, without drawing. It starts from the first `runtime/nv2a.c` (commit `d82c20a`, before xemu), and adds what
D3D's flips need. Written for the port; xemu's sources are read as a reference for NV2A behaviour, not copied.
- **Registers** (`gpu/fifo.c`): trapped as for xemu. Plain registers keep the value written; interrupt status is
  write-1-to-clear; the status registers D3D polls read as idle; PTIMER counts host nanoseconds; PMC_INTR_0 is
  each block's pending-and-enabled interrupts, raised on bus level 3.
- **The pusher runs synchronously**, on the thread that writes the register that lets it go on: DMA_PUT (D3D's
  kick-off, the game's thread), PGRAPH_INTR or PGRAPH_INCREMENT (D3D's service routine, the DPC thread). No PFIFO
  thread, no CACHE1. It can stop inside a method header and resume there.
- **What D3D's control flow needs from PGRAPH** (`gpu/pgraph.c`), as on the hardware:
  - *Fences*: `BACK_END_WRITE_SEMAPHORE_RELEASE` writes the value through the semaphore DMA object.
  - *Software methods*: Kelvin `NO_OPERATION` with a non-zero parameter is trapped (PGRAPH `TRAPPED_ADDR`,
    `TRAPPED_DATA_LOW`, `NSOURCE`, `INTR` bit 20) and the pusher waits until D3D's routine clears the interrupt.
  - *Flips*: `SET_FLIP_READ/WRITE/MODULO` and `FLIP_INCREMENT_WRITE` set the 3D flip indices in PGRAPH_SURFACE;
    `FLIP_STALL` stops the pusher while the read index equals the write index; the vblank DPC advances the read
    index (PGRAPH_INCREMENT bit 1) and writes PCRTC_START. *Observed*: without these, nothing paced the game
    (246,770 `FLIP_STALL`s in 60 s) and PCRTC_START was never written; with them, 1,762 flips in 60 s (30 FPS).
- **Observed (2026-12-15)**: the game boots, plays through the menus (scripted pad) and loads Bag End
  (`lua.bin`, `Sound.xpa`, `Dialogs_English.xpa`) at 30 FPS, with sound. The window is black: only clears are
  rendered (N2), no primitives yet, movies included (they are D3D-drawn textures, not the overlay).
- **Rendering, step N2 (2026-12-15)** (`gpu/vk.c`): a Vulkan 1.3 device of its own (MoltenVK called directly, as
  xemu does; dynamic rendering, no render pass objects). Surfaces are images found by guest physical address and
  shape (`surface_shape` in `gpu/pgraph.c`, from `SET_SURFACE_FORMAT`, `_PITCH`, `_CLIP_*`, the colour and zeta DMA
  objects and offsets); a new colour surface starts with the guest memory's content. `CLEAR_SURFACE` records a
  clear of its rectangle (`SET_CLEAR_RECT_*`, inclusive, times the anti-aliasing factor; values raw in the surface
  format). At `FLIP_STALL` the frame's commands are submitted, waited for, and the colour surfaces cleared or drawn
  into are copied back to guest memory (swizzled ones re-swizzled), where the window reads the frame. One GPU wait
  per frame: 30 FPS held. Zeta surfaces stay on the GPU (Z24S8 is `D32_SFLOAT_S8_UINT`: Apple GPUs have no D24S8).
  *Observed*: the 7 distinct clears from boot to Bag End are the two 640x480 A8R8G8B8 back buffers with their
  Z24S8 buffer (colour, depth and stencil, black) and depth-only clears of 1024x1024 and 512x512 Z16 surfaces in
  Bag End (colour format R5G6B5 at offset 0, not cleared; *inferred*: shadow maps). No swizzled or anti-aliased
  target, no partial colour mask. Every clear is black, so `FOTR_NV2A_TINT=1` colours them per surface shape to
  show the path (tinting per address flashed: the back buffers alternate every frame).
- **Primitives, step N3 (2026-12-15)** (`gpu/draw.c`, `gpu/vsh.c`, `gpu/vk.c`). *Observed in the census first*:
  no fixed-function transform at all (no `SET_COMPOSITE_MATRIX` in 917 M methods); every draw runs a vertex program
  (`SET_TRANSFORM_EXECUTION_MODE` 2), which reads the viewport from the constants that `SET_VIEWPORT_OFFSET`/`_SCALE`
  write (rows `0x3B`, `0x3A`). Vertex data comes by `ARRAY_ELEMENT16` (136 M methods in 75 s), `INLINE_ARRAY` (13 M),
  `ARRAY_ELEMENT32` (1 M) and `DRAW_ARRAYS` (12 K). The implementation:
  - *Vertex state* (`draw.c`): program memory (136 instructions), 192 constants, 16 attributes (format, offset,
    vertex A/B DMA object, current value). The vertices of a `SET_BEGIN_END` block are one stream, whichever
    methods supplied them.
  - *Vertex fetch on the CPU*: at the end of a block the vertices used (the index range for arrays) are converted
    to vec4 floats, enabled attributes only (D3DCOLOR's BGRA swizzled, S1 and CMP normalized as the NV2A does).
    Every primitive type becomes a point, line or triangle list of indices (strips keep their winding; quads and
    quad strips as two triangles each).
  - *Vertex programs* (`vsh.c`): each MAC/ILU instruction pair becomes a GLSL block that reads its inputs before
    either write (R1 for a paired ILU write, `A0` for `ARL`, `c[A0 + n]` clamped, R12 = oPos). Field layout and
    the special cases (0 × anything = 0, `RCC`'s clamp, `LIT`) were read from xemu's translator and NVIDIA's
    NV_vertex_program1_1; the code is the port's own. The program leaves oPos in screen space; the shader's tail
    maps it back to clip space (4 fractional bits, w clamped away from 0, z / zmax, × w).
  - *Renderer* (`vk.c`): one 64 MiB host-visible ring per frame holds each draw's vertices, the constants (when they
    changed) and the indices. It is bound once as a storage buffer, and the vertex shader fetches by
    `gl_VertexIndex` (no vertex input state). Push constants carry the offsets and the constant attributes. Shaders
    are compiled by glslang (`GLSL → SPIR-V`) and cached by program hash; pipelines by shader, topology, colour format
    and write mask. Consecutive draws to one surface share one dynamic-rendering instance. The fragment shader
    writes the diffuse colour (oD0).
  - *Not yet* (at N3): textures, combiners, blending (N4, below); depth/stencil, culling, the window clip (N5); a program's
    writes to constants (`SET_TRANSFORM_PROGRAM_CXT_WRITE_EN`); fixed function (unused). Depth-only draws (colour
    mask 0: the Z16 shadow maps) are skipped: 33,698 of 2.3 M primitives in 75 s.
  - *Observed* (`FOTR_NV2A=1`, 75 s, scripted new game, movies skipped): 2,261,387 primitives drawn (725 M indices),
    0 shader compile failures, 0 skipped as malformed. Bag End's rooms, furniture and round door in vertex colours,
    the HUD portrait and the message box as white quads, the loading screen's bar; 30.0 FPS held (`FOTR_FPSLOG`).
    Without a depth test, nearer geometry is not guaranteed to cover farther geometry.
  - The F1 overlay names the renderer that runs (`Renderer: native NV2A -> Vulkan 1.3 (MoltenVK …)`), with the
    device the native renderer chose; before, it showed xemu's line whichever backend ran.
- **Textures and pixels, step N4 (2026-12-15)** (`gpu/tex.c`, `gpu/psh.c`, `gpu/vk.c`). *Observed in a census
  first* (boot to Bag End): texture colour formats DXT1 (`0x0C`) and DXT3 (`0x0E`) for the world, linear A8R8G8B8
  (`0x12`) for the 2D menus, linear X8R8G8B8 (`0x1E`), YUY2 (`0x24`) for the movies, swizzled A8R8G8B8 (`0x06`), and
  linear Y16 depth (`0x30`, the shadow maps); no cube maps, palettes or 3D textures. Texture stage modes 0, 1 (2D
  projective) and 2 (3D projective: the shadow maps). Only 13 distinct combiner set-ups, all with the final
  combiner, several reading textures through it (`t0 × 1 → r0`, `t0 × v0`, fog mixes): a fixed "texture × diffuse"
  stand-in would be wrong, so the combiners came with the textures.
  - *Texels* (`tex.c`): the stage's state from `SET_TEXTURE_*` (offset in DMA object A or B, format word, pitch and
    rect of a linear texture, filter, address modes, border colour). DXT goes to the GPU as stored (BC1, BC2, BC3);
    A8R8G8B8 as stored (unswizzled for the swizzled formats, separable bit tables per mip level); every other colour
    format, YUY2/UYVY included (BT.601, studio range), is converted on the CPU to B8G8R8A8.
  - *Cache and updates* (`vk.c`): images found by guest address, format word and linear pitch/size. Uploads go
    through the frame's ring and are recorded in the frame's command buffer (no GPU wait). A texture is checked again
    only when some tracked page was written since (`phys_track_epoch`, advanced when a write fault unprotects a
    page); then its pages are tested with the same write tracking as xemu's backend (client 7) and a per-page
    sequence number, so textures sharing a page each see the write; it is uploaded again only if its content hash
    changed. A texture over a colour surface drawn into in the frame syncs first (write-back), as the CPU would see
    it. Textures unused for 300 frames are destroyed once there are more than 1024.
  - *Pixel programs* (`psh.c`): texture stages (none, 2D/3D projective, pass-through; a linear texture's texel
    coordinates scaled by 1/size; a depth texture reads as 1, lit, until N5), the general combiner stages (inputs
    with their eight mappings, products or dot products, sum or mux on r0.a, output shift/bias, blue to alpha, all
    inputs read before any write), the final combiner (D + mix(C, B, A), E×F, v1+r0 with its complements and clamp),
    r0.a starting as t0.a, and the alpha test. Semantics read from xemu's `psh.c`; the code is the port's own.
    Cached by the state that shapes the code; constants (per-stage or shared factors, the final combiner's) and the
    alpha reference in push constants. Fog's factor is 1 (no fog) until N5.
  - *Pipelines*: also keyed by the pixel program and the blend state (`SET_BLEND_*`, OpenGL's enums); the blend
    colour is dynamic state. The four stages are push descriptors (`VK_KHR_push_descriptor`); samplers cached by
    filter (minify, magnify, mip mode, LOD bias), address modes and border colour (only black, white and
    transparent; FOTR uses no other).
  - *Observed* (`FOTR_NV2A=1 FOTR_60FPS=1`, 80 s, scripted new game, movies skipped): 185 textures (259 uploads,
    95.5 MiB), 22 samplers, 17 vertex and 15 pixel programs, 41 pipelines, no unsupported stage mode, no shader
    compile failure. The intro movies, the start menu over its movie (mean difference to xemu's frame 2.8 of 255),
    the loading screen and Bag End textured and lit with the HUD and quest text. Bag End idles at 56.3 FPS with
    `FOTR_60FPS=1` (xemu: 53-54), 30.0 without. Still missing in Bag End: depth (Frodo is overdrawn by the room
    behind him, farther rooms show through), shadows, fog. The first use of each pipeline stalls up to about 0.5 s
    (MoltenVK converting SPIR-V to Metal), once per run.
- **Depth, step N5 (2026-12-15)** (`gpu/draw.c`, `gpu/vk.c`, `gpu/psh.c`, `gpu/tex.c`). *Observed first*: the census
  now also lists the distinct values of the render state methods (`FOTR_NV2A=1`, "render state values"). Boot to Bag
  End: depth test on and off, function `LEQUAL` only; depth writes on and off; culling of back (`0x405`) or front
  (`0x404`) faces, front face CW; polygon offset on fills only (factor 2.0, units 8.0: the shadow passes);
  `SET_CONTROL0` with and without bit 16 (w-buffering), never floating-point depth; stencil test, fog and alpha
  test never enabled; window clip 0 the whole surface, inclusive; shadow compare function `GREATER` (`0x1E6C` = 4);
  texture stage modes 0-4, mode 3 (cube map) on the bump-mapped draws.
  - *Attachments*: colour unless the draw writes none; zeta whenever the surface state has one, tests on or off, so
    switching tests does not end the rendering instance. Draws with no colour write and a depth or stencil test are
    depth-only passes (no colour attachment): the shadow maps, 1024x1024 and 512x512 Z16. Before N5 they were skipped.
  - *Pipeline state*: depth and stencil tests (functions in Vulkan's order, stencil operations from OpenGL's enums),
    culling (the NV2A's screen and Vulkan's framebuffer both have y down, so clockwise means the same), the polygon
    offset (the constant part added to the screen z in the vertex shader, exact because z is linear in screen space;
    the slope part as Vulkan's depth bias). W-buffered draws write the interpolated w (1 / `gl_FragCoord.w`) from the
    fragment shader, culled outside the clip range, with depth clamp on, as the port's xemu does. The window clip is
    the scissor. Fog: the factor from the program's oFog.x per mode, per vertex, as in xemu's `vsh.c`.
  - *Shadow maps*: the depth texture (linear Y16, `0x30`) is found as the zeta surface at its address and sampled
    there, through a depth-only view, with a comparison sampler. xemu compares texel OP reference; Vulkan reference OP
    texel, so the operands are swapped. The comparison in the sampler blends 2x2 results under a linear filter
    (percentage closer; *inferred* to be what the GeForce3-class NV2A does, xemu compares one value).
  - *Two N4 gaps found on the way* (Bag End's hearth was black): cube maps were unsupported and read as black (a
    DXT1 256x256 normalization cube map, format word `08810C2D`; faces one after the other, each mip chain rounded up
    to 128 bytes, as xemu reads them), and a pass-through stage (mode 4) with no texture enabled read as 0,0,0,1. The
    hearth is drawn in passes: base, bump lighting (normal map · cube map in the combiners, additive), then the
    stone texture multiplied in (`DST_COLOR`). Unsupported textures are now reported once per format and reason.
  - *Observed* (`FOTR_NV2A=1 FOTR_60FPS=1`, 80 s, scripted new game, movies skipped): 4.68 M primitives drawn, 67 K
    of them depth only, 514 K reading a shadow map; 186 textures, 65 pipelines, no warning. Bag End by eye the same as
    xemu's frame at the same moment (Frodo in front of the room, the far rooms hidden, his shadow, the hearth). 52 FPS
    with `FOTR_60FPS=1` (N4: 56, without depth or shadow passes). Stencil and fog are implemented but not exercised
    by Bag End. *Observed with a debug re-hash* (not kept): the movie texture (YUY2, `0x010FE000`) was found changed
    74 times without its pages reported written: some movie frames may show late. **Not reproduced (2026-12-15):** a
    stricter probe (a copy of the YUY2 texture at each upload, compared byte for byte at each use the tracking called
    clean) found 0 changes in 2,800 such uses, over the logos, the start menu movie and attract mode (100 s). The
    write tracking holds for the movies; *inferred*: the first re-hash raced the decoder writing the next frame.
- **Method census** (`FOTR_NV2A=1`, 60 s from boot to Bag End, movies skipped): 665 M methods, 1.7 M draws
  (`SET_BEGIN_END`), 9,074 software methods. Classes: Kelvin (`0x97`) 383 distinct methods; the 2D classes once
  each at start-up (`0x39` memory to memory, `0x62` surfaces, `0x9F` image blit). The largest counts: `NO_OPERATION`
  184 M (parameter 0: padding, *inferred*), `ARRAY_ELEMENT16` (`0x1800`, inline indices) 100 M, transform constants
  (`0x0B80`-`0x0BBC`, `SET_TRANSFORM_CONSTANT_LOAD` `0x1EA4`) about 23 M each, `INLINE_ARRAY` (`0x1818`) 9.8 M.

## Frame rate: 30 FPS by design, 60 FPS as an option (2026-12-15)

**Default (2026-12-20): 30 FPS**, the original. 60 FPS (`60fps = 1`, `FOTR_60FPS=1`) was the default from 2026-12-15;
it went back to an option for the first release because the gameplay timing at 60 (the risks listed at the end of
[Hitches](#hitches-the-500-ms-freezes-while-walking-2026-12-15)) has not been play-tested.

**Observed in the binary.** The game's device set-up (`0xCE1A0`) passes D3DPRESENT_PARAMETERS with
`FullScreen_PresentationInterval` (+0x30) = `0x80000002`, D3DPRESENT_INTERVAL_TWO_IMMEDIATE: a flip every second
vertical blank, a late frame shown at once. Its simulation runs on a variable time step: the frame timer (`0xD6950`,
called by the frame function `0xD6710`) takes the `QueryPerformanceCounter` difference since the last frame in seconds,
clamps it to 0.1 s (`1.0 / 10.0`), adds it to a running time, and keeps a 30 Hz tick count (running time × 30.0,
rounded, at +0x54 of that object). The float constants 30.0 and 60.0 have 16 and 4 code references; 1/30 and 1/60
do not occur. No frame limiter around the two `D3DDevice_Swap` callers (`0xE5160`, `0xE5280`).

**`FOTR_60FPS=1`** (`runtime/framerate.c`) wraps `Direct3D_CreateDevice` (`0x194FC0`; LTCG: ppDevice in ecx,
BehaviorFlags in eax, then Adapter, DeviceType, hFocusWindow, pPresentationParameters, `ret 0x10`) and rewrites the
interval to `0x80000001` (ONE_IMMEDIATE). The F2 menu's **Frame rate** row switches it while the game runs: D3D copies
the interval to a global, `0x19F024` (`D3D_CDevice_InitializeFrameBuffers` `0x1975A0`), and reads it again at every
`D3DDevice_Swap` to write the flip (`0x192720`, `0x192818`, `0x19295E`, `0x1929C0`); the runtime writes the new value
there just before the next Swap. `FOTR_60FPS=1` only sets the starting value. `FOTR_FPSLOG=1` prints the swap rate with the frame time split into
outside `D3DDevice_Swap` and inside it.

**Measured** (scripted new game, `FOTR_PAD="300:10,310:0,360:10000,370:0"`, idle in Bag End, M-series Mac):

| Mode | Menus, loading | Bag End (3D) |
|---|---|---|
| default (interval two) | 30.0 | 30.0 |
| `FOTR_60FPS=1` | 60.0 | 30.0: 33.3 ms a frame outside Swap, 0 in it (the GPU side misses 16.7 ms and lands on every second vblank) |
| `FOTR_60FPS=1 FOTR_DIRTY_EPOCH=1` (experiment, removed) | 60.0 | 46.5: 21.5 ms a frame |

**Where the time goes** (`sample`, Bag End): without the experiment, 40% of the PFIFO thread is
`memory_region_test_and_clear_dirty` under `pgraph_vk_bind_textures`: each draw hashes every 4 KiB page of each bound
texture again. `FOTR_DIRTY_EPOCH=1` (removed since: write tracking, below) hashed a page at most once per vertical blank. It was an
experiment, not a fix: a CPU write to a texture page already tested in the same 16.7 ms would be missed. With it, the
guest thread waits about half the time in D3D for push buffer space (`0x191A40` → `0x191910` →
`KeWaitForSingleObject`), while the PFIFO thread stalls on full GPU syncs (`pgraph_vk_finish`: the flip stall, the
frame download for the window): CPU and GPU take turns instead of overlapping.

**Write tracking and a bigger descriptor pool (2026-12-15).** The epoch experiment is replaced by write tracking
(Graphics above): a texture page is hashed only after a write. The profile then showed one more full GPU sync per frame
in Bag End, `NEED_BUFFER_SPACE` from `pgraph_vk_update_descriptor_sets`: a frame makes over 1024 descriptor updates
and xemu has 1024 descriptor sets; the uniform buffer (8 MiB, 6 KiB a draw) would run out next. Now 4096 and 32 MiB.
`FOTR_FPSLOG` now also prints, every 5 s, the frames over 17.5 ms (a missed vblank), the worst frame, the write faults
and the GPU syncs by reason. Same scripted run (new game, then idle and a walk in Bag End, `FOTR_60FPS=1
FOTR_SKIP_MOVIES=1`, 110 s, M-series Mac), steady stretches in Bag End:

| Build | Swaps/s, idle (the slow view) | Walking | Frames over 17.5 ms per 5 s | GPU syncs a frame |
|---|---|---|---|---|
| hashing every page (before) | 29.5-30.0 (33.5 ms) | 30-36, some views 60 | about 147 of 150 | 1 |
| epoch experiment (unsafe) | 46.5-47.5 (21.2 ms) | 47-60 | about 233 of 235 | 2 |
| write tracking | 47.6-49.0 (20.6 ms) | 49-60 | about 237 | 2 |
| write tracking, 4096 descriptor sets | 52.7-54.2 (18.5 ms) | 54-60 | about 195 of 270 | 1 (the flip stall) |

Write faults: 1,000-2,700 per 5 s while the menu movie or new areas stream textures in, 0 when idle. Boot, logo
movies (written through `0xF0000000`), menu and Bag End draw as before; the movie phase's 70-160 ms frames are the same
with `FOTR_DIRTY_HASH=1` (they are older).

**Where the time goes now** (`sample`, idle in Bag End at 18.5 ms a frame): the guest thread waits 56% of the time in
D3D for push buffer space (`0x191A40` → `0x191910` → `KeWaitForSingleObject`), so the game code takes about 8 ms a
frame. The PFIFO thread is busy about 60%: draw set-up (`begin_pre_draw`, 37%, of which `pgraph_vk_bind_shaders` 22%,
mostly copying uniforms), the flip stall's wait for the GPU (`pgraph_vk_finish` → `vkWaitForFences`, 18%), texture
binding 4% (was 40%). CPU and GPU still take turns at each flip: xemu's renderer has one command buffer and resets its
buffers after the wait. Next: keep two frames in flight (a command buffer, staging space and descriptor sets per frame,
the flip stall without a wait), then the swapchain in place of the read-back frame.

## Hitches: the 500 ms freezes while walking (2026-12-15)

**Symptom** (the user): walking in Bag End, the picture froze for 0.3-0.5 s now and then. **Reproduced** with a
scripted walk (`FOTR_PAD` with stick bits, below) and `FOTR_FPSLOG=1`, which now also prints every frame over 70 ms
(`FOTR_FPSLOG_MS`) with the host time spent meanwhile in shader compiles, pipeline and texture creation, texture binding,
surface creation and download, GPU waits and file I/O (`runtime/xemu/shim/fotr_perf.h`), and a stall watchdog: when
the swapping thread has not swapped for 150 ms, it is interrupted every 40 ms and its chain of lifted functions printed.
Before: 10-15 frames of 510-640 ms in a 2-minute walk, all outside `D3DDevice_Swap`, with the renderer idle.

**Observed cause.** The stalled thread was always in DSOUND: `CDirectSoundStream_Flush` → `CMcpxStream_Flush`
(`0x17838B`) → `0x17684E`, a loop `while (voice->flags & 0x8000) 0x175C73(voice)` (flags at +0x12). `0x175C73` reads
`KeQuerySystemTime` and, after `0x4C4B40` × 100 ns = **500 ms**, forces the voice off (`0x175B8A`). The flag is
normally cleared by DSOUND's APU service routine (`0x174F43` → `0x174EA7`: `ISTS` bit `0x10`, FE trap → `0x174D8A`
reads `FEDECMETH`/`FEDECPARAM`; method `0x8000` = `SE2FE_IDLE_VOICE` → `0x17474B` → `0x1759A3` clears it), which xemu's
voice processor raises when the voice goes idle. A timeline (temporary logs) showed the APU reporting the idle voice
2 ms after the wait began and the service routine running only after the timeout, three times over:
1. the lifter gave no lock turns in loops with a call, so the APU thread could not take the guest lock to raise the
   interrupt (fixed in `tools/lift.py`, [recompilation.md](recompilation.md));
2. the DPC thread, which runs service routines, waits on the condition variable and was not among the threads a
   polling loop hands the lock to (it only got it every 65,536 passes);
3. some of these waits run inside DSOUND's own DPC, on the DPC thread itself: nothing could run the routine.

**Fix** (`runtime/kernel.c`, `guest_spin_yield`): a polling loop also hands the lock to the DPC thread when an interrupt
or DPC that would preempt it on the Xbox is pending (a service routine above the thread's IRQL; a DPC below
DISPATCH_LEVEL; the DPC thread runs nothing else meanwhile, `preempt_irql`); the DPC thread polling runs a pending
service routine above its own IRQL nested, with its registers saved and restored.

**Measured** after (same 2-minute walk, `FOTR_60FPS=1 FOTR_DIRTY_EPOCH=1`): 14 voice waits, none timed out, the longest
5 ms (6 of them needed the nested routine); no frame over 70 ms outside loading except one of 70 ms. With the defaults
(30 FPS): a steady 29.8-30.3, a few frames of 70 ms (one vblank missed). Bag End while walking at 60 FPS: 59-60 swaps/s
(before: 45-47; *inferred*: the lock turns in loops with calls also let the PFIFO thread work sooner). Left: loading
(the first area load takes 0.2-0.6 s frames: GLSL compiles 100 ms, pipeline creation 180 ms, first use of each shader
and state), a 30.0 phase after the intro before walking, and isolated 70-150 ms frames, of which some are a new
shader or pipeline (no disk cache of either yet).

**Not checked yet** (*inferred* risks of 60 FPS): readers of the 30 Hz tick count; per-frame factors that ignore the
time step (damping, camera smoothing, spawns); Lua scripts that count frames. `FOTR_PAD` counts input polls, so a
script reaches the same point in half the time at 60 FPS.

## Widescreen: the game's own 16:9 mode (`runtime/widescreen.c`, 2026-12-15)

The retail game supports 16:9 when the Xbox dashboard is set to widescreen. Nothing had to be patched: the runtime
reports the setting, and the game does the rest.

Observed in the code:
- The device setup `0xCE1A0` calls `XGetVideoFlags` (`0x6FC91`: `ExQueryNonVolatileSetting(XC_VIDEO_FLAGS = 8)`,
  flags in the value's high word). With `XC_VIDEO_FLAGS_WIDESCREEN` it sets the byte `[[0x1F72C8]+0x30]` and asks for
  `D3DPRESENTFLAG_WIDESCREEN`. The back buffer stays 640x480: the frame is anamorphic.
- That byte chooses the aspect ratio, 16/9 or 4/3, in the camera setup `0x9A630`, in `0xD3C60` and in `0x10DBF0`
  (called by script functions). The camera methods `0x1C5D0` and `0x982D0` pick a different stored matrix, and the
  screen inset `0xCF280` changes from 0.15 x 0.15 to 0.133 x 0.1.
- **Field of view: Hor+.** The projection `0x5843E` is `m[0] = cot(fovy/2)/aspect`, `m[5] = cot(fovy/2)`. The
  vertical field of view stays the same, so 16:9 shows more at the sides and cuts nothing. `0xD3C60` widens the view
  cone of the camera at `[[0x1F72C8]+8]` from 87 to 116 degrees (x (16/9)/(4/3)), so objects at the new edges are
  not culled.

The runtime:
- **At boot** (`FOTR_WIDESCREEN=1`): `XC_VIDEO_FLAGS` reports the widescreen bit (`runtime/kernel.c`), so the game
  sets itself up as on a console.
- **While it runs** (the F2 menu): at the next `D3DDevice_Swap`, the runtime writes the byte and reruns `0xCF280`
  (eax = the `0xCE1A0` object, recorded by wrapping it) and `0xD3C60` (eax = `[0x1F72C8]`).
- The window shows the frame at 16:9 (logical 853x480).

Confirmed by screenshots (2026-12-15): booted in 16:9, and switched from 4:3 to 16:9 live at frame 1500, the attract
demo's 3D scenes and the HUD gauges keep their proportions, with a wider view. **Not adapted by the game:** the 2D
menus and the movies are authored at 4:3 and come out stretched, as on a widescreen TV. A pillarbox for those
screens would need to know when one is shown. Not yet checked: whether the camera of the scene running at a live
switch updates at once or only at its next setup.

## Input: XPP replaced (`runtime/xinput.c`)

The six XPP entry points game code calls are replaced (stdcall, argument counts from the originals' `ret N`):
`XInitDevices`, `XGetDeviceChanges`, `XInputOpen`, `XInputClose`, `XInputGetState`, `XInputSetState`. One standard
gamepad is in port 0 (the game's gamepad type table is `0x1BF730`, passed at `0xD3179`). No memory units or other
devices are present. The buttons come from `FOTR_PAD="poll:buttons,..."`: from that `XInputGetState` call onwards the
button word is the given hex value, with the XINPUT digital bits in the low 16 bits, the 8 analog buttons
(A B X Y Black White LT RT) as bits 16-23, and the sticks pushed fully as bits 24-31 (left stick up, down, left,
right, then the right stick the same; `1000000` walks forward). Rumble is accepted and ignored.

**Host input (2026-12-15).** The window loop (`runtime/display.c`) reads the first SDL3 gamepad (hot-plugged), else
the keyboard, and `XInputGetState` returns it, OR-ed with the script if `FOTR_PAD` is set. Gamepad: south/east/west/
north = A B X Y, right/left shoulder = Black/White, triggers analog. Keyboard: left stick WASD, right stick arrows,
D-pad T F G H, A Space, B E, X Q, Y R, Black C, White Z, LT Left Shift, RT Right Shift or Tab, START Return,
BACK Escape or Backspace, thumb clicks V and B. Rumble is accepted and ignored.

## Audio: the port's own APU (`FOTR_AUDIO=native`, `runtime/audio/`, 2026-12-15)

**DSOUND runs as lifted code on an APU of the port's own, with no xemu code**: the default since 2026-12-15; xemu's
APU (below) stays as `audio = xemu` in fotr.ini, the reference. Both sit behind `runtime/apu_backend.h`, chosen in
`runtime/apu.c`, which also keeps the AC'97 controller. The behaviour follows what DSOUND relies on as xemu models
it (read for the hardware's rules, not copied); the code is new.

- **Front end** (`runtime/audio/voice.c`, `fe_method`): DSOUND's methods (the VP window, `0xFE820000`) write the
  voice structures in guest memory (`VPVADDR`, 128 bytes per voice), link voices into the 2D, 3D and multipass
  lists, start, release, pause and stop them, and set segment lists, HRTF filters and headroom. The FIFO always
  reads as empty (`PIO_FREE` = 0x80). Methods DSOUND writes that neither backend knows (0x2A0-0x2BC, 0x350,
  0x370, at start-up) are ignored, as xemu does.
- **Voice processor**, every 32 samples on its own thread (`runtime/audio/apu.c`), voice lists in order: buffers
  through the VP page table, streams through segment lists A and B (a notifier at the end of each list); 8, 16,
  24 and 32-bit PCM and Xbox ADPCM (IMA, 36 bytes per channel per 64 samples); amplitude and pitch/filter envelopes;
  pitch as a source step of 2^(pitch/4096), with cubic interpolation; the DLS2 low-pass filter; for voices 0-63 the
  HRTF (31 taps per ear, interaural delay); eight mixbins per voice with their 12-bit volumes (1/64 dB) and
  headroom; multipass submix voices (bin 31). A voice still listed but inactive traps the front end
  (`SE2FE_IDLE_VOICE`) for DSOUND to unlink it, with the interrupt (bus level 5).
- **The DSPs are stood in for, not run.** Observed with probes in xemu's DSP interpreter (2026-12-15, temporary):
  the GP's only traffic DSOUND waits on is a mailbox in GP scratch memory at offset 0x800. DSOUND writes a
  destination (word 0: X memory 0x80 + word 0), a source (word 2: byte offset in scratch), a count of 24-bit words
  (word 3) and a command (word 4, offset 0x810): 3 once at start-up (1695 words, the effects image's state from
  scratch 0x1E30), 2 to update an effect (seen once in 110 s of Bag End: 132 words from 0x1E40). The DSP copies
  (1332 of 1695 words then matched scratch; the rest is state its effects had since changed) and clears word 4.
  DSOUND later reads X memory 0x80-0xC5 once, and reads and writes EP program memory (0x1AB-0x1BA), which the EP's
  boot loaded from scratch. Everything else the GP wrote to scratch in that run was its effects' delay lines.
  So the stand-in is the DSPs' memories, the boot load (2048 words of scratch into P memory) and the mailbox copy.
  The stand-in also writes the EP's analog output meters (peak and RMS per 256 samples, EP P 0x1AB-0x1AE), which
  `GetOutputLevels` reads and the game's lip sync uses ([Lip sync](#lip-sync-the-eps-output-meters-2026-12-20)).
- **Output**: the 32 mixbins down to stereo by DSOUND's bin numbering (0-5 speakers, 6-9 the 3D crosstalk
  submixes, the centre at -3 dB, the LFE left out), 48 kHz through SDL3, paced against the device queue as xemu
  does (one to three device buffers queued). The effects themselves (I3DL2 reverb on bin 10, the game's effect
  sends 11-30) are not run, as with xemu's default (`use_dsp` off). The effects image references only bins 6-10
  and 14 (`dspimage\lotrstdfx.bin`, the state table at 0x1E30). A voice heard only through effect sends (Bag End
  has some on bins 21/22 and 27/28) is played centred at its loudest send, which is how xemu's mix plays it.
- **Differences from xemu's APU, by choice**: xemu's output without the DSP (`MON_VP`) plays every voice at its
  loudest bin, so 2D panning is lost; here each bin goes to its side. A 3D voice's HRTF: DSOUND sets the HRTF
  submixes to bins 6, 8, 7, 9 (crosstalk front-left, back-left, front-right, back-right), so the first two slots
  get the left ear and the last two the right (xemu gives all four the left ear). Cubic interpolation instead of a
  sinc resampler; a buffer's last sample (EBO) is played; a voice's last partial frame is mixed.
- **Compared** (2026-12-15, the same scripted run on both backends, `FOTR_AUDIO_WAV`, 98 s: logo movies, start
  menu, new game, Bag End walking and attacking): the movies and menu agree within 0.1 dB a second; in Bag End most
  seconds are within 1 dB per channel, the left/right balance differing by up to 1 dB (panning); two short moments
  are 2-3 dB quieter here. Hobbiton (`FOTR_WARP`): its 3D sounds are multipass voices 0 and 1 through the HRTF
  submixes. Whether it sounds right is for the user's ears.

**Without xemu at all** (2026-12-15; the default build since later that day, the only one since 2026-12-20, when
xemu's backends were removed): `make port` (`XEMU=0`) builds the port
with neither of xemu's devices (`runtime/nv2a_xemu.c`, `runtime/apu_xemu.c`, `runtime/xemu_glue.c`, `runtime/xemu/`
not compiled) and without GLib, VulkanMemoryAllocator or SPIRV-Reflect; `renderer = xemu` or `audio = xemu` then say
so and run the native one, and the F2 menu shows those two rows as Native only. Checked: it links with no xemu symbol
and no GLib, and runs the menus with sound. `make port XEMU=1` adds both xemu options, the references (and
`tools/area_sweep.py --renderer xemu` refuses to run without it). The timing header both builds share moved out of
`runtime/xemu/shim/` to `runtime/fotr_perf.h`.

## Audio: DSOUND lifted, on xemu's APU (`FOTR_AUDIO=xemu`, 2026-12-15)

**DSOUND runs as lifted code, all of it, on an emulated MCPX APU** (`runtime/apu.c` → `runtime/xemu/`). The first
route replaced DSOUND's entry points with silent host objects (`runtime/dsound.c`, removed; in git history up to
`985e575`). It leaked: DSOUND's own C++ wrapper class (vtable `0x1CC208`) reached DSOUND internals with the replaced
objects and called address 0 while loading Bag End. So audio now follows the same rule as graphics: keep the
library lifted and emulate the hardware under it.

- **The APU is xemu's** (GPL, `runtime/xemu/README.md`): its voice processor (voices, SSL streams, notifiers, ADPCM,
  HRTF) and its GP/EP DSP56300 interpreter, copied with a QEMU shim, built by `make port`. As in xemu's default
  (`use_dsp` off), the GP runs 1000 DSP cycles per 32-sample frame and the voice processor's mix goes straight to
  the output, an SDL3 audio stream at 48 kHz. An APU thread produces the frames in real time.
- **Glue** (`runtime/xemu_glue.c`): the big QEMU lock is the guest lock; physical addresses are translated by
  `guest_phys` (below); the APU's interrupt is bus level 5 (PCI slot 5; DSOUND connects its ISR `0x174F43` there.
  Level 6, ISR `0x17B4F3`, is the AC'97 controller's).
- **AC'97 controller** (`0xFEC00000`): still modelled in `runtime/apu.c`, as far as DSOUND waits on it: codec ready
  (`0xFEC00130` bit 8, else `DirectSoundCreate` fails with `DSERR_NODRIVER` after 20 ms), codec semaphore free,
  bus-master channel reset bits clear themselves (`0x17B192`).
- **Physical addresses** (`runtime/kernel.h`): `MmGetPhysicalAddress` returns the guest address with bit 31 flipped,
  so contiguous memory (`0x80000000 + n`) is at physical `n` as on the Xbox, and every other page has a physical
  address of its own. Before, a virtual page's physical address was its own address, which collided with contiguous
  memory. DSOUND builds its scatter-gather lists from these (observed: `0x8017B000` for a page of the XBE image).
- **What it took after the switch:** DSOUND loads `dspimage\lotrstdfx.bin` into GP scratch memory, resets the GP and
  waits, in `0x1740C0` (`mov [ebx], eax; cmp [ebx], 0; jne`), for the DSP to clear a word of that memory. clang
  had hoisted the load out of the lifted loop, so the loop never saw the DSP's write. The lifter now puts a compiler
  barrier on loop back edges that read memory ([recompilation.md](recompilation.md)).

**Music: the banks were missing from `unpackedISO/`; restored (2026-12-15).** In Bag End only the ambience played.
Observed: the music object's constructor (`0x8ED80`) loads three sound banks through the bank loader `0x8CE60`,
named by the path builder (directory 1, `scenes\Media\`) as `Music1.xpa`, `Music2.xpa`, `Music3.xpa`. The loader
first looks each one up with a directory search (`0x719BA`) and skips it silently when absent; the trace showed
`scenes\Media: no more files (mask Music1.xpa)` and the same for 2 and 3. `Scenes/Scene.bin` names each environment's
music wave (`MSX_Hobbiton_Interiors.wav`, `MSX_ShireOldFst_Night.wav`, …) and its ambience segment. A bank whose file
name starts with `music` is first copied to the `Z:` cache when the cache flag (`[0x1F72C8]+0x154`) is set (`0xD3CD0`).
The three files are on the disc (a fresh `.xiso.iso` from the user, read with an XDVDFS walk): `Scenes/Media/Music1.xpa`
(434,608,164 bytes), `Music2.xpa` (401,746,268), `Music3.xpa` (307,372,684). They are the only disc files that
`unpackedISO/` lacked (every other file matches by size), so they were lost after the first extraction. They are
copied back to `unpackedISO/Scenes/Media/`; Bag End's track `MSX_Hobbiton_Interiors.wav` is in `Music3.xpa`. Observed:
the game now opens all three banks; whether the music is heard is for the user to confirm. Not a DSOUND/DOLBY problem:
the banks were skipped before any sound code ran.

**Observed (2026-12-15):** the logo movies, the start menu and attract mode play with sound, and a new game loads
Bag End, plays the intro movie (`movies\English\fmv_2.xmv`), loads Bag End's dialogs and keeps running (a 90 s run
with START and A pressed every 2 s; the attack sound of the scripted A presses is heard).

To debug: `FOTR_APU=1` logs every APU/AC'97 register access; `kill -USR1 <pid>` prints each guest thread's registers
and top of stack (`dump_threads`, `runtime/kernel.c`).

## Boot sequence, part 1: entry point to device creation (first run 2026-12-14)

`build/bin/fotr` runs, in about 40 ms, from the XBE entry point to the D3D device creation (observed, `FOTR_TRACE=1`):

1. `mainCRTStartup` (boot thread) sizes the TLS, creates the main thread through `CreateThread` →
   `PsCreateSystemThreadEx` with `XapiThreadStartup` as system routine, closes the handle and ends.
2. `XapiThreadStartup` sets up the TLS and calls `mainXapiStartup`. `XapiInitProcess` creates the process heap,
   authenticates the DVD, mounts `T:` (`TDATA\56560005`) and `U:` (`UDATA\56560005`) and writes the save metadata
   (`TitleMeta.xbx`, `TitleImage.xbx`, `SaveImage.xbx`, from XBE sections loaded by `XeLoadSection`). It also sets the
   auto power-down timer (6 hours, a DPC).
3. `_rtinit` and `_cinit`: the C initializers and the 323 static constructors run.
4. Game `main` (`0x124150`): `XMountUtilityDrive` reads the cache partition table, formats `Partition5` (cluster
   64 KiB) and mounts `Z:`. Then a 19 MB contiguous allocation (`0xD6040`), memory-pool and critical-section setup.
5. Graphics start-up: `sub_000CE1A0` calls `Direct3D_CreateDevice` (`0x194FC0`). D3D allocates its push buffer (2 MiB
   contiguous) and calls `D3D_CMiniport_InitHardware` (`0x197C00`). That function connects the GPU interrupt
   (`KeInitializeDpc`, then **`HalGetInterruptVector`**), and the run stops there.

About 300 kernel calls in all (304 on a fresh hard disk), to 26 distinct functions. Nothing faulted in the lifted code on the way. No game file has
been opened from `D:` yet.

That run stopped where D3D programs the NV2A; since 2026-12-15 D3D runs as lifted code on an emulated NV2A
([Graphics](#graphics-d3d-lifted-on-xemus-nv2a-runtimenv2ac-runtimedisplayc-2026-12-15)).

## Boot sequence, part 2: to the start menu, attract mode and Bag End (first run 2026-12-15)

`build/bin/fotr` now runs past device creation into the game's main loop, headless (observed, `FOTR_TRACE=1`):

1. `Direct3D_CreateDevice` completes: D3D's hardware initialisation (RAMHT, DMA objects, PFIFO, PGRAPH) runs on the
   emulated registers. The first kickoff carries 732 methods.
2. The game loads its fonts (`D:\fonts\MyriadMM.ttf` through the `\??\` root directory handle `0xFFFFFFFD`),
   `scenes\Media\Textures.xpr` and `Resources.xpb`, and enumerates directories (`FindFirstFile` →
   `NtQueryDirectoryFile`).
3. It plays the four logo movies (`movies\English\logo_1.xmv`, `movies\logo_2-4.xmv`): XMV decodes them as lifted
   code (MMX), its audio stream completing in real time. The XMV MMX paths thus run end to end, though no output is
   compared yet.
4. **Start menu:** `scenes\Media\Menu_Start_Menu.xpa`, `movies\start_menu.xmv` (the menu's background movie) and
   `xboxmedia\menus\start_menu\start_menu_English.xpr`. With no input it goes on to **attract mode**
   (`movies\attract.xmv`) and back.
5. With START and A pressed every two seconds (`FOTR_PAD`), it starts a new game. It loads `Menu_Load_Generic.xpr/.xpb`,
   `pause_menu.xpr`, `scenes\Scene.bin`, `Party_Frodo.xpr/.xpb/.xpa`, then **Bag End**:
   `scenes\Shire\Bag_End\Media\lua.bin`, `Sound.xpa`, `Dialogs_English.xpa`, `Textures.xpr`, `Resources.xpb`.

On the way, the runtime gained `NtQueryDirectoryFile` (one entry per call, `FileDirectoryInformation`, wildcard
masks), reserve-and-commit for `NtAllocateVirtualMemory(MEM_COMMIT)` at no address (the heap's large blocks), and
names relative to `ObDosDevicesDirectory()`. Code discovery missed two functions the game calls through vtables:
`0x10AC10` (just after a switch table) and `0xA0850` (in a table of 20-byte records). `analyze_xbe.py` now finds
both kinds; see the roadmap.

That run stopped loading Bag End, in DSOUND's C++ wrapper code called on a buffer object the runtime had created.
It was resolved the same day by keeping all of DSOUND lifted on an emulated APU ([Audio](#audio-the-ports-own-apu-fotr_audionative-runtimeaudio-2026-12-15)).

## C++ exceptions and save signing (2026-12-15)

- **The first caught exception.** A 0-byte `TDATA\56560005\wxp.dat` (left when a play-test stopped while saving)
  makes the buffer reader at `0x11FE00` throw `WXP_EXCEPTION_TYPE` (read past the end) at boot. The loader at
  `0x120690` has a `try`/`catch (WXP_EXCEPTION_TYPE)` (FuncInfo `0x1D50E0`, catch funclet `0x1207D9`) that returns
  false. The runtime has no `RtlRaiseException` dispatch or `RtlUnwind` yet: the shim prints the exception and stops.
  *Inferred:* any truncated or corrupt save takes this path, so saves are not safe until dispatch lands. Worked around
  by deleting the file. Before this, only an uncaught exception (out of memory) had been seen.
- **`XcSHAInit/Update/Final`** (SHA-1) are implemented: the first play-test stopped on them when the game signed a
  save. Checked against the standard SHA-1 test vectors.

## Lip sync: the EP's output meters (2026-12-20)

Reported by the user: in the opening Bag End cutscene Gandalf's and Frodo's lips do not move; on a real Xbox (the
user's console and disc) they do. Observed with temporary probes in the lifted C and in the EP's DSP code:

- **The jaw is driven by the output level, not by keyframes.** A dialog line (`0x9B4C0`) plays the speaker's `speak`
  animation on `jaw_bone` through the composite layer's play (`0x171B0`) and the leaf's (`0x15500`). Its descriptor
  carries a pointer (descriptor +0x64, layer +0x80) to three floats in the character (+0x5F4): min and max in dB and a
  rate (Frodo -7, -4, 5; `GandalfIGC1` -6, -2, 5). With it set, the layer update (`0x14BD0`, from `0x14CE5`) takes
  `level = 0x8B430()`, `dB = 10 log10(level)`, phase = (dB - min)/(max - min) clamped to 0-1, rises to it at once
  and falls by `exp(-dt rate)`, and picks the jaw keyframes from the phase (`0x12DD20`).
- **The level is `IDirectSound_GetOutputLevels`.** `0x8B430` adds the left and right analog RMS of `DSOUTPUTLEVELS`
  and scales by 2^-21. `CDirectSound_GetOutputLevels` (`0x16FCD9`) copies 16 words from `0xFE85A6AC`, the EP's P
  memory 0x1AB-0x1BA, and zeroes the peaks when asked to. It is the only caller of `GetOutputLevels`.
- **The EP's program computes them** (disassembled from the EP's P memory after boot, with xemu's DSP56300
  disassembler built locally): for each EP frame of 256 samples of the analog stereo output (X 0x400 left, 0x500
  right) the peak (largest magnitude) and the RMS (sum of squares / 256, then a 23-step bit-by-bit square root),
  24-bit fractions, at X 0x62F-0x632 (peak L, peak R, RMS L, RMS R; P 0x3E4-0x438). Command 0xF copies them to
  P 0x1AB-0x1AE (handler P 0x1DE). The digital meters (0x1AF-0x1BA) come from the AC-3 side, which the game does not
  read.
- **Cause:** the port stands in for the DSPs without running them, so the meters stayed 0, the level was 0, the
  phase stayed 0 and the jaw closed (keyframe index frozen while the body layer's advanced).
- **Fix** (`runtime/audio/apu.c`, `output_levels`): every 256 output samples the runtime writes the peak and RMS of
  what it plays to EP P 0x1AB-0x1AE, in the EP's format. With it, during the opening cutscene (Frodo047, Gandalf059,
  ...) the jaw phase covers 0-1: open on loud syllables, closing over 0.1-0.2 s. Whether the amount of opening
  matches the console is for the user's eyes; the output level here was within about 1 dB of xemu's ([Audio](#audio-the-ports-own-apu-fotr_audionative-runtimeaudio-2026-12-15)).

Also observed: a scripted run that presses a button while a cutscene line plays skips the line, and skipping the
last queued line ends the cinematic (`0x9C7E0` → `0xAB8C0`, the script's `EnableCinemaMode` callback). A new game
needs only one START (`FOTR_PAD="300:10,302:0"`); a second press during the opening cutscene skips it.

## Validation: a non-leaf chain end to end (`make test`, `tests/chain_test.c`)

`chain_test` links the whole lifted program with the runtime and calls the CRT's `sprintf` (`0x7681E`) on a guest
thread, through `kernel_call_guest`. The chain is `sprintf` → `_output` → `write_string`/`write_char`, `_getptd`
(through `fs` and the TLS), and for floating point `_cfltcvt` → `_fltout2` → `$I10_OUTPUT` with its 96-bit integer
multiply (`__multtenpow12`, `___ld12mul`). `_cfltcvt_init` is called first, as the CRT's `__xi` initializers do.
Every result is compared with host `snprintf`. **Result: 45,000 checks, 0 failures.**

| Formats | Inputs |
|---|---|
| `%d %i %u %x %X %o %c %lu %hd %hu`, widths, `-`, `+`, space, `#`, `0`, precision, `%%` | 20,000 random ints (byte, short and full range) |
| `%s %10s %-10s %.3s` | 5,000 random printable strings, 0-39 characters |
| `%f %.2f %10.4f %e %.3e %E %g %G %.10g %-12.3f %+.1f` | 20,000 doubles, 10⁻⁶-10⁹, both signs, plus exact eighths |

Two differences from the host are the MSVC CRT's documented behaviour, and the test's reference applies them:

- **Three exponent digits** (`1.5e+008`), where C99 prints two.
- **Double rounding** (312 of the 20,000 doubles). `$I10_OUTPUT` first rounds the value to 17 significant digits
  (half up), then `_cftoe`/`_cftof` round that digit string, half up again. A double just below a half-way point
  (969.28624999999999545 printed with `%e`) thus comes out rounded up (`9.692863e+002`), where the host gives
  `9.692862e+002`. The test accepts the guest's text only where this rule says "up", and only if it equals the
  host's output for the next double away from zero. The whole path is integer code (no x87 instruction between
  `_fltout2` and the digits), so the lifted code should match the Xbox bit for bit here *(inferred; not compared
  against hardware or xemu)*.

## Not done yet

What the runtime still lacks (kernel functions, graphics and sound gaps) is tracked in
[roadmap.md, Open work](roadmap.md#open-work).
