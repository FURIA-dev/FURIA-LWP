"""Which draws of a frame.rec overwrite every sample of their colour target, so
that their pass can load it DONT_CARE (Player::overwrite_draws). Per draw, from
the stream alone:
  - state: no blend, write mask RGBA on every target, no alpha test, no depth
    or stencil test (a depth attachment that tests nothing), no cull (or every
    triangle front-facing), no alpha to coverage and a full sample mask, a
    fragment program without discard/clip, scissor and viewport covering the
    render area, no texture showing a target of the draw (through views and
    snapshots);
  - geometry: the vertex program's position (the recorded HLSL's o[0] lines,
    the forms the menu frame's post passes use: o[0].xy = v.xy or
    v.xy * c.xy + c.zw, o[0].zw = c.xxxy.zw or the default (0, 1)), then the
    viewport transform c[512..513] and the Vulkan viewport (at pixel size for
    an antialiased target drawn into its twin): every sample position of the
    render area (pixel centre, or the 2x / 4x standard positions) lies inside
    a triangle, never on the edge of a triangle that no other triangle shares;
    z within [0, w], w > 0 at every vertex (nothing clipped in depth).
  Any other position form, or anything unknown: rejected, with the reason.
The rule holds for the recorded data; a draw whose vertices or vertex
constants the CPU rewrites per frame is decided by the caller (FuryScene).
  overwrite_check.py <frame.rec> [first] [last]
"""
import re, struct, sys
import numpy as np

sys.path.insert(0, __file__.replace('\\', '/').rsplit('/', 1)[0])
import rec_dump as R

STD = {1: [(0.5, 0.5)], 2: [(0.75, 0.75), (0.25, 0.25)],
       4: [(0.375, 0.125), (0.875, 0.375), (0.125, 0.625), (0.625, 0.875)]}


def vp_mul(a, b):
    return [0.0 if (x == 0.0 or y == 0.0) else np.float32(x) * np.float32(y) for x, y in zip(a, b)]


def swz(vec, s):
    idx = {'x': 0, 'y': 1, 'z': 2, 'w': 3}
    return [vec[idx[ch]] for ch in s]


def position(vs_hlsl, v, c):
    """o[0] of the program for vertex attributes v (dict attr -> float4) and
    constants c (float4[514]), or (None, reason)."""
    o0 = [0.0, 0.0, 0.0, 1.0]
    regs = {}
    body = vs_hlsl.split('cc[1] = (float4)0;', 1)[-1].split('VSOutput Out;', 1)[0]
    stmts = re.findall(r'\{ float4 _v = \(float4\)\((.*?)\);\s*(\w+)\[(\d+)\]\.(\w+) = _v\.(\w+);\s*\}', body, re.S)
    n_blocks = body.count('float4 _v')
    if n_blocks != len(stmts):
        return None, 'a statement form the checker does not read'
    def operand(t):
        t = t.strip()
        m = re.fullmatch(r'\(\((v|vp_c|r)\[(\d+)\]\)\.(\w+)\)', t) or re.fullmatch(r'\((v|vp_c|r)\[(\d+)\]\)\.(\w+)', t)
        if not m: return None
        k, i, s = m.group(1), int(m.group(2)), m.group(3)
        src = v.get(i, [0, 0, 0, 1]) if k == 'v' else c[i] if k == 'vp_c' else regs.get(i, [0.0] * 4)
        s = (s * 4)[:4] if len(s) < 4 else s
        return swz(list(src), s)
    def expr(e):
        e = e.strip()
        m = re.fullmatch(r'vp_mul\((.*),(\(\(vp_c\[\d+\]\)\.\w+\))\)\+(.*)', e)
        if m:
            a, b, d = operand(m.group(1)), operand(m.group(2)), operand(m.group(3))
            if a is None or b is None or d is None: return None
            return [np.float32(x) + np.float32(y) for x, y in zip(vp_mul(a, b), d)]
        return operand(e)
    for e, dst, i, wm, sm in stmts:
        i = int(i)
        val = expr(e)
        if dst == 'o' and i == 0 or dst == 'r':
            if val is None: return None, f'{dst}[{i}] = {e[:60]}: a form the checker does not read'
        else:
            continue   # outputs other than the position
        tgt = o0 if dst == 'o' else regs.setdefault(i, [0.0] * 4)
        for ch_d, ch_s in zip(wm, sm):
            tgt['xyzw'.index(ch_d)] = val['xyzw'.index(ch_s)]
    return [float(x) for x in o0], None


