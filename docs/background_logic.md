# Background logic (CPU side)

What the game computes per frame for `BackgroundAnimFury`, for the native
reimplementation. Disassembly: `python tools/ppcdis.py <EBOOT.elf> <addr>
[end]` (capstone; annotates TOC loads and import thunks). Our listings are in
`GAME_DERIVED_do_not_share/disasm/`.

**Derived settings (11-28):** `fury_logic --write-env <envsettings> <out>`
writes `FuryEnv` (colours, the static / morph / dynamic paths; 2856 bytes
after `"FURYENV\0"`, version, size) and checks it against the parse;
`FuryEnv::load` takes either. `data/fury.env` gives the same logic output.

## From the port (read first)

The port is the reference. Other published notes on the backdrop are ~95%
the port project's own: not a second source (the user, 11-26).

The port closed the backdrop on 2026-11-01, 1:1 on every mode
(`port/docs/BACKGROUNDANIMFURY.md`; names
via `work/names/`: `_Load` 0xA5238, `PointCloud_Submit` 0x139E64,
`PointCloud_Prepare` 0x135004, `_PickPath` 0xA2F24, `_OnEnable` 0xA1C04,
`RadioHead2_Update` 0x144450). What we did not have:

- `particleColour = Particle Colour · brightness · musicPulse · resScale`,
  multiplied in that order (brightness 0.7 at rest).
- `musicPulse = 1 + (mean(3 bands) − base) · factor`, but the render
  stores base 0.6 and factor 1.2 over the envsettings' 0.7/1.1 each frame
  (0xA65FC, when the byte at 0x7A7C24, also the 30 fps switch, is 0). The
  port's summary figures for it are another quantity ("Music").
- `resScale = clamp(0.0015·h − 0.62, 0, 4)` (0.46 at 720p); sprite size
  `× clamp(2.26 − 0.0011667·h, 0.5, 2.5)`.
- `PickPath`: kind `rand() % 3`, not one of the last 8 paths. Modes: static
  2; morph 9 9 9 9 10 10 11 11; dynamic 5 5 5 9. All draw QUADS.
- Post: trail feedback 0.647; wave `×0.94/0.955 − 0.0003`; glow
  CONSTANT_COLOR 5/255, music-driven up to 38 ("The post chain's per-frame
  values"). The screen tint is fc0 of the trail-blend program (1 on Main
  Menu, 0x20/255 elsewhere).
- Pass order (51 draws): particles (one QUADS draw into a 2x1 AA target) →
  trail → wave → blur → composite → 40% fade (`c[467]` = 0,0,0,0.4) →
  smear band (immediate quads reading their own target, offset
  `(1−w)^10 · −0.01`) → scanlines (every 4th row, ×0.05/0.1/0.25) →
  luminance ladder (draws 13–21) → bloom gate (22) → final composite
  `sat(dec(t0)·scale + dec(t1))` (25).
- Exposure: the CPU reads the ladder's last pixels back ("Exposure").
- Band clock: 0.01 clip per frame on the vblank clock, period 200 frames,
  independent of the section clocks.
- The 557-draw frames: not mode 11 ("Sub-effect scripts" below).
- `rand()` is libc's (0x3FD6B0), state in TLS. Consumers, in order: slot 21
  `_OnEnable` (6 values), init (12 of 19 ships, then 2 picks), the update
  (sub-effect out of 7, time to the next, ship changes), and the render
  (one per script step, `func_00046000`). The render's draws make the stream
  depend on frame timing, so ship order matches RPCS3 only frame-locked.
  With the seed fixed: ships 2,4,5,6,3,13,15,18,7,8,14,16, first `rand`
  0x0749645F.
- Timing: the update's wall-clock dt sums into the sub-effect clock
  (`+0xAC`), sections count frames (`+0x1660`+8, end at duration·60). With
  dt = 1/60 the backdrop is a function of the frame number.
- `_OnEnable` fires a brightness pulse (0.2–1.6 s) only when the widget is
  enabled; a wallpaper start is such an enable.
- 1080p (the port, 11-24): resScale 1.0, a plain 1920x1080 particle target,
  no MSAA, exposure 3.455-3.460; matches RPCS3 apart from the band.

Since 11-02 (`BACKGROUNDANIMFURY.md` "Re-check", BOOT.md "Menu long frame"):

- Cloud changes: with `--fury-bg-path=morph` every 599 frames; `c[461].x` is
  19.9333 on a section's first frame. Unpinned they follow the wall clock
  (~10 s); the pinned static menu refills once in 3000 frames. Vertices:
  211,476 at the pinned frame, 219,160 on the fifth morph cloud.
- Exposure: the plain port 3.5883 (3.5995 with the logo's VRAM layout),
  3.608-3.609 with RPCS3's AA sampling emulated.
- The band: height 0.4, wraps every 200 frames.
- Seeded load order: assegai_c1 auricom_c1 detonator egx_c1 assegai_n1
  mirage_n1 qirex_c1 triakis_n1 feisar_c1 goteki_c1 piranha_c1 qirex_n1.
- Names: widget vtable slot 12 is `0x000A4E1C` (the map's `0x00182358` is
  wrong); `_Render` is `0x000A64BC`.
- Since 11-26 the port's HLE callbacks run with the caller's thread pointer:
  `rand()` state is per thread, so unseeded port logs from before and after
  are not comparable. Seeded runs: no change expected.

## Sub-effect scripts (the glitch; the 57/306/557-draw frames)

Read from the code 11-26 and proven on captures. The port's closing summary
ties the 557-draw frames to mode 11; the code, the port's
own pinned static run and the captures say a timed script on every path
(told to the user 11-26; written up for the port in its
`port/docs/BackgroundAnimFury findings from live background project.md`).

- **Start** (update `0xA3884`; a second copy at `0xA36FC`): when the script
  at `g+0x16E0` has ended (its current word is 0) and clock ≥ next,
  `rand() % 7` picks one from 0x7014E8, `g+0x16E4` (the step timer) = 0,
  next = clock + 1 + `(rand() % 8096)·6.17589e-4`. No path-type test.
- **Run** (render `0xA8F84`): while the current word ≠ 0 and the global byte
  `0x772190` is set (`func_000444F0`), `func_00046000(ctx, g+0x16E0, …)`,
  which returns early when `func_00064F64()` ≠ 0. Both gates are assumed
  open. The "mode 11" call of earlier notes, `FUN_00678298` gated on `*(g+0x16b0)`, is this
  one (+0x30 in 02.51). The 30 fps mode calls `0x47448` instead (not read;
  the logic uses the 60 fps runner there too).
- **Scripts** (0-terminated opcode words):
  ```
  0: 3 4 7 25 2 24 23 25 26 26 27 28 28 2F 27 28 27 30 2F 27 28 26
  1: 4 6 8 6 26 24 23 24 27 28 1F 23 23 27 26
  2: 3 6 26 26 27 23 27 30 23 30 27 12 23 2F 28 27 26 26
  3: 3 6 7 8 23 26 26 2F 30 27 26 23
  4: 4 6 8 23 27 23 A 30 1D 30 27 26
  5: 4 6 8 23 22 23 23 26 26 A 27 1E 27 30 30 28 27 12 2E 2F 28 29 28 26
  6: 3 4 4 5 9 9 8 7 6 26 27 28 2F 30 27 23 22 23 23 24 28 25 28 31 30 28
     27 27 12 2F 30 28 29 28 27 2F 26 24
  ```
  Three more at 0x701504 for OnEnable: `r % 3` of them goes through
  `0x64EB4` into `0x7A2D80+0x348`, the frontend's slot, run by
  `func_00046000` from `0x6B504` with seed slot 1, not `g+0x16E0`
  ("Built 11-27").
- **A frame with a live script:** after the composite (draw 5 of the 51),
  before the band: 5 chain draws (the composite copied to 640x360,
  `func_00056668`; then 320x180, 160x90, 80x45, 40x22, `func_00056480`: one
  5-level texture, NEAREST_MIPMAP_NEAREST), then the opcode. 51 + 5 + N
  draws: N = 1 (57), 250 (306), 501 (557); 56 on the closing frame.
- **Step** (`0x4659C`): `cellGcmSetViewport(0, 0, W, H)`; timer += 0.7; at
  ≥ 1 it drops 1, the pointer moves to the next word and one `rand()`
  (`0x473E8`) becomes the step's seed (`0x772190+0xA0`, and the slot
  `+0x300[i]` = `0x772490`); otherwise the same word runs again with the
  slot's seed. 7 steps per 10 frames, at most one `rand()` a frame.
  - First frame of a script: word 0 with the previous seed, no `rand()`.
  - Word 2 reuses the last opcode and seed, no `rand()`.
  - The closing 0: reached after the chain draws; one `rand()`, no opcode.
