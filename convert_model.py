"""Convert a 3D model to a .points2 point cloud for the Fury background.

Drop a model (.fbx binary, .obj, .stl, .pmx) onto convert_model.bat, or run:

  python convert_model.py <model> [options]

The result goes to models/User/<name>.points2 beside this script (-o to choose).
Needs Python 3 and numpy. No game data is read or needed.

How the game's ship files look (measured on the 19 originals, docs/points2_format.md)
and what this reproduces:
  - the ship is projected straight down (along y) onto a regular grid in x and z;
    every triangle gets a point where a grid node falls inside its projection, with
    the triangle's face normal. Flat surfaces are dense, steep ones sparse;
  - a share of the points lies off the grid (edges, small parts): here random
    samples, by area;
  - the grid step is chosen per model so the count lands just under the game's
    cap of 55000; records sorted by z; 4 random bytes per point.

options:
  -o FILE          output file
  --style ship     the ships' top-down grid (default)
  --style even     every surface on a grid along its own dominant axis: no sparse
                   sides, for models that are not flat craft
  --count N        target point count (default 54000, at most 55000)
  --up x|y|z|-x|-y|-z      the model's up axis (default: the file's, else y)
  --front x|y|z|-x|-y|-z   the model's nose direction (default: its longest
                   horizontal axis; --flip turns it around)
  --flip           nose to tail
  --size L W H     fit box, length width height (default 13.3 5.0 2.9, the ships')
  --extra F        off-grid points as a fraction of the grid density (default 0.2)
  --seed N         random seed (default 1)
  --preview FILE   write a PNG of the result (needs matplotlib)
  --pose FILE      MikuMikuDance models (.pmx): a .vpd pose, applied before the
                   conversion (bones and IK; no physics, no morphs)
  --ik auto|on|off the pose's IK (a .vpd does not say; auto: off for a chain the
                   pose turns by hand while its IK bone stays put)
"""
import os, struct, sys, zlib
import numpy as np

CAP = 55000


# ---------------------------------------------------------------- readers

def read_obj(path):
    V, T = [], []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("v "):
                V.append([float(x) for x in line.split()[1:4]])
            elif line.startswith("f "):
                idx = [int(p.split("/")[0]) for p in line.split()[1:]]
                idx = [i - 1 if i > 0 else len(V) + i for i in idx]
                for k in range(1, len(idx) - 1):
                    T.append((idx[0], idx[k], idx[k + 1]))
    V = np.array(V, dtype=np.float64).reshape(-1, 3)
    T = np.array(T, dtype=np.int64).reshape(-1, 3)
    return V[T], None


def read_stl(path):
    """Binary or ASCII STL; up is z (the 3D-printing convention). A binary file is
    told by its size, since some begin with "solid" too."""
    d = open(path, "rb").read()
    if len(d) >= 84 and len(d) == 84 + 50 * struct.unpack("<I", d[80:84])[0]:
        n = struct.unpack("<I", d[80:84])[0]
        rec = np.frombuffer(d, dtype=np.dtype([("n", "<f4", 3), ("v", "<f4", (3, 3)), ("a", "<u2")]),
                            count=n, offset=84)
        T = rec["v"].astype(np.float64)
    else:
        V = [[float(x) for x in ln.split()[1:4]] for ln in d.decode("utf-8", "replace").splitlines()
             if ln.strip().startswith("vertex")]
        T = np.array(V, dtype=np.float64).reshape(-1, 3, 3)
    return T, "z"


