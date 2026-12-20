#!/usr/bin/env python3
"""Frame comparison between two runs of the port, scene by scene (step N6, docs/recompilation.md): how repeatable
a run is, or a build against the shots an earlier build left (--diff-only after renaming its directory).

    python3 tools/frame_compare.py                        # Bag End, two runs
    python3 tools/frame_compare.py Shire/Hobbiton Bree    # areas by warp, as tools/area_sweep.py names them
    python3 tools/frame_compare.py --diff-only            # diff the shots already taken

Each run is a new game (scripted pad, FOTR_SKIP_MOVIES=1), optionally warped (FOTR_WARP at swap --warp-at), with
FOTR_FIXED_STEP=1 at 30 FPS so that a swap number is the same game state on both runs, and FOTR_SHOT_AT taking the
frame each listed Swap presented. Shots go to build/compare/<scene>/<renderer>/sNNNNNN.bmp; for each pair the
tool writes A | B | difference (x4) to build/compare/<scene>/diff/ and a table to build/compare/<scene>/report.md,
and all scenes to build/compare/summary.md.

Metrics per frame: mean absolute difference per channel (0-255), the share of pixels whose largest channel
difference is over --threshold, PSNR, and the box around those pixels.
"""
import argparse, math, os, re, shutil, signal, struct, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from area_sweep import TEXT, areas  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'build/compare'


# ---- BMP (24-bit, as runtime/display.c writes it)

def read_bmp(path):
    b = Path(path).read_bytes()
    off, = struct.unpack_from('<I', b, 10)
    w, h, _, bpp = struct.unpack_from('<iiHH', b, 18)
    if bpp != 24: raise ValueError(f'{path}: {bpp} bpp')
    row = (w * 3 + 3) & ~3
    flip = h > 0
    h = abs(h)
    rows = [b[off + y * row: off + y * row + w * 3] for y in range(h)]
    if flip: rows.reverse()
    return w, h, b''.join(rows)          # top-down BGR


def write_bmp(path, w, h, bgr):
    row = (w * 3 + 3) & ~3
    pad = b'\0' * (row - w * 3)
    data = b''.join(bgr[y * w * 3:(y + 1) * w * 3] + pad for y in range(h - 1, -1, -1))
    hdr = struct.pack('<2sIHHI', b'BM', 54 + len(data), 0, 0, 54)
    info = struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, len(data), 2835, 2835, 0, 0)
    Path(path).write_bytes(hdr + info + data)


def compare(a_path, b_path, diff_path, threshold):
    wa, ha, a = read_bmp(a_path)
    wb, hb, b = read_bmp(b_path)
    if (wa, ha) != (wb, hb):
        return dict(size=f'{wa}x{ha} vs {wb}x{hb}', mad=float('nan'), over=float('nan'), psnr=0.0, box=None)
    n = wa * ha
    d = bytes(abs(x - y) for x, y in zip(a, b))
    total = sum(d)
    sq = sum(v * v for v in d)
    over = 0
    x0, y0, x1, y1 = wa, ha, -1, -1
    big = bytearray(n * 3)
    for i in range(n):
        m = max(d[3 * i], d[3 * i + 1], d[3 * i + 2])
        if m > threshold:
            over += 1
            y, x = divmod(i, wa)
            if x < x0: x0 = x
            if x > x1: x1 = x
            if y < y0: y0 = y
            if y > y1: y1 = y
        v = min(255, m * 4)
        big[3 * i:3 * i + 3] = bytes((v, v, v))
    if diff_path:
        rows = []
        for y in range(ha):
            s = slice(y * wa * 3, (y + 1) * wa * 3)
            rows.append(a[s] + b[s] + bytes(big[s]))
        write_bmp(diff_path, wa * 3, ha, b''.join(rows))
    mse = sq / (n * 3)
    return dict(size=f'{wa}x{ha}', mad=total / (n * 3), over=100.0 * over / n,
                psnr=99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse),
                box=(x0, y0, x1, y1) if x1 >= 0 else None)


# ---- runs

