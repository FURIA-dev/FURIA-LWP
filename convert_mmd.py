"""MikuMikuDance models for convert_model.py: .pmx, posed by a .vpd.

read_mmd(model, pose) -> triangles (n, 3, 3), right-handed, y up, facing +z.

The pose is applied in memory: bone tree, inherited (append) rotation and
translation, IK (CCD, with the one-axis solve for knees), linear skinning
(SDEF and QDEF as linear). No physics, no morphs: hair and skirts keep the
shape the pose's bones give them.
"""
import math, struct
import numpy as np


# ---------------------------------------------------------------- quaternions (x, y, z, w)

def qmul(a, b):
    ax, ay, az, aw = a; bx, by, bz, bw = b
    return np.array([aw * bx + ax * bw + ay * bz - az * by,
                     aw * by - ax * bz + ay * bw + az * bx,
                     aw * bz + ax * by - ay * bx + az * bw,
                     aw * bw - ax * bx - ay * by - az * bz])


def qinv(q):
    return np.array([-q[0], -q[1], -q[2], q[3]]) / (q @ q)


def qaxis(axis, angle):
    s = math.sin(angle / 2)
    return np.array([axis[0] * s, axis[1] * s, axis[2] * s, math.cos(angle / 2)])


def qmat(q):
    x, y, z, w = q / math.sqrt(q @ q)
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                     [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                     [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def matq(m):
    t = m[0, 0] + m[1, 1] + m[2, 2]
    if t > 0:
        s = math.sqrt(t + 1) * 2
        q = [(m[2, 1] - m[1, 2]) / s, (m[0, 2] - m[2, 0]) / s, (m[1, 0] - m[0, 1]) / s, s / 4]
    elif m[0, 0] > m[1, 1] and m[0, 0] > m[2, 2]:
        s = math.sqrt(1 + m[0, 0] - m[1, 1] - m[2, 2]) * 2
        q = [s / 4, (m[0, 1] + m[1, 0]) / s, (m[0, 2] + m[2, 0]) / s, (m[2, 1] - m[1, 2]) / s]
    elif m[1, 1] > m[2, 2]:
        s = math.sqrt(1 + m[1, 1] - m[0, 0] - m[2, 2]) * 2
        q = [(m[0, 1] + m[1, 0]) / s, s / 4, (m[1, 2] + m[2, 1]) / s, (m[0, 2] - m[2, 0]) / s]
    else:
        s = math.sqrt(1 + m[2, 2] - m[0, 0] - m[1, 1]) * 2
        q = [(m[0, 2] + m[2, 0]) / s, (m[1, 2] + m[2, 1]) / s, s / 4, (m[1, 0] - m[0, 1]) / s]
    return np.array(q)


def qslerp_id(q, w):
    """slerp(identity, q, w); w may exceed 1 or be negative."""
    q = q / math.sqrt(q @ q)
    if q[3] < 0:
        q = -q
    half = math.acos(min(1.0, q[3]))
    s = math.sin(half)
    if s < 1e-9:
        return np.array([0.0, 0.0, 0.0, 1.0])
    return qaxis(q[:3] / s, 2 * half * w)


QID = np.array([0.0, 0.0, 0.0, 1.0])


# ---------------------------------------------------------------- PMX

class Reader:
    def __init__(self, data):
        self.d, self.p = data, 0

    def un(self, fmt):
        v = struct.unpack_from("<" + fmt, self.d, self.p)
        self.p += struct.calcsize("<" + fmt)
        return v if len(v) > 1 else v[0]

    def idx(self, size, signed=True):
        return self.un({1: "b" if signed else "B", 2: "h" if signed else "H", 4: "i"}[size])

    def text(self, enc):
        n = self.un("i")
        s = self.d[self.p:self.p + n].decode(enc, errors="replace")
        self.p += n
        return s


class Bone:
    pass


def read_pmx(path):
    r = Reader(open(path, "rb").read())
    if r.d[:4] != b"PMX ":
        raise SystemExit(f"{path}: not a PMX file")
    r.p = 4
    r.un("f")
    g = r.un(f"{r.un('B')}B")
    enc = "utf-16-le" if g[0] == 0 else "utf-8"
    nuv, vs, ts, ms, bs = g[1], g[2], g[3], g[4], g[5]
    for _ in range(4):
        r.text(enc)

    n = r.un("i")
    V = np.zeros((n, 3))
    BI = np.zeros((n, 4), dtype=np.int64)
    BW = np.zeros((n, 4))
    for i in range(n):
        V[i] = r.un("3f")
        r.p += 20 + 16 * nuv                     # normal, uv, additional vec4s
        t = r.un("B")
        if t == 0:
            BI[i, 0] = r.idx(bs); BW[i, 0] = 1
        elif t in (1, 3):
            BI[i, 0] = r.idx(bs); BI[i, 1] = r.idx(bs)
            w = r.un("f"); BW[i, 0] = w; BW[i, 1] = 1 - w
            if t == 3:
                r.p += 36                        # SDEF's C, R0, R1
        elif t in (2, 4):
            BI[i] = [r.idx(bs) for _ in range(4)]
            BW[i] = r.un("4f")
        else:
            raise SystemExit(f"{path}: unknown weight type {t}")
        r.p += 4                                 # edge scale
    n = r.un("i")
    F = np.array([r.idx(vs, False) for _ in range(n)], dtype=np.int64).reshape(-1, 3)

    for _ in range(r.un("i")):
        r.text(enc)
    for _ in range(r.un("i")):                   # materials
        r.text(enc); r.text(enc)
        r.p += 16 + 12 + 4 + 12 + 1 + 16 + 4
        r.idx(ts); r.idx(ts)
        r.p += 1
        if r.un("B") == 0:
            r.idx(ts)
        else:
            r.p += 1
        r.text(enc)
        r.p += 4

    bones = []
    for i in range(r.un("i")):
        b = Bone()
        b.index = i
        b.name = r.text(enc); r.text(enc)
        b.pos = np.array(r.un("3f"))
        b.parent = r.idx(bs)
        b.layer = r.un("i")
        fl = b.flags = r.un("H")
        if fl & 0x0001: r.idx(bs)
        else: r.p += 12
        b.append = -1; b.append_w = 0.0
        if fl & 0x0300:
            b.append = r.idx(bs); b.append_w = r.un("f")
        if fl & 0x0400: r.p += 12
        if fl & 0x0800: r.p += 24
        if fl & 0x2000: r.p += 4
        b.ik = None
        if fl & 0x0020:
            target = r.idx(bs); loops = r.un("i"); limit = r.un("f")
            links = []
            for _ in range(r.un("i")):
                li = r.idx(bs)
                lim = None
                if r.un("B"):
                    lo = np.array(r.un("3f")); hi = np.array(r.un("3f"))
                    lim = (np.minimum(lo, hi), np.maximum(lo, hi))
                links.append((li, lim))
            b.ik = (target, loops, limit, links)
        bones.append(b)
    return V, F, BI, BW, bones


# ---------------------------------------------------------------- VPD

def read_vpd(path):
    raw = open(path, "rb").read()
    try:
        txt = raw.decode("cp932")
    except UnicodeDecodeError:
        txt = raw.decode("utf-8", errors="replace")
    if not txt.startswith("Vocaloid Pose Data file"):
        raise SystemExit(f"{path}: not a VPD pose file")
    pose = {}
    lines = [l.split("//")[0].strip() for l in txt.splitlines()]
    i = 0
    while i < len(lines):
        l = lines[i]
        if l.startswith("Bone") and "{" in l:
            name = l.split("{", 1)[1].strip()
            t = [float(x) for x in lines[i + 1].rstrip(";").split(",")]
            q = [float(x) for x in lines[i + 2].rstrip(";").split(",")]
            pose[name] = (np.array(t), np.array(q))
            i += 3
        else:
            i += 1
    return pose


# ---------------------------------------------------------------- posing

class Rig:
    def __init__(self, bones, pose, ik="auto"):
        self.b = bones
        self.ik_mode, self.ik_off = ik, []
        n = len(bones)
        self.kids = [[] for _ in range(n)]
        for b in bones:
            if 0 <= b.parent < n:
                self.kids[b.parent].append(b.index)
        self.t = np.zeros((n, 3)); self.q = np.tile(QID, (n, 1))
        self.used = 0
        for b in bones:
            if b.name in pose:
                self.t[b.index], self.q[b.index] = pose[b.name]
                self.used += 1
        self.ikq = np.tile(QID, (n, 1))
        self.apq = np.tile(QID, (n, 1)); self.apt = np.zeros((n, 3))
        self.plane = np.zeros(n)
        self.R = np.tile(np.eye(3), (n, 1, 1)); self.P = np.array([b.pos for b in bones])
        # A .vpd does not say whether an IK was switched off. auto: off when the
        # pose leaves the IK bone where it is and turns the chain by hand (a kick
        # posed on the leg bones).
        def still(i):
            return np.abs(self.t[i]).max() < 1e-5 and np.abs(self.q[i][:3]).max() < 1e-5
        self.is_link = np.zeros(n, dtype=bool)
        self.ik_on = np.zeros(n, dtype=bool)
        for b in bones:
            if not b.ik:
                continue
            links = [li for li, _ in b.ik[3] if 0 <= li < n]
            on = ik != "off" and not (ik == "auto" and still(b.index) and any(not still(li) for li in links))
            self.ik_on[b.index] = on
            if on:
                self.is_link[links] = True
            else:
                self.ik_off.append(b.name)

    def local(self, i):
        b = self.b[i]
        q = self.q[i]
        if self.is_link[i]:
            q = qmul(self.ikq[i], q)
        t = self.t[i].copy()
        if b.append >= 0:
            if b.flags & 0x0100: q = qmul(q, self.apq[i])
            if b.flags & 0x0200: t = t + self.apt[i]
        return q, t

    def update_append(self, i):
        b = self.b[i]
        a = b.append
        if a < 0 or a >= len(self.b):
            return
        src = self.b[a]
        if b.flags & 0x0100:
            q = self.apq[a] if (src.append >= 0 and src.flags & 0x0100) else self.q[a]
            if self.is_link[a]:
                q = qmul(self.ikq[a], q)
            self.apq[i] = qslerp_id(q, b.append_w)
        if b.flags & 0x0200:
            t = self.apt[a] if (src.append >= 0 and src.flags & 0x0200) else self.t[a]
            self.apt[i] = t * b.append_w

    def update_global(self, i, deep=True):
        b = self.b[i]
        q, t = self.local(i)
        R = qmat(q)
        if 0 <= b.parent < len(self.b):
            p = b.parent
            self.R[i] = self.R[p] @ R
            self.P[i] = self.R[p] @ (b.pos - self.b[p].pos + t) + self.P[p]
        else:
            self.R[i] = R
            self.P[i] = b.pos + t
        if deep:
            for k in self.kids[i]:
                self.update_global(k)

    def solve_ik(self, i):
        target, loops, limit, links = self.b[i].ik
        for li, _ in links:
            self.ikq[li] = QID; self.plane[li] = 0
            self.update_global(li)
        best, best_q = 1e30, None
        for it in range(loops):
            for li, lim in links:
                if li == target:
                    continue
                plane = None
                if lim is not None:
                    lo, hi = lim
                    nz = [(lo[k] != 0 or hi[k] != 0) for k in range(3)]
                    if sum(nz) == 1:
                        plane = nz.index(True)
                inv = self.R[li].T
                a = inv @ (self.P[target] - self.P[li])
                c = inv @ (self.P[i] - self.P[li])
                na, nc = np.linalg.norm(a), np.linalg.norm(c)
                if na < 1e-9 or nc < 1e-9:
                    continue
                a, c = a / na, c / nc
                ang = math.acos(max(-1.0, min(1.0, float(a @ c))))
                if plane is not None:
                    ang = min(ang, limit)
                    ax = np.zeros(3); ax[plane] = 1.0
                    d1 = (qmat(qaxis(ax, ang)) @ a) @ c
                    d2 = (qmat(qaxis(ax, -ang)) @ a) @ c
                    new = self.plane[li] + (ang if d1 > d2 else -ang)
                    lo_, hi_ = lim[0][plane], lim[1][plane]
                    if it == 0 and (new < lo_ or new > hi_):
                        if lo_ <= -new <= hi_:
                            new = -new
                        else:
                            half = (lo_ + hi_) / 2
                            if abs(half - new) > abs(half + new):
                                new = -new
                    new = max(lo_, min(hi_, new))
                    self.plane[li] = new
                    self.ikq[li] = qmul(qaxis(ax, new), qinv(self.q[li]))
                else:
                    if ang < 1e-5:
                        continue
                    ang = min(ang, limit)
                    ax = np.cross(a, c)
                    n = np.linalg.norm(ax)
                    if n < 1e-9:
                        continue
                    rot = qaxis(ax / n, ang)
                    chain = qmul(qmul(self.ikq[li], self.q[li]), rot)
                    if lim is not None:
                        chain = clamp_euler(chain, lim)
                    self.ikq[li] = qmul(chain, qinv(self.q[li]))
                self.update_global(li)
            d = np.linalg.norm(self.P[target] - self.P[i])
            if d < best:
                best = d
                best_q = [(li, self.ikq[li].copy()) for li, _ in links]
                if d < 1e-4:
                    break
        if best_q:
            for li, q in best_q:
                self.ikq[li] = q
            for li, _ in reversed(links):
                self.update_global(li)
        return best

    def run(self):
        order = sorted(range(len(self.b)), key=lambda i: (bool(self.b[i].flags & 0x1000), self.b[i].layer, i))
        worst = 0.0
        for i in order:
            self.update_append(i)
            self.update_global(i, deep=False)
            if self.ik_on[i]:
                worst = max(worst, self.solve_ik(i))
        return worst


def clamp_euler(q, lim):
    """Clamp a rotation's X, Y, Z angles (R = Rz Ry Rx) to the link's limits."""
    m = qmat(q)
    y = math.asin(max(-1.0, min(1.0, -m[2, 0])))
    x = math.atan2(m[2, 1], m[2, 2])
    z = math.atan2(m[1, 0], m[0, 0])
    e = np.clip([x, y, z], lim[0], lim[1])
    return qmul(qmul(qaxis([0, 0, 1], e[2]), qaxis([0, 1, 0], e[1])), qaxis([1, 0, 0], e[0]))


def read_mmd(path, pose=None, log=print, ik="auto"):
    if path.lower().endswith(".pmd"):
        raise SystemExit(f"{path}: .pmd is not supported yet (convert it to .pmx in PMX Editor)")
    V, F, BI, BW, bones = read_pmx(path)
    if pose:
        if pose.lower().endswith(".vmd"):
            raise SystemExit(f"{pose}: .vmd motions are not supported yet (.vpd poses are)")
        rig = Rig(bones, read_vpd(pose), ik)
        worst = rig.run()
        log(f"pose: {rig.used} of the pose's bones found in the model's {len(bones)}; IK error {worst:.3f}"
            + (f"; IK off: {', '.join(rig.ik_off)}" if rig.ik_off else ""))
        if rig.used == 0:
            raise SystemExit(f"{pose}: no bone of this pose is in the model")
        bind = np.array([b.pos for b in bones])
        out = np.zeros_like(V)
        nb = len(bones)
        for k in range(4):
            i = np.clip(BI[:, k], 0, nb - 1)
            w = BW[:, k] * (BI[:, k] >= 0)
            out += w[:, None] * (np.einsum("nij,nj->ni", rig.R[i], V - bind[i]) + rig.P[i])
        s = (BW * (BI >= 0)).sum(1)
        V = np.where(s[:, None] > 1e-6, out / np.maximum(s, 1e-6)[:, None], V)
    V = V * np.array([1.0, 1.0, -1.0])           # left-handed, facing -z -> right-handed, facing +z
    F = F[(F < len(V)).all(1)]
    return V[F], "y", "z"
