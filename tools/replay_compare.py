"""Compare fury_replay's input dumps (--inputs) with the capture: for each
draw and texture unit, the player's render of that texture against the
bytes RPCS3 recorded for it before the draw.
  replay_compare.py <capture.rrc.gz> <inputs dir> [png dir]
Prints per input: mean |diff| per channel R,G,B,A (0..255), the largest
difference, and the share of pixels off by more than 2. With a png dir,
writes player | capture | 8x difference side by side for each input.
"""
import os, re, struct, sys
import numpy as np
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc

cmds, mm, md = parse_rrc.parse(sys.argv[1])
dumps = {}
for f in os.listdir(sys.argv[2]):
    m = re.match(r'd(\d+)_t(\d+)\.rgba$', f)
    if m: dumps.setdefault(int(m.group(1)), []).append((int(m.group(2)), os.path.join(sys.argv[2], f)))
png = sys.argv[3] if len(sys.argv) > 3 else None
if png:
    from PIL import Image
    os.makedirs(png, exist_ok=True)

mem = {0: bytearray(256 << 20), 1: bytearray(256 << 20)}
regs = {}; cur = 0; ni = False; draw = 0
for cmd, val, ms in cmds:
    for i in ms:
        off, loc, ds = mm[i]; d = md.get(ds)
        if d is not None and loc in mem: mem[loc][off:off + len(d)] = d
    if cmd == 0:
        reg = cur
        if not ni: cur += 1
    else:
        reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
    m = reg << 2
    if m >= 0x2000: continue   # other subchannels
    regs[m] = val
    if m != 0x1808 or val: continue
    draw += 1
    for u, path in sorted(dumps.get(draw, [])):
        raw = open(path, 'rb').read()
        w, h = struct.unpack_from('<II', raw)
        ours = np.frombuffer(raw, np.uint8, w * h * 4, 8).reshape(h, w, 4)
        base = 0x1A00 + u * 0x20
        off, fmt = regs.get(base, 0), regs.get(base + 4, 0)
        loc = (fmt & 3) - 1
        pitch = regs.get(0x1840 + u * 4, 0) & 0xFFFFF
        tw, th = regs.get(base + 0x18, 0) >> 16, regs.get(base + 0x18, 0) & 0xFFFF
        if (tw, th) != (w, h):
            print(f'draw{draw:03d} t{u}: size {w}x{h} vs capture {tw}x{th}'); continue
        rows = np.frombuffer(bytes(mem[loc][off:off + pitch * h]), np.uint8).reshape(h, pitch)[:, :w * 4]
        argb = rows.reshape(h, w, 4)                     # A8R8G8B8, big-endian bytes A,R,G,B
        cap = argb[:, :, [1, 2, 3, 0]]
        d = np.abs(ours.astype(int) - cap.astype(int))
        print(f'draw{draw:03d} t{u} {w}x{h} @{off:08X}: mean R,G,B,A {d.reshape(-1, 4).mean(0).round(2)} '
              f'max {d.max()} >2: {(d.max(2) > 2).mean() * 100:.2f}%')
        if png:
            side = np.concatenate([ours[:, :, :3], cap[:, :, :3], np.clip(d[:, :, :3] * 8, 0, 255).astype(np.uint8)], 1)
            Image.fromarray(side).save(f'{png}/d{draw:03d}_t{u}.png')
