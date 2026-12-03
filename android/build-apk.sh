#!/usr/bin/env bash
# FURIA-LWP for Android in one command, from Git Bash at the repository's root:
#
#   FURIA_REF=<FURIA checkout> FURIA_ANDROID=<furia-android checkout> bash android/build-apk.sh
#
# Output in build/android/: furia-lwp.apk (signed with furia-android's debug key),
# cmake/libfurialwp.so (unstripped, for llvm-symbolizer), gen/ (the present pass's
# SPIR-V), classes/, dex/. Nothing is written under either checkout.
#
# Tools, used in place: $FURIA_REF/toolchain/llvm (clang, lld); from
# $FURIA_ANDROID/toolchain/android: ndk/ (sysroot, clang runtime), sdk/build-tools/37.0.0
# (aapt2, zipalign, apksigner, d8), sdk/platforms/android-36/android.jar,
# debug.keystore. javac and java from $JDK_BIN, else PATH. CMake, Ninja, Python on
# PATH. build/glslang/StandAlone/glslang.exe (tools/build.sh) compiles the present pass.
#
# The APK: the manifest and res/ (aapt2), classes.dex, lib/arm64-v8a/libfurialwp.so
# (debug sections stripped, stored, 16 KB aligned), assets/data/ = data/ (records,
# .spv, fury.env, fury_menu_eq.bin; deflated). No model and no game file: models
# are pushed to the device (android/README.md).
#
# Overrides: ANDROID_API_LEVEL (minSdkVersion and the NDK API level, default 24),
# JDK_BIN, FURIA_LLVM_ROOT, FURIA_NDK_ROOT.
set -euo pipefail
export MSYS_NO_PATHCONV=1

ROOT=$(cygpath -m "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)")
[[ -n ${FURIA_REF:-} || -n ${FURIA_LLVM_ROOT:-} ]] || { echo "error: set FURIA_REF (the FURIA checkout: its toolchain/llvm)" >&2; exit 1; }
[[ -n ${FURIA_ANDROID:-} ]] || { echo "error: set FURIA_ANDROID (the furia-android checkout: its toolchain/android)" >&2; exit 1; }
TOOLSET=$(cygpath -m "$FURIA_ANDROID")/toolchain/android
LLVM=${FURIA_LLVM_ROOT:-$(cygpath -m "${FURIA_REF:-}")/toolchain/llvm}
NDK=${FURIA_NDK_ROOT:-$TOOLSET/ndk}
API=${ANDROID_API_LEVEL:-24}
TARGET_SDK=36
BT=$TOOLSET/sdk/build-tools/37.0.0
ANDROID_JAR=$TOOLSET/sdk/platforms/android-$TARGET_SDK/android.jar
KEYSTORE=$TOOLSET/debug.keystore
OUT=$ROOT/build/android
GLSLANG=$ROOT/build/glslang/StandAlone/glslang.exe

if [[ -n ${JDK_BIN:-} ]]; then
    JAVAC=$JDK_BIN/javac; JAVA=$JDK_BIN/java
else
    JAVAC=$(command -v javac || true); JAVA=$(command -v java || true)
fi
for f in "$BT/aapt2.exe" "$BT/zipalign.exe" "$BT/lib/apksigner.jar" "$BT/lib/d8.jar" "$ANDROID_JAR" "$KEYSTORE" \
         "$LLVM/bin/clang.exe" "$LLVM/bin/llvm-strip.exe" "$GLSLANG"; do
    [[ -f $f ]] || { echo "error: missing $f" >&2; exit 1; }
done
for f in "$JAVAC" "$JAVA"; do
    [[ -n $f && ( -f $f || -f $f.exe ) ]] || { echo "error: no javac/java (set JDK_BIN)" >&2; exit 1; }
done

step() { printf '\n== %s\n' "$*"; }
mkdir -p "$OUT"

step "present pass (glslang)"
mkdir -p "$OUT/gen"
"$GLSLANG" -V --vn kPresentVert -o "$OUT/gen/present_vert.h" "$ROOT/android/jni/present.vert"
"$GLSLANG" -V --vn kPresentFrag -o "$OUT/gen/present_frag.h" "$ROOT/android/jni/present.frag"
"$GLSLANG" -V --vn kProfFlatFrag -o "$OUT/gen/prof_flat_frag.h" "$ROOT/android/jni/prof_flat.frag"

