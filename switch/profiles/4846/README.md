# Build 4846 compiler inputs

These inputs preserve the optimization settings of the Stage 137 hardware baseline. The sample profile contains aggregate symbol and line counts. The linker script orders hot sections. Neither file belongs on the SD card.

After generating the game sources with the release hooks, FASTMEM and REGCALL, run from the repository root in Git Bash.

```bash
export RL_NX_DEKO=1 RL_NX_FASTMEM=1 RL_NX_FASTMEM_PROBE=0
export RL_NX_SAMPLE_PGO="$(cygpath -am switch/profiles/4846/combined.prof)"
export RL_NX_SECTION_ORDER="$(cygpath -am switch/profiles/4846/order.txt)"
bash switch/build.sh 7
```

Use a clean compilation when changing profiles. Ninja may reuse old objects when only environment variables change. Keep the same environment for a resumed build.
