#!/usr/bin/env bash
# Run the reference port in place, as the user's LAUNCH.bat does (its exe, its build-vk/gamedata
# and shader caches, PS3_AUDIO_DEVICE=1, --1080p-true-msaa=8), with --no-attract instead of the
# attract flags, for <secs> after the menu is reached. Redirected here: the log
# (<run dir>/port.log) and the working directory (<run dir>/cwd). Nothing is copied. Refuses
# when a WipEoutHD.exe is already running; kills only the one it started. Afterwards lists
# every file in the reference tree newer than the start (the game's save and the caches are
# expected there).
#   usage: port_inplace.sh <run dir> <secs> [extra port flags...]
# Hooks (env): ON_MENU=<command> runs in the background once the menu is reached.
[ -n "$FURIA_REF" ] || { echo "set FURIA_REF to the FURIA recompilation tree" >&2; exit 1; }
ref=$(cygpath -u "$FURIA_REF")
mkdir -p "$1"
run=$(cd "$1" && pwd); secs=$2; shift 2
if tasklist //FI "IMAGENAME eq WipEoutHD.exe" //FO CSV //NH | grep -q WipEoutHD; then
    echo "a WipEoutHD.exe is already running: not starting"; exit 1
fi
mkdir -p "$run/cwd"
touch "$run/start.mark"
cd "$run/cwd"
PS3_AUDIO_DEVICE=1 "$ref/port/build-vk/WipEoutHD.exe" "$ref/work/decrypt/EBOOT.elf" "$ref/WipEout HD Fury" \
  --fast-boot --no-boot-waits --1080p-true-msaa=8 --no-attract "$@" > "$run/port.log" 2>&1 &
sleep 2
pid=$(tasklist //FI "IMAGENAME eq WipEoutHD.exe" //FO CSV //NH | head -1 | cut -d'"' -f4)
echo "port pid $pid"
for i in $(seq 900); do grep -aq 'Switching Screen .* to "Main Menu"' "$run/port.log" && break; sleep 0.1; done
echo "menu reached after ~$((i / 10)) s; running $secs s"
[ -n "$ON_MENU" ] && { bash -c "$ON_MENU" > "$run/on_menu.log" 2>&1 & }
sleep "$secs"
[ -n "$pid" ] && taskkill //F //PID "$pid" > /dev/null; wait
echo "reference files changed during the run:"
find "$ref" -newer "$run/start.mark" -type f -printf '%TY-%Tm-%Td %TH:%TM:%TS %s %p\n' | sort
