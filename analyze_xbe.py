#!/usr/bin/env python3
"""Code discovery for unpackedISO/Default.xbe -> function-map/.

Finds function entries by iterating to a fixed point over several seed sources, each
recorded as provenance on the function:

  entry        the XBE header entry point
  call         target of a direct `call rel32`
  tail         target of an unconditional `jmp` that leaves the current function
  code-ptr     an immediate operand that points at a plausible function start
               (`push offset fn`, `mov [x], offset fn`, ...)
  table        an entry of a pointer table in .rdata/.data that decoded code references
               (vtables, callback arrays); the table address is kept on the function
  data-scan    a run of >=2 plausible code pointers in .rdata/.data that no decoded
               instruction references (lower confidence)
  seh-filter,  filter and __finally blocks from the scope tables of __SEH_prolog users
  seh-finally  (__except blocks are decoded inside their parent instead)
  eh-unwind,   C++ EH unwind funclets and catch blocks from FuncInfo records
  eh-catch     (magic 0x19930520)
  gap          the first plausible instruction after padding in an uncovered run
  xdk-sig      an XDK library function matched by tools/match_xdk.py
  manual       a library function named by hand in symbols/manual.json
  crt-disp     a code pointer in a C runtime x87 dispatch table: `mov edx, table` then `jmp` to
               _ctrandisp1/2 or _cintrindisp1/2 (named by hand), which jump through the table's
               4 (one operand) or 16 (two operands) pointers at +0x10, indexed by operand class

Switch jump tables (`jmp [reg*4 + table]`) are bounded by the guarding `cmp`/`and` and
their targets decoded as part of the function. No-return functions are found by
iterating discovery until the set is stable; decoding stops after calls to them. The
run ends with a byte-coverage measurement of every code section, with uncovered runs
classed as strings / pointers / not code / unclassified.

Needs `capstone` (see docs/setup.md).
"""
import hashlib, json, re, struct
from collections import defaultdict, Counter
from pathlib import Path
from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_RET
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

ROOT = Path(__file__).resolve().parent
XBE = ROOT / "unpackedISO/Default.xbe"
OUT = ROOT / "function-map"
data = XBE.read_bytes()
SHA256 = hashlib.sha256(data).hexdigest()
u32 = lambda off: struct.unpack_from('<I', data, off)[0]

# ---------------------------------------------------------------- XBE layout
# Section records are 56 bytes: flags, VA, vsize, raw offset, raw size, name VA.
image_base = u32(0x104)
nsections = u32(0x11c)
section_table = u32(0x120) - image_base
sections = []
for i in range(nsections):
    flags, va, vsize, raw, rawsize, name_va = struct.unpack_from('<6I', data, section_table + i*56)
    nameoff = name_va - image_base
    name = data[nameoff:data.find(b'\0', nameoff)].decode('ascii', 'replace')
    sections.append(dict(name=name, flags=flags, va=va, vsize=vsize, raw=raw, rawsize=rawsize,
                         executable=bool(flags & 4)))

# Every section but $$XT*/$$XS* is flagged executable, including .rdata/.data. Code
# sections are the ones that hold x86: .text and the XDK library sections. DOLBY starts
# with a small header and CC padding and is not treated as x86 (inferred, unverified).
CODE_NAMES = ('.text', 'D3DX', 'XMV', 'DSOUND', 'D3D', 'XGRPH', 'XPP')
DATA_NAMES = ('.rdata', '.data')
code_secs = [s for s in sections if s['name'] in CODE_NAMES]
data_secs = [s for s in sections if s['name'] in DATA_NAMES]

def mapped_len(s): return min(s['vsize'], s['rawsize'])
def section_for_va(va, pool=sections):
    for s in pool:
        if s['va'] <= va < s['va'] + mapped_len(s):
            return s
    return None
def code_section(va): return section_for_va(va, code_secs)
def data_section(va): return section_for_va(va, data_secs)
def va_to_off(va):
    s = section_for_va(va)
    return s['raw'] + va - s['va'] if s else None
def read_u32_va(va):
    off = va_to_off(va)
    return u32(off) if off is not None and off + 4 <= len(data) else None

# Retail XOR keys. Both decoded fields are absolute VAs (the thunk pointer decodes to
# 0x1C6D00, the start of .rdata, so no image base is added). The entry therefore is
# 0x751A6; an earlier version added the base and seeded from 0x851A6, mid-instruction.
entry = u32(0x128) ^ 0xA8FC57AB
thunk_va = u32(0x158) ^ 0x5B6D40B6
imports = {}
for i in range(512):
    value = read_u32_va(thunk_va + 4*i)
    if not value: break
    imports[thunk_va + 4*i] = {'ordinal': value & 0x7fffffff,
                               'label': f'XBOXKRNL_ordinal_{value & 0x7fffffff:03X}'}

# XDK library symbols and kernel export names from tools/match_xdk.py, when present.
# Functions seed discovery as `xdk-sig`; matches a few bytes into a known entry
# ('shifted', an older signature revision) are not used.
LIBSYMS = OUT / 'library-symbols.json'
lib_names = {}
if LIBSYMS.exists():
    _ls = json.loads(LIBSYMS.read_text())
    for k in _ls['kernel_imports']:
        if k['name'] and k['thunk_va'] in imports: imports[k['thunk_va']]['label'] = k['name']
    lib_names = {x['va']: x['symbol'] for x in _ls['symbols']
                 if x['kind'] not in ('derived variable', 'VAR') and x.get('map') != 'shifted'}

# Library functions named by hand (symbols/manual.json): entry points the signatures miss.
# They seed discovery as `manual` (some are reached only by jumps or pushed handler
# addresses, e.g. __CxxFrameHandler, _except_handler3). Signature names win.
MANUAL = ROOT / 'symbols/manual.json'
manual_names = {}
if MANUAL.exists():
    manual_names = {int(x['va'], 16): x['symbol'] for x in json.loads(MANUAL.read_text())['symbols']}

