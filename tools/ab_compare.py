"""Compare the player's dumps with the port backend's (fury_ab), exactly.

    python tools/ab_compare.py <frame.rec> <player dir> <port dir>

<player dir>: fury_replay --final; <port dir>: fury_ab. Both hold last.rgba;
the player's targets are target<frame.rec id>.rgba, the port's tgt<k>.rgba in
creation order, matched here through frame.rec's TARGET_CREATE records.
Per pair: the share of pixels that differ at all, and the largest channel
difference (bytes, or for 8-byte texels as halves).
"""
import struct
import sys
from pathlib import Path

import numpy as np

REC_TARGET_CREATE = 4


def targets(rec):
    data = Path(rec).read_bytes()
    ids, o = [], 8
    while o + 8 <= len(data):
        op, n = struct.unpack_from('<II', data, o)
        if op == REC_TARGET_CREATE:
            ids.append(struct.unpack_from('<I', data, o + 8)[0])
        o += 8 + n
    return ids


def load(p):
    b = Path(p).read_bytes()
    w, h = struct.unpack_from('<II', b)
    px = np.frombuffer(b, np.uint8, offset=8)
    bpp = len(px) // (w * h)
    if bpp == 8:
        return w, h, px.view(np.float16).reshape(h, w, 4).astype(np.float32)
    return w, h, px.reshape(h, w, bpp).astype(np.int32)


def compare(name, a, b):
    if not (Path(a).exists() and Path(b).exists()):
        print(f'{name:22} missing {"player" if not Path(a).exists() else "port"}')
        return
    wa, ha, x = load(a)
    wb, hb, y = load(b)
    if (wa, ha) != (wb, hb) or x.shape != y.shape:
        print(f'{name:22} size {wa}x{ha} vs {wb}x{hb}')
        return
    d = np.abs(x - y)
    diff = (d.max(axis=2) > 0).mean() * 100
    per = ' '.join(f'{c}:{d[..., i].max():g}' for i, c in enumerate('RGBA'[:d.shape[2]]))
    print(f'{name:22} {wa}x{ha}  differ {diff:6.2f}%  max {per}')


def main():
    rec, mine, port = sys.argv[1:4]
    compare('last', f'{mine}/last.rgba', f'{port}/last.rgba')
    for k, i in enumerate(targets(rec)):
        compare(f'target{i} (tgt{k})', f'{mine}/target{i}.rgba', f'{port}/tgt{k}.rgba')


if __name__ == '__main__':
    main()
