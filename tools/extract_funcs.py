import re, glob, sys
defs = {}
head = re.compile(r'^(?:extern "C" )?(?:static )?(?:inline )?void (func_[0-9A-F]{8})\(')
for path in sorted(glob.glob('work/recompiled/ppu_recomp_[0-9]*.cpp')):
    lines = open(path, encoding='utf-8', errors='replace').read().split('\n')
    i = 0
    while i < len(lines):
        m = head.match(lines[i])
        if m and not lines[i].rstrip().endswith(';'):
            j = i
            while lines[j] != '}': j += 1
            defs[m.group(1)] = '\n'.join(lines[i:j+1])
            i = j
        i += 1
print(len(defs), 'functions indexed', file=sys.stderr)
addr = lambda n: int(n[5:], 16)
ranges = [(0xA1000, 0xA7000), (0x134000, 0x13A400)]
want = {n for n in defs if any(a <= addr(n) < b for a, b in ranges)}
call = re.compile(r'\bfunc_[0-9A-F]{8}\b')
callees = set()
for n in want:
    callees |= {c for c in call.findall(defs[n]) if c in defs}
callees -= want
out = open(sys.argv[1], 'w', encoding='utf-8', newline='\n')
out.write('// Recompiled (ps3recomp) bodies: BackgroundAnimFury item (0xA1000-0xA7000),\n'
          '// particle system (0x134000-0x13A400), then their direct callees.\n'
          '// GAME-DERIVED: do not share.\n\n')
for n in sorted(want) + sorted(callees):
    out.write(defs[n] + '\n\n')
print(len(want), 'in range,', len(callees), 'callees', file=sys.stderr)
