#!/usr/bin/env python3
"""Identify XDK library functions in Default.xbe with XbSymbolDatabase signatures.

Reads the OOVPA signature files of a local XbSymbolDatabase checkout (see docs/setup.md;
never built or executed, only parsed) and reimplements the core of its scanner:

- a revision is tried when its version is <= the library build recorded in the XBE
  (4928 for every library in this title); LTCG revisions use their own small numbers;
- a revision is a list of (offset, byte) pairs from the function start, plus XRef slots:
  4 bytes that must hold the absolute or PC-relative address of another symbol;
- XRef slots whose target is a "derive" variable (e.g. D3D_g_pDevice) set that variable
  from the matched bytes instead of being checked;
- symbols are resolved in passes until no pass finds anything new. A symbol is resolved
  only when all its matches agree on a single address (or DetectSelect picks one).

- a symbol resolves with its newest matching revision (LTCG table first); an address takes
  one name, the first to resolve.

Not reimplemented: the manual scans (manual_*.h), library-specific fixups. The variables they
set (the device pointer, render-state slots, member offsets) are derived instead from the first
signature that matches with all its other bytes, then checked against every later use.

Writes function-map/library-symbols.json and prints a summary. Standard library only.
"""
import json, re, struct, sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DB = ROOT / 'third_party/XbSymbolDatabase/src'
XBE = ROOT / 'unpackedISO/Default.xbe'
OUT = ROOT / 'function-map/library-symbols.json'
data = XBE.read_bytes()
u32 = lambda o: struct.unpack_from('<I', data, o)[0]

# ---------------------------------------------------------------- XBE
base = u32(0x104)
sections = {}
for i in range(u32(0x11c)):
    flags, va, vsize, raw, rawsize, name_va = struct.unpack_from('<6I', data, u32(0x120) - base + i*56)
    n = name_va - base
    sections[data[n:data.find(b'\0', n)].decode()] = dict(va=va, raw=raw, size=min(vsize, rawsize))
    sections[data[n:data.find(b'\0', n)].decode()]['vsize'] = vsize
def sec_of(va):
    return next((k for k, s in sections.items() if s['va'] <= va < s['va'] + s['vsize']), None)

# Library version records: 16 bytes each (8-char name, major, minor, build, flags).
libs = {}
lv, nlv = u32(0x164) - base, u32(0x160)
for i in range(nlv):
    name = data[lv + 16*i: lv + 16*i + 8].rstrip(b'\0').decode()
    libs[name] = struct.unpack_from('<H', data, lv + 16*i + 12)[0]

# Which signature database applies to which library and sections, as in
# libXbSymbolDatabase.c's SymbolDBList (subset relevant to this title).
TABLES = [
    # D3D only in its own section: this title links all of D3D there, and short D3D
    # signatures otherwise match game-code thunks in .text (D3DDevice_SetRenderState
    # matched a 3-instruction wrapper at 0xC39D0).
    ('D3D8', ('D3D8', 'D3D8LTCG'), ('D3D',)),
    ('D3D8LTCG', ('D3D8LTCG',), ('D3D',)),
    ('DSound', ('DSOUND',), ('DSOUND', '.rdata')),
    ('Xapi', ('XAPILIB',), ('.text', 'XPP')),
    ('XGraphic', ('XGRAPHC', 'XGRAPHCL'), ('.text', 'XGRPH')),
]

# ---------------------------------------------------------------- signature parsing
def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', '', t, flags=re.S)
    return re.sub(r'//[^\n]*', '', t)

HEADER = re.compile(r'\b(OOVPA_SIG_HEADER_NO_XREF|OOVPA_SIG_HEADER_XREF_DETECT|OOVPA_SIG_HEADER_XREF'
                    r'|OOVPA_XREF|OOVPA_NO_XREF)\s*\(([^)]*)\)')
XREF_RE = re.compile(r'XREF_ENTRY\(\s*(0x[0-9A-Fa-f]+|\d+)\s*,\s*XREF_(\w+)\s*\)')
PAIR_RE = re.compile(r'\{\s*(0x[0-9A-Fa-f]+|\d+)\s*,\s*(0x[0-9A-Fa-f]+|\d+)\s*\}')
OVM_RE = re.compile(r'OV_MATCH\(([^)]*)\)')
DETECT = {'DetectDefault': 0, 'DetectFirst': 1, 'DetectSecond': 2, 'DetectThird': 3, 'DetectFourth': 4}
XREFN = {'XRefZero': 0, 'XRefOne': 1, 'XRefTwo': 2, 'XRefThree': 3, 'XRefFour': 4}

