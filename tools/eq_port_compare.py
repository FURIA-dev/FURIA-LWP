#!/usr/bin/env python3
"""The menu music's analyser, bands and pulse: recordings side by side (the port, RPCS3) and
the wallpaper (its live trace, and table B replayed offline), the same statistics for each.

    eq_port_compare.py <table B> [--run <name>=<run_dir>]... [--trace <name>=<FURY_TRACE file>]...
                       [--skip <s>]

Per recording (eq_record.py run; loaders and models from eq_analyse.py), from the first frame
with music + --skip s (default 2):
- pacing: the widget clock's dt (+0xAC deltas) and the wall time between frames;
- blocks: the analyser's magnitude vectors (records +0; a burst within 2 ms merged, as
  eq_analyse.py), their rate and interval; how many are bit-identical to a row of table B (our
  table, from RPCS3's run2) and, of the rest, the per-band ratio to the table row nearest in loop
  time (the loop time aligned by the best bit-identical matches);
- normalised bands s+0x24: per-band mean, all-band mean |delta| per frame;
- the widget's bands +0x194 against s+0x24 of this frame / the previous;
- models: peak update on the recorded widget bands; replay C (recorded block of each update +
  norm_step with the widget dt) against s+0x24; replay B with table B (the block current at the
  update's loop time, its phase taken from the bit-identical matches) against s+0x24;
- musicPulse from the widget bands 10-12 (eq_analyse.music_pulse; equal to the recorded colour,
  eq_pulse.py): p1/p5/p50/p95/max, mean |delta| per frame, rises above 0.9 per second, spectrum
  shares (the pulse minus its mean, resampled at 60 Hz on the widget clock, Welch PSD 8 s
  windows: share of the power in 0-0.5, 0.5-2, 2-8, > 8 Hz).
Per trace (the wallpaper's FURY_TRACE: t dt row pulse ...): pacing and the pulse statistics.
Offline replay ("table@60" etc.): table B through norm_step at a fixed dt (1/60 s) for 150 s,
the widget one frame late, the pulse; same statistics.
"""
import os
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np  # noqa: E402

import eq_analyse as ea  # noqa: E402


def load_table(path):
    b = open(path, "rb").read()
    assert b[:8] == b"FURYEQB1"
    n, _, period, _ = struct.unpack("<IIdd", b[8:32])
    R = np.frombuffer(b[32:32 + n * 72], np.uint8).reshape(n, 72)
    t = R[:, :8].copy().view("<f8")[:, 0]
    m = R[:, 8:].copy().view("<f4").astype(np.float32)
    return t, m, period


def pulse_f32(wb):
    """musicPulse per row, exactly as the game (eq_analyse.music_pulse: fused multiply-adds)."""
    return np.array([ea.music_pulse(*b[10:13]) for b in wb], np.float64)


