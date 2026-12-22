#!/bin/sh
# ar wrapper for devkitPro's msys2: a Windows program's command line is limited to 32 KB, and Dawn's
# monolithic archive lists thousands of objects. Write the arguments to a response file (Windows
# paths, since msys does not convert paths inside it) and call gcc-ar with @file.
# RL-NX (Stage160/161): When RL_NX_THINLTO=1, merge libruntime.a bitcode (excluding naked-asm sjlj.o/threads.o)
# together with all 96 code_*.o into ONE relocatable Clang ThinLTO pass (ld.lld -r) for libgame.a so Clang
# can inline hot HLEs/FIFO fast-paths across game <-> runtime while preserving devkitA64 GNU ld & order.txt.
if [ "${RL_NX_THINLTO:-0}" = "1" ]; then
  case "$2" in
    *libruntime.a)
      ar_flags="$1"
      out_a="$2"
      shift 2
      rt_lto_rsp="$(dirname "$out_a")/runtime_lto.rsp"
      rt_native_rsp="$(mktemp)"
      : > "$rt_lto_rsp"
      printf '%s\n%s\n' "$ar_flags" "$(cygpath -m "$out_a")" > "$rt_native_rsp"
      for a in "$@"; do
        case "$a" in
          *sjlj.o|*threads.o|*disc_image.o)
            case "$a" in
              /*) printf '%s\n' "$(cygpath -m "$a")" >> "$rt_native_rsp" ;;
              *)  printf '%s\n' "$a" >> "$rt_native_rsp" ;;
            esac
            ;;
          *)
            case "$a" in
              /*) printf '%s\n' "$(cygpath -m "$a")" >> "$rt_lto_rsp" ;;
              *)  printf '%s\n' "$a" >> "$rt_lto_rsp" ;;
            esac
            ;;
        esac
      done
      rm -f "$out_a"
      /opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc-ar "@$(cygpath -m "$rt_native_rsp")"
      rc=$?
      rm -f "$rt_native_rsp"
      exit $rc
      ;;
    *libgame.a)
      LLD="${RL_NX_LLD:-C:/Program Files/LLVM/bin/ld.lld.exe}"
      ar_flags="$1"
      out_a="$2"
      shift 2
      lto_rsp="$(mktemp)"
      for a in "$@"; do
        case "$a" in
          /*) printf '%s\n' "$(cygpath -m "$a")" ;;
          *)  printf '%s\n' "$a" ;;
        esac
      done > "$lto_rsp"
      rt_lto_rsp="$(dirname "$out_a")/runtime_lto.rsp"
      if [ -f "$rt_lto_rsp" ]; then
        cat "$rt_lto_rsp" >> "$lto_rsp"
      fi
      out_o="${out_a%.a}_thinlto.o"
      if [ -n "${RL_NX_SAMPLE_PGO:-}" ] && [ -f "$RL_NX_SAMPLE_PGO" ]; then
        "$LLD" -r -m aarch64elf --thinlto-jobs=8 --lto-O3 \
          "--lto-sample-profile=$(cygpath -m "$RL_NX_SAMPLE_PGO")" \
          -mllvm -mcpu=cortex-a57 -mllvm -function-sections=true -mllvm -data-sections=true \
          -o "$(cygpath -m "$out_o")" "@$(cygpath -m "$lto_rsp")"
      else
        "$LLD" -r -m aarch64elf --thinlto-jobs=8 --lto-O3 \
          -mllvm -mcpu=cortex-a57 -mllvm -function-sections=true -mllvm -data-sections=true \
          -o "$(cygpath -m "$out_o")" "@$(cygpath -m "$lto_rsp")"
      fi
      rc=$?
      rm -f "$lto_rsp"
      if [ "$rc" -ne 0 ]; then exit $rc; fi
      rm -f "$out_a"
      /opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc-ar "$ar_flags" "$(cygpath -m "$out_a")" "$(cygpath -m "$out_o")"
      exit $?
      ;;
  esac
fi
rsp="$(mktemp)"
for a in "$@"; do
  case "$a" in
    /*) printf '%s\n' "$(cygpath -m "$a")" ;;
    *)  printf '%s\n' "$a" ;;
  esac
done > "$rsp"
/opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc-ar "@$(cygpath -m "$rsp")"
rc=$?
rm -f "$rsp"
exit $rc