class Fbx:
    """Binary FBX: just enough for meshes, their node transforms and the up axis."""

    def __init__(self, path):
        self.d = d = open(path, "rb").read()
        if d[:20] != b"Kaydara FBX Binary  ":
            raise SystemExit(f"{path}: not a binary FBX (ASCII FBX is not supported; re-export as binary or .obj)")
        self.wide = struct.unpack("<I", d[23:27])[0] >= 7500
        self.top = self.children(27, len(d))

    def children(self, o, end):
        out = []
        hs = 25 if self.wide else 13
        while o + hs <= end:
            if self.wide:
                eo, np_, pl = struct.unpack("<QQQ", self.d[o:o + 24]); nl = self.d[o + 24]
            else:
                eo, np_, pl = struct.unpack("<III", self.d[o:o + 12]); nl = self.d[o + 12]
            if eo == 0:
                break
            name = self.d[o + hs:o + hs + nl].decode("latin1")
            out.append((name, o + hs + nl, np_, pl, eo))
            o = eo
        return out

    def props(self, node):
        d, o = self.d, node[1]
        out = []
        for _ in range(node[2]):
            t = chr(d[o]); o += 1
            if t in "YCIFDL":
                fmt, n = {"Y": ("<h", 2), "C": ("<b", 1), "I": ("<i", 4), "F": ("<f", 4), "D": ("<d", 8), "L": ("<q", 8)}[t]
                out.append(struct.unpack(fmt, d[o:o + n])[0]); o += n
            elif t in "fdlib":
                n, enc, cl = struct.unpack("<III", d[o:o + 12]); o += 12
                raw = d[o:o + cl]; o += cl
                if enc:
                    raw = zlib.decompress(raw)
                out.append(np.frombuffer(raw, dtype={"f": "<f4", "d": "<f8", "l": "<i8", "i": "<i4", "b": "i1"}[t], count=n))
            elif t in "SR":
                n = struct.unpack("<I", d[o:o + 4])[0]; o += 4
                out.append(d[o:o + n] if t == "R" else d[o:o + n].decode("utf-8", "replace")); o += n
            else:
                raise SystemExit(f"FBX: unknown property type {t!r}")
        return out

    def kids(self, node):
        return self.children(node[1] + node[3], node[4])

    def find(self, nodes, name):
        return [n for n in nodes if n[0] == name]

    def p70(self, node):
        res = {}
        for pr in self.find(self.kids(node), "Properties70"):
            for p in self.find(self.kids(pr), "P"):
                v = self.props(p)
                res[v[0]] = v[4:]
        return res


def euler(deg, order=0):
    x, y, z = np.radians(deg)
    cx, sx, cy, sy, cz, sz = np.cos(x), np.sin(x), np.cos(y), np.sin(y), np.cos(z), np.sin(z)
    X = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
    Y = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    Z = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
    seq = ["XYZ", "XZY", "YZX", "YXZ", "ZXY", "ZYX"][order if 0 <= order < 6 else 0]
    M = np.eye(3)
    for a in seq:                      # first axis applied first: R = last * ... * first
        M = {"X": X, "Y": Y, "Z": Z}[a] @ M
    return M


def m4(R=None, t=None, s=None):
    M = np.eye(4)
    if R is not None:
        M[:3, :3] = R
    if s is not None:
        M[:3, :3] = M[:3, :3] @ np.diag(s)
    if t is not None:
        M[:3, 3] = t
    return M


def read_fbx(path):
    fb = Fbx(path)
    objs = fb.find(fb.top, "Objects")
    geo, model = {}, {}
    for ob in objs:
        for n in fb.kids(ob):
            if n[0] == "Geometry":
                pr = fb.props(n)
                k = {c[0]: c for c in fb.kids(n)}
                if "Vertices" in k and "PolygonVertexIndex" in k:
                    geo[pr[0]] = (fb.props(k["Vertices"])[0].reshape(-1, 3).astype(np.float64),
                                  fb.props(k["PolygonVertexIndex"])[0].astype(np.int64))
            elif n[0] == "Model":
                pr = fb.props(n)
                model[pr[0]] = fb.p70(n)
    parent = {}
    for cn in fb.find(fb.top, "Connections"):
        for c in fb.find(fb.kids(cn), "C"):
            v = fb.props(c)
            if v[0] == "OO":
                parent.setdefault(v[1], []).append(v[2])

    def vec(p, key, default):
        v = p.get(key)
        return np.array(v[:3], dtype=np.float64) if v else np.array(default, dtype=np.float64)

    cache = {}

    def world(mid):
        if mid in cache:
            return cache[mid]
        p = model[mid]
        order = int(p.get("RotationOrder", [0])[0])
        T = m4(t=vec(p, "Lcl Translation", (0, 0, 0)))
        Roff = m4(t=vec(p, "RotationOffset", (0, 0, 0)))
        Rp = m4(t=vec(p, "RotationPivot", (0, 0, 0)))
        Rpre = m4(R=euler(vec(p, "PreRotation", (0, 0, 0))))
        R = m4(R=euler(vec(p, "Lcl Rotation", (0, 0, 0)), order))
        Rpost = m4(R=euler(vec(p, "PostRotation", (0, 0, 0))))
        Soff = m4(t=vec(p, "ScalingOffset", (0, 0, 0)))
        Sp = m4(t=vec(p, "ScalingPivot", (0, 0, 0)))
        S = m4(s=vec(p, "Lcl Scaling", (1, 1, 1)))
        L = T @ Roff @ Rp @ Rpre @ R @ np.linalg.inv(Rpost) @ np.linalg.inv(Rp) @ Soff @ Sp @ S @ np.linalg.inv(Sp)
        P = np.eye(4)
        for q in parent.get(mid, []):
            if q in model:
                P = world(q); break
        cache[mid] = P @ L
        return cache[mid]

    tris = []
    for gid, (V, I) in geo.items():
        owners = [q for q in parent.get(gid, []) if q in model] or [None]
        ends = np.where(I < 0)[0]
        starts = np.concatenate([[0], ends[:-1] + 1])
        I = np.where(I < 0, ~I, I)
        n = ends - starts + 1
        fan = []
        for size in np.unique(n):
            if size < 3:
                continue
            s0 = starts[n == size]
            for k in range(1, size - 1):
                fan.append(np.stack([I[s0], I[s0 + k], I[s0 + k + 1]], axis=1))
        if not fan:
            continue
        F = np.concatenate(fan)
        for mid in owners:
            M = np.eye(4)
            if mid is not None:
                p = model[mid]
                G = m4(t=vec(p, "GeometricTranslation", (0, 0, 0))) @ m4(R=euler(vec(p, "GeometricRotation", (0, 0, 0)))) \
                    @ m4(s=vec(p, "GeometricScaling", (1, 1, 1)))
                M = world(mid) @ G
            W = V @ M[:3, :3].T + M[:3, 3]
            tris.append(W[F])
    if not tris:
        raise SystemExit(f"{path}: no meshes found")
    up = None
    for gs in fb.find(fb.top, "GlobalSettings"):
        p = fb.p70(gs)
        if "UpAxis" in p:
            up = ("-" if int(p.get("UpAxisSign", [1])[0]) < 0 else "") + "xyz"[int(p["UpAxis"][0])]
    return np.concatenate(tris), up


