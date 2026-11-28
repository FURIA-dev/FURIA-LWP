"""The converter's sampling against a real ship: convert the ship's own game mesh
(.rcsmodel, chunks in node space; airbrakes untransformed) and compare with its .points2.

  convert_check.py <ship.points2> <ship.rcsmodel> [--extra F]

Prints the grid step each side shows, the share of points on the (x, z) grid, and the
points by |ny| decile. The game's meshes are not the exact mesh the original tool sampled
(40% of a ship's points lie off them), so this is statistical.
"""
import os, sys
import numpy as np
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import convert_model as cm
import points2_vs_mesh as pv, rcsmesh


def step_of(x):
    best = (0, 0)
    for s in np.arange(0.03, 0.09, 0.00002):
        sc = abs(np.exp(2j * np.pi * x / s).mean())
        if sc > best[0]:
            best = (sc, s)
    return best[1], best[0]


def stats(name, P, N):
    s, sc = step_of(P[:, 0])
    on = lambda v: np.abs(v / s - np.round(v / s)) < 0.07
    both = on(P[:, 0]) & on(P[:, 2])
    h = np.histogram(np.abs(N[:, 1]), bins=10, range=(0, 1.0001))[0]
    print(f"{name:10s} n {len(P):6d} step {s:.4f} (score {sc:.2f}) on the grid {both.mean():.3f}  by |ny|: {(h / len(P)).round(3).tolist()}")


def main(argv):
    extra = float(argv[argv.index("--extra") + 1]) if "--extra" in argv else 0.15
    P, N, _ = pv.read_points(argv[1])
    stats("game", P, N)
    T = []
    for ch in rcsmesh.load(argv[2]):
        for V, I in ch["subs"]:
            T.append(V[I])
    T = np.concatenate(T)
    Q, QN, s = cm.convert(T, "ship", len(P), extra, 1, log=lambda *_: None)
    stats("converter", Q, QN)


if __name__ == "__main__":
    main(sys.argv)
