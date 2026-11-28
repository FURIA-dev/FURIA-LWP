"""How a ship's .points2 relates to its .rcsmodel meshes.

  points2_vs_mesh.py <ship.points2> <a.rcsmodel> [b.rcsmodel ...]

Per mesh chunk: how many points lie on it (nearest triangle over all given chunks, exact
point-triangle distance over the 48 nearest centroids), the distance, the point normal against
the triangle's face normal, and points per triangle against area.
"""
import struct, sys
import numpy as np
from scipy.spatial import cKDTree
import rcsmesh


def read_points(path):
    d = open(path, "rb").read()
    n = struct.unpack(">I", d[4:8])[0]
    rec = np.frombuffer(d, dtype=np.uint8, count=n * 16, offset=0x80).reshape(n, 16)
    pos = np.frombuffer(rec[:, :6].tobytes(), dtype=">f2").reshape(n, 3).astype(np.float64)
    nrm = rec[:, 10:13].astype(np.float64) / 255 * 2 - 1
    return pos, nrm, rec


def closest(P, A, B, C):
    """Closest point on triangles ABC to points P (all [n,3]); Ericson's regions."""
    ab, ac, ap = B - A, C - A, P - A
    d1, d2 = (ab * ap).sum(1), (ac * ap).sum(1)
    bp = P - B; d3, d4 = (ab * bp).sum(1), (ac * bp).sum(1)
    cp = P - C; d5, d6 = (ab * cp).sum(1), (ac * cp).sum(1)
    vc, vb, va = d1 * d4 - d3 * d2, d5 * d2 - d1 * d6, d3 * d6 - d5 * d4
    den = va + vb + vc
    den = np.where(np.abs(den) < 1e-30, 1e-30, den)
    v, w = vb / den, vc / den
    Q = A + ab * v[:, None] + ac * w[:, None]
    def put(mask, val):
        Q[mask] = val[mask]
    s = lambda x: np.where(np.abs(x) < 1e-30, 1e-30, x)
    put((va <= 0) & (d4 - d3 >= 0) & (d5 - d6 >= 0), B + (C - B) * ((d4 - d3) / s((d4 - d3) + (d5 - d6)))[:, None])
    put((vb <= 0) & (d2 >= 0) & (d6 <= 0), A + ac * (d2 / s(d2 - d6))[:, None])
    put((vc <= 0) & (d1 >= 0) & (d3 <= 0), A + ab * (d1 / s(d1 - d3))[:, None])
    put((d6 >= 0) & (d5 <= d6), C)
    put((d3 >= 0) & (d4 <= d3), B)
    put((d1 <= 0) & (d2 <= 0), A)
    return Q


def main(argv):
    P, N, _ = read_points(argv[1])
    A, B, C, tag = [], [], [], []
    names = []
    for path in argv[2:]:
        for k, ch in enumerate(rcsmesh.load(path)):
            for V, I in ch["subs"]:
                A.append(V[I[:, 0]]); B.append(V[I[:, 1]]); C.append(V[I[:, 2]])
                tag += [len(names)] * len(I)
            names.append(f"{path.split('/')[-1].split(chr(92))[-1]} chunk {k} {ch['hash']:08X}")
    A, B, C, tag = np.concatenate(A), np.concatenate(B), np.concatenate(C), np.array(tag)
    fn = np.cross(B - A, C - A)
    area = np.linalg.norm(fn, axis=1) / 2
    fn = fn / np.maximum(np.linalg.norm(fn, axis=1), 1e-30)[:, None]
    K = min(48, len(A))
    _, idx = cKDTree((A + B + C) / 3).query(P, k=K)
    best = np.full(len(P), 1e9); bt = np.zeros(len(P), dtype=np.int64)
    for j in range(K):
        t = idx[:, j]
        dist = np.linalg.norm(P - closest(P, A[t], B[t], C[t]), axis=1)
        m = dist < best
        best[m] = dist[m]; bt[m] = t[m]
    print(f"{len(P)} points; {len(A)} triangles in {len(names)} chunks")
    print(f"distance to the nearest triangle: p50 {np.percentile(best,50):.5f} p90 {np.percentile(best,90):.5f}"
          f" p99 {np.percentile(best,99):.5f} max {best.max():.5f}")
    dot = (N * fn[bt]).sum(1)
    on = best < 0.01
    print(f"on a surface (< 0.01): {on.sum()}; normal . face normal there: p10 {np.percentile(dot[on],10):.3f}"
          f" p50 {np.percentile(dot[on],50):.3f} p90 {np.percentile(dot[on],90):.3f}; < 0: {(dot[on] < 0).sum()}")
    for c in range(len(names)):
        m = tag[bt] == c
        ta = tag == c
        cnt = np.bincount(bt[m & on], minlength=len(A))[ta]
        ar = area[ta]
        r = np.corrcoef(cnt, ar)[0, 1] if cnt.sum() > 10 and ar.std() > 0 else float("nan")
        dens = cnt.sum() / ar.sum() if ar.sum() else 0
        print(f"  {names[c]:44s} tris {ta.sum():6d} area {ar.sum():8.2f} points {m.sum():6d} on {int((m & on).sum()):6d}"
              f" per area {dens:8.1f} corr(count, area) {r:.3f} tris hit {(cnt > 0).sum()}")
    return P, best, bt, tag, area, on


if __name__ == "__main__":
    main(sys.argv)
