"""Check a strip opcode's draws (fury_logic --strips) against a frame.rec.

    fury_logic --strips <op> <W> <H> > strips.txt
    fx_strips.py <frame.rec> <strips.txt> <first draw>

Draw numbers as tools/rec_dump.py prints them. For strip i and draw
first + i, compares byte for byte:
- the 4 recorded vertices (32-byte stride: position x, y, 0, 1, then
  texcoord u, v, 0, 1) with the strip's quad;
- the viewport transform the draw engine appends to the vertex constants
  (c[512] scale, c[513] translate: rsx_draw_engine.c) with the one it makes
  from the strip's cellGcmSetViewport(x, y, w, h, 0, 1) (0x45FDA0: scale
  w/2, -h/2, 0.5; offset x + w/2, y + h/2, 0.5) over the bound target, in
  pixels (target size / sample grid).
"""
import struct
import sys

import numpy as np

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_dump import records  # noqa: E402

f32 = np.float32


def gcm_viewport(x, y, w, h):
    half = f32(0.5)
    zmin, zmax = f32(0), f32(1)
    sx, sy = f32(w) * half, f32(h) * half
    scale = (sx, -sy, (zmax - zmin) * half)
    offset = (sx + f32(x), sy + f32(y), (zmin + zmax) * half)
    return scale, offset


def engine_tail(scale, offset, W, H, aa_sx, aa_sy):
    """rsx_draw_engine.c's viewport epilogue, float for float."""
    Wv, Hv = f32(W) / f32(aa_sx), f32(H) / f32(aa_sy)
    hw, hh = Wv * f32(0.5), Hv * f32(0.5)
    return [scale[0] / hw, -(scale[1] / hh), scale[2], f32(0),
            (offset[0] - hw) / hw, -((offset[1] - hh) / hh), offset[2], f32(0)]


def main():
    rec, strips_path, first = sys.argv[1], sys.argv[2], int(sys.argv[3])
    strips = []
    for line in open(strips_path, encoding='utf-8'):
        t = line.split()
        if t and t[0] == 'strip':
            strips.append(([int(v) for v in t[3:7]], [int(w, 16) for w in t[7:23]]))
    targets, grid, bound, vs, draw = {}, (1, 1), None, None, 0
    got = {}
    for op, p in records(rec):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE': targets[w(0)] = (w(2), w(3))
        elif op == 'SAMPLE_GRID': grid = (w(0), w(1))
        elif op == 'BIND_TARGETS': bound = w(2) if w(0) else None
        elif op == 'VS_CONST': vs = p
        elif op == 'MARK': draw = w(0)
        elif op == 'DRAW' and first <= draw < first + len(strips):
            topo, n, stride, ni = struct.unpack_from('<4I', p)
            got[draw] = (p[16:16 + n * stride], stride, vs[512 * 16:512 * 16 + 32], targets[bound], grid)
    same, bad = 0, []
    for i, (vp, words) in enumerate(strips):
        d = first + i
        if d not in got:
            bad.append(f'draw {d}: not in the record'); continue
        verts, stride, tail, (W, H), (gx, gy) = got[d]
        want = b''.join(struct.pack('<4I4I', words[4 * k], words[4 * k + 1], 0, 0x3F800000,
                                    words[4 * k + 2], words[4 * k + 3], 0, 0x3F800000) for k in range(4))
        want_tail = np.array(engine_tail(*gcm_viewport(*vp), W, H, gx, gy), dtype=np.float32).tobytes()
        if stride != 32 or verts != want or tail != want_tail:
            bad.append(f'draw {d} strip {i} viewport {vp}: '
                       f'{"vertices differ " if verts != want else ""}{"c[512..513] differ" if tail != want_tail else ""}'
                       f'{"" if stride == 32 else f" stride {stride}"}\n'
                       f'   rec  {struct.unpack("<8f", tail)}\n   mine {struct.unpack("<8f", want_tail)}')
        else:
            same += 1
    print(f'{same} of {len(strips)} strips identical (draws {first}..{first + len(strips) - 1})')
    for b in bad[:10]: print(b)
    return 0 if same == len(strips) else 1


if __name__ == '__main__':
    sys.exit(main())
