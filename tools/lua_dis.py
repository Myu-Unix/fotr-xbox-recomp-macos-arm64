#!/usr/bin/env python3
"""List and disassemble the Lua scripts in a scene's lua.bin. No third-party deps.

lua.bin layout (all 62 scene files, 857 scripts, parse exactly to EOF):

  0x00 u32 n
  0x04 n * { u32 size; char name[260] }       name is a NUL-ended script path,
                                               e.g. Moria\\Balins_Tomb\\Scripts\\Gandalf.lua;
                                               bytes after the NUL are stale buffer data
  4 + n*264: the n chunks back to back, each `size` bytes, in directory order

Each chunk is a compiled Lua 4.1 (work4) function, the version string of the
interpreter in Default.xbe. Header (0x16 bytes): "\\x1bLua", version 0x41,
endianness 1, sizeof int/size_t/Instruction 4/4/4, SIZE_OP/A/B/C 6/8/8/10,
sizeof Number 8, test number 314159265.358979. Then the main function:

  string source         (u32 length incl. NUL, bytes); "=(none)" or empty
  u32 linedefined, nupvalues, numparams, is_vararg, maxstacksize
  u32 n_lineinfo, u32 n_locvars   (0 on the whole disc: stripped)
  u32 n_k, n_k * { u8 tag; tag 2: string, tag 1: double }
  u32 n_protos, n_protos * function (recursive)
  u32 n_code, n_code * u32 instruction

Instruction: op = bits 0-5, C = bits 6-15, B = bits 16-23, A = bits 24-31;
Bx = bits 6-23, sBx = Bx - 0x1FFFF. An RK operand >= 250 (MAXSTACK) is
constant K[x - 250]. Opcode names below are inferred from use, not from the
Lua 4.1-work4 source; '?' marks the ones that are guesses or unknown.

Usage: lua_dis.py LUA_BIN [--list] [SCRIPT_SUBSTRING]
"""
import argparse, struct, sys

# Inferred from use in the disc's scripts (docs/formats.md).
OPS = {
    0: "MOVE",       # R(A) := R(B)
    1: "LOADK",      # R(A) := K(Bx)
    2: "LOADNIL?",
    5: "GETGLOBAL",  # R(A) := G[K(Bx)]
    7: "SETGLOBAL",  # G[K(Bx)] := R(A)  (main chunk: function definitions)
    12: "ADD",       # R(A) := R(B) + RK(C)
    13: "SUB?", 14: "MUL?", 15: "DIV?",
    17: "UNM",       # R(A) := -R(B), as in ApplyDamage(actor, -x)
    20: "JMP",       # pc += sBx
    21: "TEST?",     # R(A), flag C; followed by JMP (seen after GetVar)
    22: "TESTEQ",    # if R(A) == RK(C) then skip the next JMP (body runs)
    24: "TESTNE",    # if R(A) ~= RK(C) then skip the next JMP (body runs)
    27: "TESTNOT?",  # R(A), R(B); body runs when R(B) is unset (from use: "do once" flags)
    28: "TEST?",     # R(A), R(B); body runs when R(B) is set (from use: Bilbo's room fire)
    29: "CALL",      # R(A..A+C-2) := R(A)(R(A+1..A+B-1))
    30: "RETURN",
    36: "CLOSURE",   # R(A) := closure(protos[Bx])
}
RK_BASE = 250


