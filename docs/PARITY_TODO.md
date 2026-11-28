# Parity with FURIA (the reference recompilation)

Synced 2026-11-26 (before: 11-02). What the reference changed is in
STATUS.md, `renderer.md` and `background_logic.md`; this is what is left.

## Done (11-26)

- `tools/port_run.sh` redirects the port's new pipeline list.
- `engine/ps3recomp` refreshed: 52 files hash equal to the reference; one
  build change (`rsx_backend_queue.c` into `fury_ab`); `fury_ab` takes the
  port's engine defaults. New backend against the player: bit-exact on the six
  pins; `frame.spv` unchanged (`renderer.md` "Verification").
- CLAUDE.md; the engineer agent rewritten for this project.
- `fury_record` re-emits the last bound vertex constant file for a draw that
  got none: the six records came out byte-identical to 11-02's.
- Sampler LOD bias: `rec_unit.lod_bias`, `FREC_VERSION` 5 (the player reads
  only 5; `rec_dump.py` both), `mipLodBias` clamped as the port.
- The player's multisample state follows `rsx_vk_ms_key.h`; alphaToOne
  enabled where the device has it.
- Re-recorded and verified (`renderer.md` "Verification"); `pin/` holds the
  v5 records, `pin/v4_1102/` the old ones.

- Port run through `port_run.sh` (60 s at the menu, reached in ~5 s): no
  file in the reference newer than the start; pipeline list and caches landed
  in the run folder (`GAME_DERIVED_do_not_share/port_run_1126/`, gamedata
  copy deleted after: C: had 2.5 GB free with it).

- Removed: `pin_1126/`, `engine/ps3recomp.prev_1102/`, the old BOOT excerpt
  in `docs/`.

## Open

Nothing.

## Watch

- The console's `vrsqrtefp` / `vrefp` tables, if the port takes them
  (`background_logic.md` "Rounding").
- Open hardware questions the backdrop inherits (`HARDWARE_ACCURACY.md`):
  sRGB decode before or after filtering (1-3% here), the ROP 8-bit rounding,
  fp16 fragment registers at full float. Follow the port.
- GCC ignores `__declspec(thread)` on `s_run_held` (`rsx_draw_engine.c`):
  moot while our tools are single-threaded.
- The port's own open items we will do natively anyway: the particle decode
  on the GPU, the merged mosaic draw.
- Alpha to one is built but exercised by no draw of the six captures.
- A ship change costs the port one 15-37 ms CPU particle expansion (was ~100
  ms over 3 frames; `BOOT.md` "Refills"); its next step is GPU expansion.
  Ours does not (instanced from resident clouds, 11-26).
