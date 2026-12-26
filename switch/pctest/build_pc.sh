#!/bin/sh
# RL-NX (Stage173): configures (first time) and builds the PC test program in build-switch/${PCDIR:-pc}. args: ninja arguments
# PCFLAGS: more compile options (PCLINK: linker, PCOPT: -O2) for that folder (set when it is configured), e.g. -fprofile-instr-generate
cd "$(dirname "$0")/../.." || exit 1
VS="C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake"
D=${PCDIR:-pc}; L="C:/Program Files/LLVM/bin"; T="--target=x86_64-w64-windows-gnu --sysroot=C:/msys64/ucrt64"
[ -f build-switch/$D/implib/SDL3.lib ] || py -3 -I switch/pctest/make_implibs.py build-switch/$D/implib || exit 1
[ -f build-switch/$D/build.ninja ] || "$VS/CMake/bin/cmake.exe" -S switch/pctest -B "build-switch/$D" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_MAKE_PROGRAM=$VS/Ninja/ninja.exe" "-DCMAKE_C_COMPILER=$L/clang.exe" "-DCMAKE_CXX_COMPILER=$L/clang++.exe" "-DCMAKE_AR=$L/llvm-ar.exe" "-DCMAKE_RANLIB=$L/llvm-ranlib.exe" \
  "-DCMAKE_C_FLAGS=$T" "-DCMAKE_CXX_FLAGS=$T" "-DPCFLAGS=$PCFLAGS" "-DPCOPT=$PCOPT" "-DGENDIR=$GENDIR" "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld $PCLINK" || exit 1
[ "$1" = configure ] && exit 0
exec "$VS/Ninja/ninja.exe" -C "build-switch/$D" "$@"
