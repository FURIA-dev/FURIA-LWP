#!/usr/bin/env python3
"""Analyse an eq_record.py run; write the band table; replay it through the widget's peak code.

    eq_analyse.py <run_dir> [--table <out.bin>] [--period <s>]

Reads <run_dir>/events.bin, frames.bin, cands.bin (formats: eq_record.py). Prints:
- frames: count, dt (widget clock deltas), observation (samples per frame, torn reads);
- cadence: how often the source bands (s+0x24), the raw magnitudes and the 32-band ring change,
  and which source sample the widget's bands (+0x194) equal (same frame, one late);
- ranges per band; the base before the music;
- the music position, if a candidate counter of cands.bin wraps with the loop;
- the period (by the position, else by correlation of the magnitudes), loop k against loop 1
  aligned by it: per-band max and mean |diff| of the bands and of the magnitudes, and the
  phase (best lag per 4 s window) over the run;
- the loop point: the silent stretch and the bands across it;
- the replay: the widget's peak update (0xA35B0, below) run on (a) the recorded bands and
  (b) the table, against the recorded peaks; musicPulse (fury_logic.cpp's formula) from both.

The tables (--table <B.bin>; A is written beside it as <B>_bands.bin), little-endian:
  B  "FURYEQB1", u32 rows, u32 flags (0), f64 period_s, f64 reserved (0),
     rows x (f64 t, 16 x f32 magnitudes): the analyser's blocks (records +0, 512-sample hop,
     ~93.7 /s), what the normaliser 0x3131B0 reads. Replay: hold the last row with
     t <= T mod period and run norm_step (below) once per frame with that frame's dt.
  A  "FURYEQT1", same header, rows x (f64 t, 16 x f32 bands): the normalised bands s+0x24
     (GetBandLevel 0x30FBBC) once per recorded frame. Replay: hold the last row with
     t <= T mod period; no normaliser.
t is seconds from the loop start, ascending, in [0, period). Both hold loop 1 (the second
loop) of the run; loop 0 starts at the first nonzero magnitude, T is the elapsed time since
then. period is the correlation's (44.10 s for run2). The widget reads s+0x24 one frame late.

Peak update, per band i (0xA36A8-0xA38A4): new = band if not (band < peak);
else peak - damp (fsubs, g+0x490) clamped below at 0 when peak > 0; else max(peak, 0).
musicPulse = fmadds(fmsubs(b10 + b11 + b12, 0x3eaaaa3b, 0.6), 1.2, 1) (fury_logic.cpp).
"""
import struct
import sys
from fractions import Fraction

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

EV_SIZE = 16 + 280 - 16
FR_SIZE = 1040


def f32(b):
    return np.frombuffer(b, dtype=">f4").astype(np.float32)