# ---------------------------------------------------------------- strings
needles = [b'Resources', b'.xpb', b'.xpr', b'Bag_End', b'Utility.xpr', b'xboxdings\\xboxdings.xpr']
strings = []
for s in sections:
    raw = data[s['raw']:s['raw']+s['rawsize']]
    for needle in needles:
        pos = 0
        while (pos := raw.find(needle, pos)) >= 0:
            end = raw.find(b'\0', pos)
            if end < 0 or end - pos > 256: end = pos + len(needle)
            strings.append({'va': s['va']+pos, 'file_offset': s['raw']+pos,
                            'value': raw[pos:end].decode('ascii', 'replace')})
            pos += len(needle)
string_by_va = {x['va']: x['value'] for x in strings}
raw_literal_address_occurrences = []
for literal in strings:
    needle = struct.pack('<I', literal['va'])
    cursor = 0
    while (cursor := data.find(needle, cursor)) >= 0:
        src = next((s for s in sections if s['raw'] <= cursor < s['raw']+s['rawsize']), None)
        raw_literal_address_occurrences.append({
            'string_va': literal['va'], 'string': literal['value'], 'source_file_offset': cursor,
            'source_va': src['va']+cursor-src['raw'] if src else None,
            'source_section': src['name'] if src else None,
            'source_section_code': bool(src and src['name'] in CODE_NAMES)})
        cursor += 1

# ---------------------------------------------------------------- decoding
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True
_insn_cache = {}
def insn_at(va):
    """Decode one instruction at va (cached); None if undecodable or unmapped."""
    if va in _insn_cache: return _insn_cache[va]
    s = code_section(va); ins = None
    if s:
        off = s['raw'] + va - s['va']
        end = s['raw'] + mapped_len(s)
        ins = next(md.disasm(data[off:min(off+16, end)], va, 1), None)
    _insn_cache[va] = ins
    return ins

def direct_target(ins):
    op = ins.operands[0] if ins.operands else None
    return op.imm & 0xffffffff if op is not None and op.type == X86_OP_IMM else None

_plausible_cache = {}
# ends of decoded jump tables and byte index tables: a function may start right after one (0x142D4B, a D3DX
# scalar deleting destructor after a byte index table, called through vtable 0x1C8474 when the game saved, 2026-12-15)
table_ends = set()
def plausible_start(va):
    """Heuristic check for a function entry reached only through a pointer.

    Observed on the direct-call targets: the byte before an entry is padding (90/CC/00),
    the end of `ret`/`ret N`, or the end of a `jmp rel32`/`jmp rel8`. The entry itself is
    not padding. The first instructions must decode
    and must not be zero bytes (`add [eax], al`) or privileged/odd opcodes.
    """
    if va in _plausible_cache: return _plausible_cache[va]
    ok = False
    s = code_section(va)
    if s:
        off = s['raw'] + va - s['va']
        prev = data[off-5:off] if va - 5 >= s['va'] else b''
        # ... or the end of a jump table: the dword before is a case address of the function just above, so it
        # points backwards by less than 16 KiB (0x10AC10, a vtable method right after a switch table, found when
        # the recompiled game called it, 2026-12-14)
        prev_dword = int.from_bytes(prev[1:5], 'little') if len(prev) == 5 else 0
        boundary = (va == s['va'] or prev[-1:] in (b'\x90', b'\xcc', b'\xc3') or
                    prev[2:3] == b'\xc2' or prev[-2:] == b'\x00\x00' or
                    prev[:1] == b'\xe9' or prev[3:4] == b'\xeb' or
                    s['va'] <= prev_dword < va and va - prev_dword < 0x4000 or va in table_ends)
        if boundary and data[off:off+2] != b'\x00\x00' and data[off] not in (0xCC, 0x90):
            ok = True; cur = va
            for _ in range(6):
                ins = insn_at(cur)
                if ins is None or ins.mnemonic in ('hlt', 'in', 'out', 'insb', 'insd', 'outsb',
                                                   'outsd', 'cli', 'sti', 'int1', 'into', 'arpl',
                                                   'les', 'lds', 'bound', 'aaa', 'aas', 'daa', 'das'):
                    ok = False; break
                if ins.group(CS_GRP_RET) or ins.mnemonic == 'jmp': break
                cur += ins.size
    _plausible_cache[va] = ok
    return ok

