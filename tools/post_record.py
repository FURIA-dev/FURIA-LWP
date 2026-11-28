#!/usr/bin/env python3
"""Record the Fury backdrop's glow and wave as the game draws them, from a running RPCS3 (read only).

    post_record.py <out_dir> [--seconds <s>] [--timeout <s>]

The render (0xA64BC) emits draw 3's blend colour (cellGcmSetBlendColor 0x460778, method 0x31C)
and draw 4's 16 vertices (SetVertexData2f 0x461690: per vertex the texture coordinate, then the
position, each "header (count 2, method 0x1880 + 8 index), x, y") straight into the GCM command
buffer in guest memory. This finds that buffer by draw 4's first vertex (u 0.003 = 0x3B449BA6,
x -1), then polls a window of it as fast as it can. A block is taken when the same 96 words
appear at an address in two consecutive polls after something else was there (written between
the poll before and the first of the two; the second rules out a block caught mid-write).

With each block it keeps the game's state read just before and just after the window read
(the block's render had then run: it stores m before it emits the block):
- g+0x1770 (m; g = *(0x72222C) = 0xA80090),
- the widget +0xA0..+0x220 (+0xAC its clock, +0x194 bands, +0x1D4 peaks), its +0x244 cloud
  object and that object's +0x10..+0x28 (the box), the clip *(widget+0x1660) +0x00..+0xD0
  (+0x8 the frame counter, +0x50 view x model, +0x90 projection, as columns) (after only).
The blend colour is the nearest method-0x31C command before the block (searched 16 KB back).

Out: <out_dir>/post.bin: "PSTR0001", then 1420-byte records, little-endian header:
  u64 t_ns (perf_counter since start), u32 block address, u32 blend colour (0xFFFFFFFF: none
  found), i32 its distance before the block in words, u32 polls between the two sightings
  (always 1 here), then guest bytes (big-endian) as read:
  before: 4 B m, 384 B widget +0xA0..+0x220;
  after:  4 B m, 384 B widget +0xA0..+0x220, 4 B cloud object, 24 B box, 208 B clip +0..+0xD0;
  384 B the block (96 words).
And post.log: what was found, rates, windows.
"""
import os
import struct
import sys
import time

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

from eq_guest import Guest, pids, G_PTR, WIDGET_VTABLE  # noqa: E402

T0 = time.perf_counter_ns()
LOGF = None
U0 = 0x3B449BA6       # draw 4's first texture coordinate u, 0.003 (g+0x504)
MINUS1 = 0xBF800000
W_LO, W_HI = 0xA0, 0x220
HDR = struct.Struct("<QIIiI")


def now():
    return time.perf_counter_ns() - T0


def log(m):
    line = f"{now() / 1e9:8.3f}s {m}"
    print(line, flush=True)
    if LOGF:
        LOGF.write(line + "\n")
        LOGF.flush()


def is_v2f(w):
    """A SetVertexData2f header: count 2, method 0x1880 + 8 index (index < 16)."""
    return (w & 0xFFFFFF87) == 0x00081880


def blocks_in(words):
    """Word indices of draw 4's vertex blocks (16 x 6 words) in a big-endian word array."""
    out = []
    n = len(words)
    for i in np.nonzero(words == U0)[0]:
        s = int(i) - 1
        if s < 0 or s + 96 > n:
            continue
        b = words[s:s + 96]
        if not (b[4] == MINUS1 and all(is_v2f(int(b[6 * k])) and is_v2f(int(b[6 * k + 3])) for k in range(16))):
            continue
        out.append(s)
    return out


def blend_before(words, s, back=4096):
    """The nearest method-0x31C command header before word s: (colour, distance) or (None, 0)."""
    lo = max(0, s - back)
    seg = words[lo:s]
    hits = np.nonzero(((seg & 0xE003FFFC) == 0x0000031C) & (((seg >> 18) & 0x7FF) >= 1))[0]
    if len(hits) == 0:
        return None, 0
    k = int(hits[-1])
    if lo + k + 1 >= s:
        return None, 0
    return int(seg[k + 1]), s - (lo + k)


def find_widget(g):
    hits = []
    for lo, hi in ((0x30000000, 0x40000000), (0x10000000, 0x20000000), (0x00010000, 0x10000000)):
        for a, b in g.regions(lo, hi):
            for c in range(a, b, 1 << 24):
                d = g.raw(g.base + c, min(1 << 24, b - c))
                if d is None:
                    continue
                w = np.frombuffer(d, dtype=">u4")
                hits += [c + 4 * int(i) for i in np.nonzero(w == WIDGET_VTABLE)[0]]
        if hits:
            break
    live = []
    for h in hits:
        try:
            c0 = g.f32(h + 0xAC)
            time.sleep(0.05)
            c1 = g.f32(h + 0xAC)
        except OSError:
            continue
        if c1 > c0 and c1 - c0 < 1.0:
            live.append(h)
    return live[0] if len(live) == 1 else 0


def scan_blocks(g):
    """Every draw-4 block in committed guest memory below 0xC0000000: [(address, region)]."""
    found = []
    for a, b in g.regions(0x00010000, 0xC0000000):
        for c in range(a, b, 1 << 24):
            n = min(1 << 24, b - c)
            d = g.raw(g.base + c, n)
            if d is None:
                continue
            w = np.frombuffer(d, dtype=">u4")
            found += [(c + 4 * s, (a, b)) for s in blocks_in(w)]
    return found


