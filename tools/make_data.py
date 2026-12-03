"""Builds data/, what FURIA-LWP plays without GAME_DERIVED_do_not_share/:

  python tools/make_data.py [--out data] [--logic build/fury_logic.exe]
                            [--spirv-tools <bin dir> | --no-spv-opt]

From GAME_DERIVED_do_not_share/ (the wallpaper's own pick, wallpaper_main.cpp
find_record: fx/modes_fx_start at 720p, fx/modes_fx1080_start at 1080p):
  720.rec, 1080.rec    the records with the particle draw's geometry stripped:
                       draw 1 (the game's ships expanded to 4 vertices a point)
                       keeps its header and its first quad only, every
                       attribute zeroed but the corner stream (attribute 3),
                       and its 6 indices (Player::inst_recorded,
                       rec_draw_kept); the variants of draw 1 (one point each,
                       never read for vertices) keep their size, their
                       vertices zeroed. Every texture upload but the particle
                       draw's sprite is zeroed, same size: the menu's fonts,
                       button glyphs and interface pieces (draws the wallpaper
                       never plays) and the bloom history's first frame (a
                       capture of a ship; black instead). Everything else byte
                       for byte.
  720.spv, 1080.spv    the SPIR-V, every program through tools/spv_opt.py's
                       exact recipe (spirv-opt and spirv-val of SPIRV-Tools
                       v2026.4 in --spirv-tools or $SPIRV_TOOLS_BIN; no float
                       computed, the Windows hash sets identical; on Adreno the
                       mode 5/9/10 particle programs bin ~20x faster).
                       --no-spv-opt: as is (as before 12-03)
  fury_menu_eq.bin     eq/fury_menu_eq.bin, as is (the menu theme's band table)
  fury.env             the parsed fury.envsettings (FuryEnv::save, through
                       fury_logic --write-env, which checks it byte for byte)
Reproducible: the same inputs give the same bytes. Prints each file's size
and SHA-256.
"""
import argparse, hashlib, os, struct, subprocess, sys

REC_PIPELINE, REC_BIND_PIPELINE, REC_DRAW, REC_MARK = 8, 10, 21, 30
REC_TEXTURE_UPLOAD, REC_BIND_TEXTURES = 3, 13
REC_VIEWS = (6, 27, 32)   # SURFACE_VIEW, COLOR_SNAPSHOT, SRGB_VIEW: u32 id, what it shows
REC_VARIANT_MARK = 0xFFFE0000
INST_DRAW = 1
LAYOUT_COUNT_AT, LAYOUT_ATTRS_AT = 4 + 34 * 4, 4 + 34 * 4 + 12   # rec_pipeline


