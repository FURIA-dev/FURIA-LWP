# FURIA-LWP for Android (stage 1)

The backdrop as a standard live wallpaper (`furia.lwp/.FuriaWallpaperService`),
drawn by the same core as Windows (`src/`: logic, scene, clouds, models, player),
compiled for arm64. No settings, no music (the pin), 720p record only.

## Build

From the repository root in Git Bash, after `bash tools/build.sh` (its glslang
compiles the present pass):

```bash
FURIA_REF=<FURIA checkout> FURIA_ANDROID=<furia-android checkout> \
JDK_BIN=<jdk>/bin bash android/build-apk.sh      # -> build/android/furia-lwp.apk
```

Used in place, nothing written there: `$FURIA_REF/toolchain/llvm` (clang, lld),
`$FURIA_ANDROID/toolchain/android` (NDK sysroot and clang runtime, build-tools
37.0.0, `android-36/android.jar`, `debug.keystore`). `JDK_BIN` falls back to PATH.
minSdk 24 (`ANDROID_API_LEVEL`), targetSdk 36; Vulkan 1.3 required by the renderer.

## Run

```bash
adb install -r build/android/furia-lwp.apk
adb shell mkdir -p /sdcard/Android/data/furia.lwp/files/models/Fury
adb push models/Fury/. /sdcard/Android/data/furia.lwp/files/models/Fury/
adb shell am start -a android.service.wallpaper.CHANGE_LIVE_WALLPAPER \
    --ecn android.service.wallpaper.extra.LIVE_WALLPAPER_COMPONENT furia.lwp/.FuriaWallpaperService
adb logcat -s FURIA-LWP
```

(`MSYS_NO_PATHCONV=1` in Git Bash.) Models never go into the APK: the default set
is `models/Fury` under the app's external files dir, the same layout as `models/`
on Windows. Without models the surface stays black; they are looked for again
each time the wallpaper is shown.

## Profiling (off by default)

```bash
FURIA_ANDROID=... bash android/prof_run.sh <out dir> <seconds> prof=1 [kind=2] [seed=1] [glitch=0] ...
```

Cools the phone, writes the switches to the app's `files/prof.txt` (removed
afterwards), opens the preview, logs GPU clock, cap and temperatures every 2 s,
pulls the tables. Switches and what the timestamps mean: `jni/furia_prof.h`;
`merge=0` draws each glitch strip run a pass a draw, as before 12-03 (the A/B
of `Player::merge_runs`); `depth_drop=0` keeps draw 1's dead depth attachment;
`p_*` and `stats=1` are the particle draw's experiments (they change pixels).

## How it works

- `jni/furia_lwp.cpp`: one renderer per process; a render thread per Engine
  surface; only the Engine shown last draws (serialised: the Vulkan entry points
  are process globals, and one animation is shared). Hidden: the thread sleeps,
  no frames. The last Engine gone frees the GPU side.
- Present: the 1280x720 output drawn over the swapchain image by one triangle
  (`jni/present.vert/.frag`), scaled to cover (16:9 kept, overflow cropped,
  centred, linear), pre-rotated to `currentTransform`. FIFO, paced at 60 fps by
  our clock, `ANativeWindow_setFrameRate(60)` on API 30+.
- Data: `data/` packed as `assets/data/`; the 720p record, its `.spv` and
  `fury.env` copied once to the app's files dir (again on a new install).
- Log (tag `FURIA-LWP`): device, driver, surface size and transform, swapchain,
  record, models, a rate line every 5 s (fps, CPU of the render thread and the
  process, the fence wait = GPU time, slots missed), pause and resume, live
  object counts at teardown.
