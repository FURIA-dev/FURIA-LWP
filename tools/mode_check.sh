#!/bin/bash
# One effect mode's draw 1 on the wallpaper's layout, against a pinned capture
# record R (pin/<name>.frame.*): the layout of fx/modes_fx (the sub-effect
# alternatives of fx/static_fx, then draw 1's five programs appended as
# variants: rec_splice.py variants from pin/morph9, morph10, morph11, dyn5,
# static) built over R's base, as fx_check.sh's b2 builds it:
#   R with a sub-effect (557 draws: morph9, morph11): R's draws 6..511 cut,
#     then R's chain and the alternatives spliced back (rec_splice.py alts);
#   R without (51 draws): the chain of pin/morph11 and the alternatives.
# One live frame (fury_frames ... 0 --fx --at <kind> <path> <frame> <a> <b>,
# with --fx-op <op> --fx-seed 0 where R has a strip opcode): draw 1's
# program (the appended variant of the path's mode, which wins over R's own
# draw 1), constants and clouds from the logic, every other value R's. It
# must equal fury_replay of R at the background's last draw (last.rgba).
#   bash tools/mode_check.sh <name> <kind> <path> <frame> <cloud a> <cloud b> [<op>]
# Working files in GAME_DERIVED_do_not_share/fx/check/mode_<name>/.
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
name=$1; kind=$2; path=$3; frame=$4; ca=$5; cb=$6; op=$7
F=GAME_DERIVED_do_not_share/fx
P=GAME_DERIVED_do_not_share/pin
E=GAME_DERIVED_do_not_share/extracted/fury.envsettings
R=$P/$name.frame
C=$F/check/mode_$name
rm -rf $C; mkdir -p $C/ref $C/live
DONORS="$P/morph11.frame.rec $P/morph11.frame.spv 11 511 $F/op03.frame.rec $F/op03.frame.spv 11 11
        $F/op25.frame.rec $F/op25.frame.spv 11 11 $F/op24.frame.rec $F/op24.frame.spv 11 11
        $F/op23.frame.rec $F/op23.frame.spv 11 11 $F/op22.frame.rec $F/op22.frame.spv 11 11"
VARIANTS="$P/morph9.frame.rec $P/morph9.frame.spv $P/morph10.frame.rec $P/morph10.frame.spv
          $P/morph11.frame.rec $P/morph11.frame.spv $P/dyn5.frame.rec $P/dyn5.frame.spv
          $P/static.frame.rec $P/static.frame.spv"
n=$(python -c "import sys; sys.path.insert(0, 'tools'); from rec_dump import records; print(sum(op == 'DRAW' for op, _ in records('$R.rec')))")
last=$((n - 26)); N=$((n - 46))
echo "== $name: $n draws, background's last draw $last; --at $kind $path $frame $ca $cb${op:+, op $op}"
build/fury_replay.exe $R.rec $R.spv --draws $last --final $C/ref > $C/ref.log 2>&1
if [ $N -ge 6 ]; then
    python tools/rec_splice.py cut $R.rec $R.spv 6 $N $C/base.rec $C/base.spv > $C/splice.log
    python tools/rec_splice.py alts $C/base.rec $C/base.spv 5 $C/full.rec $C/full.spv 6 10 $R.rec $R.spv $DONORS >> $C/splice.log
else
    python tools/rec_splice.py alts $R.rec $R.spv 5 $C/full.rec $C/full.spv 6 10 $P/morph11.frame.rec $P/morph11.frame.spv \
        $DONORS > $C/splice.log
fi
python tools/rec_splice.py variants $C/full.rec $C/full.spv 1 $C/modes.rec $C/modes.spv $VARIANTS >> $C/splice.log
rm -f $C/base.rec $C/base.spv $C/full.rec $C/full.spv
fxop=""; [ -n "$op" ] && fxop="--fx-op $op --fx-seed 0"
build/fury_frames.exe $C/modes.rec $C/modes.spv $E 0 $C/live --fx $fxop --at $kind $path $frame $ca $cb > $C/live.log 2>&1
grep -- "--at:" $C/live.log
if cmp -s $C/live/f00001.rgba $C/ref/last.rgba; then echo "PASS $name live, modes layout over R's base"; else echo "FAIL $name"; fi
