"""Compare the layout of two frame.rec draw ranges, values aside: per draw the
bound targets and depth (size, format), sample grid, pipeline render state,
vertex attributes and stride, shader text (hashed), viewport, scissor, the
textures' sizes and samplers, topology, vertex / index counts and the number
of fragment constants. Ids are replaced by what they name, so two records
compare although their ids differ.

    fx_layout.py <a.rec> <first>-<last> <b.rec> <first>-<last> [...more range pairs]

Prints each pair of draws that differ (field by field) and a count.
"""
import hashlib
import struct
import sys

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_dump import FMT, RS, records, version  # noqa: E402


def layouts(path):
    us = 24 if version(path) >= 5 else 20
    objs, pipes, cur, draw, out = {}, {}, {}, 0, {}
    for op, p in records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE': objs[w(0)] = f'target {w(2)}x{w(3)} {FMT.get(w(1), w(1))}'
        elif op == 'TEXTURE_CREATE': objs[w(0)] = f'tex {w(2)}x{w(3)} {FMT.get(w(1), w(1))} mips {w(4)} rsxfmt {w(7):#x}'
        elif op == 'SURFACE_VIEW': objs[w(0)] = f'view({objs.get(w(1))} remap {w(2):#06x})'
        elif op == 'SRGB_VIEW': objs[w(0)] = f'srgb({objs.get(w(1))})'
        elif op == 'COLOR_SNAPSHOT': objs[w(0)] = f'snapshot({objs.get(w(1))})'
        elif op == 'DEPTH_CREATE': objs[w(0)] = f'depth {w(1)}x{w(2)}'
        elif op == 'SAMPLE_GRID': cur['grid'] = (w(0), w(1), w(2))
        elif op == 'PIPELINE':
            rs = dict(zip(RS, struct.unpack_from('<34I', p, 4)))
            o = 4 + 34 * 4
            count, mask, stride = struct.unpack_from('<III', p, o)
            rt_fmt, rt_count, vsn, psn = struct.unpack_from('<IIII', p, o + 28)
            sh = hashlib.sha1(p[o + 44:o + 44 + vsn + psn]).hexdigest()[:12]
            pipes[w(0)] = {'rs': rs, 'attrs': list(p[o + 12:o + 12 + count]), 'stride': stride,
                           'rt': (rt_fmt, rt_count), 'shaders': sh}
        elif op == 'BIND_TARGETS':
            cur['targets'] = [objs.get(w(2 + i)) for i in range(w(0))]
            cur['depth'] = objs.get(w(1)) if w(1) else None
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'BIND_TEXTURES':
            t = []
            for u in range(16):
                if w(0) >> u & 1:
                    o = 4 + u * us
                    t.append((u, objs.get(struct.unpack_from('<I', p, o)[0]), p[o + 4:o + us].hex()))
            cur['tex'] = t
        elif op == 'VIEWPORT': cur['vp'] = struct.unpack('<4f', p)
        elif op == 'SCISSOR': cur['sc'] = struct.unpack('<4I', p)
        elif op == 'PS_CONST': cur['psn'] = len(p) // 16
        elif op == 'MARK': draw = w(0)
        elif op == 'DRAW':
            topo, n, stride, ni = struct.unpack_from('<4I', p)
            pl = pipes[cur['pipe']]
            d = {'targets': cur['targets'], 'depth': cur['depth'], 'grid': cur.get('grid'),
                 'vp': cur['vp'], 'sc': cur['sc'], 'tex': cur.get('tex'), 'psn': cur.get('psn'),
                 'topo': topo, 'verts': n, 'vstride': stride, 'indices': ni,
                 'attrs': pl['attrs'], 'stride': pl['stride'], 'rt': pl['rt'], 'shaders': pl['shaders']}
            d.update({'rs.' + k: v for k, v in pl['rs'].items()})
            out[draw] = d
    return out


def rng(s):
    a, b = s.split('-')
    return range(int(a), int(b) + 1)


def main():
    a = sys.argv[1:]
    A, B = layouts(a[0]), layouts(a[2])
    ranges = [(rng(a[1]), rng(a[3]))] + [(rng(a[i]), rng(a[i + 1])) for i in range(4, len(a), 2)]
    same = diff = 0
    for ra, rb in ranges:
        if len(ra) != len(rb): sys.exit(f'ranges differ in length: {ra} {rb}')
        for da, db in zip(ra, rb):
            x, y = A.get(da), B.get(db)
            if x is None or y is None:
                print(f'draw {da} / {db}: missing'); diff += 1; continue
            d = [k for k in x if x[k] != y.get(k)]
            if d:
                diff += 1
                print(f'draw {da} / {db}:')
                for k in d: print(f'   {k}: {x[k]}  vs  {y.get(k)}')
            else:
                same += 1
    print(f'{same} draws same layout, {diff} differ')


if __name__ == '__main__':
    main()
