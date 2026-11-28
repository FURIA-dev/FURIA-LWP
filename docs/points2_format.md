# `.points2` and the ship change

Big-endian. All 19 `data/FE/Fury/*.points2` pass `points2.py check`.

## Layout

The header is 0x80 bytes:

| Offset | Value |
|---|---|
| 0x04 | u32 count, 51336–55000 (55000 is the cap) |
| 0x08 | u32 stride, 16 |
| 0x10 / 0x1C | f32[3] bounds min / max, of the positions before half rounding |
| 0x28 | u32 data offset, 0x80 |
| 0x3C | f32[16] matrix, identity in every file |
| rest | 0 |

Each 16-byte record, as draw 1's vertex arrays read it (frequency 4 divide,
so one record per quad):

| Bytes | Attr | Content |
|---|---|---|
| 0–5 | 0, half3 | position, model space (~±2.5 × ±1.5 × ±7, length along z) |
| 6–9 | 2, UB4 | 4 random bytes; the VP reads only byte 6 |
| 10–12 | 1, UB4 | unit normal as `(n+1)/2·255`; a few (127,127,127) from zero-area triangles |
| 13–15 | | 0 |

Attribute 3 is the shared corner stream. Records are sorted by z, except
the last one.

## In the VP (EBOOT 0x749800, 50 instructions)

The decompiled VP is `GAME_DERIVED_do_not_share/vp_particles_749800.hlsl`.

This is the static-shot program; parameter names are in
`docs/background_logic.md`.

- `jitter = 2·b6/255 − 1` (input `rand`).
- `phase = z − c465.x + 0.5·jitter`; brightness `1 − frac(0.08·phase)` is a
  wave along the ship. c465 = colourRampFactors, whose x is 20 − 4·t.
- `pos += normal · c459.x` uses the biased normal, so it pushes towards +xyz
  as well. c459 = musicMultiplier, 0 in the capture and in the logged
  static frames.
- Then:
  - the view (c256–259)
  - depth-of-field size and alpha (c457/c458 literals, c460–466)
  - colour `c467 + exp2(..)·c463`, i.e. particleColour and colourRamp
  - projection (c260–263)

## Ships at run time

- **Upload:** records are uploaded verbatim (no header), several ships back
  to back, each aligned to 128 bytes. The two captures hold different sets.
- **Init pick** (`func_000A5238`, 0xA5FC8): 12 of the 19 ships with libc
  `rand()` (values < 2^30):
  - `k = int(rand()·19/2^30)`, clamped to 18, then linear probing past
    ships already used.
  - Each pick is loaded with `func_00078DA8(name, 1)`, with up to 200
    retries if the load fails.
  - The names come from the alphabetical table at 0x746310.
  - Then current and next are two different picks (`rand()·12/2^30`): obj
    +0x244 and +0x248.
- **Ship change** (`func_000A2F24`, from update `func_000A35B0`): next
  becomes current, and a new next is drawn by rand. Nothing is rebuilt; the
  draw switches to another resident buffer.

## WipEout HD's ships (11-28, `extract_game_models.py`)

The 19 point files are Fury's ships (`data06 /data/ships/<team>_c1`, `_n1`,
`data00 .../detonator`). HD's own 12 and its Zone ship are other models with
no point files: `data02 /data/ships/<team>/` (ag_systems, assegai, egx,
feisar, goteki, piranha, qirex, triakis, zone), `data03` (auricom, harimau,
icaras, mirage).

- The extractor takes any of data00 / data02 / data03 or the game folder
  (recognised by contents), checks each ship's `ship.rcsmodel` and
  `ship.vex` by MD5 (`--any` skips it) and writes
  `models/HD/<ship>.points2`: `convert_model.convert` (ship style, 54000,
  no orient, no fit: game space as is). Needs numpy and `convert_model.py`;
  `extract_game_models.exe` does the same without Python, byte-identical
  on this machine (own PCG64 / SeedSequence, numpy's summation orders,
  OpenBLAS's fused matrix products by an exact integer fma, built with
  `-ffp-contract=off`; 1.3 s against 8 s). Python's own output would
  likely differ on a CPU without FMA. Off by default (the default
  selection is `Fury`).
- **Mesh:** chunk i of the `.rcsmodel` is the i-th class 0x125 node of the
  `.vex` (tree order; counts equal on all 13). A chunk holds u16 +0x10
  **groups**, each with its own bias, scale, sub-meshes and declaration
  (the first at chunk +0x20, the next 0x20 past the previous +0x3C).
  `tools/rcsmesh.py` reads only the first group (Piranha's hull is in the
  second): not fixed there.
