"""Compare fury_logic's particle constants with a pinned port run's.
  logic_compare.py <port.log> <fury_logic output> [first port frame]
The port log comes from RSX_ENGINE_VTXDUMP_MINREFS=100000 with --fury-bg-seed
--fury-bg-pin (tools/port_run.sh); it prints %g, so values compare to 6
significant digits. Frame i of fury_logic is the port's (first + i); first
defaults to the port's first particle frame. Prints, per path section, the
worst difference, and stops at the first section whose path differs."""
import re, sys


def load_port(path):
    port = {}
    for line in open(path, errors='replace'):
        m = re.match(r'\[rsx vtxconst\] (\d+) c\[(\d+)\] = (\S+) (\S+) (\S+) (\S+)', line)
        if m:
            port.setdefault(int(m[1]), {})[int(m[2])] = [float(m[i]) for i in range(3, 7)]
    return port


def rel(a, b):
    return abs(a - b) / max(abs(a), abs(b), 1e-6)


def main():
    port = load_port(sys.argv[1])
    mine, cur = [], None
    for line in open(sys.argv[2]):
        if line.startswith('frame'):
            f, path, at = re.match(r'frame (\d+) path (\d+) at (\d+)', line).groups()
            cur = {'path': int(path), 'at': int(at)}; mine.append(cur)
        else:
            m = re.match(r'c\[(\d+)\] \S+ \S+ \S+ \S+  (\S+) (\S+) (\S+) (\S+)', line)
            cur[int(m[1])] = [float(m[i]) for i in range(2, 6)]
    first = int(sys.argv[3]) if len(sys.argv) > 3 else min(port)
    worst, sec_start, matched = {}, 0, 0
    for i, m in enumerate(mine):
        p = port.get(first + i)
        if p is None: break
        if m['at'] == 1 and i:
            print(f"frames {sec_start}..{i - 1} path {mine[sec_start]['path']}: worst " +
                  ', '.join(f'c[{r}] {d:.1e}' for r, d in sorted(worst.items(), key=lambda t: -t[1])[:4]))
            worst, sec_start = {}, i
        for r in list(range(256, 264)) + list(range(459, 468)):
            a = m.get(r, [0] * 4); b = p.get(r, [0] * 4)
            worst[r] = max(worst.get(r, 0), max(rel(x, y) for x, y in zip(a, b)))
        if max(worst.values()) > 1e-3:
            print(f'frame {i} (port {first + i}): path {m["path"]} at {m["at"]} differs; stop')
            for r in sorted(worst, key=lambda r: -worst[r])[:3]:
                print(f'  c[{r}] mine {m.get(r)} port {p.get(r)}')
            break
        matched = i + 1
    print(f'{matched} frames compared')


if __name__ == '__main__':
    main()
