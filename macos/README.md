# FURIA-LWP for macOS

WipEout HD Fury's menu backdrop (`BackgroundAnimFury`) as a native macOS desktop
background and native screensaver, running the shared `src/` simulation core directly on **pure native
Metal** (no MoltenVK, no Vulkan SDK, no third-party dependencies).

## Requirements

- **macOS 10.14 Mojave or newer on Intel (`x86_64`), or macOS 11.0 Big Sur or newer on Apple Silicon (`arm64`)**, with Metal. Links only Apple system frameworks (`Metal`, `QuartzCore`, `Cocoa`, `CoreGraphics`, `ImageIO`, `IOKit`, `CoreAudio`, `Foundation`).
- **Mac audio** (`[music] source=pc`) uses Core Audio Process Tap and requires
  macOS 14.2 or newer (no Screen Recording permission needed; macOS asks for
  System Audio Recording permission the first time Mac audio is selected). On
  older macOS versions, the menu theme and pinned-music modes work normally.
- **Pause in Low Power Mode** requires macOS 12.0 or newer; fullscreen,
  desktop-covered, sleep/lock, and battery-power pausing work on all supported
  macOS versions.

## Build

From the repository root (only Xcode Command Line Tools are needed — no Homebrew
packages, no MoltenVK, no `glslc` / `glslang`):

```bash
bash macos/build-macos.sh
```

Outputs: `build/macos/FURIA-LWP.app` and `build/macos/FURIA-LWP.saver`, each
with `data/` and the three example models. The build writes only to `build/`.

Run `bash macos/install.sh` to install both for the current user and download
the model pack from Internet Archive. Python 3 is needed for the download;
`--no-models` skips it. Existing app/saver bundles and model files are preserved.
The installer also seeds the legacy screensaver sandbox, which has a separate
model folder and settings file under
`~/Library/Containers/com.apple.ScreenSaver.Engine.legacyScreenSaver/Data/Library/Application Support/FURIA-LWP/`.
Existing sandbox files are preserved. See [setup](../docs/SETUP.md) for offline
models, screensaver selection, and copying additional models into the sandbox.

- **Architecture overrides:** `ARCH=arm64` (default on Apple Silicon, macOS 11.0+),
  `ARCH=x86_64` (macOS 10.14 Mojave+), or `ARCH=universal` (fat `arm64` + `x86_64`
  bundle).
- **Deployment target override:** `MACOSX_DEPLOYMENT_TARGET=11.0` (defaults to
  `11.0` on `arm64`, `10.14` on `x86_64`).

## Native Metal Architecture & Performance

`macos/furia_metal_player.{h,mm}` implements the `Player` interface directly on
Metal while compiling `src/fury_scene.*`, `src/fury_logic.*`, `src/fury_clouds.*`,
and `src/fury_models.*` unmodified:

- **Runtime RSX HLSL → MSL translation:** translates only the active pipelines'
  HLSL stored inside `data/*.rec` into scalarized Metal Shading Language with
  minimal per-pipeline stage-in/stage-out varyings, `powr`-based sRGB helpers,
  identity sRGB passthrough collapse, and a proven flat white-sprite fast path
  for particle draws. Compiled pipelines are cached via `MTLBinaryArchive`
  (macOS 11+) in `~/Library/Application Support/FURIA-LWP/metal_pipelines_v2.metallib`.
- **Single-pass compute exposure ladder:** proves and collapses the 9–10
  sequential tiny exposure-reduction render passes and readback blit into one
  `MTLComputeCommandEncoder` (using on-chip threadgroup memory for the tail
  steps, writing directly to the shared exposure buffer).
- **Single `MTLCommandBuffer` per frame:** folds `REC_CLEAR_COLOR` into
  `MTLLoadActionClear`, coalesces consecutive draws to the same render target
  (including all 501 glitch strips and band + scanlines), drops draw 1's dead
  depth attachment, swaps ping-pong targets zero-copy (`SwapSlots`), aliases
  glitch-chain `COPY_TARGET` levels as zero-copy mip-slice texture views, and
  lazily allocates / auto-reclaims optional glitch & start-effect targets.
