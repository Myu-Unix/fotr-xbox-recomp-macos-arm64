# Asset formats

What is known about each file type on the disc. The per-folder inventory is in [file-index.md](file-index.md).

## `.xpr`: texture packs (XPR0), now decoded

```sh
python3 tools/xpr_extract.py unpackedISO --root unpackedISO -o extracted/textures
python3 tools/xpr_extract.py --list unpackedISO/Scenes/Shire/Bag_End/Media/Textures.xpr
```

There are two header variants:

- **Scene `Textures.xpr`** (65 files): `XPR0`, `u32 entry_table_size`, `u32 header_size`, then
  `entry_table_size/20` D3D resource headers (`Common, Data, Lock, Format, Size`), then a name
  table (`u32 count`, `count × (u16 len, ascii)`). Names are sorted alphabetically **and in entry
  order**, but a skybox name (`sky\*`, except `sky\cloudplanes\*`) owns **6 consecutive entries**
  (one per face). That is why most packs have exactly 5 more entries than names. I checked this
  visually on Bag_End, and by count on all 65 packs. Pixel formats are only DXT1 (`0x0C`) and DXT2/3 (`0x0E`).
- **Standard XDK XPR0** (menus, load screens, `Scenes/Media/Utility.xpr`, `xboxdings.xpr`):
  `XPR0`, `u32 total_size`, `u32 header_size`, resource headers until `0xADADADAD` padding. No names.
  These use linear `A8R8G8B8`/`X8R8G8B8` (dimensions taken from the `Size` field) and DXT cube maps
  (`Utility.xpr` #0 is a normalization cube map).

Texture data offset = `header_size + Data`. The extractor writes mip level 0 only. Cube maps are
written as 6 faces stacked vertically. Faces are assumed 128-byte aligned. For the tiny 4×4
`no-env-map` dummy that doesn't fit, faces are read packed (unverified, but harmless).

## `.xpb`: scene resource bundle (partly decoded)

`Resources.xpb` is a sequence of XPR0-tagged chunks that are not D3D texture packs. The first one,
at `0x0`, holds length-prefixed particle-system names (`bag_end_cauldron`, `Bag_end_fireplace`, ...).
That matches the `XPARhandleParticlesTouching` / `Invalid particle file.` strings used by the
`.xpb` parser `sub_000D5AC0`. Later chunks hold float data (meshes/transforms?) and material
names (`lambert9`, `Amphora_breakable_4`).

### `.xpb` object stream (observed 2026-12-15, while making the Bilbo mod)

- Header: `XPR0`, `u32 object count`, `u32 header size` (0x800), `u32 n`, then `n` particle names (`u16 len`,
  characters), padded with `0xAD` to the header size.
- Then `count` objects back to back, sorted by name (case-insensitive). Each starts at a 4-byte aligned file offset
  (the reader aligns before each one, `0xD5BF4`; `0xAD` bytes pad the gap) with `u32 0x1D` (checked: `0x12D486`
  throws otherwise), `u32 kind` (1 prop, 3 animated prop, 4 character, 5 area), `u32 1`, `u16 len`, name. Objects
  carry no size or offsets, so one can be cut out and moved to another bundle.
- Inside, vertex data comes as `XPR0` chunks: `u32 total`, `u32 header size` (0x18), ...; the data part is
  allocated from one of four bump pools of `[0x1F72C8]` (`0xD3780`, `{base, current, end}` at `+0x88 + 12*i`). The
  party bundle's pool (`+0x94`) is 640 KB and also holds `Party_*.xpr`'s textures; overflowing it throws.
- Characters (kind 4) hold their materials, footstep sounds, an **animation table**, meshes, and a skeleton whose
  bones each carry keyframes for every frame of all animations. Table: `u32 count`, then per entry `u32 1`, `str name`,
  `str looping sound`, `u32 first frame`, `u32 last frame`, `u32 flags` (`& 3`: 2 plays once, 1 and 3 loop; higher
  bits seen: 8, 16), `f32 frames per second`, `u32 event count`, events `{u32 frame from the start, str, u32, u32}`
  (sounds, `Start`/`Stop` hit windows); `str` = `u16 len` + characters. `Frodo_0901` has 112 animations,
  `Bilbo_idle` (Rivendell) 10. Bilbo's skeleton has other bones than Frodo's, so their animations do not mix.
- The player's object is looked up by name: a bundle object renamed `Frodo_0901` becomes the player (tested with
  Bilbo's; without an animation named `walkf` the player does not move).

## `lua.bin`: scene scripts, Lua 4.1 (work4) bytecode, now decoded (2026-12-15)

Tool: `tools/lua_dis.py LUA_BIN [--list] [SCRIPT]` lists or disassembles the scripts.

Observed (all 62 scene `lua.bin`, 857 scripts, every one parsed exactly to its end):
- **Container:** `u32 n`, then `n` × `{u32 size; char name[260]}` (the name is a NUL-ended path such as
  `Moria\Balins_Tomb\Scripts\Book_of_mazarbul.lua`; the bytes after the NUL are stale buffer data). After that come
  the `n` chunks back to back, in directory order. The `22 00 00 00 51 01 00 00` noted earlier is Bag End's: `n` = 34 and the
  first script's size (337, `BagEndChest.lua`).
- **Chunks** start `\x1bLuaA`: precompiled Lua 4.1 (work4), the version string of the interpreter in
  `Default.xbe` (`$Lua: Lua 4.1 (work4) ...`). Header 0x16 bytes: version `0x41`, little-endian, int/size_t/Instruction
  4/4/4, SIZE_OP/A/B/C 6/8/8/10, Number 8 bytes (double), test number 314159265.358979.
- **Function:** source string (`=(none)` or empty), u32 `linedefined`, `nupvalues`, `numparams`, `is_vararg`,
  `maxstacksize`; u32 line-info and local-variable counts (always 0: debug info stripped); constants (`u32 n`, each a
  tag byte, 2 = string with u32 length, 1 = double); nested functions; code (`u32 n`, u32 instructions).
- **Instruction:** op bits 0-5, C bits 6-15, B bits 16-23, A bits 24-31; Bx bits 6-23, sBx = Bx - 0x1FFFF. An RK
  operand ≥ 250 (Lua 4's MAXSTACK) is constant `K[x-250]`.
- Opcodes used on the disc: 0, 1, 2, 5, 7, 12-15, 17, 20-22, 24-30, 36. No CONCAT is used anywhere, so every
  variable path in the scripts is a literal.
- The main chunk only defines the global handler functions (CLOSURE + SETGLOBAL). The engine calls them by name:
  `handleActivate`, `handleUseItem`, `handleStartArea`, `handleInventoryModified`, ...; timers call them by name
  too (`CreateTimer(self, "name", seconds)`).

Inferred from use, not from the Lua source (which is not in the repo): MOVE 0, LOADK 1, GETGLOBAL 5, SETGLOBAL 7,
ADD 12, UNM 17, JMP 20, CALL 29 (B = arguments + 1, C = results + 1), RETURN 30, CLOSURE 36. The conditional
tests are followed by a JMP over the body:
- 22: the body runs when `R(A) == RK(C)`. This is certain from item-name tests such as
  `handleUseItem(..., "Athelas_Leaf", ...)`.
- 24: the body runs when `R(A) ~= RK(C)`. Counting `IsInInventory` results only makes sense this way.
- 27: the body runs when the value is unset. This fits every "do once" flag:
  `if not GetVar(".../Finished") then SetVar(..., 1) ...`.
- 28: the body runs when the value is set.
- 21: polarity unknown.

### The Book of Mazarbul pages (Balin's Tomb)

Observed (bytecode of `Moria\Balins_Tomb\Scripts\Book_of_mazarbul.lua`, `handleActivate`):
- The three pages are hidden pickups given by each level's `Gandalf.lua`: `Mazarbul_page1` in `Arch_room`,
  `Mazarbul_page2` in `3_passages`, `Mazarbul_page3` in `21st_Hall` (HUD `Narrator014e`: "You have picked up a Page
  from an Ancient Dwarf-tome."). `Inventory.bin` lists them as `itemquest29`/`itemquest30` ("Book of Mazarbul Page").
- When the book is activated, the script tests `/Balins_Tomb/BookRead` and `/Balins_Tomb/Combat/Started` (each
  followed by a jump to the end) and then sets `BookRead`. It moves the party, opens the cinematic, and counts and
  removes each page held (`IsInInventory`/`RemoveFromInventory`) into `/Balins_Tomb/Book/Num_pages`.
- Gandalf reads `Gandalf013`, then a chain of timers: `Gandalf014` if pages ≠ 0, `Gandalf015` if ≠ 1, `Gandalf016` if
  ≠ 2, and `Gandalf017` in every case. That last step opens both orc doors, then the Cave Troll appears and
  `SetEnvironment("BossBattle")` starts. Only the number of pages counts, not which pages.
- Lines (`Dialogs_English.bin`, voice cues `TombBook001`..`005`): 013 introduces the book; 014 the Mithril and early
  fortune; 015 Balin's death and the Dwarves trapped; 016 the last entry, the Dwarves cut off; 017 closes the reading.

Inferred: the pages' only reward is those three extra lines. All three are needed for line 016. Reading the book is what starts the boss fight, and it can be read only once, before the fight (the
polarity of op 27 is inferred).

## `dialog/*.bin`: subtitle and HUD text tables, now decoded (2026-12-15)

Tool: `tools/dialog_text.py FILE [SUBSTRING]` prints id, voice cue and text.

Observed (`Dialogs_<Lang>.bin` and `Hud_<Lang>.bin`, all 10 parsed exactly to their end):
- `u32 1`; `u32 n_ids`, then `n_ids` × `{u16 len; ascii id; u32 index}`. The ids, such as `Gandalf013` → 717, are
  not in index order. `Dialogs_English` has 1498 ids for 1498 records; the other languages have one id fewer.
- `u32 n_records`, then for each record:
  - `u16 len; utf16le text`;
  - `u16 len; ascii cue` (the voice clip, e.g. `TombBook001`; `FizzyText_SFX` for text without a voice);
  - `u32 colour` (ARGB; `0xFFDCDCDC` in 87% of records);
  - `u32 unknown` (0, sometimes 1 or 2);
  - `u32 has_spans`, and if it is set: `u32 n` and `n` × `{u16, u16, u32 colour}`. These are probably coloured
    runs (inferred).
- Scripts refer to lines by id: `PlayDialogWait(actor, "Gandalf013")`, `PlayFadeTextID("Narrator014e", 0.5, 2)`.

## `.xpa`, other `.bin`, `.xmv`, `Control/default.map`: not examined yet

See [file-index.md](file-index.md) for counts and sizes.

### Unused combat test arenas (2026-12-15)

Observed:
- `Scenes/Rivendell/CombatRange`, `CombatRange1`, `CombatRange2`: complete areas (`lua.bin`, `Resources.xpb`,
  `Sound.xpa`, `Textures.xpr`, the last three the same size in all three), listed in `Scene.bin`. Their scripts:
  `Frodo.lua` (CombatRange), `Gandalf.lua` (CombatRange2), and `ExitArea`/`ExitPause`/`ExitSwitch`, which go back to
  `Bilbos_Room`. Inside a `lua.bin`, chunks start `\x1bLuaA` (not a released Lua version byte). The three arena
  scripts hold fragments of other scripts' constants in their chunks (stale buffer bytes?).
- The way in: a door script of `Rivendell/Bilbos_room` reads `/Bilbos_room/GloinSurprise/Found`, plays `SecretFound`,
  asks a narrator question (`PlayDialogQuestion NarratorChoice`) and goes on `ANSWER 1: FRODO` / `2: ARAGORN` /
  `3: GANDALF` to `CombatRange` / `CombatRange1` / `CombatRange2`.
- `/Global/CombatTest/Enabled` appears only in the `lua.bin` of Bilbo's room and of the House of Elrond (in Glóin's
  function, beside `/Global/Lembas/GivenToGloin`, `sharpen_axe`, `GloinSurprise`); never in `Default.xbe`.
- `Scene.bin` also names developer areas with no data on the disc: `SpellTest`, `CombatTest_A`, `Archery_Range`,
  `Playground_universal`.

Observed in the bytecode (2026-12-15, `tools/lua_dis.py`):
- `Rivendell\House_of_elrond\Scripts\Frodo.lua` `handleUseItem` sets `/Global/CombatTest/Enabled` = 1 when Frodo
  uses `Athelas_Leaf` on `GloinIGC`, with `/Global/Lembas/GivenToGloin` == 2 and
  `/HouseOfElrond/Gloin/Dialog/Spoken` unset. It also plays `sharpen_axe` and shows `GloinSurprise` ("Then I must
  help you.").
- `Bilbos_room.lua` `handleStartArea` shows `Fire`, `FakeDoorFire` and `fire_interest` when the variable is set.
  `FakeDoorFire.lua` asks the question and calls `TransCombatTest`/`1`/`2` (in `Frodo.lua`), which
  `TransitionToArea` to `CombatRange`/`1`/`2`.
- `/Global/Lembas/GivenToGloin` is set only by `House_of_Elrond.lua` `handleStartArea`, to 0. No script on the disc
  writes another value, and no script uses CONCAT to build the path.

Inferred: the arenas cannot be reached in retail unless the engine writes `GivenToGloin` itself. Its name is not in
`Default.xbe`, but the engine does build paths (`/Global`, `%s/%s`), so this is not ruled out. The port can warp there (settings menu, [runtime.md](runtime.md)).

Script functions are bound through a table of 20-byte records at `0x1ED7A4`..: name, `0x1F03C8`, a byte address,
the C function, an extra value. For example `SetVar` `0x9F550`, `GetVar` `0xA0570`, `TransitionToArea` `0x112F30`,
`PlayDialogQuestion` `0x9BCC0`. They take the `lua_State` in `ecx` and return the number of results in `eax`.