def jump_table(ins, insns_by_end, sec):
    """Resolve `jmp [idx*4 + table]`. Returns (targets, data_ranges) or None."""
    if ins.mnemonic != 'jmp' or len(ins.operands) != 1 or ins.operands[0].type != X86_OP_MEM:
        return None
    mem = ins.operands[0].mem
    if mem.base != 0 or mem.index == 0 or mem.scale != 4: return None
    table = mem.disp & 0xffffffff
    if section_for_va(table) is None: return None
    idx = mem.index; count = None; byte_table = None
    neg = False     # `neg idx; jmp [idx*4 + table]` (memcpy's backward tails): entries at table, table-4, ...
    prev = insns_by_end.get(ins.address)
    if (prev is not None and prev.mnemonic == 'neg' and prev.operands[0].type == X86_OP_REG and
            prev.operands[0].reg == idx):
        neg = True
    # Walk back over straight-line predecessors for the bound check: `cmp idx, N; ja`,
    # optionally through MSVC's two-level form `movzx idx, byte [r + btable]`.
    cur = ins.address
    for _ in range(8):
        prev = insns_by_end.get(cur)
        if prev is None or prev.mnemonic == 'jmp' or prev.group(CS_GRP_RET): break
        cur = prev.address
        ops = prev.operands
        if (prev.mnemonic == 'movzx' and len(ops) == 2 and ops[0].type == X86_OP_REG and
                ops[0].reg == idx and ops[1].type == X86_OP_MEM and ops[1].size == 1 and
                ops[1].mem.index == 0 and ops[1].mem.base != 0):
            byte_table = ops[1].mem.disp & 0xffffffff; idx = ops[1].mem.base
        elif (prev.mnemonic in ('cmp', 'and') and len(ops) == 2 and ops[0].type == X86_OP_REG and
                ops[0].reg == idx and ops[1].type == X86_OP_IMM):
            n = ops[1].imm & 0xffffffff
            if prev.mnemonic == 'and' and n & (n + 1): break   # mask must be 2^k-1
            if n < 1024:
                if byte_table is not None:
                    off = va_to_off(byte_table)
                    if off is None: return None
                    ranges = [(byte_table, byte_table + n + 1)]
                    count = max(data[off:off+n+1]) + 1
                else:
                    ranges = []; count = n + 1
            break
    bounded = count is not None
    step = -4 if neg else 4
    if not bounded:
        ranges = []; count = 0
        while count < 256 and code_section(read_u32_va(table + step*count) or 0) is sec:
            count += 1
    # With a bound, entries outside the section are slots the guard makes unreachable
    # (e.g. memcpy's lead-up table, whose slot 0 overlaps code) and are skipped.
    targets = [t for t in (read_u32_va(table + step*i) for i in range(count))
               if t is not None and code_section(t) is sec]
    if not targets: return None
    span = (table - 4*(count - 1), table + 4) if neg else (table, table + 4*count)
    return targets, ranges + [span]

# ---------------------------------------------------------------- exception metadata
# Instructions that compiler output for this title does not contain; seeing one in a
# heuristically found body means the bytes are data (strings, tables).
ODD = {'arpl', 'les', 'lds', 'bound', 'daa', 'das', 'aaa', 'aas', 'aam', 'aad', 'into', 'salc',
       'xlatb', 'retf', 'lcall', 'ljmp', 'iretd', 'int1', 'hlt', 'insb', 'insd', 'outsb', 'outsd',
       'into', 'sldt', 'lsl', 'lar', 'verr', 'verw'}
SEG = (' ds', ' es', ' ss', ' cs', ' fs', ' gs')
def odd(ins):
    return ins.mnemonic in ODD or (ins.mnemonic in ('push', 'pop') and ins.op_str in
                                   ('ds', 'es', 'ss', 'cs'))

# SEH: VC7 functions call __SEH_prolog as `push N; push scopetable; call __SEH_prolog`.
# The helper is found by its body (it pushes __except_handler3 and links fs:[0]).
SEH_PROLOG_BODY = re.compile(rb'\x68....\x64\xa1\x00\x00\x00\x00\x50\x8b\x44\x24\x10'
                             rb'\x89\x6c\x24\x10\x8d\x6c\x24\x10\x2b\xe0', re.S)
seh_prologs = set()
for s in code_secs:
    raw = data[s['raw']:s['raw'] + mapped_len(s)]
    seh_prologs |= {s['va'] + m.start() for m in SEH_PROLOG_BODY.finditer(raw)}
seh_sites = {}                                   # call-site va -> scope table va
for s in code_secs:
    raw = data[s['raw']:s['raw'] + mapped_len(s)]
    for m in re.finditer(rb'\x68(....)\xe8(....)', raw, re.S):
        site = s['va'] + m.start() + 5
        if (site + 5 + struct.unpack('<i', m.group(2))[0]) & 0xffffffff in seh_prologs:
            st = struct.unpack('<I', m.group(1))[0]
            if data_section(st): seh_sites[site] = st
scope_tables = {}                                # va -> [(enclosing, filter, handler)]
starts = sorted(set(seh_sites.values()))
for k, st in enumerate(starts):
    stop = starts[k + 1] if k + 1 < len(starts) else None
    recs = []
    while len(recs) < 64 and (stop is None or st + 12*len(recs) < stop):
        enc, filt, hand = (read_u32_va(st + 12*len(recs) + 4*i) for i in range(3))
        if hand is None or not code_section(hand) or not (enc == 0xffffffff or enc < len(recs)):
            break
        if filt and not code_section(filt): break
        recs.append((enc, filt, hand))
    scope_tables[st] = recs
# __except blocks are jumped to by the runtime inside the parent's frame: they are parts
# of the parent function. Filters and __finally blocks are called: they are entries.
seh_blocks = {h for recs in scope_tables.values() for _, f, h in recs if f}
seh_entries = {}
for recs in scope_tables.values():
    for _, f, h in recs:
        if f: seh_entries[f] = 'seh-filter'
        else: seh_entries[h] = 'seh-finally'

# C++ EH: FuncInfo records (magic 0x19930520) list unwind funclets and catch blocks,
# both called by __CxxFrameHandler.
eh_entries = {}
funcinfos = []
for s in data_secs:
    raw = data[s['raw']:s['raw'] + mapped_len(s)]
    for off in range(0, len(raw) - 20, 4):
        if struct.unpack_from('<I', raw, off)[0] != 0x19930520: continue
        fi = s['va'] + off
        max_state, p_unwind, n_try, p_try = struct.unpack_from('<4I', raw, off + 4)
        if max_state > 4096 or n_try > 256: continue
        n = 0
        for i in range(max_state if data_section(p_unwind) else 0):
            act = read_u32_va(p_unwind + 8*i + 4)
            if act and code_section(act): eh_entries[act] = 'eh-unwind'; n += 1
        for i in range(n_try if data_section(p_try) else 0):
            n_catch = read_u32_va(p_try + 20*i + 12) or 0
            p_hand = read_u32_va(p_try + 20*i + 16) or 0
            for c in range(n_catch if n_catch < 64 and data_section(p_hand) else 0):
                h = read_u32_va(p_hand + 16*c + 12)
                if h and code_section(h): eh_entries[h] = 'eh-catch'; n += 1
        funcinfos.append({'va': fi, 'max_state': max_state, 'try_blocks': n_try, 'entries': n})

