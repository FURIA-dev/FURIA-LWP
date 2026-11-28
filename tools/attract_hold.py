#!/usr/bin/env python3
"""Keep a running RPCS3's Main Menu from launching the attract demo, by data alone.

    attract_hold.py [--timeout <s>]

The reference's RPCS3 patch "Attract demo: never (24 h idle)" (patches/imported_patch.yml,
not enabled there) is one data word: the menu idle time before Demo Launch, f32 at 0x73E118
(read only by func_00173DE0, lfs f0,0x6D0(r2) with its TOC 0x73DA48), 60.0 -> 86400.0. This
writes 86400.0 (0x47A8C000) there as soon as the word reads 60.0 (0x42700000, the EBOOT's
value: proof the data is loaded), then again every 50 ms until the RPCS3 process exits, and
logs what it read back before each write (counts every 10 s). That one word is the only
guest memory it writes. The patch file and patch_config.yml are not touched. Logs to stdout.
"""
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
from fx_hold import Guest, rpcs3_pids  # noqa: E402

ADDR = 0x73E118
ORIG, HELD = 0x42700000, 0x47A8C000
T0 = time.perf_counter()


def log(m):
    print(f"{time.perf_counter() - T0:8.2f}s {m}", flush=True)


def main():
    opt = dict(zip(sys.argv[1::2], sys.argv[2::2]))
    timeout = float(opt.get("--timeout", "600"))
    pid = None
    while time.perf_counter() - T0 < timeout:
        p = rpcs3_pids()
        if len(p) == 1:
            pid = p[0]
            break
        if len(p) > 1:
            sys.exit(f"more than one rpcs3.exe: {p}")
        time.sleep(0.1)
    if pid is None:
        sys.exit("no rpcs3.exe")
    g = Guest(pid)
    while not g.find_base():
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("guest memory not found")
        time.sleep(0.05)
    log(f"rpcs3 pid {pid}, guest base 0x{g.base:x}")
    seen = {}
    while True:
        if not g.alive():
            sys.exit("rpcs3 exited before the word loaded")
        try:
            v = g.u32(ADDR)
        except OSError:
            v = None
        seen[v] = seen.get(v, 0) + 1
        if v == ORIG:
            break
        time.sleep(0.005)
    log("before the first write: " + ", ".join(f"{'unreadable' if k is None else f'{k:08x}'}: {n}"
                                               for k, n in seen.items()))
    writes, seen, t_last = 0, {}, time.perf_counter()
    while g.alive():
        try:
            v = g.u32(ADDR)
            seen[v] = seen.get(v, 0) + 1
            if v != HELD:
                g.write(ADDR, struct.pack(">I", HELD))
                writes += 1
        except OSError as e:
            if not g.alive():
                break
            log(f"error: {e}")
        if time.perf_counter() - t_last > 10:
            log(f"0x{ADDR:08x} read back (value: count): " + ", ".join(f"{k:08x}: {n}" for k, n in seen.items())
                + f"; writes so far {writes}")
            seen, t_last = {}, time.perf_counter()
        time.sleep(0.05)
    log(f"rpcs3 exited; {writes} writes")


if __name__ == "__main__":
    main()
