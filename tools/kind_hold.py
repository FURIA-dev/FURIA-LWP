#!/usr/bin/env python3
"""Hold the menu backdrop's PickPath on one path kind in a running RPCS3, by
data alone (the RPCS3 patches "Menu background: morph / dynamic paths" are
code patches, enabled only through the reference's patch_config.yml, which we
do not edit).

    kind_hold.py morph|dynamic|static [--path <i>] [--timeout <s>]

PickPath (0xA2F24) reads its forced kind from g+0x448 (0xA3168: lwz r29,
0x448(r24), r24 = g = *(u32*)(TOC - 0x51DC), TOC 0x727408): <= 0 rolls
rand() % 3, 1 morph, 2 dynamic, else static (the patches load the constant
instead). This writes 1, 2 or 3 there every 20 ms from the moment g is valid
(before the menu, so the first PickPath after it already obeys) until the
RPCS3 process exits, and logs what it read back before each write (counts
every 2 s). With --path, g+0x444 := <i> too: PickPath's forced path index
(0xA3010: >= 0 skips the roll and the history; 0xA351C morph, 0xA3488
dynamic, else static, the index clamped to the kind's paths), e.g. morph 0
(mode 9), morph 6 (mode 11). Unlike the patches, nothing else is pinned: no fixed rand seed,
the equaliser live, the update's wall-clock dt; so a capture made under it
proves the frame's structure and programs at a path of that kind, not the
logic's constants. Process memory only, no file; guest addressing as
fx_hold.py's (host base + guest address, big-endian). Logs to stdout.
"""
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fx_hold import G_PTR, Guest, rpcs3_pids  # noqa: E402

KINDS = {'morph': 1, 'dynamic': 2, 'static': 3}
T0 = time.perf_counter()


def log(m):
    print(f"{time.perf_counter() - T0:8.2f}s {m}", flush=True)


def main():
    a = sys.argv[1:]
    if not a or a[0] not in KINDS:
        sys.exit(__doc__)
    kind = KINDS[a[0]]
    opt = dict(zip(a[1::2], a[2::2]))
    timeout = float(opt.get('--timeout', '240'))
    path = int(opt['--path']) if '--path' in opt else None
    pid = None
    while time.perf_counter() - T0 < timeout:
        p = rpcs3_pids()
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one rpcs3.exe: {p}")
        time.sleep(0.2)
    if pid is None:
        sys.exit("no rpcs3.exe")
    g = Guest(pid)
    log(f"rpcs3 pid {pid}")
    while not g.find_base():
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("guest memory not found")
        time.sleep(0.2)
    log(f"guest base 0x{g.base:x}")
    gptr = 0
    while not gptr:
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("g never valid")
        try:
            gptr = g.u32(G_PTR)
        except OSError:
            gptr = 0
        time.sleep(0.02)
    log(f"g = *(0x{G_PTR:08x}) = 0x{gptr:08x}; g+0x444 = {struct.unpack('>i', g.read(gptr + 0x444, 4))[0]}, "
        f"g+0x448 = {g.u32(gptr + 0x448)}; holding 0x448 at {kind} ({a[0]})"
        + (f", 0x444 at {path}" if path is not None else ""))
    seen, held, t_last = {}, 0, time.perf_counter()
    word = struct.pack(">I", kind)
    while g.alive():
        try:
            v = (struct.unpack('>i', g.read(gptr + 0x444, 4))[0], g.u32(gptr + 0x448))
            seen[v] = seen.get(v, 0) + 1
            if path is not None:
                g.write(gptr + 0x444, struct.pack(">i", path))
            g.write(gptr + 0x448, word)
            held += 1
        except OSError as e:
            if not g.alive():
                break
            log(f"error: {e}")
        if time.perf_counter() - t_last > 2:
            log(f"held {held} writes; (g+0x444, g+0x448) read before each write: " + ", ".join(f"{k}: {n}" for k, n in sorted(seen.items())))
            seen, t_last = {}, time.perf_counter()
        time.sleep(0.02)
    log(f"rpcs3 exited; {held} writes")


if __name__ == "__main__":
    main()
