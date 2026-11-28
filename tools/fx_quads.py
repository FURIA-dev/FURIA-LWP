"""Check a blend or quad opcode's draw (fury_logic --fx) against a frame.rec.

    fury_logic --fx <op> <seed> <W> <H> > fx.txt
    fx_quads.py <frame.rec> <fx.txt> <draw> [--like <rec> <draw>]

Draw numbers as tools/rec_dump.py prints them; <draw> is the opcode's draw,
the 5 chain draws are draw-5 .. draw-1 (chain level L is what draw-5+L
writes: 640x360 >> L, 1080p 960x540 >> L). Compares byte for byte:
- the viewport transform the draw engine appends to the vertex constants
  (c[512] scale, c[513] translate: rsx_draw_engine.c) with the one it makes
  from fury_logic's cellGcmSetViewport(x, y, w, h, 0, 1) over the bound target
  (tools/fx_strips.py), for the draw and for the band after it (draw+1);
- the vertices: QUADS (-1,-1) (1,-1) (1,1) (-1,1), z 0 w 1, as 0x56A38 /
  0x56B08 send them;
- level: the texture on unit 0 is a view of the target chain draw draw-5+L
  writes, its size chain level 0 (draw-5's) >> L; the pipeline is the chain's downsample one
  (draw-4's);
- blend: c[467] = (0, 0, 0, alpha); blend on, SRC_ALPHA / ONE_MINUS_SRC_ALPHA,
  alpha ZERO / DST_ALPHA; no texture;
- with --like: the draw's sampler units (all but the handle) and render
  state equal to that draw's of another record (the fields the logic does not
  compute, taken from a capture of the same kind).
"""
import struct
import sys

import numpy as np

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_dump import RS, records  # noqa: E402
from fx_strips import engine_tail, gcm_viewport  # noqa: E402

UNIT = 24
QUAD = struct.pack('<16f', -1, -1, 0, 1, 1, -1, 0, 1, 1, 1, 0, 1, -1, 1, 0, 1)


def draws(path, want):
    """{draw: state} for the draws in `want`, each with what it binds and carries."""
    targets, views, grid, cur, out, draw = {}, {}, (1, 1), {}, {}, 0
    for op, p in records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE': targets[w(0)] = (w(2), w(3))
        elif op in ('SURFACE_VIEW', 'SRGB_VIEW', 'COLOR_SNAPSHOT'): views[w(0)] = w(1)
        elif op == 'SAMPLE_GRID': grid = (w(0) or 1, w(1) or 1)
        elif op == 'BIND_TARGETS': cur['target'] = w(2) if w(0) else None
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'PIPELINE': cur.setdefault('pipes', {})[w(0)] = dict(zip(RS, struct.unpack_from('<34I', p, 4)))
        elif op == 'BIND_TEXTURES':
            mask = w(0)
            cur['tex'] = {u: p[4 + u * UNIT:4 + (u + 1) * UNIT] for u in range(16) if mask >> u & 1}
        elif op == 'VS_CONST': cur['vs'] = p
        elif op == 'MARK': draw = w(0)
        elif op == 'DRAW' and draw in want:
            topo, n, stride, ni = struct.unpack_from('<4I', p)
            out[draw] = dict(target=cur['target'], size=targets.get(cur['target']), grid=grid, pipe=cur['pipe'],
                             rs=cur['pipes'][cur['pipe']], tex=dict(cur.get('tex', {})), vs=cur['vs'],
                             verts=p[16:16 + n * stride], stride=stride, n=n, topo=topo)
    def owner(h):
        while h in views: h = views[h]
        return h
    return out, targets, owner


