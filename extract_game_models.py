"""Extract WipEout HD Fury's ship models for the animated background.

Drop a game archive, or the game folder that holds them, onto
extract_game_models.bat (or onto this file, or run:
python extract_game_models.py <archive.psarc | game folder> [--any]).

  data00.psarc             the 19 files data/FE/Fury/*.points2, written
                           unchanged to models/Fury/ (the background's own
                           ships; on by default)
  data02.psarc, data03.psarc
                           WipEout HD's ships (8 teams and the Zone ship; the
                           4 add-on teams), which the game has no point files
                           for: each ship's main model (ship.rcsmodel placed by
                           ship.vex) is converted to models/HD/<ship>.points2
                           (off by default; tick the folder in the settings)
  the game folder          all of the above that it holds

The archive is recognised by its contents, not its name. An HD ship is
converted only if its two files are the known ones (MD5); --any converts
whatever is there. models/User/ is created for converted models.

The point files need only Python 3; the HD ships also need numpy and
convert_model.py beside this script. Without Python: extract_game_models.exe
does the same, with the same output. Nothing is written to the game's files.
"""
import hashlib, os, struct, sys, zlib

PREFIX, SUFFIX = "data/fe/fury/", ".points2"
ZLIB = (b"\x78\xda", b"\x78\x9c", b"\x78\x01")
ARCHIVES = ("data00.psarc", "data02.psarc", "data03.psarc")

# WipEout HD's ships: folder under data/ships/, then the MD5 of ship.rcsmodel
# and ship.vex (BCES00664, the Fury disc).
HD_SHIPS = {
    "ag_systems": ("28edb941eb75f834be2f4dcb3544b171", "d0b3445e1bcf2d55be7e9cdafcbab967"),
    "assegai": ("da95572f1fb82bdb2b819437c1a196a4", "6464f49cddfeeaeffd402857ab8b57cc"),
    "egx": ("3761b942123e93027bae970a84a1014c", "5dfc61e2a6c3722be1751877eaaa2c66"),
    "feisar": ("7e9913c5656ba1bccf01bb3773196dc2", "1fe10085d6880ceec9bdacd47617e7ad"),
    "goteki": ("8894b0cbd57b6e7ecf56aa6afdd7d199", "18b14091692465f1bf47dd2025e849d7"),
    "piranha": ("832316fcba0054b6a2bcb1c9b1233dbc", "3df04337d699c7216569d494f6380732"),
    "qirex": ("5f3340363d534918bbaf000df46e47ff", "94ef6317c8513c6867798141fe6f031c"),
    "triakis": ("16bfa9865727f969aea118823572ac23", "6d1d855411b8ec51936908aedff63829"),
    "zone": ("27fd9cdf11d6452376c7cc37bd4e4327", "5463c7c1a678c28b2c80cdcd26514616"),
    "auricom": ("a48c046c851d0af24b0f8a9ef7e406dd", "f8377e012082dbadecb29e0f3b5fc451"),
    "harimau": ("066a3b03493efd02efbe04408a4a48ed", "c1e5594373d5c3e0aae3a2013c828c3b"),
    "icaras": ("de219339b4ef36a8f7afa58726252a43", "a9100e88d8e66b90c1fb16fd26cd1116"),
    "mirage": ("a659325a968ecc7a1db6d4ce65c6da05", "ae987a66d5f0650a78089dc47090682f"),
}
# Joints whose mesh is modelled a half turn round (ship, joint name prefix ->
# axis): the reading below leaves these off the hull by 0.2-0.6, the half
# turn puts them on it (0.03-0.05), left and right alike. Where the file says
# so is not known.
HD_HALF_TURN = {("assegai", "Airbrake_"): 2, ("triakis", "Flap_"): 1}
HD_COUNT = 54000        # as convert_model's default; the game's cap is 55000


