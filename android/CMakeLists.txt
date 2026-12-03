# libfurialwp.so: the wallpaper's core (src/, the same files the Windows exes compile)
# and the Android glue (jni/). Configured by android/build-apk.sh with
# toolchain-arm64.cmake; FURIA_GEN_DIR holds the present pass's SPIR-V headers.
cmake_minimum_required(VERSION 3.20)
project(furia_lwp_android CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(FURIA_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(FURIA_GEN_DIR "" CACHE PATH "present_vert.h, present_frag.h")

add_library(furialwp SHARED
    jni/furia_lwp.cpp
    jni/furia_audio.cpp
    jni/furia_prof.cpp
    jni/furia_settings.cpp
    ${FURIA_ROOT}/src/vk.cpp
    ${FURIA_ROOT}/src/player.cpp
    ${FURIA_ROOT}/src/fury_logic.cpp
    ${FURIA_ROOT}/src/fury_clouds.cpp
    ${FURIA_ROOT}/src/fury_models.cpp
    ${FURIA_ROOT}/src/fury_scene.cpp)
target_include_directories(furialwp PRIVATE
    ${FURIA_ROOT}/src
    ${FURIA_ROOT}/third_party/vulkan-headers/include
    ${FURIA_GEN_DIR})
# As tools/build.sh builds the Windows exes (-O2; -ffp-contract=off is the toolchain
# file's); -g for crash symbolisation, stripped from the packaged copy.
target_compile_options(furialwp PRIVATE -O2 -g -Wall -Wno-missing-field-initializers)
target_link_libraries(furialwp PRIVATE android log dl)
