# FURIA-LWP for macOS

WipEout HD Fury's menu backdrop (`BackgroundAnimFury`) as a native macOS desktop
background, drawn by the same shared `src/` core as Windows and Android through
Vulkan over MoltenVK.

## Requirements

- **macOS 10.14 Mojave or newer on Intel (`x86_64`), or macOS 11.0 Big Sur or newer on Apple Silicon (`arm64`)**, with Metal and a Vulkan 1.3-capable MoltenVK (`libMoltenVK.dylib`).
  - Note: the effective runtime OS floor matches whichever `libMoltenVK.dylib` you bundle (Homebrew's current Apple Silicon bottle targets macOS 12+; for older Intel macOS such as Mojave/Catalina/Big Sur, pair with an `x86_64` MoltenVK build targeting that OS).
- **Mac audio** (`[music] source=pc`) uses Core Audio Process Tap and requires
  macOS 14.2 or newer (no Screen Recording permission needed; macOS asks for
  System Audio Recording permission the first time Mac audio is selected). On
  older macOS versions, the menu theme and pinned-music modes work normally.
- **Pause in Low Power Mode** requires macOS 12.0 or newer; fullscreen,
  desktop-covered, sleep/lock, and battery-power pausing work on all supported
  macOS versions.

## Build

From the repository root:

```bash
brew install molten-vk   # or point MOLTENVK_LIB / VULKAN_SDK to libMoltenVK.dylib
bash macos/build-macos.sh
```

Output: `build/macos/FURIA-LWP.app` (self-contained bundle with `libMoltenVK.dylib`,
`data/`, and the three example models from `examples/`). Nothing is written outside
`build/`.

- **Present-pass shaders:** compiled from `android/jni/present.vert` and
  `present.frag` via `glslangValidator`, `glslang`, or `glslc` on `PATH`; if none
  is installed, the script builds the vendored `third_party/glslang` automatically
  with CMake.
- **Overrides:** `MOLTENVK_LIB=/path/to/libMoltenVK.dylib`, `ARCH=arm64|x86_64`,
  `MACOSX_DEPLOYMENT_TARGET=11.0` (defaults to `11.0` on `arm64`, `10.14` on `x86_64`).

## Run

Open `build/macos/FURIA-LWP.app` (or copy it to `/Applications`).

- Runs as a menu bar app (`LSUIElement`) with borderless wallpaper windows placed
  at `kCGDesktopWindowLevel + 1` (above macOS's wallpaper, below desktop icons,
  Dock, and application windows), across all Spaces and displays.
- Click the menu bar icon for quick pause toggles (fullscreen, desktop covered,
  Low Power Mode), music source selection, **Open at login**, **Performance**
  presets, **Settings...**, and **Quit**.
- **GPU detection & performance presets:** detects the Mac's GPU tier (Apple
  Silicon / discrete GPU vs Intel integrated) and exposes **Full (1:1 game)**,
  **Balanced (lighter GPU)**, and **Minimal (lowest GPU)** presets mapped onto
  the standard `[effects]` keys (first launch on older Intel integrated GPUs
  defaults to Balanced; Apple Silicon and discrete GPUs default to Full 1:1).
- **CLI switches** (`FURIA-LWP.app/Contents/MacOS/furia-lwp`):
  - `--settings` — open the Settings window at launch.
  - `--window` — run the backdrop in a normal resizable window.
  - `--preview <file.points2>` — preview a single `.points2` model (letterboxed 16:9).
  - `--shot <out.png> [--frames N] [--res 720|1080] [--model <file.points2>]` —
    render `N` frames offscreen to a PNG and exit.

## Settings and models

- **Settings file:** `~/Library/Application Support/FURIA-LWP/settings.ini`
  (overridden by `FURY_SETTINGS_INI`). Uses the same INI format, sections, keys,
  and `%XX` UTF-8 model paths as Windows and Android; unknown sections/keys (such
  as `[android]`) are preserved when saving.
  - macOS-specific keys: `[macos] all_displays=1|0` (render on every connected
    display or primary only; the simulation runs once per frame and presents to
    each uncovered display), `pause_low_power=1|0`, `pause_on_battery=0|1`.
- **Models folder:** `~/Library/Application Support/FURIA-LWP/models/`
  (or `models/` in a repository checkout when present; overridden by
  `FURY_MODELS_DIR`). If empty on first launch, the three example models from
  `examples/` are copied into `Examples/` so the wallpaper never starts blank.
  - To extract ships from your own copy of WipEout HD Fury on macOS, run
    `python3 extract_game_models.py <archive.psarc | game folder>` and copy the
    resulting `models/Fury` / `models/HD` folders into the models folder
    (**Settings › Models › Open Folder**).
  - To convert your own 3D models, run `python3 convert_model.py <model>` (needs
    Python 3 + `numpy`).
- **Start at login:** writes or removes `~/Library/LaunchAgents/dev.furia.lwp.plist`
  (overridden by `FURY_LAUNCH_AGENT`).
- **Pause:** pauses automatically on fullscreen apps, when all wallpaper displays
  are covered by normal windows, or when the screen sleeps/locks (0% GPU work while
  paused).
- **Caches:** Vulkan pipeline cache (`pipeline_cache.bin`) and premake keys
  (`pipeline_keys.bin`) live in `~/Library/Application Support/FURIA-LWP/`.

## How it maps to the shared core

- `src/vk.h`, `src/vk.cpp`: `#elif defined(__APPLE__)` loads `libMoltenVK.dylib`
  (embedded in `Contents/Frameworks/` first, then Homebrew / system /
  `libvulkan.1.dylib`) and `vkCreateMetalSurfaceEXT`.
- `src/player.cpp`: `#elif defined(__APPLE__)` enables
  `VK_KHR_portability_enumeration` / `VK_KHR_portability_subset` when advertised
  and reports `phys_footprint` in `fury_private_bytes()`.
- `src/music.cpp`: wraps Windows WASAPI `LoopbackBands` in `#ifdef _WIN32` so
  macOS compiles `FuryAnalyser` and `FuryPcMusic` directly without duplication.
- Windows and Android builds are unchanged.