class Psarc:
    """A PSARC (v1.3/1.4, zlib): names (lower case, no leading slash) -> entry."""

    def __init__(self, path):
        self.path, self.f = path, open(path, "rb")
        magic, _, comp, toc_len, ent_len, n, self.blk, _ = struct.unpack(">4sI4sIIIII", self.f.read(32))
        if magic != b"PSAR" or comp != b"zlib":
            raise SystemExit(f"{path}: not a zlib PSARC archive")
        toc = self.f.read(toc_len - 32)
        ents = [(struct.unpack(">I", toc[i * ent_len + 16:i * ent_len + 20])[0],
                 int.from_bytes(toc[i * ent_len + 20:i * ent_len + 25], "big"),
                 int.from_bytes(toc[i * ent_len + 25:i * ent_len + 30], "big")) for i in range(n)]
        bw = 2 if self.blk <= 0x10000 else 3 if self.blk <= 0x1000000 else 4
        bt = toc[n * ent_len:]
        self.sizes = [int.from_bytes(bt[k:k + bw], "big") for k in range(0, len(bt) - bw + 1, bw)]
        names = self.read(ents[0]).decode("utf-8", "replace").split("\n")
        self.names = {name.lower().replace("\\", "/").lstrip("/"): ent for ent, name in zip(ents[1:], names)}

    def read(self, ent):
        block, size, off = ent
        out = bytearray()
        for k in range(max(1, -(-size // self.blk))):
            bs = self.sizes[block + k] or self.blk
            self.f.seek(off); d = self.f.read(bs); off += bs
            want = min(self.blk, size - len(out))
            out += zlib.decompress(d) if bs != want and d[:2] in ZLIB else d
        return bytes(out[:size])

    def get(self, name):
        ent = self.names.get(name)
        return self.read(ent) if ent else None


def find_archives(p):
    if os.path.isfile(p):
        return [p]
    found = {}
    for sub in ("", "USRDIR", "PS3_GAME/USRDIR"):
        for a in ARCHIVES:
            q = os.path.join(p, sub, a)
            if a not in found and os.path.isfile(q):
                found[a] = q
    if not found:
        for root, _, files in os.walk(p):
            for f in files:
                if f.lower() in ARCHIVES and f.lower() not in found:
                    found[f.lower()] = os.path.join(root, f)
    if not found:
        raise SystemExit(f"no {', '.join(ARCHIVES)} under {p}")
    return [found[a] for a in ARCHIVES if a in found]


# ------------------------------------------------------------ the point files

def valid(data):
    if len(data) < 0x80:
        return False
    count, stride = struct.unpack(">II", data[4:12])
    offset = struct.unpack(">I", data[0x28:0x2C])[0]
    return stride == 16 and offset == 0x80 and len(data) == 0x80 + count * 16


def extract_fury(arc, out):
    names = sorted(n for n in arc.names if n.startswith(PREFIX) and n.endswith(SUFFIX))
    if not names:
        return 0
    os.makedirs(out, exist_ok=True)
    done = bad = 0
    for n in names:
        data, name = arc.get(n), os.path.basename(n)
        if not valid(data):
            print(f"  {name}: not a .points2 as expected, skipped"); bad += 1
            continue
        with open(os.path.join(out, name), "wb") as o:
            o.write(data)
        print(f"  {name:24s} {struct.unpack('>I', data[4:8])[0]:6d} points"); done += 1
    print(f"{done} files -> {out}" + (f" ({bad} skipped)" if bad else ""))
    return done


# ------------------------------------------------------------ the HD ships
# The .rcsmodel and .vex layouts (big-endian).

def rcs_chunks(d, np):
    """The described mesh chunks (layout byte 0x05) of an .rcsmodel, in file
    order: a list of (vertices [n,3], triangles [m,3]) lists. A chunk holds
    u16 +0x10 groups; a group (the first at chunk +0x20, the next 0x20 past
    the previous one's +0x3C pointer): bias[3] f32 +0x10, scale[3] f32 +0x20,
    sub-mesh count +0x30 and pointer +0x34, vertex declaration +0x38.
    Positions are bias + scale * i16, in the chunk's node space."""
    u32 = lambda o: struct.unpack(">I", d[o:o + 4])[0]
    u16 = lambda o: struct.unpack(">H", d[o:o + 2])[0]
    if u32(0) != 0x000A0000:
        raise ValueError("not an .rcsmodel")
    out = []
    for i in range(u32(0x1C)):
        c = u32(u32(0x20) + 4 * i)
        if d[c + 6] != 0x05:
            continue
        subs, g = [], c + 0x20
        for _ in range(max(1, u16(c + 0x10))):
            bias = np.array(struct.unpack(">3f", d[g + 0x10:g + 0x1C]))
            scale = np.array(struct.unpack(">3f", d[g + 0x20:g + 0x2C]))
            stride = d[u32(g + 0x38) + 1]
            for j in range(u32(g + 0x30)):
                s = u32(g + 0x34) + 0x80 * j
                nv, ni, ib, vb = u16(s + 8), u16(s + 10), u32(s + 0x10), u32(s + 0x18)
                raw = np.frombuffer(d, dtype=">i2", count=nv * stride // 2, offset=vb).reshape(nv, stride // 2)[:, :3]
                idx = np.frombuffer(d, dtype=">u2", count=ni - ni % 3, offset=ib).astype(np.int64).reshape(-1, 3)
                subs.append((bias + scale * raw.astype(np.float64), idx))
            g = u32(g + 0x3C) + 0x20
        out.append(subs)
    return out


def joint_rotation(keys, np):
    """Row-vector rotation p' = p @ R of a joint's three i16 keys: a unit
    quaternion's x, y, z over 32768, w positive."""
    x, y, z = v = np.asarray(keys, dtype=np.float64) / 32768.0
    w = np.sqrt(max(0.0, 1.0 - v @ v))
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)],
                     [2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)],
                     [2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)]])


