# CMake toolchain file: Android arm64 (arm64-v8a), an LLVM (clang, lld) and the sysroot
# and runtime libraries of an NDK, used in place.
#
#   cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=android/toolchain-arm64.cmake \
#         -DFURIA_LLVM_ROOT=<llvm> -DFURIA_NDK_ROOT=<ndk> -DANDROID_API_LEVEL=24 ...
#
# FURIA_LLVM_ROOT holds bin/clang; FURIA_NDK_ROOT holds sysroot/ and lib/clang/<v>/.
# Both default to a stock NDK's toolchains/llvm/prebuilt/<host>/ (ANDROID_NDK_ROOT or
# ANDROID_NDK_HOME), else to $FURIA_REF/toolchain/llvm and
# $FURIA_ANDROID/toolchain/android/ndk (android/build-apk.sh passes them). Nothing is
# written in any of them.
#
# CMAKE_SYSTEM_NAME is Linux, not Android: CMake's Android platform modules want a
# complete NDK, and this file serves the reduced one of $FURIA_ANDROID too. The triple
# aarch64-linux-android<API> gives the compiler __ANDROID__, bionic and the API level.
# CMake then also sets LINUX and UNIX: test ANDROID first.
#
# Linking points the driver's resource directory at the NDK's clang runtime
# (<ndk>/lib/clang/<v>: builtins, libunwind), since the reference's clang carries only
# Windows runtimes (for the NDK's own clang it is its own resource directory); the C++
# runtime is static (-static-libstdc++).
#
# Flags for every C and C++ target:
#   -fsigned-char      char is unsigned on arm64 Android, signed on x86-64 Windows,
#                      where the logic was validated.
#   -ffp-contract=off  clang would fuse a*b+c into an FMA here (arm64 has it in the
#                      base ISA); the logic's results were validated with separate
#                      multiplies and adds (tools/build.sh passes the same to g++).
# Not -fms-volatile: our sources share nothing between threads through volatile
# (std::atomic and mutexes only), so it would change no access, and it turns a
# misaligned volatile access into a SIGBUS.

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# A stock NDK (ANDROID_NDK_ROOT, else ANDROID_NDK_HOME): its prebuilt host folder,
# toolchains/llvm/prebuilt/<host>/, holds bin/ (clang, lld), sysroot/ and lib/clang/<v>/.
# Looked at only when a root is not given (build-apk.sh gives both).
set(_furia_ndk_prebuilt "")
foreach(_furia_var ANDROID_NDK_ROOT ANDROID_NDK_HOME)
    if((NOT FURIA_LLVM_ROOT OR NOT FURIA_NDK_ROOT)
       AND NOT _furia_ndk_prebuilt AND NOT "$ENV{${_furia_var}}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{${_furia_var}}" _furia_std_ndk)
        file(GLOB _furia_ndk_prebuilt LIST_DIRECTORIES true "${_furia_std_ndk}/toolchains/llvm/prebuilt/*")
        list(LENGTH _furia_ndk_prebuilt _furia_n)
        if(NOT _furia_n EQUAL 1)
            message(FATAL_ERROR "${_furia_var}: expected one host under "
                    "${_furia_std_ndk}/toolchains/llvm/prebuilt, found: ${_furia_ndk_prebuilt}")
        endif()
    endif()
endforeach()
# Defaults, first of: the stock NDK, then $FURIA_REF / $FURIA_ANDROID.
if(_furia_ndk_prebuilt)
    set(_furia_llvm_default "${_furia_ndk_prebuilt}")
elseif(DEFINED ENV{FURIA_REF})
    set(_furia_llvm_default "$ENV{FURIA_REF}/toolchain/llvm")
else()
    set(_furia_llvm_default "")
endif()
if(_furia_ndk_prebuilt)
    set(_furia_ndk_default "${_furia_ndk_prebuilt}")
elseif(DEFINED ENV{FURIA_ANDROID})
    set(_furia_ndk_default "$ENV{FURIA_ANDROID}/toolchain/android/ndk")
else()
    set(_furia_ndk_default "")
