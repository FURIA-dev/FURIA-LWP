# Offline model of the Fury menu's glow blur (fp 0x742880, the zoom warp)
# tested on an RPCS3 capture's own previous-frame pair: output = model(input).
import sys, glob, numpy as np
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
cmds, mm, md = parse_rrc.parse(sys.argv[1])
def surf(addr, w=640, h=360):
    for o, l, ds in mm.values():
        d = md.get(ds)
        if o == addr and l == 0 and d and len(d) >= w * h * 4:
            return np.frombuffer(d[:w * h * 4], np.uint8).reshape(h, w, 4)[:, :, 1:4].astype(np.float64) / 255
def dec(v): return np.where(v > 0.04045, ((v + 0.055) / 1.055) ** 2.4, v / 12.92)
def enc(v):
    v = np.clip(v, 0, None)
    return np.clip(np.where(v < 0.0031308, v * 12.92, 1.055 * v ** (1 / 2.4) - 0.055), 0, 1)
W, H = 640, 360
px = (np.arange(W) + 0.5) / W * 2 - 1
def uv(flip):
    py = 1 - (np.arange(H) + 0.5) / H * 2
    if flip: py = -py
    x, y = np.meshgrid(px, py)
    u = np.where(x < 0.312051, 0.003 + (x + 1) / 1.312051 * 0.653025,
                 0.656025 + (x - 0.312051) / 0.687949 * 0.340975)
    v = np.where(y > 0.133852, 0.005 + (1 - y) / 0.866148 * 0.430574,
                 0.435574 + (0.133852 - y) / 1.133852 * 0.569426)
    return u, v
def bilerp(img, u, v):
    fx = u * W - 0.5; fy = v * H - 0.5
    x0 = np.floor(fx).astype(int); y0 = np.floor(fy).astype(int)
    ax = (fx - x0)[..., None]; ay = (fy - y0)[..., None]
    cx = lambda a: np.clip(a, 0, W - 1); cy = lambda a: np.clip(a, 0, H - 1)
    t = lambda yy, xx: img[cy(yy), cx(xx)]
    return (t(y0, x0) * (1 - ax) + t(y0, x0 + 1) * ax) * (1 - ay) + (t(y0 + 1, x0) * (1 - ax) + t(y0 + 1, x0 + 1) * ax) * ay
def blur_fp(s):
    h0 = s * np.array([0.94, 0.94, 0.955])
    h1 = np.clip(h0 * 8.0, 0, 1)
    return h0 + h1 * -0.0003 + -0.0003
def run(src, mode, flip):
    u, v = uv(flip)
    s = dec(bilerp(src, u, v)) if mode == 'filter-then-decode' else bilerp(dec(src), u, v)
    return np.round(enc(blur_fp(s)) * 255) / 255
A, B = surf(0x05FE0000), surf(0x05EF0000)
for nin, nout, src, dst in (('05EF', '05FE', B, A), ('05FE', '05EF', A, B)):
    for flip in (0, 1):
        for mode in ('filter-then-decode', 'decode-then-filter'):
            m = run(src, mode, flip)
            d = np.abs(m - dst) * 255
            print(f'{nin}->{nout} flip {flip} {mode:19s} model R mean {m[...,0].mean()*255:6.2f} '
                  f'rpcs3 {dst[...,0].mean()*255:6.2f} |diff| {d.mean():5.2f} exact {np.mean(d < 0.5)*100:5.1f}%')
