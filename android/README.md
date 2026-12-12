# FURIA-LWP for Android (stage 1)

The backdrop as a standard live wallpaper (`furia.lwp/.FuriaWallpaperService`),
drawn by the same core as Windows (`src/`: logic, scene, clouds, models, player),
compiled for arm64, with a settings screen (the Windows build's settings window and
tray, plus a few Android rows). Music: the menu theme, the phone's own output, or none.

## Settings

`SettingsActivity`, one scrolling list of platform widgets (no AndroidX), light or
dark with the system. Reached from the launcher icon (the alias `.Launcher`), from the
live wallpaper preview's settings button (`res/xml/wallpaper.xml` `settingsActivity`)
and from the system's app info where the phone links `APPLICATION_PREFERENCES`.
"Set as wallpaper" opens the live wallpaper preview of our service
(`ACTION_CHANGE_LIVE_WALLPAPER`), else the live wallpaper chooser, else a message: on
One UI the system picker lists no live wallpapers.

**Permissions and the icon.** The APK declares exactly `RECORD_AUDIO` (runtime, asked
for only when "Audio playing on this phone" is chosen) and `MODIFY_AUDIO_SETTINGS`
(normal; a Visualizer on session 0 needs it); `build-apk.sh` prints `aapt2 dump
permissions`. "Show app icon" off disables the `.Launcher` alias
(`setComponentEnabledSetting`, `DONT_KILL_APP`). Since Android 10 a launcher shows a
synthesized icon for an app without a launcher activity that declares any permission,
granted or not: so hiding works only on Android 9 and older (the row says so there).

**Storage.** `files/settings.ini` (internal files dir), written by
`java/furia/lwp/Settings.java`, read natively by `jni/furia_settings.cpp`: the Windows
build's `settings.ini` format, sections, keys and value meanings
(`src/wallpaper_main.cpp` `load_settings` / `save_settings`), so a file can move
between the two. Keys the phone does not use (`fps`, `[pause]`, any other) are kept as
found. CRLF, written to `.new` and renamed.

