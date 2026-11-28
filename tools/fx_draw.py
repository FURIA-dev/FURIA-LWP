"""Print the full state of some draws of a frame.rec (tools/recorder/fury_rec.h):
target, blend and other render state, textures with their samplers, the
fragment constants, the vertices and indices, and the viewport transform the
draw engine appends to the vertex constants (c[512] scale, c[513] translate).

    fx_draw.py <frame.rec> <first draw> [last draw] [--vs <row>,<row>...]

--vs also prints those vertex constant rows (as the draw's shader reads them).

Draw numbers as tools/rec_dump.py prints them.
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_dump import FMT, RS, records, version  # noqa: E402

FACTORS = {0: 'ZERO', 1: 'ONE', 0x300: 'SRC_COLOR', 0x301: 'ONE_MINUS_SRC_COLOR', 0x302: 'SRC_ALPHA',
           0x303: 'ONE_MINUS_SRC_ALPHA', 0x304: 'DST_ALPHA', 0x305: 'ONE_MINUS_DST_ALPHA', 0x306: 'DST_COLOR',
           0x307: 'ONE_MINUS_DST_COLOR', 0x308: 'SRC_ALPHA_SATURATE', 0x8001: 'CONSTANT_COLOR',
           0x8002: 'ONE_MINUS_CONSTANT_COLOR', 0x8003: 'CONSTANT_ALPHA', 0x8004: 'ONE_MINUS_CONSTANT_ALPHA'}


def fl(v): return '(' + ', '.join(f'{x:.9g}' for x in v) + ')'


def main():
    a = sys.argv[1:]
    rows = []
    if '--vs' in a:
        i = a.index('--vs'); rows = [int(r) for r in a[i + 1].split(',')]; del a[i:i + 2]
    path, first = a[0], int(a[1])
    last = int(a[2]) if len(a) > 2 else first
    us = 24 if version(path) >= 5 else 20
    objs, pipes, cur, draw = {}, {}, {}, 0
    for op, p in records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE':
            objs[w(0)] = f'target{w(0)} {w(2)}x{w(3)} {FMT.get(w(1), w(1))}'
        elif op == 'TEXTURE_CREATE':
            objs[w(0)] = f'tex{w(0)} {w(2)}x{w(3)} {FMT.get(w(1), w(1))} mips {w(4)}'
        elif op == 'SURFACE_VIEW':
            objs[w(0)] = f'view{w(0)}({objs.get(w(1), w(1))} remap {w(2):#06x})'
        elif op == 'SRGB_VIEW':
            objs[w(0)] = f'srgb{w(0)}({objs.get(w(1), w(1))})'
        elif op == 'COLOR_SNAPSHOT':
            objs[w(0)] = f'snapshot{w(0)}({objs.get(w(1), w(1))})'
        elif op == 'PIPELINE':
            o = 4 + 34 * 4
            count, mask, stride = struct.unpack_from('<III', p, o)
            pipes[w(0)] = (dict(zip(RS, struct.unpack_from('<34I', p, 4))), list(p[o + 12:o + 12 + count]))
        elif op == 'BIND_TARGETS': cur['targets'] = [w(2 + i) for i in range(w(0))]
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'BIND_TEXTURES':
            cur['tex'] = []
            for u in range(16):
                if w(0) >> u & 1:
                    o = 4 + u * us
                    h = struct.unpack_from('<I', p, o)[0]
                    b = p[o + 4:o + 12]
                    lods = struct.unpack_from('<2f', p, o + 12)
                    bias = struct.unpack_from('<f', p, o + 20)[0] if us == 24 else 0.0
                    cur['tex'].append(f't{u}={objs.get(h, h)}; min {"LINEAR" if b[0] else "NEAREST"} '
                                      f'mag {"LINEAR" if b[1] else "NEAREST"} mip {"LINEAR" if b[2] else "NEAREST"}'
                                      f'{"" if b[3] else " (no mips)"}; wrap {b[4]},{b[5]},{b[6]} border {b[7]}; '
                                      f'lod {lods[0]:g}..{lods[1]:g} bias {bias:g}')
        elif op == 'VIEWPORT': cur['vp'] = struct.unpack('<4f', p)
        elif op == 'SCISSOR': cur['sc'] = struct.unpack('<4I', p)
        elif op == 'BLEND_CONST': cur['bc'] = struct.unpack('<4f', p)
        elif op == 'VS_CONST': cur['vs'] = p
        elif op == 'PS_CONST': cur['ps'] = p
        elif op == 'MARK': draw = w(0)
        elif op == 'DRAW' and first <= draw <= last:
            rs, attrs = pipes[cur['pipe']]
            topo, n, stride, ni = struct.unpack_from('<4I', p)
            print(f"draw{draw:03d} pipe{cur['pipe']} -> {[objs.get(t, t) for t in cur['targets']]}; "
                  f"vp {fl(cur['vp'])} sc {cur['sc']}")
            if rs['blend']:
                print(f"  blend rgb {FACTORS.get(rs['sf_rgb'], hex(rs['sf_rgb']))}/{FACTORS.get(rs['df_rgb'], hex(rs['df_rgb']))}"
                      f" eq {rs['eq_rgb']:#x}; alpha {FACTORS.get(rs['sf_a'], hex(rs['sf_a']))}/"
                      f"{FACTORS.get(rs['df_a'], hex(rs['df_a']))} eq {rs['eq_a']:#x}; const {cur.get('bc')}")
            else:
                print('  no blend')
            print(f"  depth test {rs['depth_test']} write {rs['depth_write']}; alpha test {rs['alpha_test']}; "
                  f"cull {rs['cull']}; colour mask {rs['color_mask']:#010x}; stencil {rs['stencil']}")
            for t in cur.get('tex', []): print('  ' + t)
            ps = cur['ps']
            for i in range(len(ps) // 16):
                tag = 'alpha ref / WPOS' if i == len(ps) // 16 - 1 else f'fp const {i}'
                print(f'  {tag}: {fl(struct.unpack_from("<4f", ps, 16 * i))}')
            print(f'  {n} vertices, stride {stride}, topology {topo} (rsx_topology), {ni} indices; attrs {attrs}')
            for k in range(min(n, 8)):
                print(f'    v{k}: {fl(struct.unpack_from(f"<{stride // 4}f", p, 16 + k * stride))}')
            if ni:
                print('    idx', list(struct.unpack_from(f'<{min(ni, 12)}I', p, 16 + n * stride)))
            vs = cur['vs']
            print(f'  c[512] {fl(struct.unpack_from("<4f", vs, 512 * 16))}  '
                  f'c[513] {fl(struct.unpack_from("<4f", vs, 513 * 16))}')
            for r in rows:
                print(f'  c[{r}] {fl(struct.unpack_from("<4f", vs, r * 16))}')


if __name__ == '__main__':
    main()
