"""Post-chain state per draw of frame.rec files, and what differs between them.

  post_consts.py <first> <last> <a.frame.rec> [b.frame.rec ...] [--all]

For each draw first..last of each record: fragment constants (REC_PS_CONST,
inline constants as the FP patches left them), blend constant, blend factors
and equations, clears issued before the draw, the vertex constants c[0..467]
and the draw's vertex data. Prints every item whose value differs between
the records (--all: every item), one line per item, one column per record.
Vertex constants are compared register by register; vertex data as a hash
plus its first differing float.
"""
import hashlib, os, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
from rec_dump import records, version, RS


def collect(path, first, last):
    ver = version(path)
    pipes, cur, out, draw, clears = {}, {}, {}, 0, []
    for op, p in records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'PIPELINE':
            pipes[w(0)] = dict(zip(RS, struct.unpack_from('<34I', p, 4)))
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'BLEND_CONST': cur['bc'] = struct.unpack('<4f', p)
        elif op == 'PS_CONST': cur['ps'] = [struct.unpack_from('<4f', p, 16 * i) for i in range(len(p) // 16)]
        elif op == 'VS_CONST': cur['vs'] = [struct.unpack_from('<4f', p, 16 * i) for i in range(512)]
        elif op == 'MARK':
            draw = w(0)
        elif op in ('CLEAR_COLOR', 'CLEAR_COLOR_RECT'):
            clears.append(struct.unpack_from('<4f', p, 4))
        elif op == 'DRAW':
            if draw >= 0xFFFE0000: continue
            if first <= draw <= last:
                d = out.setdefault(draw, {})
                rs = pipes[cur['pipe']]
                d['blend'] = (rs['blend'], rs['sf_rgb'], rs['df_rgb'], rs['sf_a'], rs['df_a'], rs['eq_rgb'], rs['eq_a'])
                d['blend_const'] = cur.get('bc')
                for i, c in enumerate(cur.get('ps', [])): d[f'ps c[{i}]'] = c
                for i, c in enumerate(cur.get('vs', [])[:468]): d[f'vs c[{i}]'] = c
                n, stride = w(1), w(2)
                vb = p[16:16 + n * stride]
                d['verts'] = (n, stride, hashlib.md5(vb).hexdigest()[:8])
                d['_vb'] = struct.unpack(f'<{len(vb) // 4}f', vb)
                if clears: d['clears before'] = tuple(clears)
            clears = []
    return out


def fmt(v):
    if isinstance(v, tuple) and v and isinstance(v[0], float): return '(' + ','.join(f'{x:.6g}' for x in v) + ')'
    return str(v)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    first, last, paths = int(args[0]), int(args[1]), args[2:]
    every = '--all' in sys.argv
    data = [collect(p, first, last) for p in paths]
    print('records:', ' | '.join(os.path.basename(p).replace('.frame.rec', '') for p in paths))
    for draw in range(first, last + 1):
        keys = []
        for d in data:
            for k in d.get(draw, {}):
                if k not in keys and not k.startswith('_'): keys.append(k)
        for k in keys:
            vals = [d.get(draw, {}).get(k) for d in data]
            if k == 'verts' and len(set(map(str, vals))) > 1:
                vbs = [d.get(draw, {}).get('_vb') for d in data]
                diff = ''
                if all(vbs) and len({len(v) for v in vbs}) == 1:
                    for i in range(len(vbs[0])):
                        if len({v[i] for v in vbs}) > 1:
                            diff = f' first diff float {i}: ' + ' | '.join(f'{v[i]:.6g}' for v in vbs); break
                print(f'draw{draw:03d} verts: ' + ' | '.join(map(fmt, vals)) + diff)
                continue
            if every or len(set(map(str, vals))) > 1:
                print(f'draw{draw:03d} {k}: ' + ' | '.join(map(fmt, vals)))


if __name__ == '__main__':
    main()
