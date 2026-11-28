import sys, numpy as np
from PIL import Image
sys.argv = [sys.argv[0], sys.argv[1]]
exec(open('tools/glow_model.py').read().split('A, B = surf')[0])
D = 'work/port_menu_dump/now'
ld = lambda n: np.asarray(Image.open(f'{D}/pass{n:03d}_t0.ppm').convert('RGB'), np.float64) / 255
u, v = uv(0)
# frame layout: accum, glow, blur at passes (1,2,3), (22,23,24), (43,44,45)
for a, g, b in ((1, 2, 3), (22, 23, 24), (43, 44, 45)):
    X, Y = ld(g), ld(b)
    m = np.round(enc(blur_fp(dec(bilerp(X, u, v)))) * 255) / 255
    d = np.abs(m - Y) * 255
    print(f'blur pass{b}: model vs port |diff| {d.mean():.3f} exact {np.mean(d < 0.5)*100:.1f}%  glow R {X[...,0].mean()*255:.2f}')
for (a1, g1, b0) in ((22, 23, 3), (43, 44, 24)):
    acc = ld(a1); src = acc[1::2, 1::2]; Yp = ld(b0); X = ld(g1)
    for name, s in (('acc[odd,odd]', src), ('acc[even,even]', acc[0::2, 0::2])):
        m = np.round(np.clip(s * 5 / 255 + Yp, 0, 1) * 255) / 255
        d = np.abs(m - X) * 255
        print(f'glow pass{g1} = q(K*{name} + pass{b0}): |diff| {d.mean():.3f} exact {np.mean(d < 0.5)*100:.1f}%  model R {m[...,0].mean()*255:.2f} port {X[...,0].mean()*255:.2f}')
