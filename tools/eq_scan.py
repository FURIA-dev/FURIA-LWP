#!/usr/bin/env python3
"""Find counters in a running RPCS3's guest memory: a music position, a frame counter (read only).

    eq_scan.py <out_json> [--delay <s>] [--gap <s>] [--timeout <s>]

Waits for rpcs3.exe, its guest memory and the music (a nonzero band magnitude in the sound
object's records, as eq_record.py), then --delay s more (default 8), then reads every committed
readable guest range below 0xC0000000 three times, --gap s apart (default 1.5), timing each
16 MB chunk. Words that rise in both intervals at the same rate are counters; those whose rate
is near a rate a music position or a frame counter would have are written to <out_json>
({"addresses": [...], "info": {addr: [kind, rate, value]}}) for eq_record.py --cands to sample.
Kinds: u32 big-endian (u32be), f32 big-endian (f32be), u32 little-endian (u32le).
Targets (rate per second): 60 / 30 (frames), 48000 / 44100 (samples), 24013 +-30% (the mp3's
bytes), 96000 / 192000 (PCM bytes), 41.67 (mp3 frames), 46.875 / 93.75 / 187.5 (1024- / 512- /
256-sample blocks), 1 (seconds as float), 1000 (ms). Logs a histogram of every counter's rate.
"""
import json
import struct
import sys
import time

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

from eq_guest import Guest, rpcs3_pids, SOUND_PTR  # noqa: E402

T0 = time.perf_counter()
CH = 1 << 24
TARGETS = [("frames60", 60, 0.06), ("frames30", 30, 0.06), ("samples48k", 48000, 0.05),
           ("samples44k", 44100, 0.04), ("mp3bytes", 24013, 0.30), ("pcm96k", 96000, 0.05),
           ("pcm192k", 192000, 0.05), ("mp3frames", 41.667, 0.08), ("blk1024", 46.875, 0.06),
           ("blk512", 93.75, 0.06), ("blk256", 187.5, 0.06), ("ms", 1000, 0.04), ("seconds", 1.0, 0.08)]


def log(m):
    print(f"{time.perf_counter() - T0:8.2f}s {m}", flush=True)


def snapshot(g, ranges):
    out = []
    for a, b in ranges:
        for c in range(a, b, CH):
            n = min(CH, b - c)
            t0 = time.perf_counter()
            d = g.raw(g.base + c, n)
            t1 = time.perf_counter()
            out.append((c, d, (t0 + t1) / 2))
    return out


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    out = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    delay = float(opt.get("--delay", "8"))
    gap = float(opt.get("--gap", "1.5"))
    timeout = float(opt.get("--timeout", "600"))

    pid = None
    while time.perf_counter() - T0 < timeout:
        p = rpcs3_pids()
        if len(p) == 1:
            pid = p[0]
            break
        time.sleep(0.5)
    if pid is None:
        sys.exit("no single rpcs3.exe")
    g = Guest(pid)
    while not g.find_base():
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("guest memory not found")
        time.sleep(0.5)
    while True:
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("no music")
        try:
            s = g.u32(SOUND_PTR)
            r0, r1 = struct.unpack(">II", g.read(s + 0x614, 8)) if s else (0, 0)
            rec = g.read(r0, 384) + g.read(r1, 384) if r0 and r1 else b""
            if rec and any(struct.unpack(">f", rec[48 * b:48 * b + 4])[0] != 0 for b in range(16)):
                break
        except OSError:
            pass
        time.sleep(0.1)
    log(f"music on; scanning in {delay} s")
    time.sleep(delay)
    ranges = [r for r in g.regions(0x00010000, 0xC0000000)]
    total = sum(b - a for a, b in ranges)
    log(f"{len(ranges)} ranges, {total / 2**20:.0f} MB: " + ", ".join(f"{a:08x}-{b:08x}" for a, b in ranges[:40]))
    snaps = []
    for k in range(3):
        t = time.perf_counter()
        snaps.append(snapshot(g, ranges))
        log(f"snapshot {k}: {time.perf_counter() - t:.2f} s")
        if k < 2:
            time.sleep(gap)

    found, hist = {}, {}
    for (c, da, ta), (_, db, tb), (_, dc, tc) in zip(*snaps):
        if da is None or db is None or dc is None:
            continue
        for kind, dt in (("u32be", ">u4"), ("u32le", "<u4"), ("f32be", ">f4")):
            A, B, C = (np.frombuffer(x, dtype=dt) for x in (da, db, dc))
            if kind == "f32be":
                ok = np.isfinite(A) & np.isfinite(B) & np.isfinite(C) & (A < B) & (B < C)
                A, B, C = (x.astype(np.float64) for x in (A, B, C))
            else:
                A, B, C = (x.astype(np.int64) for x in (A, B, C))
                ok = (A < B) & (B < C)
            idx = np.nonzero(ok)[0]
            if not len(idx):
                continue
            r1 = (B[idx] - A[idx]) / (tb - ta)
            r2 = (C[idx] - B[idx]) / (tc - tb)
            tol = 0.1 * np.maximum(r1, r2) + (0 if kind == "f32be" else 2.5 / min(tb - ta, tc - tb))
            steady = np.abs(r1 - r2) <= tol
            rate = (C[idx] - A[idx]) / (tc - ta)
            lg = np.floor(np.log10(np.maximum(rate[steady], 1e-9))).astype(int)
            for d, n in zip(*np.unique(lg, return_counts=True)):
                hist[(kind, int(d))] = hist.get((kind, int(d)), 0) + int(n)
            for name, tr, tl in TARGETS:
                if kind == "f32be" and name not in ("seconds", "samples48k", "samples44k", "frames60", "frames30"):
                    continue
                m = (np.abs(rate - tr) <= tl * tr) & (steady | (name == "mp3bytes"))
                for i, r, v in zip(idx[m], rate[m], C[idx[m]]):
                    found[c + 4 * int(i)] = [kind, name, float(r), float(v)]
    log("counters by kind and decade of rate: " + ", ".join(f"{k} 1e{d}: {n}" for (k, d), n in sorted(hist.items())))
    by = {}
    for ad, (kind, name, r, v) in found.items():
        by.setdefault(name, []).append(ad)
    log("candidates by target: " + ", ".join(f"{n}: {len(v)}" for n, v in sorted(by.items())))
    keep = sorted(found)
    if len(keep) > 1500:
        log(f"{len(keep)} candidates; keeping the first 1500 by address")
        keep = keep[:1500]
    json.dump({"addresses": keep, "info": {f"{ad:08x}": found[ad] for ad in keep}}, open(out, "w"), indent=0)
    for ad in keep[:400]:
        log(f"  {ad:08x} {found[ad]}")
    log(f"wrote {len(keep)} candidates to {out}")


if __name__ == "__main__":
    main()
