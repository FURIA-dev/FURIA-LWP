# FURIA-LWP

WipEout HD Fury's menu backdrop as a live wallpaper and desktop screensaver:
the particle ships, camera shots, morphs, glitches and music reaction of
`BackgroundAnimFury`, drawn natively with Vulkan (Windows/Android) or Metal (macOS) to match the game 1:1.

Windows 10/11 with Vulkan, or macOS with Metal. Also an Android live wallpaper
([below](#android)). See [setup](SETUP.md) for model downloads, offline installation,
and the Windows and macOS screensavers.

> **Work in progress.** It matches the game, but it is not fully optimised
> yet: expect roughly 400 MB of RAM and 200 MB of VRAM. As of 1.0.5 more
> of that work is done: GPU use is clearly lower and it starts faster,
> with the picture unchanged.

## What this is not

- Not the game, a port of it, or an emulator. Nothing here plays WipEout.
- The code repository contains example models. The platform installers can
  download additional point clouds from Internet Archive; you can also extract
  ships from your own copy (below).

## What you need to bring

The installers can fetch ready-to-use models; see [setup](SETUP.md).

For your own models: convert them (below) and tick
them in Settings. On a first start without models the settings window
opens and says so.

For the menu exactly as in the game: **`data00.psarc`** from your copy of
WipEout HD Fury (`PS3_GAME/USRDIR/`). It holds the 19 ship point clouds the
backdrop shows.

Optional: `data02.psarc` and `data03.psarc`, for WipEout HD's original 13
ships (the game has no point clouds for these; the extractor makes them).

Tested with the game files of version 2.51. Older versions most likely
work just as well, but have not been tested (if the extractor does not
recognise a file, see `--any` below).

## Extracting the models

Drop the archive onto **`extract_game_models.exe`** (or onto
`extract_game_models.bat` if you prefer the Python script).

- You can drop the **whole game folder** instead of single archives: it
  takes everything it finds.
- `data00.psarc` → `models/Fury/` (on by default).
- `data02.psarc`, `data03.psarc` → `models/HD/` (off by default: tick the
  folder in Settings).
- Nothing is written to the game's files. Known ship files are checked by
  hash; `--any` converts unrecognised ones anyway.

## Options

Tray icon: the two pause options, the music source, Settings, Exit.

| Option | What it does |
|---|---|
| Pause when covered / fullscreen | Stops drawing while you cannot see the desktop. |
| Music: menu theme | Reacts as if the game's menu track were playing (no sound is played). |
| Music: PC audio | Reacts to whatever your PC is playing. |
| Music: none | No music reaction; a steady image. |
| PC audio response | Higher values calm the glow on dense music. 1.0 is the game's own response. |
| Resolution | 720p includes the game's 2x anti-aliasing; 1080p has none, as in the game. |
| Glitch effect | The backdrop's random distortion passes. |
| Start with Windows | Starts the wallpaper when you sign in. |
| React to music | Master switch for the music reaction. Off is the same as "Music: none". |
| Particle pulse | The particles brighten with the music. |
| Glow attack | The halo flares on the beat. |
| Wave follows the music | The glow's streak shifts with the music; off, it stays put. |
| Brightness pulse at start-up | The brief flash of brightness when the wallpaper starts. |
| Start effect | The glitch the game plays once when the menu opens. |
| Static / Morphing / Dynamic shots | The three kinds of camera shot. Only morphing and dynamic shots change the ship. |
| Camera motion | Off: each shot holds its first camera position. |
| Fog, Depth of field | Only visible on some static and dynamic shots. |
| Colour ramp | The second colour the particles fade towards. |
| Trail, Glow halo, Smear band | The afterimage, the flare around the ship, and the horizontal streak. |
| Scanlines | The faint horizontal line pattern over the image. |
| Bloom | The soft glow around bright areas. |
| Auto exposure | The game's brightness levelling. Off: brightness stays fixed. |
| Models | Tick folders or single models. One model alone is fine. |
| Preview | Plays the selected model alone in a window. |
| Open folder | Opens the models folder in Explorer. |
| Keep each model for at least | Minimum time before a new model. "game" is the original behaviour (about 20 s). |
| Wait between morphs at least | Minimum time the ship stays formed between morphs. "game" is the original behaviour (a few seconds); longer waits show more static shots. |
| Colours | Game colours, a hue shift of both colours, or two custom colours. Brightness stays the game's. |
| Default | Restores the game's settings. |
| Apply / Save | Apply changes the running wallpaper and keeps the window open; Save applies and closes. |

## Converting your own models

Drop a model onto **`convert_model.bat`**. The result goes to
`models/User/`; tick it in Settings.

- Needs Python 3 and numpy (`pip install numpy`). A standalone `.exe` will
  come later.
- Formats: binary `.fbx`, `.obj`, `.stl`, and MikuMikuDance `.pmx`, optionally
  posed with a `.vpd` (`--pose file.vpd`; bones and IK, no physics or
  morphs). Coming later: `.pmd` models, and `.vmd` motions posed at a
  chosen frame.
- `--style ship` (default) samples from above like the game's ships;
  `--style even` covers every side, better for anything that is not a flat
  craft.
- `--up`, `--front`, `--flip` fix the orientation; `--preview out.png`
  shows the result; `python convert_model.py --help` lists the rest.

**Pitfall: models taller than they are long.** The cameras frame a long,
flat ship. An upright figure is scaled to the ship's height, so it ends up
small and some shots miss it entirely. Laying the model along its length,
or using `--size`, helps; a proper camera adjustment is planned.

## Android

The same backdrop as a standard live wallpaper. Android 7.0 or newer, a
64-bit Arm phone, a GPU driver with **Vulkan 1.3** (a fairly recent phone;
the Android version alone does not guarantee it). Tested on a Nubia Z50S
Pro and a Samsung Galaxy Z Fold6.

1. Install the APK and open **FURIA-LWP**.
2. Pick the folder that will hold your model sub-folders. An empty one
   gets an `Examples` folder with three test models. Folders the system
   picker refuses (the storage root, `Download` itself) need a sub-folder.
3. Models are made on a PC for now: copy `models/Fury`, `models/HD` and
   your converted ones into that folder, then tick them under Models.
4. Tap **Set as wallpaper**. Changes apply at once.

The options are the Windows ones (above). Those that differ:

| Option | What it does |
|---|---|
| Model folder | Shows and changes the folder. The app keeps its own copy of the models and updates it when the settings open. |
| Audio playing on this phone | The backdrop reacts to whatever the phone plays instead of the menu theme. Needs the "Record audio" permission (below). |
| Phone audio response | As "PC audio response" on Windows. |
| Pause in battery saver | Holds the picture while battery saver is on. |
| Free memory when the screen is off for | After that time, or in deep sleep, everything is released (about 50 MB left). It comes back in a fraction of a second with the opening effect. |
| Show app icon | Hiding works on Android 9 and older only: newer versions show an icon for any app that declares a permission. |

It draws nothing while hidden, and runs at 60 fps on faster screens too.
Expect about 450 MB of RAM while it is shown.

**"Record audio".** Asked only when you choose *Audio playing on this
phone*. Android has no narrower permission for reading its own audio
output and may call it "Microphone". The wallpaper reads short level and
frequency snapshots of the output, only while it is visible and something
plays; it does not use the microphone, and nothing is recorded, stored or
sent (the app has no internet access). Choose *While using the app*:
*Only this time* stops working after the second time, and the permission
then has to be set in the system settings.

Not yet: framing for tall and square screens (it shows the middle of the
16:9 picture), the model preview, phones without Vulkan 1.3. Support for
older Vulkan versions will be attempted later; if it happens it will most
likely stay Android-only.

## Upcoming

- RGB mode: colours that cycle over time, or vary across the model.
- A camera adjustment for models that are not ship-shaped.
- `.pmd` and `.vmd` support, and a standalone converter `.exe`.
- An icon, a point-shape option, anti-aliasing levels at 1080p.
- Lower memory and GPU use.
- On Android: framing for tall and square screens; an attempt at Vulkan
  versions older than 1.3 (most likely Android-only if it happens).

## Known issues

- Turning the trail off and on again can leave an invisible residue until the
  wallpaper is restarted.
- The model list is read when the settings window opens: reopen it after
  adding models.
- The settings window is tall: at 200% display scaling it does not fit a
  1080p screen.
- Installed in a folder whose name has characters outside the system code
  page, the data fails to load.
- After Explorer restarts, the wallpaper comes back by itself, but it can
  take about half a minute.

If the backdrop does not appear at all, start `furia-lwp.exe --attach-log`,
wait a minute, exit, and attach the `attach.log` written beside the exe to
an issue. It holds the Windows build and the desktop's window classes,
styles and sizes: no window titles, no user name, no paths.

## Building

Git Bash, MinGW-w64 (g++ 14), CMake, Ninja, Python 3: `bash tools/build.sh`.
No Vulkan SDK is needed.

**Android** (also from Git Bash on Windows, after `tools/build.sh`; no
Gradle, no Android Studio):

```bash
ANDROID_HOME=<sdk> ANDROID_NDK_ROOT=<ndk> JDK_BIN=<jdk>/bin bash android/build-apk.sh
```

- An Android SDK with `platforms;android-36` and a build-tools version,
  an NDK (its own clang is used), a JDK.
- The example models it packs are in [`examples/`](../examples/README.md).
- This layout was tested with a stand-in assembled from our own
  toolchain, not yet with a stock NDK: an issue is welcome if it fails.

The result is `build/android/furia-lwp.apk`, signed with the debug key.
[`android/README.md`](../android/README.md) has the details, the overrides
and release signing.

## Credits

- [zlib](https://zlib.net) by Jean-loup Gailly and Mark Adler (zlib
  licence).
- [glslang](https://github.com/KhronosGroup/glslang) and
  [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) by The
  Khronos Group (their respective licences, in `third_party/`).
- ps3recomp (MIT), used by the offline verification tools only.
- FURIA, the WipEout HD Fury PC recompilation project, the reference this
  was checked against.
- The Android version's example models: Spot by Keenan Crane (CC0),
  3DBenchy by Creative Tools (public domain), Suzanne by Willem-Paul van
  Overbruggen, from Blender (GPL v2 or later).

## Licence and legal

This project's own code is under the [BSD Zero Clause License](../LICENSE): do
what you like with it, no attribution needed. That covers our code only. It
gives you no rights to the game, so selling anything built on Sony's work is
between you and Sony.

This is an unofficial fan project, not affiliated with or endorsed by Sony
Interactive Entertainment. WipEout is a trademark of Sony Interactive
Entertainment. No game files are distributed with this project; you need
your own legally obtained copy of the game to extract the ship models, and
you are responsible for how you use them. The software is provided as is,
without warranty of any kind.
