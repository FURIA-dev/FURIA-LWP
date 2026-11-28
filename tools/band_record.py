#!/usr/bin/env python3
"""Record the Fury backdrop's band (draw 6) per frame with the game timer, from a running RPCS3
(read only), and the frontend's start-effect slot from boot.

    band_record.py <out_dir> [--seconds <s>] [--timeout <s>] [--capture-start]

The band (func_00044BD0, called by the render at 0xA9E24) is emitted into the GCM command buffer
as Begin(QUADS) (0x00041808, 8), then 8 vertices of SetVertexData2f (texture coordinate),
SetVertexData4f (colour), SetVertexData2f (position x, y), then End (0x00041808, 0). This finds
those 92 words in guest memory, then polls a window of the command buffer as fast as it can
(as tools/post_record.py does for draw 4). A block is taken when the same words appear at an
address in two consecutive polls after something else was there.

Every poll reads, just before and just after the window, the state (STATE bytes, big-endian):
  +0x00 the game timer object *(0x13748A8): +0x00..+0x28 (+0 byte fixed-dt flag, +4 fixed dt,
        +8 last time base, +0x10 u32 update counter, +0x18 f64 T, +0x20 f32 dt)
  +0x28 the main loop's 0x75D690 +0x00..+0x18 (+0 T at its last run, +8 the one before)
  +0x40 widget +0xAC (f32 sub-effect clock), u32 clip frame *(widget+0x1660)+8 (0 before the
        widget is found)
  +0x48 the frontend's slot 0x7A2D80+0x348: u32 word pointer, u32 its word, f32 step timer
        (+0x34C), u32 seed slot 1 (0x772494), u32 step seed 0x772190+0xA0, u32 the backdrop's
        g+0x16E0 pointer, u32 its word
  = 0x64 bytes.
From boot, before the command buffer is found, polls the state alone (the start effect runs
then: transitions of the slot's word are logged). --capture-start: when the slot's word turns
nonzero, Alt+C to RPCS3 (its frame capture), once.

Out: <out_dir>/band.bin: "BNDR0001", then per poll: u8 kind 0 (state poll: u64 t_ns, before,
after) ; and per taken block: u8 kind 1, u64 t_ns, u32 address, u32 index of the poll of the
first sighting, u32 index of the confirming poll, then the 92 words (big-endian). Polls are
numbered in file order (kind 0 records, from 0).
And band.log.
"""
import ctypes
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

from eq_guest import Guest, pids, G_PTR  # noqa: E402
from post_record import find_widget  # noqa: E402

T0 = time.perf_counter_ns()
LOGF = None
TIMER_PP = 0x13748A8
MAINLOOP = 0x75D690
FE_SLOT = 0x7A2D80 + 0x348
SEED1 = 0x772494
STEP_SEED = 0x772190 + 0xA0
STATE = 0x64
BEGIN = 0x00041808
NW = 92


def now():
    return time.perf_counter_ns() - T0


def log(m):
    line = f"{now() / 1e9:8.3f}s {m}"
    print(line, flush=True)
    if LOGF:
        LOGF.write(line + "\n")
        LOGF.flush()


def is_v2f(w):
    return (w & 0xFFFFFF87) == 0x00081880


def is_v4f(w):
    return (w & 0xFFFFFF0F) == 0x00101C00


ONE, MONE = 0x3F800000, 0xBF800000


def blocks_in(words):
    out = []
    n = len(words)
    for i in np.nonzero(words == BEGIN)[0]:
        i = int(i)
        if i + NW > n or words[i + 1] != 8 or words[i + 90] != BEGIN or words[i + 91] != 0:
            continue
        ok = True
        for k in range(8):
            b = i + 2 + 11 * k
            if not (is_v2f(int(words[b])) and is_v4f(int(words[b + 3])) and is_v2f(int(words[b + 8]))
                    and int(words[b + 9]) in (ONE, MONE)):
                ok = False
                break
        if ok:
            out.append(i)
    return out


def scan_blocks(g):
    found = []
    for a, b in g.regions(0x00010000, 0xC0000000):
        for c in range(a, b, 1 << 24):
            d = g.raw(g.base + c, min(1 << 24, b - c))
            if d is None:
                continue
            w = np.frombuffer(d, dtype=">u4")
            found += [(c + 4 * s, (a, b)) for s in blocks_in(w)]
    return found


