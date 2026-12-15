#!/usr/bin/env python3
"""Compile src/shaders/expo_{step0,step1,tail}.comp into src/expo_compute_spv.h.

Uses glslc (-Os --target-env=vulkan1.3 -mfmt=c) when available, or falls back to
glslang / glslangValidator (--target-env vulkan1.3). Pass --check to verify the
checked-in header matches the compiled SPIR-V words.
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

SHADERS = (
    ("expo_step0.comp", "kExpoStep0Spv"),
    ("expo_step1.comp", "kExpoStep1Spv"),
    ("expo_tail.comp", "kExpoTailSpv"),
)


def find_compiler(root: Path, override: str | None) -> tuple[str, str]:
    if override:
        name = Path(override).name.lower()
        return ("glslc" if "glslc" in name else "glslang"), override
    glslc = shutil.which("glslc")
    if glslc:
        return "glslc", glslc
    for cand in (
        root / "build/glslang/StandAlone/glslang.exe",
        root / "build/glslang/StandAlone/glslang",
        shutil.which("glslang"),
        shutil.which("glslangValidator"),
    ):
        if cand and Path(cand).is_file():
            return "glslang", str(cand)
    sys.exit("error: need glslc, glslang, or glslangValidator on PATH")


def compile_shader(kind: str, exe: str, src: Path, tmp: Path) -> str:
    if kind == "glslc":
        out = tmp / (src.name + ".inc")
        subprocess.run(
            [exe, "-Os", "--target-env=vulkan1.3", "-mfmt=c", str(src), "-o", str(out)],
            check=True,
        )
        return out.read_text(encoding="utf-8").strip()
    spv = tmp / (src.name + ".spv")
    subprocess.run(
        [exe, "-V", "--target-env", "vulkan1.3", "-o", str(spv), str(src)],
        check=True,
    )
    data = spv.read_bytes()
    words = struct.unpack(f"<{len(data) // 4}I", data)
    lines = []
    for i in range(0, len(words), 4):
        lines.append(",".join(f"0x{w:08x}" for w in words[i : i + 4]))
    return "{" + ",\n".join(lines) + "}"


def extract_words(text: str) -> dict[str, list[str]]:
    out = {}
    for _, sym in SHADERS:
        m = re.search(rf"{sym}\[\]\s*=\s*\{{([^}}]+)\}}", text, re.S)
        if m:
            out[sym] = [w.lower() for w in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]
    return out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", help="explicit path to glslc or glslang")
    parser.add_argument("--check", action="store_true", help="verify src/expo_compute_spv.h matches compiled shaders")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    shader_dir = root / "src/shaders"
    header = root / "src/expo_compute_spv.h"
    kind, exe = find_compiler(root, args.compiler)

    chunks = [
        "// Precompiled Vulkan 1.3 SPIR-V compute shaders for the single-pass exposure ladder.\n"
        "// Replaces 9-10 sequential tiny render passes + barriers + readback copy with 3 compute\n"
        "// dispatches writing directly into Player::read_buf_.\n"
        "// Sources: src/shaders/expo_{step0,step1,tail}.comp\n"
        "// Regenerate: python3 tools/build_expo_compute.py\n"
        "//   (glslc -Os --target-env=vulkan1.3 -mfmt=c src/shaders/<shader>.comp)\n"
        "#pragma once\n"
        "#include <cstdint>\n\n"
    ]
    with tempfile.TemporaryDirectory(prefix="furia-expo-") as td:
        tmp = Path(td)
        for fname, sym in SHADERS:
            arr = compile_shader(kind, exe, shader_dir / fname, tmp)
            chunks.append(f"static const uint32_t {sym}[] = {arr};\n\n")
    generated = "".join(chunks)

    if args.check:
        current = header.read_text(encoding="utf-8")
        cur_w = extract_words(current)
        gen_w = extract_words(generated)
        if cur_w != gen_w:
            for _, sym in SHADERS:
                c = cur_w.get(sym, [])
                g = gen_w.get(sym, [])
                if c != g:
                    print(f"mismatch in {sym}: header={len(c)} words, compiled={len(g)} words", file=sys.stderr)
            sys.exit(1)
        print("OK: src/expo_compute_spv.h matches src/shaders/expo_*.comp word-for-word!")
        return

    header.write_text(generated, encoding="utf-8")
    print(f"Wrote {header} using {exe}")


if __name__ == "__main__":
    main()