def vex_mesh_matrices(d, np, half_turn=()):
    """World matrices (row vectors, p' = p @ M) of a .vex's mesh nodes (class
    0x125) in tree order, which is the .rcsmodel's chunk order.

    A node: u32 class, u16 header size, u16, u32 payload size, u16 children,
    u16, name; payload; children. Class 0x6E: a 4x4, translation in the last
    row. Class 0x3C0 (a joint: the root, airbrakes, flaps, fans): quantised
    tracks; its rest pose is bias[3] f32 at +0x10 and step[3] f32 at +0x20
    (half_turn: (name prefix, axis) pairs, HD_HALF_TURN)
    with the first keys at +0x50: a u16 tag (0x8CA0 for a single key), then
    3 i16 for the translation (bias + step * key); at +0x58 the same for the
    rotation (joint_rotation; identity when animated, as the fans are)."""
    out = []

    def walk(o, M):
        typ, hs, _, pay, nch, _ = struct.unpack(">IHHIHH", d[o:o + 16])
        b = d[o + hs:o + hs + pay]
        if typ == 0x6E and pay >= 64:
            M = np.array(struct.unpack(">16f", b[:64])).reshape(4, 4) @ M
        elif typ == 0x3C0 and pay >= 0x60:
            L = np.eye(4)
            bias, step = np.array(struct.unpack(">3f", b[0x10:0x1C])), np.array(struct.unpack(">3f", b[0x20:0x2C]))
            L[3, :3] = bias + step * np.array(struct.unpack(">3h", b[0x52:0x58]))
            if struct.unpack(">H", b[0x58:0x5A])[0] == 0x8CA0:
                L[:3, :3] = joint_rotation(struct.unpack(">3h", b[0x5A:0x60]), np)
                name = d[o + 16:o + hs].split(b"\0")[0].decode("latin1")
                for prefix, ax in half_turn:
                    if name.startswith(prefix):
                        F = -np.eye(3); F[ax, ax] = 1.0
                        L[:3, :3] = F @ L[:3, :3]
            M = L @ M
        elif typ == 0x125:
            out.append(M)
        o += hs + pay
        for _ in range(nch):
            o = walk(o, M)
        return o

    walk(0x10, np.eye(4))
    return out


def hd_triangles(model, vex, np, half_turn=()):
    chunks, mats = rcs_chunks(model, np), vex_mesh_matrices(vex, np, half_turn)
    if len(chunks) != len(mats):
        raise ValueError(f"{len(chunks)} mesh chunks against {len(mats)} mesh nodes")
    T = []
    for subs, M in zip(chunks, mats):
        for V, I in subs:
            if len(I):
                W = V @ M[:3, :3] + M[3, :3]
                T.append(W[I])
    return np.concatenate(T)


def extract_hd(arc, out, any_file):
    ships = [s for s in HD_SHIPS if f"data/ships/{s}/ship.rcsmodel" in arc.names and f"data/ships/{s}/ship.vex" in arc.names]
    if not ships:
        return 0
    try:
        import numpy as np
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import convert_model
    except ImportError as e:
        print(f"  WipEout HD's ships are in this archive, but converting them needs numpy and convert_model.py ({e}): skipped")
        return 0
    os.makedirs(out, exist_ok=True)
    done = 0
    for s in ships:
        model, vex = arc.get(f"data/ships/{s}/ship.rcsmodel"), arc.get(f"data/ships/{s}/ship.vex")
        md5 = (hashlib.md5(model).hexdigest(), hashlib.md5(vex).hexdigest())
        if md5 != HD_SHIPS[s] and not any_file:
            print(f"  {s}: not the known files ({md5[0][:8]}, {md5[1][:8]}), skipped; --any converts them anyway")
            continue
        try:
            T = hd_triangles(model, vex, np, [(n, ax) for (ship, n), ax in HD_HALF_TURN.items() if ship == s])
            P, N, step = convert_model.convert(T, "ship", HD_COUNT, log=lambda m: None)
        except (ValueError, IndexError, struct.error, SystemExit) as e:
            print(f"  {s}: {e}, skipped")
            continue
        convert_model.write_points2(os.path.join(out, s + ".points2"), P, N)
        size = P.max(0) - P.min(0)
        print(f"  {s + '.points2':24s} {len(P):6d} points from {len(T)} triangles, grid step {step:.4f},"
              f" {size[0]:.2f} x {size[1]:.2f} x {size[2]:.2f}"); done += 1
    print(f"{done} ships -> {out}")
    return done


def main(argv):
    args = [a for a in argv[1:] if a != "--any"]
    if len(args) != 1:
        raise SystemExit(__doc__)
    here = os.path.dirname(os.path.abspath(__file__))
    models = os.path.join(here, "models")
    os.makedirs(os.path.join(models, "User"), exist_ok=True)
    done = 0
    for path in find_archives(args[0]):
        print(f"reading {path}")
        arc = Psarc(path)
        n = extract_fury(arc, os.path.join(models, "Fury")) + extract_hd(arc, os.path.join(models, "HD"), "--any" in argv)
        if not n:
            print("  nothing for the background in this archive")
        done += n
    if not done:
        raise SystemExit("no ship files found: is this WipEout HD Fury's data00, data02 or data03.psarc?")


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
    if os.environ.get("FURY_EXTRACT_PAUSE"):
        try:
            input("press Enter to close")
        except EOFError:
            pass
    sys.exit(code)
