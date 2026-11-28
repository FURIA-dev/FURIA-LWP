#!/usr/bin/env python3
"""Hold OnEnable's start effect (the frontend's script slot) on one opcode after another in a
running RPCS3, and take one RPCS3 frame capture (Alt+C) per opcode.

    start_fx_hold.py <out_dir> <op[:seed]>... [--driver-log <path>] [--start-after <s>]
                     [--timeout <s>] [--rpcs3-log <path>]

The start effect: OnEnable puts one of the 3 scripts at 0x701504 into the frontend's slot
0x7A2D80+0x348 (word pointer; +0x34C the step timer); the frontend's frame runs it at 0x6B504
(func_00046000 with seed slot 1, 0x772190+0x304) on the display buffer. At boot it runs while
the backdrop loads (tools/band_record.py's log). Here, after the capture driver logs "menu" and
--start-after seconds, per opcode, every 20 ms:
- the backdrop's own slot held off: g+0x16E0 := 0x5FF108 (the ended script, word 0) and its next
  start time g+0x16E8 := 1e9, so the frame has no backdrop script draws;
- the frontend slot's step timer := -1000 (the runner never advances: no rand(), the step seed
  0x772190+0xA0 reloaded from slot 1's stored seed each frame), slot 1's seed := <seed> (default
  01cda8fa), the slot's pointer := the address of a word equal to <op> in one of the 3 start
  scripts (read from the game's memory; an opcode in none is refused).
After 1.5 s of holding, Alt+C; then waits (at most 60 s, Alt+C again every 10 s) for a new file
in RPCS3's captures folder (--captures, default $FURIA_REF/toolchain/rpcs3/captures; RPCS3
writes its log late and took one capture per boot here, so tools/start_fx_capture.ps1 boots once
per opcode) and logs its name with the opcode. After the last opcode the slot is left on the
ended script, timer 0. Writes guest memory only (these words); no file. Logs to stdout.
"""
import ctypes
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
from fx_hold import Guest, rpcs3_pids, menu_time, G_PTR, SCRIPT_ENDED  # noqa: E402
from band_record import alt_c  # noqa: E402

FE_SLOT = 0x7A2D80 + 0x348
SEED1 = 0x772190 + 0x304
STEP_SEED = 0x772190 + 0xA0
START_TABLE = 0x701504
T0 = time.perf_counter()


def log(m):
    print(f"{time.perf_counter() - T0:8.2f}s {m}", flush=True)


def captures(path):
    """The capture files in RPCS3's captures folder: {name: size}."""
    try:
        return {e.name: e.stat().st_size for e in os.scandir(path) if e.name.endswith(".rrc.gz")}
    except OSError:
        return {}


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        sys.exit(__doc__)
    out = a[0]
    rest = a[1:]
    opt = {}
    ops = []
    i = 0
    while i < len(rest):
        if rest[i].startswith("--"):
            opt[rest[i]] = rest[i + 1]; i += 2
        else:
            ops.append(rest[i]); i += 1
    driver_log = opt.get("--driver-log")
    start_after = float(opt.get("--start-after", "0"))
    timeout = float(opt.get("--timeout", "600"))
    caps_dir = opt.get("--captures")
    if caps_dir is None:
        if not os.environ.get("FURIA_REF"):
            sys.exit("set FURIA_REF to the FURIA recompilation tree (or pass --captures)")
        caps_dir = os.path.join(os.environ["FURIA_REF"], "toolchain", "rpcs3", "captures")
    os.makedirs(out, exist_ok=True)
    holds = []
    for s in ops:
        op, _, seed = s.partition(":")
        holds.append((int(op, 16), int(seed or "01cda8fa", 16)))

    pid = None
    while time.perf_counter() - T0 < timeout:
        p = rpcs3_pids()
        if len(p) == 1:
            pid = p[0]
            break
        time.sleep(0.2)
    if pid is None:
        sys.exit("no rpcs3.exe")
    g = Guest(pid)
    while not g.find_base():
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("guest memory not found")
        time.sleep(0.2)
    log(f"rpcs3 pid {pid}, guest base 0x{g.base:x}")
    t_menu = None
    while t_menu is None:
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit("no menu")
        t_menu = menu_time(driver_log) if driver_log else time.perf_counter()
        time.sleep(0.05)
    log(f"menu; holding in {start_after} s")
    while time.perf_counter() < t_menu + start_after:
        time.sleep(0.05)
    gg = g.u32(G_PTR)
    table = struct.unpack(">3I", g.read(START_TABLE, 12))
    scripts = []
    for p in table:
        w = []
        while len(w) < 64:
            x = g.u32(p + 4 * len(w))
            if x == 0:
                break
            w.append(x)
        scripts.append((p, w))
        log(f"start script at 0x{p:08x}: " + " ".join(f"{x:X}" for x in w))
    log(f"g 0x{gg:08x}; frontend slot before: ptr {g.u32(FE_SLOT):08x} timer "
        f"{struct.unpack('>f', g.read(FE_SLOT + 4, 4))[0]:g} seed1 {g.u32(SEED1):08x}")
    names0 = set(captures(caps_dir))
    HELD = struct.pack(">f", -1000.0)
    for op, seed in holds:
        addr = next((p + 4 * k for p, w in scripts for k, x in enumerate(w) if x == op), None)
        if addr is None:
            log(f"op {op:X}: in no start script; skipped")
            continue

        def hold():
            g.write(gg + 0x16E0, struct.pack(">I", SCRIPT_ENDED))
            g.write(gg + 0x16E8, struct.pack(">f", 1e9))
            g.write(FE_SLOT + 4, HELD)
            g.write(SEED1, struct.pack(">I", seed))
            g.write(FE_SLOT, struct.pack(">I", addr))

        t = time.perf_counter()
        while time.perf_counter() < t + 1.5:
            hold()
            time.sleep(0.02)
        log(f"op {op:X} seed {seed:08x}: slot ptr 0x{addr:08x}; read back: ptr {g.u32(FE_SLOT):08x} word "
            f"{g.u32(g.u32(FE_SLOT)):X} timer {struct.unpack('>f', g.read(FE_SLOT + 4, 4))[0]:g} seed1 "
            f"{g.u32(SEED1):08x} step seed {g.u32(STEP_SEED):08x} g+0x16E0 {g.u32(gg + 0x16E0):08x}")
        sent = 0
        got = None
        t = time.perf_counter()
        while got is None and time.perf_counter() < t + 60:
            if not g.alive():
                sys.exit("rpcs3 exited")
            hold()
            if sent == 0 or (time.perf_counter() - t > 10 * sent and sent < 4):
                sent += 1
                log(f"Alt+C ({sent}): {alt_c(pid)}")
            new = {k: v for k, v in captures(caps_dir).items() if k not in names0}
            if new:
                time.sleep(2.0)   # being written: wait for the sizes to settle
                again = captures(caps_dir)
                if all(again.get(k) == v for k, v in new.items()):
                    got = sorted(new)
                    names0 |= set(new)
            time.sleep(0.02)
        log(f"op {op:X} seed {seed:08x}: capture {got}")
        # hold a little longer: the capture is of a frame after the request
        t = time.perf_counter()
        while time.perf_counter() < t + 1.0:
            hold()
            time.sleep(0.02)
    g.write(FE_SLOT + 4, struct.pack(">f", 0.0))
    g.write(FE_SLOT, struct.pack(">I", SCRIPT_ENDED))
    log("done")


if __name__ == "__main__":
    main()