- **Placement:** 0x6E nodes are 4x4s. A 0x3C0 joint (root, airbrakes,
  flaps, fans) holds quantised tracks: bias[3] +0x10, step[3] +0x20, at
  +0x50 a u16 tag (0x8CA0 = one key) and 3 i16 translation keys (bias +
  step·key), at +0x58 the same for the rotation: a unit quaternion's x, y,
  z over 32768, w ≥ 0. Scored by the parts' mean distance to the hull
  surface: 0.02–0.06 on 11 ships (Qirex, Auricom, Mirage 0.13–0.14, no
  reading better by much). Assegai's airbrakes (0.57) and Triakis's flaps
  (0.23) need the mesh a half turn round first (about z and y: 0.05,
  0.03, left and right alike): `HD_HALF_TURN`, pinned per ship since the
  files are hash-checked; where the file says so is not found (not
  smallest-three, no flag seen in the joint). Animated joints (fans): rotation left
  identity.
- Checked by eye (top and side views of the 13); 53879–53998 points.

## Models in the wallpaper (11-28)

- **Root:** `models/` beside the exe or one up (the one holding `Fury/`),
  recursive, every `*.points2`, wide paths. Fallback: the 19 in
  `extracted/points2`.
- **Selection:** `settings.ini`
  ```
  [models]
  count=2
  model1=Fury
  model2=User/%E3%83%8F....points2
  ```
  relative to the root, `/` between parts, a folder = everything under it
  (a fully checked folder is stored as the folder), non-ASCII and `%` as
  `%XX` of UTF-8. No section, nothing resolved, or the window's Default:
  `Fury`.
- **Table:** the resolved files, any N ≥ 1, each equally likely
  (`set_models(n)`; `(r·n)>>30`); no 12-of-N pick, so the rand stream
  differs from the game's after init. N = 1: next = current, no draw. The
  tools keep the game's 12-of-19 unless `--models <files or folders>`
  (`fury_logic`, `fury_frames`; `fury_logic --picks N` prints the
  histogram).
- **Rejected with a log line** (`fury_read_cloud_header`): stride ≠ 16,
  count 0, records past the end, a box not finite, min > max, or zero z
  extent (modes 5 and 11 divide by it).
