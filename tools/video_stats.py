#!/usr/bin/env python3
"""Brightness over time of backdrop videos (port screen captures, the wallpaper's frames).

    video_stats.py <video>... [--rows <y0> <y1>] [--series <dir>]

Each video is decoded by ffmpeg to 960x540 grey (Y of BT.601, as ffmpeg's gray from yuv420p)
and cropped to rows y0..y1 (default 110..390: below the menu's tabs, above its info box), the
full width. Per frame: mean Y; mean |Y - previous frame's Y| per pixel. Printed per video: the
level (mean Y p5/p50/p95), the change (mean |d| per frame, its p50/p95, and divided by the
level), the luma series' movement (mean |d mean Y| per frame), flashes (frames where mean Y
rises above its 60-frame running median by more than 15% and the previous frame did not:
per s), and the luma spectrum's share of power in 0-0.5, 0.5-2, 2-5, 5-10, 10-30 Hz (mean
removed). --series writes each video's per-frame series (frame mean_y mean_abs_diff).
"""
import os
import subprocess
import sys

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

W, H = 960, 540


def series(path, y0, y1):
    p = subprocess.Popen(["ffmpeg", "-hide_banner", "-loglevel", "error", "-i", path, "-vf",
                          f"scale={W}:{H}:flags=area,format=gray", "-f", "rawvideo", "-"],
                         stdout=subprocess.PIPE)
    ys, ds, prev = [], [], None
    while True:
        b = p.stdout.read(W * H)
        if len(b) < W * H:
            break
        f = np.frombuffer(b, np.uint8).reshape(H, W)[y0:y1].astype(np.int16)
        ys.append(f.mean())
        ds.append(np.abs(f - prev).mean() if prev is not None else np.nan)
        prev = f
    p.wait()
    return np.array(ys), np.array(ds)


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    y0, y1, out, vids = 110, 390, None, []
    i = 0
    while i < len(a):
        if a[i] == "--rows":
            y0, y1 = int(a[i + 1]), int(a[i + 2]); i += 3
        elif a[i] == "--series":
            out = a[i + 1]; i += 2
        else:
            vids.append(a[i]); i += 1
    for v in vids:
        y, d = series(v, y0, y1)
        n = len(y)
        dd = d[1:]
        med = np.array([np.median(y[max(0, k - 30):k + 30]) for k in range(n)])
        fl = y > med * 1.15
        flashes = int((fl[1:] & ~fl[:-1]).sum())
        spec = np.abs(np.fft.rfft(y - y.mean())) ** 2
        fr = np.fft.rfftfreq(n, 1 / 60)
        tot = spec[1:].sum()
        bands = [(0, .5), (.5, 2), (2, 5), (5, 10), (10, 30)]
        share = " ".join(f"{lo}-{hi}:{spec[(fr > lo) & (fr <= hi)].sum() / tot:.3f}" for lo, hi in bands)
        print(f"{v}: {n} frames ({n / 60:.1f} s)")
        print(f"  mean Y p5/p50/p95 {np.percentile(y, 5):.2f}/{np.median(y):.2f}/{np.percentile(y, 95):.2f}, mean {y.mean():.2f}")
        print(f"  mean |frame d| {dd.mean():.3f} (p50 {np.median(dd):.3f}, p95 {np.percentile(dd, 95):.3f}); "
              f"/ mean Y {dd.mean() / y.mean():.4f}; mean |d mean Y| {np.abs(np.diff(y)).mean():.4f} "
              f"(/ mean Y {np.abs(np.diff(y)).mean() / y.mean():.4f})")
        print(f"  flashes (> 1.15 x running median) {flashes / (n / 60):.2f}/s; spectrum share {share}")
        if out:
            os.makedirs(out, exist_ok=True)
            with open(os.path.join(out, os.path.basename(v) + ".series.txt"), "w") as f:
                f.write("frame mean_y mean_abs_diff\n")
                for k in range(n):
                    f.write(f"{k} {y[k]:.4f} {d[k]:.4f}\n")


if __name__ == "__main__":
    main()
