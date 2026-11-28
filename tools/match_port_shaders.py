"""Place the programs of a port RSX_ENGINE_SHADER_DUMP in the EBOOT.

usage:
  match_port_shaders.py <rsxvp.dll> <EBOOT.elf> <dump dir> [pipes.txt]

<rsxvp.dll>: engine/ps3recomp/libs/video/rsx_vp_decompiler.c built with -shared
(the port's decompiler, same source). A VS is matched by decompiling every VP
container in the EBOOT (vpblob.py) with the port's own call
(rsx_vp_decompile_compact_ex) and comparing the instruction bodies; an FP by
voting its .fp.bin's 16-byte chunks (run-time patched constants differ).
pipes.txt limits it to those pipeline numbers. Prints one line per pipe:
  pipe<N> vp <container offset> <container size> fp <offset> <size> patched <words>
"""
import ctypes, os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vpblob

dll = ctypes.CDLL(sys.argv[1])
dll.rsx_vp_decompile_compact_ex.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32,
                                            ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint32]
elf = open(sys.argv[2], "rb").read()
dump = sys.argv[3]
only = set(open(sys.argv[4]).read().split()) if len(sys.argv) > 4 else None
out = ctypes.create_string_buffer(512 * 1024)


def body(text):
    i = text.find("float4 r[32]; float4 o[16];")
    return text[i:] if i >= 0 else None


# every VP container in the EBOOT (vpblob.py): body text -> container. Copies
# with the same ucode carry the same literals (02.51), so the first is kept.
cands = {}
for c in vpblob.scan(elf):
    o, n = c["ucode"], c["instrs"] * 16
    le = b"".join(elf[o + i:o + i + 4][::-1] for i in range(0, n, 4))
    if dll.rsx_vp_decompile_compact_ex(le, n, 0, 0xFFFF, out, len(out)) <= 0: continue
    b = body(out.value.decode("latin-1"))
    if b: cands.setdefault(b, c)


def place_fp(code):
    votes = {}
    for k in range(0, len(code) - 15, 16):
        ch = code[k:k + 16]; i = elf.find(ch)
        while i >= 0:
            votes[i - k] = votes.get(i - k, 0) + 1; i = elf.find(ch, i + 1)
    if not votes: return None, None
    o = max(votes, key=votes.get)
    if votes[o] * 2 < len(code) // 16: return None, None
    return o, sorted({i & ~3 for i in range(len(code)) if elf[o + i] != code[i]})


pipes = sorted({int(m.group(1)) for f in os.listdir(dump) for m in [re.match(r"pipe(\d+)\.vs\.hlsl$", f)] if m})
for p in pipes:
    if only is not None and str(p) not in only: continue
    vs = body(open(os.path.join(dump, f"pipe{p}.vs.hlsl"), encoding="latin-1").read())
    vp = cands.get(vs)
    line = f"pipe{p} vp " + (f'{vp["offset"]:08X} {vp["size"]}' if vp else "-------- -")
    fpb = os.path.join(dump, f"pipe{p}.fp.bin")
    if os.path.exists(fpb):
        code = open(fpb, "rb").read()
        o, patched = place_fp(code)
        line += f" fp {o:08X} {len(code)} patched {patched}" if o is not None else f" fp -------- {len(code)}"
    else:
        line += " fp (fixed)"
    print(line)
