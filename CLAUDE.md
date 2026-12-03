# CLAUDE.md

Guidance for Claude Code in this folder.

## What this is

A Windows animated desktop background and an Android live wallpaper
(`android/`, same core): WipEout HD Fury's menu backdrop
(`BackgroundAnimFury`) drawn natively with Vulkan, 1:1 with the game, at the
lowest CPU and GPU cost. The game's CPU logic is reimplemented by hand; its
shaders are translated once, offline. Nothing of the PS3 (PPU, SPU, FIFO, draw
engine) runs in the wallpaper.

**Read `docs/STATUS.md` first**: layout, "State" and "Next" are the status.
Parity with the reference: `docs/PARITY_TODO.md` (closed 2026-11-26).

## Rules (the user's)

- **The reference is read-only.** `$FURIA_REF` (the checkout of FURIA,
  the full recompilation and the source of truth; the tools read the
  same variable) may be read and run, never modified:
  no file written, moved or deleted there, by us or by a tool we start.
  - Run its port in place, nothing copied (the user, 11-27), only through
    `tools/port_inplace.sh`: log and working directory in a run folder
    here, memory reads only, only its own process killed, reference files
    newer than the start listed afterwards (must be none beyond the game's
    own). Keep runs few.
  - Dump and log switches (`RSX_ENGINE_PASS_DUMP`, `PS3RECOMP_VK_DUMP`, ...)
    point into this project or the scratchpad.
  - Three exceptions (the user, 11-26), no others: we may edit
    `port/docs/BackgroundAnimFury findings from live background project.md`
    (ours); RPCS3 may be run from there for captures, the files our run
    creates there then moved here (nothing that was there before is
    touched); and its RPCS3 patches may be enabled for a test run and must
    be disabled again afterwards (`patch_config.yml` back to byte-identical,
    hash checked).
  - That tree is someone else's work in progress and shares this machine: it
    may be mid-benchmark. Ask before a port run or any long, heavy job.
