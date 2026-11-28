"""Cut draws out of a frame.rec, or splice a donor's draws into another
(tools/recorder/fury_rec.h), with the matching frame.spv.

  rec_splice.py cut <in.rec> <in.spv> <first> <last> <out.rec> <out.spv>
      Drops draws first..last (rec_dump.py numbering) and renumbers the rest.
      Definitions inside the range must not be used outside it (RELEASEs of
      them are dropped).
  rec_splice.py splice <base.rec> <base.spv> <after> <donor.rec> <donor.spv> <first> <last>
                       <out.rec> <out.spv>
      Inserts the donor's draws first..last after base draw `after`:
      - objects and pipelines defined inside the donor range get fresh ids,
        above every id of the base;
      - the targets and depth the donor's draw first-1 binds are mapped onto
        the ones the base's draw `after` binds (same sizes, checked): the
        segment works on the base's composite;
      - pipelines the range uses but defines earlier in the donor are copied
        in (fresh ids) at its start; any other outside object is an error.
  rec_splice.py alts <base.rec> <base.spv> <after> <out.rec> <out.spv> <cfirst> <clast>
                     <chain.rec> <chain.spv> [<alt.rec> <alt.spv> <first> <last>]...
      The sub-effect layout (src/fury_scene.h): the chain, chain.rec's draws
      cfirst..clast, spliced after base draw `after` as `splice` does; then
      each alternative's draws first..last in turn after it. An alternative's
      donor has its own chain at the same cfirst..clast: what its draws there
      bind (targets, depth) is mapped onto what the output's chain draws bind
      (sizes checked), and its composite (its draw cfirst-1's) onto the base's,
      so its draws read and write the one chain and composite.
  rec_splice.py variants <base.rec> <base.spv> <draw> <out.rec> <out.spv> [<donor.rec> <donor.spv>]...
      Appends to the base, after everything, the donors' draw `draw` as
      variants of the base's (fury_rec.h REC_VARIANT_MARK): its pipeline (a
      fresh id) and constants, every other state record as the base's draw has
      it, checked byte for byte with the donor's targets, depth and textures
      mapped onto the base's (texture contents checked equal), and the
      pipeline's render state equal to the base draw's; its DRAW cut to one
      point (4 vertices, 6 indices). The live player draws the base's draw
      with any of them (Player::select_instanced); nothing else reads them.
      `cut`, `splice` and `alts` keep variants where they are (last).

A draw's records run from its REC_MARK to the next; the ones before the first
MARK are the preamble. Every draw of a recording carries its whole state
(SAMPLE_GRID .. DEPTH_BIAS), so a run of draws can move as is.

frame.spv is written as rec_spirv writes it for the output record: one entry
per REC_PIPELINE in record order (SPIR-V taken from the input .spv by the
pipeline's original id), then the antialiasing programs (REC_MS_PROGRAM ids)
of the base .spv. Rerunning rec_spirv on the output gives the same bytes.
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_dump import OPS  # noqa: E402

OP = {name: i for i, name in enumerate(OPS) if name}
MS_PROGRAM = 0xFFFF0000
VARIANT = 0xFFFE0000   # fury_rec.h REC_VARIANT_MARK: a variant's MARK is VARIANT | k << 8 | draw
# Word indices of object / pipeline ids, per op (BIND_TARGETS and the texture
# bindings are handled apart).
DEFS = {'TEXTURE_CREATE': 0, 'TARGET_CREATE': 0, 'DEPTH_CREATE': 0, 'PIPELINE': 0, 'SURFACE_VIEW': 0,
        'SRGB_VIEW': 0, 'COLOR_SNAPSHOT': 0}
IDS = {'TEXTURE_CREATE': [0], 'TEXTURE_UPLOAD': [0], 'TARGET_CREATE': [0], 'TARGET_WRITE': [0],
       'SURFACE_VIEW': [0, 1], 'DEPTH_CREATE': [0], 'PIPELINE': [0], 'BIND_PIPELINE': [0],
       'CLEAR_COLOR': [0], 'CLEAR_DS': [0], 'CLEAR_COLOR_RECT': [0], 'CLEAR_DS_RECT': [0], 'PRESENT': [0],
       'COLOR_SNAPSHOT': [0, 1], 'COPY_TARGET': [0, 2], 'RELEASE': [0], 'SRGB_VIEW': [0, 1]}
NO_IDS = {'INIT', 'VS_CONST', 'PS_CONST', 'VIEWPORT', 'SCISSOR', 'STENCIL_REF', 'DEPTH_BOUNDS', 'BLEND_CONST',
          'DEPTH_BIAS', 'DRAW', 'MARK', 'SAMPLE_GRID'}
UNIT_BYTES = 24   # rec_unit, format v5


def read_rec(path):
    b = open(path, 'rb').read()
    assert b[:4] == b'FREC', path
    ver = struct.unpack_from('<I', b, 4)[0]
    assert ver == 5, f'{path}: format v{ver}, this tool knows v5'
    recs, o = [], 8
    while o < len(b):
        op, n = struct.unpack_from('<II', b, o)
        recs.append((OPS[op], bytearray(b[o + 8:o + 8 + n])))
        o += 8 + n
    return b[:8], recs


def write_rec(path, head, recs):
    with open(path, 'wb') as f:
        f.write(head)
        for name, p in recs:
            f.write(struct.pack('<II', OP[name], len(p)))
            f.write(p)


def groups(recs):
    """[preamble records], {draw: [records from its MARK]}, draws in order."""
    pre, by, order, cur = [], {}, [], None
    for r in recs:
        if r[0] == 'MARK':
            cur = struct.unpack_from('<I', r[1])[0]
            assert cur not in by, f'draw {cur} marked twice'
            by[cur] = []; order.append(cur)
        (pre if cur is None else by[cur]).append(r)
    return pre, by, order


def ids_of(name, p):
    """(word offsets in bytes of the ids this record carries, the defined id or None)."""
    if name in IDS:
        offs = [4 * i for i in IDS[name]]
    elif name == 'BIND_TARGETS':
        count, depth = struct.unpack_from('<II', p)
        offs = ([4] if depth else []) + [8 + 4 * i for i in range(min(count, 4))]
    elif name in ('BIND_TEXTURES', 'BIND_VTEXTURES'):
        mask = struct.unpack_from('<I', p)[0]
        offs = [4 + u * UNIT_BYTES for u in range(16) if mask >> u & 1]
    elif name in NO_IDS:
        offs = []
    else:
        raise SystemExit(f'rec_splice: op {name} not known')
    d = struct.unpack_from('<I', p, 4 * DEFS[name])[0] if name in DEFS else None
    return offs, d


def remap(p, offs, m):
    for o in offs:
        v = struct.unpack_from('<I', p, o)[0]
        if v in m: struct.pack_into('<I', p, o, m[v])


def check(recs, what):
    """Every id used is defined before (RELEASE aside); returns the max id."""
    defined, bad, top = set(), [], 0
    draw = 0
    for name, p in recs:
        if name == 'MARK': draw = struct.unpack_from('<I', p)[0]; continue
        offs, d = ids_of(name, p)
        for o in offs:
            v = struct.unpack_from('<I', p, o)[0]
            if v == d: continue
            if v not in defined and name != 'RELEASE': bad.append(f'draw {draw} {name} uses {v:#x}')
        if d is not None: defined.add(d); top = max(top, d)
    if bad:
        raise SystemExit(f'rec_splice: {what}: {len(bad)} uses before definition, first: ' + '; '.join(bad[:5]))
    return top, defined


def read_spv(path):
    b = open(path, 'rb').read()
    assert b[:4] == b'FSPV', path
    n = struct.unpack_from('<I', b, 4)[0]
    ent, o = [], 8
    for _ in range(n):
        pid, nv, np_ = struct.unpack_from('<III', b, o)
        ent.append((pid, b[o + 12:o + 12 + 4 * (nv + np_)], nv, np_))
        o += 12 + 4 * (nv + np_)
    assert o == len(b), path
    return ent


def write_spv(path, recs, sources, ms_from):
    """sources: out pipeline id -> (spv entries by id, id there)."""
    out = []
    for name, p in recs:
        if name == 'PIPELINE':
            pid = struct.unpack_from('<I', p)[0]
            table, src = sources[pid]
            _, body, nv, np_ = table[src]
            out.append(struct.pack('<III', pid, nv, np_) + body)
    out += [struct.pack('<III', e[0], e[2], e[3]) + e[1] for e in ms_from if e[0] >= MS_PROGRAM]
    with open(path, 'wb') as f:
        f.write(b'FSPV' + struct.pack('<I', len(out)) + b''.join(out))
    return len(out)


def renumber(rs, k):
    name, p = rs[0]
    assert name == 'MARK'
    struct.pack_into('<I', p, 0, k)


def cut(a):
    rec, spv, first, last, out_rec, out_spv = a[0], a[1], int(a[2]), int(a[3]), a[4], a[5]
    head, recs = read_rec(rec)
    pre, by, order = groups(recs)
    gone = set(range(first, last + 1))
    assert gone <= set(order), 'range outside the record'
    removed = set()
    for k in gone:
        for name, p in by[k]:
            d = ids_of(name, p)[1]
            if d is not None: removed.add(d)
    out = list(pre)
    dropped = 0
    n = last - first + 1
    for k in order:
        if k in gone: continue
        rs = [(nm, bytearray(p)) for nm, p in by[k]]
        renumber(rs, k - n if last < k < VARIANT else k)
        for nm, p in rs:
            if nm == 'RELEASE' and struct.unpack_from('<I', p)[0] in removed: dropped += 1; continue
            out.append((nm, p))
    check(out, out_rec)
    write_rec(out_rec, head, out)
    ent = read_spv(spv)
    table = {e[0]: e for e in ent}
    pids = [struct.unpack_from('<I', p)[0] for nm, p in out if nm == 'PIPELINE']
    k = write_spv(out_spv, out, {pid: (table, pid) for pid in pids}, ent)
    print(f'cut draws {first}..{last} ({n}): {len(order) - n} draws, {len(removed)} definitions and '
          f'{dropped} releases dropped; {k} programs -> {out_rec}, {out_spv}')


def bound(rs):
    for name, p in rs:
        if name == 'BIND_TARGETS':
            count, depth = struct.unpack_from('<II', p)
            return list(struct.unpack_from(f'<{count}I', p, 8)), depth
    raise SystemExit('rec_splice: a draw without BIND_TARGETS')


def sizes(recs):
    s = {}
    for name, p in recs:
        if name == 'TARGET_CREATE': s[struct.unpack_from('<I', p)[0]] = ('target',) + struct.unpack_from('<3I', p, 4)
        elif name == 'DEPTH_CREATE': s[struct.unpack_from('<I', p)[0]] = ('depth',) + struct.unpack_from('<2I', p, 4)
    return s


def bind_map(drecs, dby, dk, orecs, oby, ok, what):
    """Donor draw dk's bound targets and depth -> output draw ok's (same sizes, checked)."""
    (dt, dd), (bt, bd) = bound(dby[dk]), bound(oby[ok])
    if len(dt) != len(bt) or bool(dd) != bool(bd):
        raise SystemExit(f'rec_splice: {what}: donor draw {dk} binds {dt} + {dd:#x}, draw {ok} {bt} + {bd:#x}')
    m = dict(zip(dt, bt))
    if dd: m[dd] = bd
    ds, bs = sizes(drecs), sizes(orecs)
    for d, b in m.items():
        if ds.get(d) != bs.get(b):
            raise SystemExit(f'rec_splice: {what}: donor {d:#x} {ds.get(d)} is not {b:#x} {bs.get(b)}')
    return m


def flat(pre, by, order):
    out = list(pre)
    for k in order: out += by[k]
    return out


def insert(work, after, drecs, first, last, m, top):
    """Inserts donor draws first..last after draw `after` of work = (pre, by, order).
    m maps the donor's ids defined outside the range onto the output's (the
    composite, the chain); objects defined inside get fresh ids above `top`, in
    order of definition, then pipelines used but defined earlier in the donor
    are copied in (fresh ids) at the range's start; any other outside object is
    an error. Returns the new work, the new top, the donor pipeline id of each
    new output pipeline, and the ids taken from outside."""
    pre, by, order = work
    _, dby, dorder = groups(drecs)
    seg = [k for k in dorder if first <= k <= last]
    assert seg == list(range(first, last + 1)) and after in by
    m = dict(m)
    outside = set(m)
    nxt = top + 1
    seg_defs = set()
    for k in seg:
        for name, p in dby[k]:
            d = ids_of(name, p)[1]
            if d is not None and d not in seg_defs:
                if d in outside: raise SystemExit(f'rec_splice: donor draw {k} redefines mapped id {d:#x}')
                seg_defs.add(d); m[d] = nxt; nxt += 1
    ddefs, dpipes = {}, {}
    for name, p in drecs:
        d = ids_of(name, p)[1]
        if d is not None:
            ddefs.setdefault(d, name)
            if name == 'PIPELINE': dpipes[d] = p
    copied = []
    for k in seg:
        for name, p in dby[k]:
            offs, d = ids_of(name, p)
            for o in offs:
                v = struct.unpack_from('<I', p, o)[0]
                if v in m or v == d or name == 'RELEASE': continue
                if ddefs.get(v) == 'PIPELINE':
                    m[v] = nxt; nxt += 1
                    q = bytearray(dpipes[v]); struct.pack_into('<I', q, 0, m[v]); copied.append(('PIPELINE', q))
                else:
                    raise SystemExit(f'rec_splice: donor draw {k} {name} uses {v:#x} ({ddefs.get(v)}), '
                                     f'defined outside the range and not mapped')
    n = len(seg)
    nby, norder = {}, []
    for k in order:
        if k <= after:
            nby[k] = by[k]; norder.append(k)
    for i, k in enumerate(seg):
        rs = [(nm, bytearray(p)) for nm, p in dby[k]]
        renumber(rs, after + 1 + i)
        for nm, p in rs[1:]:
            remap(p, ids_of(nm, p)[0], m)
        nby[after + 1 + i] = rs[:1] + (copied if i == 0 else []) + rs[1:]
        norder.append(after + 1 + i)
    for k in order:
        if k <= after: continue
        if k >= VARIANT:   # variants stay last, marked as they are
            nby[k] = by[k]; norder.append(k); continue
        rs = [(nm, bytearray(p)) for nm, p in by[k]]
        renumber(rs, k + n)
        nby[k + n] = rs; norder.append(k + n)
    pipes = {v: k for k, v in m.items() if k in dpipes and k not in outside}
    return (pre, nby, norder), nxt - 1, pipes, {k: v for k, v in m.items() if k in outside}, len(seg_defs), len(copied)


def write_out(out_rec, out_spv, head, work, bspv, donors):
    """donors: [(donor spv path, {out pipeline id: donor id})]."""
    out = flat(*work)
    check(out, out_rec)
    write_rec(out_rec, head, out)
    bent = read_spv(bspv)
    btab = {e[0]: e for e in bent}
    sources = {}
    for name, p in out:
        if name == 'PIPELINE':
            pid = struct.unpack_from('<I', p)[0]
            sources[pid] = (btab, pid)
    for spv, pipes in donors:
        dtab = {e[0]: e for e in read_spv(spv)}
        for pid, src in pipes.items(): sources[pid] = (dtab, src)
    return len(work[2]), write_spv(out_spv, out, sources, bent)


def splice(a):
    base_rec, base_spv, after = a[0], a[1], int(a[2])
    donor_rec, donor_spv, first, last = a[3], a[4], int(a[5]), int(a[6])
    out_rec, out_spv = a[7], a[8]
    head, brecs = read_rec(base_rec)
    _, drecs = read_rec(donor_rec)
    bwork = groups(brecs)
    top, _ = check(brecs, base_rec)
    assert first - 1 in groups(drecs)[1]
    # The composite: what the donor's draw first-1 binds -> what the base's draw `after` binds.
    m = bind_map(drecs, groups(drecs)[1], first - 1, brecs, bwork[1], after, 'composite')
    work, _, pipes, outside, ndefs, ncopied = insert(bwork, after, drecs, first, last, m, top)
    n, np_ = write_out(out_rec, out_spv, head, work, base_spv, [(donor_spv, pipes)])
    print(f'spliced donor draws {first}..{last} ({last - first + 1}) after base draw {after}: {n} draws; '
          f'composite {", ".join(f"{d:#x}->{b:#x}" for d, b in outside.items())}; '
          f'{ndefs} definitions renumbered from {top + 1:#x}, {ncopied} pipelines copied; '
          f'{np_} programs -> {out_rec}, {out_spv}')


def alts(a):
    """The chain once, then alternatives: see the module docstring."""
    base_rec, base_spv, after, out_rec, out_spv = a[0], a[1], int(a[2]), a[3], a[4]
    cfirst, clast = int(a[5]), int(a[6])
    chain_rec, chain_spv = a[7], a[8]
    rest = a[9:]
    if len(rest) % 4: raise SystemExit(__doc__)
    head, brecs = read_rec(base_rec)
    work = groups(brecs)
    top, _ = check(brecs, base_rec)
    _, crecs = read_rec(chain_rec)
    cby = groups(crecs)[1]
    m = bind_map(crecs, cby, cfirst - 1, brecs, work[1], after, 'composite')
    work, top, pipes, outside, ndefs, ncopied = insert(work, after, crecs, cfirst, clast, m, top)
    donors = [(chain_spv, pipes)]
    nc = clast - cfirst + 1
    print(f'chain: {chain_rec} draws {cfirst}..{clast} -> {after + 1}..{after + nc}; composite '
          f'{", ".join(f"{d:#x}->{b:#x}" for d, b in outside.items())}; {ndefs} definitions, {ncopied} pipelines copied')
    at = after + nc
    for i in range(0, len(rest), 4):
        drec, dspv, first, last = rest[i], rest[i + 1], int(rest[i + 2]), int(rest[i + 3])
        _, drecs = read_rec(drec)
        dby = groups(drecs)[1]
        orecs = flat(*work)
        # The composite as for the chain, and the donor's own chain draws onto the output's.
        m = bind_map(drecs, dby, cfirst - 1, orecs, work[1], after, 'composite')
        for k in range(nc):
            m.update(bind_map(drecs, dby, cfirst + k, orecs, work[1], after + 1 + k, 'chain'))
        work, top, pipes, outside, ndefs, ncopied = insert(work, at, drecs, first, last, m, top)
        donors.append((dspv, pipes))
        print(f'alternative: {drec} draws {first}..{last} -> {at + 1}..{at + last - first + 1}; '
              f'{ndefs} definitions, {ncopied} pipelines copied')
        at += last - first + 1
    n, np_ = write_out(out_rec, out_spv, head, work, base_spv, donors)
    print(f'{n} draws; {np_} programs -> {out_rec}, {out_spv}')


STATE = ('SAMPLE_GRID', 'BIND_TARGETS', 'BIND_TEXTURES', 'BIND_VTEXTURES', 'VIEWPORT', 'SCISSOR', 'STENCIL_REF',
         'DEPTH_BOUNDS', 'BLEND_CONST', 'DEPTH_BIAS')


def tex_defs(recs, tid):
    """The TEXTURE_CREATE and TEXTURE_UPLOAD payloads of texture tid, its id word dropped."""
    return [bytes(p[4:]) for name, p in recs
            if name in ('TEXTURE_CREATE', 'TEXTURE_UPLOAD') and struct.unpack_from('<I', p)[0] == tid]


def units(p):
    mask = struct.unpack_from('<I', p)[0]
    return {u: struct.unpack_from('<I', p, 4 + u * UNIT_BYTES)[0] for u in range(16) if mask >> u & 1}


def variants(a):
    base_rec, base_spv, draw, out_rec, out_spv = a[0], a[1], int(a[2]), a[3], a[4]
    rest = a[5:]
    if not rest or len(rest) % 2: raise SystemExit(__doc__)
    assert 1 <= draw <= 0xFF
    head, brecs = read_rec(base_rec)
    work = groups(brecs)
    pre, by, order = work
    top, _ = check(brecs, base_rec)
    bgroup = by[draw]
    bstate = {name: bytes(p) for name, p in bgroup if name in STATE}
    bpipe_id = next(struct.unpack_from('<I', p)[0] for name, p in bgroup if name == 'BIND_PIPELINE')
    bpipe = next(p for name, p in brecs if name == 'PIPELINE' and struct.unpack_from('<I', p)[0] == bpipe_id)
    btex = units(bstate['BIND_TEXTURES']) if 'BIND_TEXTURES' in bstate else {}
    k = 1 + sum(1 for m in order if m >= VARIANT and m & 0xFF == draw)
    donors = []
    for i in range(0, len(rest), 2):
        drec, dspv = rest[i], rest[i + 1]
        _, drecs = read_rec(drec)
        _, dby, _ = groups(drecs)
        dgroup = dby[draw]
        # Targets and depth, then textures (contents equal), onto the base's.
        m = bind_map(drecs, dby, draw, brecs, by, draw, 'variant targets')
        dtex = next((units(p) for name, p in dgroup if name == 'BIND_TEXTURES'), {})
        if sorted(dtex) != sorted(btex): raise SystemExit(f'rec_splice: {drec}: draw {draw} binds units {sorted(dtex)}, the base {sorted(btex)}')
        for u, t in dtex.items():
            dd, bd = tex_defs(drecs, t), tex_defs(brecs, btex[u])
            if not dd or dd != bd:
                raise SystemExit(f'rec_splice: {drec}: draw {draw} unit {u}: texture {t:#x} is not the base\'s {btex[u]:#x} '
                                 f'({len(dd)} / {len(bd)} records)')
            m[t] = btex[u]
        dpipe_id = next(struct.unpack_from('<I', p)[0] for name, p in dgroup if name == 'BIND_PIPELINE')
        dpipe = next(p for name, p in drecs if name == 'PIPELINE' and struct.unpack_from('<I', p)[0] == dpipe_id)
        o = 4 + 34 * 4
        if dpipe[4:o] != bpipe[4:o] or dpipe[o + 28:o + 36] != bpipe[o + 28:o + 36]:
            raise SystemExit(f'rec_splice: {drec}: draw {draw}\'s render state or targets are not the base\'s')
        top += 1
        m[dpipe_id] = top
        newp = bytearray(dpipe); struct.pack_into('<I', newp, 0, top)
        mark = VARIANT | k << 8 | draw
        out = [('MARK', bytearray(struct.pack('<I', mark))), ('PIPELINE', newp)]
        for name, p in dgroup[1:]:
            p = bytearray(p)
            if name in ('PIPELINE', 'TEXTURE_CREATE', 'TEXTURE_UPLOAD'):
                continue   # the pipeline is copied above; the textures are the base's (checked)
            if name in STATE or name in ('BIND_PIPELINE', 'VS_CONST', 'PS_CONST'):
                remap(p, ids_of(name, p)[0], m)
                if name in STATE and bytes(p) != bstate.get(name):
                    raise SystemExit(f'rec_splice: {drec}: draw {draw} {name} differs from the base\'s')
                out.append((name, p))
            elif name == 'DRAW':
                topo, nv, stride, ni = struct.unpack_from('<4I', p)
                if nv < 4 or ni < 6: raise SystemExit(f'rec_splice: {drec}: draw {draw} has no whole quad')
                verts = p[16:16 + 4 * stride]
                idx = p[16 + nv * stride:16 + nv * stride + 24]
                out.append(('DRAW', bytearray(struct.pack('<4I', topo, 4, stride, 6)) + verts + idx))
            else:
                raise SystemExit(f'rec_splice: {drec}: draw {draw} has a {name}, not taken into a variant')
        missing = set(bstate) - {name for name, _ in out}
        if missing: raise SystemExit(f'rec_splice: {drec}: draw {draw} lacks {sorted(missing)}')
        by[mark] = out; order.append(mark)
        donors.append((dspv, {top: dpipe_id}))
        print(f'variant {k} of draw {draw}: {drec} draw {draw}, pipeline {dpipe_id:#x} -> {top:#x}; mark {mark:#x}')
        k += 1
    n, np_ = write_out(out_rec, out_spv, head, (pre, by, order), base_spv, donors)
    print(f'{n} groups; {np_} programs -> {out_rec}, {out_spv}')


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'cut' and len(sys.argv) == 8: cut(sys.argv[2:])
    elif len(sys.argv) > 1 and sys.argv[1] == 'splice' and len(sys.argv) == 11: splice(sys.argv[2:])
    elif len(sys.argv) > 1 and sys.argv[1] == 'alts' and len(sys.argv) >= 11: alts(sys.argv[2:])
    elif len(sys.argv) > 1 and sys.argv[1] == 'variants' and len(sys.argv) >= 9: variants(sys.argv[2:])
    else: sys.exit(__doc__)
