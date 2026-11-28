#!/usr/bin/env python3
"""The glow and the wave of the native model against the game's own, as RPCS3 drew them.

    post_check_rpcs3.py <run dir> [--fury-logic build/fury_logic.exe] [--show N]

With <run dir>/frames.bin (eq_record.py; every run), m first: check_frames_m. Then, with
<run dir>/post.bin, the glow and the wave:

<run dir>/post.bin is tools/post_record.py's: per frame draw 3's blend colour and draw 4's 16
vertices as the render put them in the command buffer, with the state read beside them (g+0x1770,
the widget, the cloud's box, the clip's view and projection). This writes the native model's
inputs per record (FURYPSI1: peaks, the previous render's m, this render's m, view, projection,
box), runs `fury_logic --post-units`, and compares, bit for bit:
- m: which snapshot of the widget's peaks the render read. The poll races the game's update,
  so of the snapshots around the record (its state after and before the window read, the
  previous record's), the first whose native fury_glow_mean equals the m the render stored
  (g+0x1770) is taken; a record with none is not judged for the wave;
- the glow: fury_glow_color(the recorded m, the previous frame's recorded m) against the
  recorded colour, on records whose previous frame is the record before (the clip's frame
  counter, +0x8, one up). It needs no peaks: the m a render stores stays until the next;
- the wave: fury_wave_pivot (from the recorded view, projection, box and the snapshot's peaks)
  against the pivot drawn (vertex 1's position), fury_wave_vertices against all 16 vertices.
"""
import os
import struct
import subprocess
import sys

import numpy as np
from collections import Counter

REC = 1420
W_LO = 0xA0


def f32(b, o):
    return struct.unpack_from(">f", b, o)[0]


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def records(path):
    d = open(path, "rb").read()
    assert d[:8] == b"PSTR0001", path
    out = []
    for o in range(8, len(d) - REC + 1, REC):
        r = d[o:o + REC]
        t, addr, colour, dist, polls = struct.unpack_from("<QIIiI", r, 0)
        before = r[24:24 + 388]
        after = r[412:412 + 624]
        blk = r[1036:1036 + 384]
        wa = after[4:388]
        rec = {
            "t": t, "addr": addr, "colour": colour, "dist": dist,
            "m_before": before[0:4], "m": after[0:4],
            "peaks_before": before[4 + 0x1D4 - W_LO:4 + 0x1D4 - W_LO + 64],
            "peaks": wa[0x1D4 - W_LO:0x1D4 - W_LO + 64],
            "clock": wa[0xAC - W_LO:0xB0 - W_LO], "clock_before": before[4 + 0xAC - W_LO:4 + 0xB0 - W_LO],
            "obj": u32(after, 388), "box": after[392:416],
            "clip": after[416:416 + 0xD0], "block": blk,
        }
        rec["frame"] = u32(rec["clip"], 8)
        out.append(rec)
    return out


def drawn(blk):
    """The block's 16 vertices as the record holds them: x, y, 0, 1, u, v, 0, 1 (floats' bits)."""
    v = []
    for k in range(16):
        u, vv = u32(blk, 24 * k + 4), u32(blk, 24 * k + 8)
        x, y = u32(blk, 24 * k + 16), u32(blk, 24 * k + 20)
        v.append((x, y, 0, 0x3F800000, u, vv, 0, 0x3F800000))
    return v