- **Resolution scaling & Auto-match display:** renders natively at your display's
  backing pixel resolution (`Auto`, up to `5K` on Apple Silicon / discrete GPUs,
  `1440p` on medium-tier GPUs, `1080p` on low-tier GPUs) or any explicit preset
  (`720p` 2× MSAA, `1080p`, `1440p`, `4K`, `5K`). Full-res targets scale to the
  output resolution and half-res/glitch mip pyramids to half resolution while bloom
  (`480×270`) and exposure (`240×135`) stay exact. Automatically rescales if
  displays are connected or disconnected.
- **Aspect-capped `CAMetalLayer` drawables:** caps drawable size to the active
  render resolution (preserving display aspect ratio) so macOS's Display
  Coprocessor scales any overflow cleanly in hardware without over-allocating
  oversized IOSurfaces.
- **Idle memory release:** marks GPU render targets `MTLPurgeableStateEmpty` and
  releases them after 10 s paused/covered.

## Run

Open `build/macos/FURIA-LWP.app` (or copy it to `/Applications`).

- Runs as a menu bar app (`LSUIElement`) with borderless wallpaper windows placed
  at `kCGDesktopWindowLevel + 1` (above macOS's wallpaper, below desktop icons,
  Dock, and application windows), across all Spaces and displays.
- Click the menu bar icon for quick pause toggles (fullscreen, desktop covered,
  Low Power Mode), music source selection, **Resolution** (`Auto`, `720p`, `1080p`,
  `1440p`, `4K`, `5K`), **Open at login**, **Performance** presets, **Settings...**,
  and **Quit**.
- **GPU detection & performance presets:** detects the Mac's GPU tier (Apple
  Silicon / discrete GPU vs Intel integrated) and exposes **Full (1:1 game)**,
  **Balanced (lighter GPU)**, and **Minimal (lowest GPU)** presets mapped onto
  the standard `[effects]` keys (first launch on older Intel integrated GPUs
  defaults to Balanced; Apple Silicon and discrete GPUs default to Full 1:1).
- **CLI switches** (`FURIA-LWP.app/Contents/MacOS/furia-lwp`):
  - `--settings` — open the Settings window at launch.
  - `--window` — run the backdrop in a normal resizable window.
  - `--preview <file.points2>` — preview a single `.points2` model (letterboxed 16:9).
  - `--shot <out.png> [--frames N] [--res auto|720|1080|1440|4k|5k] [--model <file.points2>]` —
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
  - The installer downloads 102 ready-to-use models from
    [Internet Archive](https://archive.org/details/futuristicshipmodels), verifies
    the pinned checksum, and preserves existing model files. If unavailable,
    [manual installation](../docs/SETUP.md#manual-model-installation) works too.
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
- **Caches:** compiled Metal pipeline archive (`metal_pipelines_v2.metallib`,
  macOS 11+) lives in `~/Library/Application Support/FURIA-LWP/`.

## How it maps to the shared core

- `src/player.h`: a 4-line `#ifdef FURIA_METAL_BACKEND` include guard routes
  macOS builds to `macos/furia_metal_player.h`; `Player::set_render_scale()`
  exposes matching 1440p/4K/5K scaling on both Vulkan and Metal.
- `src/music.cpp`: wraps Windows WASAPI `LoopbackBands` in `#ifdef _WIN32` so
  macOS compiles `FuryAnalyser` and `FuryPcMusic` directly without duplication.
- `src/player.cpp`, `src/expo_compute_spv.h`, `tools/optimize_spv.py`, and
  `data/{720,1080}.spv`: apply the same backend and shader optimizations
  (minimal varyings, flat white-sprite particle fast path, identity sRGB
  collapse, optimal image layouts, `LOAD_OP_CLEAR` folding, zero-copy mip-slice
  aliasing, single-pass compute exposure ladder, and high-res scaling) to the
  shared Windows PC and Android Vulkan builds.
- `src/fury_scene.*`, `src/fury_logic.*`, `src/fury_clouds.*`, and
  `src/fury_models.*` remain completely shared and unmodified across all three
  platforms.

## Gallery thumbnail

The build generates `thumbnail.png` and `thumbnail@2x.png` before signing.
With a local ship pack, these show a rendered Fury ship; without one, they
show FURIA-LWP branding. Generated artwork remains local build output.
`FURIA_THUMBNAIL_MODEL` chooses another local `.points2` file, and
`FURIA_THUMBNAIL_IMAGE` supplies an existing image.

Some macOS versions retain an older gallery thumbnail in their per-user
wallpaper cache even after the bundle artwork changes. The gallery tile is
separate from the live preview and does not select which models are loaded.
