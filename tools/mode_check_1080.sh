#!/bin/bash
# mode_check.sh for the 1080p records. One effect mode's draw 1 on a 1080p
# layout, against
# a 1080p capture record R (pin1080/<name>.frame.*): the layout of
# fx/modes_1080 (draw 1's programs of pin1080/morph0_1080 (9), morph1080 (10),
# morph6_1080 (11), dynamic1080 (5) and static appended as variants:
# rec_splice.py variants) built over R's base (R with a sub-effect: its draws
# 6..N cut). One live frame (fury_frames ... 0 --at <kind> <path> <frame> <a>
# <b> --points2 ...): draw 1's program (the variant of the path's mode),
# constants and clouds from the logic at height 1080, every other value R's.
# It must equal fury_replay of R's base at draw 25 (last.rgba).
#   --unpinned: R is a capture without the seed and pin (kind_capture.ps1):
#     its particle colour (c[467] static, c[466] the other modes) holds the
#     live music, so the reference is R's base with that one register set to
#     the logic's (rec_setconst.py); the register's value is not checked.
#   --fx [op]: the layout of fx/modes_fx1080 instead (the one the wallpaper
#     plays): R's base with the sub-effect chain (R's draws 6..10 when R has
#     a sub-effect, else fx1080/op27's) and the alternatives of
#     fx1080/op27 (strips), op03, op25 .. op22 (rec_splice.py alts), then the
#     variants; fury_frames --fx. With op (R's own opcode, step seed 0): the
#     frame with that step against R's replay at its background's last draw
#     (with --unpinned, R with the register set); without: no step, against
#     R's base at draw 25.
#   bash tools/mode_check_1080.sh <name> <kind> <path> <frame> <cloud a> <cloud b> [--unpinned] [--fx [op]]
# Working files in GAME_DERIVED_do_not_share/fx/check/mode1080_<name>/.
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
name=$1; kind=$2; path=$3; frame=$4; ca=$5; cb=$6; shift 6
unpinned=; fx=; op=
while [ $# -gt 0 ]; do
    case $1 in
        --unpinned) unpinned=--unpinned ;;
        --fx) fx=1; case $2 in 0x*|[0-9]*) op=$2; shift ;; esac ;;
        *) echo "unknown option $1"; exit 2 ;;
    esac
    shift
done
H=GAME_DERIVED_do_not_share/fx1080
P=GAME_DERIVED_do_not_share/pin1080
E=GAME_DERIVED_do_not_share/extracted/fury.envsettings
X=GAME_DERIVED_do_not_share/extracted/points2
R=$P/$name.frame
C=GAME_DERIVED_do_not_share/fx/check/mode1080${fx:+fx}_$name
rm -rf "${C:?}"; mkdir -p $C/ref $C/live
VARIANTS="$P/morph0_1080.frame.rec $P/morph0_1080.frame.spv $P/morph1080.frame.rec $P/morph1080.frame.spv
          $P/morph6_1080.frame.rec $P/morph6_1080.frame.spv $P/dynamic1080.frame.rec $P/dynamic1080.frame.spv
          $P/static.frame.rec $P/static.frame.spv"
n=$(python -c "import sys; sys.path.insert(0, 'tools'); from rec_dump import records; print(sum(op == 'DRAW' for op, _ in records('$R.rec')))")
N=$((n - 46))
echo "== $name: $n draws; --at $kind $path $frame $ca $cb${unpinned:+ (unpinned)}${fx:+ (fx layout${op:+, op $op})}"
if [ -n "$op" ] && [ $N -lt 6 ]; then echo "FAIL $name: --fx $op, but R has no sub-effect draws"; exit 1; fi
if [ "$kind" = static ]; then at="--at $path $frame"; reg=467; else at="--at $kind $path $frame $ca --clouds $X"; reg=466; fi
build/fury_logic.exe $E $at --height 1080 > $C/logic.txt
cp $R.rec $C/R.rec; cp $R.spv $C/R.spv
if [ "$unpinned" = --unpinned ]; then
    python tools/rec_setconst.py $R.rec 1 $reg --from $C/logic.txt $C/R.rec > $C/splice.log
fi
if [ $N -ge 6 ]; then
    python tools/rec_splice.py cut $C/R.rec $C/R.spv 6 $N $C/base.rec $C/base.spv >> $C/splice.log
else
    cp $C/R.rec $C/base.rec; cp $C/R.spv $C/base.spv
fi
if [ -n "$op" ]; then
    build/fury_replay.exe $C/R.rec $C/R.spv --draws $((n - 26)) --final $C/ref > $C/ref.log 2>&1
else
    build/fury_replay.exe $C/base.rec $C/base.spv --draws 25 --final $C/ref > $C/ref.log 2>&1
fi
lay=$C/base
if [ -n "$fx" ]; then
    DONORS="$H/op27.frame.rec $H/op27.frame.spv 11 511 $H/op03.frame.rec $H/op03.frame.spv 11 11
            $H/op25.frame.rec $H/op25.frame.spv 11 11 $H/op24.frame.rec $H/op24.frame.spv 11 11
            $H/op23.frame.rec $H/op23.frame.spv 11 11 $H/op22.frame.rec $H/op22.frame.spv 11 11"
    if [ $N -ge 6 ]; then chain="$C/R.rec $C/R.spv"; else chain="$H/op27.frame.rec $H/op27.frame.spv"; fi
    python tools/rec_splice.py alts $C/base.rec $C/base.spv 5 $C/full.rec $C/full.spv 6 10 $chain $DONORS >> $C/splice.log
    lay=$C/full
fi
python tools/rec_splice.py variants $lay.rec $lay.spv 1 $C/modes.rec $C/modes.spv $VARIANTS >> $C/splice.log
fxarg=""; [ -n "$fx" ] && fxarg="--fx"; [ -n "$op" ] && fxarg="--fx --fx-op $op --fx-seed 0"
build/fury_frames.exe $C/modes.rec $C/modes.spv $E 0 $C/live --points2 $X $fxarg --at $kind $path $frame $ca $cb > $C/live.log 2>&1
grep -- "--at:" $C/live.log
if cmp -s $C/live/f00001.rgba $C/ref/last.rgba; then echo "PASS $name live, ${fx:+fx }modes layout over R's base${op:+, op $op}"; else echo "FAIL $name"; tail -2 $C/live.log; fi
