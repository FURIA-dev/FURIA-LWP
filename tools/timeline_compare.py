#!/usr/bin/env python3
"""Rates over time of the Fury backdrop: the port (port_timeline.py) against the wallpaper
(FURY_TRACE of furia-lwp.exe, or fury_frames --timeline).

    timeline_compare.py [--port <timeline.bin>]... [--live <FURY_TRACE file>]...
                        [--frames <fury_frames --timeline file>]... [--env <fury.envsettings>]
                        [--skip <s>] [--dump <dir>]

Per source: frames, wall time and fps (dt percentiles, hitches), path changes per minute,
durations per kind (as played, in frames and wall seconds), share of time per kind, cloud
changes per minute, clip frames per wall second, script starts per minute and the share of
frames with a script, the OnEnable brightness (frames away from 0.7), the music pulse
(p5/p50/p95, mean |d| a frame, rises above 0.9 per s), the glow (share of frames at 38,
of frames above 5, rises from 5 per s), m, exposure fc3 (p5/p50/p95, mean |d| per s).
--skip drops the first <s> seconds of every source (start transients). --dump writes one
per-frame text file per source (t kind path frame cloud pulse m glow fc3 brightness fx).

The port's glow byte is not in memory: it is computed from m and the previous frame's m with
the game's rule (fury_logic.h fury_glow_color), in float32; frames the recorder missed (a clock
step over more than one frame) make that previous m wrong for one frame.
"""
import os
import struct
import sys

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

G = 0xA80090
REC = 0x2A0
f32 = np.float32


def be_f(b, o):
    return struct.unpack(">f", b[o:o + 4])[0]


def be_u(b, o):
    return struct.unpack(">I", b[o:o + 4])[0]


def w(o):          # widget offset -> record offset
    return 24 + o - 0xA0


def path_of(ptr):
    if G + 0x520 <= ptr < G + 0x520 + 8 * 0xA0 and (ptr - G - 0x520) % 0xA0 == 0:
        return 0, (ptr - G - 0x520) // 0xA0
    if G + 0xA20 <= ptr < G + 0xA20 + 8 * 0xA0 and (ptr - G - 0xA20) % 0xA0 == 0:
        return 1, (ptr - G - 0xA20) // 0xA0
    if G + 0xF20 <= ptr < G + 0xF20 + 4 * 0x1F0 and (ptr - G - 0xF20) % 0x1F0 == 0:
        return 2, (ptr - G - 0xF20) // 0x1F0
    return -1, ptr


def glow_byte(m, mp):
    x = f32(m) * f32(24) if m > mp else f32(m)
    c = min(max(f32(f32(0.016) * x), f32(0.02)), f32(0.15))
    return int(f32(c) * f32(255))


def music_pulse(b10, b11, b12):
    s = (f32(b10) + f32(b11)) + f32(b12)
    return float(f32(s) * f32(1 / 3) - f32(0.6)) * 1.2 + 1


def load_port(path, pc_x):
    d = open(path, "rb").read()
    assert d[:8] == b"PTLN0001", path
    n = (len(d) - 8) // REC
    rows = []
    for i in range(n):
        r = d[8 + i * REC: 8 + (i + 1) * REC]
        t_first, t_last, ns, _ = struct.unpack("<QQII", r[:24])
        clock = be_f(r, w(0xAC))
        kind, idx = path_of(be_u(r, w(0xCC)))
        b = [be_f(r, w(0x194) + 4 * k) for k in range(16)]
        p = [be_f(r, w(0x1D4) + 4 * k) for k in range(16)]
        ca, cb = be_u(r, w(0x244)), be_u(r, w(0x248))
        wc = 472
        cl = 536
        ctype = be_u(r, cl)
        cframe = struct.unpack(">i", r[cl + 8:cl + 12])[0]
        cdur, cfps, cframes = be_f(r, cl + 0x10), be_f(r, cl + 0x14), be_f(r, cl + 0x18)
        col = be_f(r, 568)
        sp = be_u(r, 584)
        m = be_f(r, 600)
        g44c, gx = r[604], r[608]
        sword = be_u(r, 612)
        ex = [be_f(r, 616 + 4 * k) for k in range(8)]
        pulse = music_pulse(b[10], b[11], b[12])
        rows.append(dict(t=t_last / 1e9, clock=clock, kind=kind, path=idx, frame=cframe, frames=cframes,
                         dur=cdur, fps=cfps, mode=ctype, cloud=ca, next=cb, pulse=pulse, m=m,
                         bright=col / (pc_x * pulse) if pulse else float("nan"), fx=1 if sword else 0,
                         fxptr=sp, ex=ex, bands=b, peaks=p, g44c=g44c, gx=gx,
                         pulsew=r[wc + 4:wc + 0x40]))
    # exposure: lane 0 (viewport 0; lane 1 equal); lanes 5..7 hold the pixel read, in 1/255 steps
    E = np.array([q["ex"] for q in rows])
    lane = 0
    for q in rows:
        q["adapted"] = q["ex"][lane]
        q["fc3"] = 4 - min(20 * q["adapted"], 3)
    mp = 0.0
    for q in rows:
        q["glow"] = glow_byte(q["m"], mp)
        mp = q["m"]
    # The recorder's last sample of a frame can fall between the next update (new bands) and
    # its render (colour still the frame before's): 9% of frames in port_run1, the colour then
    # equals the previous record's pulse. Brightness from whichever of the two is nearer 0.7.
    for i in range(1, len(rows)):
        q, pq = rows[i], rows[i - 1]
        alt = q["bright"] * q["pulse"] / pq["pulse"] if pq["pulse"] else q["bright"]
        q["bright_raw"] = q["bright"]
        if abs(alt - 0.7) < abs(q["bright"] - 0.7):
            q["bright"] = alt
    return rows, f"exposure lane {lane} (0x771EC0+0x19C+{4 * lane:#x}); lanes' std {np.round(E.std(axis=0), 4).tolist()}"


