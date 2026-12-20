#!/usr/bin/env python3
"""Build the "Bilbo" mod: the player character Frodo drawn with Bilbo's model (a toy, fotr.ini `bilbo = 1`).

Writes modded copies of two disc files under OUTDIR (lower-case paths relative to the disc root), which the port
serves in place of the disc's when the setting is on (runtime/kernel.c, open_file). The disc stays untouched.

  * Scenes/Media/Party_Frodo.xpb: the party bundle's character object `Frodo_0901` replaced by the object
    `Bilbo_idle` of Scenes/Rivendell/Bilbos_room/Media/Resources.xpb, renamed `Frodo_0901` (the same length).
  * Scenes/Media/Party_Frodo.xpr: Bilbo's three textures (characters\\npc's\\bilbo\\...), from the Bilbos_room
    pack, in place of Frodo's three in the party's texture pack.

What the .xpb is (docs/formats.md, observed 2026-12-15): `XPR0`, u32 object count, u32 header size (0x800), then
particle names; at the header size a stream of objects, sorted by name, each starting
`u32 0x1D, u32 kind (1 prop, 3, 4 character, 5 area), u32 1, u16 len, name`. Objects carry no size: an object
ends where the next one starts, found here by its header and the name order. Each object starts 4-byte aligned
(file offset); the bytes before it are 0xAD padding.

Bilbo has his own skeleton (other bone names) and only ten NPC animations (idle, walkm, speak, gestures, ...), so
his model cannot take Frodo's animations: the whole object is swapped. The player needs Frodo's animation names
(without `walkf` Bilbo does not move at all), so his animation table gets one entry per animation of Frodo's he
lacks, playing one of his own (merged_anims). Animation table (observed): u32 count, then per entry u32 1, str name,
str looping sound, u32 first frame, u32 last frame, u32 flags, f32 frames per second, u32 event count, events
{u32 frame (from the animation's start), str, u32, u32}; str is u16 length + characters.

Usage: bilbo_mod.py DISC OUTDIR
"""
import re, struct, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import xpr_extract  # noqa: E402

OBJ = re.compile(rb"\x1d\x00\x00\x00([\x01-\x05])\x00\x00\x00\x01\x00\x00\x00(.)\x00", re.S)


def objects(d):
    """The objects of a .xpb: [(start, name)], in file order."""
    count, hsz = struct.unpack_from("<II", d, 4)
    out, last = [], b""
    for m in OBJ.finditer(d, hsz):
        n = m.group(2)[0]
        name = d[m.end():m.end() + n]
        if not re.fullmatch(rb"[\x21-\x7e]+", name) or name.lower() <= last.lower():
            continue
        out.append((m.start(), name.decode()))
        last = name
    if len(out) != count:
        sys.exit(f"bilbo_mod: found {len(out)} objects, the header says {count}")
    return out


def object_bytes(d, name):
    objs = objects(d)
    for i, (start, n) in enumerate(objs):
        if n == name:
            return start, objs[i + 1][0] if i + 1 < len(objs) else len(d)
    sys.exit(f"bilbo_mod: no object {name}")


def rstr(d, p):
    n = struct.unpack_from("<H", d, p)[0]
    return d[p + 2:p + 2 + n], p + 2 + n


def wstr(s):
    return struct.pack("<H", len(s)) + s


def anim_table(d, first, lo, hi):
    """A character's animation table, found by its first entry between lo and hi: (start, end, [entry dict])."""
    start = d.index(b"\x01\x00\x00\x00" + wstr(first), lo, hi) - 4
    p, out = start + 4, []
    for _ in range(struct.unpack_from("<I", d, start)[0]):
        kind = struct.unpack_from("<I", d, p)[0]
        name, p = rstr(d, p + 4)
        loop, p = rstr(d, p)
        s, e, flags, fps, n = struct.unpack_from("<IIIfI", d, p)
        p += 20
        evs = []
        for _ in range(n):
            frame = struct.unpack_from("<I", d, p)[0]
            text, p = rstr(d, p + 4)
            evs.append((frame, text, d[p:p + 8]))
            p += 8
        out.append(dict(kind=kind, name=name, loop=loop, s=s, e=e, flags=flags, fps=fps, evs=evs))
    assert p <= hi and all(re.fullmatch(rb"[\x21-\x7e]+", a["name"]) for a in out)
    return start, p, out


def pack_table(anims):
    out = struct.pack("<I", len(anims))
    for a in anims:
        out += struct.pack("<I", a["kind"]) + wstr(a["name"]) + wstr(a["loop"])
        out += struct.pack("<IIIfI", a["s"], a["e"], a["flags"], a["fps"], len(a["evs"]))
        out += b"".join(struct.pack("<I", f) + wstr(t) + rest for f, t, rest in a["evs"])
    return out


