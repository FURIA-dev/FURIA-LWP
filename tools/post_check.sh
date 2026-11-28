#!/bin/bash
# The glow and the wave from the logic (fury_logic.h fury_glow_color,
# fury_wave_pivot) against the capture records: per record, one frame at the
# captured path and frame (fury_frames ... 0 --at ... --post-check), the music
# settled at the pin's base (bands and peaks 0.6, m unchanged from the render
# before), against the record's draw 3 blend constant and draw 4's vertices.
#   glow: judged on the pinned captures (pin/*, pin1080/static): byte 5, the
#     floor, as m did not rise. The four unpinned 1080p captures
#     (kind_capture.ps1, music playing) are printed only: their m is not in
#     the capture (morph0_1080's 38 needs m to have risen to >= 0.39).
#   wave: printed, not judged. No capture holds the peaks 13 and 14 the
#     pivot's offset (2 p - 1) 0.05 takes, and the pinned ones are not at the
#     pin's 0.6 either; the difference / 0.1 is then the peak's difference
#     from 0.6. The wave's truth check is tools/post_check_rpcs3.py.
# morph9 and morph11 (557 draws, a strip opcode) through the sub-effect layout
# tools/mode_check.sh builds (fx/check/mode_<name>/modes.*; run it first).
#   bash tools/post_check.sh            (log: fx/check/post_check.log)
cd "$(dirname "$0")/.."
G=GAME_DERIVED_do_not_share
E=$G/extracted/fury.envsettings
X=$G/extracted/points2
O=$G/fx/check/post_check
mkdir -p $O
pass=0; fail=0
run() {   # <record> <judged 1|0> <extra options> <kind> <path> <frame> <a> <b>
    local rec=$1 judged=$2 extra=$3; shift 3
    local name=$(basename $(dirname $rec))/$(basename $rec .rec)
    out=$(build/fury_frames.exe $rec ${rec%.rec}.spv $E 0 $O --points2 $X $extra --at "$@" --post-check 2>$O/last.err)
    echo "== $name --at $* $extra"
    echo "$out" | grep "^post check"
    if ! echo "$out" | grep -q "^post check glow"; then echo "FAIL $name: no check ran"; tail -2 $O/last.err; fail=$((fail + 1)); return; fi
    if [ $judged = 1 ]; then
        if echo "$out" | grep "^post check glow" | grep -q "EQUAL$"; then echo "PASS $name glow"; pass=$((pass + 1));
        else echo "FAIL $name glow"; fail=$((fail + 1)); fi
    else
        echo "(unpinned: glow not judged)"
    fi
}
M=$G/fx/check
run $G/pin/static.frame.rec 1 "" static 1 369 qirex_c1 mirage_n1
run $M/mode_morph9/modes.rec 1 "--fx --fx-op 0x26 --fx-seed 0" morph 3 254 qirex_c1 mirage_n1
run $G/pin/morph10.frame.rec 1 "" morph 5 367 assegai_c1 feisar_c1
run $M/mode_morph11/modes.rec 1 "--fx --fx-op 0x27 --fx-seed 0" morph 6 371 auricom_c1 assegai_c1
run $G/pin/dyn5.frame.rec 1 "" dynamic 1 246 qirex_c1 mirage_n1
run $G/pin/dyn9.frame.rec 1 "" dynamic 3 191 egx_c1 triakis_n1
run $G/pin1080/static.frame.rec 1 "" static 2 475 qirex_c1 qirex_c1
run $G/pin1080/morph0_1080.frame.rec 0 "" morph 0 176 triakis_c1 icaras_c1
run $G/pin1080/morph1080.frame.rec 0 "" morph 5 230 icaras_c1 detonator
run $M/mode1080_morph6_1080/modes.rec 0 "" morph 6 169 mirage_n1 harimau_n1
run $G/pin1080/dynamic1080.frame.rec 0 "" dynamic 1 769 ag_systems_n1 qirex_c1
echo "post_check: glow $pass passed, $fail failed (of 7 judged)"
rm -f $O/f00001.rgba
[ $fail = 0 ]
