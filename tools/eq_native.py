#!/usr/bin/env python3
"""The native music pieces (fury_logic --eq-units) against eq_analyse.py's models and a recording.

    eq_native.py <run_dir> <table B> <fury.envsettings> [--exe build/fury_logic.exe] [--work <dir>]

From the recording (eq_record.py run), as eq_analyse.py's replays take it: the frames from the
first with music (f0) on; per frame the time of its sound update (the event where its s+0x24
first shows, from the music's start), the widget clock's dt, the recorded block current then,
the recorded widget bands (+0x194) and the previous frame's recorded peaks (+0x1D4). Writes that
as a FURYEQS1 sequence (<work>/eq_seq.bin, default the run dir), runs
  fury_logic --eq-units <table B> <seq> <out>
and compares, bit for bit:
- replay C (the normaliser chained on the recorded blocks): native vs eq_analyse.norm_step;
  and both vs the recorded s+0x24 (all-band mean |diff|);
- replay B (the table's block at each update's time): native vs the model; vs the recording;
- the peak update from the recorded previous peaks and bands: native vs the recorded peaks;
- musicPulse from the recorded widget bands: native vs eq_analyse.music_pulse; and, where the run
  kept the render's outputs (run3 on), the native pulse's particleColour vs clip+0x110 (the same
  frame's, or the frame before's when the sample fell between the update and the render).
"""
import os
import struct
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np  # noqa: E402

import eq_analyse as ea  # noqa: E402
import eq_pulse as ep  # noqa: E402


