#!/usr/bin/env python3
"""The band (draw 6) over time, and the widget's update dt, against RPCS3 (tools/band_record.py).

    band_check_rpcs3.py <run dir> [--fury-logic build/fury_logic.exe] [--show N] [--record <frame.rec>]

Per taken band block, its frame is keyed by the game timer's update counter (timer +0x10): the
block was written after the window read of the poll before its first sighting and before the
window read of that sighting, so the counter at its render lies between the counter read before
the earlier poll's window (lo) and the one read after the sighting's (hi). lo == hi: keyed, the
frame's T is T(counter) and the block must equal fury_band(T) (fury_logic --band-units), bit for
bit: the 8 positions' y and texture v (top, middle, middle, top, bottom, middle, middle, bottom).
lo != hi: a straddle, judged only against the candidates' bands and counted apart (one candidate
equal: "straddle, one fits"; none: a failure). T(counter): the T read together with that counter;
a counter seen with two T values (a read between the game's two stores) takes the one seen in
reads whose before and after states agree, and is reported.
Also printed: the block's constant words (x, u, colours) as one set, against --record's draw 6
if given (positions x, texture u; the record's layout: 48-byte vertices, x y z w u v . . r g b a).

The widget's update dt (docs: 0x11C30 -> 0x2B2898 -> slot 3 0xA39EC -> 0xA35B0, +0xAC += dt):
per counter N the widget's +0xAC as its update for N left it, known when the last value read
with counter N equals the first read with N + 1 (its update for N + 1 had not run); for two
consecutive known counters, fadds(+0xAC(N - 1), dt(N)) must equal +0xAC(N), dt(N) the main
loop's frame dt frsp(T(N) - T(N - 1)) floored at 0, capped at 1/30 (FuryGameClock::advance_to).
The timer's fixed-dt byte (+0) and the main loop's byte 0x75D6A0 are reported.
"""
import os
import struct
import subprocess
import sys
from collections import Counter, defaultdict

import numpy as np

S = 0x64
NW = 92
ROW = (0, 1, 1, 0, 2, 1, 1, 2)


def f32b(x):
    return struct.unpack(">I", struct.pack(">f", x))[0]


def load(path):
    d = open(path, "rb").read()
    assert d[:8] == b"BNDR0001", path
    polls, blocks = [], []
    o = 8
    while o < len(d):
        k = d[o]
        if k == 0:
            t, = struct.unpack_from("<Q", d, o + 1)
            polls.append((t, d[o + 9:o + 9 + S], d[o + 9 + S:o + 9 + 2 * S]))
            o += 9 + 2 * S
        elif k == 1:
            t, addr, first, conf = struct.unpack_from("<QIII", d, o + 1)
            words = struct.unpack_from(f">{NW}I", d, o + 21)
            blocks.append(dict(t=t, addr=addr, first=first, conf=conf, w=words))
            o += 21 + 4 * NW
        else:
            raise SystemExit(f"bad record kind {k} at {o}")
    return polls, blocks


