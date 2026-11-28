"""Read and check WipEout HD Fury .points2 files (docs/points2_format.md).

usage:
  points2.py check <file|dir>...    # validate every header and record
  points2.py info <file>            # header and field statistics
"""
import os, struct, sys
import numpy as np

HEADER = 0x80
STRIDE = 16
REC = np.dtype([("pos", ">f2", 3),      # attr0, half3 model-space position
                ("rand", "u1", 4),      # attr2 (+6), 4 uniform random bytes; the VP reads .x
                ("normal", "u1", 3),    # attr1 (+10), unit normal as (n + 1) / 2 * 255
                ("pad", "u1", 3)])      # attr1.w (+13) and 2 bytes, always 0
assert REC.itemsize == STRIDE


def load(path):
    b = open(path, "rb").read()
    zero0, count, stride, zero1 = struct.unpack_from(">4I", b, 0)
    bmin = struct.unpack_from(">3f", b, 0x10)   # float bounds before half rounding
    bmax = struct.unpack_from(">3f", b, 0x1C)
    data_off = struct.unpack_from(">I", b, 0x28)[0]
    matrix = np.array(struct.unpack_from(">16f", b, 0x3C)).reshape(4, 4)
    rec = np.frombuffer(b, REC, count, data_off)
    hdr = dict(zero0=zero0, count=count, stride=stride, zero1=zero1, bmin=bmin, bmax=bmax,
               data_off=data_off, matrix=matrix, size=len(b),
               rest=b[0x2C:0x3C] + b[0x7C:0x80])
    return hdr, rec


def check(path):
    h, r = load(path)
    pos = r["pos"].astype(np.float32)
    n = r["normal"] / 255.0 * 2 - 1
    errs = []
    if h["zero0"] or h["zero1"] or any(h["rest"]): errs.append("nonzero reserved header words")
    if h["stride"] != STRIDE or h["data_off"] != HEADER: errs.append("stride/offset")
    if h["size"] != HEADER + h["count"] * STRIDE: errs.append("file size != 0x80 + count*16")
    if not np.array_equal(h["matrix"], np.eye(4)): errs.append("matrix not identity")
    if not (np.allclose(pos.min(0), h["bmin"], atol=4e-3) and np.allclose(pos.max(0), h["bmax"], atol=4e-3)):
        errs.append("bounds do not match the records")
    if r["pad"].any(): errs.append("padding bytes nonzero")
    ln = np.linalg.norm(n, axis=1)
    degenerate = int((ln < 0.9).sum())     # a few (127,127,127): zero-area source triangles
    if ln.max() > 1.03 or degenerate > h["count"] // 1000: errs.append(f"normal length {ln.min():.3f}..{ln.max():.3f}")
    # sorted by z ascending except the last record (an ordinary sample)
    if (np.diff(pos[:-1, 2]) < 0).any(): errs.append("records not sorted by z")
    print(f'{os.path.basename(path):24s} n={h["count"]:5d} degenerate normals={degenerate:2d} '
          f'{"OK" if not errs else "; ".join(errs)}')
    return not errs


if __name__ == "__main__":
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "check":
        files = [os.path.join(a, f) for a in args if os.path.isdir(a) for f in sorted(os.listdir(a)) if f.endswith(".points2")]
        files += [a for a in args if not os.path.isdir(a)]
        sys.exit(0 if all([check(f) for f in files]) else 1)
    elif cmd == "info":
        h, r = load(args[0])
        for k in ("count", "stride", "data_off", "bmin", "bmax", "size"): print(f"{k:9s}", h[k])
        print("matrix\n", h["matrix"])
        for k in range(4):
            v = r["rand"][:, k]; print(f"rand[{k}] min {v.min()} max {v.max()} mean {v.mean():.1f}")
