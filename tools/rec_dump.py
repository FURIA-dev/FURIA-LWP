"""Summarise a frame.rec (tools/recorder/fury_rec.h): per draw, its target,
pipeline, textures, viewport and geometry.
  rec_dump.py <frame.rec> [last draw] [--hlsl <dir>]   (--hlsl writes each pipeline's HLSL)
"""
import os, struct, sys

OPS = ['', 'INIT', 'TEXTURE_CREATE', 'TEXTURE_UPLOAD', 'TARGET_CREATE', 'TARGET_WRITE', 'SURFACE_VIEW',
       'DEPTH_CREATE', 'PIPELINE', 'BIND_TARGETS', 'BIND_PIPELINE', 'VS_CONST', 'PS_CONST', 'BIND_TEXTURES',
       'BIND_VTEXTURES', 'VIEWPORT', 'SCISSOR', 'STENCIL_REF', 'DEPTH_BOUNDS', 'BLEND_CONST', 'DEPTH_BIAS',
       'DRAW', 'CLEAR_COLOR', 'CLEAR_DS', 'CLEAR_COLOR_RECT', 'CLEAR_DS_RECT', 'PRESENT', 'COLOR_SNAPSHOT',
       'COPY_TARGET', 'RELEASE', 'MARK', 'SAMPLE_GRID', 'SRGB_VIEW']
FMT = {1: 'R8', 2: 'RG8', 3: 'RGBA8', 10: 'RGBA16F', 13: 'RGBA32F'}
RS = ['alpha_test', 'alpha_func', 'alpha_ref', 'alpha_ref_fmt', 'blend', 'sf_rgb', 'df_rgb', 'sf_a', 'df_a',
      'eq_rgb', 'eq_a', 'depth_test', 'depth_write', 'depth_func', 'cull', 'cull_face', 'front_face',
      'color_mask', 'color_mask_mrt', 'blend_mrt', 'rt_fp16', 'stencil', 'stencil2', 'depth_bounds',
      's_func', 's_func_mask', 's_write_mask', 's_fail', 's_zfail', 's_zpass', 'bs_func', 'bs_fail',
      'bs_zfail', 'bs_zpass']


def version(path):
    with open(path, 'rb') as f: b = f.read(8)
    assert b[:4] == b'FREC'
    return struct.unpack_from('<I', b, 4)[0]


def records(path):
    b = open(path, 'rb').read()
    assert b[:4] == b'FREC'
    o = 8
    while o < len(b):
        op, n = struct.unpack_from('<II', b, o)
        yield OPS[op], b[o + 8:o + 8 + n]
        o += 8 + n


