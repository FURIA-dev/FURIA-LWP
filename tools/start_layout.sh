#!/bin/bash
# The wallpaper's records with OnEnable's start effect: fx/modes_fx (720p) or fx/modes_fx1080
# with, after the background's last draw (25 + the backdrop's sub-effect draws), the start
# effect's chain (start<res>/op27's draws 52..56: from the display buffer) and its alternatives
# (start<res>/op27 strips 57..557, op07 blend, op24 / op23 / op22 levels 2-4; rec_splice.py alts)
# -> fx/modes_fx_start / fx/modes_fx1080_start (FuryScene: has_start_fx).
#   bash tools/start_layout.sh <res 720|1080>
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
res=$1
F=GAME_DERIVED_do_not_share/fx
G=GAME_DERIVED_do_not_share/start$res
if [ "$res" = 1080 ]; then in=$F/modes_fx1080; out=$F/modes_fx1080_start; else in=$F/modes_fx; out=$F/modes_fx_start; fi
ndraws() { python -c "import sys; sys.path.insert(0, 'tools'); from rec_dump import records; print(sum(op == 'DRAW' for op, _ in records('$1')))"; }
# the background's last draw: 25 + the backdrop's draws (variants are marks, not counted as DRAWs
# before the end: count the plain draws up to the band)
n=$(ndraws $in.frame.rec)
nv=$(python -c "
import sys, struct; sys.path.insert(0, 'tools'); from rec_dump import records
d = 0; v = 0
for op, p in records('$in.frame.rec'):
    if op == 'MARK': d = struct.unpack_from('<I', p)[0]
    elif op == 'DRAW' and d >= 0xFFFE0000: v += 1
print(v)")
after=$((25 + n - nv - 51))
echo "$in: $n draws ($nv variants); the background's last draw $after"
python tools/rec_splice.py alts $in.frame.rec $in.frame.spv $after $out.frame.rec $out.frame.spv 52 56 \
    $G/op27.frame.rec $G/op27.frame.spv \
    $G/op27.frame.rec $G/op27.frame.spv 57 557 $G/op07.frame.rec $G/op07.frame.spv 57 57 \
    $G/op24.frame.rec $G/op24.frame.spv 57 57 $G/op23.frame.rec $G/op23.frame.spv 57 57 \
    $G/op22.frame.rec $G/op22.frame.spv 57 57 | tee $out.splice.log
