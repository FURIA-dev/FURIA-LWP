# Renderer

```
capture.rrc.gz ─rrc_stream.py→ .stream ─fury_record→ frame.rec ─rec_spirv→ frame.spv
frame.rec + frame.spv → Player (src/player.cpp) → furia-lwp / fury_replay
```

- **`capture.h`** feeds the stream to `fury_record` and `fury_ab`.
- **`fury_record`** runs the capture through the port's `rsx_dispatch` +
  `rsx_draw_engine` (the semantics verified against RPCS3), with a backend
  that records each call (`tools/recorder/fury_rec.h`; `rec_dump.py`
  prints it).
  - Memory blocks are applied before their command, as RPCS3's replay does.
  - The 2D-engine inline writes (subchannels 3/5) are done on the memory
    image: those are the FP constant patches.
  - `--only N` runs draw N alone, on the capture's inputs.
  - Swizzles are resolved here (`rsx_texture_component_remap`), so the
    player needs no engine code.
  - It answers the engine's optional hooks as the Vulkan backend does:
    `multisample_targets` (recorded as `REC_SAMPLE_GRID` before each bind),
    `srgb_view` (`REC_SRGB_VIEW`, refused for formats without an sRGB form,
    as `vk_srgb_twin`), `color_snapshot`, `texture_copy_target`.
  - The hooks added since (`shader_fetch`, `vertex_stage`,
    `update_vs_constants`, `readback_begin/_wait`, `set_forced_samples`) stay
    NULL: vertices are expanded on the CPU and constant files bound whole.
  - Since the 11-26 engine the 8 KB vertex constant file is bound only when
    it changed; the recorder keeps the last one and writes it for a draw that
    got none (before `REC_PS_CONST`), so every draw has its `REC_VS_CONST`,
    which the player sizes its buffers by. Sizing by `st.vs_n` instead would
    save 270 KB a record.
  - Format v5: `rec_unit.lod_bias` (SET_TEXTURE_FILTER [12:0], signed 4.8).
- **`rec_spirv`** translates the HLSL with the port's `rsx_shader_spirv.cpp`.
  Bindings follow `rsx_shader_spirv.h`. It also appends the backend's
  twin↔grid conversion programs (`s_ms_hlsl`) under `REC_MS_PROGRAM` ids.
- **The player** copies the port's `rsx_vulkan_backend.c` translations:
  blend, compare, stencil, wrap, sampler (LOD bias clamped to the device
  limit, `rsx_sampler_key.h`), colour mask, crossbar views (on textures too),
  depth format, multisample state (`rsx_vk_ms_key.h`: alpha to coverage on
  enable + A2C and alpha to one on bit 8, both at any sample count; the mask
  only above one sample).
  - `replay()` draws once and can dump the result (verification).
  - Antialiased targets (the 2x1 particle field) as `vk_ms_*`: a 2-sample
    twin at pixel size (depth too), one shade per pixel, the register's
    sample mask and alpha to coverage; sample i = grid column i. Whichever
    of twin and grid was written last is copied into the other by a
    fullscreen pass when the other is needed; clears clear both.
  - `prepare()` records draws 1–N into command buffers (one, or one per
    segment: "The sub-effect segments") that are
    resubmitted every frame. Per-draw data goes to GPU memory, and the
    recording and staging data are then freed.
  - Depth targets no draw tests are not created (the engine gives most
    passes an unused one).

## Verification

**A/B equality is not truth.** `fury_ab` and `fury_record` read the same
stream, so a fault in the stream passes every check below. It did until
11-26: RPCS3's captures follow some packets with a "tail re-emit" (the
previous packet's last n words again, at the same methods). The VP load
pointer advances per 4 words, so draw 1's program got 3 (static) or 4 stale
instructions and a shifted tail: 7 of 200 words wrong in static (35% lit
pixels instead of 26%, streaks), 171–199 of ~370 in the other modes (purple,
yellow, rainbow). The user saw it; the reference's live sheets
(`work/fury_pin/cmp_morph*/pairs.jpg`) are red.