def run(scene, renderer, args, tag):
    d = OUT / scene / tag
    if d.exists(): shutil.rmtree(d)
    d.mkdir(parents=True)
    shots = list(range(args.first, args.last + 1, args.every))
    pad = ['300:10', '310:0', '360:10000', '370:0']          # START, then A: a new game (as tools/area_sweep.py)
    env = dict(os.environ, FOTR_SKIP_MOVIES='1', FOTR_FIXED_STEP='1', FOTR_60FPS='0',
               FOTR_SHOT=str(d), FOTR_SHOT_AT=f'{args.first}-{args.last}/{args.every}', FOTR_SCALE='1',
               FOTR_WIDESCREEN='0')
    if scene != 'BagEnd':
        region, area = scene.split('_', 1)
        env.update(FOTR_WARP=f'{area},{region},{TEXT[region]}', FOTR_ARENA_AT=str(args.warp_at))
        for p in range(args.warp_at + 50, args.last, 90): pad += [f'{p}:10000', f'{p + 10}:0']   # A: the world map
    env['FOTR_PAD'] = ','.join(pad)
    t0 = time.time()
    last = d / f's{shots[-1]:06d}.bmp'
    with open(d / 'stderr.log', 'w') as log:
        p = subprocess.Popen([str(ROOT / 'build/bin/fotr')], cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
        while p.poll() is None and not last.exists() and time.time() - t0 < args.timeout: time.sleep(0.5)
        time.sleep(0.5)
        if p.poll() is None:
            p.send_signal(signal.SIGINT)
            try: p.wait(timeout=8)
            except subprocess.TimeoutExpired: p.kill(); p.wait()
    got = sorted(d.glob('s*.bmp'))
    print(f'  {tag}: {len(got)}/{len(shots)} shots in {time.time() - t0:.0f} s', flush=True)
    return d


def diff_scene(scene, a_tag, b_tag, args):
    sd = OUT / scene
    a_dir, b_dir, dd = sd / a_tag, sd / b_tag, sd / 'diff'
    if dd.exists(): shutil.rmtree(dd)
    dd.mkdir(parents=True)
    names = sorted({p.name for p in a_dir.glob('s*.bmp')} & {p.name for p in b_dir.glob('s*.bmp')})
    rows = []
    for name in names:
        r = compare(a_dir / name, b_dir / name, dd / name, args.threshold)
        r['swap'] = int(name[1:7])
        rows.append(r)
    with open(sd / 'report.md', 'w') as f:
        f.write(f'# {scene}: {a_tag} vs {b_tag}\n\nFixed step, 30 FPS. A pixel differs when a channel differs by '
                f'more than {args.threshold}. Images: diff/sNNNNNN.bmp ({a_tag} | {b_tag} | difference x4).\n\n'
                '| Swap | Mean abs diff | Pixels differing | PSNR (dB) | Box of differences |\n|---|---|---|---|---|\n')
        for r in rows:
            box = '' if not r['box'] else '({},{})-({},{})'.format(*r['box'])
            f.write(f"| {r['swap']} | {r['mad']:.2f} | {r['over']:.2f}% | {r['psnr']:.1f} | {box} |\n")
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('only', nargs='*', help='BagEnd (default), regions or Region/Area')
    ap.add_argument('--diff-only', action='store_true')
    ap.add_argument('--first', type=int, default=600)
    ap.add_argument('--last', type=int, default=2400)
    ap.add_argument('--every', type=int, default=300)
    ap.add_argument('--warp-at', type=int, default=450)
    ap.add_argument('--timeout', type=int, default=240)
    ap.add_argument('--threshold', type=int, default=16)
    args = ap.parse_args()
    tags = ('native', 'native-2')
    renderers = ('native', 'native')
    sel = [s for s in args.only if s != 'BagEnd']
    scenes = (['BagEnd'] if not args.only or 'BagEnd' in args.only else []) + \
             ([f'{r}_{a}' for r, a in areas(sel)] if sel else [])
    summary = []
    for scene in scenes:
        print(f'{scene}', flush=True)
        if not args.diff_only:
            for r, t in zip(renderers, tags): run(scene, r, args, t)
        rows = diff_scene(scene, *tags, args)
        worst = max(rows, key=lambda r: r['over']) if rows else None
        summary.append((scene, len(rows), worst))
        if worst: print(f"  worst: swap {worst['swap']}, {worst['over']:.2f}% of pixels, PSNR {worst['psnr']:.1f} dB")
    with open(OUT / 'summary.md', 'w') as f:
        f.write(f'# Frame comparison, {tags[0]} vs {tags[1]}\n\n| Scene | Frames | Worst swap | Pixels differing | '
                'PSNR (dB) |\n|---|---|---|---|---|\n')
        for scene, n, w in summary:
            f.write(f"| {scene} | {n} | {w['swap'] if w else ''} | {w['over']:.2f}% | {w['psnr']:.1f} |\n" if w
                    else f'| {scene} | 0 | | | |\n')


if __name__ == '__main__':
    main()
