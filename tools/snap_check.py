"""Truth check of a replayed target against RPCS3's own snapshot of it in the
capture: the memory blocks RPCS3 stored at that target's address (local
memory). They hold the PREVIOUS frame's output of that target (renderer.md
"From the port since 11-02"), so a draw replayed alone matches them only where
the frame-to-frame change is nil (the pinned static particle field: 99.9%).

    python tools/snap_check.py <capture.rrc.gz> <stream> <draw> <replay .rgba> [--png <out.png>]

<stream>: the capture through rrc_stream.py; it gives draw <draw>'s colour
target A: offset (0x0210), pitch (0x020C), clip size (0x0200, 0x0204) and
the antialiasing mode (SURFACE_FORMAT 0x0208 bits 12-15: 2x1 samples double
the width in memory). <replay .rgba>: a fury_replay --final dump of that
target (u32 w, h, then R,G,B,A rows), e.g. draw 1 alone:
    build/fury_replay.exe <rec> <spv> --draws 1 --final <dir>
Per snapshot block: the share of pixels whose R, G, B equal the replay's, max
and mean |difference|, alpha apart; and lit share (max channel > 16) and mean
colour of lit pixels on both sides. --png: the snapshot above the replay, 1/4
scale. Memory is A, R, G, B per pixel (big-endian ARGB8).
"""
import os
import struct
import sys

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'engine', 'ps3recomp', 'tools'))
import parse_rrc  # noqa: E402


def surface(stream, want):
    b = open(stream, 'rb').read()
    magic, ver, nb, nc = struct.unpack_from('<4sIII', b, 0)
    assert magic == b'RRCS', stream
    o = 16
    for _ in range(nb):
        loc, off, n = struct.unpack_from('<III', b, o)
        o += 12 + n
    st = {}
    method, inc, draws = 0, True, 0
    for _ in range(nc):
        h, v, n = struct.unpack_from('<III', b, o)
        o += 12 + 4 * n
        if h:
            method = h & 0xFFFC
            inc = not (h & 0x40000000)
        elif inc:
            method += 4
        if method >= 0xE000 or (method >> 13) & 7:
            continue
        m = method & 0x1FFC
        if m in (0x0194, 0x0208, 0x0210, 0x020C, 0x0200, 0x0204):
            st[m] = v
        elif m == 0x1808 and v:
            draws += 1
            if draws == want:
                return st
    sys.exit(f'{stream}: no draw {want}')


def main():
    a = sys.argv[1:]
    png = None
    if '--png' in a:
        i = a.index('--png'); png = a[i + 1]; del a[i:i + 2]
    if len(a) != 4:
        sys.exit(__doc__)
    cap, stream, want, dump = a[0], a[1], int(a[2]), a[3]
    st = surface(stream, want)
    off, pitch = st.get(0x0210, 0), st.get(0x020C, 0)
    w, hgt = st.get(0x0200, 0) >> 16, st.get(0x0204, 0) >> 16
    aa = (st.get(0x0208, 0) >> 12) & 0xF
    if st.get(0x0194, 0xFEED0000) != 0xFEED0000:
        sys.exit(f'draw {want}: colour A is not in local memory (context {st[0x0194]:#x})')
    sx = 2 if aa == 3 else 1   # CELL_GCM_SURFACE_DIAGONAL_CENTERED_2: 2x1 samples
    W = w * sx
    print(f'draw {want}: colour A at local {off:#010x}, pitch {pitch:#x}, clip {w}x{hgt}, aa mode {aa} -> {W}x{hgt} in memory')
    d = open(dump, 'rb').read()
    dw, dh = struct.unpack_from('<II', d)
    if (dw, dh) != (W, hgt):
        sys.exit(f'{dump} is {dw}x{dh}, the target {W}x{hgt}')
    r = np.frombuffer(d[8:8 + W * hgt * 4], np.uint8).reshape(hgt, W, 4).astype(int)
    cmds, mm, md = parse_rrc.parse(cap)
    need = pitch * (hgt - 1) + W * 4
    shots = [(i, md[ds]) for i, (o, loc, ds) in sorted(mm.items())
             if o == off and loc == 0 and md.get(ds) is not None and len(md[ds]) >= need]
    if not shots:
        print('  no snapshot of that address in the capture'); sys.exit(1)

    def lit(rgb, label):
        L = rgb.max(2) > 16
        m = rgb[L].reshape(-1, 3).mean(0) if L.any() else np.zeros(3)
        print(f'    {label:8s} lit {L.mean() * 100:6.2f}%, mean RGB of lit {m.round(1)}')

    # Where each block is applied: before command k, i.e. before draw n + 1
    # when n draws (BEGIN_END 0x1808 != 0) precede it.
    before, cur, ni, n = {}, 0, False, 0
    for cmd, val, ms in cmds:
        for x in ms:
            before.setdefault(x, n + 1)
        if cmd == 0:
            reg = cur
            if not ni: cur += 1
        else:
            reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
        if (reg << 2) == 0x1808 and val:
            n += 1

    first = None
    for i, blob in shots:
        print(f'  block {i}: applied before draw {before.get(i, "?")}')
        rows = np.frombuffer(blob, np.uint8)
        s = np.stack([rows[y * pitch:y * pitch + W * 4] for y in range(hgt)]).reshape(hgt, W, 4).astype(int)
        s = s[:, :, [1, 2, 3, 0]]   # A R G B -> R G B A
        dc = np.abs(s[:, :, :3] - r[:, :, :3]); da = np.abs(s[:, :, 3] - r[:, :, 3])
        print(f'  block {i}: RGB identical {(dc.max(2) == 0).mean() * 100:.3f}% of pixels, max |d| {dc.max()}, '
              f'mean |d| {dc.mean():.5f}; alpha identical {(da == 0).mean() * 100:.3f}%, max |d| {da.max()}')
        lit(s[:, :, :3], 'snapshot')
        lit(r[:, :, :3], 'replay')
        if first is None:
            first = s
    if png:
        from PIL import Image
        imgs = [first[:, :, :3], r[:, :, :3]]
        out = np.concatenate([np.asarray(Image.fromarray(np.ascontiguousarray(x.astype(np.uint8)))
                                         .resize((W // 4, hgt // 4), Image.BOX)) for x in imgs], 0)
        Image.fromarray(out).save(png)
        print(f'  wrote {png}')


if __name__ == '__main__':
    main()
