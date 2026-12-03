#!/usr/bin/env bash
# One profiling run on the phone: cool down, write the switches, open the live
# wallpaper preview for <seconds>, close it, collect.
#
#   FURIA_ANDROID=<furia-android checkout> bash android/prof_run.sh <out dir> <seconds> [switch lines...]
#   e.g. bash android/prof_run.sh D:/.../profile/static 60 prof=1 kind=3
#
# Switch lines go to the app's files/prof.txt (android/jni/furia_prof.h) and are
# removed after the run, so the default stays off. The phone must be awake and
# unlocked, the APK installed, the models pushed. Touches only furia.lwp: run-as,
# force-stop, the preview intent, the back key. Reads sysfs, writes nothing there.
#
# Output in <out dir>: logcat.txt (FURIA-LWP), monitor.txt (every 2 s, device time:
# GPU cur_freq, the thermal cap max_gpuclk and thermal_pwrlevel, gpu_busy_percentage,
# gpuss-0 / cpuss-0 / battery temperatures, Android's thermal status), prof/ (the
# app's tables), switches.txt, cool.txt.
# Cooling: gpuss-0 and cpuss-0 at or below COOL_C (default 36) C, at most COOL_MAX s
# (default 600). Zones are this device's (SM-F956B): checked by type below.
set -uo pipefail
export MSYS_NO_PATHCONV=1
[[ -n ${FURIA_ANDROID:-} ]] || { echo "set FURIA_ANDROID" >&2; exit 1; }
ADB=$(cygpath -m "$FURIA_ANDROID")/toolchain/android/sdk/platform-tools/adb.exe
out=$1; secs=$2; shift 2
mkdir -p "$out/prof"
PKG=furia.lwp
COMP=furia.lwp/.FuriaWallpaperService
Z_GPU=32; Z_CPU=1; Z_BAT=53
types=$("$ADB" shell "cat /sys/class/thermal/thermal_zone$Z_GPU/type /sys/class/thermal/thermal_zone$Z_CPU/type /sys/class/thermal/thermal_zone$Z_BAT/type" | tr -d '\r' | tr '\n' ' ')
[[ $types == "gpuss-0 cpuss-0 battery " ]] || { echo "thermal zones are not gpuss-0 cpuss-0 battery: $types" >&2; exit 1; }
"$ADB" shell "dumpsys window | grep -q 'isKeyguardShowing=true'" && { echo "the phone is locked: stop" >&2; exit 1; }

# No preview left open from before.
if "$ADB" shell "dumpsys activity activities | grep topResumedActivity" | grep -q livepicker; then
    "$ADB" shell input keyevent KEYCODE_BACK; sleep 2
fi
"$ADB" shell am force-stop $PKG

# Cool.
limit=${COOL_MAX:-600}; c=${COOL_C:-36}; t=0
while :; do
    read -r g cpu < <("$ADB" shell "cat /sys/class/thermal/thermal_zone$Z_GPU/temp /sys/class/thermal/thermal_zone$Z_CPU/temp" | tr -d '\r' | tr '\n' ' ')
    (( t == 0 )) && echo "cool: start gpuss-0 $g cpuss-0 $cpu" | tee "$out/cool.txt"
    if (( g <= c * 1000 && cpu <= c * 1000 )); then echo "cool: after $t s gpuss-0 $g cpuss-0 $cpu (limit $c C)" | tee -a "$out/cool.txt"; break; fi
    (( t >= limit )) && { echo "cool: NOT cool after $t s: gpuss-0 $g cpuss-0 $cpu" | tee -a "$out/cool.txt"; break; }
    sleep 10; t=$((t + 10))
done

# Switches.
printf '%s\n' "$@" > "$out/switches.txt"
printf '%s\n' "$@" | "$ADB" shell "run-as $PKG sh -c 'cat > files/prof.txt'"
"$ADB" shell "run-as $PKG rm -rf files/prof"

# Log and monitor.
"$ADB" logcat -v threadtime -T 1 -s FURIA-LWP:V AndroidRuntime:E DEBUG:V libc:F > "$out/logcat.txt" 2>&1 &
logpid=$!
K=/sys/class/kgsl/kgsl-3d0
"$ADB" shell "i=0; while [ \$i -lt $(( secs / 2 + 6 )) ]; do
  echo \"\$(date +%H:%M:%S) cur \$(cat $K/devfreq/cur_freq) cap \$(cat $K/max_gpuclk) pwrlevel \$(cat $K/thermal_pwrlevel) busy \$(cat $K/gpu_busy_percentage) gpuss0 \$(cat /sys/class/thermal/thermal_zone$Z_GPU/temp) cpuss0 \$(cat /sys/class/thermal/thermal_zone$Z_CPU/temp) batt \$(cat /sys/class/thermal/thermal_zone$Z_BAT/temp) status \$(dumpsys thermalservice | grep -m1 'Thermal Status' | tr -dc 0-9)\"
  sleep 2; i=\$((i+1)); done" > "$out/monitor.txt" 2>&1 &
monpid=$!

"$ADB" shell am start -a android.service.wallpaper.CHANGE_LIVE_WALLPAPER \
    --ecn android.service.wallpaper.extra.LIVE_WALLPAPER_COMPONENT $COMP > /dev/null
sleep "$secs"
"$ADB" shell input keyevent KEYCODE_BACK
sleep 4
wait $monpid 2>/dev/null
kill $logpid 2>/dev/null

# Collect, then switches off.
for f in $("$ADB" shell "run-as $PKG ls files/prof" | tr -d '\r'); do
    "$ADB" shell "run-as $PKG cat files/prof/$f" > "$out/prof/$f"
done
"$ADB" shell "run-as $PKG rm -f files/prof.txt"
grep -cE "rate:" "$out/logcat.txt" | sed 's/^/rate lines: /'