- Fix: `rrc_stream.py` drops them (`tail_reemits`; also `rrc_vp.py`). All
  streams and records redone; only draw 1's VS changed. Old ones:
  `D:\…\2026-11-26_vp_tail_reemit\`.
- Truth checks (scratchpad scripts, not yet in `tools/`): draw 1's VP word
  for word against the EBOOT's program (0 differ, six pins); draw 1 replayed
  alone against the capture's own snapshot of the particle target (the
  previous frame's): 99.96–99.99% of pixels identical on all six
  (`fx/check/snap_vp/`). Only draw 1 was hit, in all 21 captures.
- The reference's `work/tools/rrc_vp.py` has the same flaw (its
  `rpcs3_cap_*/vp.bin` are wrong after instruction 40); its port never reads
  captures, so it is unaffected. In our findings document.
- Still on raw captures: `build_shader_table.py`, `locate_shaders.py`,
  `isolate_check.py`, `replay_compare.py`, `glow_model.py`;
  `shader_table.json` may hold the corrupted draw-1 VP. `fx/morph11_base.*`,
  `morph11_rebuilt.*` are stale.

**Against the port: bit-exact.** `fury_ab` feeds the same capture through
the port's own `rsx_vulkan_backend.c` (copied unmodified into
`engine/ps3recomp`, caught with `--wrap=rsx_draw_engine_set_backend` to see
its targets) and dumps them in the player's format. It sets the port's
defaults (`VK_DRAW_BATCH=1`, which gates the MSAA path; `RSX_ENGINE_PIPE_MEMO`,
`_PM_GROUPS`, `_VS_DIRTY`, `_RUN_HOLD`), except Write Color Buffers, which
stays 0: it would re-seed later targets from this frame's output instead of
the capture's memory, unlike `fury_record`. It clears the shader and pipeline
cache variables and async pipelines (those skip draws while one builds), so
it writes nothing but its dumps.

```
build/recorder/fury_ab.exe <stream> <dir> [--draws N]
build/fury_replay.exe <rec> <spv> --draws N --final <dir2>
python tools/ab_compare.py <rec> <dir2> <dir>
```

2026-11-02, engine refreshed from the port (blend constants, sRGB views,
2x1 MSAA, ROP rounding), on the port's pinned captures
(`GAME_DERIVED_do_not_share/capture/pin/`: static, morph9/10/11, dyn5/9):
- all colour targets identical after the last draw, in all six;
- static: the last target identical after every draw 1–51; morph11 (557
  draws, the mosaic): after every 25th draw and the last.

The live path (`prepare()`) was not dumped; it draws the same records. The
earlier menu2 result was against the pre-fix backend.

2026-11-26, engine refreshed again (all 52 files hash equal to the
reference):
- the new backend against the player on the 11-02 records: every target of
  all six identical, whole frame, cut at the last background draw (25 / 531)
  and with `RSX_ENGINE_LOD_BIAS=0`;
- `frame.spv` byte-identical in all six;
- `frame.rec` identical but for the repeated `REC_VS_CONST` (33 fewer, 37 in
  morph9/11; first at draw 8).

2026-11-26, v5 records (recorder re-emit, LOD bias, the port's multisample
rule; dumps and logs in `GAME_DERIVED_do_not_share/pin_v5/`):
- with the re-emit alone, all six records byte-identical to 11-02's;
- v5 records equal 11-02's with the bias field dropped; `frame.spv`
  byte-identical. Bias: 0 on the background draws, -1.5 from draw 26 / 532
  (the menu);
- `fury_ab` against `fury_replay`, all six, whole frame (51 / 557 draws, bias
  active on both sides) and cut at 25 / 531: every target identical;
- `fury_frames ... 0` equals `fury_replay --draws 25` on static, morph10,
  dyn5, dyn9 (`FuryScene` is bound to the 51-draw layout);
- `logic_bits.py`: 17 of 17.
- Every draw of the six captures is issued under ANTI_ALIASING_CONTROL
  0xFFFF0000 or 0xFFFF0001: alpha to one is exercised by none.
- `fury_ab` and `fury_replay` do not create their output folders.

## The sub-effect segments (11-26)

What the scripts are: `background_logic.md` "Sub-effect scripts".

- **`tools/rec_splice.py`**: `cut` removes a run of draws; `splice` inserts a
  donor record's draws after a base draw (fresh ids, the donor's composite
  target and depth mapped onto the base's, pipelines brought along); `alts`
  inserts a chain and alternatives. It writes the spv as `rec_spirv` would.
- **`fx/static_fx`** (562 draws; `fx/modes_fx`, what the wallpaper plays, adds draw 1's variants): `pin/static`
  with, after draw 5, the chain (morph11 6–10) and the alternatives: strips
  (morph11 11–511), blend (op03 draw 11), levels 1–4 (op25, op24, op23, op22
  draw 11).
- **Player:** `prepare` takes a list of adjacent segments, one command
  buffer each; `frame_commands(out, mask)` submits the chosen ones. A frame
  is before, chain, one alternative, after. Each segment's end returns the
  MSAA twin and grid to the state the first found.
- **Scene** (`set_fx(op, seed)`): writes the strips' vertices and
  c[512..513], the blend's c[467] or the quad's c[512..513] from the logic,
  and the band's viewport. A 250-strip opcode moves the unused strips
  outside the clip volume (c[512] = 0, c[513] = (2, 2, 0.5, 0)). The chain
  is skipped when nothing is drawn (closing frame, 0C, level 5).
  `show_fx(false)` (the tray's toggle off) draws no segment; the logic steps
  the scripts either way.
- **Checks** (`tools/fx_check.sh <name> <op> <seed>` per single-opcode
  record R; log `fx/check/fx_check_all.log`), all bit-exact:
  - R cut and spliced back replays as R, every target;
  - the live path with the opcode forced (`fury_frames … 0 <dir> --fx-op
    <op> --fx-seed <s>`), its data from the logic, equals R's replay: on R
    rebuilt and on the full `static_fx` layout over R's base;
  - the full layout without a step equals R's base.
  Passing for 14 records: 03, 0A, 0D ×3, 1D ×3, 12, 22, 23, 24, 25, 2E (full
  layout only: the 250-strip cull), morph11.
  - Toggle off: `fury_frames fx/static_fx … 3600 <dir> 30 --fx-off` equals
    `fury_frames pin/static …`, every dumped frame.
- **Not checked:** frames in sequence against any reference (none exists).
  **Not drawn:** level 5, 0C's clear, the 30 fps runner.
- **Cost** (`fury_frames`, submit to fence, GTX 1660 Ti, 600 logic-driven
  frames): strip frames 8.3 ms (501 passes, each with a full barrier), blend
  and quad frames 3.5 ms, plain 3.35 ms; mean 3.74 ms. 4.3 MB of host data,
  2.5 MB of chain targets; private bytes unchanged within noise.
- **Strip runs in one pass** (12-03; `Player::merge_runs`, live path only,
  the runs from `FuryScene`'s strip alternatives; `fury_frames --no-merge`,
  Android `merge=0`): a draw joins the pass the draw before it left open when
  only state lies between them, same command buffer, attachments, depth,
  sample grid and render area, no conversion due, and none of its textures is
  an image of the pass; anything else ends the pass first. Same draws, state
  and order; only the boundaries (End, the full barrier, Begin) go. stderr /
  logcat give what merged and where else the rule would hold.
- **A depth test that cannot fail** (12-03; `Player::drop_dead_depth`, live
  path; `fury_frames --keep-depth`, Android `depth_drop=0`): a draw is drawn
  without its depth attachment when the image holds its clear value 1.0 (a
  whole depth clear to 1.0, no drawn draw has written depth since), the draw
  writes no depth, tests no stencil and compares LEQUAL or ALWAYS: every
  fragment the clip keeps passes. Draw 1 at both sizes (its variants share
  its render state). 12 hash sets identical; Fold6 dynamic mode 5 draw 1
  29.1 → 16.6 ms; GTX 1660 Ti within noise.
- **Conversions without a load** (12-03, `Player::ms_run`): a colour twin /
  grid conversion overwrites every sample of its destination (full-image
  triangle, no blend, mask RGBA, a plain Load, per sample to the twin), so
  its load is DONT_CARE; depth conversions keep LOAD. 12 hash sets identical.
- **Build time** (12-03): `draw_info` / `bound` answer from an index per
  draw marker built in one walk (cleared with `rec_`); `FuryClouds::
  load_files` decodes on up to 8 threads and takes results in file order;
  `Player::premake(keys)` makes a previous build's pipelines on threads
  (`make_pipeline` / `make_ms_pipeline` read only), joined before
  `build()`, which finds them by key and destroys the unasked. Timing
  hook `fury_time_*` (`FURY_TIME_LOG`). 12 hash sets identical.
- **Draws without a load, twin cleared with its target** (12-03,
  `Player::dont_care_loads`, `twin_clear`): a draw that begins its pass and
  overwrites every sample loads DONT_CARE, proven per draw at prepare
  (no blend, mask RGBA, no test, no kill, scissor and viewport over the
  area, no texture of the pass, the position evaluated to one rectangle
  covering the area; `fixed_geometry` for per-frame draws the scene only
  feeds fragment constants). Rejected: blended, RGB-masked, partial quads,
  meshes (the offline `tools/overwrite_check.py` proves two of them full),
  draws whose geometry the scene writes. A colour target cleared just
  before an antialiased draw gets its twin cleared with it (720p draw 1).
  12 hash sets identical; GTX 1660 Ti 0.94 -> 0.91 ms.
- **Optimised SPIR-V** (12-03): `data/*.spv` are the records' containers
  through `tools/spv_opt.py --recipe exact` (`make_data.py`; SPIRV-Tools
  v2026.4). The recipe computes no float: inlining, store forwarding, SSA,
  unrolling, scalar replacement, dead code, our integer-only fold of the
  unrolled indices; never `-O` or a folding / simplifying pass (they
  reassociate floats unless NoContraction). 12 hash sets identical on the
  GTX 1660 Ti, no gain there; on Adreno 750 the vertex programs of modes 5,
  9, 10 went from ~26 ms to static's cost. The capture records keep their
  own unoptimised `.spv`: the fx / start / mode suites do not cover `data/`.

## The particle draw (instanced, 11-26)

**Stripped records (11-28, `data/*.rec`, `tools/make_data.py`):** draw 1
keeps its header and its first quad (attribute 3, the corner stream; the
other attributes zeroed) and 6 indices; −14.8 MB a record. Told by payload
size (`rec_draw_kept`: whole → nv, 16 + 4·stride + 24 bytes → 4, else
refused); no format change. Drawn instanced only (`fury_replay` and
`load_clouds` refuse it; the first selection is cloud 0 until the logic's
first frame). Equal to the full record on 3600 frames (720p) and 720
(1080p). A record by kind (720p, 30.5 MB): draws 15.1 (draw 1: 14.8),
`c[512]` per draw 8.9, target seeds 3.8, textures 1.9, HLSL 0.2.
Texture uploads are zeroed too, all but draw 1's sprite: the menu's fonts,
glyphs and interface pieces (draws 1047–1072, past the last played draw)
and the bloom history's first frame, which the live path never shows
(frames identical with it black). The target seeds are black as captured.

- **Data** (`src/fury_clouds.cpp`): all 19 `.points2` decoded once at start
  to 48 B per point (position half → float, w = 1; bytes +10..13 and +6..9
  each / 255.0f), as the engine's vertex fetch does, so no device decode is
  involved. One device-local buffer: corners, indices, clouds (47 MB).
- **Draw:** binding 0 the 4 corners (attribute 3, per vertex); binding 1
  cloud A per instance (attributes 0, 1, 2); binding 2 cloud B's position
  (attribute 5; morph and dynamic programs only).
  `vkCmdDrawIndexed(6, min(countA, countB))`, indices 0,1,2,2,3,0 as
  recorded. `frame.spv` unchanged. A = obj+0x244, B = +0x248 (`0x139E64` →
  `0x135B58`; attribute 5 only when a stack argument ≥ 0, −1 on the static
  branch). The game bounds static draws by B's count too; a third bound
  (r3+0) is not read.
- **A change** (`FuryScene::set_clouds` → `Player::select_sources`): draw 1
  has its own command buffer, re-recorded (~12 commands, 50–64 µs); no
  upload or allocation. Change frame 0.89–0.93 ms submit to fence against
  0.83.
- **Checks**, bit-exact:
  - `fury_frames <pin> … 0 <dir> --cloud-check`: the record's draw-1
    vertices and indices rebuilt from the clouds, all six pins. Pairs A / B:
    static qirex_c1; morph9 qirex_c1 / mirage_n1; morph10 assegai_c1 /
    feisar_c1; morph11 auricom_c1 / assegai_c1; dyn5 qirex_c1 / mirage_n1;
    dyn9 egx_c1 / triakis_n1. Swapped or wrong pairs fail.
  - `fury_frames <pin> … 0` equals `fury_replay --draws 25` (static,
    morph10, dyn5, dyn9; morph9 and morph11 through their strip opcode,
    `fx_check.sh`). Output target only.
  - Six other pairs against a replay with draw 1 re-expanded by an
    independent decode; `--cloud-switch` at frame 1 equals `--clouds`.
  - `--recorded` keeps the old path.
- **Modes** (`fx/modes_fx` = `static_fx` + draw 1 of morph9, morph10,
  morph11, dyn5 as variants; `rec_splice.py variants`; record mark
  `REC_VARIANT_MARK` 0xFFFE0000 | k<<8 | draw, skipped by replay):
  - all variants' pipelines and sets are built at prepare;
    `select_instanced(variant, a, b)` is the same re-record (54–122 µs).
    The scene picks the variant of the logic's mode (told by the recorded
    c[462] and attribute 5) and the logic's two clouds, static included.
  - Outside draw 1 the six pins have the same layout and read the same
    values, except draw 25 fc3 (exposure) and draw 22 PS c[2..5].y =
    0.109375·fc3 + 0.5625. Mode 9's program is the same in morph9 and dyn9.
  - `start()` refuses a kind whose modes the record lacks.
  - Check (`tools/mode_check.sh <name> <kind> <path> <frame> <a> <b> [op]`,
    log `fx/check/mode_check_all.log`): the modes layout over the pin's
    base, draw 1's variant, constants and clouds from the logic
    (`fury_frames … 0 --at …`), equals the pin's replay: morph9 (op 0x26),
    morph10, morph11 (0x27), dyn5, dyn9, static. A wrong frame, cloud or
    kind fails. Static over 3600 frames, glitch on and off: unchanged from
    the build before.
  - `fury_frames … 7200 --fx --kind any`: 9 program and 7 cloud changes;
    submit to fence 1.10–1.43 ms by mode, change frames no slower.
  - Not checked: the roll's path order, change timing, later dynamic
    sections (no reference); no validation-layer run (the SDK is gone from
    this machine).
- **Cost** (600 static frames, submit to fence): 3.1 → 1.05 ms; with the
  glitch 3.5 → 1.37. Private bytes 353 → 386 MB, GPU dedicated 178 → 229,
  shared 83 → 69.
- The wallpaper needs `<envsettings folder>/points2`; shows qirex_c1.
- The single-opcode captures hold other clouds than the pins (feisar_c1
  static; icaras_c1 / mirage_c1).

## 1080p (11-26; the glitch effect 11-27)

The game's own 1080p path, as the port verified it
(`work/fury_pin/recheck_1124/results.txt`).

- **Records** (`pin1080/`): `static` from the reference's pinned capture
  (`$FURIA_WORK\_obsolete\2026-11-24_fury_bg_recheck\r1_rpcs3_1080\`; static
  path 2, frame 475); ours, unpinned (music in particleColour):
  `morph0_1080` (mode 9), `morph1080` (10), `morph6_1080` (11, caught with
  chain + op 0A: its draw 11 has c[467].a = 0.8), `dynamic1080` (5). Played: `fx/modes_1080` = static +
  the four as draw-1 variants (their draw-1 state equals static's byte for
  byte).
- **Captures of a kind** (`tools/kind_capture.ps1`, `kind_hold.py`,
  `rpcs3_1080_config.yml`): RPCS3's patch "1080p: scene width held at 1920"
  only; the kind and path forced by writing PickPath's fields, g+0x448
  (kind, read at 0xA3168) and g+0x444 (path index, ≥ 0 forces; 0xA3010).
  `tools/rec_convert.sh`: capture → record, `vp_check`, A/B.
- **Frame at 1080p:** 51 draws, 25 background. Particle target a plain
  1920x1080, which is also the composite target. No 1280x720 copy pass; the
  blur is 10 ping-pong passes at 240x135 (720p: 9 at 160x90); draw 25 reads
  the composite directly; bloom history at draw 11 (12). No separate "2x2
  filter" pass. Sub-effect chain 960x540 … 60x33. `FuryScene` finds the
  carries by shape and the height from draw 25's target.
- **Checks:** A/B every target identical on all five; `tools/vp_check.py`
  (draw 1's VP = the EBOOT's, 0 words differ; no draw runs a non-EBOOT
  program); `fury_logic --at 2 475 --height 1080` 17 of 17 on static; the
  unpinned ones all but particleColour (one common factor);
  `tools/mode_check_1080.sh` PASS on the five (`--unpinned`: c[466] taken
  from the logic), controls fail. 720p unchanged (3600 frames).
- **Not checked:** the particle snapshot (`tools/snap_check.py` works at
  720p; at 1080p the block at the shared target is an earlier composite);
  the trail snapshot (needs a run up to the previous frame).
- **Exposure:** adapted since 11-26 (`background_logic.md` "Exposure");
  before, the record's fc3, 3.502 (RPCS3); the port has 3.455–3.460.
  Held, as at 720p. Draw 22 follows the same rule (0.9455).
- **Wallpaper:** `[display] resolution=720|1080`, tray items; a change tears
  down player, scene and swap chain in process. Blit NEAREST when sizes are
  equal (1:1 on a 1080p monitor). The user has used the switch: works,
  looks right.
- **Cost:** frame time as 720p within noise (0.8–1.3 ms by mode).
- **The glitch effect** (11-27):
  - Captures, one opcode a run (`fx_capture.ps1 <op> -Res 1080`; the
    user's settings, read back from each run's log: 1920x1080, Shader
    Precision Ultra, MSAA Disabled; `rpcs3_1080_config.yml` had MSAA Auto
    before, under which `pin1080/*` were made): 27, 2E, 03, 22–25, 0D and
    1D with a seed. Records `fx1080/op<XX>`; working files
    `$FURIA_WORK/fury_capture_1127`.
  - Played: `fx/modes_fx1080` (`static_fx1080` = `pin1080/static` + op27's
    chain + the alternatives, then the four draw-1 variants); fallback
    `modes_1080`. `FuryScene` takes the segments' size from draw 25's
    target; the tray switch works at 1080p (default on since 11-28).
  - Strips: 0x26..0x2D 501 viewports of 1920x2 at y = int(1080·y); 2E 250
    of 4: the formula, 501 of 501 and 250 of 250.
  - Checks: A/B 18 of 18 targets on the 9; `vp_check`; `fx_check.sh <name>
    <op> <seed> --1080` 35 PASS (b1 not run on 2E); `mode_check_1080.sh …
    --fx [op]` on the five; `fx_quads.py`; 720p unchanged (59 + 6 PASS).
    `snap_check` only in a weak form (the replay with the opcode nearer
    the snapshot than without on 8 of 9, not on 03).
  - Cost, headless: submit to fence 1.32 ms glitch on (a strip frame
    5.7 ms), 1.02 off; `scene.frame` 5.6 / 3.0 µs.
  - Open: one `--fx-off` run of 3600 frames differed from `modes_1080` by
    one level on 2 pixels of one dump; three reruns did not. Not seen on
    the live wallpaper yet. No 1080p capture of 0A, 12.

## OnEnable's start effect (drawn, 11-27)

The game's side: `background_logic.md` "Built 11-27".

- Records `start720/`, `start1080/` (`start_fx_capture.ps1`,
  `start_convert.sh`; A/B identical on 16, `vp_check` clean); played
  layouts `fx/modes_fx_start`, `fx/modes_fx1080_start`
  (`start_layout.sh 720|1080`), picked first by the wallpaper.
- `FuryScene`: the start segments (own chain + alternatives) after draw
  25; draws 6..25 become an always-drawn segment on such records. `Alts`
  shared with the backdrop's segments. `draw_start_fx`, `force_start_fx`;
  `fx_on()` is the backdrop's only. Descriptor pool 2048 (1076 draws).
- Departures: no menu, so the effect copies our final image; its chain
  has its own targets (the game reuses the backdrop's; each is rewritten
  before it is read; memory not measured).
- Wallpaper: drawn whatever the glitch setting (the user); the glitch item
  governs g+0x16E0 only. `fury_frames --start-fx | --start-op | --start-seed`.
- Checks: `start_fx_check.sh <res> <name> <op> 0x01cda8fa`, 8 opcodes ×
  2 sizes, 32 PASS each: opcode draws against `fury_logic`; our layout +
  `--start-op` = the capture with its menu draws cut, byte for byte; no
  step = the base; the game's frame with menu against ours on pixels the
  menu cannot have reached (69–91% of the frame, all equal; under the menu
  unprovable). `start_live_check.sh <res> 600`: without `--start-fx` =
  `modes_fx` on 600 hashes; with it only frames 1–14 differ.
- Cost: 1.23–1.26 ms a frame against 1.25–1.29 without (1080p, headless).

## Effect toggles (11-28)

`settings.ini` `[effects]`, all `0|1`, default 1 (the glitch stays
`[display] glitch`, default now 1); applied live by the settings window. `FuryEffects`
(`fury_scene.h`), `FuryLogicToggles` (`fury_logic.h`),
`Player::skip_draws`; `fury_frames --effects <ini> | --effect key=0|1`.
All default: frame, logic values and rand() order bit-identical to before.

The frame, for reference: 1 particles; 2 trail (particles + 0.647 × last
frame's target); 3 glow attack; 4 wave; 5 composite; 6 band; 7 scanlines;
8–10 downsampling; bloom history (720p 11–12, 1080p 10–11; dead at
default: draw 25 `fc0.x` = 0); ladder to 21 (the exposure read); 22 bloom
gate; 23–24 blurs; 25 resolve `frame·fc3 + bloom·fc2.x + fc4`.

| Key | Off |
|---|---|
| `music` | bands pinned as source none; PC capture stopped; pulse, glow pulse and wave constant |
| `particle_pulse` | pulse held at 0.9999928 |
| `glow_pulse` | draw 3's byte at the floor (5) |
| `wave` | no music offset; the pivot still follows the ship |
| `start_pulse` | brightness 0.7 from frame 1; rand() calls kept |
| `colour_ramp` | the ramp register 0 |
| `fog` | fogFactors y = 0, z = −FLT_MAX, w = 1: no fade, no cull |
| `dof` | dofFactors y = 0: sprites at in-focus size (a darker image) |
| `camera_motion` | each shot held at t = 0; cuts and clouds run on |
| `paths_static`, `paths_morph`, `paths_dynamic` | the kind re-rolled (≤ 64); all three 0 = all on; a departure from the game's order |
| `trail` | draw 2 `fc2` = 0; no draw saved |
| `glow` | draws 3–4 and the pair's copy skipped |
| `band` | draw 6 and its full-size snapshot skipped; the exposure differs over time |
| `scanlines` | draw 7 skipped; the exposure differs over time |
| `bloom` | history, 22–24 and a copy skipped, `fc2.x` = 0; exposure unchanged; alpha differs (not shown) |
| `exposure` | held at the record's value (720p 3.33736, 1080p 3.50205); no read-back |
| `start_effect` | not drawn; still stepped |

- Checks: 3600 frame hashes default before = after at both sizes;
  `fury_logic` output byte-equal on four runs; the whole existing set
  green; band, scanlines, glow, trail off = the record with those draws
  cut, byte for byte; bloom and all five off: RGB equal; each key alone
  and all off, 600 frames at both sizes, no crash, the path order the
  default's except under the path keys. Logs and one image per key:
  `$FURIA_WORK\fury_capture_1127\toggles\`.
- Saved, 1080p headless, glitch off: 0.90 ms → glow 0.84, band 0.83,
  bloom 0.83, scanlines 0.86, all moderate 0.64; glitch on 1.82.
- **The "bloom history" is Photo Mode's motion blur** (read 11-28). The
  resolve FP: `lerp(frame, history·fc1.y, history.a·fc0.x)`, then bloom,
  exposure, `fc4`; the history touches neither RGB nor alpha at fc0.x = 0.
  `func_000685A0` branches on byte `0x7A2D80+0x430` (bss, 0): set →
  `0x39d9c4` with f4 = `*(0x73BB20+0x2C)` (the weight; 1.0 in the file),
  clear → `0x39becc` (no weight; 0x68AB8). The only writer of both is
  `func_00065C48(enable, f1, f2 = weight, vectors)`, called only from
  `func_0017EB50`, whose strings are Photo Mode's ("Phot…", "DOF ",
  "Lens", "Shut…", "Expo…", "Tile…"). So at the menu the game draws the
  history every frame and never shows it: fc0.x = 0 in all 60 records.
  `0x39becc` itself not read.
- So the history is never drawn (`fury_frames --keep-history` draws it; a
  guard keeps it when a record's fc0.x ≠ 0, the two draws are not one
  target's, or another draw samples it). Hashes skip = keep = the build
  before (720p every frame, 1080p every 5th); ~0.02 ms at 1080p.
- `fog`, `dof` (`particle_constants`, `neutral`): they bite only where
  the path's start lies inside the cloud's depth. fogStart / dofStart:
  static 0, 1, 2, 4, 7: 3–6; static 3, 6: 20 (5: 20 / 10); dynamic 0
  section 0: 10 / 100, section 1: 10 / 11; dynamic 1 section 2: 10 / 100;
  every other dynamic section and **every morph path: 100**, image
  unchanged. Differing pixels at 1080p: static 0 f240 fog 973k, dof 597k;
  dynamic 0 f899 22k / 14k; dynamic 1 f1000 fog 24k. Modes 9, 10, 11 on a
  test envsettings (starts 6): 195k–464k each. Registers per frame:
  `fury_frames --consts <file>`. Logs, sheets:
  `$FURIA_WORK\fury_capture_1127\toggles2\*_r2`, `images_r2\`.
- **Live apply (11-28, the settings window):** `FuryScene::update_effects`
  in place for the logic keys, trail, exposure, start_effect, glitch;
  `shape_differs` → a new player and scene that adopt the old targets
  (`Player::adopt_targets`) for glow, band, scanlines, bloom (0.3–0.4 s in
  `fury_frames`, 0.5–0.7 s live at 1080p). Draw 2 is now always a
  per-frame draw and the exposure read always taken (exposure off holds
  fc3 and the gate, the adaptation runs unseen). `fury_frames --effects-at
  <frame> default|key=v,...`. Checks (900 frames, switch at 600, back at
  750, both sizes): band, scanlines, bloom, exposure equal a run started
  in that state and return to default exactly; glow exact on, default
  again after ~100 frames; trail equal after ~110–125 frames and never
  exactly default again (≤ 4/255 on 0.15% of pixels: the 0.647 feedback
  keeps 8-bit residue); fog equal after 150–200. History in the feedback,
  not logic. Default hashes and the logic set unchanged. Logs:
  `$FURIA_WORK\fury_capture_1127\settings\`. Test hooks: `FURY_SETTINGS_SHOT`,
  `_DPI`, `_ACTIONS`, `_INI`, `FURY_RUN_VALUE`, `FURY_LOG`.
- Not built: the particle sprite (shader-baked). Not run: combinations,
  the live wallpaper with keys off, the validation layer.

## Colours (11-28)

`[colours] mode=game|hue|custom`, `hue=<deg>`, `particles=<h> <s>`,
`ramp=<h> <s>` (−1: the game's own); `fury_frames --colours <spec>`;
`FuryColours`, `fury_colours_resolve`. Applied live in place.

- **Rule:** the envsettings' Particle Colour and Particle Ramp Colour in
  HSV (double, one rounding to float): hue mode adds the angle to both;
  custom takes hue and saturation, v stays the game colour's peak channel.
  The game's factors then apply unchanged. `game` reads the envsettings
  as before (bit-identical); hue 0 equals game bit for bit. `#rrggbb` is
  sRGB, decoded to linear first.
- **Tints:** the sprite is white, the FPs hold no colours, the glitch
  passes, band, trail, composite and start effect are channel-symmetric
  (a +120 / +240 turn with scanlines, glow and bloom off equals the game
  frame with its channels rotated: 0 of 921600 pixels differ). Not
  symmetric, left as the game's: scanlines (every 4th row × (0.05, 0.1,
  0.25)), the wave / glow decay (0.94, 0.94, 0.955), the bloom gate and
  the exposure read (luma weights).
- **Sweep** (12 hues, exposure free, 4 shots, lit pixels against game):
  mean peak channel −7 … +23% linear (worst −11 / +35 at 240°), −5 … +13%
  sRGB; luminance up to ×3 for yellow-green, −60% for blue (the exposure
  follows luma: fc3 3.24 game, 2.54 at 60°, 3.62 at 240°, cap 4).
- **Table** (built): v = v_game × k(new hue, sat) / k(game hue, sat),
  k = 1 + s·(K(h) − 1), K at 0…330° = 0.9991, 1.1445, 1.1353, 1.1003,
  1.0168, 1.0188, 0.8774, 0.8160, 0.7154, 0.7432, 0.7855, 0.9494 (linear
  between, wrapping; fitted in three sweeps; `fury_frames --colour-k`
  replaces it). After: mean peak per hue −2.8 … +2.8%, single shots −7.7
  … +10.1% (static shots brighter at blue). Game hue and saturation give
  exactly 1. Not measured at 1080p.
- Not run: the ChooseColor dialog (its scripted setter only), 1080p.

## Captures of single opcodes (11-26)

RPCS3 run from the reference's `toolchain/rpcs3` (the user's permission,
CLAUDE.md), one capture a run, the game held on one opcode by writing the
process's memory.

- `tools/fx_capture.ps1 <op> [-Seed <s>]`: one run. It starts `fx_hold.py`
  (script 6's words overwritten with the opcode, its address written to
  `g+0x16E0` every 20 ms once the game has run a script of its own; with a
  seed, the timer `g+0x16E4` held at −1000 and the seed written to the slot
  `0x772490`, so the step never advances) and `rpcs3_fx_capture.ps1`
  (our copy of the reference's script: Alt+C sent until RPCS3's log confirms;
  `--config tools/rpcs3_fx_config.yml`, a copy of the reference's 11-01
  720p config), then moves the new capture here. It takes the foreground
  and sends keys: nothing else on the desktop meanwhile. Refuses to start
  while an `rpcs3.exe` or `WipEoutHD.exe` runs.
- `tools/fx_convert.sh <op>`: capture → stream → record → spv, then the A/B.
  `fx_draw.py`: a draw's constants and vertices. `fx_layout.py`: two
  records' layouts draw by draw.
- Results (`GAME_DERIVED_do_not_share/capture/fx/`, `fx/op<XX>[_s<seed>].*`):
  03, 0A, 22, 23, 24, 25, 0D, 1D, 0D ×2 / 1D ×2 / 12 with a seed (57 draws),
  2E (306): `fury_ab` against `fury_replay`, every
  target identical, whole frame. `op03_1080`: the same at the reference's
  live 1080p config (kept; chain 960x540 … 60x33).
- The reference's live RPCS3 state differs from the pinned captures': config
  1080p, and only the "1080p: scene width held at 1920" patch on (seed, pin,
  attract-never, fast boot off: the attract demo starts after 60 s). At 720p
  under it one menu draw (the help text) has scissor (107, 573, 473, 67)
  against the pins' (127, 564, 454, 64); the 25 background draws match.
- Its `rpcs3_menu_capture.ps1` detects the menu on the autosave screen at
  the live config, ~12 s before the backdrop draws; its Alt+C (SendKeys)
  did not reach RPCS3 in two runs.
- RPCS3 rewrites on every boot (left alone): its logs, `RPCS3.buf`,
  `GuiConfigs/*`, the game's `PARAM.SFO`, trophy icons, a cache indicator.
- A/B dumps are large (30 MB a side a capture): move them to
  `$FURIA_WORK\backgroundanimfury_obsolete` (same relative path) once a check has
  passed; C: is nearly full.

## From the port since 11-02

- **The 557-draw frames** (the sub-effect scripts, any path; not mode 11:
  `background_logic.md` "Sub-effect scripts"): 501 one-pixel strips, one
  pipeline, one texture state (the 640x360 chain, 5 levels), the same game
  constants. The port's note that one merged QUADS draw is exact misses the
  viewport: each strip has its own (the engine's c[513]); positions are
  all ±1. A merged draw must bake it into the positions; unverified.
- **Particle draw:** 52-55k points x 4 through the frequency divider (211,476
  vertices at the pinned frame); 1.7 MB of source, 13-17 MB expanded. The port
  open item: decode on the GPU (UNORM8 may come out 1 ulp off on 126 of 256
  values).
- **1080p** (`--1080p-true`): a plain 1920x1080 particle target, no MSAA; the
  port matches RPCS3 there (trail max 2) apart from the band. The cleaner
  reference for render-resolution options: RPCS3's AA sampling error does not
  apply.
- **The port's glow and blur** differ between two runs of one exe by mean
  0.017, max 7 (VRAM layout or run to run, not separated); particles and trail
  by 0. A comparison against a live port run must allow that.
- **The final image is not frame-determined** (the band's vblank clock): two
  runs compare by pass dump, not whole frame.
- An RPCS3 capture's render-target snapshots are the previous frame's outputs.
- The port's re-check of 11-24 (`work/fury_pin/recheck_1124/results.txt`): no
  regression at 720p after its November renderer changes.

## Against RPCS3 (superseded, kept for context)

`isolate_check.py` put draws 4, 5, 7–9, 15, 16, 19 and 28–30 within 1 level
(target snapshots are the previous frame's: not accounted for then). The rest
weren't comparable for these reasons:
- MSAA Auto wrote the 2-sample target back with duplicated columns.
- RPCS3's alpha and feedback write-backs are unreliable.

Fixed on the way:
- The texture crossbar belongs to the view (`AA93` on the particle texture;
  without it the particles were ~10× too bright).
- RPCS3's trace repeats 12 words of draw 1's VP upload: noticed then, fixed
  only 11-26 ("Verification").

## furia-lwp.exe

- **Window and output:** a WorkerW child on the primary monitor
  (per-monitor DPI aware: 1920x1080 physical at 125% scaling, measured). The
  background's last draw (25; the menu's draws are not played) is blitted
  to the window: NEAREST when the sizes are equal (1080p on a 1080p
  monitor), LINEAR otherwise.
- **Desktop attach (`find_wallpaper_parent`, 11-29):** after 0x052C,
  Progman with a direct `SHELLDLL_DefView` child is the 24H2+ layout: ours
  is a layered child of Progman (`LWA_ALPHA` 255) placed below the
  DefView, Progman's own `WorkerW` below ours, re-asserted at the 250 ms
  check. A freshly started Explorer also keeps the DefView in Progman and
  ignores 0x052C for a while (~18 s here): unless Progman has
  `WS_EX_NOREDIRECTIONBITMAP`, 0x052C is resent every 250 ms until the
  DefView moves out, or 20 answered sends, or 60 s. Otherwise classic: a
  child of the first visible top-level `WorkerW` without a DefView after
  the one holding it (a hidden 0x0 one can sit between). Layered children
  need the manifest's Windows 8+ `supportedOS` (without it CreateWindowEx
  fails, error 126). `FURY_ATTACH=classic|progman` forces one (`progman`
  on the classic layout hides the wallpaper `WorkerW` until exit, test
  only); `FURY_ATTACH_LAYERED=0` drops the style. `--attach-log`
  (`attach.log` beside the exe) or `FURY_ATTACH_LOG=<file>`: build,
  choice, the shell's window tree, ours, first present, pause changes,
  relaunches; lines stamped with seconds since start.
- **Explorer restart:** ours dies with the shell. The 250 ms check (or a
  failed acquire / present) finds it gone and stops drawing. Vulkan is
  torn down, and the process waits, idle, for `TaskbarCreated` and
  Progman, plus 2 s. It then starts the exe again with the same command
  line (`FURY_RELAUNCHED=1`, attach log and present trace appended),
  having released the single-instance mutexes, and exits. `TaskbarCreated`
  with ours alive only re-adds the tray icon. The control window is a
  hidden top-level window for this (message-only windows miss the
  broadcast). With no Progman at start, the exe waits for one. Back
  ~23.5 s after Explorer starts here, almost all of it the new shell not
  answering. Unsaved edits in an open settings window are lost.
- **Data:** `data/` beside the exe or one up (`720.rec`, `1080.rec`,
  their `.spv`, `fury.env`, `fury_menu_eq.bin`), else the developer's
  `GAME_DERIVED_do_not_share`; models from `models/`.
- **Objects (11-28, live path only; replay unchanged):** an object no
  played draw binds or copies is not made (target 0x1, the menu's
  textures). A depth target drawn only antialiased at one grid, and never
  sampled or copied, is made as its twin alone and cleared there (no
  grid, no DUNRES); one no drawn draw tests stencil on is D32. Draw 1's
  depth is both: it tests LEQUAL against the clear and never writes (no
  attachment at all would save another 7.5 / 8.4 MB; not done). The
  swapchain asks for 2 images (MAILBOX; acquire never blocks, pacing by
  our timer). `FURY_MEM_LOG=<file>`, `FURY_PRESENT_TRACE=<file>`.
  Figures: STATUS "Next" 8.
- **Record played:** 720p `fx/modes_fx_start`, else `fx/modes_fx`, else
  `static_fx`, else `pin/static` (static paths only); 1080p
  `fx/modes_fx1080_start`, else `fx/modes_fx1080`, else
  `modes_1080` (no glitch), else `pin1080/static`. `FURY_FX=0` forces `pin/static`, `FURY_FX=<rec>`
  another spliced record (testing).
- **Tray** (`settings.ini` beside the exe): Resolution 720p /
  1080p (`[display] resolution`; a change re-prepares in process), Glitch
  effect (`[display] glitch`, default on since 11-28; draws the segments or not, the
  logic runs the scripts either way), Music menu theme / PC
  audio / none (`[music] source`), pause when an app is fullscreen, pause
  when the desktop is covered, Exit. 60 fps always (the 30 fps item was
  removed 11-26).
- **Animation:** `FuryScene` reads the layout from the record. Per-frame
  draws (particles, band, draw 22, resolve, the segments' draws) keep
  their constants and vertices in a host-visible buffer the CPU rewrites
  after the frame fence; draw 1 has its own command buffer. Draw 3 (the
  only one with constant blend factors) is recorded 39 times, one per
  blend constant 0..38, each its own command buffer: a frame picks one
  (`Player::select_blend`). Draw 4's 16 vertices are rewritten per frame.
  At frame end:
  the carries (image copies for the glow and bloom-history ping-pong pairs,
  found by shape) and the exposure read-back.
  `fury_frames <rec> <spv> <envsettings> 0 <dir>`: one live frame with the
  recorded values, bit-identical with `fury_replay --draws 25`.
- **Clock:** `FuryGameClock` (the game timer's rule: frame times summed,
  1/60 for a gap above 0.5 s) drives the band and the music normaliser;
  the widget's update still steps 1/60.
- **`FURY_TRACE=<file>`:** one line per drawn frame (t, dt, the theme's
  row, pulse, fc3, luma, m, glow, pivot, kind, path, clip frame, clouds,
  brightness, script, adapted).
- **Fullscreen check:** `SHQueryUserNotificationState`, or a foreground
  window that fills its monitor. **Covered check:** the visible, uncloaked
  windows' DWM bounds cover the monitor. Both every 250 ms; paused, it does
  no GPU work (and logs no trace).
- **Pacing:** a high-resolution waitable timer; live 59.97 fps, dt p1/p99
  15.8/17.6 ms. **Present mode:** FIFO when the refresh rate is at least
  twice the fps, otherwise MAILBOX, then IMMEDIATE (`FURY_PRESENT`
  overrides). FIFO at 60 fps on 60 Hz cost 11.5% of a core: the driver
  spins on the vblank.
- **Cost** (GTX 1660 Ti): frame 1.0–1.5 ms submit to fence by mode and
  resolution; `scene.frame` 3–18 µs; private bytes ~390 MB (device-local
  allocations count in it on this driver), GPU dedicated ~225 MB. CPU % of
  the running wallpaper: last measured on the unanimated path (3.0% of a
  core at 60 fps, 0% paused); one noisy run since, 1–2.6%.
