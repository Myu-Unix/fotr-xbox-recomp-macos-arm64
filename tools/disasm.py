#!/usr/bin/env python3
"""Disassemble Default.xbe at a virtual address, labelling known names.

    .venv/bin/python tools/disasm.py 0x18F120          # 40 instructions from 0x18F120
    .venv/bin/python tools/disasm.py 18F120 -n 200     # more
    .venv/bin/python tools/disasm.py 0x18F120 --callers

Names come from function-map/library-symbols.json (signatures, kernel imports) and
symbols/manual.json (by hand); unnamed entries of function-map/functions.json show as sub_XXXXXXXX.
Each line notes the names of addresses it mentions. Needs capstone (run with .venv/bin/python).
"""
import argparse, json, re, struct
from pathlib import Path
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

ROOT = Path(__file__).resolve().parent.parent
data = (ROOT / 'unpackedISO/Default.xbe').read_bytes()
u32 = lambda o: struct.unpack_from('<I', data, o)[0]
base = u32(0x104)
sections = []
for i in range(u32(0x11c)):
    flags, va, vsize, raw, rawsize, name_va = struct.unpack_from('<6I', data, u32(0x120) - base + i*56)
    n = name_va - base
    sections.append((data[n:data.find(b'\0', n)].decode(), va, vsize, raw, rawsize))

def file_offset(va):
    for name, sva, vsize, raw, rawsize in sections:
        if sva <= va < sva + min(vsize, rawsize): return raw + va - sva, sva + min(vsize, rawsize) - va
    raise SystemExit(f'0x{va:X} is not in a section with file data')

names = {}
fmap = ROOT / 'function-map/functions.json'
funcs = {f['va']: f for f in json.loads(fmap.read_text())['functions']} if fmap.exists() else {}
for va in funcs: names[va] = f'sub_{va:08X}'
libsyms = ROOT / 'function-map/library-symbols.json'
if libsyms.exists():
    ls = json.loads(libsyms.read_text())
    for s in ls['symbols']:
        if s['kind'] not in ('derived variable', 'VAR') or s['va'] >= 0x10000: names[s['va']] = s['symbol']
    for k in ls['kernel_imports']: names[k['thunk_va']] = f'kernel!{k["name"] or k["ordinal"]}'
manual = ROOT / 'symbols/manual.json'
if manual.exists():
    for s in json.loads(manual.read_text())['symbols']:      # signature names win
        v = int(s['va'], 16)
        if names.get(v, 'sub_').startswith('sub_'): names[v] = s['symbol']

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('va'); ap.add_argument('-n', type=int, default=40, help='instructions (default 40)')
ap.add_argument('--callers', action='store_true', help='list the callers from the function map')
a = ap.parse_args()
va = int(a.va, 16)
if va in names: print(f'; {names[va]}')
if a.callers and va in funcs:
    print('; callers: ' + ', '.join(names.get(c, f'0x{c:X}') for c in funcs[va]['callers']))
off, avail = file_offset(va)
md = Cs(CS_ARCH_X86, CS_MODE_32)
for i, ins in enumerate(md.disasm(data[off:off + min(avail, 16 * a.n)], va)):
    if i >= a.n: break
    refs = [names[int(m, 16)] for m in re.findall(r'0x[0-9a-f]+', ins.op_str) if int(m, 16) in names]
    note = f'   ; {", ".join(refs)}' if refs else ''
    label = f'\n{names[ins.address]}:\n' if i and ins.address in names else ''
    print(f'{label}{ins.address:08X}  {ins.mnemonic:6} {ins.op_str}{note}')
