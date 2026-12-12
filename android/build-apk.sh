#!/usr/bin/env bash
# FURIA-LWP for Android in one command, from Git Bash at the repository's root:
#
#   ANDROID_HOME=<sdk> ANDROID_NDK_ROOT=<ndk> JDK_BIN=<jdk>/bin bash android/build-apk.sh
#   FURIA_REF=<FURIA checkout> FURIA_ANDROID=<furia-android checkout> bash android/build-apk.sh
#
# Output in build/android/: furia-lwp.apk (debug-signed), cmake/libfurialwp.so
# (unstripped, for llvm-symbolizer), gen/ (the present pass's SPIR-V), classes/, dex/.
# Nothing is written outside build/.
#
# Tools, used in place; for each piece the first of:
#   clang, lld, llvm-strip  FURIA_LLVM_ROOT; ANDROID_NDK_ROOT (or ANDROID_NDK_HOME):
#                           toolchains/llvm/prebuilt/<host>/; $FURIA_REF/toolchain/llvm
#   sysroot, clang runtime  FURIA_NDK_ROOT; the same NDK prebuilt folder;
#                           $FURIA_ANDROID/toolchain/android/ndk
#   build-tools, android.jar  ANDROID_HOME (or ANDROID_SDK_ROOT); $FURIA_ANDROID/
#                           toolchain/android/sdk. build-tools ANDROID_BUILD_TOOLS, else
#                           37.0.0 if present, else the newest; platforms/android-36.
#   debug key               $FURIA_ANDROID/toolchain/android/debug.keystore;
#                           ~/.android/debug.keystore; else build/android/debug.keystore,
#                           made once with keytool (androiddebugkey, passwords android).
# javac, java, keytool from $JDK_BIN, else PATH. CMake, Ninja, Python on PATH.
# build/glslang/StandAlone/glslang.exe (tools/build.sh) compiles the present pass.
#
# The APK: the manifest and res/ (aapt2), classes.dex, lib/arm64-v8a/libfurialwp.so
# (debug sections stripped, stored, 16 KB aligned), assets/data/ = data/ (records,
# .spv, fury.env, fury_menu_eq.bin; deflated), assets/examples/ = the three example
# models of examples/ (3dbenchy, spot, suzanne; the build fails without them).
# Archive models are fetched at build time unless FURIA_SKIP_MODELS=1. The APK
# seeds these locally; custom models still come from the chosen folder.
#
# Overrides: ANDROID_API_LEVEL (minSdkVersion and the NDK API level, default 24),
# JDK_BIN, FURIA_LLVM_ROOT, FURIA_NDK_ROOT, ANDROID_BUILD_TOOLS.
#
# Release signing: FURIA_RELEASE_KS=<keystore> (FURIA_RELEASE_ALIAS, default furia-lwp)
# signs with that key instead, into build/android/furia-lwp-release.apk; apksigner asks
# for the password on the terminal (once for a PKCS12 keystore) and the signer's DN and
# SHA-256 digest are printed. The password is never in a file, argument or variable here.
set -euo pipefail
export MSYS_NO_PATHCONV=1

ROOT=$(cygpath -m "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)")
die() { echo "error: $*" >&2; exit 1; }
API=${ANDROID_API_LEVEL:-24}
TARGET_SDK=36
OUT=$ROOT/build/android