def window_of(found):
    ra, rb = found[0][1]
    xs = [x for x, r in found if r == found[0][1]]
    return [max(ra, min(xs) - (1 << 20)) & ~0xF, min(rb, max(xs) + 4 * NW + (1 << 20)), ra, rb]


u32 = ctypes.windll.user32


def alt_c(pid):
    """Alt+C to RPCS3's main window (as tools/rpcs3_fx_capture.ps1 sends it)."""
    hwnds = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    def cb(h, _):
        p = ctypes.c_ulong()
        u32.GetWindowThreadProcessId(ctypes.c_void_p(h), ctypes.byref(p))
        if p.value == pid and u32.IsWindowVisible(ctypes.c_void_p(h)):
            n = ctypes.create_unicode_buffer(256)
            u32.GetWindowTextW(ctypes.c_void_p(h), n, 256)
            if "FPS" in n.value:
                hwnds.append(h)
        return True
    u32.EnumWindows(cb, None)
    if not hwnds:
        return False
    h = ctypes.c_void_p(hwnds[0])
    u32.keybd_event(0x12, 0, 0, None); u32.keybd_event(0x12, 0, 2, None)
    u32.SetForegroundWindow(h)
    time.sleep(0.03)
    u32.keybd_event(0x12, 0, 0, None); u32.keybd_event(0x43, 0, 0, None)
    time.sleep(0.04)
    u32.keybd_event(0x43, 0, 2, None); u32.keybd_event(0x12, 0, 2, None)
    return True


