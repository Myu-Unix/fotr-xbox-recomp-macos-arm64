#!/usr/bin/env python3
"""Dump the text tables in dialog/*.bin (Dialogs_<Lang>.bin, Hud_<Lang>.bin). No third-party deps.

Layout (all 10 files parse exactly to EOF):

  u32 version (1)
  u32 n_ids, n_ids * { u16 len; ascii id; u32 index }     e.g. Gandalf013 -> 717;
                                                           not in index order (hash order?)
  u32 n_records, n_records * {
      u16 len; utf16le text[len]                           the line as shown in subtitles/HUD
      u16 len; ascii cue[len]                              e.g. TombBook001: the voice clip name
      u32 colour                                           ARGB; 0xFFDCDCDC in 87% of records
      u32 unknown                                          0, sometimes 2 or 1
      u32 has_spans
      if has_spans: u32 n; n * { u16 start?; u16 end?; u32 colour }   coloured runs (inferred)
  }

Scripts name lines by id (PlayDialogWait(actor, "Gandalf013"), PlayFadeTextID("Narrator014e")).

Usage: dialog_text.py FILE [SUBSTRING]   (matched against id, cue and text)
"""
import struct, sys


def read(path):
    """Return ({id: index}, [(text, cue)])."""
    d = open(path, "rb").read()
    p = 8
    n = struct.unpack_from("<I", d, 4)[0]
    ids = {}
    for _ in range(n):
        ln = struct.unpack_from("<H", d, p)[0]
        name = d[p + 2:p + 2 + ln].decode("latin-1")
        p += 2 + ln
        ids[name] = struct.unpack_from("<I", d, p)[0]
        p += 4
    m = struct.unpack_from("<I", d, p)[0]
    p += 4
    recs = []
    for _ in range(m):
        ln = struct.unpack_from("<H", d, p)[0]
        text = d[p + 2:p + 2 + 2 * ln].decode("utf-16-le", "replace")
        p += 2 + 2 * ln
        ln = struct.unpack_from("<H", d, p)[0]
        cue = d[p + 2:p + 2 + ln].decode("latin-1")
        p += 2 + ln
        _colour, _unk, spans = struct.unpack_from("<III", d, p)
        p += 12
        if spans:
            p += 4 + 8 * struct.unpack_from("<I", d, p)[0]
        recs.append((text, cue))
    if p != len(d):
        raise ValueError("%s: %d trailing bytes" % (path, len(d) - p))
    return ids, recs


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    ids, recs = read(sys.argv[1])
    needle = sys.argv[2].lower() if len(sys.argv) > 2 else None
    by_index = {v: k for k, v in ids.items()}
    for i, (text, cue) in enumerate(recs):
        name = by_index.get(i, "-")
        if needle and not any(needle in x.lower() for x in (name, cue, text)):
            continue
        print("%-16s %-24s %s" % (name, cue, text))


if __name__ == "__main__":
    main()
