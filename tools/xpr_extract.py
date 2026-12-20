#!/usr/bin/env python3
"""Extract textures from FOTR (Xbox) XPR0 files to PNG. No third-party deps.

Two XPR0 header variants occur on the disc:

  * "scene"    Scenes/**/Textures.xpr
       0x00 'XPR0'
       0x04 u32 entry_table_size   (N * 20 bytes of D3D resource headers at 0x0C)
       0x08 u32 header_size        (texture data starts here; offsets are relative)
       0x0C N * D3DResource{Common, Data, Lock, Format, Size}
       then u32 name_count, name_count * (u16 len, ascii) -- alphabetical,
       names are in entry order; a skybox name (sky\\*) owns 6 entries.

  * "standard" XDK bundler output (menus, load screens, Utility.xpr, ...)
       0x04 u32 total_size, 0x08 u32 header_size,
       0x0C D3DResource headers, ended by 0xFFFFFFFF or 0xADADADAD padding.

D3DResource.Format bitfield (NV2A): [1:0] DMA, [2] cubemap, [3] border,
[7:4] dimensions, [15:8] pixel format, [19:16] mip levels, [23:20] log2 U,
[27:24] log2 V, [31:28] log2 P. Linear formats take width/height/pitch from
Size: [11:0] w-1, [23:12] h-1, [31:24] pitch/64-1.

Usage: xpr_extract.py FILE_OR_DIR... -o OUTDIR [--list]
"""
import argparse, json, struct, sys, zlib
from pathlib import Path

# pixel format code -> (name, kind, bytes per pixel / block bytes)
FORMATS = {
    0x00: ("L8", "swz", 1), 0x01: ("AL8", "swz", 1),
    0x02: ("A1R5G5B5", "swz", 2), 0x03: ("X1R5G5B5", "swz", 2),
    0x04: ("A4R4G4B4", "swz", 2), 0x05: ("R5G6B5", "swz", 2),
    0x06: ("A8R8G8B8", "swz", 4), 0x07: ("X8R8G8B8", "swz", 4),
    0x0C: ("DXT1", "dxt", 8), 0x0E: ("DXT3", "dxt", 16), 0x0F: ("DXT5", "dxt", 16),
    0x10: ("LIN_A1R5G5B5", "lin", 2), 0x11: ("LIN_R5G6B5", "lin", 2),
    0x12: ("LIN_A8R8G8B8", "lin", 4), 0x13: ("LIN_L8", "lin", 1),
    0x1A: ("A8", "swz", 1), 0x1D: ("LIN_A4R4G4B4", "lin", 2),
    0x1E: ("LIN_X8R8G8B8", "lin", 4), 0x3A: ("A8B8G8R8", "swz", 4),
}