# ---------------------------------------------------------------- orientation and fit

def axis(name):
    v = np.zeros(3); v["xyz".index(name[-1])] = -1.0 if name.startswith("-") else 1.0
    return v


def orient(T, up, front, flip):
    """Rotate so that up is +y and the nose +z (the ships': length along z)."""
    u = axis(up)
    if front:
        f = axis(front)
        if abs(f @ u) > 0.5:
            raise SystemExit("--front and --up are the same axis")
    else:
        P = T.reshape(-1, 3)
        ext = P.max(0) - P.min(0)
        ext[np.abs(u) > 0.5] = -1
        f = np.zeros(3); f[int(np.argmax(ext))] = 1.0
    if flip:
        f = -f
    r = np.cross(u, f)                       # x = up x front (right-handed, y up, z front)
    R = np.stack([r, u, f])                  # rows: new x, y, z in old coordinates
    return T @ R.T


def fit(T, size):
    P = T.reshape(-1, 3)
    lo, hi = P.min(0), P.max(0)
    L, W, H = size
    k = min(W / max(hi[0] - lo[0], 1e-12), H / max(hi[1] - lo[1], 1e-12), L / max(hi[2] - lo[2], 1e-12))
    return (T - (lo + hi) / 2) * k


# ---------------------------------------------------------------- sampling

