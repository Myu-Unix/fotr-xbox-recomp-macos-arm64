# Default.xbe static analysis

Read-only examination of `unpackedISO/Default.xbe`. The executable was not modified. File offsets below are offsets in that 2,031,616-byte input unless explicitly marked as Xbox virtual addresses (VA).

## Method and confidence scale

I parsed the XBE header and section table, translated VAs through the section records (rather than assuming `VA = base + file offset`), extracted NUL-terminated and printable strings from section payloads, and decoded the retail entry-point and kernel-thunk XOR fields. Confidence is **high** for directly encoded header/section facts, **medium** for semantic interpretation supported by strings and layout, and **low/heuristic** for inferred function boundaries. No runtime execution or full instruction-level disassembly was performed.

The header layout and XOR keys follow the published XBE format description ([XBE File Format 1.1](https://xbdev.net/fileformats/xbe/NonOfficialXBEFileFormat.pdf)); the Xbox kernel thunk table is an array of ordinal imports ([XBE import description](https://xboxdevwiki.net/Xbe)).

## Identity and header

| Conclusion | Evidence | Confidence |
|---|---|---|
| This is an XBE retail executable for *The Fellowship of the Ring*. | File begins `XBEH`; embedded certificate title is UTF-16LE `The Fellowship of the Ring`; `file` identifies it as signed. | High |
| Title ID is `0x56560005`; region field is Rest of World. | Certificate at file `0x180`; title ID at certificate `+0x08`; region bits in certificate. `file` independently reports Rest of World. | High |
| Image base is `0x00010000`; declared image size `0x001F4200`; header size `0x00000A5C`; 13 sections. | Header fields at file offsets `0x104`, `0x10C`, `0x108`, `0x11C`. | High |
| Embedded build path is `c:\tolkien\Build\release-xbox\Default.exe`; embedded name is `Default.exe`. | Header pathname pointer at `0x14C` -> VA `0x1077C`; filename pointer at `0x150` -> VA `0x1079A`; both point into header bytes. | High |
| Header timestamp field is `0x3DB10E39` (Unix interpretation: 2002-10-19 07:48:09 UTC; an earlier version of this report gave 2003-11-24, a conversion error). | DWORD at `0x114`; date conversion is an interpretation of the timestamp value. | High for field; medium for date interpretation |

## Sections

Section records are 56 bytes each, starting at file `0x36C`. The flags include `0x04` for executable, `0x02` for preload, `0x01` for writable, and protection bits `0x10/0x20`. Raw ranges are file offsets; virtual ranges are Xbox VAs.

| # | Name | Flags | VA range (start + virtual size) | Raw file range (start + size) | Interpretation |
|---:|---|---:|---|---|---|
| 0 | `.text` | `0x16` | `0x11000 + 0x12C08C` | `0x1000 + 0x12C08C` | Executable, preloaded, with read-only boundary flags |
| 1 | `D3DX` | `0x07` | `0x13D0A0 + 0x8B00` | `0x12E000 + 0x8AF8` | Executable, writable, preloaded |
| 2 | `XMV` | `0x07` | `0x145BA0 + 0x27C2C` | `0x137000 + 0x27C1C` | Same flags |
| 3 | `DSOUND` | `0x07` | `0x16D7E0 + 0x21784` | `0x15F000 + 0x21534` | Same flags |
| 4 | `D3D` | `0x07` | `0x18EF80 + 0x12DD8` | `0x181000 + 0xF980` | Same flags |
| 5 | `XGRPH` | `0x07` | `0x1A1D60 + 0x1D99C` | `0x191000 + 0x1D990` | Same flags |
| 6 | `XPP` | `0x07` | `0x1BF700 + 0x75F0` | `0x1AF000 + 0x75F0` | Same flags |
| 7 | `.rdata` | `0x06` | `0x1C6D00 + 0x133A4` | `0x1B7000 + 0x13394` | Executable and preloaded, not writable; holds thunk table and string/constants |
| 8 | `.data` | `0x07` | `0x1DA0C0 + 0x1F5E0` | `0x1CB000 + 0x16348` | Executable, writable, preloaded |
| 9 | `DOLBY` | `0x26` | `0x1F96A0 + 0x7180` | `0x1E2000 + 0x716C` | Executable and preloaded with read-only boundary flags |
| 10 | `$$XTINFO` | `0x38` | `0x200820 + 0x1D6` | `0x1EA000 + 0x1D6` | Metadata/inserted section, not marked executable |
| 11 | `$$XTIMAGE` | `0x38` | `0x200A00 + 0x2800` | `0x1EB000 + 0x2800` | Metadata/image section, not marked executable |
| 12 | `$$XSIMAGE` | `0x38` | `0x203200 + 0x1000` | `0x1EE000 + 0x1000` | Metadata/image section, not marked executable |

The table establishes **ten** executable-marked sections: `.text`, D3DX, XMV, DSOUND, D3D, XGRPH, XPP, `.rdata`, `.data`, and DOLBY. `$$XT*`/`$$XSIMAGE` are not marked executable. The section names are descriptive labels only; the flags and contents should be used to classify them. **High confidence** in flags and ranges; **medium** in content role based on names and inspected strings.

## Entry point

The encoded entry field is `0xA8FB060D` at file `0x128`. XOR with the retail key `0xA8FC57AB` yields **entry VA `0x000751A6`**. The decoded value is an absolute VA, not image-relative: the kernel-thunk field decoded the same way gives `0x001C6D00`, exactly the start of `.rdata`, with no base added. Translating `0x751A6` through `.text` (VA `0x11000`, raw `0x1000`) gives file offset **`0x651A6`**. Its bytes decode cleanly as XAPI startup code: `mov ecx, [0x10118]; mov eax, [0x10108]; sub eax, ecx; add eax, 0x10000; ...`, which reads the header's own image-size fields, followed by reads of the TLS directory at `0x1C89D0`. **High confidence**.

_Correction (2026-12-14):_ an earlier version of this report added the image base and gave `0x851A6` / file `0x751A6`. Those bytes (`B6 DE FF FF 8B 7D 0C ...`) are the tail of a `call 0x83060` at `0x851A5`, inside a game function. The first function map was seeded from there.

The standard header provides one primary entry field. The TLS directory pointer at header `0x12C` is VA `0x001C89D0`, mapped to `.rdata` file offset `0x1B8CD0`; its six DWORDs are `(0, 0, 0x001F35E8, 0, 0xC, 0)`. Its callback-array pointer field is zero, so this TLS record declares **no TLS callbacks**. **High confidence** in pointer and structure bytes; **medium-high** in callback conclusion based on the standard TLS layout.

## Imports

The retail-encoded kernel thunk pointer at header file `0x158` is `0x5B712DB6`; XOR with `0x5B6D40B6` gives thunk-table VA `0x001C6D00`, which maps to `.rdata` file offset `0x1B7000`. There are **120** consecutive DWORD imports, followed by a zero terminator at file `0x1B71E0`. Each observed value has its high bit set and decodes as a kernel ordinal (`value & 0x7FFFFFFF`).

Ordinal sequence, in thunk order (hex):

```text
123 115 126 132 0AB 0A6 0B4 0B2 081 001 09F 002 0A1 004 003 062
06B 142 02F 02C 06D 064 02E 091 077 0EC 0E2 0BE 0BB 0DB 097 0A8
008 080 095 071 061 121 0D3 0CA 0B6 0B3 0D2 025 0CF 12D 018 164
131 09C 130 0E9 0DA 0C6 0C8 0C4 028 043 0D7 0CB 005 134 150 14F
151 143 145 162 0BD 010 0E1 0EA 0EB 063 104 0C7 0B8 10D 0D9 12E
0A5 0A4 031 0FA 08F 0F6 103 0E7 0E0 0EE 102 0FF 041 00E 04A 053
057 051 011 167 166 144 117 147 148 168 0A0 0AD 0AF 0B0 08E 08B
017 00F 089 099 05F 138 165 047
```

The ordinal sequence is direct evidence of **120 imports from the kernel thunk table**. This report leaves them as ordinals rather than assigning names: ordinal names are kernel-build-dependent and the XBE does not carry an inline ordinal-to-name map. **High confidence** in thunk pointer/table/count/ordinals; **low confidence** for any name resolution without a matching kernel export table. The embedded library-version table has 10 records: `XAPILIB`, `D3DX8`, `CalcSig`, `XMV`, `DSOUND`, `LIBCMT`, `XBOXKRNL`, `XGRAPHCL`, `DMUSICLT`, and `D3D8LTCG`, all recorded as version `1.0`, build `4928` in this image. This shows declared library dependencies, not independently resolved per-library symbol imports. **High confidence** in the strings and version fields.

### Import names (added 2026-12-14)

All 120 ordinals are named from the kernel export list of XbSymbolDatabase (`include/xref/list_xref.h`, where
each `XREF_KT_FUNC_*`/`XREF_KT_VAR__*` value is its export ordinal). 107 imports are functions and 13 are kernel
variables (marked *var*). **High confidence**: ordinals are fixed by the retail kernel's export table, and the
names agree with how the code uses them. For example, the four exports treated as no-return in the function map
are `031` HalReturnToFirmware, `05F` KeBugCheck and `102` PsTerminateSystemThread; `060` KeBugCheckEx is not
imported.

`001` AvGetSavedDataAddress, `002` AvSendTVEncoderOption, `003` AvSetDisplayMode, `004` AvSetSavedDataAddress, `005` DbgBreakPoint, `008` DbgPrint, `00E` ExAllocatePool, `00F` ExAllocatePoolWithTag, `010` ExEventObjectType (var), `011` ExFreePool, `017` ExQueryPoolBlockSize, `018` ExQueryNonVolatileSetting, `025` FscSetCacheSize, `028` HalDiskCachePartitionCount (var), `02C` HalGetInterruptVector, `02E` HalReadWritePCISpace, `02F` HalRegisterShutdownNotification, `031` HalReturnToFirmware, `041` IoCreateDevice, `043` IoCreateSymbolicLink, `047` IoFileObjectType (var), `04A` IoInvalidDeviceRequest, `051` IoStartNextPacket, `053` IoStartPacket, `057` IofCompleteRequest, `05F` KeBugCheck, `061` KeCancelTimer, `062` KeConnectInterrupt, `063` KeDelayExecutionThread, `064` KeDisconnectInterrupt, `06B` KeInitializeDpc, `06D` KeInitializeInterrupt, `071` KeInitializeTimerEx, `077` KeInsertQueueDpc, `080` KeQuerySystemTime, `081` KeRaiseIrqlToDpcLevel, `089` KeRemoveQueueDpc, `08B` KeRestoreFloatingPointState, `08E` KeSaveFloatingPointState, `08F` KeSetBasePriorityThread, `091` KeSetEvent, `095` KeSetTimer, `097` KeStallExecutionProcessor, `099` KeSynchronizeExecution, `09C` KeTickCount (var), `09F` KeWaitForSingleObject, `0A0` KfRaiseIrql, `0A1` KfLowerIrql, `0A4` LaunchDataPage (var), `0A5` MmAllocateContiguousMemory, `0A6` MmAllocateContiguousMemoryEx, `0A8` MmClaimGpuInstanceMemory, `0AB` MmFreeContiguousMemory, `0AD` MmGetPhysicalAddress, `0AF` MmLockUnlockBufferPages, `0B0` MmLockUnlockPhysicalPage, `0B2` MmPersistContiguousMemory, `0B3` MmQueryAddressProtect, `0B4` MmQueryAllocationSize, `0B6` MmSetAddressProtect, `0B8` NtAllocateVirtualMemory, `0BB` NtClose, `0BD` NtCreateEvent, `0BE` NtCreateFile, `0C4` NtDeviceIoControlFile, `0C6` NtFlushBuffersFile, `0C7` NtFreeVirtualMemory, `0C8` NtFsControlFile, `0CA` NtOpenFile, `0CB` NtOpenSymbolicLinkObject, `0CF` NtQueryDirectoryFile, `0D2` NtQueryFullAttributesFile, `0D3` NtQueryInformationFile, `0D7` NtQuerySymbolicLinkObject, `0D9` NtQueryVirtualMemory, `0DA` NtQueryVolumeInformationFile, `0DB` NtReadFile, `0E0` NtResumeThread, `0E1` NtSetEvent, `0E2` NtSetInformationFile, `0E7` NtSuspendThread, `0E9` NtWaitForSingleObject, `0EA` NtWaitForSingleObjectEx, `0EB` NtWaitForMultipleObjectsEx, `0EC` NtWriteFile, `0EE` NtYieldExecution, `0F6` ObReferenceObjectByHandle, `0FA` ObfDereferenceObject, `0FF` PsCreateSystemThreadEx, `102` PsTerminateSystemThread, `103` PsThreadObjectType (var), `104` RtlAnsiStringToUnicodeString, `10D` RtlCompareMemoryUlong, `115` RtlEnterCriticalSection, `117` RtlEqualString, `121` RtlInitAnsiString, `123` RtlInitializeCriticalSection, `126` RtlLeaveCriticalSection, `12D` RtlNtStatusToDosError, `12E` RtlRaiseException, `130` RtlTimeFieldsToTime, `131` RtlTimeToTimeFields, `132` RtlTryEnterCriticalSection, `134` RtlUnicodeStringToAnsiString, `138` RtlUnwind, `142` XboxHardwareInfo (var), `143` XboxHDKey (var), `144` XboxKrnlVersion (var), `145` XboxSignatureKey (var), `147` XeLoadSection, `148` XeUnloadSection, `14F` XcSHAInit, `150` XcSHAUpdate, `151` XcSHAFinal, `162` XboxAlternateSignatureKeys (var), `164` HalBootSMCVideoMode (var), `165` IdexChannelObject (var), `166` HalIsResetOrShutdownPending, `167` IoMarkIrpMustComplete, `168` HalInitiateShutdown.

*Inferred:* the title links driver-level code. `IoCreateDevice`, `KeConnectInterrupt`, `HalReadWritePCISpace` and
`MmClaimGpuInstanceMemory` come from XAPI/D3D/DSOUND talking to the hardware directly, which the runtime layer will
have to absorb.

## Strings

String extraction was restricted to printable ASCII runs of at least five bytes, so it does not enumerate UTF-16 strings or strings encoded in game resource files. Hundreds of printable runs appear in executable sections, mostly accidental instruction-byte sequences or bundled-library diagnostics; a raw printable scan is not equivalent to a useful string table.

Evidence-backed, semantically meaningful examples:

| File offset | String | Likely role | Confidence |
|---:|---|---|---|
| header pointer -> `0x1077C` | `c:\tolkien\Build\release-xbox\Default.exe` | Build path | High |
| `0x1B87AC` | `\SaveMeta.xbx` | Xbox save/container metadata filename | High for presence; medium for role |
| `0x1B87C0` | `\TitleMeta.xbx` | Title metadata filename | High / medium |
| `0x1B87D4` | `\TitleImage.xbx` | Title image filename | High / medium |
| `0x1B87E8` | `\SaveImage.xbx` | Save image filename | High / medium |
| `0x1B87FC` | `\ContentMeta.xbx` | Content metadata filename | High / medium |
| `0x1B8894` | `\Device\Harddisk0\Partition%d\` | Xbox storage path template | High |
| `0x1B88DC` | `\??\X:` | Xbox mount path | High |
| `0x1B88E4` | `\??\W:` | Xbox mount path | High |
| `0x1B88EC` | `\??\Z:` | Xbox mount path | High |
| `0x1B8AAC` | `\Device\Cdrom0` | Optical drive device path | High |
| `0x1B8B44` | `\Device\Harddisk0\partition1\UDATA` | User-save storage path | High |
| `0x1B8B70` | `\Device\Harddisk0\partition1\TDATA` | Title-data storage path | High |
| `0x1B8CAC` | `$$XSIMAGE` | Matches XBE image section naming | High |
| `0x1B8CB8` | `$$XTIMAGE` | Matches XBE image section naming | High |
| `0x1B8CC4` | `$$XTINFO` | Matches XBE info section naming | High |
| `0x18F580` | `Unable to re-open movie cache file, status=%08x` | Movie cache diagnostic | High |
| `0x18F5B4` | `createfile error - st=%08x` | File I/O diagnostic | High |
| `0x18F5D0` | `GetDiskFreeSpaceEx failed with %08x` | Storage diagnostic | High |
| D3DX region near `0x134BA4` | JPEG decoder error/warning strings (`Invalid SOS parameters`, `Corrupt JPEG data`, etc.) | Bundled JPEG implementation | High |
| `0x1B65C0` | `\Device\MU_0` | Memory-unit device path | High |
| `0x1B65D0` | `951F0EF630DC46d9_CORRUPT_SECTOR` | Corrupt-sector marker or diagnostic token | Low for precise meaning |

The `.rdata` strings strongly evidence Xbox filesystem/save/title metadata handling. JPEG diagnostics in the D3DX section evidence bundled image decoding. Movie-cache and disk-space diagnostics evidence movie/storage-related code paths, but strings alone do not prove they execute in normal gameplay.

## Likely function boundaries

The binary has no retained symbol table or function-name directory identified during this pass. Consequently exact function extents cannot be established from the XBE metadata alone. As a conservative signature scan, I searched executable-marked raw section bytes for common 32-bit x86 prologue patterns (`55 8B EC`, `53 56 57 8B`, `56 8B F1`, and stack-allocation forms). This produces **thousands** of candidates in packed/code-heavy sections and also matches interior instructions or data; it is not a trustworthy function count.

| Section | Candidate prologue hits (deduplicated) | Confidence as exact boundaries |
|---|---:|---|
| `.text` | 4,462 | Low |
| `D3DX` | 130 | Low |
| `XMV` | 80 | Low |
| `DSOUND` | 475 | Low |
| `D3D` | 87 | Low |
| `XGRPH` | 430 | Low |
| `XPP` | 129 | Low |
| `.rdata` | 1 | Very low; likely data false positive |
| `.data` | 0 | — |
| `DOLBY` | 0 | — |

Representative candidates from the scan (Xbox VAs; **low confidence individually**): `.text` `0x11036`, `0x110C0`, `0x11170`, `0x11190`, `0x111D5`, `0x11280`, `0x11340`, `0x11420`; `DSOUND` `0x16D7E0`, `0x16D7E9`, `0x16D839`, `0x16D842`, `0x16D862`, `0x16D86B`. Their close spacing and duplicate-looking starts illustrate why the byte-pattern hits cannot be treated as a function list without instruction decoding.

The header-declared entry at VA `0x751A6` / file `0x651A6` is a **confirmed function entry boundary** by definition of the XBE entry-point field (see the correction under *Entry point*). Further boundaries are now established by instruction decoding in `analyze_xbe.py` (see `function-map/report.md`, which it generates) rather than by the signature scan above. **High confidence** for the declared entry start; **high confidence** that the signature scan is heuristic and noisy.

## Library identification (2026-12-14)

Method: `tools/match_xdk.py` parses the OOVPA signatures of XbSymbolDatabase (Cxbx-Reloaded project,
commit `20eced5`) and reimplements its scanner (byte pairs at offsets from a function start, cross-references
resolved in passes). Libraries and their sections follow its `SymbolDBList`. The library version table
(header `0x160`/`0x164`) records build **4928** for all ten libraries: `XAPILIB`, `D3DX8`, `CalcSig`, `XMV`,
`DSOUND`, `LIBCMT`, `XBOXKRNL`, `XGRAPHCL`, `DMUSICLT`, `D3D8LTCG`. Results: `function-map/library-symbols.json`.

| Observation | Evidence | Confidence |
|---|---|---|
| 324 symbols resolve (303 functions, 21 variables). 9 symbols stay ambiguous (generic render-state setters matching 2-24 places) and are not used. | 1,424 signature revisions ≤ 4928 tried; 6 resolution passes; 0 xref conflicts when every resolved function is re-checked against the final values. | High for each match |
| The function map and the signatures agree on every start: all 303 matched functions are entries. `mainCRTStartup` resolves at the XBE entry point `0x751A6`. | Cross-check against `functions.json`. | High |
| Named per section: DSOUND 192 of 654 entries, D3D 66 of 210, XAPI 31 in `.text` + 9 in XPP, XGRPH 5 of 603. D3DX, XMV and LIBCMT have no signatures in the database. | `report.md` *Library identification*. | High |
| D3D is mostly self-contained. 68 functions in the D3D section reserve push-buffer space (`D3D_MakeRequestedSpace`, `D3DDevice_MakeSpace`); only 3 game-code functions do (`0x26030`, `0xCE110`, `0xF6A20`), and they write NV2A commands inline (e.g. `mov [eax], 0x41EA4`: 1 dword to method `0x1EA4`). About 25 more `.text` functions call `D3D_BlockOnTime`/`D3D_BlockOnResource`, consistent with inlined resource locks. | Call graph; disassembly at `0xCE156`. | High for the counts; medium that this is all the inlining (inlined code that never takes the slow path would not show) |
| Game code calls 89 distinct library functions directly, all now named: D3D 38, DSOUND 29, XMV 9, XGRPH 8, XPP 6, D3DX 1. 61 by signature, 28 by hand. | Direct `call` edges from `.text`; `report.md` *Game-facing*. | High for direct calls; calls through COM-style vtables (DSOUND interfaces) are not counted |

Matcher changes on 2026-12-14, each found by checking a near-miss by hand:

- *Manual-scan variables.* XbSymbolDatabase sets some xrefs in hand-written scans (`manual_*.h`): the device
  pointer `D3D_g_pDevice`, the render-state slots `D3DRS_*`, member offsets. 24 byte-matched D3D revisions
  waited on `D3D_g_pDevice` alone. These xrefs are now *derived*: the first match whose other bytes all check
  sets them (a `call`/`jmp` slot gives its PC-relative target). Two derived variables may not share an
  address. Result: `D3D_g_pDevice` = `0x19EE1C`, render-state slots `0x19F048`-`0x19F094`.
- *Newest revision first.* Previously the first revision to resolve won, so an older one could match a few bytes
  into the function (`DirectSoundDoWork` at `0x170D62`, `mainXapiStartup` at `0x75137`). Revisions are now tried
  newest first (LTCG table first), and an older revision waits while a newer one is blocked on an xref.
- *One name per address.* 4 render-state setters claimed `0x193ED0`. The first to resolve keeps it (here
  `D3DDevice_SetRenderState_MultiSampleAntiAlias@1060`, consistent with its derived slot `0x19F088` sitting
  between `D3DRS_LogicOp` and `D3DRS_MultiSampleMode`); the others are logged as collisions.
- *D3D only in the D3D section.* A short `D3DDevice_SetRenderState@3911` signature matched a 3-instruction
  game-code wrapper at `0xC39D0` whose callee (`0xC36D0`) is plainly game code (C++ EH frame, object fields).
  Every other D3D match is in the D3D section.

### Library entry points identified by hand (2026-12-14)

The 28 library functions game code calls that no signature names are identified in `symbols/manual.json`, each
with its evidence, register arguments and a confidence. Names are the XDK's own where the behavior and arguments
fit one (16), descriptive otherwise (12). The file also names XAPI's `LocalAlloc` (`0x74B1B`) and `LocalFree` (`0x74B38`) in `.text`,
which D3D uses for resource headers (30 entries in all).

| Observation | Evidence | Confidence |
|---|---|---|
| D3D (12): `D3DResource_Release`, `D3D_DestroyResource`, `D3DResource_IsBusy`, `D3DDevice_SetStreamSource`, `D3DDevice_SetRenderState_Simple`, `D3DDevice_Clear`, `D3DDevice_SetShaderConstantMode`, plus internals: a surface-for-parent constructor, a surface level layout helper (the core of `Lock2DSurface`), the `Format`/`Size` encoder, device teardown and a 16-byte compare. | Resource `Common` bits (refcount `0xFFFF`, type `0x70000`, internal refs `0x780000`), NV2A methods written, callers among named functions. Three of them also match an existing signature byte for byte but were blocked by xrefs (`SetStreamSource`, `SetRenderState_Simple`) or partially (`D3DResource_Release` 13/15). | High for 6, medium for 6 |
| XMV (9): the game's movie player `0x1238B0` calls create-from-file, get video descriptor, enable audio stream, then close; its frame loop `0x974B0` calls get-next-frame and an elapsed-time query. The elapsed-time query, two accessors on an audio-stream slot and a playback reset are named descriptively. | Argument counts at the call sites, overlapped file I/O, `DirectSoundCreateStream`, QPC pacing. | Medium; low for the two accessors and the reset |
| XGRPH (3): `XGBytesPerPixelFromFormat`, `XGAssembleShader` (LTCG form: Flags in `edx`, a hidden first argument, then the 10 documented parameters in order, include handler `0xBF650` in game code), and XGRAPHICS' own `Format`/`Size` encoder. | Jump table over `D3DFORMAT`; argument layout at `0xC3EB2`; game call at `0x93C37` with DXT1 128×128. | High, medium, medium |
| D3DX (1) `D3DXLoadSurfaceFromSurface`; DSOUND (2) `XWaveFileCreateMediaObject` and a QueryInterface body; XPP (1) a jump stub to `XInitDevices`. | 8 / 3 / 3 arguments, callees. | Medium, except the stub (high) |

*Inferred:* replacing the libraries function by function (the Cxbx-Reloaded HLE approach) looks viable: the
game-facing surface is 89 functions. But several "internal" D3D and XG functions are called from game code because LTCG inlined the public
wrappers (`D3DTexture_GetSurfaceLevel`, `LockRect`, `XGSetTextureHeader`) into the game. An HLE layer therefore has
to replace these internals too, with their register conventions, not only the public API. The game also assembles
vertex shaders at run time (`XGAssembleShader`), so the replacement needs a shader assembler or a translator for
its output.

### C runtime (LIBCMT) identified by hand (2026-12-14)

XbSymbolDatabase has no LIBCMT signatures, so the C runtime was identified from disassembly. The starting points were
the known anchors (`mainCRTStartup`, `_cinit`, `_rtinit`, `__SEH_prolog`), then the CRT's own data: error-name
strings of the math library (`"asin"` at `0x1DC210` ...), op-code tables, the initializer tables, and the per-thread
data layout. 433 entries are named in `symbols/manual.json` (342 with the VC7 CRT's own name, 91 descriptive: mostly
SEH `$finally`/`$filter` blocks and x87 helper fragments). Confidence: 310 high, 117 medium, 6 low.

| Observation | Evidence | Confidence |
|---|---|---|
| `.text` layout: game code `0x11000`-`0x6F706`, XAPI `0x6F707`-`0x764A8`, **LIBCMT `0x764B1`-`0x81E4F`**, XAPI again `0x81E50`-`0x8203B` (kernel jump stubs, `NtAllocateVirtualMemory` wrappers), then game code from `0x8203C`. | Named functions on both sides; kernel-import use; call directions. The one non-CRT entry in the block, `0x764A9`, is a `sub ecx, 8; jmp 0x174D6F` adjustor thunk into DSOUND. | High for the CRT block, medium for the exact outer boundaries |
| The CRT block is fully named: 433 of its 434 map entries, plus 11 entries the map did not have (below). | `symbols/manual.json`; `report.md` *Library identification*. | Per entry, as recorded |
| Game code calls **93 CRT functions** directly (about 1,560 caller/callee pairs), plus `__CxxFrameHandler` through 431 EH stubs. Most used: `free` 561 callers, `malloc` 286, `_ftol2` 76, `sprintf` 58, `_stricmp` 51, `_msize`/`_expand` 44, `__ehvec_dtor` 43, `atexit` 25. The other library sections call 24 CRT functions (`_EH_prolog`, `_ftol2`, `sprintf`, `sscanf`, 64-bit helpers ...). | Call edges in `functions.json`. | High for direct calls |
| **Correction:** `0x76A70` (called `memcpy` in earlier notes) is **`memmove`**. Its byte-identical twin `0x79A70` is `memcpy`. | Both are VC's overlap-safe `memcpy.asm` body. The CRT routines that must handle overlap call `0x76A70`: `_shift` `0x7F8A7`, `_fptostr` `0x7B223`, `BuildCatchObject` `0x7F22F`. | Medium (the code cannot tell them apart; the callers can) |
| The heap is XAPI's process heap: `malloc` → `_nh_malloc` → `_heap_alloc` → `HeapAlloc` (`0x739B8`, heap handle from `0x74B15`); `_expand` uses `HeapReAlloc(HEAP_REALLOC_IN_PLACE_ONLY)`, `_msize` `HeapSize`. `__active_heap` (`0x1F9500`) selects 16-byte rounding. | Disassembly of `0x77332`, `0x773EF`, `0x7746A`, `0x7D1C7`. | High |
| Xbox-specific CRT behavior: `terminate` and `doexit` end in `KeBugCheck` instead of `ExitProcess`; `_getptd` finds per-thread data through the kernel thread (`fs:[0x28]`) and `_tls_index`, with a static block `0x1F9504` before TLS exists, and bugchecks at raised IRQL; thread cleanup is an XAPI thread-notification routine (`0x8026C`, registered by `_mtinit`); file I/O goes through XAPI handles (ioinfo table `0x1F9400`). | `0x7DFE2`, `0x78B0B`, `0x7B2A2`, `0x7B439`, `0x7EA3B`. | High |
| Initializer tables: `_rtinit` runs `0x1DA0C0`-`0x1DA0CC` (`_mtinit`, `_ioinit`); `_cinit` calls `_FPinit` (`0x1DC568` = `_fpmath`), then `__xi` `0x1DA5E4`-`0x1DA5F8` (`__onexitinit`, `__initstdio`, `__initmbctable`, `__CxxSetUnhandledExceptionFilter`), then **`__xc` `0x1DA0D0`-`0x1DA5E0`: 323 C++ static constructors** of the game and libraries (`0x136CF0`-`0x1C08BE`). `doexit` runs the `atexit` table, `__xp` (`_endstdio`) and `__xt` (`__CxxRestoreUnhandledExceptionFilter`). | Disassembly of `_cinit` `0x76234`, `_rtinit` `0x7628C`, `doexit` `0x78B0B`; table contents. | High |
| Math is the classic x87 library: each function exists as a stack-argument entry (`sin`) and an intrinsic `_CIsin` (operand in `st(0)`), sharing a body that reports errors through `_87except`/`_matherr` (default stub returns 0). The game calls both forms. Float-to-int conversion is `_ftol2` (`fistp` with truncation fix-up). | Error-name strings and op codes (`acos` 13, `asin` 14, `atan2` 16, `exp` 20, `fmod` 22), dispatchers `0x7CB80`-`0x7CD91`. | High |
| Several CRT helpers take **register arguments** (hand-written assembly or internal statics): `_output`'s `write_char` (`al`, `ecx`, `esi`), `xtoa` (`ecx`, `eax`), `_fload_withFB` (`edx`), `AdjustPointer` (`eax`, `ecx`), `BuildCatchObject` (`ecx`, `edx`), `__CxxFrameHandler` (`eax` = FuncInfo), the x87 dispatchers (`edx` = op table) and others: 28 are listed with `regs`. | Disassembly. | High |

Discovery fixes. `analyze_xbe.py` now seeds every `symbols/manual.json` address as an entry (source `manual`). This adds
11 real entries the map lacked, because they are reached only through `jmp`, pushed handler addresses or fall-through:
`__CxxFrameHandler` `0x79494` (431 game EH stubs `mov eax, FuncInfo; jmp` to it; before, each stub was decoded as if it
contained the handler, so `__InternalCxxFrameHandler` showed 433 callers), `_except_handler3` `0x7FBC4` (pushed by
`__SEH_prolog`), `0x79F00` (named `strcpy` here at first; it is `strcat`, and `0x79EF0` is `strcpy`: corrected 2026-12-14 by the lifter tests), `exit` `0x78BB5` (7 call sites the decoder never reaches; the two checked follow
no-return calls), `_wtol` `0x7864A`, `__ascii_stricmp`/`__ascii_strnicmp`, three x87 dispatchers, and
`__CxxRestoreUnhandledExceptionFilter`. The former gap entry `0x7FBBC` was data (the `"VC20XC00"` signature in front
of `_except_handler3`) and is gone. Map totals: 10,361 → 10,371 entries; direct call edges 17,387 → 16,956, tail
edges 1,258 → 1,696.

The x87 lifter tests (2026-12-14) found two more things about the CRT math, both observed:

- **Its dispatch tables hold code pointers the map lacked.** `fmod`, `atan2` and `exp` pass a table in `edx` to
  `_ctrandisp1/2` or `_cintrindisp1/2`: a name string, a type byte at +0xE, then 4 (one operand) or 16 (two operands)
  code pointers at +0x10. `_trandisp1/2` index them by the operand classes from `fxam` and `jmp [ebx]`. Five targets
  were not entries (`0x7DC2D`, `0x7CF0D`, `0x7CF12`, `0x7DD5D`, `0x7CF3F`), now seeded as `crt-disp`: 10,376 entries.
- **It passes flags across calls.** `_fload_withFB`/`_fload_withFB_ci` return ZF (set for NaN/infinity operands), and
  the nine one-operand `_xxx_body` routines start by testing it. No other function in the program does this (lifter
  analysis, [recompilation.md](recompilation.md#design-observed-in-toolsliftpy-and-runtimex86h)).

*Inferred, for the port:* the CRT is ordinary code apart from its heap, file and TLS calls into XAPI, so it can be
recompiled with the game, or its 93 game-facing entries can be replaced by host libc. Three areas need care either way:
(1) the allocator: the game relies on `_msize` and `_expand` (in-place resize) next to `malloc`/`free`; (2) exception
handling: `_except_handler3`, `__CxxFrameHandler` and their helpers walk the `fs:[0]` chain and jump into funclets and
continuation addresses, so the recompiler has to model SEH frames or the runtime has to reimplement these routines;
(3) x87 semantics: the CRT sets 53-bit precision (`_setdefaultprecision`), and `_ftol2` truncates, both relevant to
matching the original's floating-point results. `operator new` (`0x2CDD0`) and `operator delete` (`0x114FB0`) lie
outside the CRT block, so they are probably the game's own (not verified).

## Summary of confidence

- **High:** XBE identity, embedded title/title ID, base/image/header values, section table and flags, encoded entry/thunk values, kernel thunk table contents/count, embedded library names/version fields, listed literal strings and offsets.
- **Medium:** section roles and string-based subsystem interpretations.
- **Low / unresolved:** exact function extents and additional function boundaries, plus ordinal-to-name mapping without a matching kernel build export map. The declared entry maps into `.text` after adding the image base; TLS callback array pointer is null.

## Reproduction notes

The input SHA-256 is `5615476b0ab924fdf8845edbfe81d4fbcf7b8aea6c131df51a67315841e5a8d9`. Header section offsets are file offsets in the XBE; for any section VA, map using `section.raw_address + (VA - section.virtual_address)` and ensure it falls within that section's virtual/raw extent. Do not use `VA - image_base` as a universal file-offset conversion because section alignment introduces gaps.
