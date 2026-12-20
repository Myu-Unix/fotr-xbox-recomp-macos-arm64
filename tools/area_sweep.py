#!/usr/bin/env python3
"""Load every area of the game in the port, one run each, and report what happened (docs/runtime.md).

    python3 tools/area_sweep.py                       # all areas, native renderer
    python3 tools/area_sweep.py Shire Moria/Abyss     # a region, or one area
    python3 tools/area_sweep.py --seconds 90          # a longer run in each area

Each run: a new game (scripted pad), the warp at swap --warp-at (FOTR_WARP=area,region,text with the region's own
loading text, FOTR_ARENA_AT), A pressed every ~3 s for the world map, then Ctrl-C after --seconds. Results go to
build/sweep/<renderer>/<Region>_<Area>/ (stderr log, screenshots every 10 s, freeze reports) and a table in
build/sweep/<renderer>/summary.md. An area counts as reached when frames go on well after the warp.
"""
import argparse, glob, os, re, shutil, signal, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCENES = ROOT / 'unpackedISO/Scenes'
TEXT = {                                   # each region's loading text ID, as the game's own transitions use it
    'Shire': 'Trans_Hobbiton_Night', 'Old_Forest': 'Trans_Shire_OldForest', 'Bree': 'Trans_OldForest_Bree',
    'Weathertop': 'Trans_Bree_Weathertop', 'Rivendell': 'Trans_Weathertop_Rivendell',
    'Moria': 'Trans_Rivendell_Moria', 'Lothlorien': 'Trans_Moria_Lothlorien',
    'River_Anduin': 'Trans_Lothlorien_Anduin',
}

def areas(selected):
    out = []
    for region in sorted(TEXT):
        for a in sorted(p.name for p in (SCENES / region).iterdir() if p.is_dir()):
            key = f'{region}/{a}'
            if not selected or region in selected or key in selected: out.append((region, a))
    return out

def run(region, area, args, outdir):
    d = outdir / f'{region}_{area}'
    if d.exists(): shutil.rmtree(d)
    (d / 'shots').mkdir(parents=True)
    pad = ['300:10', '310:0', '360:10000', '370:0']          # START, then A: a new game
    for p in range(args.warp_at + 50, args.warp_at + 3000, 90): pad += [f'{p}:10000', f'{p + 10}:0']
    env = dict(os.environ, FOTR_SKIP_MOVIES='1', FOTR_FPSLOG='1',
               FOTR_WARP=f'{area},{region},{TEXT[region]}', FOTR_ARENA_AT=str(args.warp_at),
               FOTR_PAD=','.join(pad), FOTR_SHOT=f'{d / "shots"}:10')
    before = set(glob.glob(str(ROOT / 'build/hang-*.log')))
    t0 = time.time()
    with open(d / 'stderr.log', 'w') as log:
        p = subprocess.Popen([str(ROOT / 'build/bin/fotr')], cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            p.wait(timeout=args.seconds)
            ended = f'exited by itself ({p.returncode})'
        except subprocess.TimeoutExpired:
            p.send_signal(signal.SIGINT)
            try:
                p.wait(timeout=8)
                ended = 'quit on Ctrl-C' if p.returncode in (0, 130) else f'Ctrl-C, exit {p.returncode}'
            except subprocess.TimeoutExpired:
                p.kill(); p.wait()
                ended = 'KILLED: Ctrl-C did not end it'
    hangs = sorted(set(glob.glob(str(ROOT / 'build/hang-*.log'))) - before)
    for h in hangs: shutil.move(h, d / Path(h).name)
    text = (d / 'stderr.log').read_text(errors='replace')
    swaps = [int(m) for m in re.findall(r'\(swap (\d+)\)', text)]
    rates = re.findall(r'([\d.]+) swaps/s \(swap (\d+)\)', text)
    after = [float(r) for r, s in rates if int(s) > args.warp_at + 600]
    gpu = sorted(g for g in set(re.findall(r'^\[gpu\] (.*)$', text, re.M))     # not the device line, not the counts
                 if not g.startswith('Vulkan') and not re.match(r'\d+ kickoffs', g))
    errors = sorted(set(re.findall(r'^(\*\*\*.*|.*Failed to find start area.*|.*guest fault.*)$', text, re.M)))
    last = max(swaps) if swaps else 0
    reached = last > args.warp_at + 900
    return dict(region=region, area=area, last=last, fps=(sum(after) / len(after)) if after else 0.0,
                reached=reached, hangs=len(hangs), ended=ended, gpu=gpu, errors=errors, secs=time.time() - t0)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('only', nargs='*', help='regions or Region/Area (default: all)')
    ap.add_argument('--renderer', default='native', help='a label for the output directory, build/sweep/<label>/')
    ap.add_argument('--seconds', type=int, default=100)
    ap.add_argument('--warp-at', type=int, default=600)
    args = ap.parse_args()
    outdir = ROOT / 'build/sweep' / args.renderer
    outdir.mkdir(parents=True, exist_ok=True)
    todo = areas(set(args.only))
    results = []
    for i, (region, area) in enumerate(todo):
        r = run(region, area, args, outdir)
        results.append(r)
        status = 'ok' if r['reached'] and not r['hangs'] and not r['ended'].startswith('KILLED') else 'PROBLEM'
        print(f'[{i + 1}/{len(todo)}] {region}/{area}: {status}; swap {r["last"]}, {r["fps"]:.1f}/s after the warp, '
              f'{r["hangs"]} freeze reports, {r["ended"]}; {len(r["gpu"])} renderer messages', flush=True)
        write_summary(outdir, results, args)

def write_summary(outdir, results, args):
    lines = [f'# Area sweep, renderer {args.renderer}', '',
             f'New game, warp at swap {args.warp_at}, {args.seconds} s a run. Reached: frames up to at least swap '
             f'{args.warp_at + 900}.', '',
             '| Area | Reached | Last swap | Swaps/s after | Freezes | End | Renderer messages | Errors |',
             '|---|---|---|---|---|---|---|---|']
    for r in results:
        lines.append(f'| {r["region"]}/{r["area"]} | {"yes" if r["reached"] else "**no**"} | {r["last"]} | '
                     f'{r["fps"]:.1f} | {r["hangs"] or ""} | {r["ended"]} | {"<br>".join(r["gpu"])} | '
                     f'{"<br>".join(r["errors"])} |')
    (outdir / 'summary.md').write_text('\n'.join(lines) + '\n')

if __name__ == '__main__':
    main()
