"""The node tree of a WipEout HD .vex: names, types, local matrices, mesh chunk hashes.

  vexnodes.py <file.vex>

A node (big-endian on PS3): u32 class, u16 header size, u16,
u32 payload size, u16 children, u16, name when the header is >= 0x20; payload; then its children. Type 0x6E is a transform (payload: a 4x4, row-major, translation in the last
row); a mesh node's word at +0x30 is its .rcsmodel chunk's hash.
world_matrices(path) -> {chunk hash: 4x4 world matrix (row vectors: p' = p @ M)}
"""
import struct, sys
import numpy as np


def nodes(path):
    d = open(path, "rb").read()
    out = []

    def walk(o, depth, parent):
        typ, hs, x, pay, nch, _ = struct.unpack(">IHHIHH", d[o:o + 16])
        name = d[o + 16:o + 32].split(b"\0")[0].decode("latin1")
        body = d[o + 32:o + 32 + pay]
        me = len(out)
        out.append(dict(off=o, hs=hs, type=typ, x=x, name=name, body=body, depth=depth, parent=parent))
        o += hs + pay
        for _ in range(nch):
            o = walk(o, depth + 1, me)
        return o

    walk(0x10, 0, -1)
    return out


def world_matrices(path):
    ns = nodes(path)
    res = {}
    for n in ns:
        M = np.eye(4)
        k = n
        while True:
            if k["type"] == 0x6E and len(k["body"]) >= 64:
                M = M @ np.array(struct.unpack(">16f", k["body"][:64])).reshape(4, 4)
            if k["parent"] < 0:
                break
            k = ns[k["parent"]]
        h = 0x30 - n["hs"]
        if n["type"] != 0x6E and len(n["body"]) >= h + 4:
            res.setdefault(struct.unpack(">I", n["body"][h:h + 4])[0], []).append((n["name"], M))
    return res


if __name__ == "__main__":
    for n in nodes(sys.argv[1]):
        extra = ""
        if n["type"] == 0x6E and len(n["body"]) >= 64:
            m = struct.unpack(">16f", n["body"][:64])
            ident = np.allclose(np.array(m).reshape(4, 4)[:3, :3], np.eye(3), atol=1e-4)
            extra = f" t=({m[12]:.3f}, {m[13]:.3f}, {m[14]:.3f})" + ("" if ident else " rot/scale " + " ".join(f"{v:.3f}" for v in m[:11]))
        elif len(n["body"]) >= 0x34 - n["hs"]:
            h = 0x30 - n["hs"]
            extra = f" +0x30 {struct.unpack('>I', n['body'][h:h + 4])[0]:08X} len {len(n['body'])}"
        print(f"{'  ' * n['depth']}{n['name']} [type 0x{n['type']:X} x 0x{n['x']:X}]{extra}")
