import sys
sys.path.insert(0, 'engine/ps3recomp/tools')
import parse_rrc
from PIL import Image
import numpy as np
cmds, mm, md = parse_rrc.parse(sys.argv[1])
out = sys.argv[2]
for off, w, h in [(0x05B30000,1280,720),(0x05EF0000,640,360),(0x05FE0000,640,360),(0x00F50000,2560,720),(0x00CC0000,1280,720)]:
    for i,(o, loc, ds) in mm.items():
        d = md.get(ds)
        if o == off and d and len(d) >= w*h*4:
            a = np.frombuffer(d[:w*h*4], np.uint8).reshape(h, w, 4)
            rgb = a[:,:,1:4]
            Image.fromarray(rgb).save(f"{out}/rpcs3_{off:08X}.png")
            print(f"{off:08X} mean rgb {rgb.reshape(-1,3).mean(0).round(1)} max {rgb.max()} alpha mean {a[:,:,0].mean():.1f}")
            break