| Section | Key | Type | Default | |
|---|---|---|---|---|
| display | resolution | 720 / 1080 | 720 | new record (prepared anew) |
| display | glitch | 0 / 1 | 1 | in place |
| effects | music, particle_pulse, glow_pulse, wave, start_pulse, colour_ramp, fog, dof, camera_motion, paths_static, paths_morph, paths_dynamic, trail, exposure, start_effect | 0 / 1 | 1 | in place |
| effects | glow, band, scanlines, bloom | 0 / 1 | 1 | new player and scene (`FuryScene::shape_differs`) |
| colours | mode | game / hue / custom | game | in place |
| colours | hue | degrees | 0 | in place |
| colours | particles, ramp | `<hue> <saturation>` (-1: the game colour's) | -1 -1 | in place |
| music | source | menu / pc / none (`pc`: Windows' PC audio there, the phone's output here; the old key `pc=1` read as there) | menu | in place |
| music | pc_response | 0.25..8: bands 10..12 raised to it (the slider, as on Windows: 1.0..4.0 by 0.1; enabled while the source is pc) | 2 | in place |
| models | count, model1..modelN | entries relative to `models/` (`%XX` UTF-8 escapes) | 1, Fury | new player and scene when the files differ |
| models | hold_seconds, morph_wait_seconds | seconds (the Windows sliders' steps) | 0 (the game's) | in place |
| android | pause_battery_saver | 0 / 1 | 0 | at once |
| android | free_after_minutes | 5 / 10 / 15 / 30 / 45 / 60 | 30 | the next screen off ("Memory" below) |

No Apply: each change is written at once and `nativeSettingsChanged` tells the
wallpaper (the screen runs in the service's process); it takes the file before its
next frame drawn, i.e. when it is shown again (`furia_lwp.cpp` `apply_settings`,
mirroring `play()`'s handling of the Windows Apply). Models: nothing ticked, or a
selection that names nothing in the root, plays the default set, Fury; no Fury either:
every model of the root (Android only, in `furia_lwp.cpp` `model_set`; the screen ticks
what plays and says so). Default restores the game's settings as the
Windows window does (resolution, battery saver pause, app icon, the free-memory
time and the model folder kept). Battery saver: `PowerManager.isPowerSaveMode()` through a receiver
registered at run time; while it is on and the setting is on, no frame is drawn and
the last one stays (a surface new to it draws ~2 s first, 120 frames, so the still is a formed frame). The switch `saver=1`
(`files/prof.txt`) takes the saver as on, for tests.

## Music: audio playing on this phone

`[music] source=pc`, the Windows build's key and value for its PC audio, so the files
stay interchangeable. Windows: WASAPI loopback of the default output, a continuous
stream into `FuryAnalyser` (src/music.h: mid of L / R at 48 kHz, 1024-point Hann FFT,
the game's 16 band labels, a block every 512 samples = 93.75 a second), the last block
through `FuryBandNormaliser` with the frame's dt, `pc_response` on bands 10..12, into
`FuryBackdrop::set_bands`; 100 ms without data: blocks of 0.

The phone (`java/furia/lwp/AudioCapture.java`, `jni/furia_audio.cpp`): an app gets no
output stream, only `android.media.audiofx.Visualizer` on the output mix (session 0):
snapshots of 8-bit mono waveform, the largest capture size (1024) at the highest rate
the device reports (`getMaxCaptureRate`), scaling NORMALIZED. Each snapshot is one
analyser window (resampled to 48 kHz if it is not; its last 1024 samples as both
channels) through the same `FuryAnalyser` (a copy: src/music.cpp includes windows.h);
the frame takes the levels linearly between the last two snapshots' blocks (one
snapshot interval of delay), then the same normaliser, `pc_response` and
`set_bands`. 250 ms without a snapshot: blocks of 0. The peak / RMS measurement is
not used (the bands need the spectrum).

The Visualizer exists only while the source is chosen and `[effects] music` is on,
`RECORD_AUDIO` is granted, an Engine is visible, the battery saver pause does not hold,
and `AudioManager.isMusicActive()` (asked once a second, only while the rest holds;
never while hidden); released otherwise. All on one thread, `furia-audio`. A failed
creation is tried again after 10 s. Logged: `audio: capture on: ...` / `capture off`.

Screen: tapping the option with the permission granted chooses it; else a popup (Cancel
keeps the previous choice; Request permission: the system prompt, granted chooses it).
Asked before, not granted and `shouldShowRequestPermissionRationale` false: greyed with
a line under it; a tap asks again (the system answers at once unless the permission was
reset, then it prompts). The permission revoked while chosen: back to the menu theme,
written and the wallpaper told (at the screen's resume and in the service).

## Model folder

The user picks a folder through the system's picker (Storage Access Framework:
`ACTION_OPEN_DOCUMENT_TREE`, a persisted grant, `DocumentsContract` queries; no
permission). It is the model root, laid out as `models/` on Windows: one sub-folder per
set, `.points2` files at any depth. Its URI is in the app's SharedPreferences (`furia`,
`model_tree`), not in `settings.ini`. `java/furia/lwp/ModelFolder.java`:

- **Mirror.** The native side reads plain paths: the tree's `.points2` files are copied to
  `files/models/` (internal) at the same relative paths, again when size or last-modified
  time changes (`files/models.idx`); files gone from the tree are removed there. A tree
  that cannot be read (grant revoked, card removed) leaves the mirror as it is; its row
  reads "(unavailable)".
- **Syncs**, one at a time on a background thread: at the service's creation, each time
  the settings screen shows (the screen rebuilt when the sync changed something) and when
  a folder is confirmed. One that changed a file or the root calls `nativeModelsChanged`:
  applied before the next frame, as a settings change.
- **Root, in this order:** a folder stored: its mirror when it holds a model; no folder
  stored: the old `Android/data/furia.lwp/files/models/` when it holds a model (versions
  up to 0.2 read there); else the bundled models, copied from the APK to
  `files/examples/` (the three examples are under `Examples/`). Never black for lack of models.
- **First start** (no folder stored): the settings screen opens on the folder dialog
  (Choose: the picker, the dialog stays; Confirm selection: once a folder is picked).
  Back dismisses it until the next start of the screen. The row "Model folder" (above
  Default) opens it again.
- **On confirm:** a tree with no `.points2` anywhere is seeded with the bundled
  Internet Archive pack, or the three examples when the pack is unavailable.
  A tree with any model is preserved. A provider that cannot accept files gets
  a message; the built-in models remain available.
- **Examples:** `examples/` at the repository root (3dbenchy: public domain; spot: CC0;
  suzanne: GPL v2 or later; their own licences, not the repository's; credits, sources
  and the `convert_model.py` lines in `examples/README.md`; ~2.5 MB), packed as
  `assets/examples/` by `build-apk.sh`, which fails without them. By default the build also downloads the checksum-pinned
  [Internet Archive pack](https://archive.org/details/futuristicshipmodels) into
  a temporary directory under `build/` and packs it as `assets/models/`. Set
  `FURIA_SKIP_MODELS=1` for an examples-only APK. A download failure also uses
  examples. Downloaded models remain ignored by git; the installed app needs
  no Internet permission. See [setup](../docs/SETUP.md) for manual installation.

## Build

From the repository root in Git Bash, after `bash tools/build.sh` (its glslang
compiles the present pass). CMake, Ninja and Python on PATH; a JDK (`JDK_BIN`, else
PATH). Output: `build/android/furia-lwp.apk`; nothing is written outside `build/`.

With a stock Android SDK and NDK (Android Studio's, or the command-line tools):

```bash
ANDROID_HOME=<sdk> ANDROID_NDK_ROOT=<ndk> JDK_BIN=<jdk>/bin bash android/build-apk.sh
```

- SDK (`ANDROID_HOME`, or `ANDROID_SDK_ROOT`): `platforms/android-36` and a
  `build-tools/<version>` (aapt2, zipalign, apksigner, d8): `ANDROID_BUILD_TOOLS` if
  set, else 37.0.0 if present, else the newest.
- NDK (`ANDROID_NDK_ROOT`, or `ANDROID_NDK_HOME`): clang, lld, llvm-strip, the sysroot
  and the clang runtime, all from `toolchains/llvm/prebuilt/<host>/`; no other LLVM.
  The NDK's own CMake toolchain file is not used (`android/toolchain-arm64.cmake`).
- Debug key: `~/.android/debug.keystore` (Android Studio's) if there, else
  `build/android/debug.keystore`, made once by keytool (alias `androiddebugkey`,
  passwords `android`) and kept. An APK signed by another key does not install over
  this one (`adb uninstall furia.lwp` first, losing the app's settings).

With the FURIA checkouts (the maintainer's layout):

```bash
FURIA_REF=<FURIA checkout> FURIA_ANDROID=<furia-android checkout> \
JDK_BIN=<jdk>/bin bash android/build-apk.sh
```

Used in place: `$FURIA_REF/toolchain/llvm` (clang, lld), `$FURIA_ANDROID/toolchain/android`
(NDK sysroot and clang runtime, build-tools 37.0.0, `android-36/android.jar`,
`debug.keystore`).

Each piece is taken from the first that is set: `FURIA_LLVM_ROOT` (an LLVM's root,
`bin/clang`) and `FURIA_NDK_ROOT` (`sysroot/`, `lib/clang/<v>/`), then the stock SDK and
NDK, then `$FURIA_ANDROID` / `$FURIA_REF`. The paths used are printed first. The debug key
is `$FURIA_ANDROID`'s whenever that is set.
minSdk 24 (`ANDROID_API_LEVEL`), targetSdk 36; Vulkan 1.3 required by the renderer.

**Release signing.** The default is the debug key above. With a keystore of your own:

```bash
FURIA_RELEASE_KS=<path to your keystore> [FURIA_RELEASE_ALIAS=furia-lwp] \
FURIA_REF=... FURIA_ANDROID=... JDK_BIN=... bash android/build-apk.sh
                                                  # -> build/android/furia-lwp-release.apk
```

`apksigner` asks for the password on the terminal (not echoed; tried for the key too,
so a PKCS12 keystore is asked once); it is never passed in a file, an argument or a
variable. A missing keystore fails before the build. Printed after signing: the
signer's DN and SHA-256 digest, the fingerprint to keep. `furia-lwp.apk` is left as it
was.

## Run

```bash
adb install -r build/android/furia-lwp.apk
adb push models/Fury/. /sdcard/<picked folder>/Fury/     # e.g. /sdcard/Pictures/Furia
adb shell am start -a android.service.wallpaper.CHANGE_LIVE_WALLPAPER \
    --ecn android.service.wallpaper.extra.LIVE_WALLPAPER_COMPONENT furia.lwp/.FuriaWallpaperService
adb logcat -s FURIA-LWP
```

(`MSYS_NO_PATHCONV=1` in Git Bash.) Push into the picked folder (on shared storage,
`/sdcard/...` is the "Internal storage/..." the row shows); the files are taken at the
next sync: open the settings screen, or restart the service. The old place,
`/sdcard/Android/data/furia.lwp/files/models/<set>/`, still works only while no folder
is picked.

## Memory

- **A hidden Engine's swapchain** is released after 30 s hidden (`furia_lwp.cpp`
  `render_thread`: the hidden wait times out once; the surface stays) and made anew by
  the first frame when shown. `files/prof.txt` `swap_release=0` keeps it (read when the
  renderer is made: a service restart, no rebuild of the APK). Log: `memory: engine N:
  swapchain released after 30 s hidden`.
- **The whole renderer** (player, scene, device and instance, every Engine's surface
  and swapchain; about 400 MB) is released at deep idle (`ACTION_DEVICE_IDLE_MODE_CHANGED`
  with `isDeviceIdleMode()`) or when the screen has been off for `[android]
  free_after_minutes`, whichever first (`java/furia/lwp/MemoryRelease.java`,
  `nativeReleaseRenderer`). The timer: a non-wakeup `AlarmManager` `ELAPSED_REALTIME`
  alarm with a listener, set at `ACTION_SCREEN_OFF` (or at the service's start with the
  screen off), cancelled at `ACTION_SCREEN_ON`; it never wakes the phone and holds no
  wakelock (one due in sleep fires at the next wake). The period is read at each screen
  off. Refused while an Engine is visible; under `g_gpu`, so no render thread is in a
  frame. The next visible Engine builds it as at the start (about a second, the start
  effect). Log: `memory: renderer released (deep idle | screen off N min)`, `memory:
  renderer rebuilt in X ms`. Test hook: `files/prof.txt` `free_after_seconds=N` replaces
  the minutes (remove it afterwards).
- **Each return to visible** logs `frame: engine N: shown again: first frame presented
  X ms after the visibility callback (swapchain kept | swapchain released while hidden,
  made anew | renderer released while hidden, rebuilt | a new surface)`: the time to
  the present call (the compositor shows it at its next vsync).

## Pipeline keys

`files/pipeline_keys.bin` (header, the record's and SPIR-V's sizes, the keys of the last
build's pipelines; `.part` then rename, written when they change): at the next build the
pipelines are made ahead on 8 threads while the models load (`Player::premake`), joined
before the build. Stale keys are skipped or their pipelines destroyed unasked. `premake=0`
in `prof.txt` turns it off. The `build:` log lines give each step's time.

## Pipeline cache (0.6)

`files/pipeline_cache.bin`: our header (magic `FURIAPC1`, vendor, device, driver
version, `pipelineCacheUUID`, the APK stamp), then `vkGetPipelineCacheData`'s bytes.
Read after the device is made (`furia_lwp.cpp` `cache_open`) and given to the
player's and the present pass's pipelines (`Gpu::pipeline_cache`; null on Windows).
Ignored and written anew when either header (ours, or the driver's
`VkPipelineCacheHeaderVersionOne`) names another GPU, driver or APK, or the file is
short. Written only when its size changed since read or last written: when an Engine
goes hidden (data fetched under `g_gpu`, the file written after it) and before the
device goes (renderer released or destroyed); `pipeline_cache.bin.part`, fsync, then
renamed over. Never on a visible frame's path. Log: `pipeline cache: N bytes read
from ...`, `... ignored (why): empty, written anew`, `N bytes written (an engine
hidden | the renderer released | ...)`; the build time it shortens is in `record:
prepared and started in X ms` and `memory: renderer rebuilt in X ms`.
`prof.txt` `pipeline_cache=0`: none read or written (the cold time).

## Profiling (off by default)

```bash
FURIA_ANDROID=... bash android/prof_run.sh <out dir> <seconds> prof=1 [kind=2] [seed=1] [glitch=0] ...
```

Cools the phone, writes the switches to the app's `files/prof.txt` (removed
afterwards), opens the preview, logs GPU clock, cap and temperatures every 2 s,
pulls the tables. Switches and what the timestamps mean: `jni/furia_prof.h`;
`merge=0` draws each glitch strip run a pass a draw, as before 12-03 (the A/B
of `Player::merge_runs`); `depth_drop=0` keeps draw 1's dead depth attachment;
`twin_clear=0` makes draw 1's twin at the draw and converts the cleared grid into
it, as before 12-04 (`Player::twin_clear`); `dont_care=0` loads every draw's target,
as before 12-04 (`Player::dont_care_loads`; logcat `record: ... load DONT_CARE ... at
N draws (...)` lists them and why the others keep LOAD); `pipeline_cache=0` above;
`swap_release=0` and `free_after_seconds=N`: "Memory" above;
`p_*` and `stats=1` are the particle draw's experiments (they change pixels).

## How it works

- `jni/furia_lwp.cpp`: one renderer per process; a render thread per Engine
  surface; only the Engine shown last draws (serialised: the Vulkan entry points
  are process globals, and one animation is shared). Hidden: the thread sleeps,
  no frames; memory released as in "Memory". The last Engine gone frees the GPU side.
- Present: the 1280x720 output drawn over the swapchain image by one triangle
  (`jni/present.vert/.frag`), scaled to cover (16:9 kept, overflow cropped,
  centred, linear), pre-rotated to `currentTransform`. FIFO, paced at 60 fps by
  our clock, `ANativeWindow_setFrameRate(60)` on API 30+.
- Models: the root from `ModelFolder` ("Model folder" above), given at `nativeInit` and
  by `nativeModelsChanged`; the set looked for again when shown and when it changes.
- Data: `data/` packed as `assets/data/`; the 720p record, its `.spv`,
  `fury.env` and `fury_menu_eq.bin` copied once to the app's files dir (again on a
  new install), the 1080p record and `.spv` when 1080p is first chosen.
- Log (tag `FURIA-LWP`): device, driver, surface size and transform, swapchain,
  record, models, pause and resume, live object counts at teardown; with the
  switch `rate=1` (files/prof.txt) a rate line every 5 s (fps, CPU of the render
  thread and the process, the fence wait = GPU time, slots missed).