- **Opcodes** (jump table `0x46630`, op − 3; one quad into the composite,
  positions ±1, unless said):
  - 03–0B: no texture, colour c[467] = (0, 0, 0, a), a = 0.1 … 0.9; blend
    rgb SRC_ALPHA / ONE_MINUS_SRC_ALPHA, alpha ZERO / DST_ALPHA.
  - 0C: ClearColor 0 + ClearSurface 0xF0 when `0x7A7C24` is 0; no draw. No
    script uses it; not drawn.
  - 21–25: chain level 5, 4, 3, 2, 1 (1 = 320x180 … 4 = 40x22) as a plain
    view, NEAREST, texcoord = pos·(0.5, −0.5) + 0.5, full viewport. Level 5
    is past the chain; no script uses 21.
  - 0D–20: `func_000449BC(f1, f2)`: sizes 0D (0.9, 0.95), 0E–16 (0.9 … 0.1,
    square), 17–20 (1, 0.95 / 0.9 / 0.8 … 0.1). With H = its integer hash
    (31 bits), n(x) = (float)(1 − H(x)·2⁻³⁰), s the seed: level =
    int(n(s+83)·5), raised to 3 when ≤ 2 (level 5 for 15 seeds in 2³⁰:
    counted as missing); oy = (1 − f2)·clamp(2·n(s+249) − 0.5, 0, 1), ox
    likewise with f1 and s+166; then as 21–25 inside
    `cellGcmSetViewport(int(W·ox), int(H·oy), int(W·f1), int(H·f2))`.
    `0x772190+0xA0` is left at s + 0xF9.
  - 26–45, strips (`0x46B64`): h = 0.002 (26–2D), 0.004 (2E–35), 0.006
    (36–3D), 0.008 (3E–45); shift = (op − first + 1)·0.005;
    `for (y = 0; y < 1; y += h)` in float32 (501 passes at 0.002, 250 at
    0.004), sign + first, then alternating. Each pass:
    `cellGcmSetViewport(0, int(H·y), W, int(h·H))` and a quad with
    texcoords u = s … s + 1, v = y … y + h, no blend. At 720: 1-pixel rows
    0, 1, 2, 4, 5, 7, … (219 rows keep the composite); 2-pixel rows at
    0.004.
  - W, H are pixels (1280x720 on the 2560-sample AA target).
- **The band keeps the opcode's viewport** (the game does not reset it):
  the rectangle after 0D–20, the last strip after strips, full after the
  others; and its blend factors, unused.
