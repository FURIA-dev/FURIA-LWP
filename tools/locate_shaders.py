# For every program an RPCS3 capture uses, find its bytes in the decrypted
# EBOOT and print a manifest (ELF offset, size, sha256 of the EBOOT copy),
# so the programs can be pulled from a user's own EBOOT instead of shipped.
#   python locate_shaders.py <capture.rrc.gz> <EBOOT.elf>
import sys, struct, hashlib
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
cmds, mm, md = parse_rrc.parse(sys.argv[1])
elf = open(sys.argv[2], 'rb').read()

def mem(addr, loc, n):
    best = None
    for o, l, ds in mm.values():
        d = md.get(ds)
        if l == loc and d and o <= addr < o + len(d):
            b = d[addr - o: addr - o + n]
            if best is None or len(b) > len(best): best = b
    return best

def fp_word(b, i):
    be = struct.unpack_from('>I', b, i)[0]
    return ((be << 16) | (be >> 16)) & 0xFFFFFFFF

def fp_size(b):
    off = 0
    while off + 16 <= len(b):
        w = [fp_word(b, off + 4 * k) for k in range(4)]
        off += 16
        if any((x & 3) == 2 for x in w[1:]): off += 16
        if w[0] & 1: return off
    return 0

def where(code):
    o = elf.find(code[:32])
    return o

regs = {}; cur = 0; ni = False; draws = 0
fps = {}; vp_ucode = bytearray(512 * 16); vpw = 0; vps = {}; vp_start = 0
for cmd, val, ms in cmds:
    if cmd == 0:
        reg = cur
        if not ni: cur += 1
    else:
        reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
    m = reg << 2
    regs[m] = val
    if m == 0x1E9C: vpw = val * 16
    elif 0x0B80 <= m < 0x0C00: vp_ucode[vpw:vpw + 4] = struct.pack('>I', val); vpw += 4
    elif m == 0x1EA0: vp_start = val
    if m == 0x1808 and val:
        draws += 1
        fp = regs.get(0x08E4, 0)
        fps.setdefault(fp, []).append(draws)
        # VP: ucode words from vp_start until the end bit (word3 bit 0)
        n = 0; b = bytes(vp_ucode[vp_start * 16:])
        while n * 16 + 16 <= len(b):
            n += 1
            if struct.unpack_from('>I', b, n * 16 - 4)[0] & 1: break
        vps.setdefault(b[:n * 16], []).append(draws)

print(f'# {draws} draws. EBOOT sha256 {hashlib.sha256(elf).hexdigest()}')
print('# kind  elf_offset  size  sha256(first 16 hex)  draws (capture)  note')
for fp, ds in sorted(fps.items()):
    loc = (fp & 3) - 1; code = mem(fp & ~3, loc, 8192)
    if not code: print(f'fp {fp:08X} not in capture'); continue
    n = fp_size(code); code = code[:n]
    o = where(code)
    if o < 0: print(f'FP  --------  {n:5d}  rsx {fp:08X} NOT FOUND  draws {ds}'); continue
    same = elf[o:o + n] == code
    note = 'identical' if same else f'{sum(a != b for a, b in zip(elf[o:o+n], code))} bytes differ (inline constants patched at run time)'
    print(f'FP  {o:08X}  {n:5d}  {hashlib.sha256(elf[o:o+n]).hexdigest()[:16]}  rsx {fp:08X}  draws {ds[:6]}{"..." if len(ds) > 6 else ""}  {note}')
for code, ds in vps.items():
    o = where(code)
    st = f'{o:08X}' if o >= 0 else 'NOT FOUND'
    same = o >= 0 and elf[o:o + len(code)] == code
    print(f'VP  {st}  {len(code):5d}  {hashlib.sha256(code).hexdigest()[:16]}  draws {ds[:6]}{"..." if len(ds) > 6 else ""}  {"identical" if same else ""}')
