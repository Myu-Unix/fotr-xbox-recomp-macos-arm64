"""Ad-hoc lookup: printable strings containing a word in a .xpb file, each with the XPR0 block it falls in.

    python3 scan.py unpackedISO/Scenes/Shire/Bag_End/Media/Resources.xpb fireplace
"""
import re
import sys
from bisect import bisect_right


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip())
    path, word = sys.argv[1], sys.argv[2].lower()
    with open(path, "rb") as f:
        data = f.read()

    # XPR0 block starts, and the printable strings with their offsets
    xpr0_offsets = [m.start() for m in re.finditer(b"XPR0", data)]
    for m in re.finditer(rb"[ -~]{4,}", data):
        s = m.group().decode("utf-8", "ignore")
        if word not in s.lower():
            continue
        i = bisect_right(xpr0_offsets, m.start()) - 1
        print(s)
        print("  string @", hex(m.start()))
        print("  XPR0   @", hex(xpr0_offsets[i]) if i >= 0 else "none (before the first block)")
        print()


if __name__ == "__main__":
    main()