step "native library (API $API)"
cmake -G Ninja -S "$ROOT/android" -B "$OUT/cmake" \
      -DCMAKE_TOOLCHAIN_FILE="$ROOT/android/toolchain-arm64.cmake" \
      -DCMAKE_BUILD_TYPE=None \
      -DFURIA_LLVM_ROOT="$LLVM" -DFURIA_NDK_ROOT="$NDK" -DANDROID_API_LEVEL="$API" \
      -DFURIA_GEN_DIR="$OUT/gen" > "$OUT/cmake_configure.log"
cmake --build "$OUT/cmake"
LIB=$OUT/cmake/libfurialwp.so
APK_LIB=$OUT/lib/arm64-v8a/libfurialwp.so
mkdir -p "$(dirname "$APK_LIB")"
"$LLVM/bin/llvm-strip.exe" --strip-debug -o "$APK_LIB" "$LIB"
"$LLVM/bin/llvm-readelf.exe" -d "$APK_LIB" | grep -E "NEEDED" || true
"$LLVM/bin/llvm-readelf.exe" -lW "$APK_LIB" | grep -E "LOAD" || true

step "java (javac, d8)"
rm -rf "$OUT/classes" "$OUT/dex"
mkdir -p "$OUT/classes" "$OUT/dex"
"$JAVAC" --release 11 -Xlint:-options -cp "$ANDROID_JAR" -d "$OUT/classes" \
    "$ROOT/android/java/furia/lwp/FuriaWallpaperService.java"
classes=()
while IFS= read -r c; do classes+=("$OUT/classes/${c#./}"); done < <(cd "$OUT/classes" && find . -name '*.class')
"$JAVA" -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 --release --min-api "$API" --lib "$ANDROID_JAR" \
    --output "$OUT/dex" "${classes[@]}"

step "package (aapt2; dex, library, assets added)"
rm -f "$OUT/res.zip" "$OUT/unaligned.apk" "$OUT/aligned.apk"
"$BT/aapt2.exe" compile --dir "$ROOT/android/res" -o "$OUT/res.zip"
"$BT/aapt2.exe" link -o "$OUT/unaligned.apk" --manifest "$ROOT/android/AndroidManifest.xml" -I "$ANDROID_JAR" \
    "$OUT/res.zip" --min-sdk-version "$API" --target-sdk-version "$TARGET_SDK"
assets=()
for f in "$ROOT"/data/*; do assets+=("assets/data/$(basename "$f")=$f"); done
python "$ROOT/android/apk_add.py" "$OUT/unaligned.apk" --stored "lib/arm64-v8a/libfurialwp.so=$APK_LIB" \
    --deflated "classes.dex=$OUT/dex/classes.dex" "${assets[@]}"

step "align (zipalign -P 16)"
"$BT/zipalign.exe" -f -P 16 4 "$OUT/unaligned.apk" "$OUT/aligned.apk"
"$BT/zipalign.exe" -c -P 16 -v 4 "$OUT/aligned.apk" | grep -E "\.so|Verification"

step "sign (debug key)"
APK=$OUT/furia-lwp.apk
apksigner() { "$JAVA" -Xmx1024M -Xss1m --enable-native-access=ALL-UNNAMED -jar "$BT/lib/apksigner.jar" "$@"; }
apksigner sign --ks "$KEYSTORE" --ks-pass pass:android --ks-key-alias androiddebugkey --key-pass pass:android \
    --out "$APK" "$OUT/aligned.apk"
apksigner verify --verbose "$APK" | grep -E "^Verifies|^Verified using v[23]" || true
rm -f "$OUT/unaligned.apk" "$OUT/aligned.apk"

step "manifest as packaged"
"$BT/aapt2.exe" dump badging "$APK" | grep -iE "^package|sdkVersion|uses-feature|application-label|native-code" || true

step "done"
ls -l "$APK" | awk '{print $5, $NF}'
