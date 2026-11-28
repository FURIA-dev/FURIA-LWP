"""Check each draw on its own against the capture: record it alone
(fury_record --only N, inputs and starting target from RPCS3's memory), draw
it with fury_replay, and compare the target with the next snapshot of that
address in the capture.
  isolate_check.py <capture.rrc.gz> <capture.stream> <work dir> [first last]
Snapshots are RPCS3's write-backs; an antialiased (2560-wide) target is
written back with duplicated columns (MSAA Auto), so those compare only
approximately.
"""
import os, struct, subprocess, sys
import numpy as np
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc

cap, stream, work = sys.argv[1], sys.argv[2], sys.argv[3]
first, last = (int(sys.argv[4]), int(sys.argv[5])) if len(sys.argv) > 5 else (1, 31)
cmds, mm, md = parse_rrc.parse(cap)

# per draw: target address/size, and the command index of its END
regs = {}; cur = 0; ni = False; draw = 0; info = {}
for k, (cmd, val, ms) in enumerate(cmds):
    if cmd == 0:
        reg = cur
        if not ni: cur += 1
    else:
        reg = (cmd >> 2) & 0xFFFF; ni = bool(cmd & 0x40000000); cur = reg if ni else reg + 1
    m = reg << 2
    if m >= 0x2000: continue
    regs[m] = val
    if m == 0x1808 and val == 0:
        draw += 1
        info[draw] = dict(end=k, off=regs.get(0x0210, 0), loc=regs.get(0x0194, 0) & 1,   # COLOR_AOFFSET, CONTEXT_DMA_COLOR_A
                          pitch=regs.get(0x020C, 0), w=regs.get(0x0200, 0) >> 16, h=regs.get(0x0204, 0) >> 16)


def snapshot(d):
    """The capture's bytes of draw d's target at the first later command that applies them."""
    t = info[d]
    for k in range(t['end'] + 1, len(cmds)):
        for i in cmds[k][2]:
            off, loc, ds = mm[i]
            data = md.get(ds)
            if data is not None and loc == t['loc'] and off <= t['off'] < off + len(data):
                return k, data[t['off'] - off:]
    return None, None


rec, spv, out = f'{work}/one.rec', f'{work}/one.spv', f'{work}/one'
os.makedirs(out, exist_ok=True)
for d in range(first, last + 1):
    t = info[d]
    subprocess.run([os.path.abspath('build/recorder/fury_record.exe'), stream, rec, '--only', str(d)], check=True, capture_output=True)
    subprocess.run([os.path.abspath('build/recorder/rec_spirv.exe'), rec, spv], check=True, capture_output=True)
    for f in os.listdir(out): os.remove(os.path.join(out, f))
    subprocess.run([os.path.abspath('build/fury_replay.exe'), rec, spv, '--final', out], check=True, capture_output=True)
    dumps = [f for f in os.listdir(out) if f == 'last.rgba']
    k, data = snapshot(d)
    if not dumps or data is None:
        print(f'draw{d:03d} @{t["off"]:08X}: {"no output" if not dumps else "no later snapshot"}'); continue
    raw = open(os.path.join(out, dumps[0]), 'rb').read()
    w, h = struct.unpack_from('<II', raw)
    ours = np.frombuffer(raw, np.uint8, w * h * 4, 8).reshape(h, w, 4).astype(int)
    if t['pitch'] * h > len(data):
        print(f'draw{d:03d} @{t["off"]:08X}: snapshot at cmd {k} too short'); continue
    rows = np.frombuffer(data[:t['pitch'] * h], np.uint8).reshape(h, t['pitch'])[:, :w * 4]
    theirs = rows.reshape(h, w, 4)[:, :, [1, 2, 3, 0]].astype(int)
    diff = np.abs(ours - theirs)
    print(f'draw{d:03d} {w}x{h} @{t["off"]:08X} vs snapshot at cmd {k}: mean R,G,B,A {diff.reshape(-1, 4).mean(0).round(2)} '
          f'max {diff.max()} exact {(diff.max(2) == 0).mean() * 100:.1f}% within 1 {(diff.max(2) <= 1).mean() * 100:.1f}%')
