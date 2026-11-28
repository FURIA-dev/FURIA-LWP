#!/usr/bin/env python3
"""Hold the menu backdrop's sub-effect script on one opcode in a running RPCS3.

    fx_hold.py <op> [--driver-log <path>] [--start-after <s>] [--script <i>]
               [--timeout <s>] [--seed <hex>]

Waits for rpcs3.exe and the game's backdrop state, then, ``--start-after``
seconds after the capture driver logs "menu" (or after start without
``--driver-log``) and not before the backdrop has started a script itself:
- overwrites the words of sub-effect script <i> (default 6, 0x73CF34) in place
  with <op>, keeping the terminating 0, and reads them back;
- every 20 ms writes that script's address into g+0x16E0, the running
  script's current-word pointer (g = *(u32*)(TOC - 0x51DC), TOC 0x727408), so
  the script never reaches its 0 (docs/background_logic.md "Sub-effect
  scripts").
With ``--seed``, every 20 ms before the pointer, also:
- the step timer g+0x16E4 (float) := -1000, so the runner (0x4659C) never
  advances: no rand(), and each frame it reloads the step seed 0x772190+0xA0
  from slot 0's stored seed 0x772190+0x300 (0x465F8-0x46604; the backdrop
  passes slot 0, 0xAA014);
- that slot := <seed>.
It logs what it reads back before each write: the timer, the slot and 0xA0
(the seed, or seed + 0xF9 once func_000449BC has run on it: opcodes 0D-20).
Runs until the RPCS3 process exits. Process memory only, no file. Guest
address A is host base + A (base found by the EBOOT's ELF header at
base + 0x10000), big-endian. Logs to stdout.
"""
import ctypes
import ctypes.wintypes as wt
import struct
import subprocess
import sys
import time

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
k32.WriteProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                   ctypes.POINTER(ctypes.c_size_t)]
k32.GetExitCodeProcess.argtypes = [wt.HANDLE, ctypes.POINTER(wt.DWORD)]

TOC = 0x727408
G_PTR = TOC - 0x51DC          # 0x72222C
SCRIPT_TABLE = 0x7014E8       # 7 script pointers
SCRIPT_LO, SCRIPT_HI = 0x73CD80, 0x73D000
SCRIPT_ENDED = 0x5FF108
FX_STATE = 0x772190           # toc[-0x6f68]: +0xA0 the step seed, +0x300 slot 0's stored seed
STEP_SEED, SLOT0_SEED = FX_STATE + 0xA0, FX_STATE + 0x300
HELD_TIMER = struct.pack(">f", -1000.0)
STILL_ACTIVE = 259

T0 = time.perf_counter()


def log(m):
    print(f"{time.perf_counter() - T0:8.2f}s {m}", flush=True)


def rpcs3_pids():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq rpcs3.exe", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True).stdout
    return [int(f[1]) for f in (l.split('","') for l in out.splitlines()) if len(f) > 1]


class Guest:
    def __init__(self, pid):
        # QUERY_INFORMATION | VM_READ | VM_WRITE | VM_OPERATION
        self.h = k32.OpenProcess(0x0400 | 0x0010 | 0x0020 | 0x0008, False, pid)
        if not self.h:
            raise OSError(f"OpenProcess({pid}) failed: {ctypes.get_last_error()}")
        self.base = None

    def alive(self):
        c = wt.DWORD()
        return k32.GetExitCodeProcess(self.h, ctypes.byref(c)) and c.value == STILL_ACTIVE

    def _raw(self, host, n):
        buf = ctypes.create_string_buffer(n)
        got = ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.h, ctypes.c_void_p(host), buf, n, ctypes.byref(got)) or got.value != n:
            return None
        return buf.raw

    def find_base(self):
        for b in (0x300000000, 0x200000000, 0x100000000):
            if self._raw(b + 0x10000, 4) == b"\x7fELF":
                self.base = b
                return True
        return False

    def read(self, addr, n):
        b = self._raw(self.base + addr, n)
        if b is None:
            raise OSError(f"cannot read guest 0x{addr:08x}+{n}: {ctypes.get_last_error()}")
        return b

    def u32(self, addr):
        return struct.unpack(">I", self.read(addr, 4))[0]

    def write(self, addr, data):
        got = ctypes.c_size_t()
        if not k32.WriteProcessMemory(self.h, ctypes.c_void_p(self.base + addr), data, len(data),
                                      ctypes.byref(got)) or got.value != len(data):
            raise OSError(f"cannot write guest 0x{addr:08x}+{len(data)}: {ctypes.get_last_error()}")


