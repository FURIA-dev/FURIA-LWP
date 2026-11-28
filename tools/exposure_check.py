"""The exposure (src/fury_logic.h FuryExposure), computed offline and on its
own: the game's read rectangle, the luma of those pixels in a target dump,
and the rule from the adapted value to draw 25's fc3 and draw 22's gate.

  exposure_check.py luma <frame.rec> <dump dir> [<trace>]
      The read rectangle from the ladder's size (the code's rule, written
      again here) and from the record's last ladder draw (where its quad
      lands: c[467]); the luma of those pixels in <dump dir>/target<id>.rgba
      (fury_replay --final, or the record's last ladder target dumped some
      other way). With <trace> (fury_frames --exposure-trace of the same
      frame, <frames> 0), its last row's next_luma must equal it bit for bit.
  exposure_check.py rule <frame.rec>...
      Per record: the gate draw (c[0] = 0.9, 1.77, 0.33) and the resolve
      after it (fc3); every float32 adapted value a whose scale(a) is fc3
      bit for bit (fc3 does not fix a: several do), and how many of them
      also give the recorded c[2..5].y bit for bit (consistent: at least
      one adapted value gives both constants).
  exposure_check.py equilibrium <frame.rec> <trace>
      The record's fc3 against 4 - min(20 * L, 3), L the luma of the
      record's own ladder (<trace>'s next_luma, fury_frames ... 0).
Exit status 1 when a comparison fails.

Float32 throughout, each operation rounded once as the PPU does it (the
fused ones exactly, through fractions).
"""
import os, struct, sys
from fractions import Fraction

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rec_dump import records

f32 = np.float32


def bits(x):
    return struct.unpack('<I', struct.pack('<f', float(x)))[0]


def from_bits(u):
    return f32(struct.unpack('<f', struct.pack('<I', u))[0])


def round32(q):
    """The float32 nearest the exact rational q (ties to even)."""
    c = f32(float(q))
    best = None
    for d in (-1, 0, 1):
        u = bits(c) + d if float(c) >= 0 else bits(c) - d
        v = from_bits(u & 0xFFFFFFFF)
        if not np.isfinite(v):
            continue
        e = abs(Fraction(float(v)) - q)
        if best is None or e < best[0] or (e == best[0] and bits(v) % 2 == 0):
            best = (e, v)
    return best[1]


def mul(a, b): return round32(Fraction(float(a)) * Fraction(float(b)))
def add(a, b): return round32(Fraction(float(a)) + Fraction(float(b)))
def sub(a, b): return round32(Fraction(float(a)) - Fraction(float(b)))
def div(a, b): return round32(Fraction(float(a)) / Fraction(float(b)))
def fma(a, c, b): return round32(Fraction(float(a)) * Fraction(float(c)) + Fraction(float(b)))   # a*c + b, once