# No-return kernel exports (standard xboxkrnl ordinals; names inferred, not in the XBE).
NORETURN_ORDINALS = {0x031: 'HalReturnToFirmware', 0x05F: 'KeBugCheck',
                     0x060: 'KeBugCheckEx', 0x102: 'PsTerminateSystemThread'}
noreturn_thunks = {va for va, imp in imports.items() if imp['ordinal'] in NORETURN_ORDINALS}

# ---------------------------------------------------------------- one function
def decode_function(start, known_entries, noreturn):
    """Recursive-descent decode of one function. Unconditional jumps to another known
    entry, or out of the section, end the path as tail calls. Calls to no-return
    functions end the path."""
    sec = code_section(start)
    lo, hi = sec['va'], sec['va'] + mapped_len(sec)
    insns = {}; insns_by_end = {}; blocks = {}; work = [start]
    calls = set(); tails = set(); code_ptrs = set(); data_refs = set()
    tables = []; table_ranges = []; bad = []; seh = []
    strs = set(); globals_ = set(); api = set()
    returns = False                 # some path leaves normally (ret, tail call, unknown jmp)
    while work and len(insns) < 20000:
        addr = work.pop()
        if addr in insns or not (lo <= addr < hi): continue
        blocks[addr] = 0
        cur = addr
        while True:
            if cur in insns or not (lo <= cur < hi): break
            ins = insn_at(cur)
            if ins is None:
                bad.append(cur); break
            insns[cur] = ins; insns_by_end[cur + ins.size] = ins; blocks[addr] += 1
            nxt = cur + ins.size
            mem_target = None
            for op in ins.operands:
                val = None
                if op.type == X86_OP_IMM:
                    val = op.imm & 0xffffffff
                elif op.type == X86_OP_MEM and op.mem.base == 0:
                    val = op.mem.disp & 0xffffffff
                    if op.mem.index == 0 and val in imports:
                        api.add(imports[val]['label']); mem_target = val; continue
                if val is None: continue
                if val in string_by_va: strs.add(string_by_va[val])
                if data_section(val): data_refs.add(val); globals_.add(val)
                elif op.type == X86_OP_MEM and code_section(val) and ins.mnemonic != 'jmp':
                    data_refs.add(val)   # pointer table embedded in a code section
                elif op.type == X86_OP_IMM and code_section(val) and not (
                        ins.group(CS_GRP_CALL) or ins.group(CS_GRP_JUMP)):
                    code_ptrs.add(val)
            if ins.group(CS_GRP_CALL):
                t = direct_target(ins)
                if t is not None:
                    calls.add(t)
                    if t in seh_prologs:
                        push = insns_by_end.get(cur)
                        st = push and push.mnemonic == 'push' and direct_target(push)
                        if st in scope_tables:
                            seh.append(st)
                            work.extend(h for _, f, h in scope_tables[st] if f)
                    if t in noreturn: break
                elif mem_target in noreturn_thunks:
                    break
                cur = nxt; continue
            if ins.group(CS_GRP_RET):
                returns = True; break
            if ins.mnemonic in ('int3', 'ud2', 'hlt'):
                break
            if ins.group(CS_GRP_JUMP):
                t = direct_target(ins)
                if ins.mnemonic == 'jmp':
                    if t is None:
                        jt = jump_table(ins, insns_by_end, sec)
                        if jt:
                            targets, ranges = jt
                            tables.append({'jump_va': cur, 'table_va': ranges[-1][0],
                                           'entries': len(targets),
                                           'targets': sorted(set(targets))})
                            table_ranges += ranges; work.extend(targets)
                            for _, e in ranges:
                                table_ends.add(e); _plausible_cache.pop(e, None)
                        elif mem_target not in noreturn_thunks:
                            returns = True      # unresolved indirect jump: assume it returns
                    elif t != start and (t in known_entries or not (lo <= t < hi)):
                        tails.add(t)
                        if t not in noreturn: returns = True
                    else:
                        work.append(t)
                    break
                # conditional (jcc, jecxz, loop*)
                if t is not None:
                    if lo <= t < hi: work.append(t)
                    else: tails.add(t); returns = True
                cur = nxt; continue
            cur = nxt
    return dict(insns=insns, blocks=blocks, calls=calls, tails=tails, code_ptrs=code_ptrs,
                data_refs=data_refs, tables=tables, table_ranges=table_ranges, bad=bad,
                strings=strs, globals=globals_, api=api, seh=seh, returns=returns)

# C runtime x87 dispatchers (named in symbols/manual.json) -> pointers in the table passed in edx
CRT_DISPATCH = {va: {'_ctrandisp1': 4, '_cintrindisp1': 4, '_ctrandisp2': 16, '_cintrindisp2': 16}[n]
                for va, n in manual_names.items() if n in ('_ctrandisp1', '_cintrindisp1', '_ctrandisp2', '_cintrindisp2')}

def crt_dispatch_targets(r):
    """Code pointers of the dispatch tables a decoded function passes to a CRT x87 dispatcher."""
    out = []
    for va, ins in r['insns'].items():
        if ins.mnemonic == 'mov' and len(ins.operands) == 2 and ins.operands[1].type == X86_OP_IMM \
                and ins.reg_name(ins.operands[0].reg) == 'edx':
            j = r['insns'].get(va + ins.size)
            t = j is not None and j.mnemonic == 'jmp' and direct_target(j)
            if t in CRT_DISPATCH:
                tab = ins.operands[1].imm & 0xffffffff
                out += [p for k in range(CRT_DISPATCH[t]) if (p := read_u32_va(tab + 0x10 + 4 * k)) and code_section(p)]
    return out

