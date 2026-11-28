"""Read-only access to a running RPCS3's guest memory (shared by eq_record.py, eq_scan.py).

Guest address A is host base + A (base found by the EBOOT's ELF header at base + 0x10000),
big-endian, as in fx_hold.py. The process is opened with QUERY_INFORMATION | VM_READ only:
nothing here can write game memory.
"""
import ctypes
import ctypes.wintypes as wt
import struct
import subprocess

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
k32.GetExitCodeProcess.argtypes = [wt.HANDLE, ctypes.POINTER(wt.DWORD)]


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_uint64), ("AllocationBase", ctypes.c_uint64),
                ("AllocationProtect", wt.DWORD), ("PartitionId", wt.WORD), ("_a", wt.WORD),
                ("RegionSize", ctypes.c_uint64), ("State", wt.DWORD), ("Protect", wt.DWORD),
                ("Type", wt.DWORD), ("_b", wt.DWORD)]


k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t

STILL_ACTIVE = 259
TOC = 0x727408                 # the main module's TOC
G_PTR = TOC - 0x51DC           # 0x72222C: g, the backdrop's globals (g+0x490 damp, g+0x1770 mean)
SOUND_PTR = 0x73732C - 0x66BC  # 0x730C70: the sound object (GetBandLevel 0x30FBBC, TOC 0x73732C)
WIDGET_VTABLE = 0x00702E78     # BackgroundAnimFury


def pids(image="rpcs3.exe"):
    out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {image}", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True).stdout
    return [int(f[1]) for f in (l.split('","') for l in out.splitlines()) if len(f) > 1]


def rpcs3_pids():
    return pids("rpcs3.exe")


def port_base_from_log(path):
    """The reference port (WipEoutHD.exe, ps3recomp) prints "[vm] guest memory at <hex>" at boot
    (runtime/memory/vm.h vm_init): one 4 GB reservation, 4 GB aligned, guest A at base + A,
    big-endian. None until the line is there."""
    try:
        with open(path, "rb") as f:
            for line in f:
                if line.startswith(b"[vm] guest memory at "):
                    return int(line.split()[-1], 16)
    except OSError:
        pass
    return None


class Guest:
    def __init__(self, pid):
        self.h = k32.OpenProcess(0x0400 | 0x0010, False, pid)   # QUERY_INFORMATION | VM_READ
        if not self.h:
            raise OSError(f"OpenProcess({pid}) failed: {ctypes.get_last_error()}")
        self.base = None
        self._bufs = {}

    def alive(self):
        c = wt.DWORD()
        return bool(k32.GetExitCodeProcess(self.h, ctypes.byref(c))) and c.value == STILL_ACTIVE

    def raw(self, host, n):
        buf = self._bufs.get(n)
        if buf is None:
            buf = self._bufs[n] = ctypes.create_string_buffer(n)
        got = ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.h, ctypes.c_void_p(host), buf, n, ctypes.byref(got)) or got.value != n:
            return None
        return buf.raw

    def find_base(self):
        for b in (0x300000000, 0x200000000, 0x100000000):
            if self.raw(b + 0x10000, 4) == b"\x7fELF":
                self.base = b
                return True
        return False

    def read(self, addr, n):
        b = self.raw(self.base + addr, n)
        if b is None:
            raise OSError(f"cannot read guest 0x{addr:08x}+{n}: {ctypes.get_last_error()}")
        return b

    def u32(self, addr):
        return struct.unpack(">I", self.read(addr, 4))[0]

    def f32(self, addr):
        return struct.unpack(">f", self.read(addr, 4))[0]

    def regions(self, lo, hi):
        """Committed, readable guest ranges [a, b) within [lo, hi)."""
        out, a = [], self.base + lo
        m = MBI()
        while a < self.base + hi:
            if not k32.VirtualQueryEx(self.h, ctypes.c_void_p(a), ctypes.byref(m), ctypes.sizeof(m)):
                break
            start, size = m.BaseAddress, m.RegionSize
            readable = m.State == 0x1000 and (m.Protect & 0xEE) and not (m.Protect & 0x100)  # COMMIT, R*, not GUARD
            if readable:
                s, e = max(start, self.base + lo), min(start + size, self.base + hi)
                if e > s:
                    if out and out[-1][1] == s - self.base:
                        out[-1][1] = e - self.base
                    else:
                        out.append([s - self.base, e - self.base])
            a = start + size
        return out