def read_rect(w, h):
    """The chain runner's ladder (0x40A04..0x41714): the final pass's size and
    where it writes, which the CPU then reads; the viewport fraction (1, 1, 0, 0)."""
    c, r = w, h
    if c != 1 and r != 1:
        c, r = c // 2, r // 2
        while True:
            nc, nr = max(c // 2, 1), max(r // 2, 1)
            if nc != 1: nc = (nc + 1) & ~1
            if nr != 1: nr = (nr + 1) & ~1
            if c == 1 or r == 1:
                break
            c, r = nc, nr
    fx = div(add(sub(f32(w), f32(16)), f32(0)), f32(w))
    fy = div(add(sub(f32(h), f32(16)), f32(0)), f32(h))
    return int(mul(f32(w), fx)), int(mul(f32(h), fy)), c, r


def luma(px):
    """px: rows x cols x 4 bytes (R, G, B, A). 0x41720..0x41898."""
    k = from_bits(0x3b808081)
    s = [f32(0)] * 4
    for row in px:
        for p in row:
            s = [add(s[i], mul(f32(int(p[i])), k)) for i in range(4)]
    n = f32(px.shape[0] * px.shape[1])
    est = div(f32(1), n)                       # vrefp, as the reference port's helper
    e = f32(-float(fma(est, n, f32(-1))))      # vnmsubfp: -(est * n - 1)
    rcp = fma(e, est, est)
    w = [from_bits(0x3e99999a), from_bits(0x3f170a3d), from_bits(0x3de147ae), f32(0)]
    m = [mul(mul(rcp, s[i]), w[i]) for i in range(4)]
    return add(add(add(m[0], m[1]), m[2]), m[3])


def fsel_min(a, lim):
    return lim if float(sub(a, lim)) >= 0 else a


RATE, BOOST, CLAMP, MAXB, BLOOM, FRAME = from_bits(0x3ccccccd), f32(20), f32(3), f32(4), f32(8.75), f32(1)


def scale(a):
    return sub(MAXB, fsel_min(mul(BOOST, a), CLAMP))


def gate(a):
    return mul(sub(f32(1), fsel_min(mul(a, mul(BLOOM, f32(0.25))), f32(1))), mul(FRAME, f32(1)))


def frame_draws(path):
    """Per draw: its first target, PS constants, VS constants c[466..467]."""
    out, draw, d = {'sizes': {}}, 0, {}   # d: the state as it stands, kept per draw at its DRAW
    for op, p in records(path):
        if op == 'MARK':
            draw = struct.unpack_from('<I', p, 0)[0]
            if draw >= 0xFFFE0000: draw = -1   # a variant of draw 1 (fury_rec.h): not the frame's
        if op == 'DRAW' and draw > 0:
            out[draw] = dict(d)
        if draw < 0: continue
        if op == 'BIND_TARGETS':
            n = struct.unpack_from('<I', p, 0)[0]
            d['target'] = struct.unpack_from('<I', p, 8)[0] if n else 0
        elif op == 'PS_CONST':
            d['ps'] = [struct.unpack_from('<4f', p, 16 * i) for i in range(len(p) // 16)]
            d['ps_bits'] = [struct.unpack_from('<4I', p, 16 * i) for i in range(len(p) // 16)]
        elif op == 'VS_CONST':
            d['c466'] = struct.unpack_from('<4f', p, 16 * 466); d['c467'] = struct.unpack_from('<4f', p, 16 * 467)
        elif op == 'TARGET_CREATE':
            i, fmt, w, h = struct.unpack_from('<4I', p, 0)
            out['sizes'][i] = (w, h)
    return out


def gate_draw(d):
    for k in sorted(x for x in d if isinstance(x, int)):
        ps = d[k].get('ps')
        if ps and len(ps) >= 6 and abs(ps[0][0] - 0.9) < 1e-6 and abs(ps[0][1] - 1.77) < 1e-6 and abs(ps[0][2] - 0.33) < 1e-6:
            return k
    return None


def main():
    cmd = sys.argv[1]
    ok = True
    if cmd == 'luma':
        rec, dump = sys.argv[2], sys.argv[3]
        d = frame_draws(rec)
        g = gate_draw(d)
        last = g - 1
        tid = d[last]['target']
        w, h = d['sizes'][tid]
        x, y, c, r = read_rect(w, h)
        # Where the record's last ladder pass lands: clip x = v * c467.x + c467.z
        # over v in 0..1 (y likewise, downward), as pixels of the target.
        a = d[last]['c467']
        x0, x1 = sorted(((a[2] + 1) / 2 * w, (a[0] + a[2] + 1) / 2 * w))
        y0, y1 = sorted(((1 - a[3]) / 2 * h, (1 - (a[1] + a[3])) / 2 * h))
        quad = (round(x0), round(y0), round(x1 - x0), round(y1 - y0))
        print(f'{rec}: gate draw {g}, ladder target {tid} {w}x{h}; read rectangle (code) {x},{y} {c}x{r}; '
              f'the last pass writes {quad[0]},{quad[1]} {quad[2]}x{quad[3]}')
        ok &= quad == (x, y, c, r)
        b = open(os.path.join(dump, f'target{tid}.rgba'), 'rb').read()
        dw, dh = struct.unpack_from('<II', b, 0)
        img = np.frombuffer(b, np.uint8, offset=8).reshape(dh, dw, 4)
        px = img[y:y + r, x:x + c]
        L = luma(px)
        print(f'  pixels {px.reshape(-1, 4).tolist()}; luma {float(L):.9g} ({bits(L):08x})')
        if len(sys.argv) > 4:
            row = open(sys.argv[4]).read().split('\n')[1].split()
            t = f32(float(row[5]))
            same = bits(t) == bits(L)
            print(f'  fury_frames read {float(t):.9g} ({bits(t):08x}): {"EQUAL" if same else "DIFFERENT"}')
            ok &= same
    elif cmd == 'rule':
        for rec in sys.argv[2:]:
            d = frame_draws(rec)
            g = gate_draw(d)
            fc3 = from_bits(d[g + 3]['ps_bits'][3][0])
            ys = {d[g]['ps_bits'][i][1] for i in range(2, 6)}
            y = from_bits(ys.pop()) if len(ys) == 1 else None
            # every a with scale(a) == fc3: around (4 - fc3) / 20
            a0 = f32((4.0 - float(fc3)) / 20.0)
            cands = [from_bits(bits(a0) + k) for k in range(-64, 65)]
            hits = [a for a in cands if bits(scale(a)) == bits(fc3)]
            gates = sorted({bits(gate(a)) for a in hits})
            both = [a for a in hits if y is not None and bits(gate(a)) == bits(y)]
            match = bool(both)
            print(f'{os.path.basename(rec)}: fc3 {float(fc3):.9g} ({bits(fc3):08x}), gate {float(y):.9g} ({bits(y):08x}); '
                  f'{len(hits)} adapted values give fc3 ({float(hits[0]):.9g}..{float(hits[-1]):.9g}), their gates '
                  f'{["%08x" % u for u in gates]}; {len(both)} give both: {"CONSISTENT" if match else "INCONSISTENT"}')
            ok &= bool(match)
    elif cmd == 'equilibrium':
        rec, trace = sys.argv[2], sys.argv[3]
        d = frame_draws(rec)
        g = gate_draw(d)
        fc3 = from_bits(d[g + 3]['ps_bits'][3][0])
        L = f32(float(open(trace).read().split('\n')[1].split()[5]))
        eq = scale(L)
        print(f'{os.path.basename(rec)}: fc3 {float(fc3):.6f}; own ladder luma {float(L):.6f}: equilibrium {float(eq):.6f} '
              f'(difference {float(eq) - float(fc3):+.4f}); fc3 needs adapted {(4 - float(fc3)) / 20:.6f}')
    else:
        print(__doc__); return 2
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
