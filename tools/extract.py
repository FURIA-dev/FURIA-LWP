"""Extract what the Fury background needs from the user's own game files.

usage:
  extract.py <EBOOT.elf> <game dir | data00.psarc> <out dir>

<EBOOT.elf> is the decrypted EBOOT (RPCS3: Utilities > Decrypt PS3 Binaries,
or `rpcs3 --decrypt <copy of EBOOT.BIN>`). <game dir> is the directory that
holds PS3_GAME (or USRDIR itself). Writes:
  <out>/shaders/<vp|fp>_<offset>.sho  every shader object in the EBOOT (sho.py),
                                      as stored (big-endian)
  <out>/shaders/index.json            their parsed headers; objects whose ucode
                                      the background uses (tools/shader_table.json,
                                      by ucode sha256) carry "background_ucode":
                                      its draws or port pipes. Some ucode is in
                                      several objects that differ only in their
                                      parameter name hashes (the particle FP: 16);
                                      all of them are marked
  <out>/points2/*.points2             the 19 ships, unchanged
  <out>/fury.envsettings              the shots, colours and music settings
                                      (docs/background_logic.md), unchanged
Objects are found by scanning, so another build of the EBOOT works as long as
it holds the same programs; a background program missing is an error.
"""
import hashlib, json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from psarc import Psarc
import points2, sho


def die(msg):
    sys.exit("extract: " + msg)


def read_eboot(path):
    b = open(path, "rb").read()
    if b[:4] == b"SCE\0":
        die(f"{path} is encrypted (SELF). Decrypt it with RPCS3 first: "
            "Utilities > Decrypt PS3 Binaries, or rpcs3 --decrypt on a copy.")
    if b[:4] != b"\x7fELF":
        die(f"{path} is not an ELF")
    return b


def find_psarc(p):
    if os.path.isfile(p): return p
    for sub in ("PS3_GAME/USRDIR/data00.psarc", "USRDIR/data00.psarc", "data00.psarc"):
        q = os.path.join(p, sub)
        if os.path.isfile(q): return q
    die(f"no data00.psarc under {p}")


def extract_shaders(elf, table, out):
    os.makedirs(out, exist_ok=True)
    objs = sho.scan(elf)
    want = {p["ucode_sha256"]: p for p in table["programs"]}
    index, found = [], set()
    for o in sorted(objs, key=lambda o: o["offset"]):
        size = o["instrs"] * 16 if o["kind"] == "vp" else o["ucode_size"]
        h = hashlib.sha256(elf[o["ucode"]:o["ucode"] + size]).hexdigest()
        name = f'{o["kind"]}_{o["offset"]:08X}.sho'
        open(os.path.join(out, name), "wb").write(elf[o["offset"]:o["offset"] + o["size"]])
        # offsets in the EBOOT's numbering; within the file, ucode is at ucode - offset
        e = dict(o, file=name, ucode_sha256=h,
                 **{k: f"{o[k]:08X}" for k in ("offset", "program", "ucode")})
        if h in want:
            p = want[h]; found.add(h)
            e["background_ucode"] = p.get("draws") or p.get("pipes")
        index.append(e)
    json.dump({"eboot_sha256": hashlib.sha256(elf).hexdigest(), "objects": index},
              open(os.path.join(out, "index.json"), "w"), indent=1)
    missing = [p for h, p in want.items() if h not in found]
    print(f"shaders: {len(objs)} objects ({sum(o['kind'] == 'vp' for o in objs)} vp), "
          f"{len(found)} of {len(want)} background programs -> {out}")
    for p in missing:
        print(f'  MISSING {p["kind"]} (02.51 ucode {p["ucode"]}, {p["ucode_size"]} bytes) used by {p.get("draws") or p.get("pipes")}')
    return not missing


def extract_points2(psarc_path, out):
    os.makedirs(out, exist_ok=True)
    p = Psarc(psarc_path)
    names = [e for e in p.entries[1:]
             if e["name"].lower().startswith("/data/fe/fury/") and e["name"].lower().endswith(".points2")]
    for e in names:
        open(os.path.join(out, e["name"].rsplit("/", 1)[1].lower()), "wb").write(p.read(e))
    print(f"points2: {len(names)} files -> {out}")
    ok = all([points2.check(os.path.join(out, f)) for f in sorted(os.listdir(out)) if f.endswith(".points2")])
    return ok and len(names) == 19


def extract_envsettings(psarc_path, out):
    p = Psarc(psarc_path)
    e = next((e for e in p.entries[1:] if e["name"].lower() == "/data/fe/fury.envsettings"), None)
    if e is None:
        print("envsettings: /data/fe/fury.envsettings missing")
        return False
    data = p.read(e)
    open(os.path.join(out, "fury.envsettings"), "wb").write(data)
    print(f"envsettings: {len(data)} bytes -> {out}")
    return b"staticPaths[0].start" in data


if __name__ == "__main__":
    if len(sys.argv) != 4: die(__doc__)
    elf = read_eboot(sys.argv[1])
    table = json.load(open(os.path.join(HERE, "shader_table.json")))
    ok = extract_shaders(elf, table, os.path.join(sys.argv[3], "shaders"))
    ok = extract_points2(find_psarc(sys.argv[2]), os.path.join(sys.argv[3], "points2")) and ok
    ok = extract_envsettings(find_psarc(sys.argv[2]), sys.argv[3]) and ok
    sys.exit(0 if ok else 1)
