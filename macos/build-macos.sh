#!/usr/bin/env bash
# FURIA-LWP for macOS in one command, from the repository's root:
#
#   bash macos/build-macos.sh
#
# Output: build/macos/FURIA-LWP.app (self-contained native Metal app bundle with
# data/ and the example models from examples/; zero third-party dependencies).
# Nothing is written outside build/.
#
# Requirements:
#   - Xcode Command Line Tools (clang++, codesign)
#
# Overrides:
#   ARCH=arm64|x86_64|universal          (default: host uname -m)
#   MACOSX_DEPLOYMENT_TARGET=<version>   (default: 11.0 on arm64, 10.14 Mojave on x86_64)
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ARCH=${ARCH:-$(uname -m)}
OUT=$ROOT/build/macos
APP=$OUT/FURIA-LWP.app

die() { echo "error: $*" >&2; exit 1; }
step() { printf '\n== %s\n' "$*"; }

[[ "$(uname -s)" == "Darwin" ]] || die "macos/build-macos.sh must run on macOS"
command -v clang++ >/dev/null || die "clang++ not found (install Xcode Command Line Tools)"

for f in 720.rec fury.env fury_menu_eq.bin; do
    [[ -f $ROOT/data/$f ]] || die "missing $ROOT/data/$f"
done