def parse_inl(path):
    """Yield (name, version, detect, xrefs[(off, xref)], pairs[(off, byte)])."""
    t = strip_comments(path.read_text(errors='replace'))
    heads = list(HEADER.finditer(t))
    for k, m in enumerate(heads):
        body = t[m.end(): heads[k+1].start() if k + 1 < len(heads) else len(t)]
        args = [a.strip() for a in m.group(2).split(',')]
        name, version = args[0], int(args[1], 0)
        detect = DETECT.get(args[3], None) if m.group(1) == 'OOVPA_SIG_HEADER_XREF_DETECT' else 0
        if detect is None: detect = int(args[3], 0)
        if 'OOVPA_SIG_MATCH_DUMMY' in body[:200]: continue
        xrefs = [(int(o, 0), x) for o, x in XREF_RE.findall(body)]
        pairs = [(int(o, 0), int(v, 0)) for o, v in PAIR_RE.findall(body)]
        for a in OVM_RE.findall(body):
            try:
                vals = [int(v.strip(), 0) for v in a.split(',') if v.strip()]
            except ValueError:
                continue     # malformed entry in the database (an XREF inside OV_MATCH)
            pairs += [(vals[0] + i, v) for i, v in enumerate(vals[1:])]
        if pairs or xrefs:
            yield name, version, detect, xrefs, pairs

REG_RE = re.compile(r'REGISTER_OOVPAS(?:_M|_C)?(?:_PREFIX)?(?:_(\w+?))?\(\s*(?:(\w+)\s*,\s*)?SYM_(\w+)\(\s*(\w+)')
def parse_table(path):
    """symbol base name -> (xref name, symbol kind, versions)."""
    t = strip_comments(path.read_text(errors='replace'))
    prefixes = dict(re.findall(r'#define\s+REGISTER_OOVPAS_(\w+)\(Symbol, \.\.\.\)\s+REGISTER_OOVPAS_PREFIX\((\w+),', t))
    out = {}
    for line in t.split('REGISTER_OOVPAS')[1:]:
        m = re.match(r'(?:_(\w+))?\(\s*(?:(\w+)\s*,\s*)?SYM_(\w+)\(\s*(\w+)', line)
        if not m: continue
        suffix, explicit_prefix, kind, base_name = m.groups()
        prefix = explicit_prefix if suffix == 'PREFIX' else prefixes.get(suffix or '', None)
        if suffix in ('M', 'C'): prefix = None
        # versions: trailing integer list after the SYM_...(...) group
        depth = 0; i = line.index('SYM_')
        for j in range(i, len(line)):
            if line[j] == '(': depth += 1
            elif line[j] == ')':
                depth -= 1
                if depth == 0: break
        versions = [int(v) for v in re.findall(r'\b(\d+)\b', line[j:line.find(')', j+1)])]
        xref = f'{prefix}_{base_name}' if prefix else base_name
        out.setdefault(base_name, []).append((xref, kind, set(versions), suffix == 'M'))
    return out

# Kernel exports: XREF_KT_FUNC_<name> has the export ordinal as its value (the comment
# on each line gives it). The scanner points each imported ordinal at its thunk slot.
# Variables are XREF_KT_VAR__<name>.
kernel_names = {int(o, 16): (n, k) for k, n, o in re.findall(
    r'XREF_KT_(FUNC|VAR)_+(\w+).*?//\s*0x([0-9A-Fa-f]+)', (DB.parent / 'include/xref/list_xref.h').read_text())}
thunk_va = u32(0x158) ^ 0x5B6D40B6
kernel_imports = []
for i in range(512):
    s_ = sections[sec_of(thunk_va)]; v = u32(s_['raw'] + thunk_va + 4*i - s_['va'])
    if not v: break
    name, kind = kernel_names.get(v & 0x7fffffff, (None, None))
    kernel_imports.append(dict(thunk_va=thunk_va + 4*i, ordinal=v & 0x7fffffff, name=name,
                               kind={'FUNC': 'function', 'VAR': 'variable'}.get(kind)))

derive = set()
for src in [DB / 'lib/libXbSymbolDatabase.c', *sorted((DB / 'lib').glob('manual_*.h'))]:
    derive |= set(re.findall(r'xref_database\[XREF_(\w+)\]\s*=\s*XREF_ADDR_DERIVE', src.read_text()))