# Where each piece comes from, first found: the explicit FURIA_* root, then a stock
# SDK / NDK (ANDROID_HOME or ANDROID_SDK_ROOT; ANDROID_NDK_ROOT or ANDROID_NDK_HOME),
# then $FURIA_ANDROID/toolchain/android and $FURIA_REF/toolchain/llvm.
TOOLSET=
[[ -n ${FURIA_ANDROID:-} ]] && TOOLSET=$(cygpath -m "$FURIA_ANDROID")/toolchain/android
STD_SDK=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}
STD_NDK=${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-}}
NDK_PREBUILT=
if [[ -n $STD_NDK ]]; then
    STD_NDK=$(cygpath -m "$STD_NDK")
    [[ -d $STD_NDK/toolchains/llvm/prebuilt ]] \
        || die "ANDROID_NDK_ROOT=$STD_NDK: no toolchains/llvm/prebuilt/ (not an NDK root?)"
    hosts=("$STD_NDK"/toolchains/llvm/prebuilt/*/)
    (( ${#hosts[@]} == 1 )) && [[ -d ${hosts[0]} ]] \
        || die "expected one host under $STD_NDK/toolchains/llvm/prebuilt/, found: ${hosts[*]}"
    NDK_PREBUILT=${hosts[0]%/}
fi
# LLVM: clang, lld, llvm-strip, llvm-readelf (bin/).
if [[ -n ${FURIA_LLVM_ROOT:-} ]]; then LLVM=$FURIA_LLVM_ROOT
elif [[ -n $NDK_PREBUILT ]]; then LLVM=$NDK_PREBUILT
elif [[ -n ${FURIA_REF:-} ]]; then LLVM=$(cygpath -m "$FURIA_REF")/toolchain/llvm
else die "no clang: set ANDROID_NDK_ROOT (a stock NDK), or FURIA_LLVM_ROOT, or FURIA_REF"; fi
# NDK pieces: sysroot/ and lib/clang/<v>/ (the clang runtime). A stock NDK's prebuilt
# host folder holds both, as $FURIA_ANDROID/toolchain/android/ndk does.
if [[ -n ${FURIA_NDK_ROOT:-} ]]; then NDK=$FURIA_NDK_ROOT
elif [[ -n $NDK_PREBUILT ]]; then NDK=$NDK_PREBUILT
elif [[ -n $TOOLSET ]]; then NDK=$TOOLSET/ndk
else die "no NDK: set ANDROID_NDK_ROOT (a stock NDK), or FURIA_NDK_ROOT, or FURIA_ANDROID"; fi
# SDK: build-tools/<v>/ and platforms/android-36/android.jar.
if [[ -n $STD_SDK ]]; then
    SDK=$(cygpath -m "$STD_SDK"); SDK_VAR=ANDROID_HOME
    [[ -n ${ANDROID_HOME:-} ]] || SDK_VAR=ANDROID_SDK_ROOT
elif [[ -n $TOOLSET ]]; then SDK=$TOOLSET/sdk; SDK_VAR=FURIA_ANDROID
else die "no Android SDK: set ANDROID_HOME (or ANDROID_SDK_ROOT), or FURIA_ANDROID"; fi
# build-tools: ANDROID_BUILD_TOOLS, else 37.0.0 when present, else the newest present.
if [[ -n ${ANDROID_BUILD_TOOLS:-} ]]; then BT_VER=$ANDROID_BUILD_TOOLS
elif [[ -d $SDK/build-tools/37.0.0 ]]; then BT_VER=37.0.0
else
    BT_VER=$(ls -1 "$SDK/build-tools" 2>/dev/null | sort -V | tail -n 1 || true)
    [[ -n $BT_VER ]] || die "no $SDK/build-tools/<version>/ (install build-tools, or set $SDK_VAR)"
fi
BT=$SDK/build-tools/$BT_VER
[[ -d $BT ]] || die "no $BT (ANDROID_BUILD_TOOLS=$BT_VER?)"
ANDROID_JAR=$SDK/platforms/android-$TARGET_SDK/android.jar
[[ -f $ANDROID_JAR ]] || die "missing $ANDROID_JAR (install platform android-$TARGET_SDK in the SDK of $SDK_VAR)"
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
for f in "$BT/aapt2.exe" "$BT/zipalign.exe" "$BT/lib/apksigner.jar" "$BT/lib/d8.jar"; do
    [[ -f $f ]] || die "missing $f (build-tools $BT_VER in the SDK of $SDK_VAR; or set ANDROID_BUILD_TOOLS)"
done
for f in "$LLVM/bin/clang.exe" "$LLVM/bin/ld.lld.exe" "$LLVM/bin/llvm-strip.exe" "$LLVM/bin/llvm-readelf.exe"; do
    [[ -f $f ]] || die "missing $f (set ANDROID_NDK_ROOT, FURIA_LLVM_ROOT or FURIA_REF)"
done
[[ -f $GLSLANG ]] || die "missing $GLSLANG (run bash tools/build.sh first)"
for f in "$JAVAC" "$JAVA"; do
    [[ -n $f && ( -f $f || -f $f.exe ) ]] || die "no javac/java (set JDK_BIN to the JDK's bin/)"
done

step() { printf '\n== %s\n' "$*"; }
mkdir -p "$OUT"

# Debug key: $FURIA_ANDROID's, else ~/.android/debug.keystore, else one made here once
# (build/android/debug.keystore, the standard debug parameters) and kept for later builds.
KEYSTORE=
if [[ -z $RELEASE_KS ]]; then
    if [[ -n $TOOLSET && -f $TOOLSET/debug.keystore ]]; then KEYSTORE=$TOOLSET/debug.keystore
    elif [[ -f $HOME/.android/debug.keystore ]]; then KEYSTORE=$(cygpath -m "$HOME/.android/debug.keystore")
    else
        KEYSTORE=$OUT/debug.keystore
        if [[ ! -f $KEYSTORE ]]; then
            KEYTOOL=$(dirname "$JAVA")/keytool
            [[ -f $KEYTOOL || -f $KEYTOOL.exe ]] || die "no keytool beside $JAVA (set JDK_BIN)"
            echo "debug key: none found; making $KEYSTORE (alias androiddebugkey, passwords android)"
            "$KEYTOOL" -genkeypair -keystore "$KEYSTORE" -storetype PKCS12 -storepass android \
                -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
                -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1 \
                || { rm -f "$KEYSTORE"; die "keytool could not make $KEYSTORE"; }
        fi
    fi
fi

echo "clang:       $LLVM"
echo "NDK:         $NDK"
echo "SDK:         $SDK (build-tools $BT_VER)"
if [[ -n $KEYSTORE ]]; then echo "debug key:   $KEYSTORE"; fi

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
    f=$ROOT/examples/$n.points2
    [[ -f $f ]] || die "missing $f (the example models, tracked in examples/)"
    assets+=("assets/examples/$n.points2=$f")
done
# Download once while building; the APK needs no Internet permission. Failure
# leaves the examples/manual-folder workflow available. Never track these files.
MODEL_PACK=$(mktemp -d "$OUT/model-pack.XXXXXX")
trap 'rm -rf "$MODEL_PACK"' EXIT
if [[ ${FURIA_SKIP_MODELS:-0} != 1 ]] && python "$ROOT/tools/fetch_models.py" "$MODEL_PACK"; then
    while IFS= read -r f; do
        assets+=("assets/models/${f#"$MODEL_PACK/"}=$f")
    done < <(find "$MODEL_PACK" -type f -name '*.points2')
else
    echo "Archive models omitted: packaging examples only" >&2
fi
python "$ROOT/android/apk_add.py" "$OUT/unaligned.apk" --stored "lib/arm64-v8a/libfurialwp.so=$APK_LIB" \
    --deflated "classes.dex=$OUT/dex/classes.dex" "${assets[@]}"
rm -rf "$MODEL_PACK"
trap - EXIT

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
echo "models in the APK (examples plus the verified archive when available):"
python -c "import sys,zipfile; [print(' ', i.filename, i.file_size) for i in zipfile.ZipFile(sys.argv[1]).infolist() if i.filename.lower().endswith('.points2') or i.filename.startswith('assets/examples/')]" "$APK"

step "done"
ls -l "$APK" | awk '{print $5, $NF}'
