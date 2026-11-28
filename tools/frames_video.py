#!/usr/bin/env python3
"""Encode fury_frames' headless output as a video without keeping minutes of raw frames.

    frames_video.py <raw dir> <out.mp4> <first frame> <last frame> -- <fury_frames command...>

Runs the fury_frames command (which must dump every frame, `every` 1, into <raw dir>), feeds
frames <first>..<last> (fNNNNN.rgba: u32 w, h, then RGBA rows) in order to ffmpeg (h264_nvenc,
the settings of win_capture.py, 60 fps) as they are completed, and deletes each raw frame once
used (frames before <first> are deleted unused). A frame is complete when the next one exists or
fury_frames has exited. While more than 40 frames wait, fury_frames is suspended
(NtSuspendProcess) so the raw dir stays small.
"""
import ctypes
import os
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True
ntdll = ctypes.WinDLL("ntdll")
k32 = ctypes.WinDLL("kernel32")
k32.OpenProcess.restype = ctypes.c_void_p


def main():
    a = sys.argv[1:]
    if "--" not in a:
        sys.exit(__doc__)
    cut = a.index("--")
    raw, out, first, last = a[0], a[1], int(a[2]), int(a[3])
    cmd = a[cut + 1:]
    os.makedirs(raw, exist_ok=True)
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=open(out + ".fury_frames.log", "w"))
    h = k32.OpenProcess(0x0800, False, p.pid)   # PROCESS_SUSPEND_RESUME
    enc = None
    f, suspended, maxwait = 1, False, 0
    t0 = time.time()
    while f <= last:
        path = os.path.join(raw, f"f{f:05d}.rgba")
        nxt = os.path.join(raw, f"f{f + 1:05d}.rgba")
        done = p.poll() is not None
        if not os.path.exists(path) or not (os.path.exists(nxt) or done):
            if done and not os.path.exists(path):
                break
            if suspended:
                ntdll.NtResumeProcess(ctypes.c_void_p(h))
                suspended = False
            time.sleep(0.002)
            continue
        waiting = sum(1 for n in os.listdir(raw) if n.endswith(".rgba"))
        maxwait = max(maxwait, waiting)
        if waiting > 40 and not suspended and not done:
            ntdll.NtSuspendProcess(ctypes.c_void_p(h))
            suspended = True
        elif waiting < 10 and suspended:
            ntdll.NtResumeProcess(ctypes.c_void_p(h))
            suspended = False
        if f >= first:
            d = open(path, "rb").read()
            w, hh = struct.unpack("<II", d[:8])
            if enc is None:
                enc = subprocess.Popen(["ffmpeg", "-hide_banner", "-loglevel", "warning", "-y", "-f", "rawvideo",
                                        "-pix_fmt", "rgba", "-s", f"{w}x{hh}", "-r", "60", "-i", "-",
                                        "-vf", "format=yuv420p", "-c:v", "h264_nvenc", "-preset", "p5", "-rc", "vbr",
                                        "-cq", "19", "-b:v", "0", out], stdin=subprocess.PIPE)
            enc.stdin.write(d[8:8 + w * hh * 4])
        os.remove(path)
        f += 1
    if suspended:
        ntdll.NtResumeProcess(ctypes.c_void_p(h))
    p.wait()
    for n in os.listdir(raw):
        if n.endswith(".rgba"):
            os.remove(os.path.join(raw, n))
    if enc:
        enc.stdin.close()
        enc.wait()
    print(f"frames {first}..{f - 1} encoded into {out}; most raw frames waiting {maxwait}; {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