def st(b):
    return dict(flag=b[0], fixdt=struct.unpack_from(">I", b, 4)[0], n=struct.unpack_from(">I", b, 0x10)[0],
                T=struct.unpack_from(">d", b, 0x18)[0], Tbits=b[0x18:0x20], ml_flag=b[0x38],
                clk=b[0x40:0x44], word=struct.unpack_from(">I", b, 0x4C)[0])


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    run = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    exe = opt.get("--fury-logic", "build/fury_logic.exe")
    show = int(opt.get("--show", "5"))
    polls, blocks = load(os.path.join(run, "band.bin"))
    print(f"{len(polls)} polls, {len(blocks)} band blocks")
    S_ = [(st(b), st(af)) for _, b, af in polls]

    # T per counter
    seen = defaultdict(Counter)
    agree = defaultdict(Counter)
    flags = Counter()
    for sb, sa in S_:
        for s in (sb, sa):
            if s["n"]:
                seen[s["n"]][s["Tbits"]] += 1
                flags[(s["flag"], s["fixdt"], s["ml_flag"])] += 1
        if sb["n"] and sb["n"] == sa["n"] and sb["Tbits"] == sa["Tbits"]:
            agree[sb["n"]][sb["Tbits"]] += 1
    Tof, multi = {}, []
    for n, c in seen.items():
        if len(c) == 1:
            Tof[n] = next(iter(c))
        else:
            multi.append(n)
            if len(agree[n]) == 1:
                Tof[n] = next(iter(agree[n]))
    print(f"timer: counters {min(seen)}..{max(seen)}, {len(seen)} seen; with two T values {len(multi)} "
          f"(resolved {sum(1 for n in multi if n in Tof)}); fixed-dt byte, fixed dt, main-loop byte: "
          + ", ".join(f"{k}: {v}" for k, v in flags.items()))
    gaps = [n for n in range(min(seen), max(seen)) if n not in seen]
    print(f"timer: counters never read: {len(gaps)}")

    # keys of the blocks
    keyed, strad = [], []
    for b in blocks:
        lo = S_[b["first"] - 1][0]["n"] if b["first"] > 0 else 0
        hi = S_[b["first"]][1]["n"]
        b["lo"], b["hi"] = lo, hi
        (keyed if lo == hi and lo in Tof else strad).append(b)
    # fury_band / frame dt per counter
    ns = sorted(n for n in Tof if n - 1 in Tof)
    allns = sorted(Tof)
    tmp = os.path.join(run, "band_units.in")
    outp = os.path.join(run, "band_units.out")
    with open(tmp, "wb") as f:
        f.write(b"FURYBDI1" + struct.pack("<I", len(allns)))
        for n in allns:
            T = struct.unpack(">d", Tof[n])[0]
            Tp = struct.unpack(">d", Tof[n - 1])[0] if n - 1 in Tof else T
            f.write(struct.pack("<dd", T, Tp))
    r = subprocess.run([os.path.abspath(exe), "--band-units", tmp, outp], capture_output=True, text=True)
    sys.stderr.write(r.stderr)
    if r.returncode:
        sys.exit("fury_logic --band-units failed")
    d = open(outp, "rb").read()
    assert d[:8] == b"FURYBDO1"
    vals = np.frombuffer(d[12:], dtype="<u4").reshape(-1, 7)
    band = {n: tuple(int(x) for x in vals[i, :6]) for i, n in enumerate(allns)}
    fdt = {n: int(vals[i, 6]) for i, n in enumerate(allns)}

    def ys(w):
        # vertex k: words 2 + 11k: [hdr u v][hdr r g b a][hdr x y]
        y = [w[2 + 11 * k + 10] for k in range(8)]
        v = [w[2 + 11 * k + 2] for k in range(8)]
        return y, v

    def fits(w, n):
        y, v = ys(w)
        b = band[n]
        return all(y[k] == b[ROW[k]] and v[k] == b[3 + ROW[k]] for k in range(8))

    ok = bad = 0
    bad_list = []
    for b in keyed:
        if fits(b["w"], b["lo"]): ok += 1
        else:
            bad += 1
            bad_list.append(b)
    s_one = s_none = s_many = s_unread = 0
    which = Counter()   # (hi - lo, the fitting counter - lo)
    for b in strad:
        rng = range(b["lo"], b["hi"] + 1)
        c = [n for n in rng if n in band and fits(b["w"], n)]
        if len(c) == 1:
            s_one += 1
            which[(b["hi"] - b["lo"], c[0] - b["lo"])] += 1
        elif c: s_many += 1
        elif any(n not in band for n in rng): s_unread += 1   # a candidate's T was never read
        else: s_none += 1; bad_list.append(b)
    frames = {b["lo"] for b in keyed}
    Ts = [struct.unpack(">d", Tof[n])[0] for n in frames]
    if not frames:
        sys.exit("band: no keyed block")
    print(f"band: keyed {len(keyed)} blocks ({len(frames)} frames, counters {min(frames)}..{max(frames)}, "
          f"T {min(Ts):.3f}..{max(Ts):.3f} s = {max(Ts) - min(Ts):.1f} s): {ok} equal fury_band(T), {bad} differ")
    print(f"band: straddles {len(strad)} (lo != hi): one candidate fits {s_one}, several fit {s_many}, none fits but a candidate's T was not read {s_unread} (not judged), none fits {s_none}")
    print("band: straddles with one fit, by (hi - lo, fitting counter - lo): " +
          ", ".join(f"{k}: {v}" for k, v in sorted(which.items())))
    for b in bad_list[:show]:
        y, v = ys(b["w"])
        print(f"  differs: counter {b['lo']}..{b['hi']} y {[f'{x:08x}' for x in y]} v {[f'{x:08x}' for x in v]}"
              f" want {[f'{x:08x}' for x in band.get(b['lo'], ())]}")
    const = Counter()
    for b in blocks:
        w = b["w"]
        const[tuple(w[2 + 11 * k + j] for k in range(8) for j in (1, 4, 5, 6, 7, 9))] += 1
    print(f"band: constant words (u, colour, x per vertex): {len(const)} distinct set(s)")
    for c, n in const.most_common(3):
        print(f"  {n} blocks: " + " ".join(f"{x:08x}" for x in c))

    # the widget's dt
    last, first = {}, {}
    for sb, sa in S_:
        for s in (sb, sa):
            n = s["n"]
            if not n or s["clk"] == b"\0\0\0\0":
                continue
            first.setdefault(n, s["clk"])
            last[n] = s["clk"]
    known = {n: last[n] for n in last if n + 1 in first and first[n + 1] == last[n]}
    good = wrong = 0
    wrong_list = []
    dts = Counter()
    for n in sorted(known):
        if n - 1 not in known or n not in fdt:
            continue
        c0 = np.frombuffer(known[n - 1], dtype=">f4")[0]
        c1 = np.frombuffer(known[n], dtype=">f4")[0]
        dt = np.frombuffer(struct.pack("<I", fdt[n]), dtype="<f4")[0]
        s = np.float32(c0) + np.float32(dt)
        dts[fdt[n]] += 1
        if f32b(float(s)) == f32b(float(c1)): good += 1
        else:
            wrong += 1
            wrong_list.append((n, float(c0), float(c1), float(dt)))
    print(f"widget dt: {len(known)} counters with a settled +0xAC; {good + wrong} consecutive pairs judged: "
          f"{good} equal fadds(+0xAC(N-1), frame dt(N)), {wrong} differ")
    for w in wrong_list[:show]:
        print(f"  differs: counter {w[0]} clk {w[1]!r} -> {w[2]!r}, frame dt {w[3]!r}")
    print("widget dt: frame dt values judged (bits: count): " +
          ", ".join(f"{k:08x}: {v}" for k, v in dts.most_common(6)))
    fail = bad or s_none or wrong
    print("PASS" if not fail else "FAIL")
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
