#!/usr/bin/env bash
# FURIA-LWP for macOS in one command, from the repository's root:
#
#   bash macos/build-macos.sh
#
# Output: build/macos/FURIA-LWP.app (self-contained app bundle with embedded
# libMoltenVK.dylib, data/, and the three example models from examples/).
# Nothing is written outside build/.
#
# Requirements:
#   - Xcode Command Line Tools (clang++, codesign)
#   - MoltenVK (libMoltenVK.dylib): auto-detected from MOLTENVK_LIB, Vulkan SDK
#     ($VULKAN_SDK/lib/libMoltenVK.dylib), or Homebrew (brew install molten-vk).
#   - Present-pass shader compiler: glslc or glslangValidator on PATH, else
#     builds the vendored third_party/glslang with CMake + Ninja.
#
# Overrides:
#   MOLTENVK_LIB=<path/to/libMoltenVK.dylib>
#   ARCH=arm64|x86_64                    (default: host uname -m)
#   MACOSX_DEPLOYMENT_TARGET=<version>   (default: 11.0 on arm64, 10.14 Mojave on x86_64)
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ARCH=${ARCH:-$(uname -m)}
DEFAULT_DEPLOY=11.0
[[ $ARCH == "x86_64" ]] && DEFAULT_DEPLOY=10.14
DEPLOY=${MACOSX_DEPLOYMENT_TARGET:-$DEFAULT_DEPLOY}
OUT=$ROOT/build/macos
OBJ=$OUT/obj-$ARCH
GEN=$OUT/gen
APP=$OUT/FURIA-LWP.app

die() { echo "error: $*" >&2; exit 1; }
step() { printf '\n== %s\n' "$*"; }

[[ "$(uname -s)" == "Darwin" ]] || die "macos/build-macos.sh must run on macOS"
command -v clang++ >/dev/null || die "clang++ not found (install Xcode Command Line Tools)"

# Locate libMoltenVK.dylib to embed in the .app bundle.
MVK=${MOLTENVK_LIB:-}
if [[ -z $MVK && -n ${VULKAN_SDK:-} && -f $VULKAN_SDK/lib/libMoltenVK.dylib ]]; then
    MVK=$VULKAN_SDK/lib/libMoltenVK.dylib
fi
if [[ -z $MVK ]]; then
    for p in \
        /opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib \
        /opt/homebrew/lib/libMoltenVK.dylib \
        /usr/local/opt/molten-vk/lib/libMoltenVK.dylib \
        /usr/local/lib/libMoltenVK.dylib; do
        if [[ -f $p ]]; then MVK=$p; break; fi
    done
fi
[[ -n $MVK && -f $MVK ]] || die "libMoltenVK.dylib not found (run 'brew install molten-vk' or set MOLTENVK_LIB)"

for f in 720.rec 720.spv fury.env fury_menu_eq.bin; do
    [[ -f $ROOT/data/$f ]] || die "missing $ROOT/data/$f"
done

echo "root:        $ROOT"
echo "MoltenVK:    $MVK"
echo "target:      macOS $DEPLOY ($ARCH)"

mkdir -p "$OBJ" "$GEN"

# ---- 1. Present pass shaders -> C header arrays (kPresentVert / kPresentFrag) ----
step "present pass shaders"
compile_spv_header() {
    local src=$1 var=$2 out_h=$3
    if command -v glslangValidator >/dev/null; then
        glslangValidator -V --vn "$var" -o "$out_h" "$src"
    elif command -v glslang >/dev/null; then
        glslang -V --vn "$var" -o "$out_h" "$src"
    elif command -v glslc >/dev/null; then
        local spv="$GEN/$var.spv"
        glslc "$src" -o "$spv"
        python3 - "$spv" "$var" "$out_h" <<'PY'
import struct, sys
spv_path, var, out_h = sys.argv[1], sys.argv[2], sys.argv[3]
data = open(spv_path, "rb").read()
assert len(data) % 4 == 0
words = struct.unpack(f"<{len(data)//4}I", data)
with open(out_h, "w", encoding="utf-8") as f:
    f.write("#pragma once\n#include <cstdint>\n")
    f.write(f"static const uint32_t {var}[{len(words)}] = {{\n")
    for i in range(0, len(words), 8):
        f.write("    " + ", ".join(f"0x{w:08x}u" for w in words[i:i+8]) + ",\n")
    f.write("};\n")
PY
    else
        # Fallback: build vendored third_party/glslang once.
        local gbin="$OUT/glslang/StandAlone/glslang"
        if [[ ! -x $gbin ]]; then
            command -v cmake >/dev/null || die "no glslc/glslangValidator and no cmake to build third_party/glslang"
            local gen_opt=()
            command -v ninja >/dev/null && gen_opt=(-G Ninja)
            cmake -S "$ROOT/third_party/glslang" -B "$OUT/glslang" "${gen_opt[@]}" \
                -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=OFF -DBUILD_EXTERNAL=OFF \
                -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=OFF -DENABLE_PCH=OFF > "$OUT/glslang_cfg.log"
            cmake --build "$OUT/glslang" --target glslang-standalone -j "$(sysctl -n hw.ncpu)" > "$OUT/glslang_build.log"
        fi
        "$gbin" -V --vn "$var" -o "$out_h" "$src"
    fi
}

