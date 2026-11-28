# Steady state of the Fury glow loop (glow: dst + accum*5/255, blend in 8
# bits; blur: tools/glow_model.py's zoom) from a fixed accumulation
# buffer, under variants of the operations.
import sys, glob, numpy as np
sys.argv = [sys.argv[0], sys.argv[1]]
exec(open('tools/glow_model.py').read().split('A, B = surf')[0])
acc = surf(0x05B30000, 1280, 720)
src = acc[1::2, 1::2]                    # NEAREST at the 640x360 centres
u, v = uv(0)
K = 5 / 255
def q8(x, mode):
    if mode == 'round': return np.round(np.clip(x, 0, 1) * 255) / 255
    if mode == 'floor': return np.floor(np.clip(x, 0, 1) * 255) / 255
    if mode == 'none':  return np.clip(x, 0, 1)
def loop(blend_q='round', out_q='round', toggle=True, frames=300):
    X = np.zeros_like(src); Y = np.zeros_like(src)
    for _ in range(frames):
        dst = Y if toggle else X
        X = q8(src * K + dst, blend_q)
        s = dec(bilerp(X, u, v))
        Y = q8(enc(blur_fp(s)), out_q)
    return X[..., 0].mean() * 255, Y[..., 0].mean() * 255
for name, kw in (('port: toggle, round', {}),
                 ('no toggle', dict(toggle=False)),
                 ('blend floor', dict(blend_q='floor')),
                 ('output floor', dict(out_q='floor')),
                 ('no quantisation', dict(blend_q='none', out_q='none'))):
    x, y = loop(**kw)
    print(f'{name:22s} glow R {x:6.2f}  blur R {y:6.2f}')
print('rpcs3 capture: glow 05FE R %.2f, blur 05EF R %.2f' % (surf(0x05FE0000)[..., 0].mean() * 255, surf(0x05EF0000)[..., 0].mean() * 255))
