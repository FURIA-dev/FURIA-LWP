#!/bin/bash
# OnEnable's start effect on one capture record R (start<res>/<name>.frame.*, from
# tools/start_fx_capture.ps1 + start_convert.sh: the menu frame with the frontend's slot held on
# one opcode, the backdrop's own script off), its opcode <op> and step seed <seed>. R's layout,
# as captured: draws 1..25 the background, 26..51 the menu, 52..56 the start effect's chain (from
# the display buffer as the menu left it), 57.. its opcode.
#   t. truth: R's opcode draws against fury_logic (fx_quads.py --no-band: viewport transform,
#      vertices, level and pipeline or blend and colour; fx_strips.py: every strip);
#   b. live: the wallpaper's layout over R's base (R's draws 52.. cut; the backdrop's chain and
#      alternatives of fx/static_fx or fx/modes_fx1080 after draw 5, rec_splice.py alts; then
#      R's start chain and the start alternatives of start<res>/op27 (strips), op07 (blend),
#      op24, op23, op22 (levels 2-4) after draw 25), one frame (fury_frames ... 0 --start-op <op>
#      --start-seed <seed>), equals the replay of R with its menu draws (26..51) cut, byte for
#      byte: the game's draws, on our source image (no menu);
#   c. the same layout without a step (--fx, 0 frames) equals R's base replayed to draw 25;
#   i. the game's whole frame (R replayed, menu included) against b's frame on the pixels the
#      menu cannot have reached (start_image_check.py).
# Working files in $FURIA_WORK/check/start<res>_<name>/ (FURIA_WORK default build/work; deleted
# by the caller after a PASS); log start_check.log there.
#   bash tools/start_fx_check.sh <res 720|1080> <name> <op> <seed>
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
res=$1; name=$2; op=$3; seed=$4
G=GAME_DERIVED_do_not_share/start$res
F=GAME_DERIVED_do_not_share/fx
P=GAME_DERIVED_do_not_share/pin
E=GAME_DERIVED_do_not_share/extracted/fury.envsettings
R=$G/$name.frame
C=$(cygpath -m "${FURIA_WORK:-build/work}")/check/start${res}_$name
if [ "$res" = 1080 ]; then
    H=GAME_DERIVED_do_not_share/fx1080
    W=1920; HH=1080
    CHAIN="$H/op27.frame.rec $H/op27.frame.spv"
    DONORS="$H/op27.frame.rec $H/op27.frame.spv 11 511 $H/op03.frame.rec $H/op03.frame.spv 11 11
            $H/op25.frame.rec $H/op25.frame.spv 11 11 $H/op24.frame.rec $H/op24.frame.spv 11 11
            $H/op23.frame.rec $H/op23.frame.spv 11 11 $H/op22.frame.rec $H/op22.frame.spv 11 11"
else
    W=1280; HH=720
    CHAIN="$P/morph11.frame.rec $P/morph11.frame.spv"
    DONORS="$P/morph11.frame.rec $P/morph11.frame.spv 11 511 $F/op03.frame.rec $F/op03.frame.spv 11 11
            $F/op25.frame.rec $F/op25.frame.spv 11 11 $F/op24.frame.rec $F/op24.frame.spv 11 11
            $F/op23.frame.rec $F/op23.frame.spv 11 11 $F/op22.frame.rec $F/op22.frame.spv 11 11"
fi
SDONORS="$G/op27.frame.rec $G/op27.frame.spv 57 557 $G/op07.frame.rec $G/op07.frame.spv 57 57
         $G/op24.frame.rec $G/op24.frame.spv 57 57 $G/op23.frame.rec $G/op23.frame.spv 57 57
         $G/op22.frame.rec $G/op22.frame.spv 57 57"
rm -rf "${C:?}"; mkdir -p $C/ref $C/live $C/live0 $C/base_ref $C/game $C/on $C/off
exec > >(tee $C/start_check.log) 2>&1
ndraws() { python -c "import sys; sys.path.insert(0, 'tools'); from rec_dump import records; print(sum(op == 'DRAW' for op, _ in records('$1')))"; }
n=$(ndraws $R.rec)
echo "== start $res $name: $n draws, op $op seed $seed; menu 26..51, chain 52..56, opcode 57..$n"
result() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fi; }
# t. truth
if [ $((op)) -ge $((0x26)) ] && [ $((op)) -le $((0x45)) ]; then
    build/fury_logic.exe --strips $op $W $HH > $C/strips.txt
    python tools/fx_strips.py $R.rec $C/strips.txt 57 > $C/truth.log; r=$?
else
    build/fury_logic.exe --fx $op $seed $W $HH > $C/fx.txt
    python tools/fx_quads.py $R.rec $C/fx.txt 57 --no-band > $C/truth.log; r=$?
fi
result $r "t truth: $(tail -1 $C/truth.log)"
# b. the layout over R's base
python tools/rec_splice.py cut $R.rec $R.spv 52 $n $C/base.rec $C/base.spv > $C/splice.log
python tools/rec_splice.py alts $C/base.rec $C/base.spv 5 $C/bd.rec $C/bd.spv 6 10 $CHAIN $DONORS >> $C/splice.log
nb=$(ndraws $C/bd.rec)
after=$((25 + nb - 51))
python tools/rec_splice.py alts $C/bd.rec $C/bd.spv $after $C/full.rec $C/full.spv 52 56 $R.rec $R.spv $SDONORS >> $C/splice.log
python tools/rec_splice.py cut $R.rec $R.spv 26 51 $C/nomenu.rec $C/nomenu.spv >> $C/splice.log
build/fury_replay.exe $C/nomenu.rec $C/nomenu.spv --draws $((n - 26)) --final $C/ref > $C/ref.log 2>&1
build/fury_frames.exe $C/full.rec $C/full.spv $E 0 $C/live --start-op $op --start-seed $seed > $C/live.log 2>&1
cmp -s $C/live/f00001.rgba $C/ref/last.rgba; result $? "b live, the layout with the step = R without its menu ($(grep 'start effect' $C/live.log | tail -1))"
# c. without a step
build/fury_replay.exe $C/base.rec $C/base.spv --draws 25 --final $C/base_ref > $C/base_ref.log 2>&1
build/fury_frames.exe $C/full.rec $C/full.spv $E 0 $C/live0 --fx > $C/live0.log 2>&1
cmp -s $C/live0/f00001.rgba $C/base_ref/last.rgba; result $? "c the layout without a step = R's base at draw 25"
# i. the game's frame, menu included, on the pixels the menu cannot reach
build/fury_replay.exe $R.rec $R.spv --draws $n --final $C/game > $C/game.log 2>&1
build/fury_replay.exe $R.rec $R.spv --draws 51 --final $C/on > $C/on.log 2>&1
build/fury_replay.exe $R.rec $R.spv --draws 25 --final $C/off > $C/off.log 2>&1
python tools/start_image_check.py $C/game/last.rgba $C/live/f00001.rgba $C/on/last.rgba $C/off/last.rgba $op $seed > $C/image.log; r=$?
result $r "i image: $(head -1 $C/image.log)"