def load(run):
    ev = open(f"{run}/events.bin", "rb").read()
    assert ev[:8] == b"EQEV0001"
    n = (len(ev) - 8) // 280
    E = np.frombuffer(ev[8:8 + 280 * n], dtype=np.uint8).reshape(n, 280)
    ev_t = E[:, 0:8].copy().view("<u8")[:, 0].astype(np.int64)
    ev_flags = E[:, 12:16].copy().view("<u4")[:, 0]
    ev_src = E[:, 16:80].copy().view(">f4").astype(np.float32)
    ev_mag = E[:, 80:144].copy().view(">f4").astype(np.float32)
    ev_ring = E[:, 144:148].copy().view(">u4")[:, 0]
    ev_clock = E[:, 148:152].copy().view(">f4")[:, 0].astype(np.float32)
    ev_wb = E[:, 152:216].copy().view(">f4").astype(np.float32)
    ev_wp = E[:, 216:280].copy().view(">f4").astype(np.float32)
    fr = open(f"{run}/frames.bin", "rb").read()
    assert fr[:8] == b"EQFR0001"
    m = (len(fr) - 8) // FR_SIZE
    F = np.frombuffer(fr[8:8 + FR_SIZE * m], dtype=np.uint8).reshape(m, FR_SIZE)
    hdr = F[:, :24].copy()
    t_first = hdr[:, 0:8].view("<u8")[:, 0].astype(np.int64)
    t_last = hdr[:, 8:16].view("<u8")[:, 0].astype(np.int64)
    nsamp = hdr[:, 16:20].view("<u4")[:, 0]
    nstate = hdr[:, 20:24].view("<u4")[:, 0]
    W = F[:, 24:24 + 384].copy()
    S = F[:, 408:408 + 256].copy()
    FP = F[:, 664:664 + 128].copy()
    o = 792
    ring = F[:, o:o + 4].copy().view(">u4")[:, 0]
    s105c = F[:, o + 4:o + 8].copy().view(">f4")[:, 0]
    G = F[:, o + 8:o + 72].copy()
    MG = F[:, o + 72:o + 136].copy().view(">f4").astype(np.float32)
    fr_d = dict(t_first=t_first, t_last=t_last, nsamp=nsamp, nstate=nstate,
                clock=W[:, 0xC:0x10].view(">f4")[:, 0].astype(np.float32),
                wb=W[:, 0xF4:0x134].view(">f4").astype(np.float32),
                wp=W[:, 0x134:0x174].view(">f4").astype(np.float32),
                src=S[:, 0x24:0x64].view(">f4").astype(np.float32),
                floor=FP[:, :64].view(">f4").astype(np.float32), peak=FP[:, 64:].view(">f4").astype(np.float32),
                ring=ring, s105c=s105c,
                damp=G[:, 0x10:0x14].view(">f4")[:, 0].astype(np.float32),
                g1770=G[:, 0x30:0x34].view(">f4")[:, 0].astype(np.float32), mag=MG)
    cand = None
    try:
        cb = open(f"{run}/cands.bin", "rb").read()
        assert cb[:8] == b"EQCA0001"
        k = struct.unpack("<I", cb[8:12])[0]
        addrs = struct.unpack(f"<{k}I", cb[12:12 + 4 * k])
        rs = 8 + 4 * k
        q = (len(cb) - 12 - 4 * k) // rs
        C = np.frombuffer(cb[12 + 4 * k:12 + 4 * k + rs * q], dtype=np.uint8).reshape(q, rs)
        cand = dict(addrs=addrs, t=C[:, :8].copy().view("<u8")[:, 0].astype(np.int64), raw=C[:, 8:].copy())
    except (OSError, AssertionError):
        pass
    evd = dict(t=ev_t, flags=ev_flags, src=ev_src, mag=ev_mag, ring=ev_ring, clock=ev_clock, wb=ev_wb, wp=ev_wp)
    return evd, fr_d, cand


def pct(x, ps=(0, 1, 50, 99, 100)):
    return " ".join(f"p{p} {np.percentile(x, p):.4g}" for p in ps)


def change_times(t, arr):
    ch = np.any(arr[1:] != arr[:-1], axis=1)
    return t[1:][ch]


def round_f32(q):
    """Fraction -> nearest float32 (ties to even), exactly."""
    x = np.float32(float(q))
    if Fraction(float(x)) == q:
        return x
    lo, hi = (x, np.nextafter(x, np.float32(np.inf))) if Fraction(float(x)) < q else \
        (np.nextafter(x, np.float32(-np.inf)), x)
    dl, dh = q - Fraction(float(lo)), Fraction(float(hi)) - q
    if dl < dh:
        return lo
    if dh < dl:
        return hi
    return lo if (lo.view(np.uint32) & 1) == 0 else hi


def music_pulse(b10, b11, b12):
    k = Fraction(float(np.frombuffer(bytes.fromhex("3eaaaa3b"), ">f4")[0]))
    base = Fraction(float(np.float32(np.frombuffer(bytes.fromhex("3f19999a"), ">f4")[0])))
    factor = Fraction(float(np.frombuffer(bytes.fromhex("3f99999a"), ">f4")[0]))
    s = np.float32(np.float32(b10) + np.float32(b11)) + np.float32(b12)
    x = round_f32(Fraction(float(s)) * k - base)
    return round_f32(Fraction(float(x)) * factor + 1)


def fmadds(a, c, b):
    """PPU fmadds: a*c + b rounded once to single."""
    return round_f32(Fraction(float(a)) * Fraction(float(c)) + Fraction(float(b)))


