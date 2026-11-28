import sys, struct
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
cmds, mm, md = parse_rrc.parse(sys.argv[1])
blocks = [(off, loc, ds, md.get(ds)) for i, (off, loc, ds) in mm.items()]
def find(addr, loc, n):
    for off, l, ds, data in blocks:
        if l == loc and data and off <= addr and addr + n <= off + len(data):
            return data[addr - off: addr - off + n], off, len(data)
    return None, None, None
for off, l, ds, data in sorted(blocks):
    if data and (off <= 0x02B20100 < off+len(data) or off <= 0x068EBC80 < off+len(data)):
        print(f"block off={off:08X} loc={l} len={len(data):X}")
h = lambda b: struct.unpack('>e', b)[0]
c, o, n = find(0x02B20100, 0, 16)
print("corners", [(h(c[i:i+2]), h(c[i+2:i+4])) for i in range(0, 16, 4)] if c else None)
d, o, n = find(0x068EBC80, 0, 16*8)
if d:
    for i in range(8):
        r = d[i*16:(i+1)*16]
        print(i, "pos", [round(h(r[j:j+2]),3) for j in (0,2,4)], "a2@6", r[6:10].hex(), "a1@10", r[10:14].hex(), "pad", r[14:16].hex())