def load_live(path):
    rows = []
    with open(path, encoding="utf-8") as f:
        head = f.readline().split()
        for line in f:
            v = line.split()
            if len(v) != len(head):
                continue
            q = dict(zip(head, v))
            rows.append(dict(t=float(q["t"]), kind=int(q["kind"]), path=int(q["path"]), frame=int(q["frame"]),
                             frames=int(q["frames"]), mode=int(q["mode"]), cloud=int(q["cloud"]), next=int(q["next"]),
                             pulse=float(q["pulse"]), m=float(q["m"]), glow=int(q["glow"]), fc3=float(q["fc3"]),
                             adapted=float(q["adapted"]), bright=float(q["brightness"]),
                             fx=1 if int(q["fx_draws"]) else 0))
    return rows, "live trace"


def load_frames(path):
    rows = []
    with open(path, encoding="utf-8") as f:
        head = f.readline().split()
        for line in f:
            v = line.split()
            q = dict(zip(head, v))
            rows.append(dict(t=int(q["frame"]) / 60.0, kind=int(q["kind"]), path=int(q["path"]),
                             frame=int(q["path_frame"]), frames=int(q["frames"]), mode=int(q["mode"]),
                             cloud=int(q["cloud"]), next=int(q["next"]), pulse=float(q["pulse"]), m=float(q["m"]),
                             glow=int(q["glow"]), fc3=float(q["fc3"]), adapted=float(q["adapted"]),
                             bright=float(q["brightness"]), fx=1 if int(q["fx_draws"]) else 0))
    return rows, "fury_frames (t = frame / 60)"


def pct(a, ps=(5, 50, 95)):
    return "/".join(f"{np.percentile(a, p):.3f}" for p in ps)


def segments(rows):
    """Runs of (kind, path) as played: (kind, path, start index, end index exclusive)."""
    out, s = [], 0
    for i in range(1, len(rows) + 1):
        if i == len(rows) or (rows[i]["kind"], rows[i]["path"]) != (rows[s]["kind"], rows[s]["path"]) \
                or rows[i]["frame"] < rows[i - 1]["frame"] - 1:
            out.append((rows[s]["kind"], rows[s]["path"], s, i))
            s = i
    return out


