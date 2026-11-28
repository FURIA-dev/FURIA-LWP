#!/bin/bash
# The sub-effect checks on one single-opcode capture record R (fx/<name>.frame.*,
# or a path to a .frame.rec), its opcode <op> and step seed <seed>:
#   a. rebuild: R with draws 6..N (chain + opcode) cut, then spliced back
#      (rec_splice.py cut / splice); fury_replay of it to the background's last
#      draw equals fury_replay of R there, every target (dump_compare.py);
#   b. live: fury_frames <frames> 0 with --fx-op <op> --fx-seed <seed> (the
#      opcode's data from the logic) equals R's replay last.rgba,
#        b1 on the rebuilt record (chain + R's own draws; strips need 501),
#        b2 on the full layout: R's base, R's chain, then the alternatives of
#           fx/static_fx (rec_splice.py alts, donors below);
#   c. the full layout without a step (--fx, 0 frames) equals the replay of
#      R's base (the 51-draw frame) at draw 25.
# Working files in GAME_DERIVED_do_not_share/fx/check/<name>/; logs there.
#   bash tools/fx_check.sh <name> <op> <seed> [--1080]
# --1080: R is a 1080p capture record (fx1080/<name>.frame.*, from
# fx_capture.ps1 -Res 1080), the donors those of fx/modes_fx1080 (strips
# fx1080/op27, blend op03, levels 1-4 op25 .. op22, all fx1080/); working
# files in fx/check/1080_<name>/.
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
name=$1; op=$2; seed=$3; res=$4
F=GAME_DERIVED_do_not_share/fx
P=GAME_DERIVED_do_not_share/pin
E=GAME_DERIVED_do_not_share/extracted/fury.envsettings
if [ "$res" = --1080 ]; then
    H=GAME_DERIVED_do_not_share/fx1080
    R=$H/$name.frame
    [ -f $R.rec ] || R=${name%.rec}
    name=$(basename ${name%.frame.rec})
    C=$F/check/1080_$name
    DONORS="$H/op27.frame.rec $H/op27.frame.spv 11 511 $H/op03.frame.rec $H/op03.frame.spv 11 11
            $H/op25.frame.rec $H/op25.frame.spv 11 11 $H/op24.frame.rec $H/op24.frame.spv 11 11
            $H/op23.frame.rec $H/op23.frame.spv 11 11 $H/op22.frame.rec $H/op22.frame.spv 11 11"
else
    R=$F/$name.frame
    [ -f $R.rec ] || R=${name%.rec}
    name=$(basename ${name%.frame.rec})
    C=$F/check/$name
    # The donors of fx/static_fx: strips, blend, levels 1-4.
    DONORS="$P/morph11.frame.rec $P/morph11.frame.spv 11 511 $F/op03.frame.rec $F/op03.frame.spv 11 11
            $F/op25.frame.rec $F/op25.frame.spv 11 11 $F/op24.frame.rec $F/op24.frame.spv 11 11
            $F/op23.frame.rec $F/op23.frame.spv 11 11 $F/op22.frame.rec $F/op22.frame.spv 11 11"
fi
rm -rf "${C:?}"; mkdir -p $C/ref $C/rebuilt $C/live1 $C/live2 $C/live0 $C/base_ref
n=$(python -c "import sys; sys.path.insert(0, 'tools'); from rec_dump import records; print(sum(op == 'DRAW' for op, _ in records('$R.rec')))")
last=$((n - 26)); N=$((n - 46))
echo "== $name: $n draws, op $op seed $seed; background's last draw $last, opcode draws 6..$N"
result() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fi; }
build/fury_replay.exe $R.rec $R.spv --draws $last --final $C/ref > $C/ref.log 2>&1
python tools/rec_splice.py cut $R.rec $R.spv 6 $N $C/base.rec $C/base.spv > $C/splice.log
python tools/rec_splice.py splice $C/base.rec $C/base.spv 5 $R.rec $R.spv 6 $N $C/rebuilt.rec $C/rebuilt.spv >> $C/splice.log
build/fury_replay.exe $C/rebuilt.rec $C/rebuilt.spv --draws $last --final $C/rebuilt > $C/rebuilt.log 2>&1
python tools/dump_compare.py $C/ref $C/rebuilt; result $? "a rebuild"
if [ $((N - 10)) = 1 ] || [ $((N - 10)) = 501 ]; then
    build/fury_frames.exe $C/rebuilt.rec $C/rebuilt.spv $E 0 $C/live1 --fx-op $op --fx-seed $seed > $C/live1.log 2>&1
    cmp -s $C/live1/f00001.rgba $C/ref/last.rgba; result $? "b1 live, rebuilt ($(tail -1 $C/live1.log))"
else
    echo "b1 not run: $((N - 10)) opcode draws (the scene's strips are 501)"
fi
python tools/rec_splice.py alts $C/base.rec $C/base.spv 5 $C/full.rec $C/full.spv 6 10 $R.rec $R.spv $DONORS >> $C/splice.log
build/fury_frames.exe $C/full.rec $C/full.spv $E 0 $C/live2 --fx-op $op --fx-seed $seed > $C/live2.log 2>&1
cmp -s $C/live2/f00001.rgba $C/ref/last.rgba; result $? "b2 live, full layout ($(tail -1 $C/live2.log))"
build/fury_replay.exe $C/base.rec $C/base.spv --draws 25 --final $C/base_ref > $C/base_ref.log 2>&1
build/fury_frames.exe $C/full.rec $C/full.spv $E 0 $C/live0 --fx > $C/live0.log 2>&1
cmp -s $C/live0/f00001.rgba $C/base_ref/last.rgba; result $? "c full layout without a step = base replay at 25"