K_FALL, K_RISE = np.float32(-0.2), np.float32(0.2)          # TOC 0x73732C -0x660C, -0x66AC
K_CEIL, K_SPAN = np.float32(0.9), np.frombuffer(bytes.fromhex("322bcc77"), ">f4")[0].astype(np.float32)


def norm_step(floor, peak, raw, dt):
    """SoundSystem_UpdateBandLevels (0x3131B0, 0x313310-0x313480), the 16-band loop, per band:
    returns (floor, peak, band) as the code stores them. raw = |magnitude|."""
    zero, one = np.float32(0), np.float32(1)
    f6 = np.float32(np.float32(dt) * K_FALL)
    f31 = np.float32(np.float32(dt) * K_RISE)
    F, P, B = floor.copy(), peak.copy(), np.zeros(16, np.float32)
    for i in range(16):
        r, p, fl = np.float32(abs(raw[i])), peak[i], floor[i]
        if p > zero:
            q = fmadds(np.float32(p - fl), f6, p)
            p = zero if q < zero else q
        elif p < zero:
            pass
        ceil = np.float32(p * K_CEIL)
        if not (fl > ceil):
            nf = fmadds(np.float32(p - fl), f31, fl)
            fl = nf if np.float32(ceil - nf) >= 0 else ceil
        else:
            fl = ceil
        if r > p:
            p = r
        if fl > r:
            fl = r
        span = np.float32(p - fl)
        if span > K_SPAN:
            x = np.float32(np.float32(r - fl) / span)
            x = zero if np.float32(zero - x) >= 0 else x
            x = x if np.float32(one - x) >= 0 else one
            B[i] = x
        F[i], P[i] = fl, p
    return F, P, B


