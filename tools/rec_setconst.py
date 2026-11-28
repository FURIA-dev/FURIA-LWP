"""Copy a frame.rec with one vertex constant of one draw replaced, the .spv
being unchanged (no pipeline changes):

    python tools/rec_setconst.py <in.rec> <draw> <register> <x> <y> <z> <w> <out.rec>
    python tools/rec_setconst.py <in.rec> <draw> <register> --from <logic.txt> <out.rec>

x..w are the four words in hex (as fury_logic prints them); --from takes them
from a fury_logic --at output's line for that register. Every VS_CONST record
of the draw (from its MARK to the next) is changed.

Use: an unpinned capture (tools/kind_capture.ps1) has the live music in the
particle colour, which the logic at rest cannot give; with that one register
set to the logic's value the record is the reference a live frame with the
logic's constants must equal (tools/mode_check_1080.sh). What that proves
leaves the register's value out.
"""
import re
import struct
import sys

sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from rec_splice import read_rec, write_rec  # noqa: E402


def main():
    a = sys.argv[1:]
    if len(a) == 6 and a[3] == '--from':
        src, draw, reg, out = a[0], int(a[1]), int(a[2]), a[5]
        words = None
        for line in open(a[4]):
            m = re.match(r'c\[(\d+)\] (\S+) (\S+) (\S+) (\S+)', line)
            if m and int(m[1]) == reg:
                words = [int(m[i], 16) for i in range(2, 6)]
        if words is None:
            sys.exit(f'{a[4]}: no c[{reg}]')
    elif len(a) == 8:
        src, draw, reg, out = a[0], int(a[1]), int(a[2]), a[7]
        words = [int(x, 16) for x in a[3:7]]
    else:
        sys.exit(__doc__)
    head, recs = read_rec(src)
    cur, n = None, 0
    for name, p in recs:
        if name == 'MARK':
            cur = struct.unpack_from('<I', p)[0]
        elif name == 'VS_CONST' and cur == draw:
            old = struct.unpack_from('<4I', p, 16 * reg)
            struct.pack_into('<4I', p, 16 * reg, *words)
            n += 1
            print(f'draw {draw} c[{reg}]: ' + ' '.join(f'{x:08x}' for x in old) + ' -> ' + ' '.join(f'{x:08x}' for x in words))
    if not n:
        sys.exit(f'{src}: draw {draw} has no VS_CONST')
    write_rec(out, head, recs)


if __name__ == '__main__':
    main()
