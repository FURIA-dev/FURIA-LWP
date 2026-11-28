"""The EBOOT's shader objects ('SHO\\x08', 139 in 02.51). Big-endian.

  +0x00  'SHO\\x08'
  +0x04  u32 kind: 0 vertex, 1 fragment
  +0x08  u16 2, u16 a        a: vertex inputs (FP: 0)
  +0x0C  u16 b, u16 c        b: parameters, c: samplers
  +0x10  u16 0x18, u16 t2    offsets of the input and parameter tables
  +0x14  u16 t3, u16 prog    offset of the sampler table, of the program
  inputs     a x { u32 hash, u32 attribute }
  parameters b x { u32 hash, u16 type (0x0201..0x0204: float1..4),
                   u16 count (rows), u16 VP register or 0xFFFF,
                   u16 0xFFFF or (FP) offset of its patch list }
  samplers   c x { u32 hash, u32 texture unit }
  Names hash as ~crc32(name) (all the background's are strings in the
  EBOOT: names_from()).
  +prog  VP: the container of vpblob.py (header, literal constants, ucode)
         FP: u32 ucode size, u32 ?, u32 control (SET_SHADER_CONTROL),
             u32 0, u32 ucode offset, u32 n inline constants the game
             patches, u32 offset[n] to lists u16 count, u16 instruction[count]
             (the 16-byte constant after each), ucode at prog + ucode offset
"""
import re, struct, zlib

import vpblob


def name_hash(name):
    return ~zlib.crc32(name.encode()) & 0xFFFFFFFF


def names_from(b):
    """{hash: name} for every printable string in the EBOOT."""
    return {~zlib.crc32(m.group()[:-1]) & 0xFFFFFFFF: m.group()[:-1].decode()
            for m in re.finditer(rb"[\x20-\x7e]{2,64}\x00", b)}


def tables(b, s, a, nb, nc, t1, t2, t3, names):
    nm = lambda h: names.get(h, f"{h:08x}")
    inputs = {nm(h): i for h, i in (struct.unpack_from(">II", b, s + t1 + 8 * k) for k in range(a))}
    params = []
    for k in range(nb):
        h, typ, cnt, reg, patch = struct.unpack_from(">IHHHH", b, s + t2 + 12 * k)
        e = dict(name=nm(h), type=typ, count=cnt)
        if reg != 0xFFFF: e["register"] = reg
        if patch != 0xFFFF: e["patch_list"] = patch
        params.append(e)
    samplers = {nm(h): u for h, u in (struct.unpack_from(">II", b, s + t3 + 8 * k) for k in range(nc))}
    return inputs, params, samplers


def fp_patches(b, p, n, ucode):
    """[[instruction index, ...] per patched constant]: n u32 offsets from the
    FP header at +0x18, each to a list u16 count, u16 instruction[count]."""
    out = []
    for k in range(n):
        o = p + struct.unpack_from(">I", b, p + 0x18 + 4 * k)[0]
        if not p + 0x18 <= o < ucode: return None
        cnt = struct.unpack_from(">H", b, o)[0]
        if o + 2 + 2 * cnt > ucode: return None
        out.append(list(struct.unpack_from(f">{cnt}H", b, o + 2)))
    return out


def parse(b, s, names={}):
    if b[s:s + 4] != b"SHO\x08": return None
    kind, (two, a), (nb, nc), (t1, t2), (t3, prog) = (
        struct.unpack_from(">I", b, s + 4)[0], *[struct.unpack_from(">HH", b, s + k) for k in (8, 12, 16, 20)])
    if kind not in (0, 1) or two != 2 or t1 != 0x18: return None
    p = s + prog
    o = dict(offset=s, kind="vp" if kind == 0 else "fp", tables=b[s + 0x18:p].hex())
    o["inputs_by_name"], o["params"], o["samplers"] = tables(b, s, a, nb, nc, t1, t2, t3, names)
    if kind == 0:
        c = vpblob.parse(b, p)
        if not c: return None
        o.update(program=p, ucode=c["ucode"], instrs=c["instrs"], size=p + c["size"] - s,
                 inputs=c["inputs"], outputs=c["outputs"], flags=c["flags"], consts={str(k): v for k, v in c["consts"].items()})
    else:
        usize, _, ctrl, _, uoff, npatch = struct.unpack_from(">6I", b, p)
        if usize % 16 or not 0x18 <= uoff < 0x400 or npatch > 64: return None
        u = p + uoff
        patches = fp_patches(b, p, npatch, u)
        if patches is None: return None
        o.update(program=p, ucode=u, ucode_size=usize, control=ctrl, size=u + usize - s, patches=patches)
    return o


def scan(b):
    names = names_from(b)
    return [o for m in re.finditer(b"SHO\x08", b) for o in [parse(b, m.start(), names)] if o]