def menu_time(path):
    try:
        for line in open(path, encoding="utf-8", errors="replace"):
            if line.split()[1:] == ["menu"]:
                return time.perf_counter()
    except OSError:
        pass
    return None


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    op = int(a[0], 16)
    opt = dict(zip(a[1::2], a[2::2]))
    driver_log = opt.get("--driver-log")
    start_after = float(opt.get("--start-after", "0"))
    which = int(opt.get("--script", "6"))
    timeout = float(opt.get("--timeout", "240"))
    seed = int(opt["--seed"], 16) if "--seed" in opt else None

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

    # Wait for the game state: g, then a valid script pointer at g+0x16E0.
    gptr, cur = 0, 0
    while True:
        if not g.alive() or time.perf_counter() - T0 > timeout:
            sys.exit(f"backdrop state never valid (g 0x{gptr:08x}, g+0x16E0 0x{cur:08x})")
        try:
            gptr = g.u32(G_PTR)
            cur = g.u32(gptr + 0x16E0) if gptr else 0
        except OSError:
            gptr, cur = 0, 0
        if gptr and (SCRIPT_LO <= cur < SCRIPT_HI or cur == SCRIPT_ENDED):
            break
        time.sleep(0.1)
    log(f"g = *(0x{G_PTR:08x}) = 0x{gptr:08x}; g+0x16E0 = 0x{cur:08x}")
    table = struct.unpack(">7I", g.read(SCRIPT_TABLE, 28))
    log("script table " + " ".join(f"{t:08x}" for t in table))
    script = table[which]
    words = []
    while len(words) < 64:
        w = g.u32(script + 4 * len(words))
        if w == 0:
            break
        words.append(w)
    log(f"script {which} at 0x{script:08x}: {len(words)} words: " + " ".join(f"{w:X}" for w in words))
    if not (SCRIPT_LO <= script < SCRIPT_HI) or not words or len(words) >= 64:
        sys.exit("script table does not look right")

    # Before holding: watch the natural pointer, until the start time.
    seen = {}
    if driver_log:
        t_menu = None
        while t_menu is None:
            if not g.alive():
                sys.exit("rpcs3 exited before the menu")
            t_menu = menu_time(driver_log)
            c = g.u32(gptr + 0x16E0)
            seen[c] = seen.get(c, 0) + 1
            time.sleep(0.02)
        log(f"driver: menu; holding in {start_after} s")
    else:
        t_menu = time.perf_counter()
    # Hold only once the backdrop has started a script of its own (proof it
    # runs: before the menu the pointer sits on the ended script 0x5FF108).
    natural = None
    while natural is None or time.perf_counter() < t_menu + start_after:
        if not g.alive():
            sys.exit("rpcs3 exited before holding")
        c = g.u32(gptr + 0x16E0)
        seen[c] = seen.get(c, 0) + 1
        if natural is None and SCRIPT_LO <= c < SCRIPT_HI:
            natural = time.perf_counter()
            log(f"first script of the game's own: pointer 0x{c:08x}, {natural - t_menu:.2f} s after the menu")
        time.sleep(0.02)
    log("pointer before holding (value: samples): "
        + ", ".join(f"{k:08x}: {v}" for k, v in sorted(seen.items())))

    g.write(script, struct.pack(f">{len(words)}I", *([op] * len(words))))
    back = struct.unpack(f">{len(words) + 1}I", g.read(script, 4 * (len(words) + 1)))
    log(f"wrote op {op:X} x{len(words)}; read back: " + " ".join(f"{w:X}" for w in back))
    if back != tuple([op] * len(words) + [0]):
        sys.exit("read-back differs")

    if seed is not None:
        log(f"holding seed {seed:08x}: timer g+0x16E4 = -1000, slot 0x{SLOT0_SEED:08x} = seed; "
            f"before: timer {struct.unpack('>f', g.read(gptr + 0x16E4, 4))[0]:g}, slot {g.u32(SLOT0_SEED):08x}, "
            f"0xA0 {g.u32(STEP_SEED):08x}")
    held, offsets, t_last = 0, {}, time.perf_counter()
    seen_seed = {}
    while g.alive():
        try:
            if seed is not None:
                t = struct.unpack(">f", g.read(gptr + 0x16E4, 4))[0]
                k = (f"timer {'held' if -1000 <= t < -900 else f'{t:g}'}", f"slot {g.u32(SLOT0_SEED):08x}",
                     f"0xA0 {g.u32(STEP_SEED):08x}")
                seen_seed[k] = seen_seed.get(k, 0) + 1
                g.write(gptr + 0x16E4, HELD_TIMER)
                g.write(SLOT0_SEED, struct.pack(">I", seed))
            c = g.u32(gptr + 0x16E0)
            offsets[c - script] = offsets.get(c - script, 0) + 1
            g.write(gptr + 0x16E0, struct.pack(">I", script))
            held += 1
        except OSError as e:
            if not g.alive():
                break
            log(f"error: {e}")
        if time.perf_counter() - t_last > 2:
            log(f"held {held} writes; pointer offsets seen before each write: "
                + ", ".join(f"{k:+d}: {v}" for k, v in sorted(offsets.items())))
            if seed is not None:
                log("  read back before each write: " + "; ".join(f"{', '.join(k)}: {v}" for k, v in sorted(seen_seed.items())))
            offsets, seen_seed, t_last = {}, {}, time.perf_counter()
        time.sleep(0.02)
    log(f"rpcs3 exited; {held} writes")


if __name__ == "__main__":
    main()