def main():
    path = sys.argv[1]
    lo = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    hi = int(sys.argv[3]) if len(sys.argv) > 3 else 1 << 30
    ver = R.version(path); us = 24 if ver >= 5 else 20
    objs, pipes, cur = {}, {}, {'grid': (1, 1, 0)}
    draw = 0
    for op, p in R.records(path):
        w = lambda i: struct.unpack_from('<I', p, 4 * i)[0]
        if op == 'TARGET_CREATE': objs[w(0)] = ('T', w(2), w(3))
        elif op == 'TEXTURE_CREATE': objs[w(0)] = ('X', w(2), w(3))
        elif op in ('SURFACE_VIEW', 'SRGB_VIEW'): objs[w(0)] = ('V', w(1))
        elif op == 'COLOR_SNAPSHOT': objs[w(0)] = ('S', w(1))   # a copy: reading it reads no target
        elif op == 'DEPTH_CREATE': objs[w(0)] = ('D', w(1), w(2))
        elif op == 'SAMPLE_GRID': cur['grid'] = (w(0) or 1, w(1) or 1, w(2))
        elif op == 'PIPELINE':
            pid = w(0); rs = dict(zip(R.RS, struct.unpack_from('<34I', p, 4)))
            o = 4 + 34 * 4
            count, mask, stride = struct.unpack_from('<III', p, o); attrs = list(p[o + 12:o + 12 + count])
            rt_fmt, rt_count, vsn, psn = struct.unpack_from('<IIII', p, o + 28)
            vs = p[o + 44:o + 44 + vsn - 1].decode(errors='replace')
            ps = p[o + 44 + vsn:o + 44 + vsn + psn - 1].decode(errors='replace')
            pipes[pid] = (rs, attrs, stride, rt_count, vs, ps)
        elif op == 'BIND_TARGETS': cur['targets'] = [w(2 + i) for i in range(w(0))]; cur['depth'] = w(1)
        elif op == 'BIND_PIPELINE': cur['pipe'] = w(0)
        elif op == 'BIND_TEXTURES':
            m = w(0); cur['tex'] = [struct.unpack_from('<I', p, 4 + u * us)[0] for u in range(16) if m >> u & 1]
        elif op == 'VIEWPORT': cur['vp'] = struct.unpack('<4f', p)
        elif op == 'SCISSOR': cur['sc'] = struct.unpack('<4I', p)
        elif op == 'VS_CONST':
            n = len(p) // 16
            cur['c'] = [list(struct.unpack_from('<4f', p, 16 * i)) for i in range(n)]
        elif op == 'MARK': draw = w(0)
        elif op == 'DRAW' and lo <= draw <= hi:
            print(f'draw {draw}: ' + check(draw, p, w, cur, pipes, objs))


