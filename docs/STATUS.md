# FURIA-LWP: status (working notes; the user guide is USER_GUIDE.md)

A Windows animated desktop background that renders WipEout HD Fury's
`BackgroundAnimFury` 1:1 with Vulkan: the game's shaders (translated
offline), frame description and settings as derived data in `data/`; the
ships (`.points2`) from the user's copy, or any converted model.

Priorities:

1. 1:1 with the game, post-processing included.
2. As light on CPU and GPU as possible. Game code is reimplemented natively;
   nothing of the PS3 is emulated or interpreted at run time.
3. Settings: resolution, music source, a toggle per effect, pause when an
   app is fullscreen or the desktop is covered.

**Published 11-28:** https://github.com/FURIA-dev/FURIA-LWP (public),
release `1.0`, then `1.0.1` (11-29; `FURIA-LWP-1.0.1.zip`, 1.96 MB: the
two exes, `data/`, the scripts, README, guide, licences). This folder is its checkout
(`core.autocrlf` off, `* -text`; commits as FURIA-dev, the GitHub
no-reply address). Commit and push only when the user asks. `README.md`
is the slim landing page, `docs/USER_GUIDE.md` the guide, `LICENSE` 0BSD.
Tracked files hold no user name or machine path: `$FURIA_REF` (the FURIA
checkout), `$FURIA_WORK` (evidence and dump folders, not in the repo).

**Released 12-03: 1.0.5** (tag on 5409460): the Windows zip and
`FURIA-LWP-1.0.5-android-arm64.apk`, signed with the user's release key
(theirs, outside the repo; certificate SHA-256 d9722e1b...16660a40; only
they can run the release build: `FURIA_RELEASE_KS`). Their Fold6 runs
that APK (not debuggable: no `run-as`; a debug build cannot install over
it). Android: section "Android" below.

Run tools from this folder's root. `tools/build.sh` builds everything
(MinGW-w64 g++ 14, CMake, Ninja). Rules, checks, roles and shell traps:
`CLAUDE.md`.

## Android (`android/`, 12-03; released in 1.0.5)

`furia.lwp`: a standard `WallpaperService` around the same `src/` core,
built by script, no Gradle, no AndroidX. `android/README.md` has the
build, the settings table, every switch and log line. Toolchain used in
place, read-only: `$FURIA_ANDROID` (NDK sysroot, SDK tools, debug key,
adb) and `$FURIA_REF/toolchain/llvm`. minSdk 24; the real floor is
Vulkan 1.3; arm64 only. Devices: the user's Fold6 (Android 16, SM8650 /
Adreno 750, main 1856x2160 pre-rotated 270, cover 968x2376) and their
Nubia Z50S Pro (their own test). Evidence:
`$FURIA_WORK/furia_android_1203/`, `furia_checks_1203b/`,
`furia_release_105/`.

**The user's rules for it**
- Low battery drain and GPU load first. Exact savings first; ones that
  change the picture are proposals with their visible cost. Never below
  720p with 2x MSAA. Capture rate and size stay at the maximum.
- Settings live in the wallpaper's settings activity (plain list, (i)
  popups, system accent, only the switch toggles). Converter, extractor
  and model preview stay Windows-only.
- Models live in a folder the user picks; nothing of ours in
  `Android/data`. The APK carries only the three examples, tracked in
  `examples/` (the user 12-03: point files in the repo, sources linked,
  not copied): Spot (CC0), 3DBenchy (public domain), Suzanne (the
  source's header: GPL-2.0-or-later; the user: it stays unless Blender
  or its author objects). Credited in the app, README, guide.
- Device audio is never the default; its popup, permission flow and
  texts are the user's wording.
- The phone is theirs: our package only, no system setting, never "Set
  wallpaper", no power keys, never take the screen unless they say it
  is free. It runs the **release-signed** 1.0.5: a debug build does not
  install over it (an uninstall is theirs to allow; done once 12-03),
  and `run-as` no longer works there (logcat only).
- Releases are signed by the user: their key and password, outside the
  repo, never ours (`FURIA_RELEASE_KS`; certificate SHA-256
  d9722e1b...16660a40). We verify with `apksigner verify --print-certs`.

**What it is**
- One renderer per process, a render thread and swapchain per Engine,
  the 16:9 record cover-cropped (the Fold's main display shows 52% of
  the width), FIFO + our 60 fps clock, 0 frames while hidden,
  event-driven resume.
