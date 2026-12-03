# FURIA-LWP

WipEout HD Fury's menu backdrop as an animated Windows desktop background:
the particle ships, camera shots, morphs, glitches and music reaction of
`BackgroundAnimFury`, drawn natively with Vulkan to match the game 1:1.

Windows 10 or 11, a Vulkan-capable GPU. Not the game, not a port of it, not
an emulator, and no game files are included.

> **Work in progress.** It matches the game, but it is not fully optimised
> yet: expect roughly 400 MB of RAM and 200 MB of VRAM.

## Quick start

1. Download the latest release and unpack it anywhere.
2. For the game's own ships, drop `data00.psarc` from your copy of WipEout
   HD Fury (or the whole game folder) onto `extract_game_models.exe`.
   Tested with game version 2.51.
   - It also accepts `data02.psarc` and `data03.psarc` and turns WipEout
     HD's 13 original ships into point clouds. The game never had any for
     them, so they have probably never been seen like this before.
3. Start `furia-lwp.exe`. It sits in the tray: right-click it for Settings.
4. Your own models work too, with or without the game: drop an `.fbx`,
   `.obj` or `.pmx` onto `convert_model.bat` (Python 3 + numpy).

Everything else (what each option does, the HD ships, the converter's
switches and pitfalls, known issues) is in the
**[user guide](docs/USER_GUIDE.md)**.

## Settings menu as of v1.0.1

<img width="100%" height="100%" alt="furia-lwp-settings-v101" src="https://github.com/user-attachments/assets/3e0b6389-e937-43e5-9a3e-5eaf5ea4f129" />

## Coming

- An Android live wallpaper version, next.
- RGB mode, a camera adjustment for models that are not ship-shaped,
  `.pmd` / `.vmd` support, a standalone converter, an icon, lower memory
  use.
- **FURIA** itself, the native PC recompilation of WipEout HD Fury this
  backdrop was checked against, is in a heavy optimisation phase. Look
  forward to it.

## Building and contributing

Git Bash, MinGW-w64 (g++ 14), CMake, Ninja, Python 3: `bash tools/build.sh`.
No Vulkan SDK is needed.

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

## Licence and legal

This project's own code is under the [BSD Zero Clause License](LICENSE): do
what you like with it. That covers our code only and gives you no rights to
the game.

An unofficial fan project, not affiliated with or endorsed by Sony
Interactive Entertainment. WipEout is a trademark of Sony Interactive
Entertainment. You need your own legally obtained copy of the game to
extract its ship models. Provided as is, without warranty of any kind.
