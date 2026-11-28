"""The EBOOT's vertex-program containers (all big-endian):

  +0x00  u16 instruction count, u16 0
  +0x04  u32 input attribute mask
  +0x08  u32 output mask
  +0x0C  u32 0x0020FFFF
  +0x10  u16 total size, u16 header size (= ucode offset)
  +0x14  u16 ? (0, or 2 in 3 programs), u16 literal constant count n
  +0x18  u32 constant slot[n], padded to 16
         f32[4] value[n]           (uploaded to c[slot] with the program)
  +hdr   ucode, count x 16 bytes, the last with the end bit (word 3 bit 0)

e.g. the particle VP: 0x7497C0, 50 instructions at 0x749800, c[458] =
(1, 2, 0, -1), c[457] = (-0.4, 0.5, 1, 0).
"""
import struct


def parse(b, h):
    """The container at offset h, or None if there is none."""
    if h < 0 or h + 0x20 > len(b): return None
    n, zero, inputs, outputs, w3, total, hsz, flags, nconst = struct.unpack_from(">HHIIIHHHH", b, h)
    if zero or not n or nconst > 64 or hsz != ((0x18 + 4 * nconst + 15) & ~15) + 16 * nconst: return None
    if total != hsz + 16 * n or h + total > len(b): return None
    ucode = h + hsz
    ends = [struct.unpack_from(">I", b, ucode + 16 * i + 12)[0] & 1 for i in range(n)]
    if ends[-1] != 1 or any(ends[:-1]): return None
    slots = list(struct.unpack_from(f">{nconst}I", b, h + 0x18))
    coff = (0x18 + 4 * nconst + 15) & ~15
    consts = {s: struct.unpack_from(">4f", b, h + coff + 16 * i) for i, s in enumerate(slots)}
    return dict(offset=h, size=total, ucode=ucode, instrs=n, inputs=inputs, outputs=outputs, flags=flags,
                consts=consts)


def scan(b, lo=0, hi=None):
    """Every container in b[lo:hi] (16-byte aligned)."""
    hi = len(b) if hi is None else hi
    return [c for h in range((lo + 15) & ~15, hi, 16) for c in [parse(b, h)] if c]


def containing(b, ucode_offset):
    """The container whose ucode starts at ucode_offset."""
    for h in range(ucode_offset - 0x20, max(ucode_offset - 0x1000, -1), -16):
        c = parse(b, h)
        if c and c["ucode"] == ucode_offset: return c
    return None