def main():
    a = sys.argv[1:]
    like = None
    if '--like' in a:
        i = a.index('--like'); like = (a[i + 1], int(a[i + 2])); del a[i:i + 3]
    # --no-band: no band follows the draw (OnEnable's start effect, run after
    # the resolve on the display buffer: tools/start_fx_check.py)
    no_band = '--no-band' in a
    if no_band: a.remove('--no-band')
    rec, fx_path, d = a[0], a[1], int(a[2])
    t = open(fx_path, encoding='utf-8').read().split()
    f = dict(zip(t[::2], t[1::2]))
    kind, level, alpha = f['kind'], int(f['level']), int(f['alpha'], 16)
    i = t.index('viewport'); vp = [int(v) for v in t[i + 1:i + 5]]
    got, targets, owner = draws(rec, set(range(d - 5, d + 2)))
    me = got[d]
    bad = []
    tail = np.array(engine_tail(*gcm_viewport(*vp), *me['size'], *me['grid']), dtype=np.float32).tobytes()
    for name, x in (('draw', me),) + (() if no_band else (('band', got[d + 1]),)):
        if x['vs'][512 * 16:514 * 16] != tail:
            bad.append(f'{name} c[512..513] {struct.unpack_from("<8f", x["vs"], 512 * 16)} '
                       f'!= {struct.unpack("<8f", tail)}')
    if me['n'] != 4 or me['stride'] != 16 or me['verts'] != QUAD:
        bad.append(f'vertices: {me["n"]} x {me["stride"]} bytes, {struct.unpack_from(f"<{me["n"] * me["stride"] // 4}f", me["verts"])}')
    rs = me['rs']
    if kind == 'level':
        tex = me['tex'].get(0)
        chain = got[d - 5 + level]['target'] if level <= 5 and d - 5 + level < d else None
        if tex is None: bad.append('level: no texture on unit 0')
        else:
            o = owner(struct.unpack_from('<I', tex)[0])
            # chain level 0 is what draw d-5 writes: 640x360 at 720p, 960x540 at 1080p
            w0, h0 = targets.get(got[d - 5]['target'], (640, 360))
            want = (w0 >> level, h0 >> level)
            if o != chain or targets.get(o) != want:
                bad.append(f'level {level}: samples target {o} {targets.get(o)}, chain draw {d - 5 + level} '
                           f'writes {chain} {want}')
        if me['pipe'] != got[d - 4]['pipe']: bad.append(f'pipeline {me["pipe"]}, the chain\'s {got[d - 4]["pipe"]}')
        if rs['blend']: bad.append('blend on')
    elif kind == 'blend':
        c467 = me['vs'][467 * 16:468 * 16]
        if c467 != struct.pack('<3fI', 0, 0, 0, alpha):
            bad.append(f'c[467] {struct.unpack("<4f", c467)} != (0, 0, 0, {struct.unpack("<f", struct.pack("<I", alpha))[0]})')
        if (rs['blend'], rs['sf_rgb'], rs['df_rgb'], rs['sf_a'], rs['df_a']) != (1, 0x302, 0x303, 0, 0x304):
            bad.append(f'blend {rs["blend"]} {rs["sf_rgb"]:#x}/{rs["df_rgb"]:#x} {rs["sf_a"]:#x}/{rs["df_a"]:#x}')
        if me['tex']: bad.append(f'textures on units {sorted(me["tex"])}')
    else:
        bad.append(f'kind {kind}: not a blend or quad opcode')
    if like:
        ref = draws(like[0], {like[1]})[0][like[1]]
        strip = lambda tx: {u: b[4:] for u, b in tx.items()}
        if strip(ref['tex']) != strip(me['tex']): bad.append(f'samplers differ from {like[0]} draw {like[1]}')
        if ref['rs'] != rs:
            bad.append('render state differs from the template: ' +
                       ', '.join(f'{k} {rs[k]:#x} vs {ref["rs"][k]:#x}' for k in RS if rs[k] != ref['rs'][k]))
    desc = f'{kind} level {level} viewport {vp}' if kind == 'level' else f'{kind} alpha {f["alpha"]}'
    print(f'draw {d} ({desc}): ' + ('identical' if not bad else 'DIFFERS'))
    for b in bad: print('  ' + b)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
