# Stage 143 compiler inputs

Use the [4846 build procedure](../4846/README.md) with both input paths changed to this folder. Rebuild all guest objects after changing the sample profile. The compiler inputs stay on the host.

The hardware source was build 4858, ELF ID `8434ce46483bc742d47d736188f0c6f644afef4c`, logs `12192026-083908`. Role 0 samples came from parts 005-007, 011, 018-024 and 031-032. Each selected interval had at least 26 action windows with 1,000 or more Aurora draws. The partial, loading-heavy and stalled parts were excluded.

Map sampled PCs through the matching ELF using the runtime anchor and `rl_nx_prof_anchor`. Use offsets from each generated function's entry line within the same code file. Merge those 51,738 samples in 1,475 generated functions with the 4846 sample profile using LLVM profdata. The linker order promotes the 350 most frequently sampled eligible symbols before the remaining unique 4846 entries. This measured where the main thread spent time, including waits. It does not measure GPU time or predict a frame rate.

To reproduce both files from the original session on Windows, run this command from the repository root. The recreated files were compared byte for byte with the inputs used for Stage 143.

```powershell
python switch/tools/rebuild_profile_4858.py "E:/ROGUELEADER-NXLOGS/LOGS 12192026-083908" build-switch/tmp/stage142/RL-NX-stage142-console.elf build-switch/tmp/stage143/recheck
```