class Reader:
    def __init__(self, data, pos=0):
        self.d, self.p = data, pos

    def u32(self):
        v = struct.unpack_from("<I", self.d, self.p)[0]
        self.p += 4
        return v

    def string(self):
        n = self.u32()
        s = self.d[self.p:self.p + n].rstrip(b"\0").decode("latin-1")
        self.p += n
        return s

    def function(self):
        f = {"source": self.string(), "line": self.u32(), "nups": self.u32(),
             "params": self.u32(), "vararg": self.u32(), "maxstack": self.u32()}
        if self.u32() or self.u32():
            raise ValueError("chunk has debug info: not handled")
        k = []
        for _ in range(self.u32()):
            tag = self.d[self.p]
            self.p += 1
            if tag == 2:
                k.append(self.string())
            elif tag == 1:
                k.append(struct.unpack_from("<d", self.d, self.p)[0])
                self.p += 8
            else:
                raise ValueError("constant tag %d at 0x%x" % (tag, self.p - 1))
        f["k"] = k
        f["protos"] = [self.function() for _ in range(self.u32())]
        f["code"] = [self.u32() for _ in range(self.u32())]
        return f


def read_lua_bin(data):
    """Yield (name, chunk bytes) for each script of a lua.bin."""
    n = struct.unpack_from("<I", data, 0)[0]
    pos = 4 + n * 264
    for i in range(n):
        size = struct.unpack_from("<I", data, 4 + i * 264)[0]
        raw = data[8 + i * 264:8 + i * 264 + 260]
        yield raw.split(b"\0")[0].decode("latin-1"), data[pos:pos + size]
        pos += size


def parse_chunk(chunk):
    if chunk[:5] != b"\x1bLuaA":
        raise ValueError("not a Lua 4.1-work chunk")
    r = Reader(chunk, 0x16)
    f = r.function()
    if r.p != len(chunk):
        raise ValueError("%d trailing bytes" % (len(chunk) - r.p))
    return f


def fmt_k(v):
    return repr(v) if isinstance(v, str) else "%g" % v


def dump(f, name, indent="", out=sys.stdout):
    k = f["k"]
    out.write("%sfunction %s (line %d, %d params)\n" % (indent, name, f["line"], f["params"]))
    for pc, w in enumerate(f["code"]):
        op, a, b, c = w & 63, w >> 24, (w >> 16) & 0xFF, (w >> 6) & 0x3FF
        bx = (w >> 6) & 0x3FFFF
        sbx = bx - 0x1FFFF
        mn = OPS.get(op, "op%d" % op)
        if op in (1, 5, 7):
            args = "r%d %s" % (a, fmt_k(k[bx]) if bx < len(k) else "K%d" % bx)
        elif op == 36:
            args = "r%d %s" % (a, "proto%d" % bx)
        elif op == 20:
            args = "-> %d" % (pc + 1 + sbx)
        elif op == 0:
            args = "r%d r%d" % (a, b)
        elif op == 29:
            args = "r%d args=%d results=%d" % (a, b - 1, c - 1)
        else:
            rc = fmt_k(k[c - RK_BASE]) if RK_BASE <= c < RK_BASE + len(k) else "r%d" % c
            args = "A=%d B=%d C=%s" % (a, b, rc)
        out.write("%s  %4d  %-10s %s\n" % (indent, pc, mn, args))
    # main chunk names its protos through CLOSURE/SETGLOBAL pairs
    names = {}
    code = f["code"]
    for i in range(len(code) - 1):
        if code[i] & 63 == 36 and code[i + 1] & 63 == 7:
            gi = (code[i + 1] >> 6) & 0x3FFFF
            if gi < len(k):
                names[(code[i] >> 6) & 0x3FFFF] = k[gi]
    for i, p in enumerate(f["protos"]):
        dump(p, names.get(i, "proto%d" % i), indent + "  ", out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("lua_bin")
    ap.add_argument("script", nargs="?", help="substring of the script name (case-insensitive)")
    ap.add_argument("--list", action="store_true", help="list the scripts only")
    args = ap.parse_args()
    data = open(args.lua_bin, "rb").read()
    for name, chunk in read_lua_bin(data):
        if args.script and args.script.lower() not in name.lower():
            continue
        if args.list:
            print("%6d  %s" % (len(chunk), name))
            continue
        print("== %s" % name)
        dump(parse_chunk(chunk), "main")


if __name__ == "__main__":
    main()