- `SettingsActivity` (launcher alias, the preview's settings button):
  `files/settings.ini` in the Windows format and keys, pushed to the
  render thread by one call, nothing polled. Android rows: Set as
  wallpaper, Model folder, Audio playing on this phone + Phone audio
  response, Pause in battery saver (default off), Free memory after 5 -
  60 min of screen off (default 30), Show app icon, Credits.
- Model folder (`ModelFolder.java`): SAF tree, no storage permission,
  mirrored into `<files>/models/` by size + mtime (on pick, settings
  resume, service start); an empty tree gets `Examples/`. The user was
  offered direct reads without a mirror and kept the mirror.
- Device audio (`AudioCapture.java`, `jni/furia_audio.cpp`):
  `Visualizer(0)`, 1024 samples at 48 kHz, 20 a second, through a local
  copy of the Windows analyser (keep in step with `src/music.cpp`), one
  transform a snapshot, levels interpolated per frame. Runs only while
  selected, granted, visible, not saver-held and `isMusicActive()`.
  `RECORD_AUDIO` in the manifest ends icon hiding on Android 10+.
- Memory (`MemoryRelease.java`): a hidden Engine's swapchain goes after
  30 s; the whole renderer at deep idle or after the chosen screen-off
  time (non-wakeup alarm). A model or shape setting changed in the
  screen is applied at the next visible frame (~0.5 s on that return).
- Start: pipeline cache file, the last build's pipelines made ahead on
  threads (`Player::premake`), clouds decoded on threads.

**Measured (Fold6)**
- GPU: every mode 8.5-11 ms a frame at 231-422 MHz, 60 fps (before the
  12-03 work: 9.5-57 ms, 19-36 fps at the 680 MHz cap). What did it, all
  shared with Windows: strip runs in one pass, draw 1 without its dead
  depth attachment, `data/*.spv` through `spv_opt.py` (`renderer.md`).
  The later twin clear and DONT_CARE loads: not measured there.
- CPU: 8.4% of a core drawing; device audio +2.3 (`furia-audio` 1.3,
  `Visualizer` 1.0: Android's side, fixed per snapshot).
- Memory: 452-462 MB PSS built; 48 after the renderer release.
- Rebuild after a release: 216 ms, first frame 227 ms after the
  visibility callback (was 1039). A start after an install 420-500 ms;
  the first ever start, without keys, serial (0.65-1.6 s). The last
  frame stays up meanwhile. Returns through a released swapchain 11-38
  ms (kept: 1-4); the user cannot see it.
- Before the work, a start split 1406 ms: 32 pipelines 748 (driver; the
  4 instanced particle ones 170-200 each), clouds 199, layout read 189,
  buffers 53. Our cache alone gained nothing (Adreno keeps its own);
  with the pipelines made ahead they join in 5.5 ms.
- The user's own tests: 120 Hz panel stays at 60, rotation, 1080p, fold
  / unfold, cover screen, audio reaction, release build first run: fine.

**Next / open**
1. An app icon (the user: later). AOD untested (low priority).
2. Camera work for tall and square screens; render passes for Vulkan <
   1.3; 32-bit (an NDK download): the user's, later.
3. Optional measurements: the twin clear / DONT_CARE gain on the phone
   (`prof_run.sh` takes the screen ~10 min; switches `twin_clear=0`,
   `dont_care=0`); the swapchain release's saving (~64 MB expected);
   bands against a reference; the mic indicator while capturing.
4. SPIRV-Tools stays outside the repo (`$FURIA_WORK/spirv-tools-src`,
   v2026.4 ef96ed7, headers 4965431; `make_data.py` needs its bin dir);
   only its licence is in `third_party/`. Vendoring (40 MB): undecided.
4b. `build-apk.sh` also takes a stock SDK and NDK (`ANDROID_HOME`,
   `ANDROID_NDK_ROOT`; they win over `FURIA_*` when set): proven on a
   stand-in built from our toolchain by junctions, not on a real NDK
   (the user: no download). The released APK's Credits says "GPL v3 or
   later" for Suzanne; the source says v2 or later since 12-03.
5. The Credits popup lists zlib, glslang, SPIRV-Tools, Vulkan-Headers
   from the Windows notices: not checked against what the `.so` links.
6. `logic_compare.py` has no pinned port log left (a port run: ask).
   Start 720 `op0D_s01cda8fa` failed (b, i) on 11-27 and passes now:
   unexplained.

**Checks, 12-03 evening, on the released tree**
`fury_ab` 51/51; mode / fx / start / start_live 54/54; `logic_bits` 7/7;
`logic_by_path` 1255/1255; strips, quads, counts, exposure, eq,
`overwrite_check.py`: PASS. The 12 hash sets identical at each shared
change (`opt2`, `opt3`, `opt4`). No bit reference on the phone.
Windows 1.0.5 against 1.0.1 (GTX 1660 Ti, the desktop covered, pause
off): GPU 3D 36-40% against 43-71%; start to first present 915 / 937 ms
against 1253 / 1083 (720p / 1080p, medians of 5); memory equal; CPU
0.4-1.8% of a core both, not separable.

## Reference project (read only)

`$FURIA_REF` is the full recompilation and the
source of truth: read and run it, never write there (exceptions in
CLAUDE.md). Other published notes are not a second source (CLAUDE.md).

Its BackgroundAnimFury is closed (2026-11-01), re-checked 11-24, 1080p
verified. Last synced 2026-11-26. Start from:
- `port/docs/BACKGROUNDANIMFURY.md` (pass order, band clock, tint, `rand()`,
  the seed/pin method, "Re-check"), `RPCS3_FINDINGS.md`,
  `HARDWARE_ACCURACY.md`, `RENDER_RESOLUTION.md`, BOOT.md "Menu background"
  and "Menu long frame".
- `port/docs/BackgroundAnimFury findings from live background project.md`:
  ours, for that project: where its notes and the game differ (the glitch
  is not mode 11; the summary's music pulse figures; capture tail re-emits),
  and what we read that it has not.
- Port flags `--fury-bg-seed`, `--fury-bg-pin` (equaliser = Music Pulse
  Base, dt = 1/60, static paths), `--fury-bg-path=morph|dynamic`,
  `--1080p-true`, `--no-attract`.
- `work/fury_pin/`: pinned RPCS3 captures per mode (`rpcs3_cap_*`),
  `cmp_*/pairs.jpg` (port above RPCS3, live), `recheck_1124/`. Raw
  recordings and the 1080p capture: `$FURIA_WORK\_obsolete\2026-11-18_cleanup`,
  `…\2026-11-24_fury_bg_recheck`.
- `work/recompiled/` (`func_<addr>`), `work/decrypt/EBOOT.elf`,
  `work/out/functions.json`, the unpacked game data under
  `WipEout HD Fury/PS3_GAME/USRDIR/data00_Unpacked/`.

- **Running the port:** in place, nothing copied (the user 11-27):
  `tools/port_inplace.sh <run folder> <seconds> [flags]` (as `LAUNCH.bat`
  with `--no-attract`; log and working directory in the run folder; shader
  caches used in place; kills only its own process; lists reference files
  newer than the start: none so far, a killed port saves nothing). Memory
  reads only. Keep runs few. `port_run.sh` is the old copying way.
- **RPCS3** (from the reference, with our `--config`): `tools/*_capture.ps1`.
  It rewrites ~60 of its own files per run (logs, caches, GuiConfigs,
  trophies) and may add pipeline cache files. Patches may be enabled for a
  test and restored (CLAUDE.md); so far memory writes sufficed
  (`fx_hold.py`, `kind_hold.py`, `attract_hold.py`). At 1080p (the user):
  really 1920x1080, Shader Precision Ultra, MSAA Disabled, verified per run.
- **Port dumps:** `RSX_ENGINE_SHADER_DUMP`, `RSX_ENGINE_PASS_DUMP` (+
  `_AFTER`, `_MAX`, `_DRAWS`, `_INJECT`, `_CONST=<c>,<v>,<k>`),
  `RSX_ENGINE_VTXDUMP_MINREFS`, `RSX_CONST_LOG=<lo>,<hi>`.

## Layout

- **`src/`**:
  - `player.cpp`: Vulkan 1.3 player of a recorded frame (MSAA twins, sRGB
    views; per-frame patches, carries, read-backs, segments, the instanced
    draw and its variants)
  - `fury_logic.cpp`: the CPU side (envsettings, `rand()`, init, `PickPath`,
    clocks, particle constants of every mode, the sub-effect scripts, the
    band normaliser, peaks and pulse, the menu theme's table, exposure), PPU
    rounding, the game's `tanf`
  - `fury_clouds.cpp`: `.points2` → per-point instance data;
    `fury_models.cpp`: the model root, the selection, wide paths
  - `fury_scene.cpp`: binds the logic to a record
  - `music.cpp`: WASAPI loopback → the game's analyser and normaliser
  - `wallpaper_main.cpp`: `furia-lwp.exe` (`FURY_TRACE=<file>`: one
    line per drawn frame); `settings_window.cpp`: the settings window
  - `replay_main.cpp`, `logic_main.cpp`, `frames_main.cpp`: `fury_replay`,
    `fury_logic` (constants per frame), `fury_frames` (the live path
    headless)
- **`tools/recorder/`** (offline): `fury_record.c` (capture → `frame.rec`
  through the ps3recomp draw engine), `rec_spirv.cpp` (→ `frame.spv`),
  `fury_ab.c` (capture → the port's own Vulkan backend, dumped),
  `capture.h`.
- **`tools/`**:
  - Extraction: `extract.py`, `sho.py`, `vpblob.py`, `points2.py`,
    `psarc.py` (`put` writes in place: never on the reference),
    `build_shader_table.py`, `match_port_shaders.py`
  - Game code: `ppcdis.py`
  - Captures → records: `rrc_stream.py` (drops tail re-emits),
    `rec_convert.sh` (capture → record, `vp_check`, A/B), `rec_splice.py`
    (cut, splice, alternatives, variants), `rec_setconst.py`, `rec_dump.py`
  - Truth checks: `vp_check.py` (a draw's VP against the EBOOT's),
    `snap_check.py` (a replay against the capture's own snapshots)
  - Frame checks: `ab_compare.py`, `dump_compare.py`, `fx_draw.py`,
    `fx_layout.py`, `post_consts.py`, `mode_check.sh`,
    `mode_check_1080.sh`, `fx_check.sh`
  - Logic checks: `logic_bits.py`, `logic_compare.py`, `logic_by_path.py`,
    `fx_strips.py`, `fx_quads.py`, `fx_counts.py`, `exposure_check.py`
  - Music: `eq_capture.ps1`, `eq_record.py` (RPCS3, or the port with
    `--port-log`), `eq_guest.py`, `eq_scan.py`, `attract_hold.py`,
    `eq_analyse.py`, `eq_pulse.py`, `eq_native.py`, `eq_port_compare.py`,
    `eq_audio.py` (the analyser on decoded audio)
  - RPCS3 captures: `fx_capture.ps1`, `rpcs3_fx_capture.ps1`, `fx_hold.py`,
    `fx_convert.sh`, `kind_capture.ps1`, `kind_hold.py`,
    `rpcs3_fx_config.yml` (720p), `rpcs3_1080_config.yml`
  - Post chain against RPCS3: `post_record.py`, `post_check_rpcs3.py`,
    `post_check.sh`; the band and the widget dt: `band_capture.ps1`,
    `band_record.py`, `band_check_rpcs3.py`
  - Start effect: `start_fx_capture.ps1`, `start_fx_hold.py`,
    `start_convert.sh`, `start_layout.sh`, `start_fx_check.sh`,
    `start_image_check.py`, `start_live_check.sh`
  - Ship meshes against point files: `rcsmesh.py` (`.rcsmodel`),
    `vexnodes.py` (`.vex`), `points2_vs_mesh.py`, `convert_check.py`
  - The port: `port_inplace.sh`, `port_timeline.py`, `timeline_compare.py`
    (rates over time), `win_capture.py`, `frames_video.py`,
    `video_stats.py`; `port_run.sh` (old)
  - `extract/extract_game_models.cpp`: the standalone extractor
  - `make_data.py`: `GAME_DERIVED_do_not_share/` → `data/`; its `.spv`
    through `spv_opt.py --recipe exact` (needs SPIRV-Tools' bin dir:
    `--spirv-tools` or `$SPIRV_TOOLS_BIN`); `stage_release.py`
- **`android/`**: the live wallpaper (section "Android"): manifest, Java
  service and settings, `jni/` glue and profiler, `build-apk.sh`,
  `prof_run.sh`, `toolchain-arm64.cmake`
  - Older, still on raw captures (tail re-emits not dropped): `rrc_*.py`
    except `rrc_stream.py` / `rrc_vp.py`, `locate_shaders.py`,
    `isolate_check.py`, `replay_compare.py`, `glow_*.py`
- **`engine/ps3recomp/`** (MIT): unmodified copies of the port's RSX
  dispatch and draw engine, VP/FP → HLSL, HLSL → SPIR-V, and its Vulkan
  backend. Offline only. Synced 2026-11-26.
- **`third_party/`**: Vulkan headers; glslang (offline tools only); `zlib/`
  (1.3.1, inflate only, an unmodified copy of the reference's, zlib
  licence).
- **Root:** `extract_game_models.py` + `.bat` and
  `build/extract_game_models.exe` (same output, no Python): data00 →
  `models/Fury/`, data02 / data03 → `models/HD/` (converted), or the game
  folder. `convert_model.py` + `.bat`, `convert_mmd.py` (a model →
  `models/User/`; Python + numpy). `README.md` (landing page), `LICENSE`.
  `models/` is game data or the user's; the `.fbx`, `.pmx`, `.vpd` and the
  pose picture in the root are the user's test files: none of it public.
- **`data/`** (publishable, 30 MB, built by `make_data.py`): `720.rec`,
  `1080.rec` (the played records, draw 1 stripped), their `.spv`,
  `fury_menu_eq.bin`, `fury.env`. `build/settings.ini`: the user's.
- **`docs/`**: this file, `USER_GUIDE.md` (public), `background_logic.md`
  (the CPU side), `renderer.md`, `points2_format.md`,
  `shaders_and_extraction.md`, `PARITY_TODO.md` (closed).
- **`GAME_DERIVED_do_not_share/`** (never public):
  - `capture/pin/`, `capture/pin1080/`, `capture/fx/`: RPCS3 captures and
    streams; `capture/eq/`: band recordings (`run2`, `run3` RPCS3; `port1`,
    `port2_nodevice` the port; `port_vs_rpcs3.txt`)
  - `capture/eq/run5` (with the post chain's draws), `capture/fx1080/`
  - `pin/`, `pin1080/`: their records (format v5)
  - `fx/`: `modes_fx_start` (720p) and `modes_fx1080_start`, what
    `furia-lwp` plays (then `modes_fx`, `modes_fx1080`,
    `modes_1080`); `start720/`, `start1080/`: the start effect's records;
    `capture/band/`; `extracted/ships/`: Feisar's meshes; `static_fx`,
    `static_fx1080`; single-opcode records `op<XX>[_s<seed>]`; `check/`
    (logs; working folders are deleted after a PASS); `fx1080/`
  - `compare/`: the port over time (`port_run1/`, the logic's timelines)
  - `eq/`: the menu theme's tables, `run_menu2700/`, `live_trace.txt`;
    `audio/`: the theme's MP3s
  - `extracted/` (envsettings, `points2/`, shaders), `disasm/`,
    `recompiled/`
- **`$FURIA_WORK\backgroundanimfury_obsolete\GAME_DERIVED_do_not_share\`** (same
  relative paths): superseded files and check dumps. Emptied 11-27 (the
  user) but for `capture/` (RPCS3 captures are kept: they always hold; our
  records and dumps do not). `$FURIA_WORK\fury_capture_1127\`: the nine 1080p
  glitch captures, `time1080/{off,plain,off2}` (the one-off 2-pixel
  difference), `compare/` (the videos, `side_by_side.mp4`), and 6 GB of
  passed check folders (deletable), `band/` (RPCS3 runs), `toggles/` and
  `toggles2/` (logs, baseline exes and hashes, one image per key),
  `convert/` (previews), `audio/` (the theme decoded, analyser logs, live
  traces), `settings/` (window shots, live-apply logs). Dumps of a passed
  check may simply be deleted. 11-28: `$FURIA_WORK\fury_models_1128\` (models,
  preview, hold; `baseline_exe\`), `fury_colours_1128\`,
  `fury_extract_1128\`, `furia_rename_1128\`, `furia_ini_1128\`,
  `furia_ship_1128\` (logs and shots).
  **Backup before the memory pass:**
  `$FURIA_WORK\backup\FURIA-LWP_2026-11-28_pre-optimisation\` (3.5 GB, everything
  but `fx/check`). Large output goes to D: (~13 GB free).

## State (2026-11-28)

1. **`.points2`, ships, extractor:** done (`docs/points2_format.md`,
   `docs/shaders_and_extraction.md`). `extract.py` has not been tried on
   another EBOOT build. The standalone extractor is checked byte for byte
   against it; a real mouse drop was not tried.
2. **Renderer** (`docs/renderer.md`): recorded frames, bit-exact with the
   port's Vulkan backend on every capture, whole frame, and against the
   truth (the EBOOT's programs, RPCS3's snapshots).
3. **`furia-lwp.exe`** (FURIA-LWP; renamed 11-28, an old build and the
   new block each other): the background's draws 1–25 of a recorded frame,
   animated by the CPU logic; 60 fps; the start effect after it.
   - Data: `data/` beside the exe or one up, else
     `GAME_DERIVED_do_not_share` (developer). Settings: `settings.ini`
     beside the exe (`%APPDATA%\FuryBackground\` if the folder takes no
     writes; an old file there is copied once; `FURY_SETTINGS_INI`
     overrides), unknown keys kept.
   - Static, morph and dynamic paths as the game rolls them; the particles
     one instanced draw from the selected clouds, five program variants.
   - Tray: the two pause options, the music source (menu theme recorded,
     the default / PC audio / none), Settings..., Exit.
   - Settings window (`settings_window.cpp`, native, own thread;
     `--settings`): resolution (720p carries the game's 2× MSAA, 1080p
     none), glitch, start with Windows (HKCU Run `FURIA-LWP`; off on the
     user's machine), the `[effects]` toggles, the PC audio response
     slider, Models (State 7), Colours (`renderer.md` "Colours"); Default,
     Save, Apply.
   - Apply is live (`renderer.md` "Effect toggles"): most keys in place;
     glow, band, scanlines, bloom and the model set rebuild the scene
     (0.25–0.7 s). "As is" (the user): only all-default is guaranteed.
   - PC audio: the game's analyser, reversed, then its normaliser
     (`background_logic.md` "The analyser"); `[music] pc_response`
     (default 2, not the game's). The user: flicker right; the curve not
     yet judged.
   - The user has tested the settings window by hand (11-28: "I tested
     everything"), pause and resume, and the release's look. Not seen:
     a brand-new user's defaults (the clean-folder test migrated the old
     `%APPDATA%` ini), a real mouse drop onto the extractor exe.
   - Cost (11-28, 19 ships): 720p 377 MB private / 190 MB VRAM, 1080p 406 /
     212, working set ~212 (Next 8); CPU 1.0-1.9% of one core; frame 1.4 ms submit to fence (glitch on; 0.9 off; GTX
     1660 Ti). Next 8.
   - The motion-blur history is never drawn (Photo Mode's). The 1080p "2x2
     filter" is the final draw's half-texel shift, part of the recorded
     draw.
   - Running: `1.0.1` (11-29; the exe of `1.0.1-beta1`), the user's ini
     (1080p, Fury + HD). A user on Windows 11 build 26300 saw no backdrop
     with 1.0 (tray, settings and preview fine): the 24H2 desktop layout.
     1.0.1 adds that attach, the visible-`WorkerW` rule, the relaunch
     after an Explorer restart and `--attach-log` (`renderer.md` "Desktop
     attach"). The reporter: the beta works there (their word; no
     `attach.log` seen, so whether Progman carries the exstyle, and the
     relaunch on 24H2, are unknown). Untested: a cold start without
     Explorer; Explorer dying during our first second.
     Windows 10+ only as built (imports `GetDpiForWindow` and three
     more; 7 / 8 would need run-time lookups, 7 also another desktop
     attach). Under Wine there is no shell desktop to attach to; the
     preview window might run. Neither tried.
4. **CPU logic** (`docs/background_logic.md`), each against captures or
   recordings:
   - paths, cameras (guards included) and particle constants of modes 2,
     9, 10, 11, 5: bit for bit, one frame per captured path, both sizes;
   - sub-effect scripts: machine and every opcode, strips and quads at
     both sizes; extra draws equal to the port's pinned static run;
   - exposure adaptation and the bloom gate;
   - music: the game's normaliser, peak update and pulse on recorded
     analyser blocks; the analyser itself on the theme's audio (bands 8–14
     within 0.5%; its front end fitted, bands 0–7 unexplained and unused);
   - the glow attack and the wave pivot, against RPCS3's command buffer;
   - the band, per record and over time (RPCS3, 720p);
   - the widget's update on the game's frame dt (the wallpaper; the tools
     stay 1/60);
   - OnEnable's start effect: picked, stepped and drawn whatever the
     glitch setting (the user), over our image without the menu (the
     game's copies the menu too; at a real boot it runs during loading).
   - Not modelled: the 30 fps mode. Not necessary (the user): opcode 0C.
     Last of all: chain level 5. Unreachable: the clip-frame freeze.
   - Over time: rates equal the port's within one run's noise; nothing
     frame by frame.
5. **Open with the user: "a bit too fast / too frequent"**, since before
   the glow attack. No rate differs. Candidates, none proven: the glitch
   (was off, now on), no MSAA at 1080p (the port's launcher: 8), level.
   The user has not looked at `side_by_side.mp4` (D:). 11-28, the user:
   the game "morphs very frequently, you barely get to look at the
   ship": true of the game (77% of the time in cloud-changing shots),
   answered by the morph-wait slider (State 7).
6. **Converter** (`convert_model.py`, `convert_mmd.py`, root;
   `points2_format.md`): binary FBX, OBJ, and MMD `.pmx` with a `.vpd`
   pose (the user's model in six poses, by eye) → `models/User/`. The ship files are a top-down grid
   projection, not random samples; the converter does the same (`--style
   ship`) or covers every surface (`--style even`). Statistical check
   against Feisar. Two user models tried (a car; a humanoid: previews in
   `models/User/`).
7. **Models** (11-28, `points2_format.md` "Models in the wallpaper"): any
   set of `.points2` under `models/` (default `Fury`, each model equally
   likely; one alone works), a three-state checkbox tree, a Preview button
   (`--preview`, own window), two sliders, both "game" at the left: a
   minimum stay per model (`hold_seconds`) and a minimum wait between
   morph shots (`morph_wait_seconds`).
   WipEout HD's 13 ships converted by the extractor to `models/HD/` (off
   by default). No models: a black desktop and the settings window with a
   hint; play after Apply. Pinned checks unchanged (tools keep 12-of-19).
8. **Colours** (11-28, `renderer.md` "Colours"): Game / Hue shift / Custom,
   the game's peak kept, a per-hue table (±3% at 720p, ±2% at 1080p).

## Next

Re-read the reference's current state for an area before building on our
notes; tell the user about any disagreement first (CLAUDE.md). The user:
stop after each major addition.

1. **After the release** (small, in this order unless the user says):
   - Release zips: `tools/stage_release.py <root> <out> <version>
     [notes.txt]`.
   - The user's `User/` and `models.zip` in the root are theirs (ignored).
   - GitHub shows no licence type (our `LICENSE` adds a paragraph to
     0BSD): leave, or split the note into its own file.
   - Clean-up: `$FURIA_WORK\furia_*_1128\`, the pre-optimisation backup,
     the scratchpad's image dumps of the records.
   - Reproducible builds (proposal): `-Wl,--no-insert-timestamp` and
     `SOURCE_DATE_EPOCH`; a clean clone already builds byte-identical but
     for the PE timestamp and checksum. Prerequisites: Git Bash, MinGW-w64
     g++ 14 (with `windres`), CMake, Ninja, Python 3 (glslang's
     configure; `ENABLE_GLSLANG_BINARIES=OFF` would drop it); no Vulkan
     SDK.
   - `data/*.rec` hold no game image but the particle sprite (a soft dot
     in one channel, 32x32 with 5 mips; kept, the user 11-28); every other
     texture upload is zeroed by `make_data.py` (the menu's fonts, glyphs
     and pieces of draws 1047-1072, the bloom history's first frame).
     Possible: cut the record after the last played draw (1.6 MB of
     zeros). A formula for the sprite only if it fits exactly.
2. **The user's list:** the **Android live wallpaper** (section
   "Android"). Then: the frame-by-frame port comparison (5); more memory
   (8); an icon (none of the game's); an RGB mode beside the colours (the
   hue cycling over time, or a particle-program variant colouring by
   position / normal / the random bytes; the 11-26 corrupt program could
   be a variant, not the plan); a "point shape" option (6); `.pmd`, `.vmd`
   at a frame, the converter exe (4); the camera adjustment (3).
   Open with the user: whether the scanline and wave-decay tints follow
   the hue (proposal: no); the preview forcing static -> morph -> dynamic
   in turn (`force_kind`, a few lines); the `pc_response` verdict (1.5 if
   2 is too tame); whether long morph waits look dull (only the 8 static
   shots play meanwhile: runs of 9 at 1 min, 74 at 10 min; the
   alternative is stretching the formed part of a shot, a deeper change).
   Low priority (the user): a refresh button for the model tree (scanned
   only when the window opens).
   Known issues (public, `USER_GUIDE.md`): trail off and on leaves a
   residue until a restart; the window is tall (+51 px for the second
   slider at 96 DPI; beyond a 1080p screen at 200%); an install path
   outside the code page fails; the tree needs a reopen.
   Pacing (`FURY_PRESENT_TRACE`): 60.00 fps over 6.5 min in the user's
   session, but 90 frames over 25 ms (remote desktop, RivaTuner hooked
   in); 0-3 a minute in the engineer's runs. Not isolated.
3. **Custom models in the wallpaper** (the user):
   - loading and the tree: done (State 7). Left there: the window's
     width at 200%; data paths still ANSI (an install path outside the
     code page fails); one hang seen in `CreateWindowExW` on the WorkerW
     right after a force-killed instance, not reproduced;
   - **camera adjustment for non-game models** (the user 11-28): eye and
     target stretched per axis by the model's box against the ships' (13.3
     × 5.0 × 2.9), blended over a morph; never for `models/Fury`; detection
     by folder plus a tag the converter writes in the header's zero bytes
     (version, hints such as upright, opt-out); a toggle. To read first:
     how DoF and point size depend on the camera distance; cap extreme
     ratios. Then the converter stops forcing tall models into the ship
     box;
   - then, live: the nose direction (+z assumed), ship against even style,
     upright against lying for a humanoid.
4. **Converter** (main session, Python first; the user):
   - MMD: `.pmx` with `--pose x.vpd` done 11-28 (`convert_mmd.py`,
     `points2_format.md`; the user's model, six poses, by eye). Left:
     `.pmd`, VMD at a frame (`--pose x.vmd --frame N`), morphs, an optional
     posed OBJ. FBX/OBJ stay pre-posed. The user's test files (model,
     `.vpd`s, picture) are in the root: not for publishing.
   - the front guess is the longest horizontal axis: wrong for a figure
     with arms out;
   - later: glTF, STL, ASCII FBX; the off-lattice rule; then the exe (C++
     like the extractor, the engineer; an own small RNG in both so the
     outputs are equal).
5. **Frame by frame against the port** (the user 11-27). Stage 1: the
   port's `--fury-bg-seed`, `--fury-bg-pin`, `--fury-bg-path` mirrored in
   `fury_frames`; the port in place with them and `--1080p` (the game's own
   1080p, not `--1080p-true-msaa`), static, morph, dynamic; raw frames to
   D:; frame N against frame N by the game's counters. Stage 2: the seed
   without the pin, the port's bands and dt per frame fed to our side.
   First: what the seed fixes without the pin; recorders that give clean
   per-frame samples. Settles the exposure leftovers (the rate 0.025
   confirmed by no record; 1080p ~0.02 under the port) and is the
   remaining route to State 5.
6. **Toggle leftovers:** the particle sprite is not a toggle (the user
   11-28): later, a "point shape" option in the settings menu beside the
   colour picker (another texture, or an FP variant); combinations not
   run; no Vulkan validation layer on this machine.
7. **Capture leftovers:** start opcode 26 and a second 0D seed; the band
   over time at 1080p; 1080p opcodes 0A, 12.
8. **Memory** (the user's worry: RAM and VRAM). Measured 11-28
   (`$FURIA_WORK\furia_ship_1128\mem_*.txt`, `measure.ps1` in that session's
   scratchpad; Get-Process private bytes, `\GPU Process Memory` dedicated):
   floor (instance + device, no swapchain) 110 MB / 4.5 MB VRAM; player +
   scene +306 / +250. Known: instance buffer 47 MB VRAM (19 ships × 48 B a
   point), colour targets 27 MB (720p) / 40 MB (1080p) before MSAA twins,
   depth, mips. Our CPU copies are already freed after upload; the rebuild
   peak is 650 / 670 MB commit (ring 8 MB, was 32).
   **Accounted for 11-28** (`$FURIA_WORK\furia_mem_1128\`, `FURY_MEM_LOG=<file>`
   prints every allocation and stage; sums within 1%). Private bytes here
   are commit and mirror every VRAM MB (NVIDIA / WDDM): working set is
   ~225 MB. VRAM 720p 249 / 1080p 255: swapchain + NVIDIA present path
   117 (3 images 24, driver ~93, DXGI-layered present inferred), instance
   buffer 47, draw 1's depth 30 (720p: 2560×720 grid + 2× twin, D32S8) /
   17, target 0x2 + twin + snapshot 22.5 / 17, other targets ~25 / ~44,
   pipelines and sets 3. Private 416: mirror ~128, swapchain 122 + first
   frames 17, NVIDIA instance + device 58, before Vulkan 57 (52 of it
   RTSSHooks64.dll, injected at the STA `CoInitializeEx`: this machine),
   `dyn_` constants 8.3, the rest small; record, SPIR-V, clouds freed.
   Applied: objects no played draw binds are not made (target 0x1, the 11
   menu textures; live path only): −6 MB each side; hashes and both mode
   checks identical. Then (same day): 2 swapchain images, MAILBOX kept
   (−34 VRAM; CPU 1.0–1.9% of one core, GPU and pacing within noise of 3
   images, acquire never blocks; `FURY_PRESENT_TRACE=<file>`; FIFO at 60
   fps: 5% of a core and 50 fps); draw 1's depth made as its 2× twin
   alone (no grid, no per-frame DUNRES) and D32 where no drawn draw tests
   stencil (live path only; −22.5 at 720p, −8.4 at 1080p): hashes, 12
   mode checks, `fx_check` 94 PASS, replay dumps identical; fury_ab not
   rerun. **Now 720p 377 private / 190 VRAM, 1080p 406 / 212** (19 Fury
   ships; was 417 / 255, 429 / 261); working set ~212. Pause → resume
   with 2 images: the user uncovered the desktop twice (CPU time per
   second 0 → ~30 ms → 0, process alive).
   Proposals left, measured unless said: instance
   data 16 B a point −31, or current + next cloud only −42 (worker
   upload); draw 1 never writes depth (LEQUAL against a cleared 1.0): no
   depth attachment at all −7.5 / −8.4; COM in MTA −52 private where RTSS is installed
   (WASAPI, the settings window under MTA unchecked); aliasing the
   single-use snapshots −10…17; `dyn_` c[512] −7; NVIDIA "prefer native"
   present maybe −90 (the user's driver setting, untested). One quick
   reading after RivaTuner was closed: 385 MB private against 441 (the
   user's set), as its 52 MB predicts.
   Also: the 501 strip passes (a merged draw
   needs the viewport baked in and its own proof); the glitch is half the
   frame time.
9. **Tooling:** `logic_compare.py` has no pinned port log left; the older
   tools still read raw captures; `shader_table.json` may hold the corrupt
   draw-1 VP; `fx/morph11_base.*`, `morph11_rebuilt.*` are stale;
   `pin1080/*` were captured with MSAA Auto (they pass every check); a
   full-frame hash run costs ~4 min per 3600 frames at 720p (hash every
   5th at 1080p).
10. **`data/` without captures:** the frame description, sprite and
    textures from `extract.py`'s output instead of records made from RPCS3
    captures. Would also settle the captured images (1).
11. **30 fps mode:** for the Android port (`background_logic.md`).
12. **Later:** MSAA levels at 1080p as the port now offers (the user
    11-28, low priority; today's 1080p is the game's own, without MSAA;
    720p carries the game's 2× MSAA built in, never a separate option);
    multiple monitors; the desktop's resolution or a picker
    (above 1080p everything is scaled behind the game's back: the
    reference's `RENDER_RESOLUTION.md` option 3); chain level 5. The
    user's idea (undecided): draw the menu too, its buttons as configurable
    shortcuts; perhaps better as a Rainmeter-style app.