def check_frames_m(run, exe):
    """m over eq_record.py's frames.bin (any run, 1040-byte records): the native fury_glow_mean of
    each frame's recorded peaks against that frame's g+0x1770. The record is the last sample
    before the widget's clock changed, so it can fall between an update and its render: then
    g+0x1770 holds the mean of the previous frame's peaks. Counted: this frame's, the previous
    frame's, neither."""
    path = os.path.join(run, "frames.bin")
    if not os.path.exists(path):
        return
    d = open(path, "rb").read()
    assert d[:8] == b"EQFR0001"
    fr = [d[o:o + 1040] for o in range(8, len(d) - 1039, 1040)]
    # widget +0xA0.. at 24; peaks +0x1D4; g+0x1760.. at 24 + 776 + 32
    peaks = [struct.unpack_from(">16f", r, 24 + 0x1D4 - W_LO) for r in fr]
    m_rec = [struct.unpack_from(">I", r, 24 + 776 + 32 + 0x10)[0] for r in fr]
    pin, pout = os.path.join(run, "post_m_in.bin"), os.path.join(run, "post_m_out.bin")
    with open(pin, "wb") as f:
        f.write(b"FURYPSI1" + struct.pack("<I", len(fr)))
        for pk in peaks:
            f.write(struct.pack("<16f", *pk) + bytes(4 * (2 + 16 + 16 + 6)))
    p = subprocess.run([exe, "--post-units", pin, pout], capture_output=True, text=True)
    if p.returncode:
        print(p.stderr.strip())
        sys.exit(1)
    o = open(pout, "rb").read()
    m = [struct.unpack_from("<I", o, 12 + k * 4 * 133)[0] for k in range(len(fr))]
    same = prev = neither = 0
    bad = []
    for k in range(1, len(fr)):
        if m_rec[k] == m[k]:
            same += 1
        elif m_rec[k] == m[k - 1]:
            prev += 1
        else:
            neither += 1
            bad.append(k)
    print(f"m on frames.bin: fury_glow_mean == g+0x1770 of this frame's peaks {same}, of the previous frame's {prev}, "
          f"neither {neither} (frames {bad[:10]}) of {len(fr) - 1}")


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    run = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    exe = opt.get("--fury-logic", os.path.join(os.path.dirname(__file__), "..", "build", "fury_logic.exe"))
    show = int(opt.get("--show", "5"))
    check_frames_m(run, exe)
    if not os.path.exists(os.path.join(run, "post.bin")):
        print(f"{run}: no post.bin (tools/post_record.py): the glow and the wave not checked")
        return 0
    R = records(os.path.join(run, "post.bin"))
    n = len(R)
    print(f"== {run}: {n} records (frames whose draw 4 the recorder caught)")
    pin = os.path.join(run, "post_in.bin")
    pout = os.path.join(run, "post_out.bin")
    # The peaks the render read: of the snapshots around it (this record's state after and before
    # the window read, the previous record's), the first whose mean (p10..p12) is the m the render
    # stored; none: not judged for the wave.
    THIRD = np.float32(struct.unpack(">f", bytes.fromhex("3eaaaa3b"))[0])

    def mean(pk):
        p = np.frombuffer(pk, dtype=">f4").astype(np.float32)
        return np.float32(np.float32(p[10] + p[11]) + p[12]) * THIRD

    # Every snapshot with the render's m is a row (the first: the one judged); records with
    # none get one row of their own state (m then not matched).
    rows, first = [], []
    for i, r in enumerate(R):
        m_rec = np.frombuffer(r["m"], dtype=">f4")[0]
        cands = [("after", r["peaks"]), ("before", r["peaks_before"])]
        if i:
            cands += [("previous after", R[i - 1]["peaks"]), ("previous before", R[i - 1]["peaks_before"])]
        ok = [c for c in cands if mean(c[1]).view(np.uint32) == np.float32(m_rec).view(np.uint32)]
        first.append(len(rows))
        for c in ok or [(None, r["peaks"])]:
            rows.append((i, c[0], c[1], r["box"]))
        # a path's first frame (the cloud object changed since the record before): the previous
        # cloud's box too
        if i and R[i - 1]["obj"] != r["obj"]:
            for c in ok or [(None, r["peaks"])]:
                rows.append((i, (c[0] or "own") + ", the previous cloud's box", c[1], R[i - 1]["box"]))
    pick = [rows[first[i]][1] for i in range(n)]
    with open(pin, "wb") as f:
        f.write(b"FURYPSI1" + struct.pack("<I", len(rows)))
        for i, _, pk, bx in rows:
            r = R[i]
            peaks = struct.unpack(">16f", pk)
            m_prev = struct.unpack(">f", R[i - 1]["m"])[0] if i else 0.0
            clip = r["clip"]
            view = struct.unpack_from(">16f", clip, 0x50)
            proj = struct.unpack_from(">16f", clip, 0x90)
            box = struct.unpack(">6f", bx)
            m_rec = struct.unpack(">f", r["m"])[0]
            f.write(struct.pack("<16f", *peaks) + struct.pack("<2f", m_prev, m_rec) + struct.pack("<16f", *view)
                    + struct.pack("<16f", *proj) + struct.pack("<6f", *box))
    p = subprocess.run([exe, "--post-units", pin, pout], capture_output=True, text=True)
    print(p.stderr.strip())
    if p.returncode:
        sys.exit(1)
    d = open(pout, "rb").read()
    assert d[:8] == b"FURYPSO1"
    OR = []
    for k in range(len(rows)):
        o = 12 + k * (4 * 133)
        m, colour, ok = struct.unpack_from("<fII", d, o)
        piv = struct.unpack_from("<2I", d, o + 12)
        verts = struct.unpack_from("<128I", d, o + 20)
        OR.append((bits(m), colour, ok, piv, verts))
    O = [OR[first[i]] for i in range(n)]
    alt = {}   # record -> its rows
    for k, (i, _, _, _) in enumerate(rows):
        alt.setdefault(i, []).append(k)

    # m against g+0x1770: the native mean of the chosen snapshot (equal by the choice when one
    # was found); the distribution of the choices
    m_eq = [pick[i] is not None and O[i][0] == bits(struct.unpack(">f", r["m"])[0]) for i, r in enumerate(R)]
    print(f"m: fury_glow_mean of a snapshot of the peaks == g+0x1770 in {sum(m_eq)} of {n}; "
          f"the snapshot: {dict(Counter(pick))}")

    # the glow
    judged = eq = 0
    bad = []
    skipped = Counter()
    for i in range(n):
        r = R[i]
        if i == 0:
            continue
        if r["frame"] != R[i - 1]["frame"] + 1 or r["clip"][:8] != R[i - 1]["clip"][:8]:
            skipped["previous frame not recorded (clip frame not one up)"] += 1
            continue
        if r["colour"] == 0xFFFFFFFF:
            skipped["no blend colour found before the block"] += 1
            continue
        judged += 1
        if O[i][1] == r["colour"]:
            eq += 1
        else:
            bad.append(i)
    colours = Counter(r["colour"] for r in R)
    print(f"glow: fury_glow_color == the recorded colour in {eq} of {judged} judged records "
          f"(skipped: {dict(skipped)})")
    print(f"  recorded colours: " + ", ".join(f"{c:08x} x{k}" for c, k in sorted(colours.items())))
    rose = sum(1 for i in range(1, n) if R[i]["frame"] == R[i - 1]["frame"] + 1 and
               struct.unpack(">f", R[i]["m"])[0] > struct.unpack(">f", R[i - 1]["m"])[0])
    print(f"  consecutive frames whose m rose: {rose}")
    print(f"  blend command distance before the block (words): {dict(Counter(r['dist'] for r in R).most_common(3))}")
    for i in bad[:show]:
        r = R[i]
        print(f"  record {i}: recorded {r['colour']:08x}, model {O[i][1]:08x}, m {r['m'].hex()} prev {R[i - 1]['m'].hex()}")

    # the wave
    pj = peq = veq = 0
    pbad, other, none = [], [], []
    for i in range(n):
        if not m_eq[i]:
            continue
        pj += 1
        v = drawn(R[i]["block"])
        flat = tuple(w for vx in v for w in vx)
        ok, piv, verts = O[i][2], O[i][3], O[i][4]
        if ok and piv == (v[1][0], v[1][1]):
            peq += 1
        else:
            pbad.append(i)
            # another snapshot with the same m (peaks 10-12 equal, 13-14 not), or on a path's
            # first frame the previous cloud's box?
            hit = [rows[k][1] for k in alt[i][1:] if OR[k][2] and OR[k][3] == (v[1][0], v[1][1])]
            (other if hit else none).append((i, hit[:1]))
        if ok and tuple(verts) == flat:
            veq += 1
    print(f"wave: fury_wave_pivot == the drawn pivot in {peq} of {pj}; fury_wave_vertices == all 16 vertices in {veq} of {pj}")
    if pbad:
        print(f"  not equal {len(pbad)}: equal with another snapshot of the same m or box {len(other)} "
              f"({dict(Counter(h[0] for _, h in other))}), with none {len(none)}")
    for i, _ in none[:show]:
        v = drawn(R[i]["block"])
        print(f"  record {i} ({pick[i]}): drawn {v[1][0]:08x} {v[1][1]:08x}, model {O[i][3][0]:08x} {O[i][3][1]:08x} "
              f"(given {O[i][2]}; {len(alt[i])} snapshots with its m)")
    rc = 0 if (judged and eq == judged and pj and veq + len(other) == pj and not none) else 1
    print("PASS" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