endif()
set(FURIA_LLVM_ROOT "${_furia_llvm_default}" CACHE PATH "LLVM with clang, lld, llvm binutils (used in place)")
set(FURIA_NDK_ROOT "${_furia_ndk_default}" CACHE PATH "NDK pieces: sysroot/, lib/clang/<v>/ (used in place)")
set(ANDROID_API_LEVEL 24 CACHE STRING "Minimum Android API level (minSdkVersion)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES FURIA_LLVM_ROOT FURIA_NDK_ROOT ANDROID_API_LEVEL)

file(TO_CMAKE_PATH "${FURIA_LLVM_ROOT}" FURIA_LLVM_ROOT)
file(TO_CMAKE_PATH "${FURIA_NDK_ROOT}" FURIA_NDK_ROOT)

set(ANDROID TRUE)
set(ANDROID_ABI arm64-v8a)

if(CMAKE_HOST_WIN32)
    set(_furia_exe ".exe")
else()
    set(_furia_exe "")
endif()
set(_furia_bin "${FURIA_LLVM_ROOT}/bin")
if(NOT EXISTS "${_furia_bin}/clang${_furia_exe}")
    message(FATAL_ERROR "no clang in '${_furia_bin}': set ANDROID_NDK_ROOT, FURIA_LLVM_ROOT or FURIA_REF")
endif()
if(NOT ANDROID_API_LEVEL MATCHES "^[0-9]+$"
   OR NOT EXISTS "${FURIA_NDK_ROOT}/sysroot/usr/lib/aarch64-linux-android/${ANDROID_API_LEVEL}/crtbegin_so.o")
    message(FATAL_ERROR "ANDROID_API_LEVEL=${ANDROID_API_LEVEL}: not in '${FURIA_NDK_ROOT}/sysroot' "
            "(set ANDROID_NDK_ROOT, FURIA_NDK_ROOT or FURIA_ANDROID)")
endif()
file(GLOB _furia_ndk_rt LIST_DIRECTORIES true "${FURIA_NDK_ROOT}/lib/clang/*")
list(LENGTH _furia_ndk_rt _furia_n)
if(NOT _furia_n EQUAL 1
   OR NOT EXISTS "${_furia_ndk_rt}/lib/linux/libclang_rt.builtins-aarch64-android.a")
    message(FATAL_ERROR "expected one clang runtime under ${FURIA_NDK_ROOT}/lib/clang, found: ${_furia_ndk_rt}")
endif()

set(_furia_triple "aarch64-linux-android${ANDROID_API_LEVEL}")
set(CMAKE_SYSROOT "${FURIA_NDK_ROOT}/sysroot")
foreach(_furia_lang C CXX ASM)
    set(CMAKE_${_furia_lang}_COMPILER_TARGET "${_furia_triple}")
endforeach()
set(CMAKE_C_COMPILER   "${_furia_bin}/clang${_furia_exe}")
set(CMAKE_CXX_COMPILER "${_furia_bin}/clang++${_furia_exe}")
set(CMAKE_ASM_COMPILER "${_furia_bin}/clang${_furia_exe}")
set(CMAKE_AR      "${_furia_bin}/llvm-ar${_furia_exe}"      CACHE FILEPATH "")
set(CMAKE_RANLIB  "${_furia_bin}/llvm-ranlib${_furia_exe}"  CACHE FILEPATH "")
set(CMAKE_NM      "${_furia_bin}/llvm-nm${_furia_exe}"      CACHE FILEPATH "")
set(CMAKE_STRIP   "${_furia_bin}/llvm-strip${_furia_exe}"   CACHE FILEPATH "")
set(CMAKE_OBJCOPY "${_furia_bin}/llvm-objcopy${_furia_exe}" CACHE FILEPATH "")
set(CMAKE_OBJDUMP "${_furia_bin}/llvm-objdump${_furia_exe}" CACHE FILEPATH "")
set(CMAKE_READELF "${_furia_bin}/llvm-readelf${_furia_exe}" CACHE FILEPATH "")
set(CMAKE_LINKER  "${_furia_bin}/ld.lld${_furia_exe}"       CACHE FILEPATH "")

# The NDK's own defaults that matter here: -DANDROID, PAGE_SIZE not a constant (16 KB
# devices), unwind tables.
set(_furia_cflags "-DANDROID -D__BIONIC_NO_PAGE_SIZE_MACRO -funwind-tables -fsigned-char -ffp-contract=off")
set(CMAKE_C_FLAGS_INIT   "${_furia_cflags}")
set(CMAKE_CXX_FLAGS_INIT "${_furia_cflags}")
set(CMAKE_ASM_FLAGS_INIT "-DANDROID")

# 16 KB pages: segments aligned for 16 KB page devices (Android 15+), whatever this
# device's (4 KB) is.
set(_furia_ldflags "-fuse-ld=lld -resource-dir=${_furia_ndk_rt} -static-libstdc++")
string(APPEND _furia_ldflags " -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1")
set(CMAKE_EXE_LINKER_FLAGS_INIT    "${_furia_ldflags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_furia_ldflags} -Wl,--no-undefined")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_furia_ldflags} -Wl,--no-undefined")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
