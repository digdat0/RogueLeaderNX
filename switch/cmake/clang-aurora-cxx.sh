#!/bin/sh
# RL-NX (Stage173): compiles the graphics library (Aurora, switch/deko). CMake calls "clang-aurora-cxx.sh <devkitA64 g++> <args>".
# With RL_NX_INSTR_PGO it goes to Clang, which reads the counts the PC test program recorded; without it GCC runs as before.
# Clang reads thread-locals through tpidr_el0: every thread that runs this code is a pthread, set up in clang_tls_switch.c.
[ -n "${RL_NX_INSTR_PGO:-}" ] || exec "$@"
exec "$(dirname "$0")/clang-game-cxx.sh" "$@" -ffixed-x18