def window_of(found):
    """The poll window: the blocks of the first one's region, 1 MB either side, within it."""
    ra, rb = found[0][1]
    xs = [x for x, r in found if r == found[0][1]]
    return [max(ra, min(xs) - (1 << 20)) & ~0xF, min(rb, max(xs) + 384 + (1 << 20)), ra, rb]


def main():
    global LOGF
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    out = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    seconds = float(opt.get("--seconds", "100"))
    timeout = float(opt.get("--timeout", "600"))
    os.makedirs(out, exist_ok=True)
    LOGF = open(os.path.join(out, "post.log"), "w", encoding="utf-8")

    pid = None
    while now() < timeout * 1e9:
        p = pids("rpcs3.exe")
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one rpcs3.exe: {p}")
        time.sleep(0.2)
    if pid is None:
        sys.exit("no rpcs3.exe")
    g = Guest(pid)
    while not g.find_base():
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("guest memory not found")
        time.sleep(0.2)
    log(f"rpcs3 pid {pid}, guest base 0x{g.base:x}")
    gg = 0
    while not gg:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("g never set")
        try:
            gg = g.u32(G_PTR)
        except OSError:
            gg = 0
        time.sleep(0.1)
    widget = 0
    while not widget:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("no live widget")
        widget = find_widget(g)
        if not widget:
            time.sleep(2.0)
    log(f"g 0x{gg:08x}, widget 0x{widget:08x}")

    def state(full):
        m = g.read(gg + 0x1770, 4)
        wb = g.read(widget + W_LO, W_HI - W_LO)
        if not full:
            return m + wb
        obj = g.u32(widget + 0x244)
        box = g.read(obj + 0x10, 24) if obj else bytes(24)
        clip = g.u32(widget + 0x1660)
        cb = g.read(clip, 0xD0) if clip else bytes(0xD0)
        return m + wb + struct.pack(">I", obj) + box + cb

    # Find the command buffer: blocks seen over a few scans.
    win = None
    t_scan = 0
    while win is None:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("no draw-4 block found")
        if now() - t_scan < 0.5e9:
            time.sleep(0.05)
            continue
        t_scan = now()
        f = scan_blocks(g)
        log(f"scan: {len(f)} blocks at {[hex(x) for x, _ in f[:12]]} ({(now() - t_scan) / 1e6:.0f} ms)")
        if f:
            win = window_of(f)
    log(f"window 0x{win[0]:08x}..0x{win[1]:08x} in region 0x{win[2]:08x}..0x{win[3]:08x}")

    fo = open(os.path.join(out, "post.bin"), "wb")
    fo.write(b"PSTR0001")
    prev = {}        # address -> block bytes of the last poll
    pending = {}     # address -> (bytes, blend, dist, before, after, t) first sighting, awaiting the repeat
    n_rec = n_polls = 0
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
            before = state(False)
            raw = g.read(win[0], win[1] - win[0])
            after = state(True)
        except OSError:
            if not g.alive():
                log("rpcs3 exited")
                break
            time.sleep(0.001)
            continue
        t = now()
        n_polls += 1
        polls_stat += 1
        words = np.frombuffer(raw, dtype=">u4")
        cur = {}
        fresh = {}
        for s in blocks_in(words):
            addr = win[0] + 4 * s
            blk = raw[4 * s:4 * s + 384]
            cur[addr] = blk
            p = pending.get(addr)
            if p is not None and p[0] == blk:
                # the same words twice in a row: taken, with the first sighting's state
                colour, dist = p[1], p[2]
                fo.write(HDR.pack(p[5], addr, 0xFFFFFFFF if colour is None else colour, dist, 1) + p[3] + p[4] + blk)
                n_rec += 1
                if t_first is None:
                    t_first = t
                    log(f"first block at 0x{addr:08x}; recording {seconds} s")
                t_last_new = t
            elif n_polls > 1 and prev.get(addr) != blk:
                # new here since the last poll: a sighting, to be repeated
                colour, dist = blend_before(words, s)
                fresh[addr] = (blk, colour, dist, before, after, t)
            # extend the window near its edges
            if addr - win[0] < (64 << 10) and win[0] > win[2]:
                win[0] = max(win[2], win[0] - (512 << 10)) & ~0xF
                log(f"window extended down to 0x{win[0]:08x}")
            if win[1] - (addr + 384) < (64 << 10) and win[1] < win[3]:
                win[1] = min(win[3], win[1] + (512 << 10))
                log(f"window extended up to 0x{win[1]:08x}")
        # sightings live one poll: taken above, or dropped (caught mid-write, overwritten)
        pending = fresh
        prev = cur
        if t - t_last_new > 2e9 and t_first is not None:
            log("no new block for 2 s: rescanning")
            f = scan_blocks(g)
            if f:
                win = window_of(f)
                log(f"window 0x{win[0]:08x}..0x{win[1]:08x}")
            t_last_new = now()
        if t - t_stat > 10e9:
            log(f"{polls_stat / ((t - t_stat) / 1e9):.0f} polls/s, window {(win[1] - win[0]) >> 10} KB; {n_rec} blocks")
            t_stat, polls_stat = t, 0
        time.sleep(0.0002)
    fo.close()
    log(f"done: {n_polls} polls, {n_rec} blocks")


if __name__ == "__main__":
    main()
