#!/usr/bin/env python3
"""Record a process's main window from the screen (Desktop Duplication, ffmpeg ddagrab).

    win_capture.py <image.exe> <out.mp4> <seconds> [--wait <s>] [--cq <n>]

Finds the visible top-level window of the one running <image.exe> with the largest client area
(waits up to --wait s, default 60), takes its client rectangle in physical pixels, and checks
that the window is in front there: WindowFromPoint at a 5x5 grid of the rectangle must give
that window (or a child) everywhere; it reports what covers it otherwise and records anyway
(the caller judges). Then records <seconds> s at 60 fps with ffmpeg ddagrab (the rectangle,
offset on output 0), h264_nvenc constant quality --cq (default 19), and prints the wall-clock
(time.time()) of the start and the end. Reads only; writes <out.mp4> and <out>.log.
"""
import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from eq_guest import pids  # noqa: E402

u32 = ctypes.WinDLL("user32", use_last_error=True)
u32.SetProcessDpiAwarenessContext.argtypes = [ctypes.c_void_p]
u32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))   # per-monitor v2: physical pixels
WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
u32.WindowFromPoint.argtypes = [wt.POINT]
u32.WindowFromPoint.restype = wt.HWND
u32.GetAncestor.restype = wt.HWND
u32.GetForegroundWindow.restype = wt.HWND


def windows_of(pid):
    out = []

    def cb(h, _):
        p = wt.DWORD()
        u32.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and u32.IsWindowVisible(h):
            r = wt.RECT()
            u32.GetClientRect(h, ctypes.byref(r))
            pt = wt.POINT(0, 0)
            u32.ClientToScreen(h, ctypes.byref(pt))
            out.append((r.right * r.bottom, h, pt.x, pt.y, r.right, r.bottom))
        return True
    u32.EnumWindows(WNDENUMPROC(cb), 0)
    return sorted(out, reverse=True)


def title(h):
    b = ctypes.create_unicode_buffer(256)
    u32.GetWindowTextW(h, b, 256)
    return b.value


def main():
    a = sys.argv[1:]
    if len(a) < 3:
        sys.exit(__doc__)
    image, out, secs = a[0], a[1], float(a[2])
    opt = dict(zip(a[3::2], a[4::2]))
    wait, cq = float(opt.get("--wait", "60")), opt.get("--cq", "19")
    logf = open(out + ".log", "w", encoding="utf-8")

    def log(m):
        print(m, flush=True)
        logf.write(m + "\n")
        logf.flush()

    t0 = time.time()
    w = None
    while time.time() - t0 < wait:
        p = pids(image)
        if len(p) == 1:
            ws = windows_of(p[0])
            if ws and ws[0][0] > 0:
                w = ws[0]
                break
        time.sleep(0.5)
    if not w:
        sys.exit(f"no window of {image}")
    _, h, x, y, cw, ch = w
    log(f"window 0x{h:x} '{title(h)}': client {cw}x{ch} at ({x}, {y}); foreground 0x{u32.GetForegroundWindow() or 0:x}")
    covered = []
    for i in range(5):
        for j in range(5):
            pt = wt.POINT(x + (2 * i + 1) * cw // 10, y + (2 * j + 1) * ch // 10)
            hw = u32.WindowFromPoint(pt)
            top = u32.GetAncestor(hw, 2) if hw else None   # GA_ROOT
            if top != h:
                covered.append((pt.x, pt.y, f"0x{top or 0:x} '{title(top) if top else ''}'"))
    log("in front at all 25 points" if not covered else f"COVERED at {len(covered)} of 25 points: {covered[:5]}")
    # ddagrab wants even sizes and the rectangle inside the output.
    cw -= cw % 2
    ch -= ch % 2
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "warning", "-y", "-filter_complex",
           f"ddagrab=output_idx=0:framerate=60:draw_mouse=0:offset_x={x}:offset_y={y}:video_size={cw}x{ch},"
           "hwdownload,format=bgra,format=yuv420p",
           "-t", str(secs), "-c:v", "h264_nvenc", "-preset", "p5", "-rc", "vbr", "-cq", cq, "-b:v", "0",
           "-r", "60", out]
    log(" ".join(cmd))
    ts = time.time()
    rc = subprocess.run(cmd).returncode
    log(f"ffmpeg exit {rc}; wall clock start {ts:.3f} end {time.time():.3f}")


if __name__ == "__main__":
    main()