# ---------------------------------------------------------------- build revision list
revisions = []   # dicts: table, symbol, xref, kind, version, detect, xrefs, pairs, sections
for table, lib_names, secs in TABLES:
    build = max((libs[l] for l in lib_names if l in libs), default=None)
    if build is None: continue
    symtab = parse_table(DB / f'OOVPADatabase/{table}_OOVPA.c')
    for inl in sorted((DB / f'OOVPADatabase/{table}').glob('*.inl')):
        for name, version, detect, xrefs, pairs in parse_inl(inl):
            if version > build: continue
            # Map the signature's struct name to its table entry: the longest registered
            # base name that prefixes it and lists this version.
            cands = [(b, e) for b, es in symtab.items() if name.startswith(b) for e in es
                     if version in e[2]]
            if not cands: continue
            b, (xref, kind, _, manual) = max(cands, key=lambda c: len(c[0]))
            if manual: continue
            revisions.append(dict(table=table, symbol=xref, kind=kind, version=version,
                                  detect=detect, xrefs=xrefs, pairs=sorted(pairs), sections=secs))

# XRefs that no signature defines are set by the manual scans (manual_*.h), which are not
# reimplemented: the device pointer, the render-state slots, member offsets, a few internal
# functions. Treat them as derived: the first match whose other bytes all check sets them,
# and every later use must agree (validated after resolution). Kernel exports the title
# does not import stay unresolved.
defined = {r['symbol'] for r in revisions}
manual_derive = {x for r in revisions for _, x in r['xrefs']
                 if x not in defined and not x.startswith('KT_')} - derive
derive |= manual_derive
# Newest revision first, so a symbol resolves with the revision closest to the title's build
# (an older one can match a few bytes off). The LTCG table comes first: its version numbers
# are a separate series, and the title links D3D8LTCG.
revisions.sort(key=lambda r: (r['table'] != 'D3D8LTCG', -r['version']))

# ---------------------------------------------------------------- raw byte matching
def byte_matches(rev):
    """Start VAs in the revision's sections where all (offset, byte) pairs match."""
    pairs = rev['pairs']
    if not pairs: return []
    lo = pairs[0][0]; hi = pairs[-1][0]
    xslots = {o + k for o, _ in rev['xrefs'] for k in range(4)}
    want = dict(pairs)
    pat = b''.join(re.escape(bytes([want[o]])) if o in want else b'.' for o in range(lo, hi + 1))
    rx = re.compile(b'(?=' + pat + b')', re.S)
    out = []
    for sname in rev['sections']:
        s = sections.get(sname)
        if not s: continue
        buf = data[s['raw']: s['raw'] + s['size']]
        for m in rx.finditer(buf):
            start = m.start() - lo
            if start >= 0 and start + max([hi] + [o + 3 for o, _ in rev['xrefs']]) < len(buf):
                out.append(s['va'] + start)
    return out

def dword_at(va):
    s = sections[sec_of(va)]
    return u32(s['raw'] + va - s['va'])

print(f'libraries in XBE: {libs}', file=sys.stderr)
print(f'{len(revisions)} signature revisions apply; matching bytes...', file=sys.stderr)
for rev in revisions:
    rev['raw'] = byte_matches(rev)

# ---------------------------------------------------------------- xref resolution
xdb = {x: 'derive' for x in derive}       # xref -> address | 'derive'
for k in kernel_imports:
    if k['name']:
        xdb[('KT_FUNC_' if k['kind'] == 'function' else 'KT_VAR__') + k['name']] = k['thunk_va']
