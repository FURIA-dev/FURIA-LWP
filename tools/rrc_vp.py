# Draw N's VP (from TRANSFORM_PROGRAM_START) and VP constants of an RPCS3
# capture, without RPCS3's tail re-emits (rrc_stream.py):
#   python tools/rrc_vp.py <capture.rrc.gz> <out ucode.bin> [draw]
import os, sys, struct
sys.path.insert(0, 'engine/ps3recomp/tools')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parse_rrc
from rrc_stream import tail_reemits
cmds, mm, md = parse_rrc.parse(sys.argv[1])
drop = tail_reemits(cmds)[0]
cmds = [c for i, c in enumerate(cmds) if i not in drop]
want = int(sys.argv[3]) if len(sys.argv) > 3 else 1
ucode = bytearray(1024 * 16); vpw = 0; consts = {}; cl = 0; cw = 0
cur = 0; ni = False; draws = 0; start = 0
for cmd, val, ms in cmds:
    if cmd == 0:
        reg = cur
        if not ni: cur += 1
    else:
        reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
    m = reg << 2
    if m == 0x1E9C: vpw = val * 16
    elif 0x0B80 <= m < 0x0C00: ucode[vpw:vpw+4] = struct.pack('<I', val); vpw += 4
    elif m == 0x1EFC: cl = val
    # word i of the 0x1F00 window is lane i%4 of c[load + i/4], from the
    # method offset (a packet may start past 0x1F00), and the load index
    # does not advance (as the port's rsx_dispatch and RPCS3)
    elif 0x1F00 <= m < 0x1F80:
        consts[(cl + (m - 0x1F00) // 16) * 4 + ((m - 0x1F00) // 4) % 4] = val
    elif m == 0x1EA0: start = val
    elif m == 0x1808 and val:
        draws += 1
        if draws == want: break
open(sys.argv[2], 'wb').write(bytes(ucode[start*16:]))
print("start", start)
f = lambda v: struct.unpack('<f', struct.pack('<I', v))[0]
for i in sorted({k // 4 for k in consts}):
    print(f"c[{i}] = (" + ", ".join(f"{f(consts.get(i*4+j, 0)):g}" for j in range(4)) + ")")