- **The reference's backdrop work is the more correct one.** Where our logic,
  renderer or docs disagree with its `BackgroundAnimFury` / menu background
  work, it wins: re-read its current state for the area before building on
  ours (it moves; e.g. the ship transitions' lag spike, fixed there 11-26).
  Report any such disagreement to the user first, before acting on it.
  Other published notes on `BackgroundAnimFury` are not a second source:
  they are ~95% the reference project's own. Always read the reference.
- **`GAME_DERIVED_do_not_share/` never leaves the machine**: captures, records,
  listings, extracted game data. Nothing from it in anything published.
  `data/` is its publishable derivative (`tools/make_data.py`): no game
  file verbatim, no ship geometry. `models/` and the user's test files in
  the root stay private too; the three example clouds in `examples/` are
  the only models tracked (the user, 12-03).
- **No emulation at run time.** Game code is read (from `work/recompiled`, our
  listings), then written natively. The copies in `engine/ps3recomp` are for the
  offline tools only (`fury_record`, `rec_spirv`, `fury_ab`).
- **Exactness first, then cost.** A change to what is drawn or computed is
  checked bit for bit (below). Prefer offline translation, resident buffers,
  instancing, low-resolution post passes, frame caps and pausing over anything
  that costs per frame.
- Keep `engine/ps3recomp` an unmodified copy of the reference's files (MIT);
  adaptations go in `tools/recorder/` (`mingw_compat.h`, `capture.h`).
- Commit, push, publish or download only when asked. This folder is the
  checkout of the public `FURIA-dev/FURIA-LWP`: tracked files hold no user
  name, email or machine path (`$FURIA_REF`, `$FURIA_WORK`), and nothing
  from `models/` or `GAME_DERIVED_do_not_share/`; sweep before a commit.
- **Android** (`android/`, STATUS "Android"): the same `src/` core; a
  shared change must leave Windows bit-identical. `$FURIA_ANDROID` (the
  user's Android port of FURIA, its toolchain and adb) is read-only like
  the reference and used in place. The phone is the user's own and runs
  the release-signed APK as their wallpaper: our package only, no
  uninstall without their word (a debug build does not install over
  it), no system setting, never "Set wallpaper", no power keys, never
  take the screen unless they say it is free. Low battery drain and GPU
  load first; never below 720p with 2x MSAA.
- Release APKs are signed by the user with their own key and password
  (`FURIA_RELEASE_KS`): never ask for, type or store the password; give
  them the command, verify the result.
- The user edits `README.md` on GitHub and says when: fetch and
  fast-forward before editing it; always fetch before a commit.
- Downloads need the user's word in chat, and the main session makes
  them: the engineer will not download on a relayed approval.
- Docs: write for a smart reader; no over-explaining.

## Build and run

Git Bash, MinGW-w64 (g++ 14), CMake, Ninja. From this folder's root:

```bash
bash tools/build.sh          # everything, into build/
```

- `build/furia-lwp.exe`: the wallpaper.
- `build/fury_replay.exe`, `fury_frames.exe`, `fury_logic.exe`: verification.
- `bash android/build-apk.sh`: `build/android/furia-lwp.apk`
  (`android/README.md`).
- `build/recorder/`: `fury_record.exe` (capture -> `frame.rec`),
  `rec_spirv.exe` (-> `frame.spv`), `fury_ab.exe` (capture -> the port's own
  Vulkan backend, dumped).

## Checks

There is no test suite; a change is checked against a reference result.

- **Truth before equality.** A check whose two sides share an input proves
  only that they agree (the A/B below shares the capture stream and missed a
  corrupt particle program until 11-26). A new record or behaviour also gets
  a check against the game itself: `tools/vp_check.py` (programs against the
  EBOOT's), `tools/snap_check.py` (RPCS3's own snapshots), a value recorded
  from RPCS3's or the port's memory, the reference's live sheets.
- **Renderer**: `fury_ab` (the port's backend) against `fury_replay`, compared
  with `tools/ab_compare.py`, bit-exact on every target, on every capture
  (`tools/rec_convert.sh` does it for a new one).
- **A shared renderer or data change**: the 12 `fury_frames --hash` sets
  identical before and after (roll, op27, op2E, start27, dyn, morph, at
  720p and 1080p; scripts and reference hashes under
  `$FURIA_WORK/furia_android_1203/`: `strips/hashes.sh`,
  `particles/hashes_modes.sh`, `opt2/hash_new/`). The fx / start / mode
  suites play the captures' own `.spv`, not `data/`.
- **Phone numbers**: seed-pinned content, cooled, GPU clock and
  temperature with each (`android/prof_run.sh`); no bit reference there.
- **Live path**: one live frame with the recorded values equals `fury_replay`
  (`fury_frames ... 0`); `tools/mode_check.sh`, `mode_check_1080.sh` (the
  played layout over a capture's base, draw 1 from the logic);
  `fx_check.sh` (the glitch segments).
- **CPU logic**: `tools/logic_bits.py` (bits against a recorded draw 1),
  `logic_compare.py` and `logic_by_path.py` (against a pinned port run),
  `fx_strips.py`, `fx_quads.py`, `fx_counts.py` (the scripts),
  `exposure_check.py`, `eq_native.py`, `eq_pulse.py` (music, against the
  recordings). Command lines in `docs/background_logic.md`.
- A change must leave the pinned mode (music none, exposure held to the
  record with `--hold-exposure`) bit-identical on these.
- Per-frame values against the game: `tools/post_check_rpcs3.py` (glow,
  wave); rates over time against a port run: `tools/timeline_compare.py`.
- **Cost**: CPU % and GPU load of `furia-lwp.exe` at 60 fps and
  paused, the desktop uncovered; say how it was measured.
- A check that cannot be run is reported as not run, never assumed.

## Shell traps

- Git Bash heredocs lose backslashes (`\n`, `\x..`): write scripts with the
  editor and run them.
- The host code page is cp932: open files as UTF-8 in Python (`PYTHONUTF8=1`).
- Git Bash rewrites arguments that look like `/paths`: `MSYS_NO_PATHCONV=1`.
  `cmd //c start "" /B` opens `B:/` (an error box): start the wallpaper
  with PowerShell `Start-Process`.
- Several ps3recomp sources are CRLF; keep line endings when copying or
  diffing (`diff --strip-trailing-cr`).
- `windows.h` defines `near` and `far`.
- `tools/build.sh` relinks every exe: stop the wallpaper first
  (`taskkill /F`), restart it detached after.
- Disks are nearly full: large dumps and check working folders go to D:
  and are deleted after a logged PASS. Every wait loop gets a timeout.
- A full-frame hash run reads back every frame: ~4 min per 3600 frames at
  720p. At 1080p hash every 5th. A stopped engineer can leave a script
  running that writes the same files: check `tasklist` before a rerun.
- A toggle or effect check needs an image difference, not only a
  crash-free run (11-28: two keys whose off images equalled default).
- GUI and registry tests use the exe's hooks (`FURY_SETTINGS_INI`,
  `FURY_RUN_VALUE`, `FURY_SETTINGS_SHOT`, `_ACTIONS`): never the user's
  `settings.ini` or Run key.
- A stopped script can keep running and write the same files as its
  rerun (11-28: a false DIFFERENT): kill by `tasklist`, rerun into a new
  folder.
- adb lists the phone only after its server restarted once
  (`kill-server`, `start-server`, from `$FURIA_ANDROID`'s root).
- D: has ~5 GB free.
- A recorder that polls the game's memory can pair values of two frames:
  key samples by the game's own counters before trusting a per-frame
  figure.

## Roles (the user's, 2026-11-26; as in the reference project)

- The main session is architect, director and reviewer: it reads, plans,
  decides what to check, briefs, reviews, and keeps the documents and memory.
  It runs commands to inspect and to check evidence.
- All implementation goes to the `engineer` subagent
  (`.claude/agents/engineer.md`: Opus 5.5, effort `medium`, the user's
  setting): every change to source, tools or build files. One engineer at a
  time; no other subagents unless the user asks. Spawn it without `model` or
  `effort` (either overrides its definition). Continue the same one with
  SendMessage while its context still serves the task.
- The one exception, the small-change lane: the main session makes a change
  itself when it is so small and quick that spinning up the engineer would
  cost more or take longer (one file, a few dozen lines, exact, no cost
  claim). It runs the check that covers the change, builds when code changed,
  and says in its reply that it made the change. A change that grows past
  this goes to the engineer. The converter (`convert_model.py`, Python) is
  the main session's by the user's word (11-27); its C++ exe is the
  engineer's.
- The engineer starts without the conversation. A brief names the goal, the
  files or area, the constraints, what done looks like and the check that
  proves it. Unrelated small fixes are not bundled into a task.
- While the engineer works, the host is its: no builds or heavy commands from
  the main session.
- Its report is a claim. Check the diff and rerun the checks, then tell the
  user. Corrections go back to the engineer.
- If you are the engineer, this section describes the other side; your own
  prompt holds your instructions.
