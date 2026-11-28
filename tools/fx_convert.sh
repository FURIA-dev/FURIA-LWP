#!/bin/bash
# capture/fx/op<XX>.rrc.gz -> .stream -> fx/op<XX>.frame.rec / .frame.spv, then
# check 1: fury_ab (the port's backend) against fury_replay, whole frame,
# compared with ab_compare.py. Logs beside the record.
#   bash tools/fx_convert.sh <XX>
set -e
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
op=$1
C=GAME_DERIVED_do_not_share/capture/fx
F=GAME_DERIVED_do_not_share/fx
python tools/rrc_stream.py $C/op$op.rrc.gz $C/op$op.stream
build/recorder/fury_record.exe $C/op$op.stream $F/op$op.frame.rec > $F/op$op.record.log 2>&1
tail -1 $F/op$op.record.log
build/recorder/rec_spirv.exe $F/op$op.frame.rec $F/op$op.frame.spv | tee $F/op$op.spirv.log
n=$(sed -n 's/.* \([0-9]*\) draws;.*/\1/p' $F/op$op.record.log)
mkdir -p $F/op${op}_port $F/op${op}_mine
build/recorder/fury_ab.exe $C/op$op.stream $F/op${op}_port > $F/op${op}_port.log 2>&1
echo "fury_ab: $(tail -1 $F/op${op}_port.log)"
build/fury_replay.exe $F/op$op.frame.rec $F/op$op.frame.spv --draws $n --final $F/op${op}_mine > $F/op${op}_mine.log 2>&1
echo "fury_replay: $(tail -1 $F/op${op}_mine.log)"
python tools/ab_compare.py $F/op$op.frame.rec $F/op${op}_mine $F/op${op}_port | tee $F/op${op}_compare.log