def lattice(T, s, ax):
    """Grid nodes (step s, through the origin) inside each triangle's projection along
    axis ax; the node's missing coordinate from the triangle's plane. Edges inclusive.
    Returns (points, triangle index)."""
    a, b = [(1, 2), (2, 0), (0, 1)][ax]          # the two grid axes
    A, B, C = T[:, 0], T[:, 1], T[:, 2]
    lo = np.minimum(np.minimum(A, B), C); hi = np.maximum(np.maximum(A, B), C)
    i0 = np.ceil(lo[:, a] / s - 1e-9).astype(np.int64); i1 = np.floor(hi[:, a] / s + 1e-9).astype(np.int64)
    k0 = np.ceil(lo[:, b] / s - 1e-9).astype(np.int64); k1 = np.floor(hi[:, b] / s + 1e-9).astype(np.int64)
    ni, nk = np.maximum(i1 - i0 + 1, 0), np.maximum(k1 - k0 + 1, 0)
    n = ni * nk
    sel = np.where(n > 0)[0]
    if not len(sel):
        return np.zeros((0, 3)), np.zeros(0, dtype=np.int64)
    tri = np.repeat(sel, n[sel])
    first = np.cumsum(n[sel]) - n[sel]
    j = np.arange(len(tri)) - np.repeat(first, n[sel])
    pa = (i0[tri] + j // nk[tri]) * s
    pb = (k0[tri] + j % nk[tri]) * s
    A, B, C = A[tri], B[tri], C[tri]
    d = (B[:, a] - A[:, a]) * (C[:, b] - A[:, b]) - (B[:, b] - A[:, b]) * (C[:, a] - A[:, a])
    ok = np.abs(d) > 1e-12
    dd = np.where(ok, d, 1.0)
    w1 = ((pa - A[:, a]) * (C[:, b] - A[:, b]) - (pb - A[:, b]) * (C[:, a] - A[:, a])) / dd
    w2 = ((B[:, a] - A[:, a]) * (pb - A[:, b]) - (B[:, b] - A[:, b]) * (pa - A[:, a])) / dd
    e = 1e-7
    ok &= (w1 >= -e) & (w2 >= -e) & (w1 + w2 <= 1 + e)
    P = np.empty((int(ok.sum()), 3))
    P[:, a] = pa[ok]; P[:, b] = pb[ok]
    P[:, ax] = (A[:, ax] + w1 * (B[:, ax] - A[:, ax]) + w2 * (C[:, ax] - A[:, ax]))[ok]
    return P, tri[ok]


def sample(T, FN, area, s, style, extra, seed):
    if style == "ship":
        P, ti = lattice(T, s, 1)
    else:
        dom = np.argmax(np.abs(FN), axis=1)
        parts = []
        for ax in range(3):
            sel = np.where(dom == ax)[0]
            p, t = lattice(T[sel], s, ax)
            parts.append((p, sel[t]))
        P = np.concatenate([p for p, _ in parts]); ti = np.concatenate([t for _, t in parts])
    if extra > 0:
        rng = np.random.default_rng(seed)
        want = extra * area / (s * s)
        n = np.floor(want).astype(np.int64) + (rng.random(len(area)) < want - np.floor(want))
        t = np.repeat(np.arange(len(area)), n)
        r1, r2 = np.sqrt(rng.random(len(t))), rng.random(len(t))
        Q = T[t, 0] * (1 - r1)[:, None] + T[t, 1] * (r1 * (1 - r2))[:, None] + T[t, 2] * (r1 * r2)[:, None]
        P = np.concatenate([P, Q]); ti = np.concatenate([ti, t])
    return P, ti


def convert(T, style="ship", count=54000, extra=0.2, seed=1, log=print):
    FN = np.cross(T[:, 1] - T[:, 0], T[:, 2] - T[:, 0])
    ln = np.linalg.norm(FN, axis=1)
    keep = ln > 1e-14
    T, FN, ln = T[keep], FN[keep], ln[keep]
    FN = FN / ln[:, None]
    area = ln / 2
    proj = (area * (np.abs(FN[:, 1]) if style == "ship" else np.abs(FN).max(1))).sum() + extra * area.sum()
    s = np.sqrt(proj / count)                      # first guess; then bisect on the real count
    lo, hi = s * 0.5, s * 2.0
    best = None
    for _ in range(28):
        P, ti = sample(T, FN, area, s, style, extra, seed)
        if len(P) <= min(count, CAP) and (best is None or len(P) > len(best[0])):
            best = (P, ti, s)
        if len(P) > count:
            lo = s
        else:
            hi = s
        if best is not None and count - len(best[0]) <= max(count // 400, 1):
            break
        s = (lo + hi) / 2
    if best is None:
        raise SystemExit("could not reach the point count; is the model empty?")
    P, ti, s = best
    log(f"grid step {s:.4f}: {len(P)} points from {len(T)} triangles (area {area.sum():.1f})")
    return P, FN[ti], s


def write_points2(path, P, N, seed=1):
    order = np.argsort(P[:, 2], kind="stable")
    P, N = P[order], N[order]
    n = len(P)
    rec = np.zeros((n, 16), dtype=np.uint8)
    rec[:, 0:6] = np.frombuffer(P.astype(">f2").tobytes(), dtype=np.uint8).reshape(n, 6)
    rec[:, 6:10] = np.random.default_rng(seed + 1).integers(0, 256, (n, 4), dtype=np.uint8)
    rec[:, 10:13] = np.clip((N + 1.0) * 127.5, 0, 255).astype(np.uint8)
    hdr = bytearray(0x80)
    struct.pack_into(">II", hdr, 4, n, 16)
    struct.pack_into(">3f", hdr, 0x10, *P.min(0))
    struct.pack_into(">3f", hdr, 0x1C, *P.max(0))
    struct.pack_into(">I", hdr, 0x28, 0x80)
    struct.pack_into(">16f", hdr, 0x3C, *np.eye(4).ravel())
    with open(path, "wb") as f:
        f.write(bytes(hdr) + rec.tobytes())


def preview(path, P, title):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    fig, ax = plt.subplots(1, 3, figsize=(18, 7), facecolor="black")
    for a, (i, j, name) in zip(ax, ((2, 0, "top (z right, x up)"), (2, 1, "side (z right, y up)"), (0, 1, "front (x right, y up)"))):
        a.scatter(P[:, i], P[:, j], s=0.15, c="#7fd4ff", linewidths=0)
        a.set_aspect("equal"); a.set_facecolor("black"); a.set_title(name, color="white"); a.tick_params(colors="gray")
    fig.suptitle(title, color="white")
    fig.savefig(path, dpi=110, facecolor="black")


def main(argv):
    args = argv[1:]
    if not args or args[0] in ("-h", "--help"):
        raise SystemExit(__doc__)
    src = args.pop(0)
    opt = dict(o=None, style="ship", count=54000, up=None, front=None, flip=False, size=(13.3, 5.0, 2.9),
               extra=0.2, seed=1, preview=None, pose=None, ik="auto")
    while args:
        a = args.pop(0)
        if a == "-o": opt["o"] = args.pop(0)
        elif a == "--style": opt["style"] = args.pop(0)
        elif a == "--count": opt["count"] = min(int(args.pop(0)), CAP)
        elif a == "--up": opt["up"] = args.pop(0)
        elif a == "--front": opt["front"] = args.pop(0)
        elif a == "--flip": opt["flip"] = True
        elif a == "--size": opt["size"] = tuple(float(args.pop(0)) for _ in range(3))
        elif a == "--extra": opt["extra"] = float(args.pop(0))
        elif a == "--seed": opt["seed"] = int(args.pop(0))
        elif a == "--preview": opt["preview"] = args.pop(0)
        elif a == "--pose": opt["pose"] = args.pop(0)
        elif a == "--ik": opt["ik"] = args.pop(0)
        else: raise SystemExit(f"unknown option {a}\n\n{__doc__}")
    if opt["style"] not in ("ship", "even"):
        raise SystemExit("--style is ship or even")
    ext = os.path.splitext(src)[1].lower()
    front = None
    if opt["pose"] and ext not in (".pmx", ".pmd"):
        raise SystemExit("--pose is for MikuMikuDance models (.pmx); pose other formats in a modelling tool")
    if ext in (".pmx", ".pmd"):
        import convert_mmd
        T, up, front = convert_mmd.read_mmd(src, opt["pose"], ik=opt["ik"])
    elif ext == ".fbx":
        T, up = read_fbx(src)
    elif ext == ".obj":
        T, up = read_obj(src)
    elif ext == ".stl":
        T, up = read_stl(src)
    else:
        raise SystemExit(f"{src}: unsupported format (binary .fbx, .obj, .stl, .pmx)")
    T = T[np.isfinite(T).all(axis=(1, 2))]
    print(f"{os.path.basename(src)}: {len(T)} triangles, up axis {opt['up'] or up or 'y'}")
    T = fit(orient(T, opt["up"] or up or "y", opt["front"] or front, opt["flip"]), opt["size"])
    P, N, s = convert(T, opt["style"], opt["count"], opt["extra"], opt["seed"])
    out = opt["o"]
    if not out:
        d = os.path.join(os.path.dirname(os.path.abspath(__file__)), "models", "User")
        os.makedirs(d, exist_ok=True)
        name = os.path.splitext(os.path.basename(src))[0]
        if opt["pose"]:
            name += "_" + os.path.splitext(os.path.basename(opt["pose"]))[0]
        out = os.path.join(d, name + ".points2")
    write_points2(out, P, N, opt["seed"])
    lo, hi = P.min(0), P.max(0)
    print(f"size {hi[0] - lo[0]:.2f} x {hi[1] - lo[1]:.2f} x {hi[2] - lo[2]:.2f} (width, height, length) -> {out}")
    if opt["preview"]:
        preview(opt["preview"], P, f"{os.path.basename(out)}: {len(P)} points, {opt['style']} style")


if __name__ == "__main__":
    code = 0
    try:
        main(sys.argv)
    except SystemExit as e:
        code = e.code if isinstance(e.code, int) else 1
        if not isinstance(e.code, int) and e.code:
            print(e.code)
    except Exception as e:
        code = 1
        print(f"failed: {e}")
    if os.environ.get("FURY_CONVERT_PAUSE"):
        try:
            input("press Enter to close")
        except EOFError:
            pass
    sys.exit(code)
