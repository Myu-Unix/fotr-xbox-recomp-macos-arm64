# Port target and static recompilation

_Started 2026-12-14. The port target, the lifter's design and what has been checked. Progress is tracked in
[roadmap.md](roadmap.md)._

## Port target: macOS on Apple silicon, Vulkan renderer

| | Target |
|---|---|
| OS / CPU | macOS on Apple silicon (arm64). The development machine is one: Apple clang, `arm64-apple-darwin` |
| Game code | `Default.xbe` lifted to C by `tools/lift.py`, compiled by clang for arm64 |
| Renderer | **Vulkan**, on macOS through MoltenVK (Vulkan on Metal; installed here with Homebrew as `molten-vk`) |
| Window, input, audio | Proposed: SDL3 (installed here with Homebrew) for the window and Vulkan surface, gamepads (in place of XInput) and audio output (under the DSOUND replacement). To confirm at milestone 5 |
| Assets | The unmodified disc files in `unpackedISO/`, read through the game's own recompiled loaders |

Other platforms aren't excluded: the lifted C and the Vulkan renderer are portable. But macOS/arm64 is the one
the work is built and tested on.

### What the target implies (inferred from the platform, not yet exercised)

- **No x86 at runtime, at all.** Rosetta 2 runs 64-bit x86 only. Nothing on an Apple silicon Mac executes this
  32-bit code, so every function is recompiled. The port has no interpreter fallback and no inline assembly, and the
  original code can't run side by side on the host as a reference. References are host semantics (the CRT tests below)
  or an emulator (xemu) on the side.
- **32-bit guest pointers in a 64-bit process.** Guest memory is one 4 GiB reservation (`g_mem`, see `runtime/guest.c`);
  a guest pointer stays a `uint32_t` offset into it, and the guest's own structures keep their 32-bit layout. Host APIs
  (Vulkan buffers, file reads) receive `g_mem + address`. The same model as N64Recomp and XenonRecomp.
- **Same byte order.** x86 and arm64 are both little-endian: no byte swapping, unlike Xbox 360 ports.
- **Weaker memory model.** x86 is TSO; arm64 reorders loads and stores. Single-threaded lifted code is unaffected.
  Guest threads (the game creates them with `PsCreateSystemThreadEx`; the audio libraries run their own) need
  `lock`-prefixed instructions as host atomics (332 `lock xadd` sites, 4 `cmpxchg`), and may need barriers where
  guest code relies on TSO ordering. Today the lifter translates `lock` instructions as plain ones.