- **A merged strip draw** (the port's idea): the strips differ in texcoords
  and viewport, not position; it must bake the viewport into the positions
  and needs its own proof.
- **The port's data:** `work/perf/baseline_20261102/menu_1.csv`
  (`--fury-bg-seed --fury-bg-pin`): 7623 frames; 6207 of 51 draws, 458 of
  57, 190 of 306, 475 of 557, bursts 20–30 frames long, 2–5 s apart.

## Implemented (`src/fury_logic.cpp`)

Checks: `fury_logic --at 1 369` is bit-identical with draw 1 of
`pin/static` (an RPCS3 capture); `tools/logic_compare.py` and
`logic_by_path.py` against a `--fury-bg-seed --fury-bg-pin` port run with
`RSX_ENGINE_VTXDUMP_MINREFS=100000` (60 s, 3610 frames, all 8 paths): equal
at print precision. `RSX_CONST_LOG` (exact words) only logs the first 400
uploads, mostly UI.

- **Rounding:** scalar `fadds`/`fmuls`/`fdivs` via double then single are
  exact; `fmadds`/`fmsubs`/`vmaddfp` round once (the capture says so; the
  port's lift does too now, `ppu_fmadd_core`). MinGW's `fmaf` is not correctly
  rounded: `fma1()` does it from a double product with a TwoSum fix.
  `vrsqrtefp` is `1/sqrtf` (as the port and, by the bits, RPCS3). A console
  uses 12-bit table estimates (`vrsqrtefp`, `vrefp`: 1 and 3 sites in the
  background and particle code); the port proposes them behind a switch
  (`HARDWARE_ACCURACY.md`). If it takes them, we choose: the console or the
  RPCS3 capture.
- **rand() 0x3FD6B0:** LCG `x·1664525 + 1013904223`, seed warmed 8 steps,
  32-entry shuffle table indexed by the last output's low 5 bits, returns
  30 bits. Scaled picks are `int((float)r · k)` in single precision.
- **Order of draws:** OnEnable (seeded): duration `r·6.519e-10 + 0.2`, four
  levels `r·2^-29 − 1`, a start-effect pick `r % 3`. Init (reseeded):
  12 clouds `int(r·19/2^30)` (≤18, linear probe past used), two distinct
  `int(r·12/2^30)` (≤11), then `PickPath` with an empty history.
- **PickPath 0xA2F24:** if the current type needs a new cloud
  ({5,9,10,11}) a new one first. Then ≤64 tries: kind `int(r·3/2^30)` (0
  static, 1 morph, ≥2 dynamic; forced kind skips this draw), index
  `int(r·2^-30·8)` (dynamic ·4), reject duration ≤1e-4 or in the last-8
  history. Clip: type (kept if in {0,2,5,9,10,11}, else 2), fps 60 (30 in
  30 fps mode), frames = fps·duration, frame 0.
- **Update 0xA35B0:** clock `+0xAC += dt`; 16 bands from `0x30FBBC(i)`
  into +0x194.., peaks +0x1D4.. (hold, minus damp `g+0x490` a frame);
  sub-effect start ("Sub-effect scripts"); path change
  when `frame + 1 ≥ frames`; frame rescaled to the current fps; frame++.
  After init the first update starts a sub-effect at once.
- **Render:** pulse (frame counter +0x1668 < frames): `s = 3·min(n/frames,
  1)`, segment k = 0/1/2 by s ≤1/≤2/>2, `e = (1 − cos(π(s−k)))/2`,
  `brightness = 0.65·lerp(level[k], level[k+1], e) + 0.7`. Sizes:
  `res = clamp(fmsubs(h, 0.0015, 0.62), 0, 4)`, sprite
  `clamp(fmadds(h, −0.0011667, 2.26), 0.5, 2.5)`. musicPulse reads current
  bands 10–12 (+0x1BC..); bands, peaks and what g+0x1770 holds: "Music".
  Pinned (bands = base): 0.9999928, not 1.
- **Camera/projection:** see "Camera"; fovy·0x3C8EFA34, aspect 0x3FE38E39
  (16:9; 4:3 path uses 0x3FAAAAAB), libm `tanf` at 0x43412C (`ppc_tanf`;
  "Morph and dynamic paths"). The vector library runs with TOC 0x73732C
  (`ppcdis.py --toc`).
- **RadioHead2_Update 0x144450** as the earlier notes' table; colourRampFactors.x =
  `fmadds(0.2, 100, ((0.2·−200)·sec)/10)`, sec = frame/fps.
- **Sub-effect scripts** (`run_fx`, `fury_fx_strips`, `fury_fx_draw`,
  `fury_fx_op_draws`; per frame `fx_op()`, `fx_seed()`, `fx_draws()`).
  Checks:
  - `fury_logic --strips <op> 1280 720` + `tools/fx_strips.py <rec> <out>
    11`: `pin/morph11` (0x27) 501 of 501, `fx/op2E` 250 of 250 (vertices,
    c[512], c[513]).
  - `fury_logic --fx <op> <seed> 1280 720` + `tools/fx_quads.py`: the
    opcode's draw of 13 captures (0D ×3, 1D ×3, 12, 22–25, 03, 0A; the seed
    pinned in 5 of them); a wrong seed fails.
  - `fury_logic <env> 7200 --skip-rands 113 --clip-frame 250 --clock-frames
    250` + `tools/fx_counts.py <port>/work/perf/baseline_20261102/menu_1.csv
    <out> 10 --offset 435`: 7188 of 7188 frames' extra draws equal to the
    port's pinned static run. The three start values are fitted to the
    port's boot (113 more `rand()` calls before the menu: the frontend's own
    scripts), not derived; without them 5542 of 7368.
  - The path order after the first path now follows the scripts' `rand()`
    calls, whether the effect is drawn or not.
- **Band** (draws 6/7 of `pin/static`): not in the widget's render. The
  port's `RSX_ENGINE_IMM_LOG` shows its lowest edge falling 0.01 clip per
  1/60 s of real time over (−1.4, 0.6], quads at +0, +0.2, +0.4, v =
  (1 − y)/2. `fury_scene.cpp` drives it by wall-clock time.
