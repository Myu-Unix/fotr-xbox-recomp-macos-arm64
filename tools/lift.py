#!/usr/bin/env python3
"""Lift functions of Default.xbe from x86 to C (static recompilation, milestone 4).

    .venv/bin/python tools/lift.py 0x79E60 0x7A250 -o build/recomp/lifted.c
    .venv/bin/python tools/lift.py --names strlen _allmul -o build/recomp/lifted.c
    .venv/bin/python tools/lift.py --closure --names sqrt -o build/recomp/lifted.c   # with its callees
    .venv/bin/python tools/lift.py --census          # what the lifter cannot translate yet, program-wide

Each function becomes `void f_XXXXXXXX(Cpu *c)` operating on the guest state and guest memory of
runtime/x86.h. Control flow inside a function is gotos to labels named by guest address; `ret N` pops the
return address and N bytes; calls push the guest return address and call the callee's C function (or
guest_call() when the callee is not lifted in this unit). Jump tables come from function-map/functions.json;
an indirect jmp without a known table dispatches over every label of the function. Instructions it cannot
translate become x86_fault() calls and are listed on stderr. x87 instructions operate on the register stack of
runtime/x87.h; SSE and MMX instructions on the xmm/mm registers of runtime/simd.h. The few functions that pass
flags across a call or return (CRT math) are found by analysis and pass them through Cpu.fl. The output ends with g_lifted, the unit's functions by address, for guest_call().

The output is a translation of the game's code: it goes under build/ (git-ignored), never in git. The Makefile drives it.
Needs capstone (run with .venv/bin/python).
"""
import argparse, collections, json, struct, sys
from pathlib import Path
from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET
from capstone.x86 import X86_OP_REG, X86_OP_IMM, X86_OP_MEM
from capstone import x86_const as XC

ROOT = Path(__file__).resolve().parent.parent
data = (ROOT / 'unpackedISO/Default.xbe').read_bytes()
u32 = lambda o: struct.unpack_from('<I', data, o)[0]
BASE = u32(0x104)
SECTIONS = []
for i in range(u32(0x11c)):
    flags, va, vsize, raw, rawsize, name_va = struct.unpack_from('<6I', data, u32(0x120) - BASE + i * 56)
    SECTIONS.append((va, min(vsize, rawsize), raw, bool(flags & 4)))

def file_off(va):
    for sva, size, raw, _ in SECTIONS:
        if sva <= va < sva + size: return raw + va - sva
    return None

FMAP = json.loads((ROOT / 'function-map/functions.json').read_text())
FUNCS = {f['va']: f for f in FMAP['functions']}
JUMP_TABLES = {jt['jump_va']: jt['targets'] for f in FMAP['functions'] for jt in f['jump_tables']}
NORETURN = {f['va'] for f in FMAP['functions'] if f['noreturn']}

NAMES = {}
SETJMP = ('_setjmp3', '_setjmp')     # calls that a guest longjmp returns to (runtime/x86.h, guest_setjmp_record)
for s in json.loads((ROOT / 'function-map/library-symbols.json').read_text())['symbols']:
    if s['va'] in FUNCS: NAMES[s['va']] = s['symbol']
for s in json.loads((ROOT / 'symbols/manual.json').read_text())['symbols']:
    NAMES.setdefault(int(s['va'], 16), s['symbol'])

md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True

class Unsupported(Exception): pass

def decode_at(va):
    off = file_off(va)
    if off is None: return None
    return next(md.disasm(data[off:off + 16], va), None)

# ---------------------------------------------------------------- function decoding

def decode_function(entry):
    """Instructions reachable from entry without leaving the function: {va: insn}."""
    insns, work = {}, [entry]
    while work:
        va = work.pop()
        while va not in insns:
            ins = decode_at(va)
            if ins is None: raise Unsupported(f'undecodable at 0x{va:X}')
            insns[va] = ins
            m, nxt = ins.mnemonic, va + ins.size
            if ins.group(CS_GRP_RET) or m in ('int3', 'hlt', 'ud2', 'iretd'): break
            if m == 'jmp':
                op = ins.operands[0]
                if op.type == X86_OP_IMM:
                    t = op.imm & 0xffffffff
                    if t in FUNCS and t != entry: break          # tail call
                    va = t; continue
                work.extend(JUMP_TABLES.get(va, [])); break
            if ins.group(CS_GRP_JUMP):                          # jcc, loop, jecxz
                work.append(ins.operands[0].imm & 0xffffffff)
            elif ins.group(CS_GRP_CALL):
                op = ins.operands[0]
                if op.type == X86_OP_IMM and (op.imm & 0xffffffff) in NORETURN: break
            va = nxt
    # overlapping instructions cannot be expressed as one C statement each
    end = 0
    for va in sorted(insns):
        if va < end: raise Unsupported(f'overlapping instructions at 0x{va:X}')
        end = va + insns[va].size
    return insns

# ---------------------------------------------------------------- operands

REG32 = {'eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi'}
REG16 = {r[1:]: r for r in REG32}
REG8L = {'al': 'eax', 'cl': 'ecx', 'dl': 'edx', 'bl': 'ebx'}
REG8H = {'ah': 'eax', 'ch': 'ecx', 'dh': 'edx', 'bh': 'ebx'}
UT = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t', 8: 'uint64_t'}
MASK = {1: 0xff, 2: 0xffff, 4: 0xffffffff}

def reg_read(name):
    if name in REG32: return f'c->{name}'
    if name in REG16: return f'(uint16_t)c->{REG16[name]}'
    if name in REG8L: return f'(uint8_t)c->{REG8L[name]}'
    if name in REG8H: return f'(uint8_t)(c->{REG8H[name]} >> 8)'
    raise Unsupported(f'register {name}')

def reg_write(name, v):
    if name in REG32: return f'c->{name} = {v};'
    if name in REG16: return f'SET_LO16(c->{REG16[name]}, {v});'
    if name in REG8L: return f'SET_LO8(c->{REG8L[name]}, {v});'
    if name in REG8H: return f'SET_HI8(c->{REG8H[name]}, {v});'
    raise Unsupported(f'register {name}')

def addr(ins, op):
    m = op.mem
    parts = []
    if m.base: parts.append(reg_read(ins.reg_name(m.base)))
    if m.index:
        r = reg_read(ins.reg_name(m.index))
        parts.append(r if m.scale == 1 else f'{r} * {m.scale}')
    if m.disp or not parts: parts.append(f'0x{m.disp & 0xffffffff:X}u')
    seg = ins.reg_name(m.segment) if m.segment else None
    if seg == 'fs': parts.insert(0, 'c->fs_base')
    elif seg not in (None, 'ds', 'ss', 'es', 'cs'): raise Unsupported(f'segment {seg}')
    return '(uint32_t)(' + ' + '.join(parts) + ')'