def main():
    global LOGF
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    out = a[0]
    flags = [x for x in a[1:] if x == "--capture-start"]
    rest = [x for x in a[1:] if x != "--capture-start"]
    opt = dict(zip(rest[0::2], rest[1::2]))
    seconds = float(opt.get("--seconds", "70"))
    timeout = float(opt.get("--timeout", "400"))
    capture_start = bool(flags)
    os.makedirs(out, exist_ok=True)
    LOGF = open(os.path.join(out, "band.log"), "w", encoding="utf-8")

    pid = None
    while now() < timeout * 1e9:
        p = pids("rpcs3.exe")
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one rpcs3.exe: {p}")
        time.sleep(0.05)
    if pid is None:
        sys.exit("no rpcs3.exe")
    g = Guest(pid)
    while not g.find_base():
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("guest memory not found")
        time.sleep(0.02)
    log(f"rpcs3 pid {pid}, guest base 0x{g.base:x}")

    widget = 0
    gg = 0
    zero = bytes(8)

    def state():
        tp = g.u32(TIMER_PP)
        tm = g.read(tp, 0x28) if tp else bytes(0x28)
        ml = g.read(MAINLOOP, 0x18)
        if widget:
            clip = g.u32(widget + 0x1660)
            wd = g.read(widget + 0xAC, 4) + (g.read(clip + 8, 4) if clip else bytes(4))
        else:
            wd = zero
        sp = g.u32(FE_SLOT)
        sw = g.u32(sp) if sp else 0
        rest = struct.pack(">II", sp, sw) + g.read(FE_SLOT + 4, 4) + g.read(SEED1, 4) + g.read(STEP_SEED, 4)
        bp = g.u32(gg + 0x16E0) if gg else 0
        bw = g.u32(bp) if bp else 0
        return tm + ml + wd + rest + struct.pack(">II", bp, bw)

    fo = open(os.path.join(out, "band.bin"), "wb")
    fo.write(b"BNDR0001")
    npoll = 0

    def put_state(t, b, af):
        nonlocal npoll
        fo.write(struct.pack("<BQ", 0, t) + b + af)
        npoll += 1
        return npoll - 1

    # From boot: the state alone, until the widget and the command buffer are found.
    last_word = None
    captured = False
    win = None
    t_scan = 0
    t_widget = 0
    while win is None:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("rpcs3 exited or timeout before the band was found")
        try:
            if not gg:
                gg = g.u32(G_PTR)
            b = state()
            af = state()
        except OSError:
            time.sleep(0.002)
            continue
        t = now()
        put_state(t, b, af)
        w = struct.unpack_from(">I", af, 0x4C)[0]
        if w != last_word:
            n = struct.unpack_from(">I", af, 0x10)[0]
            log(f"frontend slot: ptr {struct.unpack_from('>I', af, 0x48)[0]:08x} word {w:x} "
                f"timer {struct.unpack_from('>f', af, 0x50)[0]:g} seed1 {struct.unpack_from('>I', af, 0x54)[0]:08x}"
                f" (timer counter {n}, T {struct.unpack_from('>d', af, 0x18)[0]:.6f})")
            if w and capture_start and not captured:
                captured = alt_c(pid)
                log(f"Alt+C sent: {captured}")
            last_word = w
        if gg and not widget and t - t_widget > 2e9:
            t_widget = t
            widget = find_widget(g)
            if widget:
                log(f"g 0x{gg:08x}, widget 0x{widget:08x}")
        if widget and t - t_scan > 1e9:
            t_scan = t
            f = scan_blocks(g)
            log(f"scan: {len(f)} band blocks at {[hex(x) for x, _ in f[:8]]} ({(now() - t_scan) / 1e6:.0f} ms)")
            if f:
                win = window_of(f)
        time.sleep(0.0005)
    log(f"window 0x{win[0]:08x}..0x{win[1]:08x} in region 0x{win[2]:08x}..0x{win[3]:08x}")

    # Polled windows: the scan's (1 MB around the blocks) for the first 3 s of blocks, then
    # windows around the addresses blocks were seen at (clusters 1 MB apart, 128 KB margins):
    # the command buffer's band lands within a few hundred KB per buffer, so the polls get
    # several times faster (the frames' keys need at least two polls a frame).
    wins = [win[:2]]
    seen_addr = set()
    narrowed = False
    prev = {}
    pending = {}   # address -> (bytes, poll index of the first sighting)
    n_rec = 0
    t_first = None
    t_last_new = now()
    t_stat, polls_stat = now(), 0
    while True:
        t = now()
        if t > timeout * 1e9:
            log("timeout")
            break
        if t_first is not None and t > t_first + seconds * 1e9:
            log(f"{seconds} s of blocks: stop")
            break
        try:
            b = state()
            raws = [g.read(lo, hi - lo) for lo, hi in wins]
            af = state()
        except OSError:
            if not g.alive():
                log("rpcs3 exited")
                break
            time.sleep(0.001)
            continue
        t = now()
        p = put_state(t, b, af)
        polls_stat += 1
        w = struct.unpack_from(">I", af, 0x4C)[0]
        if w != last_word:
            log(f"frontend slot: word {w:x} (timer counter {struct.unpack_from('>I', af, 0x10)[0]})")
            last_word = w
        cur = {}
        fresh = {}
        for (lo, hi), raw in zip(wins, raws):
            words = np.frombuffer(raw, dtype=">u4")
            for s in blocks_in(words):
                addr = lo + 4 * s
                blk = raw[4 * s:4 * s + 4 * NW]
                cur[addr] = blk
                seen_addr.add(addr)
                q = pending.get(addr)
                if q is not None and q[0] == blk:
                    fo.write(struct.pack("<BQIII", 1, t, addr, q[1], p) + blk)
                    n_rec += 1
                    if t_first is None:
                        t_first = t
                        log(f"first block at 0x{addr:08x}; recording {seconds} s")
                    t_last_new = t
                elif p > 0 and prev.get(addr) != blk:
                    fresh[addr] = (blk, p)
        pending = fresh
        prev = cur
        if not narrowed and t_first is not None and t > t_first + 3e9 and seen_addr:
            xs = sorted(seen_addr)
            cl = [[xs[0], xs[0]]]
            for x in xs[1:]:
                if x - cl[-1][1] > (1 << 20): cl.append([x, x])
                else: cl[-1][1] = x
            wins = [[max(win[2], lo - (128 << 10)) & ~0xF, min(win[3], hi + 4 * NW + (128 << 10))] for lo, hi in cl]
            narrowed = True
            log("windows " + ", ".join(f"0x{lo:08x}..0x{hi:08x}" for lo, hi in wins))
        if t - t_last_new > 2e9 and t_first is not None:
            log("no new block for 2 s: rescanning")
            f = scan_blocks(g)
            if f:
                win = window_of(f)
                wins = [win[:2]]
                narrowed = False
                seen_addr = set()
                log(f"window 0x{win[0]:08x}..0x{win[1]:08x}")
            t_last_new = now()
        if t - t_stat > 10e9:
            log(f"{polls_stat / ((t - t_stat) / 1e9):.0f} polls/s, windows {sum(hi - lo for lo, hi in wins) >> 10} KB; {n_rec} blocks")
            t_stat, polls_stat = t, 0
        time.sleep(0.0002)
    fo.close()
    log(f"done: {npoll} polls, {n_rec} blocks")


if __name__ == "__main__":
    main()