def report(name, rows, note):
    print(f"== {name}  ({note})")
    t = np.array([q["t"] for q in rows])
    T = t[-1] - t[0]
    dt = np.diff(t)
    print(f"  frames {len(rows)}, wall {T:.1f} s, {len(rows) / T if T else 0:.3f} frames/s; dt p1/p50/p99 "
          f"{np.percentile(dt, 1) * 1e3:.2f}/{np.percentile(dt, 50) * 1e3:.2f}/{np.percentile(dt, 99) * 1e3:.2f} ms, "
          f"> 25 ms: {(dt > 0.025).sum()}, max {dt.max() * 1e3:.1f} ms")
    if "clock" in rows[0]:
        c = np.array([q["clock"] for q in rows])
        dc = np.diff(c)
        print(f"  widget clock: {c[-1] - c[0]:.2f} s over {T:.2f} s of wall ({(c[-1] - c[0]) / T:.4f}); its dt p1/p50/p99 "
              f"{np.percentile(dc, 1) * 1e3:.2f}/{np.percentile(dc, 50) * 1e3:.2f}/{np.percentile(dc, 99) * 1e3:.2f} ms; "
              f"recorder skipped frames: {int(np.round(dc / np.median(dc)).sum() - len(dc))}")
        print(f"  frame-stop bytes g+0x44C / 0x75EC70 nonzero on {sum(q['g44c'] != 0 for q in rows)} / "
              f"{sum(q['gx'] != 0 for q in rows)} frames; clip fps {sorted(set(q['fps'] for q in rows))}")
    segs = segments(rows)
    full = segs[1:-1]   # whole segments only
    kn = ["static", "morph", "dynamic"]
    print(f"  path changes {len(segs) - 1}: {60 * (len(segs) - 1) / T:.2f} per min; whole segments {len(full)}")
    for k in range(3):
        fs = [(e - s, t[e - 1] - t[s] + (t[e] - t[e - 1] if e < len(t) else 0)) for kk, p, s, e in full if kk == k]
        share = sum(1 for q in rows if q["kind"] == k) / len(rows)
        if fs:
            fr = np.array([a for a, _ in fs])
            ws = np.array([b for _, b in fs])
            print(f"   {kn[k]:7s}: {len(fs):3d} segments, frames mean {fr.mean():.1f} (min {fr.min()} max {fr.max()}), "
                  f"wall s mean {ws.mean():.2f}; share of frames {share:.3f}")
        else:
            print(f"   {kn[k]:7s}: no whole segment; share of frames {share:.3f}")
    seq = " ".join(f"{kn[k][0]}{p}" for k, p, _, _ in segs[:40])
    print(f"  order: {seq}")
    # clip frames per wall second (within segments)
    adv, wall = 0, 0.0
    for k, p, s, e in segs:
        if e - s > 1:
            adv += rows[e - 1]["frame"] - rows[s]["frame"]
            wall += t[e - 1] - t[s]
    print(f"  clip frames per wall second {adv / wall:.3f}")
    cc = sum(1 for i in range(1, len(rows)) if rows[i]["cloud"] != rows[i - 1]["cloud"])
    print(f"  cloud (+0x244) changes {cc}: {60 * cc / T:.2f} per min; distinct clouds {len(set(q['cloud'] for q in rows))}")
    fx = np.array([q["fx"] for q in rows])
    starts = int(((fx[1:] == 1) & (fx[:-1] == 0)).sum())
    print(f"  scripts: {starts} starts, {60 * starts / T:.2f} per min; frames with a script {fx.mean():.3f}")
    br = np.array([q["bright"] for q in rows])
    off = np.abs(br - 0.7) > 1e-3
    print(f"  brightness != 0.7 on {int(off.sum())} frames" + (f" (first {np.nonzero(off)[0][:3].tolist()} ...)" if off.any() else "")
          + f"; p1/p50/p99 {pct(br[np.isfinite(br)], (1, 50, 99))}")
    pu = np.array([q["pulse"] for q in rows])
    rises = int(((pu[1:] > 0.9) & (pu[:-1] <= 0.9)).sum())
    print(f"  pulse p5/p50/p95 {pct(pu)}, max {pu.max():.3f}, mean |d| {np.abs(np.diff(pu)).mean():.4f}, "
          f"rises above 0.9 {rises / T:.2f}/s")
    gl = np.array([q["glow"] for q in rows])
    gr = int(((gl[1:] > 5) & (gl[:-1] <= 5)).sum())
    print(f"  glow: at 38 {(gl == 38).mean():.4f}, above 5 {(gl > 5).mean():.4f}, rises from 5 {gr / T:.2f}/s; "
          f"m p5/p50/p95 {pct([q['m'] for q in rows])}, m rose on {np.mean(np.diff([q['m'] for q in rows]) > 0):.3f}")
    fc = np.array([q["fc3"] for q in rows])
    print(f"  fc3 p5/p50/p95 {pct(fc)}, min {fc.min():.3f} max {fc.max():.3f}; mean |d| per s {np.abs(np.diff(fc)).sum() / T:.4f}")
    return t


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    env = None
    skip = 0.0
    srcs, dump = [], None
    i = 0
    while i < len(a):
        k = a[i]
        if k in ("--port", "--live", "--frames"):
            srcs.append((k[2:], a[i + 1]))
        elif k == "--env":
            env = a[i + 1]
        elif k == "--skip":
            skip = float(a[i + 1])
        elif k == "--dump":
            dump = a[i + 1]
        else:
            sys.exit(f"unknown {k}")
        i += 2
    pc_x = 0.541176
    if env:
        for line in open(env, encoding="utf-8"):
            if line.startswith('"Particle Colour"='):
                pc_x = float(line.split("=")[1].split()[0])
    for kind, p in srcs:
        rows, note = load_port(p, pc_x) if kind == "port" else load_live(p) if kind == "live" else load_frames(p)
        if skip:
            t0 = rows[0]["t"]
            rows = [q for q in rows if q["t"] - t0 >= skip]
        report(f"{kind}: {p}", rows, note)
        if dump:
            os.makedirs(dump, exist_ok=True)
            fn = os.path.join(dump, f"{kind}_{os.path.basename(os.path.dirname(os.path.abspath(p)))}_{os.path.basename(p)}.txt")
            with open(fn, "w", encoding="utf-8") as f:
                f.write("t kind path frame frames cloud pulse m glow fc3 brightness fx\n")
                for q in rows:
                    f.write(f"{q['t']:.6f} {q['kind']} {q['path']} {q['frame']} {q['frames']} {q['cloud']} {q['pulse']:.6f} "
                            f"{q['m']:.6f} {q['glow']} {q['fc3']:.6f} {q['bright']:.6f} {q['fx']}\n")
        print()


if __name__ == "__main__":
    main()
