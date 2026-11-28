# Shaders and the extractor

`python tools/extract.py <EBOOT.elf> <game dir | data00.psarc> <out>` takes
the decrypted EBOOT (it refuses a SELF). It writes:

- `shaders/*.sho`: all 139 shader objects
- `shaders/index.json`
- `points2/`: the 19 ships
- `fury.envsettings`: the shots and colours (`docs/background_logic.md`)

It finds the objects by scanning, so it needs no offsets. It exits 1 if a
background program, a ship or the envsettings file is missing. Our copy is
`GAME_DERIVED_do_not_share/extracted/`.

## Shader objects (`sho.py`, `vpblob.py`)

Every RSX program is a `SHO\x08` object (02.51: 56 VP, 83 FP, at
0x5EF280–0x74CB80). An object has:

- **A header and tables:** the kind, then tables of vertex inputs,
  parameters (type, rows, VP register or FP patch list) and samplers (unit).
  The layout is in `sho.py`. Names hash as `~crc32(name)`, resolved from
  the EBOOT's strings. `index.json` carries `inputs_by_name`, `params` and
  `samplers`.
- **VP container:** counts, input and output masks, then the literal
  constants and the ucode. The literals go up with the program: the
  particle VP's c457/c458 are literals, not CPU state. Literals are packed
  down from c[467] in every program, so slot numbers don't tell where a
  program is used.
- **FP header:** size, SET_SHADER_CONTROL, ucode offset, then the patched
  inline constants, as instruction-index lists (the 16 bytes after each
  listed instruction). These match every byte the capture differs from the
  EBOOT.

No pointers to the objects exist in the EBOOT. The game loads them by name
(e.g. `FEBackgroundAnimFury_vp`, `…Blend_fp`, `…Wave_fp`; `0x39950C`) and
sets parameters by table index.

## Programs the background uses (`shader_table.json`)

There are 22 programs, keyed by ucode sha256, built by
`build_shader_table.py`:

- **Capture draws 1–31:** 8 VPs and 12 FPs. Draw 30's FP is at 0x7439E0;
  its first constant is patched, which is why the old 32-byte prefix match
  missed it.
- **A port menu run:** particle VPs 0x745E00 and 0x747A80 (both with input
  5). `match_port_shaders.py` matches dumped VSs by decompiling every
  container with the port's own call.
- **More:** there are 9 particle VPs in all, one per effect
  (`docs/background_logic.md`). The effectMode → VP mapping is still open.

Corrections to `shader_manifest.txt`:
- The VPs of draws 3/5/7–10 and 15–30 are 0x74BED0 and 0x74CAF0.
- Draw 1's VP has 50 instructions, not 53: the RPCS3 trace repeats part of
  the upload (a tail re-emit; `rrc_stream.py` drops them since 11-26,
  `renderer.md` "Verification").

Identical ucode can sit in several objects that differ only in name hashes
(the particle FP in 16). `index.json` marks all of them as
`background_ucode`.

## Running the port

`tools/port_run.sh <run dir> <secs> [flags]` boots the port to the menu
with saves, installed data and shader caches redirected into `<run dir>`
(copy `port/build-vk/gamedata` there first, 1.9 GB). When it exits, it
lists any reference file that changed; so far, none have.