found = {}                                 # symbol xref -> {address, table, version, ...}
ambiguous = {}
claimed = {}                               # function address -> symbol (one name per address)
derived_at = {}                            # address -> manually derived variable holding it
collisions = []
defer = True    # an older revision waits while a newer one of the same symbol waits on an xref
pass_no = 0
while pass_no < 100:
    pass_no += 1
    progress = False; waiting = set()
    for rev in revisions:
        sym = rev['symbol']
        if sym in found or not rev['raw']: continue
        if defer and sym in waiting: continue
        if any(x not in xdb for _, x in rev['xrefs']):            # unresolved dependency
            waiting.add(sym); continue
        hits = []
        for va in rev['raw']:
            ok = True; derived = {}
            for off, x in rev['xrefs']:
                v = dword_at(va + off)
                if xdb[x] == 'derive':
                    # A call/jmp slot derives its PC-relative target, a data slot its value.
                    v = (va + off + 4 + v) & 0xffffffff if dword_at(va + off - 1) & 0xff in (0xE8, 0xE9) else v
                    # Two manually derived variables cannot share an address.
                    if x in manual_derive and v >= 0x10000 and derived_at.get(v, x) != x:
                        ok = False; break
                    derived[x] = v
                elif not (v == xdb[x] or (va + off + 4 + v) & 0xffffffff == xdb[x]):
                    ok = False; break
            if ok: hits.append((va, derived))
        if not hits: continue
        if rev['detect']:
            if len(hits) < rev['detect']: continue
            hits = [hits[rev['detect'] - 1]]
        addrs = sorted({va for va, _ in hits})
        if len(addrs) > 1:
            ambiguous.setdefault(sym, set()).update(addrs); continue
        va, derived = hits[0]
        if rev['kind'] not in ('VAR',) and va in claimed:
            # Another symbol, from a higher-priority revision, already names this address.
            c = dict(symbol=sym, va=va, table=rev['table'], revision=rev['version'], kept=claimed[va])
            if c not in collisions: collisions.append(c)
            continue
        found[sym] = dict(symbol=sym, va=va, section=sec_of(va), table=rev['table'],
                          kind=rev['kind'], revision=rev['version'], pass_no=pass_no)
        if rev['kind'] != 'VAR': claimed[va] = sym
        xdb[sym] = va
        for x, v in derived.items():
            if xdb.get(x) == 'derive':
                xdb[x] = v
                if x in manual_derive and v >= 0x10000: derived_at[v] = x
                found.setdefault(x, dict(symbol=x, va=v, section=sec_of(v), table=rev['table'],
                                         kind='derived variable', revision=rev['version'],
                                         pass_no=pass_no, derived_from=sym))
        progress = True
    if not progress:
        if not defer: break
        defer = False          # last resort: let older revisions resolve what newer ones cannot
    else:
        defer = True
for s in found: ambiguous.pop(s, None)

# Validation: re-check every resolved function's xrefs against the final database. A derived
# value set by one signature and contradicted by another shows up here.
conflicts = []
for rev in revisions:
    f = found.get(rev['symbol'])
    if not f or f['revision'] != rev['version'] or f['table'] != rev['table'] or f['kind'] == 'derived variable':
        continue
    for off, x in rev['xrefs']:
        want = xdb.get(x)
        if not isinstance(want, int): continue
        v = dword_at(f['va'] + off)
        if not (v == want or (f['va'] + off + 4 + v) & 0xffffffff == want):
            conflicts.append(dict(symbol=rev['symbol'], va=f['va'], xref=x, expected=want, found=v))
for f in found.values():
    if f.get('derived_from') and f['symbol'] in manual_derive: f['manual_derive'] = True

# ---------------------------------------------------------------- output
fmap = ROOT / 'function-map/functions.json'
entries = {}
if fmap.exists():
    entries = {f['va']: f for f in json.loads(fmap.read_text())['functions']}
funcs = [f for f in found.values() if f['kind'] != 'derived variable' and f['kind'] != 'VAR']
starts = sorted(entries)
import bisect
for f in found.values():
    if f['kind'] in ('derived variable', 'VAR'): continue
    i = bisect.bisect_right(starts, f['va']) - 1
    prev = starts[i] if i >= 0 else None
    if f['va'] in entries: f['map'] = 'entry'
    elif prev is not None and f['va'] - prev <= 8 and f['va'] < prev + entries[prev]['estimated_size']:
        # A few bytes into a known entry: an older revision matching at a shifted position.
        f['map'] = 'shifted'; f['map_entry'] = prev
    else: f['map'] = 'new'
OUT.write_text(json.dumps({
    'source': 'XbSymbolDatabase (OOVPA signatures), parsed by tools/match_xdk.py',
    'xbe_libraries': libs, 'kernel_imports': kernel_imports, 'revisions_tried': len(revisions), 'passes': pass_no,
    'symbols': sorted(found.values(), key=lambda f: f['va']),
    'xref_conflicts': conflicts,
    'address_collisions': collisions,
    'ambiguous': {k: dict(count=len(v), first=sorted(v)[:16]) for k, v in sorted(ambiguous.items())}}, indent=1) + '\n')

by = defaultdict(lambda: defaultdict(int))
for f in found.values():
    by[f['table']][f['section']] += 1
from collections import Counter
print(f'resolved {len(found)} symbols in {pass_no} passes ({len(ambiguous)} ambiguous); '
      f'functions vs function map: {dict(Counter(f.get("map") for f in funcs))}; '
      f'kernel imports named: {sum(1 for k in kernel_imports if k["name"])}/{len(kernel_imports)}')
print(f'xref conflicts after resolution: {len(conflicts)}; address collisions rejected: {len(collisions)}')
for t, d in by.items(): print(f'  {t:9} ' + ', '.join(f'{s}: {n}' for s, n in sorted(d.items(), key=str)))