compile_spv_header "$ROOT/android/jni/present.vert" kPresentVert "$GEN/present_vert.h"
compile_spv_header "$ROOT/android/jni/present.frag" kPresentFrag "$GEN/present_frag.h"

# ---- 2. Compile core C++ and macOS Objective-C++ in parallel ----
step "compiling sources"
CXXFLAGS=(
    -std=c++17 -O2 -Wall -Wno-missing-field-initializers -ffp-contract=off
    "-arch" "$ARCH"
    "-mmacosx-version-min=$DEPLOY"
    "-I$ROOT/third_party/vulkan-headers/include"
    "-I$ROOT/src"
    "-I$ROOT/macos"
    "-I$GEN"
)
OBJCXXFLAGS=("${CXXFLAGS[@]}" -fobjc-arc)

PIDS=()
needs_cc() {
    local src=$1 obj=$2
    [[ ! -f $obj || $src -nt $obj ]] && return 0
    for h in "$ROOT"/src/*.h "$ROOT"/macos/*.h "$GEN"/*.h; do
        [[ -f $h && $h -nt $obj ]] && return 0
    done
    return 1
}
run_cc() {
    local src=$1 obj=$2; shift 2
    needs_cc "$src" "$obj" || return 0
    "$@" -c "$src" -o "$obj" &
    PIDS+=($!)
}

CORE_SRCS=(vk player fury_logic fury_clouds fury_models fury_scene music)
for f in "${CORE_SRCS[@]}"; do
    run_cc "$ROOT/src/$f.cpp" "$OBJ/$f.o" clang++ "${CXXFLAGS[@]}"
done

run_cc "$ROOT/macos/furia_settings.cpp" "$OBJ/furia_settings.o" clang++ "${CXXFLAGS[@]}"

MM_SRCS=(furia_audio furia_renderer furia_settings_window furia_main)
for f in "${MM_SRCS[@]}"; do
    run_cc "$ROOT/macos/$f.mm" "$OBJ/$f.o" clang++ "${OBJCXXFLAGS[@]}"
done

FAIL=0
for pid in "${PIDS[@]}"; do
    wait "$pid" || FAIL=1
done
(( FAIL == 0 )) || die "compilation failed"

# ---- 3. Link binary & assemble FURIA-LWP.app bundle ----
step "linking and assembling FURIA-LWP.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks" "$APP/Contents/Resources/data" "$APP/Contents/Resources/examples"

OBJS=()
for f in "${CORE_SRCS[@]}"; do OBJS+=("$OBJ/$f.o"); done
OBJS+=("$OBJ/furia_settings.o")
for f in "${MM_SRCS[@]}"; do OBJS+=("$OBJ/$f.o"); done

clang++ -arch "$ARCH" "-mmacosx-version-min=$DEPLOY" "${OBJS[@]}" \
    -framework Cocoa \
    -framework QuartzCore \
    -framework CoreGraphics \
    -framework ImageIO \
    -framework IOKit \
    -framework CoreAudio \
    -framework Foundation \
    -o "$APP/Contents/MacOS/furia-lwp"

sed "s|<string>10.14</string>|<string>$DEPLOY</string>|" "$ROOT/macos/Info.plist" > "$APP/Contents/Info.plist"
cp "$MVK" "$APP/Contents/Frameworks/libMoltenVK.dylib"
chmod 755 "$APP/Contents/Frameworks/libMoltenVK.dylib"

for f in 720.rec 720.spv 1080.rec 1080.spv fury.env fury_menu_eq.bin; do
    [[ -f $ROOT/data/$f ]] && cp "$ROOT/data/$f" "$APP/Contents/Resources/data/$f"
done

if [[ -d $ROOT/examples ]]; then
    for f in "$ROOT/examples"/*.points2; do
        [[ -f $f ]] && cp "$f" "$APP/Contents/Resources/examples/"
    done
fi

codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true

step "done"
echo "built: $APP"
du -sh "$APP"
