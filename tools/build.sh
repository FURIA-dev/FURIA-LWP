#!/usr/bin/env bash
# Builds everything with MinGW-w64 (g++ 14, CMake, Ninja on PATH), into build/:
#   glslang/                  third_party/glslang (offline tools only)
#   recorder/fury_record.exe  capture -> frame.rec through the ps3recomp draw engine
#   recorder/rec_spirv.exe    frame.rec pipelines -> frame.spv
#   recorder/fury_ab.exe      capture -> the port's own Vulkan backend, dumped (A/B)
#   fury_replay.exe           draws a frame.rec once and dumps it (verification)
#   fury_logic.exe            the CPU logic's constants per frame (tools/logic_*.py)
#   fury_frames.exe           the animated background headless, dumped every K frames
#   furia-lwp.exe             FURIA-LWP, the desktop background
#   extract_game_models.exe   data00 / data02 / data03.psarc -> models/Fury/, models/HD/ beside it (third_party/zlib)
# Then, for the menu2 capture (GAME_DERIVED_do_not_share/):
#   python tools/rrc_stream.py capture/menu2.rrc.gz capture/menu2.stream
#   build/recorder/fury_record.exe capture/menu2.stream menu2.frame.rec
#   build/recorder/rec_spirv.exe menu2.frame.rec menu2.frame.spv
set -e
cd "$(dirname "$0")/.."
mkdir -p build/recorder
if [ ! -f build/glslang/glslang/libglslang.a ]; then
    cmake -S third_party/glslang -B build/glslang -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=OFF \
          -DBUILD_EXTERNAL=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=OFF -DENABLE_PCH=OFF > build/glslang_cfg.log
    cmake --build build/glslang > build/glslang_build.log
fi
V=engine/ps3recomp/libs/video
gcc -std=gnu17 -O2 -Wall -Wno-unused-function -include tools/recorder/mingw_compat.h \
    -Iengine/ps3recomp/include -I$V -Itools/recorder tools/recorder/fury_record.c \
    $V/rsx_draw_engine.c $V/rsx_dispatch.c $V/rsx_vertex_compact.c $V/rsx_texture_layout.c \
    $V/rsx_vp_decompiler.c $V/rsx_fp_decompiler.c -o build/recorder/fury_record.exe
G=build/glslang
g++ -std=c++17 -O2 -DPS3RECOMP_HAVE_SPIRV_TRANSLATION -Iengine/ps3recomp/include -I$V -Itools/recorder \
    -Ithird_party -Ithird_party/glslang -I$G/include tools/recorder/rec_spirv.cpp $V/rsx_shader_spirv.cpp \
    -L$G/glslang -L$G/SPIRV -L$G/glslang/OSDependent/Windows -lglslang -lSPIRV \
    -lglslang-default-resource-limits -lMachineIndependent -lGenericCodeGen -lOSDependent -lglslang \
    -lMachineIndependent -o build/recorder/rec_spirv.exe
mkdir -p build/ab
for f in tools/recorder/fury_ab.c $V/rsx_vulkan_backend.c $V/rsx_vertex_fetch.c $V/rsx_draw_engine.c \
         $V/rsx_dispatch.c $V/rsx_vertex_compact.c $V/rsx_texture_layout.c $V/rsx_vp_decompiler.c \
         $V/rsx_fp_decompiler.c $V/rsx_backend_queue.c; do
    gcc -std=gnu17 -O2 -w -include tools/recorder/mingw_compat.h -DPS3RECOMP_HAVE_SPIRV_TRANSLATION=1 \
        -Ithird_party/vulkan-headers/include -Iengine/ps3recomp/include -I$V -Itools/recorder \
        -c $f -o build/ab/$(basename $f .c).o
done
g++ -std=c++17 -O2 -DPS3RECOMP_HAVE_SPIRV_TRANSLATION=1 -Iengine/ps3recomp/include -I$V -Ithird_party \
    -Ithird_party/glslang -I$G/include -c $V/rsx_shader_spirv.cpp -o build/ab/rsx_shader_spirv.o
g++ -static build/ab/*.o -Wl,--wrap=rsx_draw_engine_set_backend \
    -L$G/glslang -L$G/SPIRV -L$G/glslang/OSDependent/Windows -lglslang -lSPIRV \
    -lglslang-default-resource-limits -lMachineIndependent -lGenericCodeGen -lOSDependent -lglslang \
    -lMachineIndependent -luser32 -lgdi32 -o build/recorder/fury_ab.exe
# -ffp-contract=off: fury_logic.cpp rounds as the PPU does, operation by operation.
CXX="g++ -std=c++17 -O2 -static -Wall -Wno-missing-field-initializers -ffp-contract=off -Ithird_party/vulkan-headers/include"
$CXX src/vk.cpp src/player.cpp src/replay_main.cpp -o build/fury_replay.exe
$CXX src/fury_logic.cpp src/fury_models.cpp src/music.cpp src/logic_main.cpp -o build/fury_logic.exe -lole32 -luuid \
    -lshell32
$CXX src/vk.cpp src/player.cpp src/fury_logic.cpp src/fury_clouds.cpp src/fury_models.cpp src/fury_scene.cpp \
    src/frames_main.cpp -o build/fury_frames.exe -lshell32
# The settings window: Win32 controls (comctl32's slider), themed by the manifest in furia-lwp.rc.
windres src/furia-lwp.rc -O coff -o build/furia-lwp_res.o
$CXX -municode -mwindows -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 src/vk.cpp src/player.cpp src/fury_logic.cpp \
    src/fury_clouds.cpp src/fury_models.cpp src/fury_scene.cpp src/music.cpp src/settings_window.cpp \
    src/wallpaper_main.cpp build/furia-lwp_res.o -o build/furia-lwp.exe -ldwmapi -lshell32 -lole32 -luuid \
    -luser32 -lgdi32 -lcomctl32 -ladvapi32 -luxtheme -lcomdlg32
cp build/furia-lwp.exe build/FURIA-LWP.scr
# extract_game_models.exe: the ship models out of data00 / data02 / data03.psarc
# (extract_game_models.py's twin, byte-identical output; -ffp-contract=off is part of that).
# zlib 1.3.1 inflate only, built as the reference builds it (Z_PREFIX, Z_SOLO, -w).
mkdir -p build/zlib
for f in third_party/zlib/*.c; do
    gcc -O2 -w -DZ_PREFIX -DZ_SOLO -c $f -o build/zlib/$(basename $f .c).o
done
g++ -std=c++17 -O2 -static -s -Wall -municode -ffp-contract=off -DZ_PREFIX -DZ_SOLO -Ithird_party/zlib \
    tools/extract/extract_game_models.cpp build/zlib/*.o -o build/extract_game_models.exe
echo "built: $(ls build/recorder/*.exe build/*.exe | tr '\n' ' ')"