# ---------------------------------------------------------------- parsing
def parse(path):
    d = path.read_bytes()
    if d[:4] != b"XPR0":
        raise ValueError("not XPR0")
    f1, hsz = struct.unpack_from("<II", d, 4)
    ents, names = [], []
    if f1 == len(d):  # standard: total size == file size
        variant, p = "standard", 12
        while p + 20 <= hsz and struct.unpack_from("<I", d, p)[0] not in (0, 0xFFFFFFFF, 0xADADADAD):
            ents.append(struct.unpack_from("<5I", d, p)); p += 20
    else:
        variant = "scene"
        ents = [struct.unpack_from("<5I", d, 12 + i * 20) for i in range(f1 // 20)]
        p = 12 + f1
        for _ in range(struct.unpack_from("<I", d, p)[0]):
            n = struct.unpack_from("<H", d, p + 4)[0]
            names.append(d[p + 6:p + 6 + n].decode("latin-1")); p += 2 + n
    return d, variant, hsz, ents, names


def describe(common, fmt, size):
    rtype = (common >> 16) & 7          # 4 == texture
    code = (fmt >> 8) & 0xFF
    name, kind, bpp = FORMATS.get(code, (f"0x{code:02X}", "?", 0))
    if size:  # linear
        w, h = (size & 0xFFF) + 1, ((size >> 12) & 0xFFF) + 1
        pitch = (((size >> 24) & 0xFF) + 1) * 64
    else:
        w, h, pitch = 1 << ((fmt >> 20) & 15), 1 << ((fmt >> 24) & 15), 0
    return dict(rtype=rtype, code=code, format=name, kind=kind, bpp=bpp, w=w, h=h,
                pitch=pitch, mips=(fmt >> 16) & 15, cube=bool(fmt & 4))


def level0_bytes(t):
    w, h = t["w"], t["h"]
    if t["kind"] == "dxt":
        return max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * t["bpp"]
    if t["kind"] == "lin":
        return t["pitch"] * h
    return w * h * t["bpp"]


def chain_bytes(t):
    """Bytes of one face including its mip chain (cube faces are 128-aligned)."""
    total, w, h = 0, t["w"], t["h"]
    for _ in range(max(1, t["mips"])):
        total += level0_bytes(dict(t, w=w, h=h))
        w, h = max(1, w // 2), max(1, h // 2)
    return (total + 127) & ~127 if t["cube"] else total


# ---------------------------------------------------------------- decoding
def unswizzle_index_tables(w, h):
    """Morton-order mapping for NV2A swizzled textures (handles non-square)."""
    def masks(w, h):
        mx = my = 0; bit = 1; i = 1; j = 1
        while i < w or j < h:
            if i < w: mx |= bit; bit <<= 1; i <<= 1
            if j < h: my |= bit; bit <<= 1; j <<= 1
        return mx, my
    mx, my = masks(w, h)
    def spread(v, m):
        r = 0; b = 1
        while m:
            low = m & -m
            if v & b: r |= low
            m &= m - 1; b <<= 1
        return r
    return [spread(x, mx) for x in range(w)], [spread(y, my) for y in range(h)]


def rgb565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)


def decode_dxt(buf, off, w, h, code):
    out = bytearray(w * h * 4)
    bw, bh = max(1, (w + 3) // 4), max(1, (h + 3) // 4)
    bs = 8 if code == 0x0C else 16
    for by in range(bh):
        for bx in range(bw):
            p = off + (by * bw + bx) * bs
            alpha = None
            if code == 0x0E:
                a = int.from_bytes(buf[p:p + 8], "little")
                alpha = [((a >> (4 * i)) & 15) * 17 for i in range(16)]
                p += 8
            elif code == 0x0F:
                a0, a1 = buf[p], buf[p + 1]
                bits = int.from_bytes(buf[p + 2:p + 8], "little")
                if a0 > a1:
                    pal = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
                else:
                    pal = [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
                alpha = [pal[(bits >> (3 * i)) & 7] for i in range(16)]
                p += 8
            c0, c1, idx = struct.unpack_from("<HHI", buf, p)
            r0, r1 = rgb565(c0), rgb565(c1)
            if c0 > c1 or code != 0x0C:
                cols = [r0 + (255,), r1 + (255,),
                        tuple((2 * a + b) // 3 for a, b in zip(r0, r1)) + (255,),
                        tuple((a + 2 * b) // 3 for a, b in zip(r0, r1)) + (255,)]
            else:
                cols = [r0 + (255,), r1 + (255,),
                        tuple((a + b) // 2 for a, b in zip(r0, r1)) + (255,), (0, 0, 0, 0)]
            for i in range(16):
                x, y = bx * 4 + (i & 3), by * 4 + (i >> 2)
                if x < w and y < h:
                    c = cols[(idx >> (2 * i)) & 3]
                    q = (y * w + x) * 4
                    out[q:q + 4] = bytes(c[:3] + ((alpha[i],) if alpha else c[3:]))
    return out


def px_to_rgba(name, v):
    if name in ("A8R8G8B8", "LIN_A8R8G8B8"):
        return ((v >> 16) & 255, (v >> 8) & 255, v & 255, v >> 24)
    if name in ("X8R8G8B8", "LIN_X8R8G8B8"):
        return ((v >> 16) & 255, (v >> 8) & 255, v & 255, 255)
    if name == "A8B8G8R8":
        return (v & 255, (v >> 8) & 255, (v >> 16) & 255, v >> 24)
    if name in ("R5G6B5", "LIN_R5G6B5"):
        return rgb565(v) + (255,)
    if name in ("A1R5G5B5", "X1R5G5B5", "LIN_A1R5G5B5"):
        r, g, b = (v >> 10) & 31, (v >> 5) & 31, v & 31
        a = 255 if name == "X1R5G5B5" or v & 0x8000 else 0
        return (r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, a)
    if name in ("A4R4G4B4", "LIN_A4R4G4B4"):
        return tuple(((v >> s) & 15) * 17 for s in (8, 4, 0, 12))
    if name in ("L8", "LIN_L8"):
        return (v, v, v, 255)
    if name == "A8":
        return (255, 255, 255, v)
    if name == "AL8":
        return (v, v, v, v)
    raise NotImplementedError(name)


def decode_uncompressed(buf, off, t):
    w, h, bpp, name = t["w"], t["h"], t["bpp"], t["format"]
    out = bytearray(w * h * 4)
    if t["kind"] == "swz":
        tx, ty = unswizzle_index_tables(w, h)
        src = lambda x, y: off + (tx[x] | ty[y]) * bpp
    else:
        src = lambda x, y: off + y * t["pitch"] + x * bpp
    for y in range(h):
        for x in range(w):
            s = src(x, y)
            out[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes(
                px_to_rgba(name, int.from_bytes(buf[s:s + bpp], "little")))
    return out


def write_png(path, w, h, rgba):
    raw = b"".join(b"\0" + bytes(rgba[y * w * 4:(y + 1) * w * 4]) for y in range(h))
    chunk = lambda tag, data: (struct.pack(">I", len(data)) + tag + data +
                               struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" +
                     chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


# ---------------------------------------------------------------- driver
def is_skybox(name):
    n = name.lower()
    return n.startswith("sky\\") and not n.startswith("sky\\cloudplanes\\")


def assign_names(path, ents, names):
    """Map the alphabetical name table onto entries.

    Verified on Bag_End by eye and on all 65 scene files by count: names are in
    entry order, except a skybox name (sky\\*, not sky\\cloudplanes\\*) owns six
    consecutive entries, one per face. That is the source of the usual
    "5 more entries than names".
    """
    labels = []
    for n in names:
        labels += [f"{n}_face{k}" for k in range(6)] if is_skybox(n) else [n]
    if len(labels) != len(ents):
        if names:
            print(f"  WARN {path}: {len(ents)} entries vs {len(labels)} labels; "
                  "names past the mismatch may be wrong", file=sys.stderr)
        labels = (labels + [None] * len(ents))[:len(ents)]
    return labels


def extract(path, outdir, list_only=False):
    d, variant, hsz, ents, names = parse(path)
    labels = assign_names(path, ents, names)
    manifest = []
    for i, (common, data_off, _lock, fmt, size) in enumerate(ents):
        t = describe(common, fmt, size)
        nm = labels[i]
        rec = dict(index=i, name=nm, offset=hsz + data_off, **{k: t[k] for k in
                   ("format", "w", "h", "mips", "cube")})
        manifest.append(rec)
        if list_only:
            print(f"{i:4d} {t['format']:>13} {t['w']:5d}x{t['h']:<5d} mips={t['mips']:<2d}"
                  f"{' cube' if t['cube'] else ''} @0x{hsz + data_off:08X} {nm or ''}")
            continue
        if t["rtype"] != 4 or t["kind"] == "?":
            print(f"  skip #{i}: rtype={t['rtype']} format={t['format']}", file=sys.stderr)
            continue
        faces = 6 if t["cube"] else 1
        stride = chain_bytes(t)
        if faces > 1 and hsz + data_off + (faces - 1) * stride + level0_bytes(t) > len(d):
            stride = chain_bytes(dict(t, cube=False))  # tiny cube maps: faces not 128-aligned
        if hsz + data_off + (faces - 1) * stride + level0_bytes(t) > len(d):
            print(f"  skip #{i}: data out of range", file=sys.stderr); continue
        pixels = bytearray()
        for f in range(faces):  # cube faces stacked vertically
            o = hsz + data_off + f * stride
            pixels += (decode_dxt(d, o, t["w"], t["h"], t["code"]) if t["kind"] == "dxt"
                       else decode_uncompressed(d, o, t))
        stem = (nm or f"tex_{i:03d}").replace("\\", "__").replace("/", "__")
        fname = f"{i:03d}_{stem}.png"
        write_png(outdir / fname, t["w"], t["h"] * faces, pixels)
        rec["png"] = fname
    if not list_only:
        (outdir / "manifest.json").write_text(json.dumps(
            dict(source=str(path), variant=variant, header_size=hsz,
                 entries=len(ents), names=len(names), textures=manifest), indent=1))
    return len(ents)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+", type=Path)
    ap.add_argument("-o", "--out", type=Path, default=Path("extracted/textures"))
    ap.add_argument("--list", action="store_true", help="print entries, write nothing")
    ap.add_argument("--root", type=Path, default=None,
                    help="strip this prefix when mirroring input paths under OUT")
    a = ap.parse_args()
    files = [q for p in a.inputs for q in (sorted(p.rglob("*.xpr")) if p.is_dir() else [p])]
    for f in files:
        rel = f.relative_to(a.root) if a.root else Path(f.name)
        od = a.out / rel.with_suffix("")
        print(f"{f}", file=sys.stderr)
        if not a.list:
            od.mkdir(parents=True, exist_ok=True)
        try:
            extract(f, od, a.list)
        except Exception as e:  # keep going across the disc
            print(f"  ERROR {e}", file=sys.stderr)


if __name__ == "__main__":
    main()
