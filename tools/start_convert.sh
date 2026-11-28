#!/bin/bash
# The start-effect captures (tools/start_fx_capture.ps1, one opcode a boot) -> records:
# tools/rec_convert.sh on each (stream, record, spv, vp_check, A/B against the port's backend)
# with its working files on D:, then the record, spv and logs copied to
# GAME_DERIVED_do_not_share/start<res>/<name>.* once the A/B says identical; the A/B dumps
# deleted after.
#   bash tools/start_convert.sh <res 720|1080> <name>...      (name: op27, op0D_s01cda8fa, ...)
# Captures: $FURIA_WORK/start/r<res>_<name>/<name>.rrc.gz (FURIA_WORK: large working files,
# default build/work).
cd "$(dirname "$0")/.."
res=$1; shift
D=$(cygpath -m "${FURIA_WORK:-build/work}")/start
G=GAME_DERIVED_do_not_share/start$res
mkdir -p $G
for name in "$@"; do
    W=$D/r${res}_$name
    echo "== $res $name"
    bash tools/rec_convert.sh $W/$name.rrc.gz $W/$name > $W/convert.log 2>&1
    tail -4 $W/convert.log
    # ab_compare.py: one line per target, identical when "differ   0.00%  max R:0 G:0 B:0 A:0"
    n_all=$(grep -c " differ " $W/$name.compare.log)
    n_bad=$(grep " differ " $W/$name.compare.log | grep -vc "differ   0.00%  max R:0 G:0 B:0 A:0")
    echo "  A/B: $n_all targets, $n_bad not identical"
    if [ "$n_all" -gt 0 ] && [ "$n_bad" = 0 ]; then
        cp $W/$name.frame.rec $W/$name.frame.spv $W/$name.*.log $G/
        rm -rf $W/${name}_port $W/${name}_mine
        echo "  -> $G/$name.frame.*"
    else
        echo "  A/B not identical: kept in $W"
    fi
done
