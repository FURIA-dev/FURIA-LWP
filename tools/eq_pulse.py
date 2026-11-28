#!/usr/bin/env python3
"""The game's musicPulse, as recorded (eq_record.py run from 11-26's run3 on), against the model.

    eq_pulse.py <run_dir> <fury.envsettings> [--height 720] [--native <fury_logic eq output>]

Per recorded widget frame (frames.bin), the render's outputs eq_record.py keeps in the frame
record's last 112 bytes: clip+0x110 (particleColour, 0xA7E14) and g+0x50C/+0x510 (Music Pulse
Base and Factor as the render stored them) and the byte at 0x7A7C24. The model, from the same
record's widget bands 10-12 (+0x1BC..+0x1C4):
  pulse  = fmadds(fmsubs((b10 + b11) + b12, 0x3EAAAAAB, base), factor, 1)   (0xA6D38..0xA6E18)
  colour = ((Particle Colour * brightness) * pulse) * res, each product rounded to single
           (vmaddfp with 0), brightness 0.7 (outside the OnEnable pulse), res =
           clamp(fmsubs(h, 0.0015, 0.62), 0, 4).
Prints: the stored base/factor and the 30 fps byte seen; how many frames' colour (x, y, z bits)
equals the model's; the pulse inverted from colour.x (colour.x / (Particle Colour.x * 0.7 *
res), for the statistics only) against the model's pulse; the statistics (p1/p5/p50/p95/p99/max)
of the game's pulse, of the model on the widget bands, and of the formula the reference's
summary used (peaks 10-12, +0x1FC.., with the envsettings' 0.7/1.1).
--native: fury_logic's "eq" lines (fury_logic <env> <frames> --bands <frames.bin>), one per frame
from frame 1: their pulse bits against the game's colour-derived check, frame f of fury_logic
against record f.
"""
import struct
import sys
from fractions import Fraction

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

FR_SIZE = 1040


def f32b(h):
    return np.frombuffer(bytes.fromhex(h), ">f4")[0].astype(np.float32)


def rnd(q):
    """Fraction -> nearest float32, ties to even."""
    x = np.float32(float(q))
    if Fraction(float(x)) == q:
        return x
    lo, hi = (x, np.nextafter(x, np.float32(np.inf))) if Fraction(float(x)) < q else \
        (np.nextafter(x, np.float32(-np.inf)), x)
    dl, dh = q - Fraction(float(lo)), Fraction(float(hi)) - q
    if dl != dh:
        return lo if dl < dh else hi
    return lo if (lo.view(np.uint32) & 1) == 0 else hi


def fma(a, c, b):
    return rnd(Fraction(float(a)) * Fraction(float(c)) + Fraction(float(b)))


def pulse(b, base, factor):
    s = np.float32(np.float32(b[0] + b[1]) + b[2])
    return fma(fma(s, f32b("3eaaaa3b"), -base), factor, np.float32(1))