def check(draw, p, w, cur, pipes, objs):
    rs, attrs, stride, rt_count, vs, ps = pipes[cur['pipe']]
    why = []
    t = cur['targets']
    if not t or objs.get(t[0], ('?',))[0] != 'T': return 'REJECT no colour target'
    W, H = objs[t[0]][1], objs[t[0]][2]
    if rs['blend']: why.append('blend')
    if (rs['color_mask'] & 0xFFFFFFFF) == 0 or any(((rs['color_mask'] >> s) & 0xFF) == 0 for s in (0, 8, 16, 24)):
        why.append(f"mask {rs['color_mask']:#x}")
    for k in range(1, max(1, rt_count)):
        if ((rs['color_mask_mrt'] >> (4 * k)) & 0xF) != 0xF or (rs['blend_mrt'] >> k) & 1: why.append(f'target {k} mask/blend')
    if rs['alpha_test']: why.append('alpha test')
    if rs['depth_test'] or rs['stencil']: why.append('depth/stencil test')
    if 'discard' in ps or 'clip(' in ps: why.append('discard in the fragment program')
    sx, sy, aa = cur['grid']
    n = sx * sy
    if n > 1 and (aa & 0x11) == 0x11: why.append('alpha to coverage')
    if n > 1 and ((aa >> 16) & ((1 << n) - 1)) != (1 << n) - 1: why.append(f'sample mask {aa >> 16:#x}')
    def base(h):
        for _ in range(8):
            o = objs.get(h)
            if o and o[0] == 'V': h = o[1]
            else: break
        return h
    fb = [base(x) for x in cur.get('tex', [])]
    if any(x in t for x in fb): why.append('samples its own target')
    # render area: at pixel size for a twin (sx x sy samples a pixel)
    rw, rh = W // sx, H // sy
    vx, vy, vw, vh = cur['vp']
    if n > 1:
        vx, vy, vw, vh = (vx / sx, vy / sy, vw / sx, vh / sy) if vw > 0 and vh > 0 else (0, 0, rw, rh)
    scx, scy, scw, sch = cur['sc']
    if n > 1:
        x0, y0 = min(scx // sx, rw), min(scy // sy, rh)
        x1, y1 = min((scx + scw + sx - 1) // sx, rw), min((scy + sch + sy - 1) // sy, rh)
        scx, scy, scw, sch = x0, y0, x1 - x0, y1 - y0
    if scx > 0 or scy > 0 or scx + scw < rw or scy + sch < rh: why.append(f'scissor {cur["sc"]}')
    if vx > 0 or vy > 0 or vx + vw < rw or vy + vh < rh: why.append(f'viewport {cur["vp"]}')
    # geometry
    topo, nv, st, ni = w(0), w(1), w(2), w(3)
    if topo != 4: why.append(f'topology {topo}')
    if len(p) < 16 + nv * st + ni * 4: return 'REJECT stripped vertices'
    slot_of = {a: s for s, a in enumerate(attrs)}
    c = cur['c']
    pts = []
    for k in range(nv):
        f = struct.unpack_from(f'<{st // 4}f', p, 16 + k * st)
        v = {a: list(f[4 * s:4 * s + 4]) for a, s in slot_of.items()}
        o0, err = position(vs, v, c)
        if err: return 'REJECT ' + err
        sc_, so = c[512], c[513]
        X = [np.float32(o0[i]) * np.float32(sc_[i]) + np.float32(o0[3]) * np.float32(so[i]) for i in range(3)]
        wv = o0[3]
        if not (wv > 0 and 0 <= X[2] <= wv and abs(X[0]) <= 1e30): why.append(f'vertex {k} z {X[2]} w {wv}'); break
        xn, yn = X[0] / wv, X[1] / wv
        pts.append((vx + (xn + 1) * vw / 2, vy + (yn + 1) * vh / 2))
    idx = list(struct.unpack_from(f'<{ni}I', p, 16 + nv * st)) if ni else list(range(nv))
    tris = [idx[i:i + 3] for i in range(0, len(idx) - 2, 3)]
    if why: return 'REJECT ' + ', '.join(why)
    P = np.array(pts, dtype=np.float64)
    if rs['cull']:
        for a, b, e in tris:
            ar = -0.5 * ((P[a, 0] * P[b, 1] - P[b, 0] * P[a, 1]) + (P[b, 0] * P[e, 1] - P[e, 0] * P[b, 1]) +
                         (P[e, 0] * P[a, 1] - P[a, 0] * P[e, 1]))
            # as Player::pipeline maps them; Vulkan: a > 0 is front-facing under CCW
            front_ccw = rs['front_face'] == 0x0901
            culls_front = rs['cull_face'] in (0x0404, 0x0408)
            front = (ar > 0) == front_ccw
            if ar == 0 or front == culls_front:
                return f'REJECT culled triangle {a},{b},{e} (cull face {rs["cull_face"]:#x})'
    # sample coverage
    offs = STD.get(n)
    if offs is None: return f'REJECT {n} samples'
    ys, xs = np.mgrid[0:rh, 0:rw]
    edges = {}
    for tr in tris:
        for i in range(3):
            e = tuple(sorted((tr[i], tr[(i + 1) % 3])))
            edges[e] = edges.get(e, 0) + 1
    for ox, oy in offs:
        X = xs + ox; Y = ys + oy
        cov = np.zeros_like(X, dtype=bool)
        onb = np.zeros_like(X, dtype=bool)
        for a, b, e in tris:
            def side(i, j):
                return (P[j, 0] - P[i, 0]) * (Y - P[i, 1]) - (P[j, 1] - P[i, 1]) * (X - P[i, 0])
            s0, s1, s2 = side(a, b), side(b, e), side(e, a)
            inside = ((s0 >= 0) & (s1 >= 0) & (s2 >= 0)) | ((s0 <= 0) & (s1 <= 0) & (s2 <= 0))
            if (P[a] == P[b]).all() or (P[b] == P[e]).all(): continue
            cov |= inside
            for (i, j), s in (((a, b), s0), ((b, e), s1), ((e, a), s2)):
                if edges[tuple(sorted((i, j)))] == 1: onb |= inside & (s == 0)
        if not cov.all():
            yy, xx = np.argwhere(~cov)[0]
            return f'REJECT sample ({xx}+{ox}, {yy}+{oy}) not covered'
        if onb.any():
            yy, xx = np.argwhere(onb)[0]
            return f'REJECT sample ({xx}+{ox}, {yy}+{oy}) on an outer edge'
    lo_ = P.min(axis=0); hi_ = P.max(axis=0)
    return (f'ACCEPT {rw}x{rh}x{n} target{t[0]} pipe{cur["pipe"]}, {len(tris)} triangles, '
            f'bounds ({lo_[0]:g}, {lo_[1]:g})-({hi_[0]:g}, {hi_[1]:g})')


if __name__ == '__main__':
    main()