def main():
    a = sys.argv[1:]
    if len(a) < 3:
        sys.exit(__doc__)
    run, table, envs = a[0], a[1], a[2]
    opt = dict(zip(a[3::2], a[4::2]))
    exe = opt.get("--exe", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "fury_logic.exe"))
    work = opt.get("--work", run)
    ev, fr, _ = ea.load(run)
    n = len(fr["clock"])
    t = ev["t"] / 1e9
    tl = fr["t_last"] / 1e9
    # The music's start: the first block with a nonzero magnitude (eq_analyse.py "blocks").
    ch = np.r_[True, np.any(ev["mag"][1:] != ev["mag"][:-1], 1)]
    ei = np.nonzero(ch)[0]
    te = t[ei]
    brk = np.r_[True, np.diff(te) > 0.002]
    gid = np.cumsum(brk) - 1
    last = np.r_[gid[1:] != gid[:-1], True]
    Bk, tb = ev["mag"][ei][last], te[brk]
    tb_on = tb[np.any(Bk != 0, 1)][0]
    tf = tl - tb_on
    f0 = np.nonzero(tf >= 0)[0][0]
    fs = np.arange(f0 + 1, n)
    dt_f = np.array([np.float32(fr["clock"][f] - fr["clock"][f - 1]) for f in fs], np.float32)
    first_ev = {}
    for k in range(len(ev["src"])):
        first_ev.setdefault(ev["src"][k].tobytes(), k)
    ek = np.array([first_ev.get(fr["src"][f].tobytes(), -1) for f in fs])
    t_upd = np.where(ek >= 0, t[np.maximum(ek, 0)], tl[fs]) - tb_on
    raw = np.stack([ev["mag"][k] if k >= 0 else fr["mag"][f] for f, k in zip(fs, ek)]).astype(np.float32)
    wb, wp_prev, wp = fr["wb"][fs], fr["wp"][fs - 1], fr["wp"][fs]
    fl0, pk0 = fr["floor"][f0].astype(np.float32), fr["peak"][f0].astype(np.float32)
    print(f"== {run}: {n} frames, music from frame {f0}; {len(fs)} updates, located by event {np.sum(ek >= 0)}")

    seq, out = os.path.join(work, "eq_seq.bin"), os.path.join(work, "eq_native.bin")
    with open(seq, "wb") as f:
        f.write(b"FURYEQS1" + struct.pack("<II", len(fs), 0) + fl0.astype("<f4").tobytes() + pk0.astype("<f4").tobytes())
        for i in range(len(fs)):
            f.write(struct.pack("<d", float(t_upd[i])) + dt_f[i:i + 1].astype("<f4").tobytes() + raw[i].astype("<f4").tobytes()
                    + wb[i].astype("<f4").tobytes() + wp_prev[i].astype("<f4").tobytes())
    r = subprocess.run([exe, "--eq-units", table, seq, out], capture_output=True, text=True)
    print(f"fury_logic --eq-units: rc {r.returncode}; {r.stderr.strip()}")
    if r.returncode:
        sys.exit(1)
    b = open(out, "rb").read()
    assert b[:8] == b"FURYEQO1"
    rows = struct.unpack("<I", b[8:12])[0]
    O = np.frombuffer(b[12:12 + rows * 196], "<f4").reshape(rows, 49).astype(np.float32)
    natC, natB, natP, natM = O[:, :16], O[:, 16:32], O[:, 32:48], O[:, 48]

    def bits_eq(x, y):
        return np.all(x.view(np.uint32) == y.view(np.uint32), axis=-1)

    rec_src = fr["src"][fs].astype(np.float64)
    # Replay C, the model.
    fl, pe, mc = fl0.copy(), pk0.copy(), []
    for i in range(len(fs)):
        fl, pe, x = ea.norm_step(fl, pe, raw[i], dt_f[i])
        mc.append(x)
    mc = np.stack(mc).astype(np.float32)
    print(f"replay C: native == model in {bits_eq(natC, mc).sum()} of {len(fs)} frames; all-band mean |diff| vs "
          f"recorded s+0x24: native {np.abs(natC - rec_src).mean():.4f}, model {np.abs(mc - rec_src).mean():.4f}")
    # Replay B, the model (the table held by time).
    tbl = open(table, "rb").read()
    tr, = struct.unpack("<I", tbl[8:12])
    P, = struct.unpack("<d", tbl[16:24])
    T = np.frombuffer(tbl[32:32 + tr * 72], np.uint8).reshape(tr, 72)
    rows_t = T[:, :8].copy().view("<f8")[:, 0]
    rows_m = T[:, 8:].copy().view("<f4").astype(np.float32)
    fl, pe, mb = fl0.copy(), pk0.copy(), []
    for i in range(len(fs)):
        j = int(np.clip(np.searchsorted(rows_t, t_upd[i] % P, side="right") - 1, 0, tr - 1))
        fl, pe, x = ea.norm_step(fl, pe, rows_m[j], dt_f[i])
        mb.append(x)
    mb = np.stack(mb).astype(np.float32)
    print(f"replay B: native == model in {bits_eq(natB, mb).sum()} of {len(fs)} frames; all-band mean |diff| vs "
          f"recorded s+0x24: native {np.abs(natB - rec_src).mean():.4f}, model {np.abs(mb - rec_src).mean():.4f}")
    # Peaks.
    print(f"peak update (recorded previous peaks and bands): native == recorded peaks in {bits_eq(natP, wp).sum()} of "
          f"{len(fs)} frames")
    bad = fs[~bits_eq(natP, wp)]
    for f in bad[:6]:
        print(f"  frame {f}: clock dt {fr['clock'][f] - fr['clock'][f - 1]:.6f}, wall "
              f"{(fr['t_first'][f] - fr['t_first'][f - 1]) / 1e6:.2f} ms")
    # Pulse.
    mp = np.array([ea.music_pulse(*x[10:13]) for x in wb], np.float32)
    print(f"musicPulse from the recorded widget bands: native == model in {np.sum(natM.view(np.uint32) == mp.view(np.uint32))} "
          f"of {len(fs)}")
    FR = open(f"{run}/frames.bin", "rb").read()
    m = (len(FR) - 8) // ea.FR_SIZE
    R = np.frombuffer(FR[8:8 + ea.FR_SIZE * m], np.uint8).reshape(m, ea.FR_SIZE)[:, ea.FR_SIZE - 112:].copy()
    if np.any(R[:, :104] != 0):
        colour = R[:, 16 + 0x40:16 + 0x50].view(">f4").astype(np.float32)[:, :3]
        pc = None
        for line in open(envs, encoding="utf-8"):
            if line.startswith('"Particle Colour"='):
                pc = np.array(line.split("=")[1].split(), np.float32)
        res = np.float32(min(max(ep.fma(np.float32(720), ep.f32b("3ac49ba6"), -ep.f32b("3f1eb852")), np.float32(0)),
                             np.float32(4)))
        br = ep.f32b("3f333333")

        def col(p):
            return np.array([np.float32(np.float32(np.float32(pc[k] * br) * p) * res) for k in range(3)], np.float32)
        same = prev = 0
        for i, f in enumerate(fs):
            c = colour[f].view(np.uint32)
            if np.array_equal(col(natM[i]).view(np.uint32), c):
                same += 1
            elif i > 0 and np.array_equal(col(natM[i - 1]).view(np.uint32), c):
                prev += 1
        print(f"particleColour from the native pulse == clip+0x110: same frame {same}, the frame before {prev}, "
              f"neither {len(fs) - same - prev} of {len(fs)}")


if __name__ == "__main__":
    main()
