#!/usr/bin/env python3
"""OnEnable's start effect: the game's frame (with the menu) against ours (without), on the pixels
the menu cannot have reached.

    start_image_check.py <game.rgba> <ours.rgba> <menu_on.rgba> <menu_off.rgba> <op> <seed>
                         [--fury-logic build/fury_logic.exe] [--margin N]

In the game the start effect runs after the menu (its chain copies the display buffer as the
menu left it; tools/start_fx_check.sh's captures); the wallpaper draws no menu, so its chain
copies draw 25's output. Inputs (u32 w, h, then RGBA rows, as fury_replay / fury_frames dump):
  game      the capture record replayed whole (draw 25, the menu, the start effect)
  ours      our live frame with the same step (fury_frames --start-op)
  menu_on   the capture record replayed to its last menu draw (51): the chain's source in the game
  menu_off  the capture record replayed to draw 25: the chain's source here
M = the pixels where menu_on and menu_off differ (the menu's footprint). Each output pixel
depends on a source rectangle of the display buffer:
  outside what the opcode draws: the pixel itself;
  blend (03-0B): the pixel itself;
  level L quad (0D-25) in viewport (x, y, w, h): around ((px - x + 0.5) / w * W, (py - y + 0.5) / h * H),
    half size 2^(L+1) + margin (one level-L texel and the chain's filters, generously);
  strips (26-45): each strip's rows, around (u(px) * W, py), u from the strip's texcoords,
    half size 16 + margin (level 0 of the 5-level chain or the next, generously).
A pixel whose rectangle holds no pixel of M must be equal in game and ours, byte for byte. Prints
the counts (compared, equal, differ, not comparable) and PASS / FAIL.
"""
import os
import struct
import subprocess
import sys

import numpy as np


def load(p):
    d = open(p, "rb").read()
    w, h = struct.unpack_from("<II", d)
    return np.frombuffer(d, dtype=np.uint8, offset=8).reshape(h, w, 4)


def main():
    a = sys.argv[1:]
    if len(a) < 6:
        sys.exit(__doc__)
    opt = dict(zip(a[6::2], a[7::2]))
    exe = os.path.abspath(opt.get("--fury-logic", "build/fury_logic.exe"))
    margin = int(opt.get("--margin", "2"))
    game, ours, on, off = (load(p) for p in a[:4])
    op, seed = int(a[4], 0), int(a[5], 0)
    H, W = game.shape[:2]
    if not (ours.shape == on.shape == off.shape == game.shape):
        sys.exit(f"sizes differ: {game.shape} {ours.shape} {on.shape} {off.shape}")
    M = np.any(on != off, axis=2)
    S = np.zeros((H + 1, W + 1), dtype=np.int64)
    S[1:, 1:] = M.cumsum(0).cumsum(1)

    def any_in(x0, y0, x1, y1):
        """M has a pixel in [x0, x1] x [y0, y1] (inclusive, clipped), per element."""
        x0 = np.clip(x0, 0, W - 1); x1 = np.clip(x1, 0, W - 1)
        y0 = np.clip(y0, 0, H - 1); y1 = np.clip(y1, 0, H - 1)
        return (S[y1 + 1, x1 + 1] - S[y0, x1 + 1] - S[y1 + 1, x0] + S[y0, x0]) > 0

    py, px = np.mgrid[0:H, 0:W]
    bad = M.copy()   # the pixel itself
    desc = ""
    if 0x26 <= op <= 0x45:
        out = subprocess.run([exe, "--strips", hex(op), str(W), str(H)], capture_output=True, text=True).stdout
        r = 16 + margin
        for line in out.splitlines():
            t = line.split()
            if not t or t[0] != "strip":
                continue
            x, y, w, h = (int(v) for v in t[3:7])
            q = [struct.unpack("<f", struct.pack("<I", int(v, 16)))[0] for v in t[7:23]]
            u_left, u_right = q[2], q[6]   # vertices (-1, ..) and (1, ..): texcoord u
            rows = slice(y, y + h)
            uu = u_left + (px[rows] + 0.5) / W * (u_right - u_left)
            sx = (uu * W).astype(np.int64)
            sy = py[rows]
            bad[rows] = any_in(sx - r, sy - r, sx + r, sy + r)
        desc = f"strips ({hex(op)})"
    else:
        out = subprocess.run([exe, "--fx", hex(op), hex(seed), str(W), str(H)], capture_output=True, text=True).stdout
        t = out.split()
        f = dict(zip(t[::2], t[1::2]))
        i = t.index("viewport")
        x, y, w, h = (int(v) for v in t[i + 1:i + 5])
        kind, level = f["kind"], int(f["level"])
        if kind == "level":
            r = (1 << (level + 1)) + margin
            inside = (px >= x) & (px < x + w) & (py >= y) & (py < y + h)
            sx = ((px - x + 0.5) / w * W).astype(np.int64)
            sy = ((py - y + 0.5) / h * H).astype(np.int64)
            bad = np.where(inside, any_in(sx - r, sy - r, sx + r, sy + r), M)
        elif kind != "blend":
            sys.exit(f"op {op:#x}: kind {kind}, not drawn")
        desc = f"{kind} level {level} viewport {x} {y} {w} {h}"
    ok = ~bad
    eq = np.all(game == ours, axis=2)
    n_cmp = int(ok.sum()); n_eq = int((eq & ok).sum())
    print(f"op {op:#x} seed {seed:08x} ({desc}), {W}x{H}: menu footprint {int(M.sum())} pixels; "
          f"compared {n_cmp} ({100.0 * n_cmp / (W * H):.1f}%), equal {n_eq}, differ {n_cmp - n_eq}; "
          f"not comparable {W * H - n_cmp}; of those equal anyway {int((eq & bad).sum())}")
    if n_cmp - n_eq:
        ys, xs = np.nonzero(ok & ~eq)
        for k in range(min(5, len(xs))):
            print(f"  ({xs[k]}, {ys[k]}): game {game[ys[k], xs[k]]} ours {ours[ys[k], xs[k]]}")
    print("PASS" if n_cmp and n_cmp == n_eq else "FAIL")
    return 0 if n_cmp and n_cmp == n_eq else 1


if __name__ == "__main__":
    sys.exit(main())
