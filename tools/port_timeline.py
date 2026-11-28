#!/usr/bin/env python3
"""Record the Fury backdrop's state per frame from the running reference port (read only), for
comparing rates over time with the wallpaper (tools/timeline_compare.py).

    port_timeline.py <out_dir> --port-log <port.log> [--seconds <s>] [--timeout <s>]

Waits for WipEoutHD.exe, takes the guest base from the port log's "[vm] guest memory at" line
(as eq_record.py --port-log), finds the widget (vtable 0x702E78, clock +0xAC advancing), then
polls as fast as it can until <s> seconds after the widget was found (default 240), the port
exits, or --timeout. The process is opened VM_READ only (eq_guest.Guest): nothing is written.

One sample reads (each one ReadProcessMemory call):
  widget +0xA0..+0x260   (+0xAC clock, +0xCC the path object PickPath returned, +0xD0..+0xEC
                          the history, +0xF0 its count, +0xF8 the pick counter, +0x194 bands,
                          +0x1D4 peaks, +0x214 the cloud table, +0x244 / +0x248 the clouds)
  widget +0x1660..+0x16A0 (+0x1660 the clip pointer, +0x1664.. the OnEnable pulse)
  clip +0x00..+0x20      ([0] type, [8] frame, [0x10] duration, [0x14] fps, [0x18] frames)
  clip +0x110..+0x120    (particleColour, 0xA7E14)
  g +0x16E0..+0x16F0     (the script word pointer, step timer, next start)
  g +0x1770              (m)
  g +0x44C, 0x75EC70     (bytes: either set stops the clip frame, 0xA37E0 / 0xA3828)
  *(g+0x16E0)            (the script's current word)
  0x771EC0+0x19C..+0x1BC (the exposure's adapted values per viewport, .bss)
A frame is a value of the widget clock; the last sample with that value is kept (it follows
that frame's render, which stores m and the colour after the update).

Out: <out_dir>/timeline.bin: "PTLN0001", then 0x2A0-byte records: u64 t_first_ns, u64 t_last_ns
(perf_counter since start), u32 samples, u32 pad, then the guest bytes above in that order
(big-endian), zero-padded to the record size. And timeline.log; clouds.txt: each cloud object
seen, its box (+0x10..+0x28).
"""
import os
import struct
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from eq_guest import Guest, pids, port_base_from_log, G_PTR, WIDGET_VTABLE  # noqa: E402
from eq_record import find_widgets  # noqa: E402

T0 = time.perf_counter_ns()
REC = 0x2A0
HDR = struct.Struct("<QQII")
EXPO = 0x771EC0 + 0x19C
LOGF = None


def now():
    return time.perf_counter_ns() - T0


def log(m):
    line = f"{now() / 1e9:8.3f}s {m}"
    print(line, flush=True)
    if LOGF:
        LOGF.write(line + "\n")
        LOGF.flush()


def main():
    global LOGF
    a = sys.argv[1:]
    if not a or "--port-log" not in a:
        sys.exit(__doc__)
    out = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    seconds = float(opt.get("--seconds", "240"))
    timeout = float(opt.get("--timeout", "900"))
    port_log = opt["--port-log"]
    os.makedirs(out, exist_ok=True)
    LOGF = open(os.path.join(out, "timeline.log"), "w", encoding="utf-8")

    pid = None
    while now() < timeout * 1e9:
        p = pids("WipEoutHD.exe")
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one WipEoutHD.exe: {p}")
        time.sleep(0.2)
    if pid is None:
        sys.exit("no WipEoutHD.exe")
    g = Guest(pid)
    log(f"WipEoutHD.exe pid {pid}")
    while True:
        g.base = port_base_from_log(port_log)
        if g.base is not None and g.raw(g.base + G_PTR, 4) is not None:
            break
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("guest memory not found")
        time.sleep(0.2)
    log(f"guest base 0x{g.base:x}")

    gg = 0
    while not gg:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("g never valid")
        try:
            gg = g.u32(G_PTR)
        except OSError:
            gg = 0
        time.sleep(0.05)
    log(f"g = 0x{gg:08x}")

    widget = 0
    while not widget:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("no widget")
        hits = find_widgets(g)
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
        log(f"widget scan: {[hex(h) for h in hits]}, live {[hex(h) for h in live]}")
        if len(live) == 1:
            widget = live[0]
        else:
            time.sleep(2)
    log(f"widget 0x{widget:08x}; recording {seconds} s")

    f = open(os.path.join(out, "timeline.bin"), "wb")
    f.write(b"PTLN0001")
    clouds = {}
    t_start = now()
    fr_clock, fr_first, fr_last, fr_n, fr_blob = None, 0, 0, 0, None
    n_frames, n_samples, n_err, max_gap, t_prev = 0, 0, 0, 0, None
    t_stat = now()
    while True:
        t = now()
        if t > t_start + seconds * 1e9 or t > timeout * 1e9:
            break
        try:
            wb = g.read(widget + 0xA0, 0x1C0)
            wc = g.read(widget + 0x1660, 0x40)
            clip = struct.unpack(">I", wc[0:4])[0]
            cb = (g.read(clip, 0x20) + g.read(clip + 0x110, 0x10)) if clip else bytes(0x30)
            gb = g.read(gg + 0x16E0, 0x10) + g.read(gg + 0x1770, 4) + g.read(gg + 0x44C, 4) + g.read(0x75EC70, 4)
            sp = struct.unpack(">I", gb[0:4])[0]
            sw = g.read(sp, 4) if sp else bytes(4)
            eb = g.read(EXPO, 0x20)
        except OSError as e:
            n_err += 1
            if not g.alive():
                log("port exited")
                break
            if n_err < 20:
                log(f"read error: {e}")
            time.sleep(0.001)
            continue
        t = now()
        n_samples += 1
        if t_prev is not None:
            max_gap = max(max_gap, t - t_prev)
        t_prev = t
        for off in (0x244, 0x248):
            ptr = struct.unpack(">I", wb[off - 0xA0:off - 0xA0 + 4])[0]
            if ptr and ptr not in clouds:
                try:
                    clouds[ptr] = struct.unpack(">6f", g.read(ptr + 0x10, 24))
                except OSError:
                    clouds[ptr] = None
                log(f"cloud 0x{ptr:08x} box {clouds[ptr]}")
        clock = wb[0xAC - 0xA0:0xB0 - 0xA0]
        if clock != fr_clock:
            if fr_clock is not None:
                f.write((HDR.pack(fr_first, fr_last, fr_n, 0) + fr_blob).ljust(REC, b"\0"))
                n_frames += 1
            fr_clock, fr_first, fr_n = clock, t, 0
        fr_last = t
        fr_n += 1
        fr_blob = wb + wc + cb + gb + sw + eb
        if t - t_stat > 10e9:
            log(f"{n_frames} frames, {n_samples} samples, max gap {max_gap / 1e6:.2f} ms")
            t_stat, max_gap = t, 0
        time.sleep(0.0003)
    if fr_blob is not None:
        f.write((HDR.pack(fr_first, fr_last, fr_n, 0) + fr_blob).ljust(REC, b"\0"))
        n_frames += 1
    f.close()
    with open(os.path.join(out, "clouds.txt"), "w", encoding="utf-8") as c:
        for ptr, box in clouds.items():
            c.write(f"0x{ptr:08x} {' '.join(repr(v) for v in box) if box else '-'}\n")
    log(f"done: {n_frames} frames, {n_samples} samples, {n_err} read errors")


if __name__ == "__main__":
    main()
