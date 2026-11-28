# Diff an RPCS3 capture's vertex constants for one draw (rrc_vp.py output)
# against the port's RSX_ENGINE_VTXDUMP_MINREFS log, at the port frame whose
# constant c[KEY].x is closest to the capture's (default 461: the Fury menu
# background's per-section frame clock).
#   python vpconst_cmp.py <rrc_vp output> <port stderr> [key]
import re, sys
key = int(sys.argv[3]) if len(sys.argv) > 3 else 461
r = {}
for l in open(sys.argv[1]):
    m = re.match(r'c\[(\d+)\] = \((.*)\)', l)
    if m: r[int(m.group(1))] = tuple(float(x) for x in m.group(2).split(','))
frames = {}
for l in open(sys.argv[2], errors='replace'):
    m = re.match(r'\[rsx vtxconst\] (\d+) c\[(\d+)\] = (\S+) (\S+) (\S+) (\S+)', l)
    if m: frames.setdefault(int(m.group(1)), {})[int(m.group(2))] = tuple(map(float, m.groups()[2:]))
best = min((f for f in frames if key in frames[f]), key=lambda f: abs(frames[f][key][0] - r[key][0]))
p = frames[best]
print('port frame', best, 'c[%d].x' % key, p[key][0], 'capture', r[key][0])
for c in sorted(set(r) | set(p)):
    a = r.get(c, (0, 0, 0, 0)); b = p.get(c, (0, 0, 0, 0))
    d = max(abs(x - y) for x, y in zip(a, b))
    print(c, a, b, '' if d < 1e-4 else '  <-- DIFF')
