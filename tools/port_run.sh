#!/usr/bin/env bash
# Run the reference port ($FURIA_REF, read-only) to the menu for <secs>
# with every write redirected into <run dir>: gamedata (copy the port's
# build-vk/gamedata there first, the game reinstalls 1.9 GB without it and
# rewrites its save), shader caches, the working directory. Afterwards lists
# any file in the reference tree newer than the start (should be none).
# usage: port_run.sh <run dir> <secs> [port flags...]   (env vars pass through)
# e.g. RSX_ENGINE_SHADER_DUMP=<run dir>/shaders port_run.sh <run dir> 150
[ -n "$FURIA_REF" ] || { echo "set FURIA_REF to the FURIA recompilation tree" >&2; exit 1; }
ref=$(cygpath -u "$FURIA_REF")
run=$(cd "$1" && pwd); secs=$2; shift 2
[ -d "$run/gamedata/dev_hdd0" ] || { echo "no $run/gamedata (copy $ref/port/build-vk/gamedata)"; exit 1; }
mkdir -p "$run/cwd" "$run/shader_cache/pipelines"
touch "$run/start.mark"
cd "$run/cwd"
PS3_GAMEDATA_ROOT="$run/gamedata" PS3_HDD0_ROOT="$run/gamedata/dev_hdd0" \
PS3_HDD1_ROOT="$run/gamedata/dev_hdd1" PS3_DEV_FLASH="$run/gamedata/dev_flash" \
PS3RECOMP_SPIRV_CACHE="$run/shader_cache" PS3RECOMP_VK_PIPELINE_CACHE="$run/shader_cache/vk_pipelines.bin" \
PS3RECOMP_VK_PIPELINE_LIST="$run/shader_cache/pipelines" \
RSX_SHADER_CACHE_DIR="$run/shader_cache/rsx" \
  "$ref/port/build-vk/WipEoutHD.exe" "$ref/work/decrypt/EBOOT.elf" "$ref/WipEout HD Fury" \
  --fast-boot --no-boot-waits --no-attract "$@" > "$run/port.log" 2>&1 &
for i in $(seq 600); do grep -aq 'Switching Screen .* to "Main Menu"' "$run/port.log" && break; sleep 0.1; done
echo "menu reached after ~$((i / 10)) s; running $secs s"
sleep "$secs"
pid=$(tasklist //FI "IMAGENAME eq WipEoutHD.exe" //FO CSV //NH | head -1 | cut -d'"' -f4)
[ -n "$pid" ] && taskkill //F //PID "$pid" > /dev/null; wait
echo "reference files changed during the run:"
find "$ref" -newer "$run/start.mark" -type f | head -20
