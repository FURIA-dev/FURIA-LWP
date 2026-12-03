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
# .spv, fury.env, fury_menu_eq.bin; deflated), assets/examples/ = the three CC0 example
# models of models/User/CC0/ (3dbenchy, spot, suzanne; the build fails without them).
# No other model and no game file: the user's models come from the folder they pick
# (android/README.md).
#
# Overrides: ANDROID_API_LEVEL (minSdkVersion and the NDK API level, default 24),
# JDK_BIN, FURIA_LLVM_ROOT, FURIA_NDK_ROOT.
#
# Release signing: FURIA_RELEASE_KS=<keystore> (FURIA_RELEASE_ALIAS, default furia-lwp)
# signs with that key instead, into build/android/furia-lwp-release.apk; apksigner asks
# for the password on the terminal (once for a PKCS12 keystore) and the signer's DN and
# SHA-256 digest are printed. The password is never in a file, argument or variable here.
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
RELEASE_KS=
RELEASE_ALIAS=${FURIA_RELEASE_ALIAS:-furia-lwp}
if [[ -n ${FURIA_RELEASE_KS:-} ]]; then
    [[ -f $FURIA_RELEASE_KS ]] || { echo "error: FURIA_RELEASE_KS: no such keystore file" >&2; exit 1; }
    RELEASE_KS=$(cygpath -m "$FURIA_RELEASE_KS")
fi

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

step "resources (aapt2: the manifest, res/, R.java)"
rm -rf "$OUT/res.zip" "$OUT/unaligned.apk" "$OUT/aligned.apk" "$OUT/gen/java"
mkdir -p "$OUT/gen/java"
"$BT/aapt2.exe" compile --dir "$ROOT/android/res" -o "$OUT/res.zip"
"$BT/aapt2.exe" link -o "$OUT/unaligned.apk" --manifest "$ROOT/android/AndroidManifest.xml" -I "$ANDROID_JAR" \
    "$OUT/res.zip" --min-sdk-version "$API" --target-sdk-version "$TARGET_SDK" --java "$OUT/gen/java"

step "java (javac, d8): java/ and R.java"
rm -rf "$OUT/classes" "$OUT/dex"
mkdir -p "$OUT/classes" "$OUT/dex"
sources=()
while IFS= read -r f; do sources+=("$f"); done < <(find "$ROOT/android/java" "$OUT/gen/java" -name '*.java')
"$JAVAC" --release 11 -Xlint:-options -cp "$ANDROID_JAR" -d "$OUT/classes" "${sources[@]}"
classes=()
while IFS= read -r c; do classes+=("$OUT/classes/${c#./}"); done < <(cd "$OUT/classes" && find . -name '*.class')
"$JAVA" -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 --release --min-api "$API" --lib "$ANDROID_JAR" \
    --output "$OUT/dex" "${classes[@]}"

step "package (dex, library, assets added)"
assets=()
for f in "$ROOT"/data/*; do assets+=("assets/data/$(basename "$f")=$f"); done
# The example models (ModelFolder.EXAMPLES), these three only.
for n in 3dbenchy spot suzanne; do
    f=$ROOT/models/User/CC0/$n.points2
    [[ -f $f ]] || { echo "error: missing $f (the example models: models/User/CC0/, CC0, kept out of git)" >&2; exit 1; }
    assets+=("assets/examples/$n.points2=$f")
done
python "$ROOT/android/apk_add.py" "$OUT/unaligned.apk" --stored "lib/arm64-v8a/libfurialwp.so=$APK_LIB" \
    --deflated "classes.dex=$OUT/dex/classes.dex" "${assets[@]}"

step "align (zipalign -P 16)"
"$BT/zipalign.exe" -f -P 16 4 "$OUT/unaligned.apk" "$OUT/aligned.apk"
"$BT/zipalign.exe" -c -P 16 -v 4 "$OUT/aligned.apk" | grep -E "\.so|Verification"

apksigner() { "$JAVA" -Xmx1024M -Xss1m --enable-native-access=ALL-UNNAMED -jar "$BT/lib/apksigner.jar" "$@"; }
if [[ -n $RELEASE_KS ]]; then
    step "sign (release key, alias $RELEASE_ALIAS)"
    APK=$OUT/furia-lwp-release.apk
    rm -f "$APK"
    # apksigner asks for the password itself (no --ks-pass: it reads one line, from the
    # console when Java has one, else from stdin) and tries it for the key too (no
    # --key-pass), so a PKCS12 keystore is asked once. Under mintty Java sees no console
    # and would echo the line: echo is turned off on our terminal for the prompt.
    tty_echo_off=0
    if [[ -t 0 ]] && stty -echo 2>/dev/null; then
        tty_echo_off=1; trap 'stty echo 2>/dev/null' EXIT
    fi
    sign_rc=0
    apksigner sign --ks "$RELEASE_KS" --ks-key-alias "$RELEASE_ALIAS" --out "$APK" "$OUT/aligned.apk" || sign_rc=$?
    if (( tty_echo_off )); then stty echo 2>/dev/null; trap - EXIT; echo; fi
    (( sign_rc == 0 )) || { echo "error: apksigner sign failed ($sign_rc)" >&2; exit 1; }
    apksigner verify --verbose "$APK" | grep -E "^Verifies|^Verified using v[23]" || true
    echo "signer (note the SHA-256 fingerprint):"
    apksigner verify --print-certs "$APK" | grep -E "certificate DN|certificate SHA-256 digest"
else
    step "sign (debug key)"
    APK=$OUT/furia-lwp.apk
    apksigner sign --ks "$KEYSTORE" --ks-pass pass:android --ks-key-alias androiddebugkey --key-pass pass:android \
        --out "$APK" "$OUT/aligned.apk"
    apksigner verify --verbose "$APK" | grep -E "^Verifies|^Verified using v[23]" || true
fi
rm -f "$OUT/unaligned.apk" "$OUT/aligned.apk"

step "manifest as packaged"
"$BT/aapt2.exe" dump badging "$APK" | grep -iE "^package|sdkVersion|uses-feature|uses-permission|application-label|launchable|native-code" || true
echo "permissions (exactly RECORD_AUDIO and MODIFY_AUDIO_SETTINGS expected):"
"$BT/aapt2.exe" dump permissions "$APK"
echo "models in the APK (the three examples expected, nothing else):"
python -c "import sys,zipfile; [print(' ', i.filename, i.file_size) for i in zipfile.ZipFile(sys.argv[1]).infolist() if i.filename.lower().endswith('.points2') or i.filename.startswith('assets/examples/')]" "$APK"

step "done"
ls -l "$APK" | awk '{print $5, $NF}'