def rd(ins, op, size=None):
    size = size or op.size
    if op.type == X86_OP_REG: return reg_read(ins.reg_name(op.reg))
    if op.type == X86_OP_IMM: return f'0x{op.imm & MASK[size]:X}u'
    if op.type == X86_OP_MEM: return f'R{size * 8}({addr(ins, op)})'
    raise Unsupported('operand')

def wr(ins, op, v):
    if op.type == X86_OP_REG: return reg_write(ins.reg_name(op.reg), v)
    if op.type == X86_OP_MEM: return f'W{op.size * 8}({addr(ins, op)}, {v});'
    raise Unsupported('write to immediate')

# ---------------------------------------------------------------- instructions

CC = {'o': 'f.of', 'no': '!f.of', 'b': 'f.cf', 'ae': '!f.cf', 'e': 'f.zf', 'ne': '!f.zf',
      'be': 'f.cf | f.zf', 'a': '!f.cf && !f.zf', 's': 'f.sf', 'ns': '!f.sf',
      'p': 'parity(f.pb)', 'np': '!parity(f.pb)', 'l': 'f.sf != f.of', 'ge': 'f.sf == f.of',
      'le': 'f.zf || f.sf != f.of', 'g': '!f.zf && f.sf == f.of'}
CC_ALIAS = {'c': 'b', 'nc': 'ae', 'nae': 'b', 'nb': 'ae', 'z': 'e', 'nz': 'ne', 'na': 'be', 'nbe': 'a',
            'pe': 'p', 'po': 'np', 'nge': 'l', 'nl': 'ge', 'ng': 'le', 'nle': 'g'}

def cond(cc):
    return CC[CC_ALIAS.get(cc, cc)]

