"""Read the triangles of a WipEout HD .rcsmodel (described chunks,
layout byte 0x05).

  rcsmesh.py <file.rcsmodel>      # chunks, strides, counts, boxes

load(path) -> list of chunks: dict(hash, space, bias, scale, subs=[(V[n,3] float64, I[m,3] int)])
Positions are bias + scale * i16, in the chunk's node space (no .vex transform applied).
"""
import struct, sys
import numpy as np


def load(path):
    d = open(path, "rb").read()
    u32 = lambda o: struct.unpack(">I", d[o:o + 4])[0]
    u16 = lambda o: struct.unpack(">H", d[o:o + 2])[0]
    if u32(0) != 0x000A0000:
        raise SystemExit(f"{path}: not an .rcsmodel")
    out = []
    n, tab = u32(0x1C), u32(0x20)
    starts = set()
    for i in range(n):
        c = u32(tab + 4 * i)
        starts.add(c)
        if d[c + 6] == 0x05:
            for j in range(u32(c + 0x50)):
                s = c + 0x60 + 0x80 * j
                starts.update((u32(s + 0x10), u32(s + 0x18)))
    for i in range(n):
        c = u32(tab + 4 * i)
        if d[c + 6] != 0x05:
            continue
        bias = np.array(struct.unpack(">3f", d[c + 0x30:c + 0x3C]))
        scale = np.array(struct.unpack(">3f", d[c + 0x40:c + 0x4C]))
        decl = u32(c + 0x58)
        stride = d[decl + 1]
        subs = []
        for j in range(u32(c + 0x50)):
            s = c + 0x60 + 0x80 * j
            nv, ni, ib, vb = u16(s + 8), u16(s + 10), u32(s + 0x10), u32(s + 0x18)
            raw = np.frombuffer(d, dtype=">i2", count=nv * stride // 2, offset=vb).reshape(nv, stride // 2)[:, :3]
            V = bias + scale * raw.astype(np.float64)
            I = np.frombuffer(d, dtype=">u2", count=ni, offset=ib).astype(np.int64).reshape(-1, 3)
            subs.append((V, I))
        out.append(dict(hash=u32(c), space=d[c + 7], bias=bias, scale=scale, stride=stride, subs=subs))
    return out


if __name__ == "__main__":
    for p in sys.argv[1:]:
        for k, ch in enumerate(load(p)):
            V = np.concatenate([v[np.unique(i)] for v, i in ch["subs"]])  # nv can overrun: indexed only
            t = sum(len(i) for _, i in ch["subs"])
            print(f"chunk {k} hash {ch['hash']:08X} space {ch['space']} stride {ch['stride']} subs {len(ch['subs'])}"
                  f" verts {len(V)} tris {t} box {np.round(V.min(0), 3)} .. {np.round(V.max(0), 3)}")