- **Exposure:** adapted per frame ("Exposure" below).
- **Ping-pong pairs** the recording holds in one frame's roles: glow
  0x05EF0000/0x05FE0000 (draw 3 adds onto last frame's wave output; the
  game clears them for the first 3 frames) and bloom history
  0x022C0000/0x02300000 (draw 12 blends last frame's, alpha 255). The
  player copies the written one over the other at the end of each frame.

## Morph and dynamic paths (11-26; played by the wallpaper)

`fury_logic <env> --at morph|dynamic <path> <frame> <cloud> --clouds
<points2 dir>`; `--kind static|morph|dynamic|any` (default static, as the
pin); `tools/logic_bits.py <rec> <out> --vp <program>`: every register the
program reads, bit for bit. Results: morph9 (morph 3, frame 254, qirex_c1)
24 of 24; morph10 (morph 5, 367, assegai_c1) 24 of 24; morph11 (morph 6,
371, auricom_c1) 24 of 24; dyn5 (dynamic 1, 246, qirex_c1) 25 of 25; dyn9
(dynamic 3, 191, egx_c1) 24 of 24. One frame each: later dynamic sections,
the past-the-end rules and the unforced kind roll are unverified.

- **Programs:** mode 9 `vp_00745E00`, 10 `vp_0074AF80`, 11 `vp_0074A800`,
  5 `vp_00747A80` (the quad program: no lineOffset / trailLength; the earlier notes'
  "line mode" is not what the backdrop binds). The other four particle
  programs (effectParams, infinityScale, tLimits, userTime, parameters,
  rampColour) are bound by no backdrop path.
- **Shared with mode 2:** fog, dof, depthFade, colourRamp, the ramp factors,
  spriteSize, particleColour.
- **time** = fmodf(frame·K/frames, K); K (table 0x73E0E0) = 3 (mode 5), 2
  (9, 10), 2.5 (11). Computed for every mode, not mode 2 only (as earlier notes had it).
- **targetToSource** = clip+0xD0, the render's product of the cloud
  matrices: identity for every shipped cloud, so set to identity.
- **timeOffsetFactors** (mn = the box's min z, dz = its depth): 9/10
  (0, 0, −0.5/dz, mn·0.5/dz); 11 (0, 0, 0.5/dz, mn·0.5/dz − 0.5); 5
  (0, 0, −1.5/dz, mn·1.5/dz). **center** (9, 10, 11) = (min + max)·0.5.
  The box is the cloud at +0x244's.
- **animationFactors:** 9 (1, 20, 10, 0); 10 (1.5, 10, 10, 0); 11
  (2, 12, 2, 0); 5 (5, 10, 20, 0). Mode 5 also focusPoint (7, 0, 0, 0),
  fuziness (0.05, 0, 0, 0).
- **Cameras:** morph (0xAC3C8) = the static camera with the morph duration.
  Dynamic (0xABF94): 4 sections (not 5), the section from the running sum
  of durations (each ≥ 0.1), s = (t − start)/duration; past the end section
  0. Its fovy / pointSize / dof / fog getters pick by the raw durations.
- **PickPath's cloud change** tests the outgoing clip's mode (5, 9, 10, 11)
  first: +0x244 takes the old +0x248, a new +0x248 is drawn until it
  differs. (Earlier notes list it after the pick.) A static path never changes the
  cloud: changes show only once these modes are played.
- **The two clouds in the draw:** +0x244 feeds position, normal and random
  bytes; +0x248 a second position (attribute 5). Count 4 × min of the two
  (`renderer.md` "The particle draw").
- **`tanf`:** the game's (Dinkumware, 0x43412C; `ppc_tanf`) differs from the
  host's on about a third of inputs. Every mode uses it (dyn9, fovy 70, was
  1 ulp off without). Static paths since 11-26 (`--host-tanf` for the old
  behaviour): static path 4 (fovy 25) changed by 1 ulp in c[260].x and
  c[261].y on its 718 frames of 8000, nothing else. No capture shows fovy
  25.
- Camera guards (built 11-27, `cam_guard`; 0xABE40.., 0xAC1C8..): |eye −
  target| < 0.01 moves the target to eye + 0.01; then, on the old
  difference, |up × d| < 0.01 makes up (1, 0, 0). No shipped path reaches
  them (least distance 1.06). Not modelled: mode 0 (no path uses it).
- `tools/rrc_vp.py` now gives the EBOOT's program (it diverged after 40
  instructions: the captures' tail re-emits, `renderer.md` "Verification").

## The post chain's per-frame values and the 30 fps mode (read 11-26)

`tools/post_consts.py <first> <last> <rec>…`: the post-chain state of
records and what differs between them. g = 0xA80090. Read from code; no 30
fps capture exists.

- **Varying in draws 2–25, over the 11 records** (everything else equal):
  - draw 3 (glow) blend constant, the "glow attack" (built 11-27;
    `fury_glow_mean`, `fury_glow_color`). m = fmuls((p10 + p11) + p12,
    0x3EAAAA3B) of the peaks (+0x1FC..), 0xA6C1C–0xA6CB8, kept in g+0x1770
    (stored 0xA6CFC; a multiply, not a divide by 3: the earlier "not the
    mean"). x = 24·m (g+0x500) when m rose since last frame, else m; per
    lane c = max(min(K·x, hi), lo), byte = trunc(255·c), 0xA83B4–0xA84C0.
    K g+0x4F0 = (0.016 ×3, 0.2), hi g+0x4E0 = (0.15 ×3, 0), lo g+0x4D0 =
    (0.02, 0.02, 0.023, 0). R = G = B: 5 unless m rose, 38 at most (in run5
    38 on 667 of 5994 frames, between on 98).
  - draw 4 (wave) vertices (built 11-27; `fury_wave_pivot`,
    `fury_wave_vertices`), 0xA84E4–0xA8714, vertices 0xA8AA8–0xA8DB4. The
    centre of the +0x244 cloud's box (+0x10..+0x24), projected with P·V
    (1/w by estimate + one Newton step; w < 0 negates x, y; w = 0 takes clip.xy
    undivided, 0xA926C); pivot = clamp(ndc + (2p − 1)·0.05, −1, 1), p
    = peaks 13, 14. Four quads around it, inset 0.003 u / 0.005 v.
  - Check: `tools/post_record.py` (RPCS3's command buffer: the blend colour
    and draw 4's 16 vertices, with the state), `eq_capture.ps1 -Post`,
    `tools/post_check_rpcs3.py <run>`. `capture/eq/run5`, 6001 frames: glow
    5994 of 5994 judged; wave 5983, the other 18 equal with a neighbouring
    snapshot (the recorder's reads straddle an update; it polls 5.7 MB).
    `tools/post_check.sh`: the glow on the capture records (pinned ones 5;
    `morph0_1080` has 38, its m is not in the capture). The captures'
    pivots are not at peaks 0.6: printed, not judged.
  - Pinned (music none): first frame 38 (m rises from 0), then 5; `jump()`
    settles it.
  - draw 22 PS c[2..5].y and draw 25 fc3: the exposure ("Exposure").
- **Constant:** trail (draw 2) fc0 = fc1 = 1, fc2 = Feedback g+0x480
  (0.647); wave fc0 g+0x4A0 (0.94, 0.94, 0.955), fc1 8, fc2 −0.0003. The
  0.02..0.15 is the glow constant's clamp, not a trail srcScale/srcMax.
- **Decay** (tau): glow R/G 16.2 frames (269 ms at 60), B 21.7 (362 ms);
  trail 2.3 (38 ms).
- **30 fps mode** (byte 0x7A7C24, read at 0xA6598; values from the static
  constructor 0xAA8B4): Feedback 0.5 (g+0x1740), glow floor and ceiling 0
  (g+0x1750/60: no halo glow at all), pulse base 0.9, factor 0.65 (0xA9DF0),
  a buffer selector `func_00064D7C()` (= *(0x73BB20)+0x14; what it selects
  not read), scripts through `0x47448` only while that is ≠ 0. Wave
  unchanged. The wallpaper's 30 fps item played the 60 fps chain at half
  rate (the user's "glow decays slower"): removed 11-26.

## Music (recorded and played, 11-26)

The user: the Fury menu only ever plays its theme, so its bands can be
recorded instead of analysed live.

- **Track:** `data00.psarc:/data/music/femusic/frontend1_stereo_fury.mp3`
  (48 kHz, 44.000 s gapless; copies in `audio/`). The game loops the whole
  file, Info frame and padding included: period 44.10 s by correlation
  (seam to seam 44.06 s), one all-zero analyser block per seam, no silent
  stretch.
- **Store:** `0x30FBBC(i)` = f32 at s+0x24+4i, s = *(0x730C70) = 0x00D08E60
  (RPCS3 and the port). Raw magnitudes per band from the SPU through the
  records at s+0x614/+0x618; floors s+0xE2C, peaks s+0xE6C.
- **Analyser blocks:** 93.65 a second (512-sample hop); 99.5% bit-identical
  loop to loop (a burst at loop time 3.69–3.82 s and a few others differ).
- **Normaliser** (0x3131B0, called from 0x307AD8 with a dt), per band:
  peak += (peak − floor)·dt·(−0.2), ≥ 0; ceiling = 0.9·peak; floor +=
  (peak − floor)·dt·0.2, ≤ ceiling; peak = max(peak, raw), floor =
  min(floor, raw); band = clamp((raw − floor)/(peak − floor), 0, 1), 0 when
  the span ≤ 1e-8. Bit-exact in single steps. Its dt is the main
  loop's (0x11C30: frsp(T − T_prev), ≥ 0, ≤ 1/30), the widget update's too,
  through the task tree's slot 3; the recorded steps solve to a dt inside
  the clock's increment on 1120 of 1123 frames (`norm_dt.py`, the first
  1200 frames of run2/run3). The wallpaper feeds it `FuryGameClock`'s; the
  widget's update still gets 1/60 (open).
- **So the 16 bands do not repeat:** each frame takes whichever block is
  current, with its own dt. The game against itself, loop 2 vs loop 1:
  mean |diff| 0.075 per band, max 1.
- **Widget:** its bands (+0x194) are s+0x24 of the previous frame; peak
  update 0xA36A8–0xA38A4 (hold, else minus damp g+0x490 = 0.02): the
  recorded peaks in 8754 of 8757 frames (the 3: long frames, a double
  update).
- **Pulse** (0xA6D38–0xA6E18): `fmadds(fmsubs((b10 + b11) + b12,
  0x3EAAAA3B, base), factor, 1)` on the current bands (+0x1BC..), base 0.6
  and factor 1.2 as the render stores them (0xA65FC); no clamp, no
  smoothing. The colour at clip+0x110 (clip = *(widget+0x1660)) equals it
  bit for bit in 5749 of 5750 recorded frames. p5/p50/p95/max
  0.280/0.448/1.282/1.480.
  - The reference's summary figures (0.856/1.285/1.330) are the peaks at
    +0x1FC.. with the envsettings' 0.7 / 1.1: another quantity (told to the
    user 11-26; findings document 2d).
  - Without music every band is 0 (pulse 0.28). The port's pin feeds Music
    Pulse Base instead (pulse 0.9999928): a test state, not the game's
    silence.
- **The port** (`port1` audio device on, as `LAUNCH.bat`; `port2_nodevice`):
  as RPCS3 in everything measured. Same blocks to ~1e-5 (the lifted SPU
  code rounds differently; deterministic within the port), same rate, the
  one-frame-late read, our peak and pulse models bit-exact on its frames.
  The device changes when blocks arrive, not what they hold. Its frame
  pacing is steadier (dt sd 0.17–0.47 ms; RPCS3 0.68–1.10).
- No sample-exact playback position in memory (a decoded-frame counter
  0x30058000 and a read-ahead file offset only).

**In the wallpaper** (`FuryMenuTheme`, `FuryBandNormaliser`,
`fury_peak_update`, `fury_music_pulse`):

- Table B, `eq/fury_menu_eq.bin`: 4132 rows (f64 t, 16 f32 magnitudes), one
  loop of RPCS3's blocks. Per frame the last row with t ≤ T mod 44.10 s
  goes through the normaliser with the frame's wall-clock dt; the widget
  reads the bands one frame late (any source), then peaks and pulse. (Table
  A, normalised bands per frame, is kept but unused: replay 0.078 against
  B's 0.052.)
- Tray: menu theme (recorded; the default when the table is there) / PC
  audio / none (pinned: bands 0.6 at once, every earlier check
  bit-identical). `[music] source=menu|pc|none`.
- Approximate by nature: the normaliser's dt and which block a frame takes.
  Table replay against a recording, all-band mean |diff|: 0.052 (run2),
  0.133 (run3, 30 ms phase); the recorded block of each update + the
  normaliser: 0.009–0.013.
- A cold start gives every band 1 on the first update, as the game's.

**Checks:** `tools/eq_native.py <run> <table> <env>` (native normaliser =
the model on every recorded update, run2 8757 and run3 5749; peak update;
pulse against the recorded colour), `eq_pulse.py [--native]`,
`eq_port_compare.py` (`capture/eq/port_vs_rpcs3.txt`); `fury_logic
--bands`, `--eq-units`; `fury_frames --bands`, `--music-trace`.
`eq/run_menu2700/`: a loop headless; pulse p50 0.458, exposure p50 3.47
(pinned 3.34), mean output 9.0 of 255 (pinned 14.3).

**Open: the user finds it "too fast/frequent"** (11-26). No defect found:

| | port | RPCS3 | wallpaper, live |
|---|---|---|---|
| pulse p50 | 0.454 | 0.446–0.449 | 0.447 |
| mean \|Δ\| per frame | 0.100–0.102 | 0.096–0.097 | 0.097 |
| rises above 0.9 per s | 2.36–2.44 | 2.21–2.33 | 2.10 |

- The live trace (`FURY_TRACE`, `eq/live_trace.txt`, 104 s): 59.97 fps, dt
  p1/p99 15.8/17.6 ms, 1.563 rows a frame (expected 1.561).
- Picture brightness, mean |Δ| per frame / mean: the wallpaper 0.042;
  RPCS3's unpinned video 0.042 (`$FURIA_WORK\_obsolete\2026-11-18_cleanup\work\
  fury_seed\video_rpcs3`); pinned video, and the wallpaper before, 0.019.
- Not covered: the picture itself side by side; the port at the user's
  1080p / MSAA 8. The glow attack and wave pivot are built since
  (11-27): the user still sees it.

**Over time, the port against the logic** (11-27; `tools/port_inplace.sh`,
`port_timeline.py`, `timeline_compare.py`; `compare/port_run1`, 300 s at
the user's 1080p / MSAA 8, unpinned; the logic: `fury_frames --timeline`,
18000 frames, two seeds). No rate differs beyond what one run can show:

| | port | logic |
|---|---|---|
| path changes per min | 3.80 | 4.80 / 4.00 |
| segment frames, static / morph / dynamic (ranges equal) | 488 / 587 / 1638 | 479–549 / 593 / 1367–1559 |
| clip frames per wall second | 59.996 | 60 |
| cloud changes per min | 2.40 | 3.00 / 2.80 |
| script starts per min; frames with a script | 17.4; 0.132 | 16.8–17.0; 0.135–0.140 |
| glow at 38; rises from 5 per s | 0.103; 4.24 | 0.111; 4.42 |
| fc3 p50; mean \|d\| per s | 3.677; 0.131 | 3.63–3.64; 0.130–0.133 |

- Brightness leaves 0.7 only in OnEnable's pulse, in both (the recorder
  pairs a colour with the next frame's bands on 9% of frames: the tool
  takes the nearer pairing).
- The update skips the clip-frame increment when byte g+0x44C or 0x75EC70
  is set (0xA37E0–0xA3844); both 0 all run; not modelled.
- Exposure's adapted value: 0x771EC0+0x19C (lane 0); +0x1B0.. hold the
  pixel read.
- Picture (`win_capture.py` ddagrab of the port window, 1747x983 client,
  three chunks; `frames_video.py`; `video_stats.py`): flashes per s
  1.43–1.64 port, 1.33 wallpaper; mean |frame d| / mean 0.146–0.178
  against 0.149. Unproven: median per-pixel difference 0.142 against
  0.118–0.134 (no MSAA at 1080p here, the port's window downscale, other
  paths), mean Y 14.7 against 10.4–12.9 (other paths).
  `compare/side_by_side.mp4`.
- Left as candidates: the glitch effect (off for the user; none at 1080p),
  MSAA, the picture unscaled full screen.

**Recording** (`eq_capture.ps1`: one RPCS3 boot with `eq_record.py`,
`eq_scan.py`, `attract_hold.py`; the port: `eq_record.py --port-log
<port.log>`, the guest base from its `[vm] guest memory at` line, and
`--no-attract`). `attract_hold.py` holds the menu idle time, the f32 at
0x73E118 (60 → 86400), the one data word the reference's no-attract patch
changes; run1 ran into the attract demo and is not used. `capture/eq/run2`
(3.4 loops, 8758 frames), `run3` (5750, with the render's outputs).

### The analyser (audio → 16 bands; 11-28, `FuryAnalyser`, `tools/eq_audio.py`)

The PC audio source now runs it, then the normaliser (before 11-28 it fed
dB-mapped levels straight to the widget, past the normaliser: glow pinned
high, pulse without movement).

- **Set-up** (SoundSystem init 0x3116A8..0x311AFC): two instances of
  `mstream_dsp_multi_compressor` on bus 0x80003 (0x442D60; handles
  s+0xF2C/+0xF30), 8 band records of 48 B each (s+0x614, s+0x618;
  0x44B5C4): +0 level, +4/+8 first/last bin, ratio 1, threshold 0,
  attack/release 0.005/0.075, gains 1. Bins: 0, 1, 2, 3–5, 6–11, 12–20,
  21–32, 33–49, 50–70, 71–96, 97–128, 129–167, 168–213, 214–266, 267–328,
  329–511.
- **The DSP as a meter** (SPU image `spu_0011_at_006ABB80.elf`, entry
  0xB18, handle +4 = 1: analysis branch only, no smoothing, no gain).
  Level routine 0x3B0: over the core's 1024-point spectrum (512 complex
  bins), `sqrt(3·Σ|X|²)/512` for bins labelled in [lo, hi].
- **Label quirk** (the game's): bin k counts as k if k < 16 or k % 16 < 8,
  else k + 8 (24–31 as 32–39; 504–511 in no band). From the index
  rotation at 0x4EC..0x564, closed form checked on all 512.
- **Front end, fitted not read** (core image `spu_0000`, FFT ~0x4D88):
  mid (L+R)/2, periodic Hann, hop 512 at 48 kHz, one gain 0.006595.
  Rejected by the data: L or R alone, other windows, attack/release.
- **Against RPCS3's blocks** (theme `frontend1_stereo_fury.mp3`, ffmpeg;
  `eq_audio.py check <raw> eq/fury_menu_eq.bin`): grid offset 299 samples;
  bands 8–14 median 0.3–0.5%, band 15 1.4%; normalised 10–12 (pulse, glow)
  0.0023, 13–14 (wave) 0.0018 (the game against itself, loop to loop:
  0.075). Native = Python to 7e-5 (`fury_logic --audio-blocks`,
  `--audio`).
- **Unexplained:** bands 0–7 (the other instance) carry constant gains ×1,
  1.6, 2.5, 5, 10, 20, 41, 41 and 2–3.5% error. No backdrop effect reads
  them and the normaliser is scale-free per band; left unmodelled.
- **PC path** (`FuryPcMusic`): front L/R, linear resample to 48 kHz
  (44.1: 0.011–0.015 on the normalised bands), loopback full scale taken
  as the mixer's, reset after 100 ms without data. Live capture not
  checked by tool; the reference has no notes on the analyser (it runs the
  SPU code lifted).
- **`[music] pc_response`** (not the game's; the user 11-28; PC source
  only; the settings window's slider, live): bands 10–12 raised to this power after the
  normaliser, default 2, 1 = the game's. Why: dense music holds those
  bands high (live pulse p50 0.63, glow at 38 on 15% against the theme's
  0.45 / 11%), and the glow pair (draws 3–4) copies the brighter image.
  Live traces (`FURY_TRACE`, 75 s each, different stretches of music):
  pulse p50 0.63 → 0.37, p95 1.23 → 1.03, glow at 38 15% → 10%.
  `fury_logic --audio` stays at 1 (byte-identical).
- Old against new on three other tracks (`$FURIA_WORK\fury_capture_1127\audio\
  stats.txt`): pulse p50 0.69–0.86 → 0.43–0.47, p95 0.85–0.98 → 1.07–1.31,
  frame-to-frame movement doubled; as the game's on the theme.

## Exposure (implemented 11-26; `FuryExposure`, `tools/exposure_check.py`)

Not in the widget: the frame's chain runner `func_00040280` (called from
0x68E48 / 0x68FD4; globals 0x771EC0).

- **Ladder** = draws 13–21 (before the gate, draw 22, and the resolve, 25;
  the "blur passes at 160x90 / 240x135" of older notes): from W×H, halved
  each pass (truncating, rounded up to even unless 1) down to width or
  height 1; the last pass lands at (trunc(W·((W−16)/W)),
  trunc(H·((H−16)/H))): 2x1 at (144, 74) at 720p, 1x1 at (224, 119) at
  1080p.
- **Read** (0x41720–0x4189C), straight after the ladder is queued, no wait:
  bytes × 0x3B808081, summed per channel, mean, luma = ((0.3R + 0.59G) +
  0.11B) + 0·A (weights 0x720420).
- **Adapt** (0x418C4): `adapted = fmadds(rate, luma − adapted, adapted)`;
  state in .bss (0 at boot).
- **Scale** (`func_000685A0`): fc3 = max − min(boost·adapted, clamp).
  **Gate** (0x4191C; draw 22 PS c[2..5].y): (1 − min(adapted·(bloomBoost·
  0.25), 1))·frame. The earlier fit 0.109375·fc3 + 0.5625 is this.
- **Settings** (keys at 0x5270C8): rate 0.025, boost 20, clamp 3, max 4,
  bloom boost 8.75, alpha 0.75, frame 1, exponent 2, from
  `data/fe/fe.fury.track.envsettings`. That the menu loads this file is not
  read (a live read in earlier notes only); the records confirm 20, 4, 8.75, not the
  rate.
- **Ours:** the previous frame's rectangle copied to host memory at frame
  end (with the carries), read after the fence; +0.01 ms a frame, +1 µs.
  Latency "previous frame" is a choice the matched frames support, not
  settled by the code. Starts at adapted 0 as the game: bright for 1–2 s
  at start and at a resolution change.
- **Checks:** luma, C++ against the independent tool, 11 of 11 records
  bit-equal; `exposure_check.py rule`: every record's fc3 and gate come
  from one adapted value, bit for bit. Pinned live runs at the captures'
  frames: fc3 within 0.02–0.07 of the records (720p static 3.370 / 3.337);
  at the port's matched frames 3.5985 against its 3.588–3.609 (720p),
  3.431–3.436 against 3.455–3.460 (1080p: ours slightly low, unexplained).
  Over a run fc3 spans 2.7–3.8. Against RPCS3's pinned video (mean R/G of
  the backdrop rows): +6% / +6%, was +10% / +12% with 3.61 held.
- Assumed open: the override at 0x73B120+0x7C (FLT_MAX), adaptation enabled
  (`func_00050a58()` = 0).
- A capture holds zeros for the luminance targets and no glow history: a
  single replayed frame is darker than the live game.

## Data: `data/fe/fury.envsettings`

Plain text, `"key"=values`. Unpacked copy:
`USRDIR/data00_Unpacked/DATA/FE/FURY.ENVSETTINGS`; also in `data00.psarc`.
It holds everything that shapes the animation:

- **Globals:** Particle Colour, Particle Ramp Colour, Feedback, Equaliser Damp
  Speed, Equaliser/Feedback multiplier, Feedback Zoom, Music Pulse Base and
  Music Pulse factor.
- **Shots:**
  - `staticPaths[8]`
  - `morphPaths[8]` (+ `effectMode` 9, 10 or 11)
  - `dynamicPaths[4]` (`effectMode` 5 or 9, then `sections[4]`)

  Each shot or section has: pointSize, fovy, duration (s), dofStart,
  dofStrength, dofFactor, fogStart, fogLength, fogExponent, start, end,
  focusStart, focusEnd.

The game reads it into a global struct (`toc[-0x51dc]` → 0xA80090; built in
`func_000A1F8C`; the debug variables are named there). Shots are objects
with vtables:

| Group | Vtable | Struct offset | Stride |
|---|---|---|---|
| static | 0x702F90 | +0x520 | 0xA0 |
| morph | 0x702F58 | +0xA20 | 0xA0 |
| dynamic | 0x702F20 | +0xF20 | 0x1F0 |

Methods:
- +0xC duration
- +0x10 dof
- +0x14 fog
- +0x18 (int, f, f); static defaults 10, 0.2, 0.5
- +0x1C fovy
- +0x20 pointSize
- +0x24 type: static 2, the others their effectMode
- +0x28 camera(t)

Static layout: +0x24 pointSize, +0x28 fovy, +0x2C duration, +0x30 dof×3,
+0x3C fog×3, +0x48 int, f, f, +0x60 start, +0x70 end, +0x80 focusStart,
+0x90 focusEnd. Morph inserts effectMode at +0x24, shifting the rest by 4.

## Camera (verified)

Static camera, `0xABD04`:
- `s = t / max(duration, 0.1)`, where t = seconds into the shot (frame / 60).
- `eye = lerp(start, end, s)`, `target = lerp(focusStart, focusEnd, s)`.
- `view = lookAt(eye, target, up (0,1,0))`, using vectormath `0x4504B4`. If
  |eye − target| < 0.01, the target is nudged by 0.01; if the up vector is
  degenerate, up becomes (1,0,0).
- Projection: `perspective(fovy°, 16/9, 0.005, 50)` (`0x4503A4`); fovy comes
  from vtable +0x1C.

Check: for every frame of a port run, the eye recovered from c[256..259]
lies on a path's start→end segment (distance 0.0000), with s linear in
time. That covers static, morph and dynamic shots (dynamic sections are
plain segments too).

## Sequencer (`func_000A35B0` update, `func_000A2F24` next shot)

- The section record at obj+0x1660:
  - [0] type
  - [8] frame counter
  - [0x10] duration
  - [0x14] fps (60, or 30 in a 30 fps mode)
  - [0x18] frames = fps × duration
- **Next shot:** a group is picked by `rand()`: `int(rand·2.79e-9)`, then
  ≤1 / 2 rules. Within the group, an index is picked by
  `int(rand·9.3e-10·8)` (static/morph) or ·4 (dynamic). Shots whose
  duration ≤ 1e-4 are skipped, and so are shots in the last-N history
  (obj+0xD0..0xEC). It gives up after 64 tries.
- Type codes kept as they are: 0, 2, 5, 9, 10, 11; anything else becomes 2.
- Over time (11-28, our logic, 2 h x 2 seeds): every morph and dynamic
  path needs a new cloud (modes 9 9 9 9 10 10 11 11; 5 5 5 9), only the 8
  static paths (6-10 s) do not; 77% of the time is spent in those shots,
  4.8-5.2 s between them on average (0-40). Static-only: once the
  8-entry history holds all 8 the 64 tries fail and a path can follow
  itself. The wallpaper's two sliders (hold, morph wait) hook in here:
  `points2_format.md`.
- obj+0x244 / +0x248 are the current and next ship (`rand·12/2^30`, never
  equal). The ship changes on a shot change (`func_000A2F24` start).
- **Independent effect timer** (obj+0x16E0/0x16E4/0x16E8, 0xA38C8): an entry
  from a 7-entry table (`toc[-0x513C]`) by `rand % 7`, and the next time is
  `t + (rand % 8096)·k`.
- **Music:** 16 bands from `0x30FBBC(i)`, each with peak hold and decay
  ("Music").

## Render (`func_000A64BC`)

It emits GCM directly. The library at 0x45xxxx–0x46xxxx is libgcm's command
layer:

| Address | Function |
|---|---|
| 0x461690 | SetVertexData2f (0x1880) |
| 0x45EBDC | SetVertexProgram + constants |
| 0x45F018 / 0x45F034 | SetFragmentProgram |
| 0x45FB5C | SetTexture |
| 0x4605A4 | ColorMask |
| 0x460778 / 0x4607F8 / 0x460880 | blend |
| 0x460C74 | inline transfer: the FP constant patches |
| 0x46119C / 0x461124 | Begin / End |
| 0x461AE4 | ClearSurface |
| 0x461BE4 | ClearColor |

1. Camera: shot vtable +0x28, then the projection.
2. The particle parameter block at obj+0x1660:
   - +0x24 pointSize × pulse
   - +0x28 = 1, +0x2C = 3
   - +0x30 dof, +0x3C fog
   - +0x50 / +0x90 / +0xD0 matrices
   - +0x130 the vtable+0x18 triple
3. `func_00139E64(ctx, params, ship 0x244, ship 0x248)` draws the
   particles and uploads their VP constants.
4. The post chain: per pass, FP patches, SetVertexProgram, then quads
   through SetVertexData2f.

## Shader parameters

SHO parameter tables are decoded in `sho.py` (`index.json`: `params`,
`inputs_by_name`, `samplers`). Names hash as `~crc32(name)`, and every one
the background uses is a string in the EBOOT. The game sets them by table
index:
- `0x451348`: VP, writes registers via `0x460F88`.
- `0x4514C8`: FP, patches through inline transfer via `0x460AF4`.

The 9 particle VPs (input `quadOffset`). Every one has worldView c256,
proj c260, spriteSizeMultiplier, particleColour, fogFactors and
depthFadeFactors. "bg" marks the ones seen in the capture or a port run.

| VP | Instrs | Distinctive parameters |
|---|---|---|
| 00749700 (bg) | 50 | colourRamp(Factors/2), dofFactors, musicMultiplier: static |
| 0074A080 | 94 | rampColour, musicMultiplier, userTime, animationFactors, parameters |
| 00745E00 (bg), 0074A800, 0074AF80 | 93/93/87 | targetToSource c264, center, animationFactors, timeOffsetFactors, colourRamp…, time |
| 00747A80 (bg) | 89 | as above + focusPoint, fuziness |
| 0074B680 | 73 | tLimits, center, animationFactors, timeOffsetFactors, time |
| 00746580, 00746D00 | 101/94 | effectParams, infinityScale, time |

Registers differ per VP (`index.json`). Draw 1 of the menu2 capture uses
`vp_00749700`:

| Parameter | Register |
|---|---|
| worldView | c256 |
| proj | c260 |
| musicMultiplier | c459 |
| fogFactors | c460 |
| dofFactors | c461 |
| depthFadeFactors | c462 |
| colourRamp | c463 |
| colourRampFactors2 | c464 |
| colourRampFactors | c465 |
| spriteSizeMultiplier | c466 |
| particleColour | c467 |

Inputs: position 0, normal 1, rand 2, quadOffset 3.

Values in static shots (port log, 2205 frames):

| Parameter | Value |
|---|---|
| fogFactors | (−fogStart, −1/fogLength, −(fogStart+fogLength), fogExponent) |
| dofFactors | (−dofStart, −1/dofStrength, 24, 1/dofFactor) |
| depthFadeFactors | (0.5, −0.5, 0, 0) |
| colourRamp | Particle Ramp Colour × 0.46 |
| colourRampFactors | (20 − 4·t, 0.08, 0.5, 0), t in seconds into the shot |
| colourRampFactors2 | (4, −3, 6, 0) |
| spriteSizeMultiplier | pointSize × 1.42 |
| particleColour | Particle Colour × k, k 0.0902–0.47 following the music |
| musicMultiplier | 0 in these frames |

particleColour: see "Implemented". The other modes' programs and
parameters: "Morph and dynamic paths".

Source: `func_00139E64` → `func_00135004` / `func_00135B58` (the call sites
of `0x451348`).

## Built 11-27: the start effect, the band, the leftovers

- **OnEnable's start effect** (logic only, not drawn). After the pulse's 5
  rand() the 6th % 3 picks a script at 0x701504: `26 27 0D 2F 24 23 27 26`
  / `26 27 26 24 23 2F 22 2F 27 26` / `07 26 27 27 2E 24 23 22 2F 24 27 26
  07`, into the frontend's slot (0x7A2D80+0x348, `func_00064EB4`), run by
  the frontend's frame at 0x6B504 with `func_00046000`, seed slot 1
  (0x772494), on the display buffer at full size. Rand order per frame:
  widget update, render step, frontend step. `FxSlot` ×2;
  `--no-start-fx`. The port's seeded boot (`menu_1.csv` rows 185–199)
  shows script 1's draw counts. It shifts the path order from frame 419
  (static) / 539 (any). `set_start_state` (the fitted port boot) empties
  the slot.
- **The start effect drawn** (11-27, evening; `renderer.md`). The frontend
  frame: resolve `0x685A0` at 0x6B03C, then calls 0x33D0C, 0x50A58,
  0x507C4, 0x696F4 (not read; the menu by the capture order), then
  `func_00046000` at 0x6B504 (ctx, slot, the display surface, x 0, y 0
  (0x2EE in the branch at 0x6B498, not read), W, H, seed slot 1). The
  backdrop's call (0xAA000) passes −1 for x/y/w/h and seed slot 0; same
  runner. Gate 0x444F0 at 0x6B0A8; 30 fps runner 0x47448 at 0x6B564.
  Captured order: draws 1–25, menu 26–51, chain 52–56 (from the display
  buffer, not AA, **menu included**; the backdrop's chain targets reused),
  opcode 57.., no band after, PRESENT. At a real boot it runs during
  loading (T ≈ 21–24 s): no menu, a 32×32 loading quad between resolve and
  chain. Captures: one natural (op 0D, seed 0x11450ED0, boot); 07, 27, 2F,
  2E, 0D, 24, 23, 22 at both sizes with the slot held from outside
  (`start_fx_hold.py`, one boot per opcode); 26 not captured.
- **The widget's dt** is the main loop's, untouched: 0x11C30 f1 = frsp(T −
  T_prev (0x75D690)), floored at 0 (fsel 0x11CA8), capped 1/30, → task
  tree `0x2B2898` (f31, slot 3 of every node, no arithmetic; second caller
  0x1E4F84 not read) → vtable 0x702E78 slot 3 → `0xA39EC` → `0xA35B0`,
  where dt is used only at 0xA3600 (`+0xAC`, the sub-effect clock). The
  timer (0x45610C): +0 a fixed-dt byte (0 on 81802 reads; dt at +4), +0x10
  update counter, +0x18 T, +0x20 dt. `FuryBackdrop::step(dt)`; the
  wallpaper feeds `frame_dt()`, the tools stay 1/60. RPCS3: +0xAC(N) =
  fadds(+0xAC(N−1), dt(N)) on 688 of 688 settled pairs.
- **The band** (`func_00044BD0`, called by the render at 0xA9E24; draws 6
  and 7): top = 1 − fmod(0.6·T, 2), middle = top − 0.2, bottom = top −
  0.4, v = 0.5 − 0.5y. T: the game timer's double (object at *(0x13748A8),
  +0x18), += dt per frame at 0x45610C, dt = ticks/frequency, 1/60 when
  outside 0..0.5. `FuryGameClock`, `fury_band`; `FuryScene` finds the T0
  that gives the record's band. All 35 records' bands equal the formula
  bit for bit. Over time (`band_capture.ps1`, `band_check_rpcs3.py`,
  RPCS3 720p, 69.7 s): the 31 frames a poll keys strictly all equal
  `fury_band(T)`; of 4461 straddles 4457 fit exactly one candidate (4452
  the newest counter), 4 unjudged, 0 fit none. T(N), not a lagged T. Not
  run at 1080p.
- **Left, the user's ruling (11-27):** opcode 0C (and 21) is in none of
  the 10 scripts: noted, not necessary. Chain level 5 needs a hash of
  exactly 0 (1.4e-8 a step): the very last item for literal parity. The
  logic returns both; only the drawing (forced captures) is missing. The clip-frame
  freeze: g+0x44C has no writer (debug), 0x75EC70 is the race pause byte.
- **The 1080p one-off:** seven 3600-frame runs hashed every 10 frames
  (`fury_frames --hash`) are identical. The old dumps hold two separate
  one-offs (2 and 10 bytes, one level up, different runs), both from runs
  that overlapped another Vulkan process. Suspected GPU contention;
  unproven.
- `logic_compare.py` has no pinned log left to run against
  (`logic_by_path.py` on the reference's `recheck_1124/p1_720.log`: 1255
  of 1255).

## Next

STATUS "Next" has the order. For the logic:

1. The fog and DoF neutral values (STATUS "Next" 1): each particle VP's
   fog and DoF terms, per variant; not written down yet.
2. For the camera adjustment (STATUS "Next" 3): how DoF and point size
   depend on the camera distance.
3. Frame by frame against the port (STATUS "Next" 5).
