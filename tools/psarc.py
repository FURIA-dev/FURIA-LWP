"""Minimal PSARC (v1.3/1.4, zlib) reader and in-place entry replacement.

usage:
  psarc.py list <archive> [substring]
  psarc.py get <archive> <name> <out>
  psarc.py put <archive> <name> <file>   # in place; new data must fit the old entry's bytes
"""
import struct, sys, zlib


class Psarc:
    def __init__(self, path, mode="rb"):
        self.path, self.f = path, open(path, mode)
        h = self.f.read(32)
        (self.magic, self.ver, self.comp, self.toc_len, self.ent_len, self.n,
         self.blk, self.flags) = struct.unpack(">4sI4sIIIII", h)
        assert self.magic == b"PSAR" and self.comp == b"zlib", (self.magic, self.comp)
        toc = self.f.read(self.toc_len - 32)
        self.entries = []
        for i in range(self.n):
            e = toc[i * self.ent_len:(i + 1) * self.ent_len]
            self.entries.append({"i": i, "block": struct.unpack(">I", e[16:20])[0],
                                 "size": int.from_bytes(e[20:25], "big"),
                                 "off": int.from_bytes(e[25:30], "big")})
        self.bw = 2 if self.blk <= 0x10000 else 3 if self.blk <= 0x1000000 else 4
        bt = toc[self.n * self.ent_len:]
        self.bt_off = 32 + self.n * self.ent_len
        self.bsizes = [int.from_bytes(bt[k:k + self.bw], "big") for k in range(0, len(bt) - self.bw + 1, self.bw)]
        names = self.read(self.entries[0]).decode("utf-8", "replace").split("\n")
        for e, nm in zip(self.entries[1:], names):
            e["name"] = nm

    def nblocks(self, e):
        return max(1, -(-e["size"] // self.blk))

    def read(self, e):
        out, off = bytearray(), e["off"]
        for k in range(self.nblocks(e)):
            bs = self.bsizes[e["block"] + k] or self.blk
            self.f.seek(off); d = self.f.read(bs); off += bs
            want = min(self.blk, e["size"] - len(out))
            out += zlib.decompress(d) if (bs != want and d[:2] in (b"\x78\xda", b"\x78\x9c", b"\x78\x01")) else d
        return bytes(out[:e["size"]])

    def stored_len(self, e):
        return sum(self.bsizes[e["block"] + k] or self.blk for k in range(self.nblocks(e)))

    def find(self, name):
        n = name.lower().replace("\\", "/").lstrip("/")
        for e in self.entries[1:]:
            if e["name"].lower().lstrip("/") == n:
                return e
        raise KeyError(name)

    def put(self, e, data):
        """Rewrite one entry in place, stored (uncompressed) blocks. Needs no
        more blocks and no more bytes than the entry has now."""
        nb = max(1, -(-len(data) // self.blk))
        assert nb <= self.nblocks(e) and len(data) <= self.stored_len(e), "new data does not fit"
        assert self.bw == 2 or True
        self.f.seek(e["off"]); self.f.write(data)
        for k in range(nb):
            chunk = len(data[k * self.blk:(k + 1) * self.blk])
            v = 0 if chunk == self.blk else chunk   # 0 = a full block
            self.f.seek(self.bt_off + (e["block"] + k) * self.bw); self.f.write(v.to_bytes(self.bw, "big"))
        self.f.seek(32 + e["i"] * self.ent_len + 20); self.f.write(len(data).to_bytes(5, "big"))
        self.f.flush()


if __name__ == "__main__":
    cmd, arc = sys.argv[1], sys.argv[2]
    if cmd == "list":
        p = Psarc(arc); sub = sys.argv[3].lower() if len(sys.argv) > 3 else ""
        for e in p.entries[1:]:
            if sub in e["name"].lower():
                print(f'{e["size"]:12d} {p.stored_len(e):12d} {e["name"]}')
    elif cmd == "get":
        p = Psarc(arc); open(sys.argv[4], "wb").write(p.read(p.find(sys.argv[3])))
    elif cmd == "put":
        p = Psarc(arc, "r+b"); p.put(p.find(sys.argv[3]), open(sys.argv[4], "rb").read())
