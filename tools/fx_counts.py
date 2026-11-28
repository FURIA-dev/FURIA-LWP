"""Compare the sub-effect scripts' draw counts per frame with a port run.

    fx_counts.py <port csv> <fury_logic output> [mismatches to print] [--offset N]

The csv (perf run, columns frame,ms,draws,...) is a --fury-bg-seed
--fury-bg-pin run: a menu frame is 51 draws plus the script's. fury_logic's
frame lines end in "draws N", the draws its script step adds. Frames before
the csv's first plain 51 (boot, fade-in) are not compared. The only free
parameter is the offset: the csv row of fury_logic's frame 0, chosen where
the most frames agree (rows 0 .. first plain 51), or given with --offset;
rows before it are then not compared either.

From fury_logic's own start the scripts' picks depart from menu_1.csv: the
port's boot spends rand() calls, path time and clock the logic does not
model. With fury_logic's start-state options, fitted to the port's boot
(113 rand calls, clip frame 250, clock >= 100 frames), not derived, all
7188 frames from the port's first menu script (row 435) to the end agree:
    build/fury_logic.exe GAME_DERIVED_do_not_share/extracted/fury.envsettings 7200 \\
        --skip-rands 113 --clip-frame 250 --clock-frames 250 > fx.txt
    python tools/fx_counts.py \\
        $FURIA_REF/work/perf/baseline_20261102/menu_1.csv fx.txt 10 --offset 435
"""
import csv
import re
import sys


def main():
    args = sys.argv[1:]
    fixed = None
    if '--offset' in args:
        k = args.index('--offset'); fixed = int(args[k + 1]); del args[k:k + 2]
    rows = list(csv.DictReader(open(args[0], encoding='utf-8')))
    port = [int(r['draws']) for r in rows]
    show = int(args[2]) if len(args) > 2 else 10
    mine, ops = [], []
    for line in open(args[1], encoding='utf-8'):
        if line.startswith('frame'):
            m = re.search(r' fx (\S+) seed \S+ draws (\d+)', line)
            ops.append(m.group(1)); mine.append(int(m.group(2)))
    first51 = port.index(51)
    best = None
    for off in [fixed] if fixed is not None else range(0, first51 + 1):   # logic frame 0 at csv row `off`
        start = max(first51, off)
        n = min(len(port), off + len(mine)) - start
        eq = sum(port[f] - 51 == mine[f - off] for f in range(start, start + n))
        if best is None or eq > best[1]:
            best = (off, eq, n, start)
    off, eq, n, start = best
    print(f'offset {off} (csv row of fury_logic frame 0); compared csv rows {start}..{start + n - 1}: '
          f'{n} frames, {eq} equal')
    if start + n < len(port):
        print(f'fury_logic output ends before the csv: {len(port) - start - n} rows not compared')
    bad = [f for f in range(start, start + n) if port[f] - 51 != mine[f - off]]
    for f in bad[:show]:
        lo, hi = max(start, f - 3), min(start + n, f + 4)
        print(f'csv row {f} (logic frame {f - off}): port +{port[f] - 51}, logic +{mine[f - off]} op {ops[f - off]};'
              f' port {[p - 51 for p in port[lo:hi]]} logic {mine[lo - off:hi - off]} rows {lo}..{hi - 1}')
    return 0 if not bad and start + n == len(port) else 1


if __name__ == '__main__':
    sys.exit(main())
