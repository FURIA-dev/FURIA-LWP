# An RPCS3 capture (.rrc.gz) as a flat little-endian stream for
# tools/recorder (fury_record.c), which cannot parse the capture format:
#   'RRCS' u32 version 1, u32 n_blocks, u32 n_cmds
#   n_blocks x { u32 location (0 local, 1 main), u32 offset, u32 bytes, bytes }
#   n_cmds   x { u32 header (0 = next word of the previous method), u32 value,
#                u32 n, u32 block[n] }   blocks RPCS3 applies before the command
#   python tools/rrc_stream.py <capture.rrc.gz> <out.bin>
#
# Tail re-emits are dropped. RPCS3's capture sometimes follows a packet with a
# second one that repeats its last n words (n smaller than its count) at the
# same methods: e.g. 0x0B80 x32 then 0x0BC4 x15, the same 15 values again.
# The game sends no such packet: every packet in these captures that starts
# inside an upload window (VP program 0x0B80, VP constants 0x1F00, NV308A
# colour 0xA400) is one, and none carries a memory block. Replayed, it is not
# harmless: the VP load pointer advances on every fourth word, so a repeat
# inside a program upload inserts stale instructions and shifts the rest
# (draw 1's particle program; its words then differ from the EBOOT's), and an
# NV308A repeat writes pixels past the transfer. Memory blocks of a dropped
# command (none so far) move to the next command kept.
import struct, sys
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc


def tail_reemits(cmds):
    """Indices of the commands of every tail re-emit, and a list of
    (first command, method, words) per re-emit."""
    pk = []   # [first cmd, method, non-increment, values]
    for i, (c, v, ms) in enumerate(cmds):
        if c: pk.append([i, c & 0xFFFC, bool(c & 0x40000000), [v]])
        elif pk: pk[-1][3].append(v)
    drop, found = set(), []
    for k in range(1, len(pk)):
        i, m, ni, v = pk[k]
        _, pm, pni, pv = pk[k - 1]
        if ni or pni or len(v) >= len(pv): continue
        if m != pm + 4 * (len(pv) - len(v)) or pv[-len(v):] != v: continue
        drop.update(range(i, i + len(v)))
        found.append((i, m, len(v)))
    return drop, found


if __name__ == '__main__':
    cmds, mm, md = parse_rrc.parse(sys.argv[1])
    drop, found = tail_reemits(cmds)
    ids = sorted(i for i, (off, loc, ds) in mm.items() if md.get(ds) is not None)
    index = {i: k for k, i in enumerate(ids)}
    with open(sys.argv[2], 'wb') as f:
        f.write(b'RRCS' + struct.pack('<III', 1, len(ids), len(cmds) - len(drop)))
        for i in ids:
            off, loc, ds = mm[i]; d = md[ds]
            f.write(struct.pack('<III', loc, off, len(d))); f.write(d)
        carry = []
        for k, (cmd, val, ms) in enumerate(cmds):
            b = carry + [index[i] for i in sorted(ms) if i in index]
            if k in drop:
                carry = b; continue
            carry = []
            f.write(struct.pack(f'<III{len(b)}I', cmd, val, len(b), *b))
        if carry: sys.exit(f'{sys.argv[1]}: memory blocks on a dropped last command')
    for i, m, n in found: print(f'  dropped cmd {i}: {m:#06x} x{n}, a repeat of the previous packet\'s tail')
    print(f'{len(ids)} blocks, {len(cmds) - len(drop)} commands ({len(drop)} dropped in {len(found)} re-emits) -> {sys.argv[2]}')