def stand_in(name, flags):
    """Which of Bilbo's ten animations plays for one of Frodo's that he lacks"""
    n = name.decode().lower()
    if any(k in n for k in ("walk", "strafe", "shimmy_left", "shimmy_right", "slide")):
        return b"walkm"
    if n in ("laugh", "shocked", "weep", "table_dance_1", "table_dance_2", "ring_bell"):
        return b"open_arms_lovingly"
    if n in ("stand_from_sit", "to_interest"):
        return b"stand"
    if n.startswith(("pickup", "putdown", "use_switch", "throw", "take_out", "put_away", "fiddle", "eat")):
        return b"give_item1"
    if n.startswith(("attack", "charged_attack", "recoil", "defend")) and "idle" not in n:
        return b"gesture_2"
    if n in ("to_sit", "to_sleep", "sleep"):
        return b"sit_idle"
    return b"gesture_1" if flags & 3 == 2 else b"idle"     # flags & 3: 2 plays once, 1 and 3 loop (observed)


def merged_anims(frodo, bilbo):
    """Bilbo's animations, then one for each of Frodo's that Bilbo lacks: a stand-in's frames, played in the time
    Frodo's take (so the game's timing holds), with Frodo's flags, looping sound and events (sounds, hit windows),
    their frames scaled to the stand-in's length."""
    own = {a["name"]: a for a in bilbo}
    out = list(bilbo)
    for f in frodo:
        if f["name"] in own:
            continue
        b = own[stand_in(f["name"], f["flags"])]
        flen, blen = max(f["e"] - f["s"], 1), max(b["e"] - b["s"], 1)
        evs = [(min(round(fr * blen / flen), blen), t, rest) for fr, t, rest in f["evs"]]
        out.append(dict(f, s=b["s"], e=b["e"], fps=f["fps"] * blen / flen, evs=evs))
    return out


def build_xpb(disc):
    party = (disc / "Scenes/Media/Party_Frodo.xpb").read_bytes()
    room = (disc / "Scenes/Rivendell/Bilbos_room/Media/Resources.xpb").read_bytes()
    f0, f1 = object_bytes(party, "Frodo_0901")
    b0, b1 = object_bytes(room, "Bilbo_idle")
    _, _, frodo = anim_table(party, b"attack_1_old", f0, f1)
    t0, t1, bilbo = anim_table(room, b"idle", b0, b1)
    # the reader aligns to 4 bytes before each object: the object ends with 0xAD padding to keep the next one there
    body = room[t1:b1].rstrip(b"\xad")
    assert len(room[t1:b1]) - len(body) < 4
    obj = room[b0:t0] + pack_table(merged_anims(frodo, bilbo)) + body
    obj += b"\xad" * (-len(obj) % 4)
    obj = obj.replace(b"\x0a\x00Bilbo_idle", b"\x0a\x00Frodo_0901", 1)
    return party[:f0] + obj + party[f1:]


def texture_spans(d, hsz, ents):
    offs = sorted({e[1] for e in ents}) + [len(d) - hsz]
    return {o: offs[i + 1] - o for i, o in enumerate(offs[:-1])}


def build_xpr(disc):
    pd, pv, phsz, pents, pnames = xpr_extract.parse(disc / "Scenes/Media/Party_Frodo.xpr")
    rd, rv, rhsz, rents, rnames = xpr_extract.parse(disc / "Scenes/Rivendell/Bilbos_room/Media/Textures.xpr")
    assert pv == rv == "scene" and len(pents) == len(pnames) and not any(n.startswith("sky") for n in rnames[:5])
    pspan, rspan = texture_spans(pd, phsz, pents), texture_spans(rd, rhsz, rents)
    # entries (name, header, data); room names map to entries one to one up to Bilbo's (no skybox before them)
    # Frodo's own textures go: only his model uses them, and the party's textures and vertex data share one pool
    # of 640 KB ([0x1F72C8]+0x94, base/current/end; the loader 0xD3780 throws when it overflows), too small for both
    items = [(n, e, pd[phsz + e[1]:phsz + e[1] + pspan[e[1]]]) for n, e in zip(pnames, pents)
             if "\\frodo_july\\" not in n]
    items += [(n, e, rd[rhsz + e[1]:rhsz + e[1] + rspan[e[1]]])
              for n, e in zip(rnames, rents) if n.startswith("characters\\npc's\\bilbo\\")]
    items.sort(key=lambda t: t[0].lower())
    names = struct.pack("<I", len(items)) + b"".join(struct.pack("<H", len(n)) + n.encode() for n, _, _ in items)
    head_len = 12 + 20 * len(items) + len(names)
    hsz = (head_len + 0x7FF) & ~0x7FF
    data, heads = b"", b""
    for n, e, blob in items:
        heads += struct.pack("<5I", e[0], len(data), e[2], e[3], e[4])
        data += blob + b"\0" * (-len(blob) % 128)
    out = b"XPR0" + struct.pack("<II", 20 * len(items), hsz) + heads + names
    return out + b"\xad" * (hsz - len(out)) + data


def pad(b):
    return b + b"\0" * (-len(b) % 0x800)      # the disc's files are whole sectors


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.split("Usage: ")[1])
    disc, out = Path(sys.argv[1]), Path(sys.argv[2])
    media = out / "scenes" / "media"
    media.mkdir(parents=True, exist_ok=True)
    (media / "party_frodo.xpb").write_bytes(pad(build_xpb(disc)))
    (media / "party_frodo.xpr").write_bytes(pad(build_xpr(disc)))
    print(f"bilbo_mod: wrote {media}/party_frodo.xpb and .xpr")


if __name__ == "__main__":
    main()
