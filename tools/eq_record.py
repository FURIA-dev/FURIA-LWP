#!/usr/bin/env python3
"""Record the Fury menu backdrop's 16 equaliser bands from a running RPCS3 (read only).

    eq_record.py <out_dir> [--seconds <s>] [--timeout <s>] [--cands <json>] [--snap-every <s>]
                 [--port-log <port.log>]

Waits for rpcs3.exe and its guest memory (or, with --port-log, for the reference port
WipEoutHD.exe, its guest base taken from the "[vm] guest memory at" line of that log), then polls as fast as it can (sleeping 0.3 ms
between samples; the log gives the achieved rate and the longest gap) until <s> seconds
after the music starts (default 150), RPCS3 exits, or --timeout (default 600) since start.
It never writes game memory (the process is opened VM_READ only).

What one sample reads (each item one ReadProcessMemory call; the frame's final state is
taken, so a call that races the game's update shows up as a second state in the same frame):
- the sound object s = *(0x730C70) (GetBandLevel 0x30FBBC: band i = f32 s+0x24+4i, i <= 15),
  0x1060 bytes: +0x24 the 16 normalised bands, +0x64 the 32-band array, +0x490 the 32-band
  ring index, +0x614/+0x618 the record pointers, +0xE2C floors, +0xE6C peaks (Update 0x3131B0);
- the 16 band records: band b's raw magnitude = f32 at *(s+0x614+4(b>>3)) + 48(b&7) (+0),
  two calls of 8 x 48 bytes;
- the widget (vtable 0x702E78, found by a scan of guest memory once it exists) +0xA0..+0x220:
  +0xAC the clock (+= dt each Update 0xA35B0: the frame signal), +0x194 bands, +0x1D4 peaks;
- g = *(0x72222C): +0x480..+0x4A0 (damp +0x490), +0x1760..+0x1780 (+0x1770 the peaks' mean);
- with --cands, once that file exists (eq_scan.py writes it): its addresses, at most every 5 ms.

Out (all little-endian headers, guest bytes as read, big-endian):
- events.bin: "EQEV0001", then one 280-byte record per sample whose bands, magnitudes, ring
  index or widget clock/bands/peaks differ from the previous sample:
    u64 t_ns (perf_counter since start), u32 sample index, u32 flags (1: widget known),
    64 B s+0x24..+0x64, 64 B magnitudes (16 BE f32), 4 B s+0x490, 4 B widget +0xAC,
    128 B widget +0x194..+0x214.
- frames.bin: "EQFR0001", then one 1040-byte record per widget frame (a value of +0xAC),
  written when the clock changes, from the last sample with the old value:
    u64 t_first_ns, u64 t_last_ns, u32 samples, u32 distinct widget states seen,
    384 B widget +0xA0..+0x220, 256 B s+0x0..+0x100, 128 B s+0xE2C..+0xEAC, 4 B s+0x490,
    4 B s+0x105C, 32 B g+0x480..+0x4A0, 32 B g+0x1760..+0x1780, 64 B magnitudes,
    112 B: the render's outputs (zero in runs before 11-26's run3, or while the clip pointer is 0):
      16 B clip+0x20..+0x30 (clip = *(widget+0x1660); +0x24 = pointSize x size, 0xA7DFC),
      80 B clip+0xD0..+0x120 (+0x110 = particleColour = colour x brightness x musicPulse x res,
      0xA7E14, the vector RadioHead2_Update copies to c[467]), 8 B g+0x50C..+0x514 (Music Pulse
      Base, Factor as the render stored them, 0xA65FC), 4 B at 0x7A7C24 (its byte 0: the
      30 fps switch the render tests at 0xA6598), 4 B zero.
- snaps.bin: "EQSN0001", every --snap-every s (default 1): u64 t_ns, u32 widget address,
  u32 s, 0x1800 B widget, 0x1060 B sound object, 768 B records.
- cands.bin: "EQCA0001", u32 n, n x u32 addresses, then records u64 t_ns + n x 4 B.
- record.log: what was found, rates, gaps.
"""
import json
import os
import struct
import sys
import time

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

from eq_guest import Guest, pids, port_base_from_log, G_PTR, SOUND_PTR, WIDGET_VTABLE  # noqa: E402

T0 = time.perf_counter_ns()
W_LO, W_HI = 0xA0, 0x220
S_SIZE = 0x1060
EV = struct.Struct("<QII")
FR = struct.Struct("<QQII")
LOGF = None


def now():
    return time.perf_counter_ns() - T0


def log(m):
    line = f"{now() / 1e9:8.3f}s {m}"
    print(line, flush=True)
    if LOGF:
        LOGF.write(line + "\n")
        LOGF.flush()