def looks_like_data(r):
    """Undecodable bytes, `00 00` (add [eax], al: zero-filled data) or instructions that
    compiled code does not use."""
    return bool(r['bad']) or any(i.bytes[:2] == b'\x00\x00' or odd(i) for i in r['insns'].values())

# ---------------------------------------------------------------- pointer tables
def read_pointer_table(va):
    """Consecutive DWORDs from va that are plausible function starts."""
    out = []
    while True:
        t = read_u32_va(va + 4*len(out))
        if t is None or t in seh_blocks or not plausible_start(t): break
        out.append(t)
        if len(out) >= 4096: break
    return out

# ---------------------------------------------------------------- coverage
def coverage_map(results):
    """Per code section: bytearray with 0 = not covered, 1 = decoded code, 2 = table."""
    cov = {s['name']: bytearray(mapped_len(s)) for s in code_secs}
    def mark(va, n, kind):
        s = code_section(va)
        if not s: return
        buf = cov[s['name']]; a = va - s['va']; b = min(a + n, len(buf))
        for i in range(a, b):
            if buf[i] == 0: buf[i] = kind
    for r in results:
        for a, ins in r['insns'].items(): mark(a, ins.size, 1)
    for r in results:
        for lo_, hi_ in r['table_ranges']: mark(lo_, hi_ - lo_, 2)
    return cov

PAD = (0x00, 0x90, 0xCC)
INNER_PAD = re.compile(rb'\xcc{2,}|\x90{3,}|\xc3[\xcc\x90]', re.S)
def uncovered_runs(cov):
    """Yield (section, va, size, start of first non-padding byte or None)."""
    for s in code_secs:
        buf = cov[s['name']]; n = len(buf)
        raw = data[s['raw']:s['raw'] + n]
        i = 0
        while i < n:
            if buf[i]: i += 1; continue
            j = i
            while j < n and not buf[j]: j += 1
            k = i
            while k < j and raw[k] in PAD: k += 1
            yield s, s['va'] + i, j - i, (s['va'] + k if k < j else None)
            i = j

