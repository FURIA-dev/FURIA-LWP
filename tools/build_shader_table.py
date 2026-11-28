# Build tools/shader_table.json: the shader objects (sho.py) the Fury menu
# background is seen to use, keyed by the sha256 of their ucode, with the
# 02.51 offsets for reference. No game bytes, so the table can be public;
# extract.py takes the objects from the user's own EBOOT.
#   python tools/build_shader_table.py <EBOOT.elf> <capture.rrc.gz> [port matches...]
# Capture: the programs of draws 1-31 (the background; 32+ are the UI),
# placed by voting over 16-byte chunks so the FP constants the game patches
# do not hide them. Port matches: match_port_shaders.py output of a menu run;
# only VPs/FPs not already in the capture are added, minus the UI's (those of
# capture draws 32+).
import hashlib, json, os, struct, sys
sys.path.insert(0, 'engine/ps3recomp/tools')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parse_rrc
import sho

elf = open(sys.argv[1], 'rb').read()
cmds, mm, md = parse_rrc.parse(sys.argv[2])
objs = sho.scan(elf)
by_ucode = {o['ucode']: o for o in objs}
by_prog = {o['program']: o for o in objs}


def mem(addr, loc, n):
    best = None
    for o, l, ds in mm.values():
        d = md.get(ds)
        if l == loc and d and o <= addr < o + len(d):
            b = d[addr - o: addr - o + n]
            if best is None or len(b) > len(best): best = b
    return best


def fp_size(b):
    # FP words are big-endian with swapped halves; a constant follows any
    # instruction whose source has type 2; word 0 bit 0 ends the program
    w = lambda i: ((struct.unpack_from('>I', b, i)[0] << 16) | (struct.unpack_from('>I', b, i)[0] >> 16)) & 0xFFFFFFFF
    off = 0
    while off + 16 <= len(b):
        ws = [w(off + 4 * k) for k in range(4)]
        off += 16
        if any((x & 3) == 2 for x in ws[1:]): off += 16
        if ws[0] & 1: return off
    return 0


def vp_size(b):
    for n in range(16, len(b) + 1, 16):
        if struct.unpack_from('>I', b, n - 4)[0] & 1: return n
    return 0


def place(code):
    votes = {}
    for k in range(0, len(code) - 15, 16):
        ch = code[k:k + 16]; i = elf.find(ch)
        while i >= 0:
            votes[i - k] = votes.get(i - k, 0) + 1; i = elf.find(ch, i + 1)
    if not votes: return None
    o = max(votes, key=votes.get)
    return o if votes[o] * 2 >= len(code) // 16 else None


def ucode_size(o):
    return o['instrs'] * 16 if o['kind'] == 'vp' else o['ucode_size']


def entry(o, **kw):
    u = elf[o['ucode']:o['ucode'] + ucode_size(o)]
    return dict(kind=o['kind'], sho=f"{o['offset']:08X}", ucode=f"{o['ucode']:08X}", ucode_size=len(u),
                ucode_sha256=hashlib.sha256(u).hexdigest(), **kw)


# capture: (kind, sho offset) -> draws
regs = {}; cur = 0; ni = False; draws = 0
vp_ucode = bytearray(512 * 16); vpw = 0; vp_start = 0
seen = {}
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
        code = mem(fp & ~3, (fp & 3) - 1, 8192); code = code[:fp_size(code)]
        # The trace repeats 12 words of draw 1's last VP upload packet (lines
        # 836-847 = 848-859), so its VP reads as 53 instructions; voting
        # places it all the same, and the object's own 50 are what the port
        # (running the game's FIFO) builds.
        b = bytes(vp_ucode[vp_start * 16:]); vcode = b[:vp_size(b)]
        for kind, c in (('fp', code), ('vp', vcode)):
            o = place(c)
            obj = by_ucode.get(o)
            if obj is None: sys.exit(f'draw {draws}: {kind} not in any shader object')
            seen.setdefault((kind, obj['offset']), []).append(draws)

programs = []
ui = set()
for (kind, s), ds in sorted(seen.items(), key=lambda kv: kv[1][0]):
    bg = [d for d in ds if d <= 31]
    if bg:
        programs.append(entry(next(o for o in objs if o['offset'] == s), source='capture', draws=bg))
    else:
        ui.add(s)
known = {p['sho'] for p in programs}

# port runs: pipe<N> vp <container> <size> fp <ucode> <size> ...
for path in sys.argv[3:]:
    for line in open(path):
        f = line.split()
        for kind, off in (('vp', f[2]), ('fp', f[5])):
            if not off.strip('-'): continue
            o = by_prog.get(int(off, 16)) if kind == 'vp' else by_ucode.get(int(off, 16))
            if o is None or o['offset'] in ui or f"{o['offset']:08X}" in known: continue
            programs.append(entry(o, source=os.path.basename(path), pipes=[f[0]]))
            known.add(f"{o['offset']:08X}")

out = {'eboot_sha256': hashlib.sha256(elf).hexdigest(), 'eboot_size': len(elf), 'sho_objects': len(objs),
       'programs': programs}
json.dump(out, open('tools/shader_table.json', 'w'), indent=1)
for p in programs:
    print(f"{p['kind'].upper()} sho {p['sho']} ucode {p['ucode']} {p['ucode_size']:5d} {p['source']} {p.get('draws', p.get('pipes'))}")
print(len(programs), 'programs ->', 'tools/shader_table.json')