def strip(src, dst):
    d = open(src, "rb").read()
    if d[:4] != b"FREC":
        sys.exit(src + ": not a frame.rec")
    # The textures the particle draw samples (its sprite): the only uploads kept.
    keep, owner, bound, draw, at = set(), {}, [], 0, 8
    while at < len(d):
        op, n = struct.unpack_from("<II", d, at)
        p = d[at + 8: at + 8 + n]
        at += 8 + n
        if op in REC_VIEWS:
            owner[struct.unpack_from("<I", p)[0]] = struct.unpack_from("<I", p, 4)[0]
        elif op == REC_MARK:
            draw, = struct.unpack_from("<I", p)
        elif op == REC_BIND_TEXTURES:
            mask, = struct.unpack_from("<I", p)
            bound = [struct.unpack_from("<I", p, 4 + 24 * u)[0] for u in range(16) if mask >> u & 1]
        elif op == REC_DRAW and draw == INST_DRAW:
            for h in bound:
                for _ in range(8):
                    h = owner.get(h, h)
                keep.add(h)
    out = [d[:8]]
    layouts, pipe, draw, at = {}, 0, 0, 8
    stripped = variants = 0
    saved = blanked = 0
    while at < len(d):
        op, n = struct.unpack_from("<II", d, at)
        p = d[at + 8: at + 8 + n]
        if op == REC_TEXTURE_UPLOAD and struct.unpack_from("<I", p)[0] not in keep:
            p = p[:28] + bytes(n - 28)
            blanked += 1
        if op == REC_PIPELINE:
            pid, = struct.unpack_from("<I", p)
            cnt, = struct.unpack_from("<I", p, LAYOUT_COUNT_AT)
            layouts[pid] = list(p[LAYOUT_ATTRS_AT: LAYOUT_ATTRS_AT + min(cnt, 16)])
        elif op == REC_BIND_PIPELINE:
            pipe, = struct.unpack_from("<I", p)
        elif op == REC_MARK:
            draw, = struct.unpack_from("<I", p)
        elif op == REC_DRAW and (draw == INST_DRAW or (draw >= REC_VARIANT_MARK and draw & 0xFF == INST_DRAW)):
            topo, nv, stride, ni = struct.unpack_from("<IIII", p)
            if n != 16 + nv * stride + ni * 4:
                sys.exit("%s: draw %#x: payload is not whole (already stripped?)" % (src, draw))
            if draw == INST_DRAW:
                attrs = layouts[pipe]
                slot3 = attrs.index(3)
                quad = bytearray(4 * stride)
                for k in range(4):   # the corner stream alone
                    o = 16 + k * stride + slot3 * 16
                    quad[k * stride + slot3 * 16: k * stride + slot3 * 16 + 16] = p[o: o + 16]
                idx = p[16 + nv * stride: 16 + nv * stride + 24]
                p = p[:16] + bytes(quad) + idx
                saved += n - len(p)
                n = len(p)
                stripped += 1
            else:
                p = p[:16] + bytes(nv * stride) + p[16 + nv * stride:]
                variants += 1
        out.append(struct.pack("<II", op, n) + p)
        at += 8 + struct.unpack_from("<I", d, at + 4)[0]
    if stripped != 1:
        sys.exit("%s: %d instanced draws found, expected 1" % (src, stripped))
    with open(dst, "wb") as f:
        f.write(b"".join(out))
    return "draw 1 stripped (%d bytes less), %d variants zeroed, %d texture uploads blanked" % (saved, variants, blanked)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(root, "data"))
    ap.add_argument("--logic", default=os.path.join(root, "build", "fury_logic.exe"))
    ap.add_argument("--spirv-tools", default=os.environ.get("SPIRV_TOOLS_BIN", ""))
    ap.add_argument("--no-spv-opt", action="store_true")
    a = ap.parse_args()
    exe = lambda n: os.path.join(a.spirv_tools, n + (".exe" if os.name == "nt" else ""))
    if not a.no_spv_opt and not (a.spirv_tools and os.path.isfile(exe("spirv-opt")) and os.path.isfile(exe("spirv-val"))):
        sys.exit("make_data: spirv-opt / spirv-val not found: --spirv-tools <bin dir> (or $SPIRV_TOOLS_BIN), or --no-spv-opt")
    g = os.path.join(root, "GAME_DERIVED_do_not_share")
    os.makedirs(a.out, exist_ok=True)
    notes = {}
    for res, stem in (("720", "fx/modes_fx_start"), ("1080", "fx/modes_fx1080_start")):
        notes[res + ".rec"] = strip(os.path.join(g, stem + ".frame.rec"), os.path.join(a.out, res + ".rec"))
        src, dst = os.path.join(g, stem + ".frame.spv"), os.path.join(a.out, res + ".spv")
        if a.no_spv_opt:
            with open(src, "rb") as f, open(dst, "wb") as o:
                o.write(f.read())
            notes[res + ".spv"] = "as recorded (--no-spv-opt)"
        else:
            r = subprocess.run([sys.executable, os.path.join(root, "tools", "spv_opt.py"), "opt", src, dst, "--spirv-opt",
                                exe("spirv-opt"), "--spirv-val", exe("spirv-val"), "--recipe", "exact"], capture_output=True, text=True)
            if r.returncode:
                sys.exit("spv_opt.py: " + r.stdout + r.stderr)
            notes[res + ".spv"] = "spv_opt.py --recipe exact (%d bytes recorded)" % os.path.getsize(src)
    with open(os.path.join(g, "eq", "fury_menu_eq.bin"), "rb") as f, open(os.path.join(a.out, "fury_menu_eq.bin"), "wb") as o:
        o.write(f.read())
    r = subprocess.run([a.logic, "--write-env", os.path.join(g, "extracted", "fury.envsettings"), os.path.join(a.out, "fury.env")],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("fury_logic --write-env: " + r.stdout + r.stderr)
    notes["fury.env"] = r.stdout.strip().split(": ", 1)[-1]
    for name in ("720.rec", "720.spv", "1080.rec", "1080.spv", "fury_menu_eq.bin", "fury.env"):
        b = open(os.path.join(a.out, name), "rb").read()
        print("%-17s %10d  %s  %s" % (name, len(b), hashlib.sha256(b).hexdigest()[:16], notes.get(name, "")))


if __name__ == "__main__":
    main()
