#!/bin/bash
# OnEnable's start effect on the live path over time (fury_frames, logic-driven, the backdrop's
# glitch drawn, every frame hashed), on the wallpaper's records:
#   A  fx/modes_fx[1080]        --fx
#   B  fx/modes_fx[1080]_start  --fx               (start effect stepped, not drawn)
#   C  fx/modes_fx[1080]_start  --fx --start-fx    (drawn)
# B must equal A on every frame (the start layout changes nothing when not drawn); C must differ
# from A on frames whose start step draws (fury_frames prints them) and equal A on every other.
#   bash tools/start_live_check.sh <720|1080> [frames]
cd "$(dirname "$0")/.."
res=$1; n=${2:-600}
F=GAME_DERIVED_do_not_share/fx
E=GAME_DERIVED_do_not_share/extracted/fury.envsettings
if [ "$res" = 1080 ]; then a=$F/modes_fx1080; else a=$F/modes_fx; fi
b=${a}_start
C=$(cygpath -m "${FURIA_WORK:-build/work}")/check/start_live$res
rm -rf "${C:?}"; mkdir -p $C/a $C/b $C/c
build/fury_frames.exe $a.frame.rec $a.frame.spv $E $n $C/a $((n + 1)) --kind any --fx --hash 1 $C/a.hash > $C/a.out 2> $C/a.err
build/fury_frames.exe $b.frame.rec $b.frame.spv $E $n $C/b $((n + 1)) --kind any --fx --hash 1 $C/b.hash > $C/b.out 2> $C/b.err
build/fury_frames.exe $b.frame.rec $b.frame.spv $E $n $C/c $((n + 1)) --kind any --fx --start-fx --hash 1 $C/c.hash > $C/c.out 2> $C/c.err
grep "start effect" $C/c.err
# the frames whose start step draws, from the logic (fury_logic frame f = fury_frames frame f + 1;
# the step draws when it adds draws and its opcode is not 0)
build/fury_logic.exe $E $n --kind any --clouds GAME_DERIVED_do_not_share/extracted/points2 2>/dev/null |
    awk '/^frame / { for (i = 1; i <= NF; i++) if ($i == "start" && $(i + 1) != "00") print $2 + 1 }' > $C/start_frames.txt
python - "$C" <<'EOF'
import sys
C = sys.argv[1]
h = {k: dict(l.split() for l in open(f"{C}/{k}.hash")) for k in "abc"}
want = sorted(int(x) for x in open(f"{C}/start_frames.txt").read().split())
n = len(h["a"])
ab = sum(h["a"][f] != h["b"].get(f) for f in h["a"])
diff = sorted(int(f) for f in h["a"] if h["a"][f] != h["c"].get(f))
print(f"{n} frames hashed; B != A on {ab}; C != A on {len(diff)}: {diff}")
print(f"the logic's start-effect frames with an opcode drawn: {want}")
ok = ab == 0 and set(diff) <= set(want) and n > 0
print("PASS" if ok else "FAIL", "(C differs from A only on start-effect frames)" if set(diff) <= set(want) else "")
EOF