def pct(x):
    return "/".join(f"{np.percentile(x, p):.3f}" for p in (1, 5, 50, 95, 99)) + f"/{np.max(x):.3f}"


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        sys.exit(__doc__)
    run, envs = a[0], a[1]
    opt = dict(zip(a[2::2], a[3::2]))
    h = np.float32(float(opt.get("--height", "720")))
    pc = None
    for line in open(envs, encoding="utf-8"):
        if line.startswith('"Particle Colour"='):
            pc = np.array(line.split("=")[1].split(), np.float32)
    fr = open(f"{run}/frames.bin", "rb").read()
    assert fr[:8] == b"EQFR0001"
    m = (len(fr) - 8) // FR_SIZE
    F = np.frombuffer(fr[8:8 + FR_SIZE * m], dtype=np.uint8).reshape(m, FR_SIZE)
    W = F[:, 24:24 + 384].copy()
    wb = W[:, 0xF4:0x134].view(">f4").astype(np.float32)
    wp = W[:, 0x134:0x174].view(">f4").astype(np.float32)
    R = F[:, FR_SIZE - 112:].copy()
    clip20 = R[:, 0:16].view(">f4").astype(np.float32)
    colour = R[:, 16 + 0x40:16 + 0x50].view(">f4").astype(np.float32)
    bf = R[:, 96:104].view(">f4").astype(np.float32)
    b30 = R[:, 104]
    have = np.any(R[:, :104] != 0, 1)
    print(f"== {run}: {m} frames, {have.sum()} with the render's outputs")
    if not have.any():
        sys.exit("no render outputs in this run (recorded before eq_record.py kept them)")
    u = np.unique(bf[have], axis=0)
    print(f"g+0x50C/+0x510 seen: {u.tolist()}; byte 0x7A7C24 seen: {np.unique(b30[have]).tolist()}")
    zero, four = np.float32(0), np.float32(4)
    res = np.float32(min(max(fma(h, f32b("3ac49ba6"), -f32b("3f1eb852")), zero), four))
    bright = f32b("3f333333")
    print(f"res {res!r}, brightness {bright!r}, Particle Colour {pc.tolist()}")
    idx = np.nonzero(have)[0]
    mp = np.array([pulse(wb[f, 10:13], bf[f, 0], bf[f, 1]) for f in idx], np.float32)
    mc = np.array([[np.float32(np.float32(np.float32(pc[k] * bright) * p) * res) for k in range(3)] for p in mp],
                  np.float32)
    eq = np.all(mc.view(np.uint32) == colour[idx, :3].view(np.uint32), 1)
    print(f"particleColour (clip+0x110 x,y,z) == model from the same frame's widget bands: {eq.sum()} of {len(idx)}")
    # Frames whose colour is not the model's: the model on the previous / next frame's bands?
    bad = idx[~eq]
    def col(p):
        return np.array([np.float32(np.float32(np.float32(pc[k] * bright) * p) * res) for k in range(3)], np.float32)
    prv = [f for f in bad if f > 0 and np.array_equal(col(pulse(wb[f - 1, 10:13], bf[f, 0], bf[f, 1])).view(np.uint32),
                                                      colour[f, :3].view(np.uint32))]
    print(f"  of the {len(bad)} others: == the model on the previous frame's bands {len(prv)} (sampled between "
          f"the update and the render)")
    rest = sorted(set(bad.tolist()) - set(prv))
    for f in rest[:8]:
        print(f"  neither: frame {f}: colour {colour[f, :3].tolist()}, model {col(mp[np.searchsorted(idx, f)]).tolist()}, "
              f"bands 10-12 {wb[f, 10:13].tolist()}")
    gp = colour[idx, 0].astype(np.float64) / (float(pc[0]) * float(bright) * float(res))
    print(f"the game's pulse (from colour.x), p1/p5/p50/p95/p99/max: {pct(gp)}")
    print(f"model on the widget bands 10-12, base/factor as stored:      {pct(mp.astype(np.float64))}")
    ref = 1 + (wp[idx, 10:13].astype(np.float64).mean(1) - 0.7) * 1.1
    print(f"peaks 10-12 with 0.7/1.1 (the reference's summary's formula): {pct(ref)}")
    print(f"clip+0x24 (pointSize x size) seen: {np.unique(clip20[have, 1]).tolist()[:4]}")
    if "--native" in opt:
        nat = {}
        for line in open(opt["--native"], encoding="utf-8"):
            if line.startswith("eq "):
                w = line.split()
                nat[int(w[1])] = int(w[w.index("pulse") + 1], 16)
        same = tot = 0
        for f in idx:
            if f in nat:
                tot += 1
                same += np.uint32(nat[f]) == mp[np.searchsorted(idx, f)].view(np.uint32)
        print(f"native pulse (fury_logic --bands, the sound's bands one frame late) == the model on the recorded "
              f"widget bands: {same} of {tot} frames")


if __name__ == "__main__":
    main()
