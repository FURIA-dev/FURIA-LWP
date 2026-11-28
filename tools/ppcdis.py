"""Disassemble EBOOT functions for reading game logic (capstone).

    python tools/ppcdis.py <EBOOT.elf> <addr> [end] [--toc 0x727408]

Without `end`, stops at the first blr followed by an address another
function starts at, or after 4000 instructions. Annotates:
- r2-relative loads with the TOC word and, for lfs, the float behind it
- bl to an import thunk with the thunk's target
"""
import struct
import sys

from capstone import CS_ARCH_PPC, CS_MODE_32, CS_MODE_BIG_ENDIAN, Cs


class Elf:
    def __init__(self, path):
        self.b = open(path, 'rb').read()
        b = self.b
        phoff, = struct.unpack_from('>Q', b, 0x20)
        phnum, = struct.unpack_from('>H', b, 0x38)
        self.segs = []
        for i in range(phnum):
            typ, flags, off, vaddr, paddr, filesz, memsz, align = struct.unpack_from('>IIQQQQQQ', b, phoff + i * 56)
            if typ == 1:
                self.segs.append((vaddr, off, filesz))

    def read(self, addr, n):
        for v, o, s in self.segs:
            if v <= addr and addr + n <= v + s:
                return self.b[o + addr - v:o + addr - v + n]
        return None

    def u32(self, addr):
        r = self.read(addr, 4)
        return struct.unpack('>I', r)[0] if r else None


def thunk_target(elf, addr):
    """An import thunk: std r2,40(r1); addis r2,r2,..; addi r2,r2,..; b target."""
    w = [elf.u32(addr + 4 * i) for i in range(4)]
    if None in w or w[0] != 0xF8410028 or (w[3] >> 26) != 18:
        return None
    off = w[3] & 0x03FFFFFC
    if off & 0x02000000:
        off -= 0x04000000
    return addr + 12 + off


def main():
    args = [a for a in sys.argv[1:]]
    toc = 0x727408
    if '--toc' in args:
        i = args.index('--toc'); toc = int(args[i + 1], 0); del args[i:i + 2]
    elf = Elf(args[0])
    start = int(args[1], 16)
    end = int(args[2], 16) if len(args) > 2 else start + 4 * 4000
    md = Cs(CS_ARCH_PPC, CS_MODE_32 | CS_MODE_BIG_ENDIAN)
    for addr in range(start, end, 4):
        word = elf.read(addr, 4)
        if word is None:
            break
        ins = next(md.disasm(word, addr), None)
        if ins is None:   # what capstone can't decode (VMX128, data) stays a word
            print(f'{addr:08X}  .long    {struct.unpack(">I", word)[0]:#010x}')
            continue
        note = ''
        ops = ins.op_str
        if '(r2)' in ops:
            disp = int(ops.split(',')[-1].split('(')[0].strip(), 0)
            word = elf.u32(toc + disp)
            note = f'toc[{disp:#x}] = {word:#010x}' if word is not None else ''
            if ins.mnemonic in ('lfs',) and word is not None:
                note += f' -> {struct.unpack(">f", struct.pack(">I", word))[0]:g}'
            elif ins.mnemonic == 'lwz' and word is not None:
                inner = elf.u32(word)
                if inner is not None:
                    note += f' -> [{inner:#010x} / {struct.unpack(">f", struct.pack(">I", inner))[0]:g}]'
        if ins.mnemonic in ('bl', 'b') and ops.startswith('0x'):
            t = thunk_target(elf, int(ops, 16))
            if t is not None:
                note = f'thunk -> {t:#x}'
        print(f'{ins.address:08X}  {ins.mnemonic:8} {ops:32} {"; " + note if note else ""}')
        if len(args) <= 2 and ins.mnemonic == 'blr':
            break


if __name__ == '__main__':
    main()
