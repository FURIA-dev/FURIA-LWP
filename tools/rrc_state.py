# Per draw of an RPCS3 capture: blend colour, texture filters and the
# fragment program's ucode words (with its inline constants), for diffing
# against the port's draws.txt / RSX_ENGINE_SHADER_DUMP.
#   python rrc_state.py <capture.rrc.gz> <first draw> <last draw>
import sys, struct
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
cmds, mm, md = parse_rrc.parse(sys.argv[1])
lo, hi = int(sys.argv[2]), int(sys.argv[3])
regs = {}
def mem(addr, loc, n):
    best = None
    for o, l, ds in mm.values():
        d = md.get(ds)
        if l == loc and d and o <= addr < o + len(d):
            b = d[addr - o: addr - o + n]
            if best is None or len(b) > len(best): best = b
    return best
cur = 0; ni = False; draws = 0
for cmd, val, ms in cmds:
    if cmd == 0:
        reg = cur
        if not ni: cur += 1
    else:
        reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
    m = reg << 2
    regs[m] = val
    if m == 0x1808 and val:
        draws += 1
        if draws < lo: continue
        if draws > hi: break
        fp = regs.get(0x08E4, 0); loc = (fp & 3) - 1; off = fp & ~3
        print(f'draw{draws:03d} fp {fp:08X} blendcolor {regs.get(0x031C,0):08X}/{regs.get(0x037C,0):08X} '
              f'sfac {regs.get(0x0314,0):08X} dfac {regs.get(0x0318,0):08X} packer {regs.get(0x1FEC,0):08X} ctl {regs.get(0x1D60,0):08X} rt {regs.get(0x0210,0):08X} clip {regs.get(0x0200,0)>>16}x{regs.get(0x0204,0)>>16}')
        for u in range(4):
            if regs.get(0x1A0C + u * 0x20, 0) & 0x80000000:
                print(f'   t{u} off {regs.get(0x1A00+u*0x20,0):08X} filter {regs.get(0x1A14+u*0x20,0):08X} '
                      f'addr {regs.get(0x1A08+u*0x20,0):08X}')
        code = mem(off, loc, 256)
        if code:
            words = struct.unpack('<%dI' % (len(code) // 4), code[:len(code) // 4 * 4])
            # an RSX FP word is two byte-swapped halves; print as stored
            print('   fp', ' '.join(f'{w:08X}' for w in words[:40]))