- **Different counts:** the draw takes `min(countA, countB)` instances
  (`renderer.md`), the larger cloud losing its high-z end. Over 55000
  points: drawn in full (the game's cap not applied).
- **Apply:** a changed set rebuilds the scene (243–364 ms measured);
  current and next are kept by name, redrawn at once if removed.
- **Cost** (720p): 19 ships 414 MB private / 255 MB VRAM; + 3 user models
  424 / 262; one model 375 / 210. All selected clouds are resident.
- **Hold** (`[models] hold_seconds`, the slider "Keep each model for at
  least", 0 = the game; `set_hold`, tools `--hold`, `--hold-stats`): the
  game keeps a model 21.5 s on average (median 18, 9–84; 10 h × 3 seeds).
  With T > 0, at a cloud change the new next is decided after the path is
  picked: the model itself (no draw; transitions play model to itself)
  while its time as current would still be under T at that path's end,
  else drawn as the game does. Own double-precision clock (the game's
  float clock runs ~5% fast over hours). Stays: min ≥ T, mean ≈ T + 22 s
  (30 → 54, 120 → 142, 600 → 621). T = 0 bit-identical; applied live in
  place; static-only paths never change the model, as in the game.
- **Morph wait** (11-28; `[models] morph_wait_seconds`, the slider "Wait
  between morphs at least", 0 = the game; `set_morph_wait`, tools
  `--morph-wait`, `--kinds`, `--hold-stats`; `$FURIA_WORK\furia_wait_1128\`).
  A morph shot = a path whose mode needs a new cloud (5, 9, 10, 11): all
  8 morph and 4 dynamic paths; only the 8 static paths (6–10 s, mode 2)
  are not. The game: 77% of the time in morph shots, 5 s between them on
  average (0–40). While under W since the last morph shot ended (at
  start: since frame 0), `pick_path` rejects morph shots: the game's loop
  plus that rejection; if 64 tries fail, again without the recent-history
  rule but never the path just shown; if no calm path is allowed (kinds
  toggles), the game's pick. Gap min ≥ W on every step and seed (2 h × 2):
  W 30 → 33% of the time in morph shots, 60 → 21%, 120 → 11%, 600 → 3%;
  runs of statics up to 9 at 60 s, 74 at 600 s, no back-to-back repeat.
  W = 0: the old loop's code path, output identical to the pre-change
  exe (11 runs) and to the frame hashes. With the hold: its estimate of
  the next cloud change is the later of the path's end and the wait's end
  (stays: hold 120 + wait 60 → min 148, mean 168 s). The preview honours
  the wait (not the hold). Static-only kinds: the wait expires once and
  the game's own repeats return. Window +51 px at 96 DPI.
- **Preview:** the tree's Preview button (enabled while a model's name
  is selected; double-click too) starts `furia-lwp.exe --preview
  <file>`: a second process, a resizable 16:9 letterboxed window, that one
  model, the ini read-only, no tray, one preview at a time (the new one
  closes the old), paused while minimised. 352–381 MB private, 127–158 MB
  VRAM. Not built: forcing static → morph → dynamic in turn
  (`force_kind` at each path change).
- **Known:** a model far from the ships' box can be off-shot on static
  paths (the humanoid on static 1 is black): the camera adjustment
  (STATUS Next 3).

Timing and the two ships' roles in the draw: `background_logic.md` "Morph
and dynamic paths", `renderer.md` "The particle draw".

## How the ship files were made (measured 11-27)

Not random area samples. On all 19 files:

- **A top-down grid.** The ship is projected along y onto a square,
  world-aligned lattice in x and z through the origin; a triangle gets a
  point at each lattice node inside its projection, y from its plane, the
  face normal as the normal. Feisar: x and z on a 0.053 lattice on 69% of
  the points, y on none; points per area by |ny| decile follow |ny|/s².
  Flat faces are dense, vertical ones nearly empty; every layer is hit
  (no occlusion).
- **Step per ship**, 0.035 (detonator) to 0.070 (harimau_n1): chosen so
  the count lands at the cap. Eight files are exactly 55000 with holes in
  the lattice (dropped to the cap), the rest 51336–54790.
- **The rest (~30%)** is off the lattice in x, z or both, part of it on a
  half-step lattice: edges and small or steep parts. Rule not recovered.
- Exact x-mirror partners for 39–74% of the points; 664–2665 repeated
  positions per file with different normals (shared edges, inclusive);
  2225–3806 distinct normals per file: a low-poly source.
- **The source mesh is none of the game's.** Against `ship`, `ship_lod`,
  `ship_lod1`, `ship_ghost`, `shipwreck` (`.rcsmodel`, data06.psarc
  `/data/ships/<ship>/`; Feisar) about half the points lie within half
  precision of a triangle, the rest up to 0.44 off, and not on a
  triangle's plane either. Airbrakes are separate animated nodes (0x3C0),
  not placed by our reader; too small to matter.
- Tools: `tools/rcsmesh.py` (`.rcsmodel` triangles; the declared vertex
  count can overrun, use indexed vertices), `tools/vexnodes.py` (node
  tree), `tools/points2_vs_mesh.py`, `tools/convert_check.py`.

## Converter (`convert_model.py`, root; `convert_model.bat` for a drop)

Python + numpy, no game data. Binary FBX (own reader: meshes, node
transforms, up axis) and OBJ → `models/User/<name>.points2`.

- Orient (up → +y, longest horizontal axis → z; `--up`, `--front`,
  `--flip`), fit centred into 13.3 × 5.0 × 2.9 (length, width, height; the
  ships' mean box), `--size`.
- `--style ship` (default): the lattice above, plus random area samples
  at `--extra` (0.2) of the lattice density for the off-lattice share;
  the step bisected to `--count` (54000, ≤ 55000). `--style even`: each
  triangle on the lattice along its own dominant axis (no sparse sides).
- Header as above, records sorted by z, 4 random bytes, normal
  `(n+1)·127.5`. `--preview` writes a PNG.
- Check (`convert_check.py`, the converter on Feisar's `ship_ghost` mesh
  against the real file): step 0.056 against 0.053, on the lattice 0.75
  against 0.69, the |ny| deciles within 0.03 each. Statistical only (the
  source mesh differs); Qirex's and Harimau's steps differ more (0.066 /
  0.047, 0.074 / 0.065).
- The test model (683k triangles) converts in 5 s. Which z is the nose
  (assumed +z, from Feisar's fin at −z) is unverified.
- A humanoid (16k triangles, taller than long) converts too. Upright it
  is 2.9 tall in the ship box (small for cameras framing 13 long); lying
  along z it is 8.2 long. `even` suits it (a standing body is nearly all
  vertical surface); the front guess takes the arm span. To settle live,
  with the camera adjustment (STATUS "Next" 3).
- **MMD (11-28, `convert_mmd.py`):** `.pmx` (2.0/2.1), `--pose x.vpd`
  applied in memory: bone order (after-physics flag, layer, index),
  append rotation / translation, CCD IK with the one-axis solve for knees,
  linear skinning (SDEF, QDEF as linear); no physics, no morphs. z negated
  (right-handed, front +z, so no front guess). A `.vpd` does not record
  IK on/off: `--ik auto` switches a chain off when its IK bone is untouched
  and a link is rotated (a kick posed on the leg bones); `on`, `off`
  override. Checked by eye: the user's model in six poses against the
  pack's picture (another character), `models/User/mmd_pose_check.png`;
  leg IK reaches its targets (≤ 0.03) where on. A pose made for another
  model keeps that model's proportions (IK targets are absolute); bones
  the model lacks are skipped (67 of 127 used).
- Open (STATUS "Next" 4): `.pmd`, VMD at a frame, morphs; glTF, STL, ASCII
  FBX; a header tag for non-game models; the off-lattice rule; the exe.