build_slice() {
    local slice_arch=$1
    local default_deploy=11.0
    [[ $slice_arch == "x86_64" ]] && default_deploy=10.14
    local deploy=${MACOSX_DEPLOYMENT_TARGET:-$default_deploy}
    local obj="$OUT/obj-metal-$slice_arch"
    local bin="$OUT/furia-lwp-$slice_arch"

    mkdir -p "$obj"
    step "compiling native Metal backend ($slice_arch, macOS $deploy+)"

    local cxxflags=(
        -std=c++17 -O2 -Wall -Wno-missing-field-initializers -ffp-contract=off
        -DFURIA_METAL_BACKEND=1
        -Werror=unguarded-availability-new
        "-arch" "$slice_arch"
        "-mmacosx-version-min=$deploy"
        "-I$ROOT/src"
        "-I$ROOT/macos"
    )
    local objcxxflags=("${cxxflags[@]}" -fobjc-arc)

    local pids=()
    needs_cc() {
        local src=$1 o=$2
        [[ ! -f $o || $src -nt $o ]] && return 0
        for h in "$ROOT"/src/*.h "$ROOT"/macos/*.h "$ROOT"/tools/recorder/fury_rec.h; do
            [[ -f $h && $h -nt $o ]] && return 0
        done
        return 1
    }
    run_cc() {
        local src=$1 o=$2; shift 2
        needs_cc "$src" "$o" || return 0
        "$@" -c "$src" -o "$o" &
        pids+=($!)
    }

    local core_srcs=(fury_logic fury_clouds fury_models fury_scene music)
    for f in "${core_srcs[@]}"; do
        run_cc "$ROOT/src/$f.cpp" "$obj/$f.o" clang++ "${cxxflags[@]}"
    done

    run_cc "$ROOT/macos/furia_settings.cpp" "$obj/furia_settings.o" clang++ "${cxxflags[@]}"

    local mm_srcs=(furia_metal_player furia_audio furia_renderer furia_settings_window furia_main furia_screensaver)
    for f in "${mm_srcs[@]}"; do
        run_cc "$ROOT/macos/$f.mm" "$obj/$f.o" clang++ "${objcxxflags[@]}"
    done

    local fail=0
    for pid in ${pids[@]+"${pids[@]}"}; do
        wait "$pid" || fail=1
    done
    (( fail == 0 )) || die "compilation failed ($slice_arch)"

    local objs=()
    for f in "${core_srcs[@]}"; do objs+=("$obj/$f.o"); done
    objs+=("$obj/furia_settings.o")
    for f in "${mm_srcs[@]}"; do
        [[ $f == furia_screensaver ]] || objs+=("$obj/$f.o")
    done

    clang++ -arch "$slice_arch" "-mmacosx-version-min=$deploy" "${objs[@]}" \
        -framework Metal \
        -framework QuartzCore \
        -framework Cocoa \
        -framework CoreGraphics \
        -framework ImageIO \
        -framework IOKit \
        -framework CoreAudio \
        -framework Foundation \
        -o "$bin"

    local saver_objs=()
    for f in "${core_srcs[@]}" furia_settings furia_metal_player furia_audio furia_renderer furia_screensaver; do
        saver_objs+=("$obj/$f.o")
    done
    clang++ -bundle -arch "$slice_arch" "-mmacosx-version-min=$deploy" "${saver_objs[@]}" \
        -framework ScreenSaver -framework Metal -framework QuartzCore -framework Cocoa \
        -framework CoreGraphics -framework ImageIO -framework IOKit -framework CoreAudio -framework Foundation \
        -o "$OUT/furia-saver-$slice_arch"
}

echo "root:   $ROOT"
echo "arch:   $ARCH"

mkdir -p "$OUT"
MIN_PLIST_VER="11.0"
if [[ $ARCH == "universal" ]]; then
    build_slice arm64
    build_slice x86_64
    step "creating universal binary (arm64 + x86_64)"
    lipo -create "$OUT/furia-lwp-arm64" "$OUT/furia-lwp-x86_64" -output "$OUT/furia-lwp-universal"
    FINAL_BIN="$OUT/furia-lwp-universal"
    lipo -create "$OUT/furia-saver-arm64" "$OUT/furia-saver-x86_64" -output "$OUT/furia-saver-universal"
    FINAL_SAVER="$OUT/furia-saver-universal"
    MIN_PLIST_VER="10.14"
else
    build_slice "$ARCH"
    FINAL_BIN="$OUT/furia-lwp-$ARCH"
    FINAL_SAVER="$OUT/furia-saver-$ARCH"
    [[ $ARCH == "x86_64" ]] && MIN_PLIST_VER="${MACOSX_DEPLOYMENT_TARGET:-10.14}" || MIN_PLIST_VER="${MACOSX_DEPLOYMENT_TARGET:-11.0}"
fi

step "assembling FURIA-LWP.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/data" "$APP/Contents/Resources/examples"

cp "$FINAL_BIN" "$APP/Contents/MacOS/furia-lwp"
chmod 755 "$APP/Contents/MacOS/furia-lwp"
sed "s|<string>10.14</string>|<string>$MIN_PLIST_VER</string>|" "$ROOT/macos/Info.plist" > "$APP/Contents/Info.plist"

for f in 720.rec 1080.rec fury.env fury_menu_eq.bin; do
    [[ -f $ROOT/data/$f ]] && cp "$ROOT/data/$f" "$APP/Contents/Resources/data/$f"
done

if [[ -d $ROOT/examples ]]; then
    for f in "$ROOT/examples"/*.points2; do
        [[ -f $f ]] && cp "$f" "$APP/Contents/Resources/examples/"
    done
fi

SAVER=$OUT/FURIA-LWP.saver
rm -rf "$SAVER"
mkdir -p "$SAVER/Contents/MacOS" "$SAVER/Contents/Resources"
cp "$FINAL_SAVER" "$SAVER/Contents/MacOS/FURIA-LWP"
sed "s|<string>10.14</string>|<string>$MIN_PLIST_VER</string>|" "$ROOT/macos/ScreenSaver-Info.plist" > "$SAVER/Contents/Info.plist"
cp -R "$APP/Contents/Resources/data" "$SAVER/Contents/Resources/"
cp -R "$APP/Contents/Resources/examples" "$SAVER/Contents/Resources/"
bash "$ROOT/macos/make-thumbnails.sh" "$APP/Contents/MacOS/furia-lwp" "$SAVER/Contents/Resources"
# Local builds need no signing identity. Distributors set their Developer ID identity.
if [[ -n ${CODE_SIGN_IDENTITY:-} ]]; then
    codesign --force --sign "$CODE_SIGN_IDENTITY" "$APP"
    codesign --force --sign "$CODE_SIGN_IDENTITY" "$SAVER"
fi

step "done"
echo "built: $APP"
du -sh "$APP"
