import sys
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
cmds, mm, md = parse_rrc.parse(sys.argv[1])
for i,(off, loc, ds) in sorted(mm.items(), key=lambda kv: kv[1]):
    d = md.get(ds)
    print(f"{off:08X} loc={loc} len={len(d) if d else 0:X}")