def pulse_stats(p, t, dt_frame):
    """p per frame, t its time (s, the frame clock)."""
    d = np.abs(np.diff(p))
    up = np.sum((p[1:] > 0.9) & (p[:-1] <= 0.9))
    dur = t[-1] - t[0]
    g = np.arange(t[0], t[-1], 1 / 60)
    x = np.interp(g, t, p)
    x = x - x.mean()
    W = 480
    win = np.hanning(W)
    ps = []
    for s0 in range(0, len(x) - W, W // 2):
        ps.append(np.abs(np.fft.rfft(x[s0:s0 + W] * win)) ** 2)
    P = np.mean(ps, 0)
    f = np.fft.rfftfreq(W, 1 / 60)
    tot = P.sum()
    sh = [P[(f >= lo) & (f < hi)].sum() / tot for lo, hi in ((0, 0.5), (0.5, 2), (2, 8), (8, 31))]
    q = np.percentile(p, (1, 5, 50, 95))
    return dict(n=len(p), dur=dur, p1=q[0], p5=q[1], p50=q[2], p95=q[3], max=p.max(), mean=p.mean(),
                dmean=d.mean(), dmean_rel=d.mean() / p.mean(), rises=up / dur, sh=sh,
                fps=1 / np.median(dt_frame))


def fmt_pulse(name, s):
    return (f"{name:<14} {s['n']:6d} {s['dur']:6.1f} {s['fps']:6.2f} | {s['p1']:.3f} {s['p5']:.3f} {s['p50']:.3f} "
            f"{s['p95']:.3f} {s['max']:.3f} | {s['dmean']:.4f} {s['dmean_rel']:.4f} | {s['rises']:.2f} | "
            + " ".join(f"{v:.3f}" for v in s["sh"]))


def pace(name, dt, wall=None):
    q = np.percentile(dt, (0, 1, 5, 50, 95, 99, 100)) * 1e3
    med = np.median(dt)
    line = (f"{name:<14} dt ms p0 {q[0]:.2f} p1 {q[1]:.2f} p5 {q[2]:.2f} p50 {q[3]:.2f} p95 {q[4]:.2f} "
            f"p99 {q[5]:.2f} max {q[6]:.2f}; sd {dt.std() * 1e3:.2f}; > 1.5 median {np.sum(dt > 1.5 * med)} "
            f"({np.mean(dt > 1.5 * med) * 100:.2f}%); < 0.5 median {np.sum(dt < 0.5 * med)}")
    if wall is not None:
        qw = np.percentile(wall, (1, 50, 99)) * 1e3
        line += f"; wall ms p1 {qw[0]:.2f} p50 {qw[1]:.2f} p99 {qw[2]:.2f}"
    print(line)


def blocks(ev):
    t = ev["t"] / 1e9
    ch = np.r_[True, np.any(ev["mag"][1:] != ev["mag"][:-1], 1)]
    ei = np.nonzero(ch)[0]
    te = t[ei]
    brk = np.r_[True, np.diff(te) > 0.002]
    gid = np.cumsum(brk) - 1
    last = np.r_[gid[1:] != gid[:-1], True]
    return ev["mag"][ei][last], te[brk]


def analyse_run(name, run, table, skip, pulses):
    ev, fr, _ = ea.load(run)
    tt, tm, P = table
    tl = fr["t_last"] / 1e9
    t = ev["t"] / 1e9
    on = np.nonzero(np.any(ev["mag"] != 0, 1))[0][0]
    t_on = t[on]
    fs = np.nonzero((tl >= t_on + skip) & np.any(fr["src"] != 0, 1))[0]
    fs = fs[fs >= 1]
    print(f"\n=== {name}: {run}; {len(fr['clock'])} frames, music from {t_on:.2f} s, analysed {len(fs)} frames "
          f"({tl[fs[-1]] - tl[fs[0]]:.1f} s)")
    dt = np.diff(fr["clock"].astype(np.float64))[fs - 1]
    wall = (fr["t_first"][fs] - fr["t_first"][fs - 1]) / 1e9
    pace(name, dt, wall)

    Bk, tb = blocks(ev)
    sel = tb >= t_on
    Bk, tb = Bk[sel], tb[sel]
    db = np.diff(tb) * 1e3
    print(f"  blocks: {len(Bk)} over {tb[-1] - tb[0]:.1f} s = {len(Bk) / (tb[-1] - tb[0]):.2f} /s; interval ms "
          f"{ea.pct(db, (1, 50, 99))}; all-zero blocks {np.sum(np.all(Bk == 0, 1))}")
    rows = {tm[i].astype(">f4").tobytes(): i for i in range(len(tm))}
    hit = np.array([rows.get(b.astype(">f4").tobytes(), -1) for b in Bk])
    print(f"  blocks bit-identical to a row of table B: {np.sum(hit >= 0)} of {len(Bk)} "
          f"({np.mean(hit >= 0) * 100:.2f}%); distinct rows hit {len(set(hit[hit >= 0].tolist()))} of {len(tm)}")
    # Loop phase: the run's time at which the table's loop time 0 falls, from the matches.
    off = None
    if np.sum(hit >= 0) > 10:
        ph = (tb[hit >= 0] - tt[hit[hit >= 0]]) % P
        # circular median around the first
        ref = ph[0]
        rel = (ph - ref + P / 2) % P - P / 2
        off = ref + np.median(rel)
        print(f"  phase of the matches (run time - table time, mod {P:.2f} s): median {off % P:.4f} s, "
              f"p1/p99 of the spread {np.percentile(rel - np.median(rel), 1) * 1e3:.1f}/"
              f"{np.percentile(rel - np.median(rel), 99) * 1e3:.1f} ms")
        miss = np.nonzero(hit < 0)[0]
        if len(miss):
            lt = (tb[miss] - off) % P
            j = np.clip(np.searchsorted(tt, lt, side="right") - 1, 0, len(tt) - 1)
            nz = (tm[j] > 0) & (Bk[miss] > 0)
            r = np.where(nz, Bk[miss] / np.where(tm[j] > 0, tm[j], 1), np.nan)
            print(f"  unmatched blocks: ratio to the table row held at their loop time, per band median "
                  + " ".join(f"{v:.3f}" for v in np.nanmedian(r, 0)))
    else:
        # No bit matches (the port: its blocks equal the table's to ~1e-5, not bit for bit): phase
        # from the seam, the one all-zero block per loop, in the run and in the table.
        zr = np.nonzero(np.all(Bk == 0, 1))[0]
        zt = np.nonzero(np.all(tm == 0, 1))[0]
        if len(zr) and len(zt):
            off = tb[zr[0]] - tt[zt[0]]
            print(f"  too few bit-identical blocks; phase from the seam: run seams at "
                  f"{(tb[zr] - tb[0]).round(3).tolist()} s from the first block (intervals "
                  f"{np.diff(tb[zr]).round(3).tolist()}), table seam at {tt[zt[0]]:.3f} s")
    mg = Bk.astype(np.float64)
    print("  magnitudes per band median (run / table B): "
          + " ".join(f"{a / b:.3f}" for a, b in zip(np.median(mg, 0), np.median(tm.astype(np.float64), 0))))

    src = fr["src"][fs].astype(np.float64)
    dsrc = np.abs(np.diff(fr["src"][np.r_[fs[0] - 1, fs]].astype(np.float64), axis=0))
    print("  s+0x24 per band mean " + " ".join(f"{v:.3f}" for v in src.mean(0))
          + f"; all-band mean {src.mean():.4f}; mean |delta| per frame {dsrc.mean():.4f}; "
          f"exact 0 {np.mean(src == 0) * 100:.1f}%, exact 1 {np.mean(src == 1) * 100:.1f}%")
    same = np.all(fr["wb"][fs] == fr["src"][fs], 1)
    prev = np.all(fr["wb"][fs] == fr["src"][fs - 1], 1)
    print(f"  widget bands == s+0x24 this frame {same.sum()}, the previous frame {np.sum(prev & ~same)}, "
          f"neither {np.sum(~same & ~prev)} of {len(fs)}")

    damp = fr["damp"][0]
    zero = np.float32(0)
    ok = sum(np.array_equal(ea.peak_step(fr["wp"][f - 1], fr["wb"][f], damp, zero).view(np.uint32),
                            fr["wp"][f].view(np.uint32)) for f in fs)
    print(f"  peak model (recorded previous peaks + widget bands): {ok} of {len(fs)} frames bit-exact")

    # Sound updates: the event where each frame's s+0x24 first shows.
    first_ev = {}
    for k in range(len(ev["src"])):
        first_ev.setdefault(ev["src"][k].tobytes(), k)
    ek = np.array([first_ev.get(fr["src"][f].tobytes(), -1) for f in fs])
    t_upd = np.where(ek >= 0, t[np.maximum(ek, 0)], tl[fs])
    dt32 = np.array([np.float32(fr["clock"][f] - fr["clock"][f - 1]) for f in fs], np.float32)
    rec = fr["src"][fs].astype(np.float64)

    def replay(label, blocks_of):
        fl, pe = fr["floor"][fs[0] - 1].copy(), fr["peak"][fs[0] - 1].copy()
        out, exact = [], 0
        for i, (f, d) in enumerate(zip(fs, dt32)):
            fl, pe, b = ea.norm_step(fl, pe, blocks_of(i, f), d)
            out.append(b)
            exact += np.array_equal(b.view(np.uint32), fr["src"][f].view(np.uint32))
        o = np.stack(out).astype(np.float64)
        dd = np.abs(o - rec)
        mp = pulse_f32(np.vstack([fr["src"][fs[0] - 1][None], np.stack(out)[:-1]]).astype(np.float32))
        print(f"  {label}: bit-identical frames {exact} of {len(fs)}; all-band mean |diff| {dd.mean():.4f}; "
              f"pulse p50 {np.median(mp):.3f}")
        return o

    replay("replay C (recorded block of each update + norm_step, widget dt)",
           lambda i, f: ev["mag"][ek[i]] if ek[i] >= 0 else fr["mag"][f])
    # Single steps from the recorded state: is the normaliser the same (floors/peaks of the frame
    # before, the frame's block, its dt)?
    one = 0
    for i, f in enumerate(fs):
        blk = ev["mag"][ek[i]] if ek[i] >= 0 else fr["mag"][f]
        fl, pe, b = ea.norm_step(fr["floor"][f - 1], fr["peak"][f - 1], blk, dt32[i])
        one += np.array_equal(b.view(np.uint32), fr["src"][f].view(np.uint32)) and \
            np.array_equal(fl.view(np.uint32), fr["floor"][f].view(np.uint32))
    print(f"  norm_step single steps (recorded floors/peaks before, block, widget dt): bands and floors "
          f"bit-identical in {one} of {len(fs)}")
    if off is not None:
        def tblock(i, f):
            j = np.searchsorted(tt, (t_upd[i] - off) % P, side="right") - 1
            return tm[max(j, 0)]
        replay("replay B (table B at the update's loop time + norm_step, widget dt)", tblock)

    wbf = fr["wb"][fs]
    p = pulse_f32(wbf)
    pulses[name] = pulse_stats(p, fr["clock"][fs].astype(np.float64), dt)


def analyse_trace(name, path, pulses):
    a = np.loadtxt(path, skiprows=1)
    a = a[a[:, 1] > 0]
    print(f"\n=== {name}: {path}; {len(a)} frames over {a[-1, 0] - a[0, 0]:.1f} s")
    pace(name, a[:, 1])
    rows = a[:, 2]
    print(f"  table rows per frame mean {np.mean(np.diff(rows)[np.diff(rows) >= 0]):.3f}")
    pulses[name] = pulse_stats(a[:, 3], a[:, 0], a[:, 1])


def offline(name, table, dt, seconds, pulses):
    tt, tm, P = table
    n = int(seconds / dt)
    fl = np.zeros(16, np.float32)
    pe = np.zeros(16, np.float32)
    bands, prev = [], np.zeros(16, np.float32)
    T = 0.0
    for i in range(n):
        T += dt
        j = np.searchsorted(tt, T % P, side="right") - 1
        fl, pe, b = ea.norm_step(fl, pe, tm[max(j, 0)], np.float32(dt))
        bands.append(prev)
        prev = b
    wb = np.stack(bands)[int(5 / dt):]
    p = pulse_f32(wb.astype(np.float32))
    tc = np.arange(len(p)) * dt
    print(f"\n=== {name}: table B through norm_step at dt {dt * 1e3:.3f} ms, {seconds} s (first 5 s dropped)")
    pulses[name] = pulse_stats(p, tc, np.full(len(p), dt))


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    table = load_table(a[0])
    runs, traces, skip = [], [], 2.0
    i = 1
    while i < len(a):
        if a[i] == "--run":
            runs.append(a[i + 1].split("=", 1))
        elif a[i] == "--trace":
            traces.append(a[i + 1].split("=", 1))
        elif a[i] == "--skip":
            skip = float(a[i + 1])
        i += 2
    print(f"table B: {len(table[0])} rows, period {table[2]:.4f} s")
    pulses = {}
    for nm, r in runs:
        analyse_run(nm, r, table, skip, pulses)
    for nm, p in traces:
        analyse_trace(nm, p, pulses)
    offline("table@60", table, 1 / 60, 150, pulses)
    print("\nmusicPulse (from the widget bands; traces: the wallpaper's pulse)")
    print(f"{'source':<14} {'frames':>6} {'s':>6} {'fps':>6} | p1    p5    p50   p95   max   | mean|d| /mean  | "
          f">0.9/s | power 0-0.5 0.5-2 2-8 >8 Hz")
    for nm, s in pulses.items():
        print(fmt_pulse(nm, s))


if __name__ == "__main__":
    main()