BINOPS = {'add': 'add', 'adc': 'adc', 'sub': 'sub', 'sbb': 'sbb', 'cmp': 'sub'}
LOGIC = {'and': '&', 'or': '|', 'xor': '^', 'test': '&'}
SHIFTS = {'shl', 'sal', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr'}
STRING = {'movs', 'stos', 'lods', 'scas', 'cmps'}
STR_SIZE = {'b': 1, 'w': 2, 'd': 4}

# ---------------------------------------------------------------- x87
# Decoded from the opcode bytes (D8-DF and the ModRM reg field), as tabulated in the Intel SDM, rather than
# from capstone's mnemonics: one table covers every form, including the reversed fsub/fdiv register forms.

PREFIXES = {0x9B, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0, 0xF2, 0xF3}

def x87_opcode(ins):
    """(opcode, modrm) for an x87 instruction (an fwait prefix included), else None."""
    b = bytes(ins.bytes); i = 0
    while i < len(b) - 1 and b[i] in PREFIXES: i += 1
    return (b[i], b[i + 1]) if 0xD8 <= b[i] <= 0xDF and i + 1 < len(b) else None

def x87_arith(reg, d, s):
    """D8-form arithmetic, reg 0-7 except the compares: the new value of destination d."""
    return {0: f'{d} + {s}', 1: f'{d} * {s}', 4: f'{d} - {s}', 5: f'{s} - {d}', 6: f'{d} / {s}', 7: f'{s} / {d}'}[reg]

X87_CONST = {0xE8: '1.0', 0xE9: 'M_LN10 / M_LN2', 0xEA: 'M_LOG2E', 0xEB: 'M_PI', 0xEC: 'M_LN2 / M_LN10',
             0xED: 'M_LN2', 0xEE: '0.0'}
X87_ONE = {0xE0: 'ST(0) = -ST(0);', 0xE1: 'ST(0) = fabs(ST(0));', 0xE4: 'fcom(c, ST(0), 0.0);',
           0xE5: 'fxam(c, ST(0));', 0xF0: 'f2xm1_(c);', 0xF1: 'fyl2x_(c);', 0xF2: 'fptan_(c);', 0xF3: 'fpatan_(c);',
           0xF4: 'fxtract_(c);', 0xF5: 'fprem1_(c);', 0xF6: 'c->ftop = (c->ftop - 1) & 7;',
           0xF7: 'c->ftop = (c->ftop + 1) & 7;', 0xF8: 'fprem_(c);', 0xF9: 'fyl2xp1_(c);', 0xFA: 'ST(0) = sqrt(ST(0));',
           0xFB: 'fsincos_(c);', 0xFC: 'frndint_(c);', 0xFD: 'fscale_(c);', 0xFE: 'fsin_(c);', 0xFF: 'fcos_(c);',
           0xD0: ''}
FCMOV = {(0xDA, 0): 'f.cf', (0xDA, 1): 'f.zf', (0xDA, 2): 'f.cf || f.zf', (0xDA, 3): 'parity(f.pb)',
         (0xDB, 0): '!f.cf', (0xDB, 1): '!f.zf', (0xDB, 2): '!f.cf && !f.zf', (0xDB, 3): '!parity(f.pb)'}

def lift_x87(ins, op, modrm):
    reg, i = (modrm >> 3) & 7, modrm & 7
    if modrm < 0xC0:                                    # memory operand
        a = addr(ins, next(o for o in ins.operands if o.type == X86_OP_MEM))
        if op in (0xD8, 0xDC, 0xDA, 0xDE):              # arithmetic with m32/m64 real, m32/m16 integer
            src = {0xD8: f'RF32({a})', 0xDC: f'RF64({a})', 0xDA: f'(double)(int32_t)R32({a})',
                   0xDE: f'(double)(int16_t)R16({a})'}[op]
            if reg in (2, 3): return f'fcom(c, ST(0), {src});' + (' FPOP(c);' if reg == 3 else '')
            return f'ST(0) = {x87_arith(reg, "ST(0)", src)};'
        t = {(0xD9, 0): f'FPUSH(c, RF32({a}));', (0xD9, 2): f'WF32({a}, ST(0));',
             (0xD9, 3): f'WF32({a}, ST(0)); FPOP(c);', (0xD9, 4): f'fldenv(c, {a});', (0xD9, 5): f'c->fcw = R16({a});',
             (0xD9, 6): f'fnstenv(c, {a});', (0xD9, 7): f'W16({a}, c->fcw);',
             (0xDD, 0): f'FPUSH(c, RF64({a}));', (0xDD, 2): f'WF64({a}, ST(0));',
             (0xDD, 3): f'WF64({a}, ST(0)); FPOP(c);', (0xDD, 4): f'frstor(c, {a});', (0xDD, 6): f'fnsave(c, {a});',
             (0xDD, 7): f'W16({a}, FSW(c));',
             (0xDB, 0): f'FPUSH(c, (double)(int32_t)R32({a}));', (0xDB, 2): f'W32({a}, fist32(c, ST(0)));',
             (0xDB, 3): f'W32({a}, fist32(c, ST(0))); FPOP(c);', (0xDB, 5): f'FPUSH(c, RF80({a}));',
             (0xDB, 7): f'WF80({a}, ST(0)); FPOP(c);',
             (0xDF, 0): f'FPUSH(c, (double)(int16_t)R16({a}));', (0xDF, 2): f'W16({a}, fist16(c, ST(0)));',
             (0xDF, 3): f'W16({a}, fist16(c, ST(0))); FPOP(c);', (0xDF, 5): f'FPUSH(c, (double)(int64_t)R64({a}));',
             (0xDF, 7): f'W64({a}, fist64(c, ST(0))); FPOP(c);'}.get((op, reg))
        if t is None: raise Unsupported(f'x87 {ins.mnemonic} m')
        return t
    # register forms
    if op == 0xD8:
        if reg in (2, 3): return f'fcom(c, ST(0), ST({i}));' + (' FPOP(c);' if reg == 3 else '')
        return f'ST(0) = {x87_arith(reg, "ST(0)", f"ST({i})")};'
    if op in (0xDC, 0xDE):                              # destination ST(i); sub/subr and div/divr swapped
        if modrm == 0xD9 and op == 0xDE: return 'fcom(c, ST(0), ST(1)); FPOP(c); FPOP(c);'    # fcompp
        if reg in (2, 3):                               # undocumented fcom/fcomp aliases
            return f'fcom(c, ST(0), ST({i}));' + (' FPOP(c);' if reg == 3 or op == 0xDE else '')
        r = {4: 5, 5: 4, 6: 7, 7: 6}.get(reg, reg)
        return f'ST({i}) = {x87_arith(r, f"ST({i})", "ST(0)")};' + (' FPOP(c);' if op == 0xDE else '')
    if op == 0xD9:
        if reg == 0: return f'FPUSH(c, ST({i}));'
        if reg == 1: return f'FXCH(c, {i});'
        if reg == 3: return f'ST({i}) = ST(0); FPOP(c);'          # undocumented fstp1
        if modrm in X87_CONST: return f'FPUSH(c, {X87_CONST[modrm]});'
        if modrm in X87_ONE: return X87_ONE[modrm]
    if op in (0xDA, 0xDB) and reg < 4: return f'if ({FCMOV[op, reg]}) ST(0) = ST({i});'
    if op == 0xDA and modrm == 0xE9: return 'fcom(c, ST(0), ST(1)); FPOP(c); FPOP(c);'   # fucompp
    if op == 0xDB:
        if modrm == 0xE2: return 'c->fsw &= 0x7F00u;'                           # fnclex
        if modrm == 0xE3: return 'fninit(c);'
        if reg in (5, 6): return f'fcomi(&f, ST(0), ST({i}));'                  # fucomi, fcomi
    if op == 0xDD:
        if reg == 0: return ''                                                  # ffree: tags not tracked
        if reg == 2: return f'ST({i}) = ST(0);'
        if reg == 3: return f'ST({i}) = ST(0); FPOP(c);'
        if reg in (4, 5): return f'fcom(c, ST(0), ST({i}));' + (' FPOP(c);' if reg == 5 else '')
    if op == 0xDF:
        if modrm == 0xE0: return 'SET_LO16(c->eax, FSW(c));'                    # fnstsw ax
        if reg == 0: return 'FPOP(c);'                                          # ffreep
        if reg in (5, 6): return f'fcomi(&f, ST(0), ST({i})); FPOP(c);'         # fucomip, fcomip
    raise Unsupported(f'x87 {ins.mnemonic} {ins.op_str}')

# ---------------------------------------------------------------- SSE and MMX
# Pentium III: SSE1 and MMX (with the SSE integer extensions pavgb/pshufw), no SSE2. Semantics in runtime/simd.h.
# Lanes of an xmm register are c->xmm[n].f/.u/.q; mm registers are c->mm[n] (uint64_t).

PS_OPS = {'addps': 'ps_add', 'subps': 'ps_sub', 'mulps': 'ps_mul', 'minps': 'ps_min', 'maxps': 'ps_max',
          'xorps': 'ps_xor', 'unpcklps': 'ps_unpcklo', 'unpckhps': 'ps_unpckhi'}
MMX_OPS = {'paddb', 'paddw', 'paddd', 'psubb', 'psubw', 'psubd', 'pmullw', 'pmaddwd', 'pavgb', 'pcmpeqb', 'pcmpeqw',
           'pcmpgtb', 'pcmpgtw', 'pcmpgtd', 'punpcklbw', 'punpckhbw', 'punpcklwd', 'punpckhwd', 'punpckldq',
           'punpckhdq', 'packuswb', 'packssdw', 'pand', 'pandn', 'por', 'pxor',
           'psllw', 'pslld', 'psllq', 'psrlw', 'psrld', 'psrlq', 'psraw', 'psrad'}
SIMD = set(PS_OPS) | MMX_OPS | {'movaps', 'movups', 'movntps', 'movss', 'movhps', 'movlps', 'movlhps', 'movhlps',
                                'shufps', 'sqrtss', 'rsqrtss', 'cvtss2si', 'cvttss2si', 'cvtps2pi', 'cvttps2pi',
                                'cvtpi2ps', 'movd', 'movq', 'movntq', 'pshufw', 'emms'}

def vreg(ins, op, kind):
    """Index of an xmm ('xmm') or mm ('mm') register operand, else None."""
    if op.type != X86_OP_REG: return None
    name = ins.reg_name(op.reg)
    if kind == 'xmm' and name.startswith('xmm'): return int(name[3:])
    if kind == 'mm' and name.startswith('mm'): return int(name[2:])
    return None

def lift_simd(ins, m):
    ops = ins.operands
    X = lambda op: vreg(ins, op, 'xmm')
    M = lambda op: vreg(ins, op, 'mm')
    mem = lambda op: op.type == X86_OP_MEM
    def xsrc(op):                                     # a whole xmm operand
        return f'c->xmm[{X(op)}]' if X(op) is not None else f'RX({addr(ins, op)})'
    def fsrc(op):                                     # a scalar single: low lane or m32
        return f'c->xmm[{X(op)}].f[0]' if X(op) is not None else f'RFS({addr(ins, op)})'
    def qsrc(op):                                     # 64 bits: mm register, low half of xmm, m64 or imm
        if M(op) is not None: return f'c->mm[{M(op)}]'
        if X(op) is not None: return f'c->xmm[{X(op)}].q[0]'
        if mem(op): return f'R64({addr(ins, op)})'
        if op.type == X86_OP_IMM: return f'0x{op.imm & 0xff:X}ull'
        raise Unsupported(f'{m} operand')
    d = ops[0] if ops else None
    if m == 'emms': return ''                         # MMX registers are not aliased onto the x87 stack here
    if m in ('movaps', 'movups', 'movntps'):
        if X(d) is not None: return f'c->xmm[{X(d)}] = {xsrc(ops[1])};'
        return f'WX({addr(ins, d)}, c->xmm[{X(ops[1])}]);'
    if m == 'movss':
        if X(d) is not None and X(ops[1]) is not None: return f'c->xmm[{X(d)}].u[0] = c->xmm[{X(ops[1])}].u[0];'
        if X(d) is not None: return f'c->xmm[{X(d)}] = (Xmm){{.u = {{R32({addr(ins, ops[1])}), 0, 0, 0}}}};'
        return f'W32({addr(ins, d)}, c->xmm[{X(ops[1])}].u[0]);'
    if m in ('movhps', 'movlps'):
        h = 1 if m == 'movhps' else 0
        if X(d) is not None: return f'c->xmm[{X(d)}].q[{h}] = R64({addr(ins, ops[1])});'
        return f'W64({addr(ins, d)}, c->xmm[{X(ops[1])}].q[{h}]);'
    if m == 'movlhps': return f'c->xmm[{X(d)}].q[1] = c->xmm[{X(ops[1])}].q[0];'
    if m == 'movhlps': return f'c->xmm[{X(d)}].q[0] = c->xmm[{X(ops[1])}].q[1];'
    if m in PS_OPS: return f'c->xmm[{X(d)}] = {PS_OPS[m]}(c->xmm[{X(d)}], {xsrc(ops[1])});'
    if m == 'shufps':
        return f'c->xmm[{X(d)}] = ps_shuf(c->xmm[{X(d)}], {xsrc(ops[1])}, 0x{ops[2].imm & 0xff:X});'
    if m == 'sqrtss': return f'c->xmm[{X(d)}].f[0] = sqrtf({fsrc(ops[1])});'
    if m == 'rsqrtss': return f'c->xmm[{X(d)}].f[0] = 1.0f / sqrtf({fsrc(ops[1])});'
    if m in ('cvtss2si', 'cvttss2si'):
        return wr(ins, d, f'sse_f2i({fsrc(ops[1])}, {int(m == "cvttss2si")})')
    if m in ('cvtps2pi', 'cvttps2pi'):
        return f'c->mm[{M(d)}] = cvtps2pi({qsrc(ops[1])}, {int(m == "cvttps2pi")});'
    if m == 'cvtpi2ps': return f'c->xmm[{X(d)}] = cvtpi2ps(c->xmm[{X(d)}], {qsrc(ops[1])});'
    # ---- MMX: an xmm operand here would be SSE2, which the Pentium III does not have
    if any(X(o) is not None for o in ops): raise Unsupported(f'{m} xmm (SSE2)')
    if m == 'movd':
        if M(d) is not None: return f'c->mm[{M(d)}] = (uint64_t){rd(ins, ops[1], 4)};'
        return wr(ins, d, f'(uint32_t)c->mm[{M(ops[1])}]')
    if m in ('movq', 'movntq'):
        if M(d) is not None: return f'c->mm[{M(d)}] = {qsrc(ops[1])};'
        return f'W64({addr(ins, d)}, c->mm[{M(ops[1])}]);'
    if m == 'pshufw': return f'c->mm[{M(d)}] = pshufw({qsrc(ops[1])}, 0x{ops[2].imm & 0xff:X});'
    if m in MMX_OPS: return f'c->mm[{M(d)}] = {m}(c->mm[{M(d)}], {qsrc(ops[1])});'
    raise Unsupported(m)

# ---------------------------------------------------------------- flags across calls
# Compiled code treats flags as dead across calls and returns, and the lifter keeps them in a local per function.
# The C runtime's hand-written x87 math does not: `call _fload_withFB; je ...` tests the ZF the callee set, and
# `_sqrt_body` is entered with that ZF still live. Such functions are found here: flags-in (a flag is read on some
# path from the entry before being written) and flags-out (some caller reads a flag after the call before writing
# it). Lifted code passes the flags through Cpu.fl only around those calls.

FLAG_NAMES = ('CF', 'ZF', 'SF', 'OF', 'PF')
ALL_FLAGS = frozenset(FLAG_NAMES)
F_TEST = {n: getattr(XC, f'X86_EFLAGS_TEST_{n}') for n in FLAG_NAMES}
F_WRITE = {n: sum(getattr(XC, f'X86_EFLAGS_{k}_{n}', 0) for k in ('MODIFY', 'RESET', 'SET', 'UNDEFINED'))
           for n in FLAG_NAMES}

def flag_use(ins):
    """(flags read, flags written) by one instruction. A call writes them all (callees clobber flags)."""
    x = x87_opcode(ins)
    if x:                         # capstone reports FPU flags for these; only fcmov/fcomi touch EFLAGS
        op, modrm = x
        if modrm >= 0xC0 and op in (0xDA, 0xDB) and (modrm >> 3) & 7 < 4: return ALL_FLAGS, frozenset()
        if modrm >= 0xC0 and op in (0xDB, 0xDF) and (modrm >> 3) & 7 in (5, 6): return frozenset(), ALL_FLAGS
        return frozenset(), frozenset()
    if ins.group(CS_GRP_CALL): return frozenset(), ALL_FLAGS
    e = ins.eflags
    if ins.mnemonic.startswith('pushf'): return ALL_FLAGS, frozenset()
    if ins.mnemonic == 'test': return frozenset(), ALL_FLAGS   # capstone 5 reports none for `test [mem], reg`
    return (frozenset(n for n in FLAG_NAMES if e & F_TEST[n]), frozenset(n for n in FLAG_NAMES if e & F_WRITE[n]))

_decoded = {}
def decoded(va):
    if va not in _decoded:
        try: _decoded[va] = decode_function(va)
        except Unsupported: _decoded[va] = None
    return _decoded[va]

def flags_read_from(entry, start, at_ret, at_tail):
    """Does some path from `start` inside function `entry` read a flag before writing it? Reaching a return
    counts as a read if at_ret(); a tail jump to t counts if at_tail(t)."""
    insns = decoded(entry)
    work, seen = [(start, frozenset())], set()
    while work:
        va, written = work.pop()
        while (va, written) not in seen and va in insns:
            seen.add((va, written))
            ins = insns[va]
            r, w = flag_use(ins)
            if r - written: return True
            if (ins.group(CS_GRP_CALL) and ins.operands[0].type == X86_OP_IMM
                    and flags_in(ins.operands[0].imm & 0xffffffff) and ALL_FLAGS - written): return True
            written |= w
            if written == ALL_FLAGS: break
            m, nxt = ins.mnemonic, va + ins.size
            if ins.group(CS_GRP_RET):
                if at_ret(): return True
                break
            if m in ('int3', 'hlt', 'ud2', 'iretd'): break
            if m == 'jmp':
                op = ins.operands[0]
                if op.type != X86_OP_IMM:
                    work.extend((t, written) for t in JUMP_TABLES.get(va, [])); break
                t = op.imm & 0xffffffff
                if t in FUNCS and t != entry:
                    if at_tail(t): return True
                    break
                va = t; continue
            if ins.group(CS_GRP_JUMP): work.append((ins.operands[0].imm & 0xffffffff, written))
            elif ins.group(CS_GRP_CALL):
                op = ins.operands[0]
                if op.type == X86_OP_IMM and (op.imm & 0xffffffff) in NORETURN: break
            va = nxt
    return False

TAIL_CALLERS = collections.defaultdict(set)
for _f in FMAP['functions']:
    for _t in _f['tail_targets']: TAIL_CALLERS[_t].add(_f['va'])

_flags_in, _flags_out = {}, {}
def flags_in(va):
    if va not in _flags_in:
        _flags_in[va] = False                     # cycle guard
        _flags_in[va] = decoded(va) is not None and flags_read_from(va, va, lambda: False, flags_in)
    return _flags_in[va]

def flags_out(va):
    if va not in _flags_out:
        _flags_out[va] = False
        res = any(flags_out(f) for f in TAIL_CALLERS.get(va, ()))
        for f in ([] if res else FUNCS.get(va, {}).get('callers', [])):
            insns = decoded(f)
            if insns is None: continue
            for ins in insns.values():
                if (ins.group(CS_GRP_CALL) and ins.operands[0].type == X86_OP_IMM
                        and ins.operands[0].imm & 0xffffffff == va
                        and flags_read_from(f, ins.address + ins.size, lambda f=f: flags_out(f), flags_in)):
                    res = True; break
            if res: break
        _flags_out[va] = res
    return _flags_out[va]

class Lifter:
    def __init__(self, entry, unit):
        self.entry, self.unit = entry, unit
        self.insns = decode_function(entry)
        self.labels = {entry}
        for va, ins in self.insns.items():
            if ins.group(CS_GRP_JUMP) and ins.operands[0].type == X86_OP_IMM:
                t = ins.operands[0].imm & 0xffffffff
                if t in self.insns: self.labels.add(t)
            self.labels.update(t for t in JUMP_TABLES.get(va, []) if t in self.insns)
        self.unsupported = []

    def fn(self, va):
        return f'f_{va:08X}'

    def call(self, target_expr, const=None):
        s = f'{self.fn(const)}(c);' if const is not None and const in self.unit else f'guest_call(c, {target_expr});'
        if const is not None:
            if flags_in(const): s = 'c->fl = f; ' + s
            if flags_out(const): s += ' f = c->fl;'
        return s

    def jump_to(self, t):
        if t in self.insns:
            cur = self.ins_cur.address
            if t <= cur:                                      # a loop's back edge
                kind = self.loop_kind(t, cur)
                if kind: return f'{{ {kind}(); goto L_{t:08X}; }}'
            return f'goto L_{t:08X};'
        return '{ ' + self.call(f'0x{t:X}u', t) + ' return; }'   # tail call

    def loop_kind(self, t, cur):
        """How a loop from t back to cur must see guest memory. Memory a device or another host thread writes (the
        APU's DSP clearing a mailbox word, observed at 0x1740C0) must be read again on each pass: clang would hoist
        a load out of a loop that does not store. GUEST_SPIN: the loop reads memory and writes none (a polling
        loop): a compiler barrier, and now and then the guest lock is given up. GUEST_BARRIER: the loop reads and
        writes memory: the barrier only. None: no memory read. A loop with a call is GUEST_SPIN too (the call is
        already a barrier): it may poll through the callee, as DSOUND's wait for a voice to stop does (0x17684E
        calls 0x175C73, which reads the time and the voice's flags); without a turn for the APU thread there, the
        interrupt that clears the flag never came and the wait ran into its 500 ms timeout."""
        reads = writes = False
        for va in self.insns:
            if not t <= va <= cur: continue
            ins = self.insns[va]
            m = ins.mnemonic.split()[-1]
            if ins.group(CS_GRP_CALL) or m.startswith('int'): return 'GUEST_SPIN'
            if m[:-1] in STRING and m[-1] in STR_SIZE: reads = writes = True; continue
            if m in ('push', 'pop'): writes = True
            for i, op in enumerate(ins.operands):
                if op.type != X86_OP_MEM: continue
                if m == 'lea': continue
                if i == 0 and m not in ('cmp', 'test', 'push') and not m.startswith('fld') and not m.startswith('fi'):
                    writes = True
                reads = True
        if not reads: return None
        return 'GUEST_BARRIER' if writes else 'GUEST_SPIN'

    def lift(self, ins):
        m, ops, va, nxt = ins.mnemonic, ins.operands, ins.address, ins.address + ins.size
        words = m.split()
        if words[0] == 'lock': words = words[1:]; m = ' '.join(words)   # atomicity not modelled yet
        rep = words[0] if words[0] in ('rep', 'repe', 'repne', 'repz', 'repnz') else None
        if rep: m = words[1]
        elif len(words) > 1: raise Unsupported(m)
        x = x87_opcode(ins)
        if x: return lift_x87(ins, *x)
        if m in SIMD: return lift_simd(ins, m)
        sz = ops[0].size if ops else 4
        n = sz * 8
        if m == 'nop' or m == 'fwait' or m == 'wait': return ''
        if m == 'mov': return wr(ins, ops[0], rd(ins, ops[1], ops[0].size))
        if m in ('movzx', 'movsx'):
            v = rd(ins, ops[1])
            if m == 'movsx': v = f'(int{ops[1].size * 8}_t){v}'
            return wr(ins, ops[0], f'({UT[sz]}){v}')
        if m == 'lea': return wr(ins, ops[0], f'({UT[sz]}){addr(ins, ops[1])}')
        if m in BINOPS:
            v = f'{BINOPS[m]}{n}(&f, {rd(ins, ops[0])}, {rd(ins, ops[1], sz)})'
            return f'{v};' if m == 'cmp' else self.rmw(ins, ops[0], v)
        if m in LOGIC:
            v = f'logic{n}(&f, ({UT[sz]})({rd(ins, ops[0])} {LOGIC[m]} {rd(ins, ops[1], sz)}))'
            if m == 'test': return f'{v};'
            if m == 'xor' and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg:
                return wr(ins, ops[0], f'logic{n}(&f, 0)')
            return self.rmw(ins, ops[0], v)
        if m in ('inc', 'dec', 'neg'): return self.rmw(ins, ops[0], f'{m}{n}(&f, {rd(ins, ops[0])})')
        if m == 'not': return self.rmw(ins, ops[0], f'({UT[sz]})~{rd(ins, ops[0])}')
        if m in SHIFTS:
            cnt = rd(ins, ops[1], 1) if len(ops) > 1 else '1'
            return self.rmw(ins, ops[0], f'{"shl" if m == "sal" else m}{n}(&f, {rd(ins, ops[0])}, {cnt})')
        if m in ('shld', 'shrd') and sz == 4:
            return self.rmw(ins, ops[0], f'{m}32(&f, {rd(ins, ops[0])}, {rd(ins, ops[1])}, {rd(ins, ops[2], 1)})')
        if m == 'push':
            if ops[0].type == X86_OP_REG and ins.reg_name(ops[0].reg) == 'esp':
                return 'PUSH32(c, c->esp);'
            if sz != 4 and ops[0].type != X86_OP_IMM: raise Unsupported(f'push{n}')
            return f'PUSH32(c, {rd(ins, ops[0], 4)});'
        if m == 'pop':
            if sz != 4: raise Unsupported(f'pop{n}')
            if ops[0].type == X86_OP_MEM:     # address uses esp after the pop
                return f'{{ uint32_t t = POP32(c); {wr(ins, ops[0], "t")} }}'
            return wr(ins, ops[0], 'POP32(c)')
        if m == 'leave': return 'c->esp = c->ebp; c->ebp = POP32(c);'
        if m == 'cdq': return 'c->edx = (uint32_t)((int32_t)c->eax >> 31);'
        if m == 'cwde': return 'c->eax = (uint32_t)(int16_t)c->eax;'
        if m == 'cbw': return 'SET_LO16(c->eax, (int8_t)c->eax);'
        if m == 'cwd': return 'SET_LO16(c->edx, (uint16_t)((int16_t)c->eax >> 15));'
        if m == 'xchg':
            a, b = rd(ins, ops[0]), rd(ins, ops[1])
            return f'{{ {UT[sz]} t = {a}; {wr(ins, ops[0], b)} {wr(ins, ops[1], "t")} }}'
        if m == 'xadd':
            a_, b_ = rd(ins, ops[0]), rd(ins, ops[1])
            return f'{{ {UT[sz]} o = {a_}, t = add{n}(&f, o, {b_}); {wr(ins, ops[1], "o")} {wr(ins, ops[0], "t")} }}'
        if m == 'cmpxchg':
            acc = {1: 'al', 2: 'ax', 4: 'eax'}[sz]
            return (f'{{ {UT[sz]} o = {rd(ins, ops[0])}; sub{n}(&f, {reg_read(acc)}, o); '
                    f'if (f.zf) {{ {wr(ins, ops[0], rd(ins, ops[1]))} }} else {{ {reg_write(acc, "o")} }} }}')
        if m in ('bsf', 'bsr') and sz == 4:
            v = rd(ins, ops[1]); bit = '__builtin_ctz(t)' if m == 'bsf' else '31 - __builtin_clz(t)'
            return f'{{ uint32_t t = {v}; f.zf = t == 0; if (t) {{ {wr(ins, ops[0], bit)} }} }}'
        if m in ('bt', 'bts', 'btr', 'btc'):
            if ops[0].type == X86_OP_MEM and ops[1].type != X86_OP_IMM:
                return self.bit_string(ins, m)
            k = f'({rd(ins, ops[1], 1)} & {n - 1})'
            s_ = f'f.cf = ({rd(ins, ops[0])} >> {k}) & 1;'
            if m == 'bt': return s_
            opx = {'bts': '|', 'btr': '& ~', 'btc': '^'}[m]
            return s_ + ' ' + self.rmw(ins, ops[0], f'({UT[sz]})({rd(ins, ops[0])} {opx}((uint32_t)1 << {k}))')
        if m == 'xlatb': return 'SET_LO8(c->eax, R8((uint32_t)(c->ebx + (uint8_t)c->eax)));'
        if m in ('sfence', 'lfence', 'mfence', 'prefetchnta', 'prefetcht0', 'prefetcht1', 'prefetcht2'): return ''
        if m == 'bswap': return wr(ins, ops[0], f'__builtin_bswap32({rd(ins, ops[0])})')
        if m == 'mul': return f'mul{n}(c, &f, {rd(ins, ops[0])});'
        if m == 'imul':
            if len(ops) == 1:
                if sz == 1:
                    return (f'{{ int16_t p = (int16_t)((int8_t)c->eax * (int8_t){rd(ins, ops[0])}); '
                            f'SET_LO16(c->eax, p); f.cf = f.of = p != (int8_t)p; }}')
                if sz != 4: raise Unsupported(f'imul{n} one-operand')
                return f'imul1_32(c, &f, {rd(ins, ops[0])});'
            a, b = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            return wr(ins, ops[0], f'imul{n}(&f, {rd(ins, a)}, {rd(ins, b, sz)})')
        if m in ('div', 'idiv'):
            if m == 'idiv' and sz != 4: raise Unsupported(f'idiv{n}')
            return f'{m}{n}(c, 0x{va:X}u, {rd(ins, ops[0])});'
        if m.startswith('set') and (m[3:] in CC or m[3:] in CC_ALIAS):
            return wr(ins, ops[0], f'(uint8_t)({cond(m[3:])})')
        if m.startswith('cmov') and (m[4:] in CC or m[4:] in CC_ALIAS): return f'if ({cond(m[4:])}) {wr(ins, ops[0], rd(ins, ops[1]))}'
        if m == 'clc': return 'f.cf = 0;'
        if m == 'stc': return 'f.cf = 1;'
        if m == 'cmc': return 'f.cf ^= 1;'
        if m == 'cld': return 'df = 0;'
        if m == 'std': return 'df = 1;'
        if m == 'sahf':
            return ('{ uint8_t ah = (uint8_t)(c->eax >> 8); f.cf = ah & 1; f.zf = (ah >> 6) & 1; '
                    'f.sf = (ah >> 7) & 1; f.pb = (ah & 4) ? 0 : 1; }')   # pb chosen so parity(pb) == PF
        if m == 'lahf':
            return ('SET_HI8(c->eax, (f.sf << 7) | (f.zf << 6) | (parity(f.pb) << 2) | 2 | f.cf);')
        if m[:-1] in STRING and m[-1] in STR_SIZE: return self.string_op(m[:-1], STR_SIZE[m[-1]], rep, va)
        # ---- control flow
        if m == 'jmp':
            if ops[0].type == X86_OP_IMM: return self.jump_to(ops[0].imm & 0xffffffff)
            return self.indirect_jump(ins)
        if m == 'jecxz': return f'if (c->ecx == 0) {self.jump_to(ops[0].imm & 0xffffffff)}'
        if m in ('loop', 'loope', 'loopne'):
            extra = {'loop': '', 'loope': ' && f.zf', 'loopne': ' && !f.zf'}[m]
            return f'if (--c->ecx != 0{extra}) {self.jump_to(ops[0].imm & 0xffffffff)}'
        if m.startswith('j'):
            return f'if ({cond(m[1:])}) {self.jump_to(ops[0].imm & 0xffffffff)}'
        if m == 'call':
            op = ops[0]
            if op.type == X86_OP_IMM:
                t = op.imm & 0xffffffff
                s = f'PUSH32(c, 0x{nxt:X}u); {self.call(f"0x{t:X}u", t)}'
                if NAMES.get(t) in SETJMP:                # a longjmp comes back here (runtime/x86.h)
                    s = (f'PUSH32(c, 0x{nxt:X}u); if (!setjmp(*guest_setjmp_record(c->esp, 0x{nxt:X}u))) '
                         f'{{ {self.call(f"0x{t:X}u", t)} }}')
                if t in NORETURN: s += f' x86_fault(c, 0x{va:X}u, "returned from a no-return call");'
                return s
            return f'{{ uint32_t t = {rd(ins, op)}; PUSH32(c, 0x{nxt:X}u); guest_call(c, t); }}'
        if m == 'ret':
            n_pop = ops[0].imm if ops else 0
            return ('c->fl = f; ' if flags_out(self.entry) else '') + f'c->esp += {4 + n_pop}; return;'
        if m == 'int3': return f'x86_fault(c, 0x{va:X}u, "int3");'
        # interrupts do not exist for the guest: one guest thread runs at a time (runtime/kernel.c)
        if m in ('cli', 'sti'): return ''
        if m == 'rdtsc': return '{ uint64_t t = guest_rdtsc(); c->eax = (uint32_t)t; c->edx = (uint32_t)(t >> 32); }'
        # I/O ports (D3D's miniport: SMBus/interrupt registers at 0x80C0) and cache flushes go to the runtime
        if m in ('in', 'out'):
            port = f'0x{ops[1 if m == "in" else 0].imm & 0xffff:X}u' if ops[1 if m == 'in' else 0].type == X86_OP_IMM \
                else '(uint16_t)c->edx'
            size = ops[0 if m == 'in' else 1].size
            if m == 'in': return wr(ins, ops[0], f'guest_port_in(c, {port}, {size})')
            return f'guest_port_out(c, {port}, {size}, {rd(ins, ops[1])});'
        if m == 'wbinvd': return ''
        raise Unsupported(m)

    def rmw(self, ins, op, v):
        if op.type == X86_OP_MEM:          # compute the address once
            return f'{{ uint32_t a = {addr(ins, op)}; W{op.size * 8}(a, {v.replace(rd(ins, op), f"R{op.size * 8}(a)")}); }}'
        return f'{{ {UT[op.size]} t = {v}; {wr(ins, op, "t")} }}'

    def bit_string(self, ins, m):
        """bt/bts/btr/btc on memory with a register offset: the offset is a signed bit index from the operand's
        address, so it can reach any dword (the dword at addr + 4 * (offset >> 5) is the one accessed)."""
        d, o = ins.operands
        if d.size != 4: raise Unsupported(f'{m}{d.size * 8} bit string')
        s_ = (f'{{ int32_t o = (int32_t){rd(ins, o)}; uint32_t a = {addr(ins, d)} + (uint32_t)(o >> 5) * 4; '
              f'uint32_t k = (uint32_t)o & 31; f.cf = (R32(a) >> k) & 1;')
        if m != 'bt':
            opx = {'bts': '|', 'btr': '& ~', 'btc': '^'}[m]
            s_ += f' W32(a, R32(a) {opx}((uint32_t)1 << k));'
        return s_ + ' }'

    def string_op(self, m, size, rep, va):
        n, T = size * 8, UT[size]
        step = f'(df ? -{size} : {size})'
        acc = reg_read({1: 'al', 2: 'ax', 4: 'eax'}[size])
        body = {
            'movs': f'W{n}(c->edi, R{n}(c->esi)); c->esi += {step}; c->edi += {step};',
            'stos': f'W{n}(c->edi, ({T}){acc}); c->edi += {step};',
            'lods': f'{reg_write({1: "al", 2: "ax", 4: "eax"}[size], f"R{n}(c->esi)")} c->esi += {step};',
            'scas': f'sub{n}(&f, ({T}){acc}, R{n}(c->edi)); c->edi += {step};',
            'cmps': f'sub{n}(&f, R{n}(c->esi), R{n}(c->edi)); c->esi += {step}; c->edi += {step};',
        }[m]
        if not rep: return body
        if m in ('scas', 'cmps'):
            stop = 'if (!f.zf) break;' if rep in ('rep', 'repe', 'repz') else 'if (f.zf) break;'
            return f'while (c->ecx) {{ c->ecx--; {body} {stop} }}'
        if m == 'lods': raise Unsupported('rep lods')
        return f'while (c->ecx) {{ c->ecx--; {body} }}'

    def indirect_jump(self, ins):
        targets = JUMP_TABLES.get(ins.address)
        local = sorted(t for t in (targets or self.labels) if t in self.insns)
        cases = ' '.join(f'case 0x{t:X}u: goto L_{t:08X};' for t in local)
        why = 'jump table' if targets else 'no table known: every label of the function'
        return (f'{{ uint32_t t = {rd(self.ins_cur, ins.operands[0])}; /* {why} */\n'
                f'      switch (t) {{ {cases} default: guest_call(c, t); return; }} }}')

    def emit(self):
        out, order = [], sorted(self.insns)
        name = NAMES.get(self.entry)
        out.append(f'/* 0x{self.entry:X}{" " + name if name else ""}: {len(order)} instructions */')
        if self.entry in WRAP:            # the runtime's f_X wraps the translation (runtime/cheats.c)
            out.append(f'void {self.fn(self.entry)}_lifted(Cpu *c);')
            out.append(f'LIFTED void {self.fn(self.entry)}(Cpu *c) {{ {self.fn(self.entry)}_lifted(c); }}')
            out.append(f'void {self.fn(self.entry)}_lifted(Cpu *c) {{')
        else:
            out.append(f'LIFTED void {self.fn(self.entry)}(Cpu *c) {{')
        out.append(f'    Flags f = {"c->fl" if flags_in(self.entry) else "{0}"}; int df = 0; (void)df;')
        if order[0] != self.entry:        # blocks below the entry (shared tails such as strchr's)
            out.append(f'    goto L_{self.entry:08X};')
        for i, va in enumerate(order):
            ins = self.ins_cur = self.insns[va]
            if va in self.labels: out.append(f'L_{va:08X}:')
            try:
                stmt = self.lift(ins)
            except Unsupported as e:
                self.unsupported.append((va, f'{ins.mnemonic} {ins.op_str}', str(e)))
                stmt = f'x86_fault(c, 0x{va:X}u, "not lifted: {ins.mnemonic} {ins.op_str}");'
            out.append(f'    /* {va:08X} {ins.mnemonic} {ins.op_str} */')
            if stmt: out.append(f'    {stmt}')
            # fall through to an instruction that is not next in address order
            m = ins.mnemonic
            ends = (ins.group(CS_GRP_RET) or m in ('jmp', 'int3', 'hlt', 'ud2') or
                    (m == 'call' and ins.operands[0].type == X86_OP_IMM and
                     (ins.operands[0].imm & 0xffffffff) in NORETURN))
            nxt = va + ins.size
            if not ends and (i + 1 == len(order) or order[i + 1] != nxt):
                out.append(f'    {self.jump_to(nxt)}')
        out.append('}')
        return '\n'.join(out)

# ---------------------------------------------------------------- driver

def resolve(args):
    by_name = {v: k for k, v in NAMES.items()}
    vas = [int(a, 16) for a in args.va]
    for n in args.names or []:
        if n not in by_name: sys.exit(f'unknown name {n}')
        vas.append(by_name[n])
    if args.closure:                      # add the direct callees and tail-call targets, transitively
        disp = {va: {'_ctrandisp1': 4, '_cintrindisp1': 4}.get(n, 16) for va, n in NAMES.items()
                if n in ('_ctrandisp1', '_cintrindisp1', '_ctrandisp2', '_cintrindisp2')}
        work, seen = list(vas), set(vas)
        while work:
            insns = decoded(work.pop()) or {}
            for ins in insns.values():
                ts = []
                if (ins.group(CS_GRP_CALL) or ins.group(CS_GRP_JUMP)) and ins.operands[0].type == X86_OP_IMM:
                    t = ins.operands[0].imm & 0xffffffff
                    ts.append(t)
                    j = insns.get(ins.address - 5)    # `mov edx, table; jmp _ctrandisp1`: the table's code pointers
                    if t in disp and j is not None and j.bytes[0] == 0xBA:
                        tab = j.operands[1].imm & 0xffffffff
                        ts += [u32(file_off(tab) + 0x10 + 4 * k) for k in range(disp[t])]
                for t in ts:
                    if t in FUNCS and t not in seen: seen.add(t); work.append(t)
        vas = sorted(seen)
    return vas

def census():
    """Lift every function in memory only; count the mnemonics the lifter rejects."""
    by_mn, funcs_hit, failed, ok, total = collections.Counter(), collections.Counter(), [], 0, 0
    unit = set(FUNCS)
    for va, fm in sorted(FUNCS.items()):
        total += 1
        try:
            lf = Lifter(va, unit); lf.emit()
        except Unsupported as e:
            failed.append((va, str(e))); continue
        if not lf.unsupported: ok += 1
        seen = set()
        for _, text, why in lf.unsupported:
            mn = why.split()[0] if why.startswith(('register', 'segment')) else why
            by_mn[mn] += 1; seen.add(mn)
        for mn in seen: funcs_hit[mn] += 1
    print(f'functions: {total}; lifted with every instruction translated: {ok}; '
          f'not decodable as one function: {len(failed)}')
    print(f'{"instruction":24} {"sites":>7} {"functions":>9}')
    for mn, k in by_mn.most_common():
        print(f'{mn:24} {k:7} {funcs_hit[mn]:9}')
    for va, why in failed[:20]: print(f'  0x{va:X}: {why}')

WRAP = set()     # --wrap

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('va', nargs='*', help='function entry addresses (hex)')
    ap.add_argument('--names', nargs='*', help='function names (manual.json or signatures)')
    ap.add_argument('-o', '--output', help='C file to write')
    ap.add_argument('--closure', action='store_true', help='also lift every function they call directly, transitively')
    ap.add_argument('--census', action='store_true', help='report untranslated instructions over all functions')
    ap.add_argument('--all', action='store_true', help='lift every function of the function map')
    ap.add_argument('--wrap', help='file of addresses (hex, # comments) whose translation is also named f_X_lifted, '
                                   'so that a runtime f_X can call it')
    a = ap.parse_args()
    if a.wrap:
        for line in Path(a.wrap).read_text().splitlines():
            line = line.split('#')[0].strip()
            if line: WRAP.add(int(line, 16))
    if a.census: return census()
    vas = sorted(FUNCS) if a.all else resolve(a)
    if not vas or not a.output: ap.error('give functions and -o')
    unit = set(vas)
    lifters = []
    for va in vas:                        # decode first: the unit holds only functions that can be emitted
        try:
            lifters.append(Lifter(va, unit))
        except Unsupported as e:          # callers reach it through guest_call
            print(f'0x{va:X}: not lifted: {e}', file=sys.stderr); unit.discard(va)
    parts = ['/* Generated by tools/lift.py from Default.xbe: a translation of the game code. Do not commit. */',
             '#include "x86.h"', '']
    parts += [f'void f_{lf.entry:08X}(Cpu *c);' for lf in lifters] + ['']
    bad = 0
    for lf in lifters:
        parts += [lf.emit(), '']
        for iva, text, why in lf.unsupported:
            bad += 1
            if not a.all: print(f'0x{lf.entry:X}: not lifted at 0x{iva:X}: {text} ({why})', file=sys.stderr)
    parts.append('const GuestFnEntry g_lifted[] = {')         # for guest_call: indirect calls and other units
    parts += [f'    {{0x{lf.entry:X}u, f_{lf.entry:08X}}},' for lf in lifters]
    parts += ['};', f'const uint32_t g_lifted_count = {len(lifters)};', '']
    Path(a.output).parent.mkdir(parents=True, exist_ok=True)
    Path(a.output).write_text('\n'.join(parts))
    print(f'{len(lifters)} functions -> {a.output}' + (f'; {bad} instructions not lifted' if bad else '')
          + (f'; {len(vas) - len(lifters)} functions skipped' if len(vas) > len(lifters) else ''))

if __name__ == '__main__':
    main()
