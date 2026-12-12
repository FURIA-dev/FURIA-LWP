# FURIA-LWP

WipEout HD Fury's menu backdrop as a Windows / macOS live wallpaper and screensaver, and an Android live wallpaper:
the particle ships, camera shots, morphs, glitches and music reaction of
`BackgroundAnimFury`, drawn natively with Vulkan (Windows/Android) and Metal (macOS) to match the game 1:1.

Windows 10/11 (Vulkan), macOS 10.14+ Intel / 11.0+ Apple Silicon (native Metal), or Android (Vulkan). Not the game, not a port of it, not
an emulator. Model packs are available separately; see setup below.

> **Work in progress.** It is not fully optimised
> yet, but it's in a good state.

## Quick start

1. Download the latest release and unpack it anywhere.
2. Run the platform installer to download the ready-to-use models from
   [Internet Archive](https://archive.org/details/futuristicshipmodels).
   Existing model files are preserved. If the download is unavailable, use
   the examples or [add models manually](docs/SETUP.md#manual-model-installation).
3. On Windows, start `furia-lwp.exe` and right-click its tray icon for Settings.
   On macOS, open **FURIA-LWP** and use its menu bar icon.
4. To use your own models, convert an `.fbx`, `.obj`, `.stl` or `.pmx`
   with `convert_model.py` (Python 3 + numpy).

See [installation, model downloads and screensavers](docs/SETUP.md) for the
platform commands and offline setup. Extracting models from your own game
with `extract_game_models.exe` remains supported (tested with version 2.51).

Everything else (what each option does, the HD ships, the converter's
switches and pitfalls, known issues) is in the
**[user guide](docs/USER_GUIDE.md)**.

## Android

The same backdrop as a standard Android live wallpaper.

- **Needs:** Android 7.0 or newer, a 64-bit Arm phone and a GPU driver
  with **Vulkan 1.3**. In practice that means a fairly recent phone; the
  Android version alone does not guarantee it. Support for older Vulkan
  versions will be attempted later; if it happens it will most likely
  stay Android-only.
- **Tested on:** Nubia Z50S Pro, Samsung Galaxy Z Fold6.

1. Install `furia-lwp.apk` from the latest release and open **FURIA-LWP**.
2. Pick a folder for your models when asked. An empty folder is seeded with
   the models included in the APK, or an `Examples` folder when the archive
   pack is unavailable. Existing populated folders are preserved.
3. You can also [add model folders manually](docs/SETUP.md#manual-model-installation)
   or extract ships from your game and copy the `Fury` and `HD` folders into the folder you picked.
   Converted models of your own go there the same way.
4. Tap **Set as wallpaper**. Every option of the Windows version is in the
   same screen, which the wallpaper preview's settings button also opens.

**The "Record audio" permission.** It is only requested if you choose
*Audio playing on this phone* as the music source, so the backdrop can
react to what the phone is playing. Android has no narrower permission for
reading the phone's own audio output and may label it "Microphone". The
wallpaper only looks at short level and frequency snapshots of the output
while it is visible and something is playing. It does not use the
microphone, and nothing is recorded, stored or sent anywhere: the app has
no internet access. Choose *While using the app*: *Only this time* stops
working after the second time, and the permission then has to be set in
the system settings.

Because the app declares that permission, its launcher icon can only be
hidden on Android 9 and older.

## Settings menu as of v1.0.1

<img width="100%" height="100%" alt="furia-lwp-settings-v101" src="https://github.com/user-attachments/assets/3e0b6389-e937-43e5-9a3e-5eaf5ea4f129" />

## Coming

- On Android: framing for tall and square screens; an attempt at Vulkan
  versions older than 1.3 (most likely Android-only if it happens).
- RGB mode, a camera adjustment for models that are not ship-shaped,
  `.pmd` / `.vmd` support, a standalone converter, an icon, lower memory
  use.
- **FURIA** itself, the native PC recompilation of WipEout HD Fury this
  backdrop was checked against, is in a heavy optimisation phase. Look
  forward to it.

## Building and contributing

Git Bash, MinGW-w64 (g++ 14), CMake, Ninja, Python 3: `bash tools/build.sh`.
No Vulkan SDK is needed.

**Android** (also from Git Bash on Windows, after `tools/build.sh`; no
Gradle, no Android Studio):

```bash
ANDROID_HOME=<sdk> ANDROID_NDK_ROOT=<ndk> JDK_BIN=<jdk>/bin bash android/build-apk.sh
```

- An Android SDK with `platforms;android-36` and a build-tools version,
  an NDK (its own clang is used), a JDK.
- Builds download the verified Internet Archive pack and include it as model
  assets, ready for first launch. Set `FURIA_SKIP_MODELS=1` to build with only
  the tracked [examples](examples/README.md). Download failure also falls back
  to those examples. The installed app keeps its existing offline behavior.
- This layout was tested with a stand-in assembled from our own
  toolchain, not yet with a stock NDK: an issue is welcome if it fails.

The result is `build/android/furia-lwp.apk`, signed with the debug key.
[`android/README.md`](android/README.md) has the details, the overrides
and release signing.

**macOS** (Apple Silicon macOS 11+ or Intel macOS 10.14+ on native Metal; requires only Xcode Command Line Tools — no Homebrew or MoltenVK):

```bash
bash macos/build-macos.sh
```

The result is `build/macos/FURIA-LWP.app` (self-contained with `data/` and the
example models; supports `ARCH=arm64|x86_64|universal`). [`macos/README.md`](macos/README.md)
has the details, CLI switches, and Mac audio reactivity notes (macOS 14.2+).

`docs/` has the working notes: [status](docs/STATUS.md), the
[renderer](docs/renderer.md), the [backdrop's logic](docs/background_logic.md),
the [model format](docs/points2_format.md). `tools/` has every check the
project was verified with; those that compare against the game need your
own captures and the FURIA tree (`FURIA_REF`).

## How it was made

It's vibecoded. ***DUH.***
In all seriousness, this was made by extracting and reimplementing everything
that sits under WipEout HD/Fury's `BackgroundAnimFury` function, the one that drives the background.
All the work is based on FURIA, my upcoming WipEout HD/Fury hybrid recomp. 
The first 10% of the work was Opus 5.5 on Medium effort, the rest is all Fable 5.2 on Medium
as an overseer and Opus 5.5 on Extra as the "engineer" which is nearly the same setup FURIA uses. 

## Credits

- [zlib](https://zlib.net) by Jean-loup Gailly and Mark Adler.
- [glslang](https://github.com/KhronosGroup/glslang) and
  [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) by The
  Khronos Group.
- [ps3recomp](https://github.com/sp00nznet/ps3recomp) by sp00nznet, used by the offline verification tools only.
- FURIA, the reference.
- The Android version's example models, converted to point clouds:
  [Spot](https://www.cs.cmu.edu/~kmcrane/Projects/ModelRepository/) by
  Keenan Crane (CC0), [3DBenchy](https://www.3dbenchy.com) by Creative
  Tools (public domain), and Suzanne by Willem-Paul van Overbruggen, from
  [Blender](https://www.blender.org) (GPL v2 or later).

## Licence and legal

This project's own code is under the [BSD Zero Clause License](LICENSE): do
what you like with it. That covers our code only and gives you no rights to
the game. The example models keep their own licences (see Credits).

An unofficial fan project, not affiliated with or endorsed by Sony
Interactive Entertainment. WipEout is a trademark of Sony Interactive
Entertainment. You need your own legally obtained copy of the game to
extract its ship models. Provided as is, without warranty of any kind.