def peak_step(peak, band, damp, zero=np.float32(0)):
    out = peak.copy()
    for i in range(16):
        b, p = band[i], peak[i]
        if not (b < p):
            out[i] = b
        elif p > zero:
            q = np.float32(p - damp)
            out[i] = zero if q < zero else q
        elif p < zero:
            out[i] = zero
    return out


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    run = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    ev, fr, cand = load(run)
    n = len(fr["clock"])
    tl = fr["t_last"] / 1e9
    print(f"== {run}: {len(ev['t'])} events over {(ev['t'][-1] - ev['t'][0]) / 1e9:.1f} s, {n} widget frames")

    # Frames.
    dc = np.diff(fr["clock"].astype(np.float64))
    print(f"frames: clock {fr['clock'][0]:.4f} .. {fr['clock'][-1]:.4f}; dt {pct(dc)}")
    print(f"  dt != median: {np.sum(np.abs(dc - np.median(dc)) > 1e-6)}; dt > 1.5 median: "
          f"{np.sum(dc > 1.5 * np.median(dc))}; dt <= 0: {np.sum(dc <= 0)}")
    obs = (fr["t_last"] - fr["t_first"]) / 1e6
    print(f"  samples per frame {pct(fr['nsamp'])}; observed span ms {pct(obs)}")
    print(f"  frames with more than one widget state: {np.sum(fr['nstate'] > 1)}; with one sample: "
          f"{np.sum(fr['nsamp'] == 1)}")
    wall = np.diff(fr["t_first"]) / 1e9
    print(f"  wall time between first sightings: {pct(wall)}; > 1.5 dt: {np.sum(wall > 1.5 * np.median(dc))}")

    # Cadence of the sources (events: every sample that changed something).
    t = ev["t"] / 1e9
    for name, arr in (("source bands s+0x24", ev["src"]), ("magnitudes (records +0)", ev["mag"]),
                      ("32-band ring s+0x490", ev["ring"][:, None]), ("widget clock", ev["clock"][:, None])):
        ct = change_times(t, arr)
        if len(ct) > 2:
            d = np.diff(ct) * 1e3
            print(f"cadence {name}: {len(ct)} changes, {len(ct) / (ct[-1] - ct[0]):.2f} /s; interval ms {pct(d)}")
    # Source bands change only together with the widget clock?
    wk = ev["flags"] & 1 == 1
    sc = np.any(ev["src"][1:] != ev["src"][:-1], axis=1)
    cc = ev["clock"][1:] != ev["clock"][:-1]
    both = wk[1:]
    print(f"  in widget time: source-band changes {np.sum(sc & both)}, at a clock change {np.sum(sc & cc & both)}, "
          f"clock changes {np.sum(cc & both)}")
    # Widget bands vs the source at the frame end, this frame and the previous.
    same = np.all(fr["wb"] == fr["src"], axis=1)
    prev = np.r_[False, np.all(fr["wb"][1:] == fr["src"][:-1], axis=1)]
    print(f"widget bands == s+0x24 at the frame's end: {same.sum()} of {n}; == previous frame's: {prev.sum()}; "
          f"neither: {np.sum(~same & ~prev)}")
    nz = np.any(fr["src"] != 0, axis=1)
    print(f"  of frames with nonzero bands ({nz.sum()}): same {np.sum(same & nz)}, previous {np.sum(prev & nz & ~same)}")

    # Music start / base.
    on = np.nonzero(np.any(ev["mag"] != 0, axis=1))[0]
    t_on = t[on[0]] if len(on) else None
    print(f"music: first nonzero magnitude at {t_on:.3f} s (event {on[0]})" if len(on) else "music: never")
    pre = ev["src"][: on[0]] if len(on) else ev["src"]
    if len(pre):
        u = np.unique(pre, axis=0)
        print(f"base: before the music {len(pre)} events, {len(u)} distinct source vectors; first {u[0].tolist()}")
        prew = fr["wb"][fr["t_last"] / 1e9 < t_on] if t_on else fr["wb"]
        if len(prew):
            print(f"  widget bands before the music: {len(prew)} frames, distinct {len(np.unique(prew, axis=0))}: "
                  f"{np.unique(prew, axis=0)[:3].tolist()}")
    rng = fr["src"][nz]
    print("range of the source bands (frames with music), per band min/mean/max:")
    for i in range(16):
        print(f"  {i:2d}: {rng[:, i].min():.4f} {rng[:, i].mean():.4f} {rng[:, i].max():.4f}  "
              f"mag {fr['mag'][nz][:, i].min():.4g}..{fr['mag'][nz][:, i].max():.4g}")
    print(f"  distinct values per band: {[len(np.unique(rng[:, i])) for i in range(16)]}; exact 0: "
          f"{[int(np.sum(rng[:, i] == 0)) for i in range(16)]}; exact 1: {[int(np.sum(rng[:, i] == 1)) for i in range(16)]}")
    print(f"damp g+0x490 {np.unique(fr['damp']).tolist()}; s+0x105C {pct(fr['s105c'])}")

    # Silence after the start: the loop seam.
    zf = ~np.any(fr["mag"] != 0, axis=1)
    on_f = np.nonzero(~zf)[0][0]
    runs, i = [], on_f
    while i < n:
        if zf[i]:
            j = i
            while j < n and zf[j]:
                j += 1
            runs.append((i, j))
            i = j
        else:
            i += 1
    print(f"silent stretches (all magnitudes 0) after the start: " +
          ", ".join(f"frames {i}-{j - 1} ({tl[i]:.3f}-{tl[j - 1]:.3f} s, {j - i} frames)" for i, j in runs[:12]))

    # Music position from the candidates.
    period = float(opt["--period"]) if "--period" in opt else None
    pos = None
    if cand is not None and len(cand["t"]) > 100:
        ct = cand["t"] / 1e9
        best = []
        for k, ad in enumerate(cand["addrs"]):
            col = cand["raw"][:, 4 * k:4 * k + 4]
            for kind, v in (("u32be", col.copy().view(">u4")[:, 0].astype(np.float64)),
                            ("f32be", col.copy().view(">f4")[:, 0].astype(np.float64)),
                            ("u32le", col.copy().view("<u4")[:, 0].astype(np.float64))):
                if not np.all(np.isfinite(v)):
                    continue
                d = np.diff(v)
                drops = np.nonzero(d < 0)[0]
                if 1 <= len(drops) <= 8 and np.sum(d > 0) > len(d) * 0.3:
                    gaps = np.diff(ct[drops]) if len(drops) > 1 else np.array([])
                    best.append((kind, ad, len(drops), ct[drops].round(3).tolist(), gaps.round(3).tolist(),
                                 float(np.median(d[d > 0]) / np.median(np.diff(ct))), v[0], v.max()))
        print(f"candidates: {len(cand['addrs'])} sampled {len(cand['t'])} times over {ct[-1] - ct[0]:.1f} s; "
              f"counters that drop 1-8 times: {len(best)}")
        for b in best[:60]:
            print(f"  {b[0]} {b[1]:08x}: drops {b[2]} at {b[3]} gaps {b[4]} step/s {b[5]:.4g} first {b[6]:.6g} max {b[7]:.6g}")

    # Period by correlation of the magnitudes (resampled at the frames).
    mag = fr["mag"][on_f:].astype(np.float64)
    tt = tl[on_f:]
    x = (mag - mag.mean(0)) / (mag.std(0) + 1e-12)
    grid = np.arange(tt[0], tt[-1], 1 / 600)
    xi = np.stack([np.interp(grid, tt, x[:, i]) for i in range(16)], 1)
    best_l, best_c = None, -1
    for lag_s in np.arange(40.0, 48.0, 1 / 600):
        L = int(round(lag_s * 600))
        if L >= len(grid) - 600 * 10:
            break
        c = np.mean(xi[:-L] * xi[L:])
        if c > best_c:
            best_c, best_l = c, lag_s
    print(f"period by correlation of the magnitudes: {best_l:.4f} s (r {best_c:.4f}); "
          f"in frames of the median dt {best_l / np.median(dc):.2f}")
    P = period or best_l

    # Loop k vs loop 1, aligned by P: nearest frame in time.
    def compare(name, arr, lagged=P):
        out = []
        for k in (1, 2):
            t0 = tt[0]
            sel = (tt >= t0) & (tt + k * lagged <= tt[-1])
            if sel.sum() < 100:
                continue
            j = np.searchsorted(tt, tt[sel] + k * lagged)
            j = np.clip(j, 0, len(tt) - 1)
            jm = np.clip(j - 1, 0, len(tt) - 1)
            j = np.where(np.abs(tt[jm] - (tt[sel] + k * lagged)) < np.abs(tt[j] - (tt[sel] + k * lagged)), jm, j)
            d = np.abs(arr[on_f:][sel] - arr[on_f:][j])
            out.append((k, sel.sum(), d.max(0), d.mean(0), np.mean(np.all(d == 0, 1))))
            if name == "source bands":
                a_ = arr[on_f:][sel].astype(np.float32)
                b_ = arr[on_f:][j].astype(np.float32)
                ma = np.array([music_pulse(*x[10:13]) for x in a_], np.float32)
                mb = np.array([music_pulse(*x[10:13]) for x in b_], np.float32)
                dm = np.abs(ma.astype(np.float64) - mb)
                print(f"musicPulse from the source bands, loop 1+{k} vs loop 1: |diff| mean {dm.mean():.4f} "
                      f"p99 {np.percentile(dm, 99):.4f} max {dm.max():.4f}; all-band mean |diff| {d.mean():.4f}")
        for k, m, mx, mn, eq in out:
            print(f"{name}: loop 1+{k} vs loop 1 over {m} frames: identical frames {eq * 100:.1f}%")
            print("   max  " + " ".join(f"{v:.3f}" for v in mx))
            print("   mean " + " ".join(f"{v:.4f}" for v in mn))

    compare("source bands", fr["src"].astype(np.float64))
    compare("magnitudes (normalised by band max)", fr["mag"].astype(np.float64) / (fr["mag"].max(0) + 1e-30))

    # Phase drift: best lag per 4 s window of loop 1 against loop 2, around P.
    print("phase: best lag (s) of loop 2 against loop 1 per 4 s window, magnitudes at 600 Hz:")
    W = 4 * 600
    lags = []
    for s0 in range(0, len(grid) - int(P * 600) - W - 300, W):
        a = xi[s0:s0 + W]
        bl, bc = None, -2
        for dl in range(-240, 241, 1):
            L = int(round(P * 600)) + dl
            if s0 + L < 0 or s0 + L + W > len(grid):
                continue
            c = np.mean(a * xi[s0 + L:s0 + L + W])
            if c > bc:
                bc, bl = c, L / 600
        lags.append((grid[s0], bl, bc))
    print("  " + "; ".join(f"{t0:.0f}s {l:.4f} r{c:.2f}" for t0, l, c in lags))

    # Replay: the peak update on the recorded bands, from the first recorded peaks.
    zero = np.float32(0)
    damp = fr["damp"][0]
    pk = fr["wp"][0].copy()
    bad = 0
    first_bad = None
    for f in range(1, n):
        pk = peak_step(pk, fr["wb"][f], damp, zero)
        if not np.array_equal(pk.view(np.uint32), fr["wp"][f].view(np.uint32)):
            bad += 1
            if first_bad is None:
                first_bad = (f, pk.tolist(), fr["wp"][f].tolist(), fr["wb"][f].tolist(), fr["wp"][f - 1].tolist())
            pk = fr["wp"][f].copy()
    print(f"peak model on the recorded widget bands: {n - 1 - bad} of {n - 1} frames bit-exact")
    if first_bad:
        print(f"  first mismatch frame {first_bad[0]}: model {first_bad[1]}\n  recorded {first_bad[2]}\n"
              f"  bands {first_bad[3]}\n  previous peaks {first_bad[4]}")
    m3 = np.array([np.float32(np.float32(fr['wp'][f][10] + fr['wp'][f][11]) + fr['wp'][f][12]) for f in range(n)])
    print(f"g+0x1770 vs peaks 10-12: {pct(fr['g1770'])}; mean of the three (sum/3 in float32) == g+0x1770 in "
          f"{np.sum(np.float32(m3 / np.float32(3)) == fr['g1770'])} frames, == previous frame's in "
          f"{np.sum(np.float32(m3[:-1] / np.float32(3)) == fr['g1770'][1:])}")

    for f in np.nonzero([not np.array_equal(peak_step(fr["wp"][f - 1], fr["wb"][f], damp, zero).view(np.uint32),
                                            fr["wp"][f].view(np.uint32)) for f in range(1, n)])[0] + 1:
        print(f"  peak mismatch frame {f}: clock dt {dc[f - 1]:.6f}, wall {(fr['t_first'][f] - fr['t_first'][f - 1]) / 1e6:.2f} ms, "
              f"recorded - model {np.unique(np.round(fr['wp'][f] - peak_step(fr['wp'][f - 1], fr['wb'][f], damp, zero), 6))}")

    # The analyser's blocks: consecutive distinct magnitude vectors, a burst within 2 ms merged
    # (a block is written band by band: partial vectors), the last vector of a burst kept.
    ch = np.r_[True, np.any(ev["mag"][1:] != ev["mag"][:-1], 1)]
    ei = np.nonzero(ch)[0]
    te = t[ei]
    brk = np.r_[True, np.diff(te) > 0.002]
    gid = np.cumsum(brk) - 1
    last = np.r_[gid[1:] != gid[:-1], True]
    Bk, tb = ev["mag"][ei][last], te[brk]
    part = np.sum(np.sum(ev["mag"][ei][1:] != ev["mag"][ei][:-1], 1) < 16)
    tb_on = tb[np.any(Bk != 0, 1)][0]
    db = np.diff(tb[tb >= tb_on]) * 1e3
    print(f"blocks: {len(Bk)} ({np.sum(tb >= tb_on)} after the start, {np.sum(tb >= tb_on) / (tb[-1] - tb_on):.2f} /s); "
          f"interval ms {pct(db, (0.1, 1, 50, 99, 99.9))}; partial vectors merged {part}")

    # Period from the file read offset (eq_scan's mp3bytes candidates), and the decoder's frame count.
    if cand is not None:
        ct = cand["t"] / 1e9
        for ad in cand["addrs"]:
            k = cand["addrs"].index(ad)
            v = cand["raw"][:, 4 * k:4 * k + 4].copy().view(">u4")[:, 0].astype(np.int64)
            if v.max() == 1057536 and np.sum(np.diff(v) < 0) >= 2:
                dr = np.nonzero(np.diff(v) < 0)[0] + 1
                print(f"file read offset 0x{ad:08x}: wraps past {v.max()} bytes at {ct[dr].round(3).tolist()} s, "
                      f"gaps {np.diff(ct[dr]).round(4).tolist()}")
                if 0x30058000 in cand["addrs"]:
                    j = cand["addrs"].index(0x30058000)
                    fc = cand["raw"][:, 4 * j:4 * j + 4].copy().view(">u4")[:, 0].astype(np.int64)
                    pf = np.polyfit(ct, fc, 1)
                    print(f"  decoded mp3 frames (0x30058000) there: {fc[dr].tolist()}, per loop {np.diff(fc[dr]).tolist()}; "
                          f"{pf[0]:.4f} frames/s (48000/1152 = 41.6667)")
                break

    # Loop membership of blocks by content: loop k = [tb_on + kP, tb_on + (k+1)P).
    sel = tb >= tb_on
    Bs, ts = Bk[sel], tb[sel] - tb_on
    lp = (ts // P).astype(int)
    first = {}
    for i in np.nonzero(lp == 0)[0]:
        first.setdefault(Bs[i].tobytes(), ts[i])
    for k in range(1, lp.max() + 1):
        ii = np.nonzero(lp == k)[0]
        hit = np.array([Bs[i].tobytes() in first for i in ii])
        dts = np.array([ts[i] - k * P - first[Bs[i].tobytes()] for i, h in zip(ii, hit) if h])
        miss_t = (ts[ii][~hit] - k * P).round(3)
        print(f"blocks of loop {k}: {len(ii)}, bit-identical to a block of loop 0: {hit.sum()} ({hit.mean() * 100:.2f}%); "
              f"time vs loop 0's (s) {pct(dts, (1, 10, 50, 90, 99))}; unmatched at loop time {miss_t[:30].tolist()}")
    # Across the seam: the summed magnitude around each loop start.
    for k in range(1, lp.max() + 1):
        w = (ts > k * P - 0.4) & (ts < k * P + 0.4)
        s_ = Bs[w].sum(1)
        print(f"seam {k}: summed magnitude over loop time -0.4..+0.4 s: min {s_.min():.4g} at "
              f"{ts[w][np.argmin(s_)] - k * P:+.3f} s, median {np.median(s_):.4g} (whole run median "
              f"{np.median(Bs.sum(1)):.4g}); blocks all zero: {np.sum(np.all(Bs[w] == 0, 1))}")

    if "--table" not in opt:
        return
    out = opt["--table"]
    # Table B: one loop of analyser blocks, loop 1 (the second), times from its start.
    lo_b = P
    ib = np.nonzero((ts >= lo_b) & (ts < lo_b + P))[0]
    rows_tb, rows_m = ts[ib] - lo_b, Bs[ib]
    with open(out, "wb") as f:
        f.write(b"FURYEQB1" + struct.pack("<IIdd", len(ib), 0, P, 0.0))
        for tv, mv in zip(rows_tb, rows_m):
            f.write(struct.pack("<d", tv) + mv.astype("<f4").tobytes())
    print(f"table B (magnitudes per block): {len(ib)} rows over {rows_tb[-1]:.3f} s, period {P:.6f} s -> {out}")
    # Table A: one loop of the normalised bands per frame, the same loop.
    outa = out[:-4] + "_bands.bin" if out.endswith(".bin") else out + "_bands"
    tf = tl - tb_on
    ia = np.nonzero((tf >= lo_b) & (tf < lo_b + P))[0]
    rows_ta, rows_a = tf[ia] - lo_b, fr["src"][ia]
    with open(outa, "wb") as f:
        f.write(b"FURYEQT1" + struct.pack("<IIdd", len(ia), 0, P, 0.0))
        for tv, bv in zip(rows_ta, rows_a):
            f.write(struct.pack("<d", tv) + bv.astype("<f4").tobytes())
    print(f"table A (normalised bands per frame): {len(ia)} rows -> {outa}")

    def hold(rows_t, rows, T):
        j = np.searchsorted(rows_t, T % P, side="right") - 1
        return rows[np.clip(j, 0, len(rows) - 1)]

    f0 = np.nonzero(tf >= 0)[0][0]
    fs = np.arange(f0 + 1, n)
    rec_src, rec_wb, rec_wp = fr["src"][fs], fr["wb"][fs], fr["wp"][fs]
    dt_f = np.array([np.float32(fr["clock"][f] - fr["clock"][f - 1]) for f in fs], np.float32)

    def report(name, src_m):
        d = np.abs(src_m.astype(np.float64) - rec_src)
        print(f"{name}: s+0x24 vs recorded over {len(fs)} frames: bit-identical frames "
              f"{np.mean(np.all(d == 0, 1)) * 100:.1f}%; |diff| per band max "
              + " ".join(f"{v:.3f}" for v in d.max(0)))
        print("   mean " + " ".join(f"{v:.4f}" for v in d.mean(0)) + f"   all-band mean {d.mean():.4f}")
        wb_m = np.vstack([fr["src"][f0][None], src_m[:-1]])     # the widget reads last frame's s+0x24
        pk, pks = fr["wp"][f0].copy(), []
        for b in wb_m:
            pk = peak_step(pk, b, damp, zero)
            pks.append(pk)
        dp = np.abs(np.stack(pks).astype(np.float64) - rec_wp)
        print(f"   peaks vs recorded: bit-identical frames {np.mean(np.all(dp == 0, 1)) * 100:.1f}%; mean |diff| "
              f"{dp.mean():.4f}, max {dp.max():.3f}")
        mp_r = np.array([music_pulse(*b[10:13]) for b in rec_wb], np.float32)
        mp_m = np.array([music_pulse(*b[10:13]) for b in wb_m], np.float32)
        dm = np.abs(mp_r.astype(np.float64) - mp_m)
        print(f"   musicPulse (bands 10-12): recorded {pct(mp_r, (1, 50, 99))}; replay {pct(mp_m, (1, 50, 99))}; "
              f"|diff| mean {dm.mean():.4f} p99 {np.percentile(dm, 99):.4f} max {dm.max():.4f}; identical {np.mean(dm == 0) * 100:.1f}%")

    # Replay A: table A sample-and-hold by elapsed time since the first sound.
    report("replay A (table A, held by frame-end time)", np.stack([hold(rows_ta, rows_a, T) for T in tf[fs]]))
    # Replay B: table B blocks held by time, through the normaliser with the widget clock's dt,
    # the normaliser's state taken from the recording at the start frame.
    # The time and block of each frame's sound update: the event where its s+0x24 value first shows.
    first_ev = {}
    for k in range(len(ev["src"])):
        first_ev.setdefault(ev["src"][k].tobytes(), k)
    ek = np.array([first_ev.get(fr["src"][f].tobytes(), -1) for f in fs])
    t_upd = np.where(ek >= 0, t[np.maximum(ek, 0)], tl[fs]) - tb_on
    print(f"sound updates located by event: {np.sum(ek >= 0)} of {len(fs)} frames")
    fl, pe = fr["floor"][f0].copy(), fr["peak"][f0].copy()
    out_b = []
    for T, dt in zip(t_upd, dt_f):
        fl, pe, b = norm_step(fl, pe, hold(rows_tb, rows_m, T), dt)
        out_b.append(b)
    report("replay B (table B blocks + normaliser 0x3131B0, widget dt)", np.stack(out_b))
    # Replay C: the recorded block of each frame (the one current at its end) through the normaliser:
    # what the normaliser model alone gives with the widget clock's dt.
    fl, pe = fr["floor"][f0].copy(), fr["peak"][f0].copy()
    out_c = []
    for f, k, dt in zip(fs, ek, dt_f):
        fl, pe, b = norm_step(fl, pe, ev["mag"][k] if k >= 0 else fr["mag"][f], dt)
        out_c.append(b)
    report("replay C (the recorded block of each update + normaliser, widget dt)", np.stack(out_c))


if __name__ == "__main__":
    main()