def find_widgets(g):
    """Guest addresses holding the widget's vtable word whose +0xAC clock is a float."""
    hits = []
    # RPCS3's heap: 0x3xxxxxxx; the port's: 0x1xxxxxxx (widget 0x13874EB0, BOOT.md).
    for lo, hi in ((0x30000000, 0x40000000), (0x10000000, 0x20000000), (0x00010000, 0x10000000),
                   (0x20000000, 0x30000000)):
        for a, b in g.regions(lo, hi):
            for c in range(a, b, 1 << 24):
                n = min(1 << 24, b - c)
                d = g.raw(g.base + c, n)
                if d is None:
                    continue
                w = np.frombuffer(d, dtype=">u4")
                for i in np.nonzero(w == WIDGET_VTABLE)[0]:
                    hits.append(c + 4 * int(i))
        if hits:
            break
    return hits


def main():
    global LOGF
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    out = a[0]
    opt = dict(zip(a[1::2], a[2::2]))
    seconds = float(opt.get("--seconds", "150"))
    timeout = float(opt.get("--timeout", "600"))
    cands_path = opt.get("--cands")
    snap_every = float(opt.get("--snap-every", "1"))
    os.makedirs(out, exist_ok=True)
    LOGF = open(os.path.join(out, "record.log"), "w", encoding="utf-8")

    port_log = opt.get("--port-log")
    image = "WipEoutHD.exe" if port_log else "rpcs3.exe"
    pid = None
    while now() < timeout * 1e9:
        p = pids(image)
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one {image}: {p}")
        time.sleep(0.2)
    if pid is None:
        sys.exit(f"no {image}")
    g = Guest(pid)
    log(f"{image} pid {pid}")
    while True:
        if port_log:
            g.base = port_base_from_log(port_log)
            ok = g.base is not None and g.raw(g.base + SOUND_PTR, 4) is not None
        else:
            ok = g.find_base()
        if ok:
            break
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("guest memory not found")
        time.sleep(0.2)
    log(f"guest base 0x{g.base:x}" + (f" (from {port_log})" if port_log else ""))

    # The sound object and g: wait until both pointers are set and the record pointers are.
    while True:
        if not g.alive() or now() > timeout * 1e9:
            sys.exit("sound object never valid")
        try:
            s, gg = g.u32(SOUND_PTR), g.u32(G_PTR)
            r0, r1 = (g.u32(s + 0x614), g.u32(s + 0x618)) if s else (0, 0)
        except OSError:
            s = gg = r0 = r1 = 0
        if s and gg and r0 and r1:
            break
        time.sleep(0.05)
    log(f"sound object s = *(0x{SOUND_PTR:08x}) = 0x{s:08x}; g = *(0x{G_PTR:08x}) = 0x{gg:08x}; "
        f"records 0x{r0:08x} 0x{r1:08x}; speaker mode s+0xE8 = {g.read(s + 0xE8, 1)[0]}")
    log(f"g+0x490 damp = {g.f32(gg + 0x490)!r}; toc[-0x5228] (0x{0x727408 - 0x5228:08x}) = "
        f"{g.f32(0x727408 - 0x5228)!r}")

    fev = open(os.path.join(out, "events.bin"), "wb")
    fev.write(b"EQEV0001")
    ffr = open(os.path.join(out, "frames.bin"), "wb")
    ffr.write(b"EQFR0001")
    fsn = open(os.path.join(out, "snaps.bin"), "wb")
    fsn.write(b"EQSN0001")
    fca = None
    cand_ranges, cand_n, t_cand = None, 0, 0
    t_cand_poll = 0

    widget, t_wscan = 0, -10**12
    t_music = None
    n_samples, n_events, n_frames, n_err = 0, 0, 0, 0
    prev_key, prev_wkey = None, None
    fr_clock, fr_first, fr_last, fr_n, fr_states, fr_blob = None, 0, 0, 0, set(), None
    max_gap, t_prev, gaps_over_2ms = 0, None, 0
    t_snap = 0
    t_stat, n_stat = now(), 0
    zero_w = bytes(W_HI - W_LO)

    while True:
        t = now()
        if t > timeout * 1e9:
            log("timeout")
            break
        if t_music is not None and t > t_music + seconds * 1e9:
            log(f"{seconds} s after the music started: stop")
            break
        try:
            sb = g.read(s, S_SIZE)
            r0, r1 = struct.unpack(">II", sb[0x614:0x61C])
            rec = g.read(r0, 384) + g.read(r1, 384)
            wb = g.read(widget + W_LO, W_HI - W_LO) if widget else zero_w
            gb = g.read(gg + 0x480, 0x20) + g.read(gg + 0x1760, 0x20)
            clip = g.u32(widget + 0x1660) if widget else 0
            rb = (g.read(clip + 0x20, 0x10) + g.read(clip + 0xD0, 0x50) + g.read(gg + 0x50C, 8)
                  + g.read(0x7A7C24, 4) + bytes(4)) if clip else bytes(112)
        except OSError as e:
            n_err += 1
            if not g.alive():
                log(f"{image} exited")
                break
            if n_err < 20:
                log(f"read error: {e}")
            time.sleep(0.001)
            continue
        t = now()
        n_samples += 1
        n_stat += 1
        if t_prev is not None:
            gap = t - t_prev
            max_gap = max(max_gap, gap)
            gaps_over_2ms += gap > 2_000_000
        t_prev = t
        mags = b"".join(rec[48 * b: 48 * b + 4] for b in range(16))
        key = sb[0x24:0x64] + mags + sb[0x490:0x494] + wb[0xAC - W_LO:0xB0 - W_LO] + wb[0x194 - W_LO:0x214 - W_LO]
        if key != prev_key:
            fev.write(EV.pack(t, n_samples, 1 if widget else 0) + key)
            n_events += 1
            prev_key = key
        if t_music is None and any(v != 0.0 for v in struct.unpack(">16f", mags)):
            t_music = t
            log(f"music: first nonzero band magnitude (event {n_events}); recording {seconds} s from here")

        if widget:
            clock = wb[0xAC - W_LO:0xB0 - W_LO]
            if clock != fr_clock:
                if fr_clock is not None:
                    ffr.write(FR.pack(fr_first, fr_last, fr_n, len(fr_states)) + fr_blob)
                    n_frames += 1
                fr_clock, fr_first, fr_n, fr_states = clock, t, 0, set()
            fr_last = t
            fr_n += 1
            wkey = wb[0x194 - W_LO:0x214 - W_LO]
            fr_states.add(wkey)
            fr_blob = (wb + sb[0:0x100] + sb[0xE2C:0xEAC] + sb[0x490:0x494] + sb[0x105C:0x1060] + gb + mags
                       + rb)

        if not widget and t - t_wscan > 5e9:
            t_wscan = t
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
            log(f"widget scan: vtable 0x{WIDGET_VTABLE:08x} at {[hex(h) for h in hits]}, clock advancing at "
                f"{[hex(h) for h in live]} ({(now() - t) / 1e6:.0f} ms)")
            if len(live) == 1:
                widget = live[0]
                log(f"widget 0x{widget:08x}")
            elif len(live) > 1:
                log("more than one live widget: none taken")

        if cands_path and cand_ranges is None and t - t_cand_poll > 1e9:
            t_cand_poll = t
            if os.path.exists(cands_path):
                try:
                    addrs = sorted(set(json.load(open(cands_path))["addresses"]))
                except (ValueError, KeyError, OSError):
                    addrs = None
                if addrs:
                    cand_ranges, lo = [], None
                    for ad in addrs:
                        if lo is None or ad - hi > 256 or ad + 4 - lo > 4096:
                            if lo is not None:
                                cand_ranges.append((lo, hi))
                            lo = ad
                        hi = ad + 4
                    cand_ranges.append((lo, hi))
                    cand_idx = []
                    for ad in addrs:
                        for k, (l, h) in enumerate(cand_ranges):
                            if l <= ad < h:
                                cand_idx.append((k, ad - l))
                                break
                    cand_n = len(addrs)
                    fca = open(os.path.join(out, "cands.bin"), "wb")
                    fca.write(b"EQCA0001" + struct.pack("<I", cand_n) + struct.pack(f"<{cand_n}I", *addrs))
                    log(f"candidates: {cand_n} addresses in {len(cand_ranges)} reads")
        if cand_ranges and t - t_cand > 5e6:
            t_cand = t
            try:
                blobs = [g.read(l, h - l) for l, h in cand_ranges]
                fca.write(struct.pack("<Q", now()) + b"".join(blobs[k][o:o + 4] for k, o in cand_idx))
            except OSError:
                pass

        if widget and t - t_snap > snap_every * 1e9:
            t_snap = t
            try:
                fsn.write(struct.pack("<QII", t, widget, s) + g.read(widget, 0x1800) + g.read(s, S_SIZE) + rec)
            except OSError:
                pass

        if t - t_stat > 10e9:
            log(f"{n_stat / ((t - t_stat) / 1e9):.0f} samples/s; {n_events} events, {n_frames} frames; "
                f"max gap {max_gap / 1e6:.2f} ms, gaps > 2 ms: {gaps_over_2ms}")
            t_stat, n_stat = t, 0
        time.sleep(0.0003)

    if fr_clock is not None and fr_blob is not None:
        ffr.write(FR.pack(fr_first, fr_last, fr_n, len(fr_states)) + fr_blob)
        n_frames += 1
    for f in (fev, ffr, fsn, fca):
        if f:
            f.close()
    log(f"done: {n_samples} samples, {n_events} events, {n_frames} frames, {n_err} read errors; "
        f"max gap {max_gap / 1e6:.2f} ms, gaps > 2 ms: {gaps_over_2ms}")


if __name__ == "__main__":
    main()