- **x87 without 80-bit floats.** On arm64 `long double` is `double`. The CRT sets the x87 to 53-bit precision
  ([xbe-analysis.md](xbe-analysis.md#c-runtime-libcmt-identified-by-hand-2026-12-14)), so `double` arithmetic
  matches the x87 mantissa for each basic operation. It doesn't match the 15-bit exponent range of x87 registers
  (intermediate overflow and denormals). Nor does it match sequences of transcendental instructions: those keep 64-bit
  significands internally. Measured (below), `exp` and `pow` lose about 1 ulp per unit of the result's binary exponent.
  Of the 79 `fldcw` sites, the 12 with a constant operand all load `0x27F` (53-bit, round to nearest). The other 67
  load values computed at run time, mostly save/modify-rounding/restore around integer conversions.
- **16 KiB host pages** (Xbox: 4 KiB). This matters only if guest page protection (`MmSetAddressProtect`,
  `NtAllocateVirtualMemory`) is ever mapped onto host `mprotect`.
- **Graphics through Vulkan.** D3D8 calls and the NV2A push buffers the D3D library writes are replaced by a Vulkan
  renderer. Vulkan has no quad primitives (D3D8 on Xbox has them), so quads become indexed triangles. Fixed-function
  state and NV2A vertex programs and register combiners become generated SPIR-V. Swizzled textures need unswizzling,
  as `tools/xpr_extract.py` already does. MoltenVK and the Vulkan loader ship inside the app bundle.

## Lifting approach (milestone 4 decision, 2026-12-14)

**Decision: our own lifter, `tools/lift.py`, x86 → C, in the style of N64Recomp/XenonRecomp.** Reasons:

- It sits on what exists: capstone (already the analyzer's decoder) and the function map (entries, jump tables,
  no-return functions, SEH/C++ EH metadata). The map's 10,371 entries are its input.
- C output compiles for any host, arm64 first. The LLVM-based x86 lifters (remill/McSema, rev.ng) emit LLVM IR and bring
  their own state and runtime models. Those would still need the per-title work: calling conventions, SEH/C++ EH,
  x87, the kernel boundary.
- The port needs control over exactly those points: `ret N`, register-argument helpers, `fs:[0]` exception chains,
  x87 precision, calls into the replaced libraries. A small lifter we own makes each one explicit.

### Design (observed in `tools/lift.py` and `runtime/x86.h`)

- **Unit**: one function-map entry → `void f_XXXXXXXX(Cpu *c)`. Instructions reachable from the entry without leaving
  the function are decoded and emitted in address order, with gotos to labels named by guest address. Blocks below
  the entry (shared tails, as in `strchr`) are reached by an initial `goto`.
- **State**: `Cpu` holds the 8 general registers, the `fs` base, the x87 state and a flags slot for calls. Flags are a
  local struct per function, so clang drops the flag computations nobody reads. Flags are dead across calls and returns
  by compiler convention; the few hand-written functions that pass them are found and handled (below). DF is a local, 0 at entry (ABI).
- **Memory**: `R8/16/32/64`, `W8/16/32/64` on `g_mem + addr`; unaligned accesses through `memcpy`.
- **Calls**: push the guest return address, call the callee's C function, or `guest_call(c, target)` for indirect
  calls and callees outside the unit. `ret N` pops 4 + N bytes. The return address on the guest stack isn't used for
  control flow. A `jmp` to another entry is a tail call.
- **Indirect jumps**: a `switch` over the jump table's targets from the function map. A jump without a known table
  switches over every label of the function. Anything else goes to `guest_call` (it faults until the runtime resolves it).
- **x87** (`runtime/x87.h`): the register stack is 8 `double`s in `Cpu` with a top index (`ST(i)`), plus the status
  word (C0-C3) and the control word. The lifter decodes x87 instructions from their opcode bytes (D8-DF and the ModRM
  `reg` field, as tabulated in the Intel SDM) instead of capstone's mnemonics: one table covers every memory and
  register form, including the reversed `fsub`/`fdiv` register forms. Its 144 arithmetic register forms were checked
  against capstone's operand order: 0 mismatches. `fnstsw ax` composes C0-C3 and TOP, so MSVC's `fnstsw; test ah, 0x41;
  jp` and `sahf; ja` idioms work through the existing flag code. Rounding control is honoured by `fist(p)` and
  `frndint`, which store the "integer indefinite" value on overflow. 80-bit `fld`/`fstp tbyte` convert to and from double.
  The transcendental instructions use host libm. Not modelled: precision control, exception flags, the tag word, stack
  overflow.
- **SSE and MMX** (`runtime/simd.h`, 2026-12-14): the Xbox CPU is a Pentium III, so SSE1 and MMX (plus the SSE
  integer extensions `pavgb`/`pshufw`), no SSE2. `Cpu` gains 8 `xmm` registers (a union of 4 floats / 4 dwords / 2
  qwords) and 8 `mm` registers (`uint64_t`). Lanes are array elements: both architectures are little-endian, so lane i
  is element i, as in memory. Packed and scalar operations are inline helpers per lane. Moves go through the integer
  view, so NaN payloads survive `movaps`/`shufps`. An MMX instruction with an `xmm` operand would be SSE2 and is
  rejected. Not modelled (inferred to be safe): MXCSR, since the program never executes `ldmxcsr`/`stmxcsr` (census),
  so it keeps the reset value 0x1F80 (round to nearest, no flush-to-zero), which is what host `float` arithmetic does;
  MMX/x87 register aliasing (`emms` is a no-op); the approximation of `rsqrtss` (exact `1/sqrt` instead, 1 site);
  alignment faults.
- **Bit-string `bt`/`bts`/`btr`/`btc`** with a memory operand and a register offset address
  `base + 4·(offset >> 5)`, bit `offset & 31` (signed offset), as the SDM defines. `strpbrk`/`strcspn` use this for
  their 256-bit character set.
- **Flags across calls.** Compiled code never passes flags through a call, but the CRT's hand-written x87 math does:
  `call _fload_withFB; je ...` tests the ZF the callee left, and `_sqrt_body` is entered with it live. The lifter finds
  such functions from capstone's flag read/write sets. *Flags-in*: some path from the entry reads a flag before writing
  it. *Flags-out*: some caller reads a flag after the call before writing it, with returns and tail calls followed. It
  passes the flags through `Cpu.fl` only around those calls. Program-wide this finds exactly 9 flags-in functions
  (`_sqrt_body`, `_sin_body`, … the `_xxx_body` of each one-operand math function) and 2 flags-out functions
  (`_fload_withFB`, `_fload_withFB_ci`), all in the CRT. (capstone 5 reports no flag writes for `test [mem], reg`; the
  lifter overrides it.)
- **Dispatch**: each output file ends with `g_lifted`, its functions sorted by guest address. `guest_call` in
  `runtime/guest.c` looks the target up there and faults on a miss. `--closure` adds every function reached by a direct
  call or jump, and the targets of the CRT x87 dispatch tables, transitively.
- **Memory other threads write** (2026-12-15): guest memory is a plain array, so clang may keep a loaded value in a
  register across a loop that does not store. A polling loop then never sees a device's write (observed: DSOUND
  waits at `0x1740C0` for the APU's DSP to clear a word, and spun forever). On each back edge of a loop that reads
  memory and calls nothing, the lifter emits `GUEST_BARRIER()` (a compiler memory barrier), or `GUEST_SPIN()` if the
  loop stores nothing: the barrier, plus giving up the guest lock every 65,536 passes so a thread polling a flag
  another guest thread sets cannot starve it (`runtime/x86.h`). In the whole program: 682 polling loops, 1,673 others.
  This is a compiler barrier only. arm64's hardware ordering is still the open question below.
  **Loops with a call** (2026-12-15) are `GUEST_SPIN()` too: they can poll through the callee. DSOUND's wait for a voice
  to stop (`0x17684E` → `0x175C73`, reading the time and the voice's flag) held the guest lock, so the APU thread could
  not raise the interrupt that ends it, and every such wait ran into DSOUND's 500 ms timeout: the freezes while walking
  in Bag End ([runtime.md](runtime.md#hitches-the-500-ms-freezes-while-walking-2026-12-15)). Now 3,463 back edges
  yield (2,781 of them in loops with a call), 1,673 are barriers only.
- **Not translated** instructions become `x86_fault()` calls, so a whole program always compiles, and the census lists them.
- **Output** is a translation of the game's code: the `Makefile` writes it to `build/recomp/` (git-ignored), never
  committed. Objects go to `build/obj/`, test programs to `build/bin/`. clang runs with `-ffp-contract=off`, because
  arm64 has fused multiply-add and x86 rounds every SSE and x87 operation separately.

### Validation: C runtime leaf functions (`make test`, `tests/crt_leaf_test.c`)

22 CRT functions are lifted, compiled with clang `-O2` for arm64 and run on random inputs against the host C library
or 64-bit host arithmetic. Every call also checks stack balance (including callee-popped `ret 0x10`) and that
`ebx`/`esi`/`edi`/`ebp` are preserved. **Result: 599,796 checks, 0 failures**:

| Functions | Inputs |
|---|---|
| `strlen`, `memset`, `memcmp` | lengths 0–300, every alignment 0–7 |
| `memmove`, `memcpy` (0x79A70) | 20,000 random overlapping and disjoint copies each, both directions |
| `strcmp`, `strncmp`, `strcpy`, `strcat`, `strncpy`, `strchr`, `strrchr`, `strstr` | 3,000–5,000 random strings each, small alphabets so matches happen, bytes ≥ 0x80 |
| `strpbrk`, `strcspn` (bit-string `bts`/`bt` on a 256-bit set) | 5,000 random strings each, bytes 1–255, sets partly drawn from the string |
| `_allmul`, `_alldiv`, `_allrem`, `_aulldiv`, `_aullrem` | 20,000 random 64-bit pairs each, mixed magnitudes and signs |
| `_allshr`, `_aullshr` (count in `cl`, value in `edx:eax`) | all counts 0–255 |

Findings from the tests:

- **`strcpy` and `strcat` were swapped in `symbols/manual.json`** (observed, corrected). `0x79EF0` is `strcpy`
  (`push edi; mov edi, dst; jmp 0x79F65` into the copy loop), and `0x79F00` is `strcat`, which first scans to the end of the
  destination. Each lifted function matches its host counterpart on 3,000 cases with the names corrected, and
  fails with them swapped.
- **`memcpy` `0x79A70` behaves as `memmove`**, correct for overlapping copies too. This is consistent with the "same
  `memcpy.asm` body" evidence. The name stays medium confidence.
- **The analyzer missed memmove's backward jump table.** `neg ecx; jmp [ecx*4 + 0x76D08]` indexes the table
  downwards. Its targets were not entries or labels, and the lifted `memmove` faulted on short backward copies.
  `analyze_xbe.py` now reads such tables backwards (fixed in `jump_table()`).

### Validation: C runtime x87 math (`make test`, `tests/x87_math_test.c`)

31 math entry points are lifted with their closure (121 functions, including the error paths through `_87except` and
`_matherr`), compiled for arm64 and run on 20,000 random inputs each, in their normal domains, against host libm. Both
the stack-argument form (`sin`) and the intrinsic form (`_CIsin`, operands on the x87 stack) are tested. Every call
also checks stack balance, callee-saved registers, the x87 stack (exactly the result is left) and the restored control
word. **Result: 3,040,000 checks, 0 failures.**

| Functions | Result against host libm |
|---|---|
| `sqrt`, `floor`, `ceil`, `fmod`, `ldexp`, `frexp`, `_ftol2` (and `_CI` forms) | bit-exact |
| `sin`, `cos`, `tan` | 0 ulp (one x87 instruction each, modelled by the same libm call) |
| `atan`, `atan2`, `asin`, `acos`, `log` | ≤ 1 ulp |
| `log10` | ≤ 2 ulp |
| `exp` | ≤ 2 ulp for \|x\| ≤ 1, 8 for \|x\| ≤ 10, 99 for \|x\| ≤ 100, 433 for \|x\| ≤ 700 |
| `pow` | ≤ 3 ulp when \|y·log2 x\| < 4, 26 below 30, 300 below 300 |

The `exp`/`pow` error is the missing 80-bit intermediate (observed). They compute `t = x·log2 e` (or `y·log2 x`), then
`2^t` by `frndint`, `f2xm1` and `fscale`. Rounded to 53 bits, `t` carries an absolute error of about |t|·2⁻⁵³, which
becomes a relative error of the same size in the result. On the x87 that error is 2¹¹ times smaller. Small arguments,
the common case in game code, are within a few ulps.

Finding: **five code addresses were missing from the function map**. The `fmod`, `atan2` and `exp` dispatch tables
(`mov edx, table; jmp _ctrandisp1`) hold code pointers at +0x10 that `_trandisp1/2` reach with `jmp [ebx]`. The tables
start with a name string, so the pointers are unaligned and the data scan never saw them. `analyze_xbe.py` now seeds
them (source `crt-disp`): 10,371 → 10,376 entries.

### Validation: SSE and MMX (`make test`, `tests/simd_test.c`)

Four game functions in `.text`, found through the census, are lifted and run on random inputs against reference C that
does the same single-precision operations in the same order. The results must match bit for bit. Two XGRPH library
functions are tested against the NV2A swizzle order that `tools/xpr_extract.py` already decodes the disc's textures with.
Every call also checks stack balance and callee-saved registers. **Result: 1,012,026 checks, 0 failures.**

| Function | What it is (inferred from the code) | Instructions exercised | Inputs |
|---|---|---|---|
| `0x117A0` (29 callers) | 4×4 matrix product, stdcall `(a, out, b)`, returns `out` | `movaps`, `shufps` broadcasts, `mulps`, `addps`, then `rep movsd` from an aligned temporary | 20,000 random matrices, also in place (`out == a`) |
| `0x11BE50` (12 callers) | 4×4 transpose, `ecx` source, `eax` destination | `movaps`, `shufps` | 20,000 matrices of random bits, NaNs included (moves must keep payloads) |
| `0x11A60` (13 callers) | 3-vector lerp `a + t·(b − a)`, `ecx` out, `edx` a, stack b, t | `movss`/`movhps` loads (lanes 0, 2, 3), `subps`, `mulps`, `addps`, stores | 20,000 random vectors |
| `0x1A510` | 2-vector length, result on the x87 stack | x87 `fmul`/`faddp`, then `sqrtss` through the stack | 20,000 random vectors |
| `XGSwizzleRect`, `XGUnswizzleRect` | Linear ↔ swizzled texture copy | `movups`/`movaps`/`movntps`, `movlhps`/`movhlps`, `unpck*ps`, `shufps`, MMX `movq`, `punpck*`, `pshufw` | 2,000 textures, 1–256 × 1–256, 1/2/4 bytes per pixel, rect/point NULL or explicit; swizzle, compare with the Morton order, unswizzle back |

The MMX helpers (34 operations: add, subtract, multiply, compare, pack, unpack, logic, shifts) and `pshufw` are
also checked on 20,000 random operand pairs each, against a separate lane-by-shift reference with no unions, written
from the SDM's pseudocode. Saturation edges and shift counts past the lane width are included. The float/int
conversions are checked at their edges: halfway cases, ±2³¹, NaN and infinity give the integer indefinite.

Finding: **the XDK's `XGSwizzleRect`/`XGUnswizzleRect` ignore Pitch inside a 4-row block** (observed in the
disassembly). The SSE paths step from row to row by Width (local `[ebp+8]`, set at `0x1A2819` from the Width
argument, read at `0x1A2B0E`) and use Pitch only between blocks. With a padded pitch they read padding bytes. The
lifted code does the same, so the test uses tight pitches (and Pitch 0, which means tight). Game calls with a padded
pitch, if any, would show the same artefact on the Xbox.

The MMX paths of the XMV video decoder (`pmaddwd`, `packuswb`, …) are not exercised by a function-level test yet.
They are covered only by the helper checks above.

### Census: what remains untranslated (`make census`, latest 2026-12-15)

**10,400 of 10,403 functions** lift with every instruction translated. What remains is `int 0x2D` in
`OutputDebugStringA` (replaced by the runtime, `runtime/xapi.c`) and 2 entries that are data, not code (`0x97EB4`, a
`gap` seed, and `0x100053`, a misaligned `data-scan` hit; no callers). The lifter has nothing left to translate in
game code. The whole program (`make recomp`) lifts in about 30 s and compiles with clang `-O1` in about 80 s (9.4 MB
object, arm64).

How it got there (functions fully translated, of the entries then in the map):

| Date | Change | Translated |
|---|---|---|
| 2026-12-14 | before x87 | 9,200 of 10,376 |
| 2026-12-14 | x87: every form the program uses (38,276 sites, 78 forms) | 10,142 |
| 2026-12-14 | SSE/MMX (7,897 sites, 62 mnemonics) and bit-string `bt`/`bts` | 10,365 |
| 2026-12-14 | with the runtime: `rdtsc` (733 MHz counter from the host clock, `guest_rdtsc`), `cli`/`sti` no-ops | 10,369 |
| 2026-12-15 | `in`/`out` call the runtime (`guest_port_in/out`: no device answers, reads give 0), `wbinvd` a no-op, because D3D's miniport now runs lifted over the emulated GPU ([runtime.md](runtime.md#graphics-d3d-lifted-on-xemus-nv2a-runtimenv2ac-runtimedisplayc-2026-12-15)); 27 entries found when the recompiled game called them | 10,400 of 10,403 |

Untranslated instructions become fault calls, so the whole program has compiled at every step.

## Native renderer (plan, 2026-12-15)

**Decision (the user, 2026-12-15): the port gets its own renderer; xemu's NV2A stays as an option and as the
reference.** Selected at start-up (`FOTR_RENDERER=native|xemu`, [runtime.md](runtime.md#graphics-d3d-lifted-on-xemus-nv2a-runtimenv2ac-runtimedisplayc-2026-12-15));
native has been the default since 2026-12-15, and xemu's is built only by `make port XEMU=1`. The native renderer is **self-contained**: no xemu code, so it
can later run without it (the user's preference "in spirit"; GPL-2.0 is fine for testing). xemu's sources are read
for NV2A behaviour and its frames are the comparison, so a disagreement points at a bug on one side rather than one
shared by both. Audio has its own native APU since 2026-12-15 ([runtime.md](runtime.md)), so a port without xemu is possible: since 2026-12-15 `make port`
builds none of xemu's code, and `make port XEMU=1` adds xemu's renderer and audio as the references. **Removed
2026-12-20:** xemu's backends and `XEMU=1` are gone; the native renderer and audio are the only ones.

**Where it plugs in: the push buffer, not D3D's entry points.** Observed in `Default.xbe` (2026-12-15):
- 16 game functions (`0xC7C50`-`0xCC400`, the scene and mesh drawing) call `D3DDevice_RunPushBuffer` from 17 sites:
  prebuilt NV2A push buffers from the `.xpb` files.
- 3 game functions write NV2A methods inline with D3D's space check (`D3D_MakeRequestedSpace` `0x191A40`):
  `sub_00026030` (method `0x1710`), `sub_000CE110` (`0x1EA4` and `0x0B80`, a constant load), `sub_000F6A20`.
- 30 game functions read D3D's device (`D3D_g_pDevice` `0x19EE1C`), others D3D globals (`0x19F0D8` 15 functions,
  `0x19FD28` 14, `0x19D5DC` 10).
A D3D-level renderer would need an NV2A method interpreter for these anyway, so the renderer is that interpreter:
it consumes the method stream both backends see, from the same trapped registers. D3D stays lifted code.

**Design.**
- `runtime/gpu/fifo.c`: registers, the synchronous pusher, objects, PCRTC, PVIDEO. Done (step N1).
- `runtime/gpu/pgraph.c`: Kelvin state from methods, then draws and clears handed to the renderer. The 2D classes
  (`0x39`, `0x62`, `0x9F`) run once at start-up: CPU copies are enough.
- A Vulkan renderer of its own (MoltenVK): surfaces from `SET_SURFACE_*` (colour, zeta, swizzled or linear) kept on
  the GPU and written back to guest memory only when the CPU reads them; vertex fetch (vertex arrays, inline arrays,
  inline indices); vertex programs and the fixed-function pipeline translated to SPIR-V; register combiners to
  fragment shaders; texture formats (swizzled, DXT, YUY2 for movies); presentation through its own swapchain.
- Fences: today the semaphore is written when the method runs, and GPU work is only waited for at the flip. Once
  the CPU reads what the GPU wrote (render targets locked, textures rendered to), a fence the CPU waits on must
  cover the GPU work before it (submit and write back at the semaphore release).

**Steps.**
1. ✅ N1 (2026-12-15): the backend switch; registers, pusher, fences, software methods, flips; the game runs to Bag
   End at 30 FPS with a black window; the method census ([runtime.md](runtime.md#the-ports-own-nv2a-fotr_renderernative-runtimegpu-2026-12-15)).
2. ✅ N2 (2026-12-15): Vulkan device, surfaces, `CLEAR_SURFACE`, write-back to guest memory at each flip: first
   pixels (every clear is black; `FOTR_NV2A_TINT=1` shows them). The swapchain is deferred: the window still shows
   guest memory, as for xemu, until presentation is the bottleneck.
3. ✅ N3 (2026-12-15): vertex fetch (arrays by index or range, inline arrays, immediate vertices), vertex programs
   translated to GLSL, every primitive as an indexed list, drawn in the vertex's diffuse colour: Bag End's 3D
   geometry, the HUD and the loading screen show as flat shapes, at 30 FPS. Fixed function is not implemented: FOTR
   never uses it (no composite matrix method in the census). Depth-only draws (shadow maps) are skipped until N5.
4. ✅ N4 (2026-12-15): textures (the formats FOTR uses: DXT1/3 as BC1/2, linear and swizzled A8R8G8B8 and
   X8R8G8B8, YUY2), the texture stages and the register combiners translated to GLSL, blending and the alpha test
   (combiners and blending moved here from N5: without them a texture cannot be shown right). The movies, the start
   menu over its movie and a textured Bag End show; Bag End at 56 FPS with `FOTR_60FPS=1`.
5. ✅ N5 (2026-12-15): depth/stencil, culling, polygon offset, w-buffering, the shadow maps (depth-only passes into
   the Z16 surfaces, sampled from there with a comparison sampler), fog, the window clip; also cube maps and
   pass-through texture stages, missing from N4 (Bag End's bump-mapped hearth). Bag End in 3D, by eye the same as
   xemu's frame; 52 FPS with `FOTR_60FPS=1`.
   **Fix (2026-12-15): the game froze entering Hobbiton** (Bag End never takes this path). Observed: the pusher
   stopped at "nested push buffer call" and the game waited forever in D3D for push buffer space (`0x191910`).
   `D3DDevice_RunPushBuffer` (`0x191410`) has two forms: a JUMP into the prebuilt buffer, or, at `0x191530`, a NOP
   with software method 3 followed by a CALL and 4 data words. D3D's service routine (`0x198F10` → `0x198E90`)
   applies the buffer's fixups, writes a JUMP back past the data words at its tail, and writes
   `PFIFO_CACHE1_DMA_SUBROUTINE` (`0x324C`) with bit 0 clear. Inferred: on the hardware the pusher has already taken
   the CALL when the software method runs, and that write cancels it, so the CALL works as a JUMP. The native pusher
   is synchronous: the write comes first. It now keeps it and treats the next CALL as a jump. Confirmed: a warp to
   Hobbiton (`FOTR_WARP=Hobbiton,Shire,Trans_Hobbiton_Night`) and the user's own play get through.
   **Area sweep fixes (2026-12-15).** Texture stage modes 9-17 (the dot product family, as xemu's `psh.c`):
   DOTPRODUCT (17), DOT_ST (9), DOT_RFLCT_DIFF (11), DOT_RFLCT_SPEC (12: a normal from three dot products, the eye
   vector reflected about it into a cube map; Hobbiton, Bree, Lothlorien), DOT_STR_CUBE (14), DPNDNT_AR/GB (15, 16),
   with the dot mappings and input stages of SET_SHADER_OTHER_STAGE_INPUT (`0x1E78`, in the fragment program's key
   only when such a mode is on). Border colours: Metal has three, so the nearest (by alpha, then brightness), said
   once per colour and only when a stage clamps to the border.
   **The remaining stage modes (2026-12-15), ahead of the sweep:** CLIPPLANE (5: discard by each coordinate's sign,
   `SET_SHADER_CLIP_PLANE_MODE` `0x17F8` in the key when used), BUMPENVMAP and BUMPENVMAP_LUM (6, 7: the input stage's
   blue and green as signed bytes through the 2x2 matrix `SET_TEXTURE_SET_BUMP_ENV_MAT` `0x1B28` + 64 × stage, stored
   00, 01, 11, 10 as in xemu; luminance scale `0x1B38` and offset `0x1B3C`; push constants), DOT_ZW (10: depth =
   dot<sub>i-1</sub> / dot<sub>i</sub>, clamped to [0, 1]; *inferred* from D3D's `texm3x2depth`, xemu leaves depth
   alone) and DOT_RFLCT_SPEC_CONST (18: DOT_RFLCT_SPEC with `SET_EYE_VECTOR` `0x181C` as the eye). Semantics as xemu's
   `psh.c`. *Checked*: each mode's generated GLSL compiles (glslang, a stand-alone harness over `psh.c`); Bag End
   renders as before. *Not yet seen in the game*: no area run so far uses them (Bag End's census: modes 0-4). Still
   not done: BRDF (8, unimplemented in xemu too) and DOT_STR_3D (13) with 3D textures in general (`tex.c` rejects
   dims ≠ 2; none seen so far).
   **Menus (observed 2026-12-15, scripted pad, native):** the pause menu and the world map screen draw right; the
   white band over the pause menu and the world map's white square and garbage are xemu backend bugs only. Observed: `Lothlorien/IGC_mirror` on the native
   renderer draws with no renderer message; on xemu the same run stopped presenting frames after the warp (its PFIFO
   thread in `pgraph_vk_bind_textures` → `vkCreateImage`, the game waiting for push buffer space), not followed up.
6. ✅ N6: frame comparison with xemu, scene by scene (closed 2026-12-16: the user's testing accepted the native
   renderer; the fire and the other areas were not pursued); then performance (the pusher on the game's thread is the cost:
   665 M methods per minute of play).
   **Tooling (2026-12-16).** `tools/frame_compare.py [BagEnd | Region | Region/Area]`: a new game
   (scripted pad, optionally warped) on each renderer (since 2026-12-20, two runs of the native one), shots by swap number, then per frame the mean absolute
   difference, the share of pixels over a threshold (16), PSNR, the box of differences, and A | B | difference x4
   images (`build/compare/<scene>/`). What makes two runs comparable:
   - `FOTR_FIXED_STEP=1` (`runtime/framerate.c`): the game's frame timer (`0xD6950`, wrapped) steps exactly 1/30 s
     (1/60 at 60 FPS), and the start-up `srand(GetTickCount() & 0xFFFF)` (call at `0xD71F6` in `0xD7030`, wrapped
     `srand` `0x77F9C`) gets seed 0. Movies (XMV) still read the real clock.
   - `FOTR_SHOT_AT=900,1200-3000/300` (`runtime/display.c`): after those Swaps the game's thread waits (guest lock
     released) until the frame shown has been unchanged for 150 ms, then the display thread writes `sNNNNNN.bmp`.
   **Observed, Bag End, idle, swaps 450-1350 every 150:** native vs native and xemu vs xemu are bit-identical
   (PSNR ∞ on all 7 frames): with the fixed step a run repeats exactly, so any difference between the renderers is a
   rendering one. Native vs xemu: 0.48-0.60% of pixels differ by more than 16, PSNR 36.8-38.5 dB, mean 0.4-1.0. The
   difference is concentrated on the **hearth fire** (its particles: brighter and larger on native), with faint
   edge differences elsewhere (rasterization/filtering). Next: find why the fire differs (its blend mode, combiners
   or the particle sprites' vertex program), then the other areas (each a run per renderer; heavy on a laptop).

## Next steps for the lifter

Open lifter work (C++ exceptions, `lock` atomics, x87 precision of `exp`/`pow`) is tracked in one place:
[roadmap.md, Open work](roadmap.md#open-work).
