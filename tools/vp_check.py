"""Truth check of the vertex programs in a stream (rrc_stream.py output):
the program each draw runs, traced with the port's semantics (rsx_dispatch.c:
the lane from the method offset, the load pointer + 1 after lane 3; from
TRANSFORM_PROGRAM_START up to the first instruction with the END bit), looked
up word for word among the EBOOT's VP containers
(GAME_DERIVED_do_not_share/extracted/shaders/index.json).

    python tools/vp_check.py <stream>... [--draw N] [--vp <eboot offset>]

Per stream: the draws, the EBOOT programs they run (offset: draws) and the
draws whose program is no EBOOT container's. With --draw N (default 1): draw
N's program against the container it matches, or against --vp <offset> (e.g.
00745E00), word for word, with its input and output masks against the
container's; the first 20 differing words are printed. Exit 1 if draw N's
program differs from the container (or matches none), else 0.

A stream made from a raw capture without rrc_stream.py's tail-re-emit drop
fails here (renderer.md "Verification").
"""
import json
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHADERS = os.path.join(ROOT, 'GAME_DERIVED_do_not_share', 'extracted', 'shaders')


def eboot_programs():
    out = {}
    for o in json.load(open(os.path.join(SHADERS, 'index.json'), encoding='utf-8'))['objects']:
        if o['kind'] != 'vp':
            continue
        f = open(os.path.join(SHADERS, o['file']), 'rb').read()
        u = f[int(o['ucode'], 16) - int(o['offset'], 16):][:o['instrs'] * 16]
        out[o['offset']] = (tuple(struct.unpack('>%dI' % (len(u) // 4), u)), o)
    return out


def trace(path):
    """Yields (draw, program words, input mask, output mask) for every draw."""
    b = open(path, 'rb').read()
    magic, ver, nb, nc = struct.unpack_from('<4sIII', b, 0)
    assert magic == b'RRCS', path
    o = 16
    for _ in range(nb):
        loc, off, n = struct.unpack_from('<III', b, o)
        o += 12 + n
    vp = [0] * (544 * 4)
    load = start = method = ib = ob = 0
    inc = True
    draws = 0
    for _ in range(nc):
        h, v, n = struct.unpack_from('<III', b, o)
        o += 12 + 4 * n
        if h:
            method = h & 0xFFFC
            inc = not (h & 0x40000000)
        elif inc:
            method += 4
        if method >= 0xE000 or (method >> 13) & 7:   # subchannel 0 only
            continue
        m = method & 0x1FFC
        if m == 0x1E9C:
            load = v
        elif 0x0B80 <= m < 0x0C00:
            lane = ((m - 0x0B80) >> 2) & 3
            vp[load * 4 + lane] = v
            if lane == 3:
                load += 1
        elif m == 0x1EA0:
            start = v
        elif m == 0x1FF0:
            ib = v
        elif m == 0x1FF4:
            ob = v
        elif m == 0x1808 and v:
            draws += 1
            k = start
            while k < 543 and not (vp[k * 4 + 3] & 1):
                k += 1
            yield draws, tuple(vp[start * 4:(k + 1) * 4]), ib, ob


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    want, voff = 1, None
    if '--draw' in a:
        i = a.index('--draw'); want = int(a[i + 1]); del a[i:i + 2]
    if '--vp' in a:
        i = a.index('--vp'); voff = a[i + 1].upper(); del a[i:i + 2]
    progs = eboot_programs()
    by_words = {}
    for off, (w, _) in progs.items():
        by_words.setdefault(w, off)
    rc = 0
    for path in a:
        seen, bad, target = {}, [], None
        for d, words, ib, ob in trace(path):
            name = by_words.get(words)
            seen.setdefault(name, []).append(d)
            if name is None:
                bad.append(d)
            if d == want:
                target = (words, ib, ob, name)
        n = sum(len(v) for v in seen.values())
        print(f'{path}: {n} draws')
        for name, ds in sorted(seen.items(), key=lambda kv: kv[1][0]):
            if name:
                print(f'  vp_{name}: draws {ds[:12]}{" ..." if len(ds) > 12 else ""} ({len(ds)})')
        print(f'  no EBOOT program: draws {bad[:12]}{" ..." if len(bad) > 12 else ""} ({len(bad)})')
        if target is None:
            print(f'  draw {want}: not in the stream'); rc = 1; continue
        words, ib, ob, name = target
        ref_off = voff or name
        if ref_off is None:
            print(f'  draw {want}: {len(words)} words, no EBOOT container (give --vp <offset> to diff)'); rc = 1; continue
        ref, obj = progs[ref_off]
        diff = [k for k in range(max(len(ref), len(words)))
                if (words[k] if k < len(words) else None) != (ref[k] if k < len(ref) else None)]
        print(f'  draw {want} against vp_{ref_off}: {len(words) // 4} instructions (EBOOT {len(ref) // 4}); '
              f'input mask {ib:#x} (EBOOT {obj["inputs"]:#x}), output mask {ob:#x} (EBOOT {obj["outputs"]:#x}); '
              f'{len(diff)} of {len(ref)} words differ')
        for k in diff[:20]:
            g = words[k] if k < len(words) else None
            r = ref[k] if k < len(ref) else None
            print(f'    instr {k // 4} lane {k % 4}: stream {g if g is None else f"{g:#010x}"}, EBOOT {r if r is None else f"{r:#010x}"}')
        if diff or ib != obj['inputs'] or ob != obj['outputs']:
            rc = 1
    sys.exit(rc)


if __name__ == '__main__':
    main()
