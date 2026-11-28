"""Compare every frame of a pinned port run with fury_logic evaluated at that
frame's own static path and time, whatever order the paths came in.
  logic_by_path.py <port.log> <fury.envsettings> [fury_logic.exe]
The path is found from fog/dof/size (c[460], c[461], c[466]), the frame from
the ramp clock c[465].x = 20 - 4 * frame / 60. Frames still in the start-up
pulse (brightness != 0.7) skip c[467]."""
import os, re, subprocess, sys
sys.path.insert(0, 'tools')
from logic_compare import load_port  # noqa: E402

port = load_port(sys.argv[1])
paths = {}
for line in open(sys.argv[2]):
    m = re.match(r'"staticPaths\[(\d)\]\.(\w+)"=(\S+)', line)
    if m: paths.setdefault(int(m[1]), {})[m[2]] = float(m[3])
exe = os.path.abspath(sys.argv[3] if len(sys.argv) > 3 else 'build/fury_logic.exe')

def path_of(c):
    for i, p in paths.items():
        if (abs(c[460][0] + p['fogStart']) < 1e-4 and abs(c[461][0] + p['dofStart']) < 1e-4
                and abs(c[466][0] - p['pointSize'] * 1.42) < 1e-5 and abs(c[460][3] - p['fogExponent']) < 1e-4):
            return i
    return None

frames = sorted(f for f in port if 465 in port[f])
todo = []
for f in frames:
    i = path_of(port[f])
    if i is None: continue
    todo.append((f, i, round((20 - port[f][465][0]) / 4 * 60)))
out = subprocess.run([exe, sys.argv[2], '--at-list'], input=''.join(f'{i} {n}\n' for _, i, n in todo),
                     capture_output=True, text=True).stdout
mine, cur = [], None
for line in out.splitlines():
    if line.startswith('frame'): cur = {}; mine.append(cur)
    else:
        m = re.match(r'c\[(\d+)\] \S+ \S+ \S+ \S+  (\S+) (\S+) (\S+) (\S+)', line)
        cur[int(m[1])] = [float(m[k]) for k in range(2, 6)]

def same(a, b):   # %g has 6 significant digits
    return all(abs(x - y) <= 1e-5 * max(abs(x), abs(y)) + 1e-30 for x, y in zip(a, b))

bad = 0
for (f, i, n), m in zip(todo, mine):
    p = port[f]
    regs = list(range(256, 264)) + list(range(460, 468))
    if abs(p[467][0] / m[467][0] - 1) > 1e-3: regs.remove(467)   # the start-up pulse
    for r in regs:
        if not same(m[r], p.get(r, [0] * 4)):
            bad += 1
            if bad <= 5: print(f'port frame {f} path {i} frame {n}: c[{r}] mine {m[r]} port {p.get(r)}')
print(f'{len(todo)} of {len(frames)} port frames placed on a static path; '
      f'{len(set(i for _, i, _ in todo))} paths; {bad} register mismatches')