def main():
    path = sys.argv[1]
    last = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 1 << 30
    hlsl = sys.argv[sys.argv.index('--hlsl') + 1] if '--hlsl' in sys.argv else None
    # rec_unit: 20 bytes up to version 4, 24 with lod_bias from version 5.
    ver = version(path); us = 24 if ver >= 5 else 20
    objs, pipes, cur = {}, {}, {}
    draw = 0
    for op, p in records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE':
            objs[w(0)] = f'target{w(0)} {w(2)}x{w(3)} {FMT.get(w(1), w(1))}' + (' seeded' if w(4) else '')
        elif op == 'TEXTURE_CREATE':
            objs[w(0)] = f'tex{w(0)} {w(2)}x{w(3)} {FMT.get(w(1), w(1))} mips {w(4)} rsxfmt {w(7):#x}'
        elif op == 'SURFACE_VIEW':
            objs[w(0)] = f'view{w(0)}(target{w(1)} remap {w(2):#06x})'
        elif op == 'SRGB_VIEW':
            objs[w(0)] = f'srgb{w(0)}({objs.get(w(1), w(1))})'
        elif op == 'SAMPLE_GRID':
            if w(0) * w(1) > 1: cur['grid'] = f'{w(0)}x{w(1)} aa {w(2):#x}'
            else: cur.pop('grid', None)
        elif op == 'COLOR_SNAPSHOT':
            objs[w(0)] = f'snapshot{w(0)}(target{w(1)})'
        elif op == 'DEPTH_CREATE':
            objs[w(0)] = f'depth{w(0)} {w(1)}x{w(2)}'
        elif op == 'PIPELINE':
            pid = w(0); rs = dict(zip(RS, struct.unpack_from('<34I', p, 4)))
            o = 4 + 34 * 4
            count, mask, stride = struct.unpack_from('<III', p, o); attrs = list(p[o + 12:o + 12 + count])
            rt_fmt, rt_count, vsn, psn = struct.unpack_from('<IIII', p, o + 28)
            vs = p[o + 44:o + 44 + vsn - 1].decode(); ps = p[o + 44 + vsn:o + 44 + vsn + psn - 1].decode()
            pipes[pid] = (rs, attrs, stride)
            if hlsl:
                os.makedirs(hlsl, exist_ok=True)
                open(f'{hlsl}/pipe{pid}.vs.hlsl', 'w').write(vs); open(f'{hlsl}/pipe{pid}.ps.hlsl', 'w').write(ps)
        elif op == 'BIND_TARGETS':
            cur['targets'] = [w(2 + i) for i in range(w(0))]; cur['depth'] = w(1)
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'BIND_TEXTURES':
            mask = w(0); cur['tex'] = []
            for u in range(16):
                if mask >> u & 1:
                    h = struct.unpack_from('<I', p, 4 + u * us)[0]; s = p[4 + u * us + 4:4 + u * us + 12]
                    bias = f' bias {struct.unpack_from("<f", p, 4 + u * us + 20)[0]:g}' if ver >= 5 else ''
                    cur['tex'].append(f't{u}={objs.get(h, h)} {"L" if s[0] else "N"}{"L" if s[1] else "N"} wrap {s[4]},{s[5]}{bias}')
        elif op == 'VIEWPORT': cur['vp'] = struct.unpack('<4f', p)
        elif op == 'SCISSOR': cur['sc'] = struct.unpack('<4I', p)
        elif op == 'BLEND_CONST': cur['bc'] = struct.unpack('<4f', p)
        elif op == 'PS_CONST': cur['psn'] = len(p) // 16 - 1
        elif op == 'MARK': draw = w(0)
        elif op in ('CLEAR_COLOR', 'CLEAR_DS', 'CLEAR_COLOR_RECT') and draw < last:
            print(f'  {op} {objs.get(w(0), w(0))}', struct.unpack_from('<4f', p, 4) if 'COLOR' in op else '')
        elif op == 'DRAW' and draw <= last:
            rs, attrs, stride = pipes[cur['pipe']]
            blend = (f"blend {rs['sf_rgb']:#x}/{rs['df_rgb']:#x} eq {rs['eq_rgb']:#x} a {rs['sf_a']:#x}/{rs['df_a']:#x}"
                     if rs['blend'] else 'no blend')
            print(f"draw{draw:03d} pipe{cur['pipe']} -> {[objs.get(t, t) for t in cur['targets']]}"
                  f"{' +' + objs.get(cur['depth'], '') if cur['depth'] else ''}"
                  f"{' multisampled ' + cur['grid'] if 'grid' in cur else ''}")
            print(f"   {blend}; depth {rs['depth_test']}/{rs['depth_write']} func {rs['depth_func']:#x}; "
                  f"alpha test {rs['alpha_test']} func {rs['alpha_func']:#x}; mask {rs['color_mask']:#010x}; "
                  f"verts {w(1)} stride {w(2)} idx {w(3)} topo {w(0)}; attrs {attrs}; vp {cur['vp']} sc {cur['sc']}"
                  f"; fp consts {cur.get('psn')}; blend const {cur.get('bc')}")
            for t in cur.get('tex', []): print('   ', t)
        elif op == 'PRESENT' and draw <= last:
            print('PRESENT', objs.get(w(0), w(0)))


if __name__ == "__main__":
    main()
