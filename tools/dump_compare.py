"""Compare two fury_replay --final dumps byte for byte: last.rgba and every
target<ID>.rgba.

    dump_compare.py <dir A> <dir B>

Targets present in both under the same id are compared by name. The rest
(objects a splice renumbered: tools/rec_splice.py gives a range's definitions
fresh ids in their order of definition) are paired in id order, which must
leave none over. Prints one line per pair that differs and a summary; exit
status 0 when everything is identical.
"""
import os
import re
import sys


def targets(d):
    return {int(m.group(1)): f for f in os.listdir(d) if (m := re.fullmatch(r'target(\d+)\.rgba', f))}


def main():
    a, b = sys.argv[1], sys.argv[2]
    ta, tb = targets(a), targets(b)
    common = sorted(set(ta) & set(tb))
    ra, rb = sorted(set(ta) - set(tb)), sorted(set(tb) - set(ta))
    pairs = [('last.rgba', 'last.rgba')] + [(ta[i], tb[i]) for i in common]
    if len(ra) != len(rb):
        print(f'unpaired targets: {ra} in {a}, {rb} in {b}')
        return 1
    pairs += [(ta[i], tb[j]) for i, j in zip(ra, rb)]
    bad = 0
    for x, y in pairs:
        if open(os.path.join(a, x), 'rb').read() != open(os.path.join(b, y), 'rb').read():
            print(f'{x} vs {y}: differ'); bad += 1
    print(f'{len(pairs) - bad} of {len(pairs)} dumps identical ({len(common)} targets by id, {len(ra)} renumbered, last)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
