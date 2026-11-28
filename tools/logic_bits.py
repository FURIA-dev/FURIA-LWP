"""Bit-compare fury_logic's constants for one frame with a recorded frame's
draw 1 (the capture's own upload).
  logic_bits.py <frame.rec> <fury_logic --at ... output> [--vp <sho offset>] [--index <index.json>]
Every register fury_logic printed is compared. With --vp (the particle
program draw 1 binds, e.g. 00745E00; index.json of extracted/shaders), also:
the registers that program's parameters occupy, each of which fury_logic must
have printed, and its literal constants (uploaded with the program, not by
the logic) against the capture."""
import json, re, struct, sys
sys.path.insert(0, 'tools')
from rec_dump import records

args = sys.argv[1:]
vp = index = None
if '--vp' in args:
    i = args.index('--vp'); vp = args[i + 1].upper(); del args[i:i + 2]
if '--index' in args:
    i = args.index('--index'); index = args[i + 1]; del args[i:i + 2]
index = index or 'GAME_DERIVED_do_not_share/extracted/shaders/index.json'

rec, draw = None, 0
for op, p in records(args[0]):
    if op == 'MARK': draw = struct.unpack_from('<I', p)[0]
    if op == 'VS_CONST' and draw == 1: rec = p; break
mine = {}
for line in open(args[1]):
    m = re.match(r'c\[(\d+)\] (\S+) (\S+) (\S+) (\S+)', line)
    if m: mine[int(m[1])] = [int(m[i], 16) for i in range(2, 6)]
bad = 0
for r, v in sorted(mine.items()):
    rv = list(struct.unpack_from('<4I', rec, 16 * r))
    if rv != v:
        bad += 1
        print(f'c[{r}] mine', ' '.join(f'{x:08x}' for x in v), 'capture', ' '.join(f'{x:08x}' for x in rv))
print(f'{len(mine) - bad} of {len(mine)} registers bit-identical')

if vp:
    obj = next(o for o in json.load(open(index, encoding='utf-8'))['objects'] if o['offset'] == vp)
    regs = sorted(r for p in obj['params'] for r in range(p['register'], p['register'] + p['count']))
    missing = [r for r in regs if r not in mine]
    extra = [r for r in mine if r not in regs]
    print(f'vp_{vp}: {len(regs)} parameter registers, {len(regs) - len(missing)} printed'
          + (f'; missing {missing}' if missing else '') + (f'; printed but not read {sorted(extra)}' if extra else ''))
    lit_bad = 0
    for r, vals in sorted(obj.get('consts', {}).items(), key=lambda kv: int(kv[0])):
        want = list(struct.unpack('<4I', struct.pack('<4f', *vals)))
        got = list(struct.unpack_from('<4I', rec, 16 * int(r)))
        if want != got:
            lit_bad += 1
            print(f'literal c[{r}] program', ' '.join(f'{x:08x}' for x in want), 'capture', ' '.join(f'{x:08x}' for x in got))
    n = len(obj.get('consts', {}))
    print(f'{n - lit_bad} of {n} literal constants as in the capture')
