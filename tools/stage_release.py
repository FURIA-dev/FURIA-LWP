"""Stages a release folder and zip (the exes from build/, data/, the scripts,
README, guide, licences): python tools/stage_release.py <project root> <out dir> <version> [notes.txt]
The optional notes file is added as TEST_NOTES.txt (pre-releases)."""
import os, shutil, sys, zipfile, hashlib
root, out = sys.argv[1], sys.argv[2]
name = "FURIA-LWP-" + sys.argv[3]
notes = sys.argv[4] if len(sys.argv) > 4 else None
st = os.path.join(out, name)
if os.path.exists(st):
    shutil.rmtree(st)
os.makedirs(os.path.join(st, "docs"))
for src, dst in [
    ("build/furia-lwp.exe", "furia-lwp.exe"),
    ("build/furia-lwp.exe", "FURIA-LWP.scr"),
    ("install-windows.ps1", "install-windows.ps1"),
    ("docs/SETUP.md", "docs/SETUP.md"),
    ("build/extract_game_models.exe", "extract_game_models.exe"),
    ("extract_game_models.bat", "extract_game_models.bat"),
    ("extract_game_models.py", "extract_game_models.py"),
    ("convert_model.bat", "convert_model.bat"),
    ("convert_model.py", "convert_model.py"),
    ("convert_mmd.py", "convert_mmd.py"),
    ("README.md", "README.md"),
    ("docs/USER_GUIDE.md", "docs/USER_GUIDE.md"),
    ("LICENSE", "LICENSE"),
]:
    shutil.copy2(os.path.join(root, src), os.path.join(st, dst))
shutil.copytree(os.path.join(root, "data"), os.path.join(st, "data"))
shutil.copytree(os.path.join(root, "examples"), os.path.join(st, "examples"))

def text(p):
    return open(os.path.join(root, p), encoding="utf-8", errors="replace").read().replace("\r\n", "\n").strip("\n")
bar = "=" * 76
parts = ["Third-party software in FURIA-LWP's binaries, with its licence texts.\n"
         "ps3recomp (MIT) is used by the offline verification tools in the source\n"
         "repository only and is not part of these binaries."]
for title, files in [
    ("zlib (https://zlib.net), in furia-lwp.exe and extract_game_models.exe", ["third_party/zlib/LICENSE"]),
    ("Vulkan-Headers (https://github.com/KhronosGroup/Vulkan-Headers), Apache-2.0 OR MIT",
     ["third_party/vulkan-headers/LICENSE.md", "third_party/vulkan-headers/LICENSES/MIT.txt", "third_party/vulkan-headers/LICENSES/Apache-2.0.txt"]),
    ("glslang (https://github.com/KhronosGroup/glslang), used to build the shipped SPIR-V in data/", ["third_party/glslang/LICENSE.txt"]),
    ("SPIRV-Tools (https://github.com/KhronosGroup/SPIRV-Tools), Apache-2.0, used to optimise the shipped SPIR-V in data/", ["third_party/spirv-tools/LICENSE"]),
    ("Linked statically from the toolchain: the MinGW-w64 runtime and winpthreads\n(https://www.mingw-w64.org, their own permissive licences) and the GCC runtime\nlibraries libgcc and libstdc++ (GPL-3.0 with the GCC Runtime Library Exception)", []),
]:
    parts.append(bar + "\n" + title + "\n" + bar)
    for f in files:
        parts.append(text(f))
open(os.path.join(st, "THIRD_PARTY_LICENSES.txt"), "w", encoding="utf-8", newline="\r\n").write("\n\n".join(parts) + "\n")

if notes:
    shutil.copy2(notes, os.path.join(st, "TEST_NOTES.txt"))

zp = os.path.join(out, name + ".zip")
with zipfile.ZipFile(zp, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for r, _, ff in os.walk(st):
        for f in sorted(ff):
            p = os.path.join(r, f)
            z.write(p, os.path.join(name, os.path.relpath(p, st)))
tot = 0
for r, _, ff in os.walk(st):
    for f in sorted(ff):
        p = os.path.join(r, f)
        tot += os.path.getsize(p)
        print("%10d  %s" % (os.path.getsize(p), os.path.relpath(p, st)))
print("unpacked %.1f MB, zip %.2f MB, sha256 %s" % (tot / 1e6, os.path.getsize(zp) / 1e6, hashlib.sha256(open(zp, "rb").read()).hexdigest()))
