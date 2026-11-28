#!/bin/bash
# A capture -> stream (beside it) -> <out>.frame.rec / .frame.spv, then the
# renderer check: fury_ab (the port's backend) against fury_replay, whole
# frame, compared with ab_compare.py; and vp_check.py on the stream (every
# draw's vertex program an EBOOT container's, draw 1's word for word).
# fx_convert.sh is this for capture/fx/op<XX>. Logs beside the record; the
# A/B dumps in <out>_port/, <out>_mine/ (large: move them off C: once passed).
#   bash tools/rec_convert.sh <capture.rrc.gz> <out prefix>
#   e.g. bash tools/rec_convert.sh GAME_DERIVED_do_not_share/capture/pin1080/morph1080.rrc.gz GAME_DERIVED_do_not_share/pin1080/morph1080
set -e
cd "$(dirname "$0")/.."
export PYTHONDONTWRITEBYTECODE=1 PYTHONUTF8=1
cap=$1; out=$2
s=${cap%.rrc.gz}.stream
mkdir -p "$(dirname "$out")"
python tools/rrc_stream.py $cap $s > $out.stream.log; tail -1 $out.stream.log
build/recorder/fury_record.exe $s $out.frame.rec > $out.record.log 2>&1
tail -1 $out.record.log
build/recorder/rec_spirv.exe $out.frame.rec $out.frame.spv | tee $out.spirv.log
python tools/vp_check.py $s > $out.vp_check.log || true
tail -1 $out.vp_check.log
n=$(sed -n 's/.* \([0-9]*\) draws;.*/\1/p' $out.record.log)
rm -rf ${out}_port ${out}_mine; mkdir -p ${out}_port ${out}_mine
build/recorder/fury_ab.exe $s ${out}_port > $out.port.log 2>&1
echo "fury_ab: $(tail -1 $out.port.log)"
build/fury_replay.exe $out.frame.rec $out.frame.spv --draws $n --final ${out}_mine > $out.mine.log 2>&1
echo "fury_replay: $(tail -1 $out.mine.log)"
python tools/ab_compare.py $out.frame.rec ${out}_mine ${out}_port | tee $out.compare.log