def classify_bytes(va, size):
    """Cheap content class of an uncovered run starting at its first non-padding byte."""
    off = va_to_off(va); chunk = data[off:off + min(size, 256)]
    printable = sum(1 for b in chunk if 0x20 <= b < 0x7f or b in (0, 9, 10, 13))
    if len(chunk) >= 4 and printable >= 0.9 * len(chunk) and any(
            all(0x41 <= c < 0x7b for c in chunk[i:i+4]) for i in range(len(chunk) - 3)):
        return 'strings'
    aligned = va + (-va % 4)
    words = [read_u32_va(aligned + 4*i) for i in range(min(16, size // 4))]
    if words and sum(1 for w in words if w is not None and section_for_va(w)) >= max(2, len(words) // 2):
        return 'pointers'
    return None

# ---------------------------------------------------------------- discovery
# First instructions seen on direct-call targets; a gap seed must open with one of them.
FIRST_MNEMONICS = {'push', 'mov', 'sub', 'lea', 'xor', 'cmp', 'test', 'movzx', 'movsx', 'call',
                   'jmp', 'fld', 'fldz', 'fld1', 'and', 'or', 'add', 'movss', 'movaps'}
HEURISTIC = {'code-ptr', 'table', 'data-scan', 'gap'}
STRONG = {'entry', 'call', 'xdk-sig', 'manual', 'seh-filter', 'seh-finally', 'eh-unwind', 'eh-catch', 'crt-disp'}

def discover(noreturn):
    sources = defaultdict(set)    # entry va -> provenance labels
    tables_of = defaultdict(set)  # entry va -> pointer-table VAs that list it
    rejected = {}                 # va -> provenance of heuristic seeds that decoded as data
    decoded = {}
    scanned = set()

    def seed(va, why):
        if code_section(va) is None: return False
        if why in HEURISTIC and va in seh_blocks: return False
        if va in rejected:
            if why in HEURISTIC: return False
            sources[va] = rejected.pop(va); decoded.pop(va, None)   # a strong source overrides
        new = va not in sources
        sources[va].add(why)
        return new

    def to_fixed_point():
        pending = [va for va in sources if va not in decoded]
        while pending:
            nxt = []
            for va in pending:
                if va in decoded or va not in sources: continue
                r = decode_function(va, sources, noreturn)
                decoded[va] = r
                if sources[va] <= HEURISTIC and looks_like_data(r):
                    rejected[va] = sources.pop(va); continue
                for t in r['calls']:
                    if seed(t, 'call'): nxt.append(t)
                for t in r['tails']:
                    if seed(t, 'tail'): nxt.append(t)
                for t in crt_dispatch_targets(r):
                    if seed(t, 'crt-disp'): nxt.append(t)
                for t in r['code_ptrs']:
                    if plausible_start(t) and seed(t, 'code-ptr'): nxt.append(t)
                for ref in r['data_refs']:
                    if ref in scanned: continue
                    scanned.add(ref)
                    for t in read_pointer_table(ref):
                        tables_of[t].add(ref)
                        if seed(t, 'table'): nxt.append(t)
            pending = nxt

    seed(entry, 'entry')
    for va in lib_names: seed(va, 'xdk-sig')
    for va in manual_names: seed(va, 'manual')
    for va, why in {**seh_entries, **eh_entries}.items(): seed(va, why)
    to_fixed_point()
    phases = {'referenced': len(sources)}

    # Blind scan for pointer runs nobody references directly (e.g. tables reached through
    # a base pointer plus offset).
    blind = []
    for s in data_secs:
        va, end = s['va'], s['va'] + mapped_len(s) - 3
        while va < end:
            run = read_pointer_table(va)
            if len(run) >= 2:
                blind.append((va, len(run)))
                for t in run:
                    if seed(t, 'data-scan'): tables_of[t].add(va)
                va += 4 * len(run)
            else:
                va += 4
    to_fixed_point()
    # Strided records: arrays of structures holding one code pointer each, such as the game's {id, handler, 0,
    # ptr, ptr} tables (stride 20; 0xA0850 was found when the recompiled game called it, 2026-12-14). A pointer
    # counts when the dword one stride (8-64 bytes) away also points to a function already known, and the
    # target passes the start check. Each target still has to decode as code. Run again after gap seeding,
    # which finds more of the neighbours, until nothing new appears.
    # A candidate inside code already decoded for another function, or opening with an instruction not seen at
    # entries, is skipped.
    def strided_scan():
        known, n = set(sources), 0
        inside = set()
        for v in sources:
            r = decoded.get(v)
            if r: inside.update(a + k for a, i in r['insns'].items() for k in range(i.size))
        for s in data_secs:
            lo, end = s['va'], s['va'] + mapped_len(s) - 3
            for va in range(lo, end, 4):
                t = read_u32_va(va)
                if t is None or t in known or t in inside or not code_section(t) or not plausible_start(t): continue
                first = insn_at(t)
                if first is None or first.mnemonic not in FIRST_MNEMONICS | {'ret'}: continue
                for stride in range(8, 68, 4):
                    if any(read_u32_va(va + d) in known for d in (stride, -stride) if lo <= va + d < end):
                        if seed(t, 'data-scan'): tables_of[t].add(va); n += 1
                        break
        to_fixed_point()
        return n
    strided_scan()
    phases['data-scan'] = len(sources)

    # Gap seeding: the first non-padding byte of an uncovered run is tried as an entry
    # when it is not strings/pointers, passes the start check, and its body decodes as
    # clean code that ends properly and does not overlap decoded instructions.
    tried = set()
    for _ in range(20):
        cov = coverage_map(decoded[v] for v in sources)
        new = 0
        for s, va, size, first in uncovered_runs(cov):
            if first is None: continue
            # Candidates: the run's first non-padding byte, and every byte that follows
            # padding (CC CC, 90 90 90) or a `ret` + padding inside the run.
            off = va_to_off(va); chunk = data[off:off + size]
            cands = [first] + [va + m.end() for m in INNER_PAD.finditer(chunk)
                               if m.end() < size and chunk[m.end()] not in PAD]
            buf = cov[s['name']]
            for c in cands:
                if c in tried: continue
                tried.add(c)
                if classify_bytes(c, va + size - c) or not plausible_start(c): continue
                if insn_at(c).mnemonic not in FIRST_MNEMONICS: continue
                r = decode_function(c, sources, noreturn)
                if looks_like_data(r) or len(r['insns']) < 4: continue
                if any(buf[a - s['va']] for a in r['insns'] if code_section(a) is s): continue
                if seed(c, 'gap'): new += 1
        if not new: break
        to_fixed_point()
    while strided_scan(): pass
    phases['gap'] = len(sources)

    # Final pass: re-decode every function with the complete entry set so that jumps into
    # other functions are split as tail calls consistently, regardless of discovery order.
    for va in [v for v in sources if not sources[v]]: del sources[va]
    entries = set(sources)
    final = {va: decode_function(va, entries, noreturn) for va in sorted(entries)}
    for r in list(final.values()):
        for t in r['tails']: seed(t, 'tail')
    for va in [v for v in sources if v not in final]:
        final[va] = decode_function(va, set(sources), noreturn)
    return dict(sources=sources, tables_of=tables_of, rejected=rejected, final=final,
                blind=blind, phases=phases)

# A function is no-return when no decoded path returns: no `ret`, no tail call to a
# returning function, no unresolved indirect jump. Discovery is rerun until the set is
# stable, since stopping after such calls changes what is decoded.
# Within a round the set is propagated by re-decoding only the callers of new members;
# the next round reruns discovery with it and normally just confirms it.
def is_noreturn(va, r):
    return bool(r['insns']) and not r['returns'] and not r['bad'] and va != entry
noreturn = set()
for rounds in range(1, 11):
    D = discover(noreturn)
    final = D['final']; before = set(noreturn)
    entries = set(final)
    while True:
        new = {va for va, r in final.items() if is_noreturn(va, r)} - noreturn
        if not new: break
        noreturn |= new
        for va, r in list(final.items()):
            if (r['calls'] | r['tails']) & new:
                final[va] = decode_function(va, entries, noreturn)
    print(f'round {rounds}: {len(final)} entries, {len(noreturn)} no-return')
    if noreturn == before: break
sources, tables_of, rejected = D['sources'], D['tables_of'], D['rejected']

# ---------------------------------------------------------------- coverage
cov = coverage_map(final.values())
insn_starts = set(); inside = set()
for r in final.values():
    for a, ins in r['insns'].items():
        insn_starts.add(a)
        for k in range(1, ins.size): inside.add(a + k)
misaligned = sorted(va for va in final if va in inside and va not in insn_starts)

coverage = []; gaps = []
GAP_CLASSES = ('strings', 'pointers', 'not-code', 'unclassified')
for s in code_secs:
    buf = cov[s['name']]; n = len(buf)
    row = {'section': s['name'], 'bytes': n, 'code': buf.count(1), 'tables': buf.count(2),
           'padding': 0, **{c: 0 for c in GAP_CLASSES}}
    coverage.append(row)
for s, va, size, first in uncovered_runs(cov):
    row = next(c for c in coverage if c['section'] == s['name'])
    if first is None:
        row['padding'] += size; continue
    row['padding'] += first - va
    rest = va + size - first
    cls = classify_bytes(first, rest)
    if cls is None:
        r = decode_function(first, set(), noreturn)
        cls = 'not-code' if looks_like_data(r) or not plausible_start(first) else 'unclassified'
    row[cls] += rest
    gaps.append({'section': s['name'], 'va': first, 'size': rest, 'class': cls})
gaps.sort(key=lambda g: -g['size'])

# ---------------------------------------------------------------- records
callers = defaultdict(set); call_edges = set(); tail_edges = set()
for va, r in final.items():
    for t in r['calls']:
        callers[t].add(va); call_edges.add((va, t))
    for t in r['tails']: tail_edges.add((va, t))

def confidence(va, r):
    why = sources[va]
    if r['bad'] or va in misaligned: return 'low'
    if why & STRONG: return 'high'
    if why & {'tail', 'code-ptr', 'table'}: return 'medium'
    return 'low'

funcs = []
for va in sorted(final):
    r = final[va]
    if not r['insns']: continue
    addrs = sorted(r['insns'])
    end = max(a + r['insns'][a].size for a in addrs)
    funcs.append(dict(
        va=va, file_offset=va_to_off(va), section=code_section(va)['name'],
        sources=sorted(sources[va]), pointer_tables=sorted(tables_of.get(va, ())),
        confidence=confidence(va, r), noreturn=va in noreturn,
        estimated_size=end - va, decoded_bytes=sum(i.size for i in r['insns'].values()),
        callers=sorted(callers[va]), callees=sorted(r['calls']), tail_targets=sorted(r['tails']),
        jump_tables=r['tables'],
        seh_scope_tables=[{'va': st, 'records': [list(x) for x in scope_tables[st]]} for st in r['seh']],
        undecodable_at=sorted(r['bad']),
        referenced_strings=sorted(r['strings']), referenced_globals=sorted(r['globals']),
        imported_apis=sorted(r['api']), library_symbol=lib_names.get(va) or manual_names.get(va),
        symbol_source='signature' if va in lib_names else 'manual' if va in manual_names else None,
        basic_blocks=[{'start': b, 'instructions': n} for b, n in sorted(r['blocks'].items()) if n]))

ORDER = ('entry', 'call', 'xdk-sig', 'manual', 'seh-filter', 'seh-finally', 'eh-unwind', 'eh-catch', 'crt-disp',
         'tail', 'code-ptr', 'table', 'data-scan', 'gap')
src_counts = Counter()
for f in funcs:
    src_counts[next(l for l in ORDER if l in f['sources'])] += 1   # strongest source
conf_counts = Counter(f['confidence'] for f in funcs)
n_jt = sum(len(f['jump_tables']) for f in funcs)
n_seh = sum(len(f['seh_scope_tables']) for f in funcs)

# ---------------------------------------------------------------- output
OUT.mkdir(exist_ok=True)
(OUT/'functions.json').write_text(json.dumps({
    'input': 'unpackedISO/Default.xbe', 'input_sha256': SHA256, 'entry_va': entry,
    'sections': sections, 'code_sections': list(CODE_NAMES),
    'kernel_import_ordinals': imports,
    'noreturn_kernel_imports': {f'{va}': NORETURN_ORDINALS[imports[va]['ordinal']] for va in noreturn_thunks},
    'seh_prolog': sorted(seh_prologs), 'cxx_funcinfo': funcinfos,
    'coverage': coverage, 'gaps': gaps, 'misaligned_entries': misaligned,
    'rejected_candidates': [{'va': v, 'sources': sorted(w)} for v, w in sorted(rejected.items())],
    'blind_pointer_tables': [{'va': v, 'entries': n} for v, n in D['blind']],
    'string_occurrences': strings, 'raw_literal_address_occurrences': raw_literal_address_occurrences,
    'functions': funcs}, indent=1) + '\n')

with (OUT/'callgraph.dot').open('w') as fp:
    fp.write('digraph xbe {\n  rankdir=LR;\n')
    for f in funcs: fp.write(f'  "sub_{f["va"]:08X}" [label="sub_{f["va"]:08X}\\n{f["estimated_size"]} bytes"];\n')
    for a, b in sorted(call_edges):
        if a in final and b in final: fp.write(f'  "sub_{a:08X}" -> "sub_{b:08X}";\n')
    for a, b in sorted(tail_edges):
        if a in final and b in final: fp.write(f'  "sub_{a:08X}" -> "sub_{b:08X}" [style=dashed,label="tail"];\n')
    fp.write('}\n')

matches = [f for f in funcs if any(any(n in st for n in ('Resources', '.xpb', '.xpr', 'Bag_End'))
                                   for st in f['referenced_strings'])]
(OUT/'resource-references.json').write_text(json.dumps(matches, indent=1) + '\n')

COLS = ('code', 'tables', 'padding') + GAP_CLASSES
tot = {k: sum(c[k] for c in coverage) for k in ('bytes',) + COLS}
pct = lambda a, b: f'{100*a/b:.1f}%' if b else '-'
P = D['phases']
L = ['# Function map', '',
     f'Input: `unpackedISO/Default.xbe` (SHA-256 `{SHA256}`)',
     f'Entry: `0x{entry:08X}` / file `0x{va_to_off(entry):X}` (absolute VA from the header field; see docs/xbe-analysis.md)',
     '', 'Generated by `analyze_xbe.py`. Do not edit by hand. `functions.json` (git-ignored) holds the full data.', '',
     '## Summary', '',
     f'{len(funcs)} function entries, {len(noreturn)} of them no-return. {len(call_edges)} direct call edges, '
     f'{len(tail_edges)} tail edges, {n_jt} switch jump tables, {n_seh} SEH scope tables, '
     f'{len(funcinfos)} C++ EH `FuncInfo` records. Entries after each discovery phase: '
     f'referenced {P["referenced"]}, blind data scan {P["data-scan"]}, gap seeding {P["gap"]}. '
     f'Discovery converged after {rounds} rounds of no-return detection.', '',
     '| Strongest source | Entries | Meaning |', '|---|---:|---|']
meaning = {'entry': 'XBE entry point', 'call': 'direct `call` target',
           'xdk-sig': 'XDK library function matched by signature (`library-symbols.json`)',
           'manual': 'library function named by hand (`symbols/manual.json`)',
           'seh-filter': 'SEH `__except` filter (scope table of a `__SEH_prolog` user)',
           'seh-finally': 'SEH `__finally` block (scope table)',
           'eh-unwind': 'C++ EH unwind funclet (`FuncInfo` unwind map)',
           'eh-catch': 'C++ `catch` block (`FuncInfo` handler array)',
           'crt-disp': 'code pointer in a C runtime x87 dispatch table (`_ctrandisp*`/`_cintrindisp*`)',
           'tail': '`jmp` into another function',
           'code-ptr': 'immediate pointer in decoded code', 'table': 'pointer table referenced by decoded code (vtables, callbacks)',
           'data-scan': 'unreferenced pointer run in `.rdata`/`.data`',
           'gap': 'first instruction after padding in an otherwise uncovered run'}
L += [f'| {k} | {src_counts[k]} | {meaning[k]} |' for k in meaning]
L += ['', f'Confidence: {conf_counts["high"]} high, {conf_counts["medium"]} medium, {conf_counts["low"]} low. '
      f'{len(rejected)} pointer-derived candidates were rejected because they decode as data. '
      f'{len(misaligned)} entries fall inside another decoded instruction (listed in `functions.json` as `misaligned_entries`).', '',
      '## Coverage of code sections', '',
      '| Section | Bytes | Code | Tables | Padding | Strings | Pointers | Not code | Unclassified |',
      '|---|---:|---:|---:|---:|---:|---:|---:|---:|']
for c in coverage + [dict(section='**total**', **tot)]:
    L.append(f'| {c["section"]} | {c["bytes"]:,} | ' + ' | '.join(pct(c[k], c['bytes']) for k in COLS) + ' |')
L += ['', 'Code = decoded instructions. Tables = switch jump tables and their byte-index tables. '
      'Padding = `00`/`90`/`CC` before the first other byte of an uncovered run. The rest of each run '
      'is classified by its first bytes: strings (printable text), pointers (DWORDs that are mapped '
      'addresses), not code (decodes into undecodable, zero or odd instructions), unclassified (decodes '
      'as plausible code but was not accepted as an entry, e.g. it overlaps decoded code or lacks a '
      'boundary before it). The class of a run is a guess from its start, not a byte-exact split.', '',
      f'Largest non-padding runs ({len(gaps)} in all):', '']
L += [f'- `{g["section"]}` `0x{g["va"]:08X}` +{g["size"]:,} {g["class"]}' for g in gaps[:15]]
named = [f for f in funcs if f['library_symbol']]
all_sec = Counter(f['section'] for f in funcs)
by_src = {k: Counter(f['section'] for f in named if f['symbol_source'] == k) for k in ('signature', 'manual')}
text_sec = code_secs[0]
def in_text(va): return text_sec['va'] <= va < text_sec['va'] + text_sec['vsize']
game_facing = [f for f in funcs if f['section'] != '.text' and any(in_text(c) for c in f['callers'])]
gf_all = Counter(f['section'] for f in game_facing)
gf_named = Counter(f['section'] for f in game_facing if f['library_symbol'])
L += ['', '## Library identification', '',
      f'{len(named)} entries carry a library symbol name (XDK or C runtime): {sum(by_src["signature"].values())} from `tools/match_xdk.py` '
      '(XbSymbolDatabase signatures, see `library-symbols.json`), '
      f'{sum(by_src["manual"].values())} identified by hand (`symbols/manual.json`). Kernel imports are labelled by name. '
      '*Game-facing* counts the library entries that game code (`.text`) calls directly.', '',
      '| Section | Entries | By signature | By hand | Game-facing | Game-facing named |', '|---|---:|---:|---:|---:|---:|']
L += [f'| {s["name"]} | {all_sec[s["name"]]:,} | {by_src["signature"][s["name"]]} | {by_src["manual"][s["name"]]} | '
      f'{gf_all[s["name"]] if s is not text_sec else "-"} | {gf_named[s["name"]] if s is not text_sec else "-"} |' for s in code_secs]
L += ['', '## Resource-reference functions', '']
L += [f'- `sub_{f["va"]:08X}`: {", ".join(f["referenced_strings"])}' for f in matches] or ['- None found.']
L += ['', '## Limits', '',
      '- Function extents come from recursive descent; a `jmp` to another known entry is a tail call. '
      'Functions that share code (e.g. common epilogues) are decoded in each of them.',
      '- `code-ptr`, `table`, `data-scan` and `gap` entries pass a heuristic start check (boundary byte before, '
      'clean body) but are not proven entries.',
      '- SEH scope tables are found only through `push scopetable; call __SEH_prolog`; their length is '
      'read until an invalid record or the next known table. `__except` blocks are decoded inside the parent.',
      '- No-return kernel imports are assumed from standard xboxkrnl ordinals: '
      + ', '.join(f'`{o:03X}` {n}' for o, n in NORETURN_ORDINALS.items()) + '.',
      '- Jump tables without a recognizable `cmp`/`and` bound are read until the first DWORD outside the section.',
      '- Indirect calls through registers or object fields are not resolved individually; their targets '
      'are found only through the tables and pointers above.',
      '- DOLBY is not treated as x86 code.']
(OUT/'report.md').write_text('\n'.join(L) + '\n')

print(f'functions={len(funcs)} phases={P} sources={dict(src_counts)} confidence={dict(conf_counts)} '
      f'noreturn={len(noreturn)} jump_tables={n_jt} seh={n_seh} funcinfo={len(funcinfos)} '
      f'misaligned={len(misaligned)} rejected={len(rejected)}')
print('total   ' + '  '.join(f'{k} {pct(tot[k], tot["bytes"])}' for k in COLS))
for c in coverage:
    print(f'{c["section"]:7} ' + '  '.join(f'{k} {pct(c[k], c["bytes"])}' for k in COLS))
