# Sustained 60 FPS on stock Switch hardware

Newest: **Stage 184 (4983, repeated scattered objects reuse the pass of the one before; flown 2026-12-24: Yavin 54.7 -> 56.8 FPS, 52.5 at 14-16k draws; Hoth 58.0 -> 59.0; profile now flat, next gain needs work moved off Core 1)**. Before it: **Stage 183 (4982, trail shapes kept between frames + scattered objects native, flown 2026-12-24: Yavin 52.2 -> 54.7 FPS, Hoth 58.0 unchanged)**. Before it: Stage 182 (4981, level-file repair, no speed change intended, flown, loads clean). Speed: **Stage 181 (4980, ship trails + collision tree + GX senders for Yavin; flown 2026-12-24: Yavin 45.8 -> 52.2 FPS, Kothlis 59.9, Hoth 58.0; details at the top of AGENTS.md).** Before it: **Stage 180 (4979, swaying ground + wider build profile; flown, `LOGS 12232026-213523`): Kothlis 56.2 -> 59.7 FPS, Yavin 40.7 -> 45.8, Academy 59.8. Hoth unchanged (58.5). Next: the ship trails in Yavin (item 0 below).** Stage 178 (4977, menu stick and shaders only; installed, not flown). **Next target, after 1.0.0 is released (user): Revenge on Yavin**, 40.7 FPS average, 23-30 at 13,000-19,000 draws (4976, `LOGS 12232026-193849`); Kothlis 56.2, Strike at the Core 55.6, all other missions 58.9-59.9. Stage 177 (4976, fixes only: flashing ground, two crashes; flown, both confirmed). Stage 176 (4974) was played through all levels on 2026-12-23 (`LOGS 12232026-180026`): about 58-60 FPS in most levels, 38-46 in Kothlis and 47-51 in Revenge on Yavin with the terrain fault present, so measure those two again. Stage 175 (4973), flown 2026-12-23 (`LOGS 12232026-143804`, Hoth 58.8 FPS average, 51.0 at 14k+ draws in heavier fights). Best comparison flight: Stage 174 (4964, `LOGS 12232026-112112`, 59.4 average, 56.7 at 14k+). Tables in AGENTS.md. Stage 176 (version 1.0.0) adds options and the wide default, no performance work. Older releases were removed from GitHub by the user. Last measured on hardware: `4973`. [AGENTS.md](AGENTS.md) covers build inputs, rollback and release procedures.

**Standard to optimize for (user, 2026-12-22): 1280x720 wide with HD textures on**, stock handheld clocks. Measure, compare and accept every build in that mode; other resolutions only need to keep working.

Stage 193 (build 4999, flown; released in 1.0.4) fixes a hang and the clock; no speed change intended. **Wrong assumption, found 2026-12-31: the read-pointer reads that now wait happen about once a frame and cost 1.4-5 ms (see Stage 196 in AGENTS.md); fixed in Stage 197, build 5003, flown (Hoth 58.9 FPS), released in 1.0.5.** Details: AGENTS.md.

## Stage 191: 1920x1080 wide as a test choice (build 4993, flown docked)

For docked play; the 1280x720 wide target does not change. The question it answers: does the GPU hold 60 at 2.25 times the pixels with the docked clock? Estimate about 14.5 ms typical and 18.5 ms in heavy scenes. Fly the same mission docked at both sizes. Details: AGENTS.md, Stage 191.

Answer (4993 flown docked): almost. Hoth 59.1, Death Star 59.2, Yavin 58.4 FPS at 1080p; the GPU takes 13-14 ms on average and goes over 16.7 ms in 2-10% of the sampled frames. Stage 192 (build 4994) makes it the DOCKED row and lets the game notice docking.

## Yavin at 14k+ draws: the big step (proposal, 2026-12-24, nothing built)

Heavy Yavin on 4983 (14-16k draws, 103 s, 52.5 FPS): Core 0 13.5 ms, **Core 1 19.1 (100% busy, no waiting)**, Core 2 14.2. 16k+: 15.6 / 20.1 / 16.1. The slow frames in the profile (464, 21.3 ms) have no hot spot: about 45% of the average frame's work is recompiled functions, each under 0.3 ms. So single natives are finished; a step must take a whole kind of work.

Frame phases (PC call tree, `stage184/phase.py`, scaled to 21 ms, part of the drawing has no caller recorded): update all objects `7FC0C994` 3.8, draw all objects `7FC0CC64` 3.3 + about 4 of the unattached model code, terrain 2.4, scattered objects 1.05. Models in the mission (PC counters, one short flight): about 40 a frame with 200-230 submeshes, 55-60% of them the same submesh and material as earlier in the frame, and repeats are 53-59% of model time.

- **A. Decompiled functions instead of recompiled ones.** Red Two 1.7.0 (2026-12-24) has `decomp/`: C++ for 99.87% of the game, checked per function, and `tools/decomp.py`, which turns clang's IR into functions with our `f_XXXXXXXX(Ctx&)` interface. Locals leave the guest stack, in all functions at once. **No speed figure exists**; measure on the PC first. Our natives and hooks stay. Risks: paired singles written as plain floats (last bits), our REGCALL interface, exact PGO again. Licence: `decomp/` is not under Red Two's MIT licence, so never commit it here; take it as a build input.
- **B. Draw objects on a second core.** The draw loop runs after the update loop. The decompiled source shows what it writes. Cores 0 and 2 have 2.5-3 ms each to spare at 14-16k, almost none at 16k+. What memory drawing shares is not measured (the counter for it never ran).
- **C. Repeated submeshes as one packet**, as the tile packets did for Hoth: less work on all three cores, needed for 16k+.

Order: A as a PC trial; then B and C together with it in one Switch build.

## Revenge on Yavin: findings (2026-12-23; item 1 built in Stage 180 and flown)

The game thread (Core 1) is the only limit: 31.0 ms a frame at 14k-16k draws (Hoth 17.8, Kothlis 18.6), Core 0 13.3, Core 2 15.6 (`LOGS 12232026-180026` + `12232026-193849`, wide + HD, stock handheld). Scripts: `build-switch/tmp/stage180/` (`yav.py`, `ref.py`, `miss.py`).

0. (Built in Stage 181, not flown yet.) **Ship trails, 7FC7B278: 4.6 ms a frame, the largest single item** (profile of 4979, `LOGS 12232026-214603` parts 3-7, 6,142 frames, main thread 24.3 ms). Found only on the console: on the PC it is 1.2% of the game thread, on the Switch 12.6% by itself (3.06 ms) plus 7FC90D24 (normalize, 0.85) and gxGatherBurst (0.42). 2.2-4.1 ms by part, 0 in Hoth. It walks a ring of 28-byte points (+E0 ring, +E8 count, +EC size, +10C/+110 cursor; point: position, direction, +18 fade), makes two crossed ribbons a segment (two cross products, 2-4 normalizes) and writes one 10-vertex strip (14 bytes a vertex) with 40 single FIFO writes. The translated function is 34.9 KB and passes every value through the guest stack, 8-byte stores read back as 4 bytes. Plan: a native loop with the values in registers and each strip appended in one piece; same bytes, checked with a PC verify mode. Expected 3 ms or so, an estimate.
   Same profile, main thread by area: collision 3.25 ms (7FCA522C, 7FCA8BD0, quadtree, boxes), GX commands 3.1, terrain 1.1, scattered objects' own loop 0.77 (its draws are counted under GX and other), waiting 0.7, the rest 10.8 with no function above 0.8. Scripts: `share.py`, `hot.py` in `build-switch/tmp/stage180/`.
1. **Swaying ground is not built by our row builder.** `hle_HeightTerrainRow173` knows one set of vertex functions (7FCC23F0/3494/37DC, 7FCC233C/33C4). The game has a second set for ground that moves (7FCC28F0/3D88/4748, 7FCC26A8/3BC4): height and normal from a wave table (three pointers at 7FDF5ED4, phase 7FDF61D0, scale 7FDF61D8), same 11-byte vertex. Every such build is refused (`[pm-173t] refused`), after a wasted recording pass, and the game thread builds it all. Refused builds: Yavin 12,167 of 21,270, Kothlis 10,298 of 10,320, Academy 5,463 of 6,875, all others 0. Core 1 refused against built, same draws: 28.5/22.4 ms (12k-14k), 34.6/26.3 (14k-16k), 35.9/29.9 (16k+); a fit over all Yavin seconds gives 4.7 ms. Different scenes, so 5-8 ms is an estimate. Fix: the second set in `buildRow`, wave table and phase copied into Env, rows finished before the table or phase changes, checked with `R2_TERRAIN_VERIFY=1` and `=2`.
   **Built in Stage 180.** PC comparison: 5% of the game thread in Yavin (10.79 -> 10.22 ms), but the console gained more: Core 1 32.0 -> 25.0 ms at 14k-16k draws, 27.6 -> 25.8 at 12k-14k, 33.7 -> 30.7 at 16k+ (with the wider build profile in the same build).
2. **Scattered objects, 7FCA3DC4** (from 7FCA2EC4; 0 in Hoth): 28-byte records, culled, faded and drawn one by one through 7FC12164/7FD276CC. 17% of the game thread in the PC run (about 4-5 ms on the console by proportion, not measured); 0.4 of it is the loop itself, 0.6 the draws.
3. **Collision 7FCA522C** (through 7FCA2FAC from the quadtree; 0 in Hoth): 4-10% of the game thread in the PC run. What it tests against was not proven.
4. The rest is the ordinary model path with about twice Hoth's models a frame (700 against 351).

PC route that reaches Yavin: `DIR=UP DOWNS=0 AFTER="UP RIGHT" lvl.sh <name> 105 9`. A PC-only log line in `hle_terrain_build.cpp` (Stage180) gives the refusal reasons.

## Paused (user, 2026-12-23): what to do when performance work resumes

Build `4973` is flown and installed: Hoth 58.8 FPS average, solid to 12k draws, 51.0 at 14k+ (table in AGENTS.md). Core 2 is now the first limit in the heaviest fights (about 20 ms per frame; the budget is 16.7), Core 1 second (18.5), Core 0 has room.

1. Find out whether 14k+ got slower or the fights were just heavier: fly `4964` and `4973` in the same kind of scene.
2. Take work off Core 2 (translator and render worker share it with sound): move render recording or part of the translation to Core 0, which now has about 2-4 ms free. This also shortens the `dr_cpread` waits.
3. Fewer unmerged draws in big fights (up to 3,000 of 17,000), then retained models and materials (plan B in docs/ARCHITECTURE-60FPS.md).
4. Mission 1, never measured properly in wide + HD. Single stops of 60-110 ms remain in Hoth (cause unknown, not regular any more).
5. Checks left: Restart from the menu, emulator run of Hoth and Death Star with the new build (ask the user first), oracle gate for Stages 169-175, regression test for the packet head texture, position matrices at rows 9/11, profile into `switch/profiles/175/`.

## Stage 175 (flown 2026-12-23)

Build `4973`: about 1.5 ms less Core 0 and 2 ms less Core 2 per heavy Hoth frame expected from PC runs, the 30 s SD-write stop removed, terrain picture faults fixed (AGENTS.md). Next flight: compare with `4964` (59.4 FPS average, 56.7 at 14k+ draws), read `[pm-175]`. If 14k+ draws stay under 60: move work to Core 2, then retained models and materials (plan B in docs/ARCHITECTURE-60FPS.md).

## Stage 174 (flown 2026-12-23)

Heavy Hoth on `4962` (profile part 7, 19.6 ms per frame with the profiler on): the game thread lost about 2.3 ms to terrain rows it should not build (1.4) and to sleeping for them (0.9). Fixed, together with 2 MiB pages for program and game memory (gain unknown until a flight) and the slow start. Details: AGENTS.md, Stage 174. Next targets after the flight: mission 1 (Core 1 and Core 0 render recording), then retained models and materials (plan B in docs/ARCHITECTURE-60FPS.md).

## Stage 173 architecture work (started 2026-12-22)

Plan, numbers and expected savings: [docs/ARCHITECTURE-60FPS.md](docs/ARCHITECTURE-60FPS.md). Developed on the PC only (`switch/pctest`: the console's own code paths on Windows, never shipped); console numbers are estimates until a flight.

## Stage 171 build 4955 flight (2026-12-22, `LOGS 12222026-214233`)

Menu X-wing and HUD confirmed fixed by the user. Images steady at 315 MiB, 0 fallback binds in the mission. **Two crashes in Hoth (about 447 s and 380 s), both a GPU page fault, not memory.**

- Fault addresses `0x60A4F0000` and `0x60A3DC000`. Minus the shared storage buffer (`0x50C4F0000`) = `0xFE000000` and `0xFDEEC000` = word index `0x3F800000` (float 1.0) and about `0x3F7BB000` (0.98). A shader used a float as a word index into `abuf`. The matrix pool (`pool_mtx`, Stages 148/156) is the main suspect; `fog_range_base` also indexes by word. The same kind of fault was seen with 4898 and 4900.
- **Who wrote the float is not known.** Read and found sound: batch flush before every merge path, uniform layout keys, binding cache, shader cache invalidation after copies.
- `Buffer::prepare_map` reuses staging memory after a 2 ms wait even if the GPU still reads it. A real hazard, but not supported as the cause: frame fence waits were at most 0.02 ms in both sessions.
- Proposed fix: bound the index in the shader (needs a new shader bundle), log the bad draw, never reuse busy staging memory.

Unprofiled, 1280x720 wide + HD: 8-10k draws 56.6 FPS, 10-12k 51.7 (C0/C1/C2 17.0/18.6/14.2 ms), 12k+ 46.4 (18.6/19.0/16.3). Same as 4949. The game thread's drains for a CP register read (`dr_cpread`) cost 1.05 ms a frame above 10k draws (4.28 with the profiler on), about 7.5 ms each time.

## Stage 171 build 4955 (flown 2026-12-22)

**Crash of 4949** (title screen, cycling resolutions, 115 s): `dkMemBlockCreate` had no room for another 32 MiB image block. Image heap 3 to 24 blocks between 37 and 73 s. Three holders, found with a list of live images:

1. `s_genPinnedRefs` kept every new texture, so every video frame, until the bind generation changed.
2. Passes with a custom draw fall back to WebGPU. Their bind groups went into the shared cache for 240-360 frames and own their textures. The wide menus have such passes (up to about 50 fallback binds a frame).
3. The menu seam blend (wide modes only) took a full-screen copy each time, about 20 a frame in two pools, never released: 157 MiB at 1280x720.

Ryujinx, 1280x720 wide, HD on, intro to SELECT GAME: 111 MiB of images alive with 4954, 256-372 MiB with the first two or fewer fixed. Also: if a 32 MiB block does not fit, a smaller one is used and the texture cache is emptied. `test_stage171.py` covers the pin rule, the block sizes and the three regressions.

**Wide fixes.** The fast draw paths skipped the call that ends Aurora's 2D mode, so after the reticle the HUD frames stayed stretched (hardware check needed). They also skipped the matrix copy that the X-wing mirroring reads.

**Not explained by a measurement:** none of this is expected to change mission FPS.

**Next targets for 1280x720 wide + HD:** Hoth at 10k+ draws, where Core 1 (18-20 ms) and Core 0 (17-20 ms) both exceed 16.7 ms; then GPU peaks (18.7 ms at 2,600+ Aurora draws).

## Stage 170 build 4949 (flown 2026-12-22, `LOGS 12222026-152725`)

| Hoth, HD on, stock handheld | FPS | Seconds under 50 | Core 0 / 1 / 2 ms |
|---|---|---|---|
| 1280x720 wide, 4k-8k draws | 59.0 | 2 of 99 | |
| 1280x720 wide, 8k-10k | 55.5 | 5 of 94 | 14.5 / 17.3 / 12.8 |
| 1280x720 wide, 10k-12k | 51.9 | 32 of 90 | 16.8 / 18.0 / 14.4 |
| 1280x720 wide, 12k+ | 44.8 | 66 of 74 | 19.6 / 20.3 / 17.0 |
| 960x720, 8k-10k | 57.6 | 1 of 37 | 13.8 / 16.4 / 13.3 |
| 960x720, 10k-12k | 55.8 | 0 of 19 | 15.6 / 17.6 / 14.9 |

GPU span at 1280x720: mean 12.2, highest 15.7 ms at 1,800-2,600 Aurora draws; mean 14.3, highest 18.7 ms at 2,600+ (960x720: 11.9 and 12.7). Fence waits about 0, so the CPU is the limit. One crash (above). The notes below were written before the flight.


- **Video memory (fix not proven).** Each new video frame went into the 128 MiB content cache (`s_contentCache`) as if it were a normal texture. In Ryujinx with the old caching (probe 4944) the title movie took the image heap from 4 to 9 blocks of 32 MiB in about 10 s. That explains part of the hardware growth, not all of it. Now a texture whose contents just changed goes into its own 24 MiB cache and leaves after 4 idle frames. `R2_VIDEO_CACHE=0` gives the old caching. The A/B on 4948 did not run: the PC was compiling another project.
- **Every flight now logs who holds texture memory**, every 1,800 frames: `texture memory MiB: content, video, copies, objects, HD`. Read it with `heap never used` and the image heap line after a long briefing and a second mission load.
- **HUD textures:** the three pack files whose size is not a multiple of 4 (listed under Stage 169) are accepted on the Switch. Not seen on screen yet.
- **RESOLUTION row:** options in AGENTS.md. Expected cost, not measured: 1280x720 has 1.33 times the pixels of 960x720 (about 19.8 ms if the 14.9 ms worst GPU sample scaled fully, against 16.7), and the wider view adds CPU work, which already limits Hoth.
- **Flight wanted:** a long briefing video, a second mission load, Hoth at 960x720 and at 1280x720 wide.

## Stage 169 build 4945 (flown 2026-12-22)

Changes: (1) the FASTMEM fault path returns to the game in user mode through x18, with no system call once the thread's registers are loaded (`-ffixed-x18` on game, runtime and rl_entry; proof: `switch/tools/check_x18_169.py`, simulation: `test_fault168.py`). (2) HD texture cache: budget 192 MiB, hard cap 288 MiB, textures in use are never unloaded (`test_hdcache169.py`). (3) Render size 960x720 (`R2_RENDER_HEIGHT=480` in settings.cfg gives 640x480 back). (4) PERF LOG alone samples whole GPU passes, one frame in 120.

**Hardware (`LOGS 12222026-124820`, stock handheld, HD on, profiler off, 821 s):** Death Star, all of Hoth, start of mission 1. No crash; 16,146 faults, no `VECTOR LOST`.

| Matched seconds, 4942 to 4945 | Frame ms | Core 0 | Core 1 | Core 2 | record |
|---|---|---|---|---|---|
| Hoth, all | +0.21 (+0.12..+0.29) | +0.07 | +0.51 (+0.23..+0.82) | +0.25 | +0.69 |
| Hoth, 10k+ draws | +0.52 (+0.16..+0.89) | +0.19 | +0.46 (-0.21..+1.17) | +0.50 | +1.46 |
| Death Star | -0.02 (-0.08..+0.03) | -0.07 | +0.23 | +0.27 | +0.14 |

- **FPS:** Death Star 59.77. Hoth 57.74, 5.2% of seconds under 50. Hoth at 12k+ draws 48.70 (18 s) against 51.02 on 4942 HD.
- **The GPU fits at 960x720.** Span from first pass to present in action: mean 10.5 ms at 1,800-2,600 Aurora draws, 11.6 ms at 2,600+, highest of 220 samples 14.9 ms; frame fence wait 0.00 ms. The slow seconds are CPU time (Core 0 and Core 1 about 19 ms at 12k+ draws).
- **The CPU cost of about 0.2-0.5 ms in Hoth is not explained.** Candidates: the GPU taking more memory bandwidth from the CPU, or the lost register. One flight of the same NRO with `R2_RENDER_HEIGHT=480` separates them.
- **Memory nearly ran out.** `heap never used` fell to 33 MiB after the first briefing and 1 MiB at the last level load (4942: 399 MiB). Free memory inside the heap was still 314 MiB, but image blocks need 32 MiB in one piece. The jumps coincide with full-screen video: 1,260 MiB of video textures uploaded in 23 s, image heap up to 598 MiB at the end. An earlier version of this note blamed `ObjectCacheIdleFrames`; that was wrong. See Stage 170.
- **HD cache:** reached the 192 MiB budget (Death Star, then Hoth), 19 textures unloaded, 0 refused. Switching HD off and on frees and reloads it.
- **Pack:** three DXT files are not a multiple of 4 pixels, so Aurora refuses them and the original shows: HUD `tex1_36x36_af379e2763e1423a_6` (90x90), `tex1_42x42_e89c7614c3220a6f_1` (105x105), `tex1_369x369_c0b2e0c653499479_0` (738x738).

## Stage 168 build 4942 (flown 2026-12-22)

**Hardware (`LOGS 12222026-112121`, profiler and GPU timing off, stock handheld):** Death Star, Death Star HD, Hoth, Hoth HD in one 789 s session. No crash. Action seconds, matched by 750 GX x 250 Aurora draws, 95% bootstrap range of one-second samples (live routes, so the ranges are optimistic):

| Change | Frame ms | Core 0 | Core 1 | gx_bridge | render |
|---|---|---|---|---|---|
| Hoth 4938 to 4942, all | +0.05 (-0.05..+0.16) | -0.15 (-0.25..-0.04) | +0.29 (-0.07..+0.65) | +0.29 (+0.19..+0.38) | -0.20 (-0.25..-0.16) |
| Hoth 4938 to 4942 (both runs), 10k+ draws | +0.04 (-0.22..+0.36) | -0.34 (-0.49..-0.16) | +0.38 (-0.30..+1.11) | +0.34 (+0.23..+0.47) | -0.29 (-0.35..-0.23) |
| Hoth regular to HD | -0.01 (-0.13..+0.11) | -0.07 | +0.06 | -0.03 | +0.02 |
| Death Star regular to HD | +0.03 (-0.06..+0.11) | +0.03 | -0.14 | 0.00 | +0.03 |

- **Stage 168 speed: no measurable frame gain.** Core 0 fell about as much as expected at the low end. The bridge took on about the same amount (Core 2). The Core 1 prefetches show no gain. Whole Hoth flights: 57.97 FPS regular, 57.76 HD, 58.58 on 4938 (lighter mix of scenes). 12k+ draws: 51.76, 51.02 and 50.83.
- **HD textures cost no measurable FPS.** `mods/hd` registers 1,175 textures; Hoth HD ended with 398 loads, 233 MiB. The dk image heap rose from about 170 to 280-309 MB. Turning HD on in the menu stalls for about 0.5 s in total. The replacement cache limit is 4 GiB (`kReplacementCacheBudgetBytes`), so in practice nothing is evicted; a long HD session through many missions is untested.
- **The picture is rendered at 640x480** (`Using framebuffer size 640x480 scale 1`) and resampled to 1280x720, which limits what HD textures can show. Aurora has `set_frame_buffer_scale`; the Switch build never calls it. GPU spans at 640x480 without HD averaged 8.8 ms at 2,600+ draws (Stage 134). Frame fence waits are 0.00-0.08 ms. 960x720 has 2.25 times the pixels: measure the GPU before promising it.
- **Crash evidence: `VECTOR LOST` fired once in 21,764 faults** (36.7 s, `f_7FC23A9C`, a one-byte store). q0-q7, q16 and q17 differed after the return into the trampoline. The saved q0/q1 hold the function's own guest r18-r21 in both byte orders, so the saved copy was right and the repair kept it. The values seen instead look like another thread's. Only caller-saved registers differed, and the crash register s2 is one of them. Likely cause, not proven: `svcReturnFromException` is an SVC, and a thread switch inside an SVC does not keep caller-saved vector registers.
- **Remaining hole:** the last return to the game is the same SVC and cannot be checked, so a similar loss there (order of 1 in 20,000 faults) would go unseen. The two reads at the known crash site no longer fault. Fix candidate: reserve x18 (`-ffixed-x18`) in all code that can fault, and leave the trampoline in user mode with `br x18`, without a second exception.

- **Crash fix (`lr=80019280`, level start):** the two macro reads in `f_80017CC0` that fault just before the crash (`80017F94`, `80017FA0`) are now checked reads and cannot fault. The fault path saves q0-q31 inside the exception, compares them on both sides of the slow handler, restores a lost value and logs `VECTOR LOST`. What overwrote the register is still not proven; a loss after the last return would not be seen.
- **Core 0, z-freeze reference:** the bridge marks a draw or grid whose reference triangle a later triangle draw replaces before a BP 0 write with bit 19. Core 0 skips the copy. Ryujinx attract demo, console settings: 1,110,419 of 1,434,238 skipped (77%).
- **Core 0, NBT:** the raw bytes are kept and converted only for a shader that reads them (0 of 254,396 in the demo).
- **Core 1:** prefetches for the next live object and its handle tables, the object behind a handle, the next bone and the next terrain tile. The tile sort moves 8-byte keys instead of 32-byte records.
- **Flags:** Aurora and the deko backend at `-O3 -fno-semantic-interposition`. Safe while no function there is defined twice: `switch/tools/check_duplicates168.py`.
- **New counter `[pm-168]`:** in the demo 50% of BP writes, 60% of XF registers and 72% of CP writes reach Core 0 without changing anything. Candidate for the next stage: drop them on the bridge, keeping BP masks, BP 0x66 and invalidation side effects.
- **Not done:** the stalls inside the generated main loop `7FC0099C` and the other generated functions; they need recompiler support.
- **Checks:** host tests 145, 167, 168, tiles168, fault168, collision167 and perf report pass. Ryujinx oracle 4940 with console settings: 390 comparisons of the hot natives, 0 mismatches (against the interpreter and against the translated originals, hot natives enabled=1); sweep 300 passed, 0 failed, 21 skipped; scripted mission flight 55 passed, 5 mismatches, all in 7FCA8114 (Stage 165, unchanged in Stage 168): r3 agrees, only volatile registers and one 64 KiB chunk that holds the stack differ, consistent with its early miss exit skipping scratch writes, and test_collision167 passes (3,000,000 calls, 0 differ, 0 stray bytes). Never reached in Ryujinx: 7FCB34EC, 7FC836DC, 7FCBED90, 7FCC068C; [pm-156] stayed 0, so the terrain tile change is covered by test_tiles168 and the hardware flight only. Host tests 138, 139 (bridge, grid, tile), 140, 142, 143, 144 and 146 fail, and fail the same way on commit `28fa098`. The fault path itself is covered by the host simulation only.
- **Expected, not measured:** Core 0 0.3-0.6 ms, Core 1 up to 0.4-0.8 ms less what 4938 already took. 60 FPS at 12k+ draws is not expected from this build.
- **Test:** one normal Hoth session, profiler off, PERF LOG on. Compare with `4938` (`LOGS 12222026-084642`) by draw band; read `[pm-168]` and search for `VECTOR LOST`.

## Stage 167 build 4938 (v0.2.6, flown 2026-12-22)

- **Removed from Stage 166:** the 25 us Core 2 worker spin (about 0.9 ms/frame on Core 2) and the Core 2 reverb split (+0.166 ms on Core 2 for -0.024 ms on Core 1).
- **Game thread:** prefetches in the model, submesh and live-object walks; array base and stride sent as one append; the interpreter reads its two mode flags once per run. Terrain tiles are offloaded only from 24,576 bytes and shadow rows only from 1,024 output bytes, with Core 1 keeping 60%.
- **FIFO thread:** array uploads remember the size really used, not the 1.5x growth (host test: 578,048 to 384,512 B); reference triangles that the next draw overwrites are not copied (4,754 of 71,555 in the host test); the PERF LOG candidate lookup is compiled out (about 0.15 ms/frame).
- **Fixed:** return addresses in the billboard native; LR slot, r4 and f2 in the direct entry of `7FCAC880`. Neither is a known gameplay fault.
- **Build trap:** `RL_NX_THINLTO=1` was missing from the generated build command, so a build could silently lose ThinLTO (game code 9.7 to 7.9 MB, NRO 26.6 to 24.8 MB). `switch/build.sh` now passes it on. Ninja does not rebuild when it changes: delete the game objects and check that `build-switch/libgame_thinlto.o` is new.
- **Not done:** a native version of the interpreted routine at `806AE784`. These are separate PowerPC programs, one per animation clip.
- **Checks:** Host tests 145, 167, collision167 and perf report pass. Ryujinx oracle (4934, 4939): sweep 299 passed, 1 failed (`8000538C`, CA flag, known before), 22 skipped; the fault run is caught every time. The natives of Stages 160-166 that the attract demo reaches: 125 comparisons with the translated original match and 3 differ, all `7FCAC880`, since fixed (the interpreter as reference gave 97 and 22). In a scripted Death Star flight the fixed `7FCAC880` matches the interpreter 8 of 8; against the translated original 3 of 8 differ, only in the rounding of f2, a dead scratch register. Box collision `7FCA8114` differed there 7 of 7, only in r4, f1, f2 and the LR save word, all dead on return in its eight callers; `test_collision167.py` compares it with the original on 3,000,000 random calls, 1,302,132 of them hits: 0 differences. NOT verified by the oracle, because no emulator run reaches them: terrain height `7FCB34EC`, billboard `7FC836DC`, terrain and shadow `7FCBED90` and `7FCC068C`; inflate `7FD5D6B0` is skipped (it needs the pager). Probe build 4937 ran 240 s in Ryujinx without a fatal line. The oracle-only probe changes made after 4938 compile to nothing in release builds. Two emulator runs ended in the disc error screen; both times another compile had starved the emulator to 0.5-7 FPS and the game's 10 s disc timeout ran out. Four runs on a quiet PC, up to 688 s, did not.
- **Hardware (`LOGS 12222026-084642`, profiler off):** two sessions. The first crashed at 138.6 s on a Hoth start (below); the second ran 662 s through Hoth and mission 1 with 0 audio drops and no errors. Hoth, compared with unprofiled `4929` (`LOGS 12212026-181730`) by GX draws:

| Draws | FPS 4929 | FPS 4938 | Core 0 ms | Core 1 ms | Core 2 ms |
|---|---|---|---|---|---|
| under 8k | 59.00 | 59.71 | 11.2 to 9.6 | 15.2 to 12.9 | 10.1 to 8.9 |
| 8k-10k | 56.53 | 58.93 | 14.7 to 13.5 | 17.3 to 15.5 | 12.2 to 11.8 |
| 10k-12k | 50.99 | 56.59 | 16.4 to 15.4 | 19.0 to 17.0 | 14.2 to 13.5 |
| 12k+ | 44.90 | 50.26 | 19.8 to 18.1 | 21.4 to 18.2 | 17.6 to 16.1 |

  Whole Hoth session: 55.1 to 58.5 FPS average, seconds under 50 FPS 19% to 4%. The flights are not identical, so the rows by draw count are the fair comparison. Mission 1 averages 59.7 FPS.
- **Open crash, level start (also in `4723`, `LOGS 12072026-1243`; not new in 4938):** `indirect call to 00000000 ... lr=80019280`, about half a second after `shared data loaded`. The MusyX macro interpreter `80017CC0` reads its jump table (`800625B8`, guest r18) at ELF `0x1af658`; the address used was `1C82DEC3`. The table base is held in host register s2 and was garbage: the address is not a multiple of 4, which no command value can cause. Saved r4/r5 show no safepoint ran in the loop. The macro command read just before it (guest `80017F94`, ELF `0x1af5fc`) reads paged memory and faults regularly (26 and 37 times in these two sessions), so s2 has to survive a fault round trip there. **What overwrites it is not proven:** `rl_fm_tramp` saves and restores q0-q31, and the current Mesosphere source keeps them too. Proposed: put the interpreter's macro reads in `config/GSWE64/fmchecked.txt` so they no longer fault, and check q0-q31 across the fault path so another case is logged.
- **Next flight:** profiler off, PERF LOG on, several level starts (the crash above), Hoth and Death Star. No session since the 161c FIFO crash fixes ran past 669 s.

## Stages 160-166 (builds 4913-4931)

| Build | Stage | Result |
|---|---|---|
| 4913 | 160 | Native model, effect and cull functions; zero-copy FIFO spans |
| 4915, 4916 | 161, 161b | Crashed at 1653 s and 517 s |
| 4920 | 161c | FIFO fixes for those crashes; neither seen since |
| 4925 | 162 | Direct uniform writes; its pipeline MRU was slower and was reverted in 163 |
| 4928 | 163, 164 | NEON box test, terrain strip paths, handle cache |
| 4929 | 165 | Profiler off: Hoth 55.1 FPS average, about 51 at 10k-12k draws, 46.5 at 12k+ |
| 4931 | 166 | Profiler on, against profiled 4929: Hoth -0.38 ms overall, -0.85 ms at 10k+ draws |

Details per stage: [AGENTS.md](AGENTS.md) section 11.

## Stage 159b build (build 4908, installed 2026-12-20, kept)

- Hardware (`LOGS 12202026-230618`, 0 errors, **`0` `uam` compiles**, **`0` audio drops**, `max_500blk_dt=2.56s`):
  - **Hoth (`mission=0`):** `6k–8k` **`58.01 FPS`** (`11.6/16.5/10.5 ms/f`), `8k–10k` **`52.36 FPS`** (`14.9/19.2/12.5`), `10k–12k` **`48.13 FPS`** (`16.8/21.1/14.3`), **`12k+` `46.86 FPS`** (`19.8/20.6/17.2`, `+2.19 FPS` / `-2.3 ms` Core 1 vs `4904`, `+5.77 FPS` vs `4878`; matched `3000`/`3200` `au_draws` bins `-0.53`/`-0.60 ms`). Hoth `psq_ld_q` dropped `2,801.6 -> 98.8` (`-96.5%`).
  - **Death Star (`mission=2`):** `4k–6k` `58.92 FPS`, `6k–8k` `59.31 FPS`, `8k–10k` `57.14 FPS` (`14.6/15.2/10.5`), `10k+` `53.84 FPS` (`16.2/19.1/12.0`).
  - Overall matched 200-draw weighted delta vs `4904`: `+0.006 ms` Hoth, `+0.044 ms` DS (flat overall, strong gain on Hoth `12k+` peaks).
- NRO `build-switch/tmp/stage159/RogueLeader-NX.nro`, SHA-256 `ee774372dc31ee17ddb165b6ab2fe6119e1638f4783636939bd580d442aa73df` (`25,895,766` B), refreshed **`4901` Sample-PGO & section order** (`switch/profiles/4901/{combined.prof,order.txt}`), paired with the complete **5,670-shader `initial_cache.bin`** (`pack_id=3275c7d478e31901`, SHA-256 `d0ba30cfb068f9ce8a4f18b8b4d8b5fbfa1a968e60ee1f266ef1fac2319ee353`).
- Changes: (1) Refreshed Sample-PGO + section order (`4846 -> 4901`); (2) Non-leaf `REGCALL` caller `Ctx` spill erasure in `src/recompiler/emit.cpp` guarded by `!needEntry` + `allReturnsWrite` (`12,377 -> 29,202` erased spills); (3) Header-inlined top 23 tiny hot pure-leaf `_reg` functions into `funcs.h` (`#if !defined(RL_NX_ORACLE)`); (4) Watermark-clamped `gpFastTryArm` in `src/runtime/hw/gx_fifo.cpp` and inline `u16`/`u8`/`s8` dequantization in `src/runtime/hle_terrain_walk.cpp`. Oracle `4905` passed sweep `300/300` (`0 MISMATCH`) and fault `300/300 MISMATCH`; non-oracle probe `4907` passed Ryujinx smoke test.
- Next: **Stage 160** — Native C++/NEON Model/Effect Submission Chain (`7FD25E08` + `7FD34F94` + `7FD24EF4` + `7FD28AB0`), the shared Core 1 hot spine of both Death Star `10k+` and Hoth `8k–12k+`.

## Stage 158b build (build 4904, installed 2026-12-20, kept)

- Hardware (`LOGS 12202026-215129`): **`0` `uam` compiles** (5,670-shader `initial_cache.bin` from Stage 157), **`0` audio drops** (`max_500blk_dt=2.59s`, audio lag 100% fixed). Death Star `4k–8k` locked `59.6–60.0 FPS`, `10k+` **`54.50 FPS`** (`15.8/18.9/11.8 ms/f`); Hoth `8k–10k` `52.21 FPS`, `10k–12k` `48.53 FPS` (`c0=16.5 ms` under 16.67 ms!), `12k+` `44.67 FPS` (`+3.58 FPS` vs `4878`).
- NRO SHA-256 `24de9e9371f459092f7411211c9344ac1db30f8baad1cc4e6ef0324aee336b2d`, 9 kept optimizations (`aurora_gx`/`aurora_core -O3`, `resolve_material_fast` `DirtyTextures`-only fast path, `aurora::gfx::push <= 64 B` inline copy, `calc_vtx_size` 8-slot cache, `note_zfreeze_reference` guard, `static constexpr` O(1) rank tables, waiter-guarded condvar wakeups, `selectCachedLights` page cache, 32B NEON `gxNativeFifoAppend`). Reverted `4903`'s `native_reverb` Core 2 offload (`0x2D` priority `caller_wait` regression).

## Stage 154 build (build 4888, installed 2026-12-20, kept)

- Hardware (`LOGS 12202026-101838`, 0 errors/warnings): matched 200-draw bins Hoth **`-0.681 ms`** weighted over 11 bins vs 4886 (`9/11` faster; every bin `2400+` faster: `2600` `-0.97`, `3000` `-1.12`, `4200` `-2.05`, `4400` `-1.86 ms`) and **`-0.673 ms`** weighted vs 4878 (`10/11` faster); Death Star **`-0.128 ms`** vs 4886 (`-0.080 ms` vs 4878).
- Per-core heavy Hoth (`2600+`, `au=3,209`): **`51.05 FPS`** (`19.59 ms`, up from `48.28` in 4886 / `48.96` in 4878), **`c0=16.90 ms`** (`-1.74 ms` vs 4886 / `-1.36 ms` vs 4878; `[pm-145]` `uni` `1.16 -> 0.78 us/draw`, `-33%`), **`c1=19.58 ms`** (`-1.08 ms` vs 4886 / `-0.66 ms` vs 4878; `[pm-141] chain` restored `0 -> 1,844/f`), `c2=14.21 ms`, total CPU `50.69 ms` (`-3.24 ms` vs 4886 / `-2.37 ms` vs 4878). Hoth `2600-3199`: **`54.62 FPS`** (`c0=15.16 ms` already under 16.67 ms!), `3200-3599`: **`48.92 FPS`** (`c0=17.91`, `c1=19.64`), `3600+`: **`42.04 FPS`** (up from `40.20` in 4878 even at +151 more draws). Death Star: `59.34 FPS`, `c0=10.81`, `c1=12.94`, `c2=8.73 ms`.
- NRO `build-switch/tmp/stage154/RogueLeader-NX.nro`, SHA-256 `be73848cea4c74b2782f80e1cc05046c38d2757029c67b5b0db1f46766eac0ce`, ELF Build ID `3e54b8a7fc1e1806fffaa4dd96170e2e54252d02`, 4846 PGO/section order, 4870 shader bundle unchanged. Backups: `build-switch/tmp/stage154/pre`, SD `RogueLeader-NX.4886.bak`.
- Changes: (1) Removed `abi TerrainTile139` to restore 32-tile `continueTiles141` chaining; (2) Core 1 direct halted-MEM1 writes (`gxCommitSpace`/`gxCommitFinish`), `TileEnv154` chain-invariant span hoisting, and linear span proofs in `TerrainStrip3494`/`37DC`; (3) Core 2 `CachedArrayLayout::gridOk` + 2-load NEON LOD-3 fast path in `rlnxGridRun` + `pack141` `kTagGrid` inline cap `128 -> 384 B`; (4) Core 0 `DirtyUniformMtx` + `mtxOnly` fast path in `build_uniform()` + NEON `TexMtx` bswap; (5) Core 1 NEON math leaves (`7FC8E070 SinCos3Hot`, `7FD249C4 EulerToQuatHot`, `7FD24B74 TrsToMtx1Hot`, `7FD24D1C TrsToMtx2Hot`). Host test `100,010/100,010` exact; oracle 4887 sweep `299/1/15` (only pre-existing `8000538C` XER CA), fault `0/291 MISMATCH`, targeted `trs1`/`trs2`/`euler` zero diffs.
- Next: **Stage 155** — Core 1 is now the clear limiter (`c1=19.58 ms` vs `c0=16.90 ms`, `c2=14.21 ms` on Hoth `2600+`, ~2.9 ms above 60 FPS): (1) **`7FD25E08`** (`0.697 ms` self, #1 Core 1 function, 0 indirect calls) C++/NEON hybrid gated via `R2_ORACLE_REF_ORIG`, plus `7FC8EF18` (`QuatSlerp`) & `hle_TerrainShadowFilterHot` NEON flat-run vectorization; (2) Core 0 single-slot `dirtyTexMask == 1` fast path in `resolve_sampled_textures`/`build_bind_groups` (`tex=1.03 us/draw` is now #1 in `[pm-145]`) + `push_gx_draw`/`memmove` trims to push `c0` comfortably below `16.67 ms` even at `3200-3599`.

## Stage 153 build (build 4886, installed 2026-12-20, kept)

- Hardware (`LOGS 12202026-090343` vs 4883 `LOGS 12202026-080701`): matched 200-draw bins Hoth **`-0.002 ms`** weighted over 12 bins (flat; `3200-3599` `47.12 -> 47.95 FPS`, `3600+` `41.15 FPS`, `2600+` `48.28 FPS`, `c0=18.64`, `c1=20.66`, `c2=14.63 ms`), Death Star `-0.070 ms` (noise). Vs 4878: Hoth `-0.089 ms` weighted (`3200` `-0.45`, `3400` `-0.43`, `3600` `-0.42`, `3800` `-1.38 ms`).
- NRO `build-switch/tmp/stage153/RogueLeader-NX.nro`, SHA-256 `124294dfc5370d420d8bc37890d9d3cca69329b6e85a0e6f922ed478306c8a6d`, ELF Build ID `30b61652fb6f81386950b453c0d07ed81c404c39`, 4846 PGO/section order, 4870 shader bundle unchanged. Backups: `build-switch/tmp/stage153/pre`, `pre-gen`, SD `RogueLeader-NX.4883.bak`.
- Changes: `r2recomp-stage153.exe` (`src/recompiler/emit.cpp`, `config/GSWE64/hooks.txt`) — `__OSReschedule` (`0x8002E5EC`) ABI boundary summary + 35 verified `abi` hook summaries (`2,595 -> 1,542` opaque, `4,936 -> 5,944` `REGCALL`, `24,577 -> 27,588` summarized call sites) and pure-leaf caller argument spill erasure (`12,377` stores erased). Oracle build 4885 passed sweep `299/1/18` (only pre-existing `8000538C` `MemmoveHot` XER CA) and fault `0/37 MISMATCH`.
- Diagnosis: newly-renamed `_reg` symbols (`f_7FD25E08_reg`, `f_7FCACB4C_reg`, etc.) miss the pinned `4846` Sample-PGO and `order.txt` names, offsetting the `REGCALL`/spill savings. Recompiler ABI micro-tweaks are now at diminishing returns.
- Next: **Stage 154** — structural work elimination: either (1) **Hoth terrain pipeline offload/direct submission** (`~5.5 ms` across Core 1 + Core 2 + Core 0), or (2) **fused NEON model chain** (`7FD25E08` + `7FD24EF4` + callees, `1.59 ms` self time on Core 1), plus optional PGO/section-order refresh if approved.

## Stage 152 build (build 4883, installed 2026-12-20, kept)

- Hardware (`LOGS 12202026-080701` vs 4878 `LOGS 12202026-063341`): matched 200-draw bins Hoth **-0.08 ms** weighted over 13 bins (**9/13 faster**; 3200 `-0.21`, 3400 `-0.21`, 3600 `-0.65`, 3800 `-0.58 ms`), Death Star `+0.05 ms` (at cap, noise). Core 2 Render dropped **`-0.30 to -0.51 ms`** across every band (Hoth all `5.63 -> 5.28`, `3200-3599` `6.17 -> 5.66`, `3600+` `7.10 -> 6.65 ms`). Hoth `3600+` peaks rose **`40.20 -> 41.11 FPS`** (`c0 23.95 -> 23.54`, `c1 24.15 -> 23.80`, `c2 19.39 -> 18.86 ms`). Unbinned `2600+` averaged `48.44 FPS` (`c0=18.55`, `c1=20.46`, `c2=14.52`, `au=3,247` vs `3,181`).
- NRO `build-switch/tmp/stage152/RogueLeader-NX.nro`, SHA-256 `28486809bbb09b939dab7b6fe6f3ee1586e4ffbca8f03edd1d15beac6fe0a61a`, ELF Build ID `76aa1bcc70b986cd76c6757e0b61d2746c30810f`, 4846 PGO/section order, 4870 shader bundle unchanged. Backups: `build-switch/tmp/stage152/pre`, SD `RogueLeader-NX.4878.bak`.
- Changes: Core 0 `note_zfreeze_reference` inline copy + generalized fast path, per-slot `dirtyTexMask` with `state_clean_for_cached_draw` merge preservation, cached `draw_projection_owner`, reused `texture_size_bias`, lock-free/skip-copy `pool_index`, narrowed `kd::mutex` (`backend_objects.cpp`, `direct.cpp`); Core 2 `s_vtxLayoutDirtyMask` in `prepareArrays`, frame-serial `Allocation` retirement, steady-state `fast_draw()` + inlined `offset()`/`sameStage` `bind_stage()`; Core 1 `GpFastWin` linear halted-burst window (MEM1 copies preserved).
- Note: 4878 16-part Hoth profile (`LOGS 12202026-065621`, 22,047 frames) confirmed Core 1 `10.88 ms` recompiled code (`f_7FD25E08` `0.697 ms`, model chain `1.59 ms` in heavy parts 003-006) + Core 0 `19.20 ms` active (`memmove`/`push` `2.71 ms`, uniform/pool/XXH3 `2.84 ms`, textures/bind groups `2.32 ms`).
- Next: **Stage 153** — Recompiler opacity / `REGCALL` expansion in `src/recompiler/emit.cpp` (Core 1, oracle-gated), followed by **Stage 154** (terrain offload / fused model chain).

## Stage 151 build (build 4878, installed 2026-12-20, kept)

- Hardware (LOGS 12202026-063341 vs 4873 LOGS 12192026-2231): matched bins Hoth +0.10 ms / Death Star +0.10 ms (noise); heavy-Hoth band 48.47 -> 48.96 FPS, c1 20.64 -> 20.24 ms. Gain is below the noise floor (~0.05 ms expected). The dirty GXBegin and slow SegmentBounds paths now run natively (2.46M and 5.09M calls per flight); walk 8,506 native / 6 fallbacks.

- NRO build-switch/tmp/stage151/RogueLeader-NX.nro, SHA-256 `5b14c4fb3a735b799ce7f73dbe430fbeab4d97a0902b9b8413aa7b8cd3c2102a`, 4846 PGO and section order. Backups of edited sources: build-switch/tmp/stage151/pre (oracle.cpp there already has the first Stage 151 predicate edit).
- 80033130 dirty-state path and 7FC09B68 slow path now native; `[pm-150]` b_dirty0/b_dirty1264 and s_f1 now count those calls taken natively, s_span counts real declines. Expected about 0.05 ms (not the 0.1-0.2 ms first estimated: the native still calls the same recompiled helpers), unmeasured.
- Walk native register fix (f1, f14-f17, f22 into Ctx before each NextRow call). 4873's walk computed the same memory; only dead return registers differed.
- Oracle now reaches the 7F functions the attract demo runs (VM text capture retry) and gates all three changes against the interpreter in Ryujinx: ok 3/3, fault 3/3. Sweep 299/1 (8000538C MemmoveHot: XER CA only, pre-existing).
- Hardware: pending one normal Death Star + Hoth flight with PERF LOG on.
- Next: model chain (7FD25E08 0.386 ms self, 7FD24EF4 0.230 ms in the 4866 profile) and a Core 0 (FIFO) profile; MemmoveHot CA flag to check.

## Stage 150 build (build 4873, installed 2026-12-19; 4871 backed up as RogueLeader-NX.4871.bak, rollback: stage150/deploy.py rollback)

- NRO build-switch/tmp/stage150/RogueLeader-NX.nro, SHA-256 `8ecfdf5a4b6167bcc7fbff1c86830bc2b651ee3cfa102f27276dd03b2ba3bb48`, 4846 PGO and section order, text 21,396,600 B (+8.8 KB vs the Stage 149 console ELF). Backups of the edited sources: build-switch/tmp/stage150/pre.
- GX: `haltedBurst` in gx_fifo.cpp inlines burst32's linked halted-at-breakpoint case in gxGatherBurst and the small append. Expected: `[pm-149]` gather_miss/small_miss near 0 while halted keeps counting; about 0.1 ms on Core 1, unmeasured.
- Native HeightTerrainWalk (7FCBE5F0, `hle_terrain_walk.cpp`, hooks.txt `hle HeightTerrainWalk`, opaque, original as fallback; gen regenerated with r2recomp-stage130 FASTMEM+REGCALL + restrict patch, 4 files changed). Expected about 0.1-0.15 ms in heightmap missions, unmeasured.
- `[pm-150]` (cumulative): beginPrimitiveClean (80033130) decline reasons, SegmentBoundsHot (7FC09B68) decline reasons, walk native/fallback counts. 8001D9EC has no native (always the original); 7FCC0A00's native is behind R2_NATIVE_SCENE_HOTH (off) and already counted.
- Oracle (Ryujinx, build 4872): sweep 300 passed / 0 failed / 15 skipped; FAULT 298/298 MISMATCH; targeted `R2_ORACLE_ONLY=7FCBE5F0` not reached (no heightmap mission without input), so the walk's equality gate is still open: hardware Hoth check via visuals and `[pm-150] walk`/`walk_fb`.
- **Hardware 2026-12-19 (build 4873, LOGS 12192026-2231, PERF LOG on) vs 4871 (LOGS 12192026-1850):** matched by mission and 200-draw bin, Hoth -0.20 ms per frame weighted (heaviest bins 3400-3800 draws about -0.95 ms), Death Star +0.04 ms (at the 60 FPS cap; noise). Unbinned heavy Hoth reads 48.92 -> 48.47 FPS because this flight spent more time above 3,000 draws. One flight each, so treat -0.2 ms as indicative.
- `[pm-149]`: gather_miss + small_miss fell from 33.97M to 0.18M across the run, g_rp first-failure 0; halted bursts all stay inline now.
- `[pm-150]`: HeightTerrainWalk ran native 8,191 times, 12 fallbacks (guards). beginPrimitiveClean (80033130) falls back on 28% of 10.05M calls, almost all `state+1264` dirty. SegmentBoundsHot (7FC09B68) falls back on 45% of 11.46M calls, all because f1 is not the cached threshold. Those two decline paths are the next cheap targets (widen the native to cover the dirty-1264 case and other f1 values).
- 7FCBF5B4 and 7FCAD488 not done: estimated 0.03-0.05 ms each at high risk; decide after measuring the walk.

## Stage 149 build (counters only, installed 2026-12-19; 4870 backed up as RogueLeader-NX.4870.bak, rollback: stage149/deploy.py rollback)

- NRO build-switch/tmp/stage149/RogueLeader-NX.nro, SHA-256 `3de5b73860ed4bdfd2e8ad0d076fa1e9356e210386b3de40b47c76daf1c982b0`, 4846 PGO and section order, text +728 B vs 4870. Ships with the 4870 shader bundle unchanged (no shader edits). Backups of the edited sources: build-switch/tmp/stage149/pre.
- `[pm-149]` (cumulative, difference consecutive lines): gather_miss, small_miss, loop (entries to burst32); dual, push, walk, halted, cprun, unlinked, lost (what burst32 did); g_noread, g_bp, g_rp, g_wp, g_async (first failed linked guard). Single-writer relaxed counters, only on the slow paths.
- Collision quadtree pilot dropped: own time 0.27 ms (7FCACB4C 0.167, 7FCAC880 0.099), mostly call glue; 7FCAC880 is opaque because the narrow phase 7FCAAB08 dispatches indirectly. Marking SegmentBoundsHot `abi` would help one call site (about 0.02 ms).
- Native program sizing (4866 profile): the next 15% of the game thread (2.9 ms) is the top 21 recompiled functions (about 150 KB). Estimated 1.2-1.7 ms saved, unmeasured. Cheapest first: `_orig` fallbacks 8001D9EC 0.147, 7FCC0A00 0.115, 80033130 0.088, 7FC09B68 0.048 ms.
- Not run in Ryujinx (counter-only change). Needs one normal hardware session with PERF LOG on.
- **Hardware 2026-12-19 (build 4871, [log](../ROGUELEADER-NXLOGS/LOGS%2012192026-1850/log.txt), PERF LOG on, profiler off), vs 4870 (LOGS 12192026-173231):** Death Star 58.42 -> 58.90 FPS (GX-only groups, 8/13 faster); heavy Hoth 48.90 -> 48.43 (13/31 faster, game +0.27 ms); 2600+ draws 48.92 FPS. Within the single-flight noise floor, as expected for counters.
- **`[pm-149]` result:** burst32 entries are almost all one case. Per frame: Death Star 4,515 (gather_miss 2,262, small_miss 2,259), Hoth 2,071, heavy Hoth 1,900. Outcome `halted` for all of them; first failed guard `g_rp` (the CP read pointer is parked at the game's breakpoint, which trails its write pointer). push 2-19, unlinked 2-4, cprun and g_bp under 1, loop/dual/walk/lost 0. So the inline fast paths miss because the GP is halted at the breakpoint, not because of the raw ring or display lists: the game writes most of each frame into MEM1 while halted, and cpRun hands it over in bulk when the breakpoint moves.
- **Next (Stage 150 candidate):** inline the halted case (linked, READ, BP, bpHit, rp == bp: copy32 to MEM1, advance PI and CP write pointers with wrap, cpUpdateIrq only if OVF/UNF interrupts are on) in gxGatherBurst and the small-append path, mirroring burst32 exactly. Expected about 0.1 ms on Core 1 (burst32 self 0.21 ms in the 4866 profile), unmeasured. No change to FIFO bytes, breakpoint semantics or MEM1 contents.

## Stage 149 analysis: recompiled-code ABI cost (offline, 2026-12-19)

Source: the 4866 full-Hoth profile (LOGS 12192026-160157, 26,743 frames), main thread only, each sample mapped through the ELF line table to the guest instruction comment in build-switch/gen. Script and output: [abi_share.py](build-switch/tmp/stage149/abi_share.py), [abi_share.txt](build-switch/tmp/stage149/abi_share.txt), [ctxh_lines.py](build-switch/tmp/stage149/ctxh_lines.py). Recompiled code is 9.18 ms per frame.
- Guest stack saves and restores in prologues and epilogues (stmw, stfd, stw, lmw, lfd, lwz, mflr, mtlr, stwu): **0.28 ms (3.1%)**. Removing only these does not pay.
- Ctx interface glue: entry loads from c.r/c.f into locals 0.96 ms, stores to c before calls 0.66 ms, return write-back 0.37 ms. Total **1.99 ms (22%)**. Much of it serves the save/restore contract: a function loads callee-saved r14-r31 and f14-f31 (floats with a double-to-single conversion) only to store them to the guest stack, then writes the restored values back to c.
- The rest is real work: instruction bodies about 3.4 ms, plus about 2.9 ms in ctx.h guest load/store helpers (ld32be alone 1.06 ms: memory latency).
- Next: a recompiler change that drops callee-saved traffic (no load at entry, no write-back at return, no stack save/restore) where a function's save slots are provably read only by its own epilogue. It needs an audit of every reader of guest stack save slots (OS context switches, setjmp/longjmp, exception paths, stack walkers) and the oracle gate. Estimate 0.7-1.3 ms on Core 1, unmeasured. Not started.
- **Audit result (same day): withdrawn; the estimate above was wrong.** [call_split.py](build-switch/tmp/stage149/call_split.py) splits the glue by source line. Most of the 0.96 ms "entry" bucket (0.83 ms) is the function's opening line: the **host** AArch64 prologue (stp x19-x30, stack allocation), not guest registers. The guest callee-saved part is small: call-site stores and reloads 0.089 ms (of 0.54), entry loads 0.059 ms, return write-back 0.026 ms. Together with the 0.28 ms stack saves, the ceiling for full elision is about 0.45 ms, before risk.
  - Stage 8 (ABI2) already skips callee-saved stores and reloads at summarised call sites. What is left comes from opaque callees: only 16 functions are opaque by their own calls (RT_SAVECTX_CALL 1, rfi 12, sc 3, stage139 regen log), but opacity spreads to 2,594 of 8,104 functions and 12,981 of 37,559 call sites take the full spill.
  - Readers of the guest save slots and Ctx copies: the function's own epilogue; guestBacktrace (back chain and LR slot only); OSSaveContext/ctxResumed (per-fiber Ctx, round trip is the identity); exception return (whole-Ctx snapshot, identity); save states (copy stacks). No guest setjmp/longjmp and no CodeWarrior EH names in config/GSWE64/symbols.txt (183 names only, so not proof of absence).
  - Hazards that rule out assuming preservation: fragments entered past their prologue contain the parent's shared epilogue (they write r14-r31 with no save of their own), and native hooks write callee-saved Ctx slots (hle_hot_culling.cpp ps1[14-31] and r18, hle_hot.cpp f30/f31/ps1[31], hle_reverb.cpp, hle_hot_ranks.cpp). Any elision would have to compute a clobber closure per callee, not assume the ABI.
  - Host prologue cost (0.83 ms) scales with the number of recompiled calls per frame. Global inlining was tried in 9.39 (threshold 2500, hot cluster): 0 to -3% on hardware, reverted. Cutting it needs fewer calls on hot chains (native rewrites of whole chains), not a global flag.

## Stage 148 handoff for build 4870 (matrix pool + mesh reuse, not yet on hardware)

The user chose "Matrix pool + mesh" after the code review below withdrew the terrain and object items. Compare against the 4866 baseline: `python switch/tools/benchmark145.py "<new>/log.txt" --previous "E:/ROGUELEADER-NXLOGS/LOGS 12192026-153315/log.txt"`. If it regresses, roll back (below).

**Builds** (all in build-switch/tmp/stage148, [hashes](build-switch/tmp/stage148/SHA256SUMS)):
- Console **4870**: RogueLeader-NX.nro, 25,858,902 bytes, SHA-256 `1b016141ab15ed0e8eda07f46fcbac38fa2f7e96260161382e8b24de9550fdfd`, ELF ID `229034835e05be6949db2a80519fe732725e5532`. FASTMEM, probe off, deko3d, 4846 sample profile (`RL_NX_SAMPLE_PGO`) and section order.
- Probe 4868 (Ryujinx only). 4869 was built without `RL_NX_SAMPLE_PGO` (text 400 KB smaller): kept as RL-NX-4869-nopgo.nro, never deploy it.
- Shader bundle seed/initial_cache.bin: 673,121 bytes, SHA-256 `7f06a6c287bdc037aa60d64547301c5f392bc40a9d3d872b468b56bcb9e76511`, pack id 3dd5499df727f533. 2,769 shaders (15.5 MiB DKSH, 48% of the 32 MiB code block), 5,253 stage records, the Stage 133 pipeline recipes (7,408) unchanged.

**What changed (default on with the STAGE 142 row, latched at boot, off when NATIVE SCENE is wanted; no new settings):**
1. Matrix pool. Shaders in the split-uniform family (the material137 test, `ShaderInfo::mtxPool`) no longer carry 31 matrices (1,488 bytes) in the uniform. They carry 31 word offsets (`mtx_idx`, 128 bytes) into the frame's storage buffer (`abuf`). The FIFO owner appends a 48-byte row only when owner_matrices stores a changed matrix, or once per frame packet, as coalesced 16-byte-aligned runs (`gfx::push_storage_packed`). Within a frame the table depends only on matrixRevision, so the Stage 132 cache, the Stage 138 prefix and tail reuse and the Stage 136 detail check see identical bytes. The pool bit is in the uniform cache layout key, and prefix and tail donors carry it. A pool shader reaching a non-owner writer is fatal (there are none in the shipped paths). Shader rewrite: every `ubuf.postex_mtx[e]` and `ubuf.nrm_mtx[e]` becomes `pool_postex(e)` / `pool_nrm(e)`, clamped as the fixed arrays were.
2. Mesh reuse. An unmerged compiled-mesh replay of 2 KB or more of vertices reuses the vertex and index ranges its first replay pushed in the same frame packet (keyed by a new unique Mesh serial). get_last_draw_command no longer offers a draw that does not end at the buffer tails, so a reused range is never merged into.
3. `[pm-148]` cumulative line: pool flag, pool appends, bytes, tables, mesh reuses, copies and reused bytes. Boot log: `MATRIX POOL on|off`.
4. Tools: switch/tools/pack_initial_cache.py (new; pack and check, round-trip verified, reproduces the Stage 133 bundle byte for byte). prebake_dksh_pc.py no longer stops early: it matched `queued=0 ` in `[pm-139]` and stopped 4868's export after 10 s with 4,478 pipelines queued; it now reads only the newest `[pm-gx]`/`[pm-dk]` lines and needs three quiet polls in a row. The seed was pruned to the shaders this build's stage records name (build-switch/tmp/stage148/cache_refs.py); the unpruned merge kept 547 superseded shaders.

**Why the bundle must ship with the NRO.** The console has never had initial_cache.bin: 4866 loads the loose Dec 9 root initial_dksh_cache.bin (4,532 shaders, 80% of the code block) and finished its session at 30.9 of 32 MiB. The pool variants are new shaders; on the old seed they would compile on the console and overflow the block, and draws whose shader cannot load are skipped. The bundle extracts to cache/seed/, which both loaders prefer over the root files; the root files stay as the fallback.

**Validation (correctness only; Ryujinx proves no speed):**
- Host: build-switch/tmp/stage148/test_pool_host.cpp passes (WGSL rewrite incl. nested brackets, run coalescing, 16-byte rows, per-frame refresh, readback of every slot).
- Ryujinx 4868, old seed (ryu1): pool on, detail check 0 mismatches over 174 windows, matrix bytes per split uniform 1,485 (4867) -> 128, plus about 45 bytes of pool rows per table. 592 shaders compiled at runtime.
- Ryujinx 4868, new bundle (ryu2): extracted on boot, 2,769 shaders loaded, 0 runtime uam compiles, code block 22.4 MiB at the end, no "code memory full", no new errors.
- Ryujinx frame captures (ryu5, COS_DK_CAPTURE): stormtrooper intro, Death Star surface, logos, explosion and title screen render correctly.

**Deploy (build-switch/tmp/stage148/deploy.py; the game must be closed):** `backup` (verifies 4866, saves cache/aurora/pipeline_cache.db and cache/deko/dksh_local.bin to build-switch/tmp/pre-stage148), `stage <nro-sha> <bundle-sha>`, `install <nro-sha> <bundle-sha>`. `rollback` restores 4866, deletes initial_cache.bin, cache/seed and cache/.seed_id, and restores both own caches (the bundle merges its recipes into pipeline_cache.db, which 4866's nearly full code block should not inherit). **Installed 2026-12-19:** the user copied the NRO and bundle by hand because FTP data connections kept failing with 451; full readback of both and of `RogueLeader-NX.4866.bak` matched. Own caches saved in pre-stage148 (dksh_local.bin from the user copy). [Deployment receipt](build-switch/tmp/stage148/deployment.json). **Hardware 2026-12-19 ([log](../ROGUELEADER-NXLOGS/LOGS%2012192026-173231/log.txt), profiler off from 26 s, perf log on): heavy Hoth 22/37 windows faster, 48.83 -> 49.23 FPS (-0.17 ms), FIFO -0.60 ms, game +0.39 ms; Death Star 59.21 -> 58.30 FPS (game +0.90 ms, 3/12 windows faster, likely route variance near the cap). Bundle extracted, 2,769 shaders, no runtime compiles or code-memory overflow. Smaller than the 1-1.5 ms FIFO gain expected; Core 1 still limits. Kept installed.**

**Expected on hardware (unmeasured):** about 1-1.5 ms off the FIFO thread where it co-limits (the 41 FPS peaks); ordinary heavy Hoth is Core 1 bound and should not move much. The first boot extracts the bundle once.

## Stage 148 plan (revised after the 4866 full-Hoth profile; implemented as the matrix pool + mesh handoff above)

Baseline: build 4866 (log LOGS 12192026-153315). Profile: 4866 PROFILER session `E:/ROGUELEADER-NXLOGS/LOGS 12192026-160157`, one full Hoth level (18 parts, 523 s, 26,743 frames). Report: [all functions](build-switch/tmp/stage147/profile-160157-all.txt), [summary](build-switch/tmp/stage147/profile-160157.txt). Caller script: build-switch/tmp/stage148/role_callers.py. The FPS from that session is not comparable: profiler overhead. Use it only for shares.

**Core 1 (game thread), average over the level, ms per frame:** recompiled guest code 9.1 (flat; the top function, model renderer 7FD25E08, is 0.39), native hooks 3.2 (object/cull/matrix/collision natives, each 0.1-0.3), terrain natives 1.6 (plainTile139 0.59, shadow filter 0.34, strips 0.57), GX append path 1.5 (gxNativeFifoAppend 0.63, memmove 0.24, burst32 0.21), audio natives 0.3, waits 2.4.
- The waits are the game's own frame pacing (guest idle loop 8002E724 waiting for the 16.7 ms VI retrace). Without the profiler, slow Hoth windows in 4866 idle about 1.2 ms per frame. Not a stall: leave it.
- Light selection (1.0 ms in the 4858 profile) is now 0.07 ms. It is no longer a target.
- No single item exceeds 0.7 ms. Ordinary heavy Hoth needs about 4 ms off Core 1, so no one change reaches 60 FPS.

**FIFO thread, ms per frame:** memmove 2.65 (vertex and index push into frame buffers 1.29, mostly cached-mesh replay and draw_prim; uniform writes 0.77), bind groups 1.0, push_gx_draw 1.0, build_uniform 0.97, sampled textures 0.83, apply_pending 0.47.

**Code review after the user asked for the package plus the matrix pool (2026-12-19):**
- Terrain natives are near the memory-write floor. plainTile139 resolves every span before writing and emits each tile's 1-1.2 KB strip payload straight into its final raw-ring slot. About 0.3 us per tile. Vectorising would not reach the 0.4-0.8 ms estimated below. Withdrawn.
- Object natives are 0.1-0.3 ms each, already native. Expected gain under 0.2 ms in total. Withdrawn.
- Generated code is already -O3, PGO and section-ordered, with no-math-errno and frame-pointer-free settings (switch/CMakeLists.txt 82-127). No flag lever is left.
- Matrix pool: the uniform cost over the full level is build_uniform 0.97 + its memmove 0.77 = 1.74 ms per frame on the FIFO thread. A pool that writes only changed 48-byte matrices plus an index table would remove about half to two thirds of that: about 1-1.5 ms at peaks. It helps only where FIFO co-limits (about 41 FPS peaks), not ordinary heavy Hoth (Core 1 only). It needs a new storage binding in the vertex shader, a new pipeline layout and a regenerated initial_cache.bin (prebake_dksh_pc.py plus a new bundle packer). The earlier 2-4 ms estimate was too high.
- Cached-mesh replay copies are about 0.58 ms of FIFO. They can join the matrix-pool stage.
- Core 1 conclusion: no local change gives the 4 ms ordinary heavy Hoth needs. The next Core 1 evidence is an RL_NX_ICOUNT metering build (ns per guest instruction) to decide whether codegen work can pay.

**Proposed Stage 148 package (default on, no new settings):**
1. Core 1, terrain natives (1.6 ms): vectorise and de-branch plainTile139, the shadow filter and the three strip natives. Host tests compare every output byte against the current implementation over recorded tiles. Expected 0.4-0.8 ms.
2. Core 1, object natives (about 0.9 ms: nextLiveObject, objectCull, objectHandle, scaledObjectMatrix, normalize): remove repeated VM translation and recomputation within a frame where inputs are provably unchanged. Expected 0.2-0.4 ms.
3. FIFO, cached-mesh replay: replay a compiled mesh's vertex and index bytes from a buffer kept resident for the frame instead of copying them again per draw. Expected 0.3-0.6 ms of FIFO.
Realistic total: about 0.6-1.2 ms on Core 1, which is not enough for 60 FPS in heavy Hoth. The larger levers stay: matrix pool on FIFO (Stage 149) and recompiled code (9.1 ms, needs new codegen ideas; the 4846 profile and section order stay fixed by instruction).

## Stage 147 handoff for build 4866

**Known-good performance baseline: build 4866** (log `E:/ROGUELEADER-NXLOGS/LOGS 12192026-153315/log.txt`, user: highly performant, no audio or visual faults). Compare every later build against this log with benchmark145.py. If a later build regresses, reinstall 4866 from `build-switch/tmp/stage147/RogueLeader-NX.nro` (SHA-256 `dbfd339a0ff5442792789705dd1b44260c1bc02baaeabb3acf24b9a5f112d0e4`) and its source state from the Stage 147 handoff.


Start here. Build **4866** is a hardware candidate built from 4865 with the 4846 sample profile and section order, deko3d, FASTMEM on and the probe off. [NRO](build-switch/tmp/stage147/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage147/RL-NX-stage147-console.elf), [hashes](build-switch/tmp/stage147/SHA256SUMS), [build log](build-switch/tmp/stage147/console.log). NRO 25,842,518 bytes, SHA-256 `dbfd339a0ff5442792789705dd1b44260c1bc02baaeabb3acf24b9a5f112d0e4`, ELF ID `f6f86b816eb7f61092a404a59892bbab8761815e`. Probe 4867 is for Ryujinx only. No hardware result yet. Compare against the 4865 log `E:/ROGUELEADER-NXLOGS/LOGS 12192026-132328/log.txt`.

### Independent assessment behind Stage 147

- Heavy Hoth on 4865: game thread 98% busy (20.5 of 20.97 ms). Core 0 87% (FIFO 78%, DSP mix 7.4%, audio and reporters). Core 2 about 56%, so roughly 9 ms per frame idle.
- The `note138(s136::Mesh)` path in gx_bridge.cpp runs on the bridge worker on Core 2, which has slack. Reducing it cannot raise FPS on its own. Cull and object natives cost about 0.25–0.3 ms each in the 4860 Hoth profile, so caching them caps out near 0.5 ms. Growth in a counter is not cost.
- Profiled 4860 Hoth (parts 009–011) main thread per frame: recompiled guest code about 10 ms with a flat profile (top function 0.54 ms), native hooks about 5.5 ms, GX append path about 1.3 ms, terrain natives about 1.6 ms, waits about 3 ms with the profiler on and about 1.4 ms without.
- FIFO draw preparation samples about 3.9 µs per Aurora draw in heavy Hoth, roughly 11–12 ms of the FIFO thread. Uniform traffic is about 5 MB per frame because the 1,584-byte matrix prefix is rewritten whenever a draw's matrices change.
- 4865's +0.83 ms game CPU cannot come from its edits, which ran only on the FIFO thread. Treat about ±0.8 ms per thread as the single-flight noise floor.

### What changed (default on with the STAGE 142 row, no new settings)

- **Core rebalance.** [perf_switch.cpp](switch/src/perf_switch.cpp) `melee_nx_perf_background_thread` now pins DSP mix, audio out, DVD read and the perf reporter to the highest allowed core (Core 2) instead of Core 0. Priorities are unchanged (DSP mix still sets 0x2B after placement). The Baseline policy is untouched. Threads are placed once at start, so toggling STAGE 142 later does not move them. Expected: up to about 1.5–2 ms per frame freed on Core 0. Look for `THREAD dsp mix background: actual 0x4` and `c0=` / `c2=` in `[pm-thr]`.
- **Copy-texture invalidation.** In [texture.cpp](extern/aurora/lib/gx/texture.cpp) `resolve_copy_texture` used to bump the global bind generation on every EFB copy (about 5 per frame in both missions). That clears the texture MRU, pinned references and the bind-group cache. It now skips the bump only when the destination already resolved to the same key and the same texture handle, the copy cache hit, and the handle has never fed a dynamic palette conversion (`s_paletteCopySources`, erased in `retire_copy_texture`). New handles, key changes, first copies, evictions, palette sources and the partial copy path in GXFrameBuffer.cpp still invalidate. `[pm-147]` prints cumulative `copy_invalidations_total` and `copy_skips_total`. Expected: lower Hoth texture time per draw (1.17 µs on 4865). Unmeasured.

### Audited and not changed

- **Recompiler (B).** Sampled generated code already keeps guest registers in host locals, uses a single load plus byte swap per guest access and inlines `nativeSpan`. The visible overhead is the PowerPC ABI prologue and epilogue (stmw/stfd of callee-saved registers to the guest stack). Removing it requires proof that guest code never reads those slots. No safe pattern justified regenerating 8,000 functions in this build. Next step: use the RL_NX_ICOUNT meter build to measure ns per guest instruction, then target prologue and epilogue cost under the oracle gate.
- **Terrain offload (C).** `writeGrid140` payloads are pure arithmetic of start, step and grid shape, so a compact marker could replace about 1.2 KB per tile. That needs a private CP command understood by every CP consumer (GP RAW split, bridge, display lists, dumps, menu tiling) and is the same class of producer change that regressed 4860. Expected gain about 0.5 ms. Deferred.
- **Uniform prefix.** The remaining large FIFO lever is moving per-draw matrices out of the uniform block. This changes shader source and invalidates the shipped `initial_cache.bin`. Plan it as its own stage with a new seed.

### Validation

From the repository root with `C:/msys64/ucrt64/bin` first on PATH: test_stage146, 145, 144, 142, 140_jobs, 139_tile, 139_grid, 139_bridge, 138_replay and test_perf_report all passed ([log](build-switch/tmp/stage147/tests.log)). The devkitPro msys2 g++ in Git Bash cannot build these tests. test_stage143 needs the GSWE64 ISO path and covers code this stage did not touch. [Ryujinx probe 4867](build-switch/tmp/stage147/extended/log.txt) ran 240 s with 136 DETAIL on: zero uniform mismatches in 190 windows, no fatal, checksum or wild access lines, all four background threads on mask 0x4, 10,836 copy invalidations skipped and 10,377 kept, 31 dropped audio buffers versus 110 for the 4864 probe. Settings and log restored. Emulator speed is not evidence.

### Hardware test and rollback

Build 4866 is installed. Installed on 192.168.4.24 on 2026-12-19. Staged and installed files passed full readback. 4865 preserved as `RogueLeader-NX.4865.bak` on SD and as a [verified local backup](build-switch/tmp/pre-stage147/switch-backup.nro). Settings and saves unchanged. [Deployment receipt](build-switch/tmp/stage147/deployment.json).

One ordinary stock handheld session, Death Star with tower explosions and then Hoth, PERF LOG on, profiler and timing off. Listen for audio gaps and check terrain, shadows, reflections or any render-to-texture effects, HUD and transitions. Then run `python switch/tools/benchmark145.py "<new>/log.txt" --previous "E:/ROGUELEADER-NXLOGS/LOGS 12192026-132328/log.txt"`. Expect FIFO and Core 0 to move. The game thread should be unchanged within noise. To roll back, restore `build-switch/tmp/pre-stage147/switch-backup.nro` (4865) or the SD copy `RogueLeader-NX.4865.bak`. Source rollback: the pre-edit perf_switch.cpp, texture.cpp and texture.hpp are in build-switch/tmp/stage147/pre (texture.hpp only gained two declarations).

### Hardware result

**4866 hardware result** ([log](E:/ROGUELEADER-NXLOGS/LOGS%2012192026-153315/log.txt), one session, compared with 4865 log 132328 by benchmark145). User report: felt better, no audio gaps or visual faults. Death Star 59.13 FPS (GX matched 8/11 faster, 58.36 -> 59.46, game -1.04 ms). Hoth 50.68 FPS overall; 2600+ draws 48.98 (4865 47.69); 3200+ 45.03 (44.78); 3600+ 41.10 (40.06). Matched heavy groups 23/30 faster, 46.61 -> 48.49 FPS, -0.83 ms/frame. Per-draw texture prep 1.171 -> 1.05 us. Copy invalidations: 58,515 skipped, 1,469 kept (98% skipped). Heavy windows (c1>85%): c0 85.9 -> 81.6% (FIFO only), c1 100.4 -> 101.9%, c2 55.3 -> 67.9%. Core 1 (game thread) is now the sole limiter; Core 0 still has headroom only because FIFO waits on the game. Keep both Stage 147 changes.

### Revised order after 4866

1. If 4866 confirms Core 0 relief, the FIFO thread is no longer co-limiting in ordinary heavy Hoth. Focus on Core 1.
2. Core 1: build the ICOUNT meter variant once on hardware to get ns per guest instruction, then attack ABI prologue and epilogue cost in the recompiler with the oracle gate. Revisit the terrain marker only if the producer protocol can be proven for every CP consumer.
3. FIFO: per-draw matrix pool with a new shader seed, as a separate stage.

## Stage 146 handoff for build 4865

Start here. This section supersedes earlier proposed sequencing and menu locations. Build 4865 is installed, verified and measured. Use it as the working reference for Stage 147. Use 4846 as the long-term baseline, 4862 as the last working comparison before the extra counters and 4864 as the pre-146 reference with identical sampling. Retain the 4846 sample profile and section order. See [build inputs](switch/profiles/4846/README.md).

### 4865 hardware results

Use `E:/ROGUELEADER-NXLOGS/LOGS 12192026-132328/log.txt`. Stock handheld, PERF LOG on, profiler and GPU timing off. Death Star first, Hoth second. This was a live flight without a matched tape.

| Action selection | 4864 FPS | 4865 FPS | 4865 frames | 4865 ms/frame |
|---|---:|---:|---:|---:|
| Death Star | 59.36 | 58.30 | 3,220 | 17.15 |
| Hoth | 49.75 | 49.74 | 6,278 | 20.11 |
| Hoth 2,600+ | 47.40 | 47.69 | 4,965 | 20.97 |
| Hoth 3,200+ | 41.67 | 44.78 | 2,085 | 22.33 |
| Hoth 3,600+ | 38.68 | 40.06 | 486 | 24.96 |

Heavy Hoth needs about 4.30 ms per frame and the 3,600+ band needs 8.29 ms to reach 60. The latter had 12 windows averaging 3,917 draws versus 19 averaging 4,001 on 4864. Hoth frames over 33 ms fell from five to one. Death Star had three windows below 50 FPS versus zero. Keep explosions in regression coverage.

At matched heavy loads 4865 won 17/29 groups versus 4864 (46.79 to 47.36 FPS, 0.26 ms faster). Game CPU rose 0.83 ms, FIFO fell 0.56 ms and render fell 0.18 ms. Sampled uniform time was essentially unchanged at 1.301 versus 1.295 microseconds per draw. Against 4862 the matched heavy mean improved 0.15 ms but only 12/31 groups improved. Death Star matched by GX cost 0.28 ms more versus 4864 and was flat versus 4862. Group membership changes with the reference. These results do not isolate the copy changes.

**Decision.** Retain 4865. Begin 147 with the game-thread measurements and mesh work below. Confirm repeated inputs before caching. Keep the 4865 log for like-for-like comparison and report both raw and matched timings. No further baseline flight needed.

### What changed

- [Menu](switch/src/menu_switch.cpp) keeps exactly Frame Rate, Invert Flight, Rumble, HD Textures, Game Logging and Update on Game. Debug begins with PERF LOG and PROFILER and ends with INPUT RECORD and INPUT REPLAY. The existing Debug visibility setting, enum, preference keys and boot defaults are unchanged. Use L/R or left/right with Debug enabled. The label STAGE 142 still maps to the internal Stage138 switch.
- [Uniform generation](extern/aurora/lib/gx/shader_info.cpp) skips a matrix store only after the existing byte comparison proves equality. After the first change, remaining dirty matrices still copy unconditionally. Dirty masks, generation updates and one revision increment per changed block remain intact. When the same material, full range and matrix revision cannot all match, write the 96-byte header directly into OwnerBlock. Otherwise compare a scratch header and copy only on a miss. No change to GPU bindings, cache eligibility, hit conditions, donor lifetime or shader source. Expected savings are CPU stores and a temporary copy. Packet sizes should be unchanged.
- [Replay runner](switch/tools/replay145.py) retains the old sequence through 4864. For 4865 onward it sends Minus, Right, Up and checks fresh panel and selection log entries before A. A missed tab switch would select Update. Stop if the live log is locked, stale or ambiguous. Use manual replay if needed. Normal play needs no tape or settings changes.

### Evidence and budget

The usable 4864 capture is `E:/ROGUELEADER-NXLOGS/LOGS 12192026-125221/log-000001.txt`. Its craft markers show Death Star then Hoth. The newer 125925/log.txt has 121 panel, seven transition and three mixed windows with zero action. Exclude it. The 4862 reference is `E:/ROGUELEADER-NXLOGS/LOGS 12192026-121059/log.txt`. Use mission 0 / craft 0031 for Hoth and mission 2 / craft 0023 for Death Star. Both captures use handheld 1020 / 460.8 / 1331 MHz, 720p and no profiler in action.

| Action workload | 4862 FPS | 4864 FPS | 4864 frames | ms/frame | savings needed for 60 |
|---|---:|---:|---:|---:|---:|
| Death Star | 58.94 | 59.36 | 3,337 | 16.85 | 0.18 ms |
| Hoth | 49.94 | 49.75 | 6,477 | 20.10 | 3.43 ms |
| Hoth 2,600+ Aurora draws | 47.92 | 47.40 | 4,838 | 21.10 | 4.43 ms |
| Hoth 3,200+ | — | 41.67 | 1,600 | 24.00 | 7.33 ms |
| Hoth 3,600+ | 37.92 | 38.68 | 743 | 25.85 | 9.18 ms |

Thresholds overlap. In 34 shared heavy groups, 4864 won 13 and changed 47.18 to 46.98 FPS (+0.09 ms). Game CPU fell 0.73 ms while FIFO grew 0.10 ms. With GX counts alone, all-action Hoth cost 0.25 ms more. Treat differences as inconclusive across live routes. Heavy 4864 game CPU 20.39 ms, FIFO 17.90 ms and render 5.81 ms overlap. Both game and FIFO need attention. Render CPU cannot establish GPU headroom. GPU timing was off.

| Disjoint Hoth draw bands | FPS | native tiles/frame | cull counter | mesh counter | object counter | uniform KiB/packet |
|---|---:|---:|---:|---:|---:|---:|
| 2600–3199 | 50.86 | 1880 | 418 | 399 | 863 | 4577 |
| 3200–3599 | 44.67 | 1896 | 608 | 584 | 928 | 5367 |
| 3600+ | 38.68 | 1881 | 678 | 643 | 969 | 6666 |

These are path counts, not unique models. Stable tile count does not imply constant terrain cost. For 119,642 sampled heavy draws, uniforms took 33.5% and textures 30.4% of the five draw preparation intervals. Pipeline took 17.2%, arrays 13.6% and command recording 5.3%. Death Star's 42,614 samples put pipeline first at 35.6%, then uniforms at 33.1%. The intervals include other work such as pipeline readiness and fog. Never apply these shares to total frame time. Heavy array candidates were only 51.5 of 1,956.5 KiB sent per packet. Three matching probes cannot establish byte equality.

### Remaining implementation order

**147 — Attack the work that scales on both threads.** Start in [gx_bridge.cpp](src/runtime/gfx/gx_bridge.cpp) at `note138(s136::Mesh)`, [hle_hot_culling.cpp](src/runtime/hle_hot_culling.cpp) at `note138(s136::Cull)` and [hle_hot_objects.cpp](src/runtime/hle_hot_objects.cpp) at `note138(s136::Objects)`. The growth above prioritizes these paths. First split sampled elapsed ticks into cull/transform, compiled mesh lookup, input validation and submission. Count repeated mesh identities, repeated transform inputs and bytes per submission separately. Use the existing Stage 145 sampler with independent denominators. Avoid clocks per draw and double counting nested spans.

1. Start with immutable compiled mesh metadata. Precompute the maximum required element interval for each referenced array at compile completion. Preserve the current byte formula `(maxIndex + 1) * (stride ? stride : 16) + 16` using the current stride. Coalesce only repeated identical array requirements when the first send already covers the interval. Preserve first-use order. Existing sentSize hits already skip uploads, so first establish that enough repeated validation or misses remain. If not, move directly to transformed input reuse.
2. Cache pure transform or plane results only for repeated complete inputs. Bound the cache to one owner and frame. Include camera, planes, object transform, bounds and relevant guest data versions, or compare all used bytes. Never key by guest address alone. Preserve near-plane tests, NaNs, signed zero, separate multiplication/addition, callbacks, guest register writes and FIFO ordering. Reject unversioned mutable data, VM changes, alias uncertainty or side effects before changing state. Replay the original on misses. Count rejects by reason, exact hits and elapsed time saved after lookup costs.
3. Run the old and new pure routines on the same captured inputs in a host test. Compare output bits, guest state and serialized packets, including zero strides, invalidation and cross-frame cases. Keep the observable path serial. A reduced counter without reduced time is insufficient.

**148 — Reduce draw preparation and uniform traffic.** In [command_processor.cpp](extern/aurora/lib/gx/command_processor.cpp) start at `push_gx_draw`. Split the uniform interval into readiness, key generation, material serialization and allocation/copy. Split dirty texture time between `resolve_sampled_textures` and `build_bind_groups`. Separate dirty from clean hits and record per-packet bytes. Preserve the cheap generation check already present.

- Uniforms first. Inspect `UniformKey::sameMaterial`, `owner_matrices`, `Prefix138` and `Tail138` in shader_info.cpp. Count A/B/A prefix reuse distance before expanding the one-entry prefix cache. Try a bounded same-frame cache only if nonconsecutive hits justify its cost. A revision can prove unchanged matrices, but a different revision requires a verified full 1,488-byte matrix match plus 96 header bytes. Never read back GPU memory to compare. Keep the 1,584-byte prefix and material binding separate. Only full allocations can donate tails. Validate allocation success, alignment, layout, frame lifetime and exact bytes. Keep unsupported layouts on the existing serializer. Use 136 DETAIL in a diagnostic run to check mismatches, then turn it off for timing.
- Textures next. Inspect [texture.cpp](extern/aurora/lib/gx/texture.cpp) and [gx.cpp](extern/aurora/lib/gx/gx.cpp). The two-way MRU and direct texture-set cache already exist. Measure dirty rebinds that resolve to the exact prior set before adding a bypass. Compare sampled and indirect masks, sampler state, texture and TLUT identities and data versions, bind generation and size/bias inputs. Preserve pinned lifetimes and frame touches. Invalidate on copy writes, eviction, cache clear, HD replacement and transitions. Keep uniform dirty propagation on size/bias changes.
- Death Star pipeline work. Count repeated pipeline configurations before `gfx::pipeline_ref`. A thread-local pipeline cache and uber key already exist. Only skip construction on an exact complete state match including render-target layout. Preserve shader readiness polling, specialized fallback and uniform-layout invalidation. Reject side-effecting BP writes even when the value repeats, particularly BP 0x66. Respect partial masks and mask reset.

**149 — Escalate only with measurements.** If game CPU still exceeds budget after 147–148, compare one clean instrumented PGO/LTO build to the pinned 4846 inputs. Train on both missions, loading and effects. Keep the same compiler, source, hooks and clocks. Validate cold missions separately. If geometry remains dominant, measure GPU headroom with the existing GPU timer separately from throughput runs before trying one native terrain family. Keep exact depth, seams, winding, shadows, material changes, order and fallback. Do not revive the 4860 FIFO producer experiment or remove its retained resource checks. Watch shared loads, stale pages, checksum errors and level transitions. Avoid another hand-written memcpy replacement without a representative benchmark.

**150 — Acceptance.** One ordinary stock session per consolidated candidate with PERF LOG on, profiling and timing diagnostics off. Include Hoth's crowded pass and Death Star explosions. No fixed duration or switch matrix. Compare both missions, grouped and ungrouped, 33/50 ms tails, below-50 windows and heavy coverage. Keep small reproducible gains. Recheck ambiguous regressions on a matched route before discarding a change. Check HUD, audio, controls, terrain, lighting and transitions. Sustained 60 requires game updates near 16.67 ms through the heaviest sections. A 60 Hz display or a mission average alone cannot demonstrate it.

### Reproduce and roll back

From the repository root in PowerShell, replace the candidate path with the downloaded session.

```powershell
$reference = 'E:/ROGUELEADER-NXLOGS/LOGS 12192026-132328/log.txt'
python switch/tools/benchmark145.py 'path/to/candidate/log.txt' --previous $reference
python switch/tools/test_stage146.py
python switch/tools/test_stage145.py
python switch/tools/test_stage144.py
python switch/tools/test_stage138_replay.py
python -m unittest discover -s switch/tools -p test_perf_report.py
```

Do not compare a profile run to a normal run. Require action, stable configuration, at least 1,000 Aurora draws and matched craft. Compare shared groups of 500 GX and 200 Aurora draws at 2,600+ Aurora and GX-only groups when batching changes. Report the number of groups won and available. Retain the matching ELF and SHA-256 for each NRO. If a Stage 147 candidate regresses, restore the verified 4865 NRO from build-switch/tmp/stage146 and leave settings, logs and saves alone. For a source rollback of just the 4865 CPU edits, restore the unconditional matrix assignment and scratch header from the local pre-edit shader_info.cpp in build-switch/tmp/stage146. Do not revert the full Git change containing Stages 138–146.

## Stage 145 workload measurements and automated replay

**Build 4864** [hardware NRO](build-switch/tmp/stage145/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage145/RL-NX-stage145-console.elf), [build log](build-switch/tmp/stage145/console.log), [hashes](build-switch/tmp/stage145/SHA256SUMS), [4862 comparison](build-switch/tmp/stage145/baseline.txt). FASTMEM on, probe off, deko3d and 4846 sample profile and section order. NRO 25,842,518 bytes, SHA-256 `5465298cb9bdfd006f804e52eddd90987e98c5821d2c479ad8f3bd0dcce81191`, ELF ID `338527947b8220fd85dfaa8a11a2c3d9fb042fe8`. [Verified local backup of 4862](build-switch/tmp/pre-stage145/switch-backup.nro). Installed on 192.168.4.24. Full staged and installed readbacks matched. Preserved 4862 as `RogueLeader-NX.4862.bak` on SD. Settings and saves unchanged. [Deployment receipt](build-switch/tmp/stage145/deployment.json). Hardware measurements are in the Stage 146 handoff.

**Probe 4863.** The [four-minute Ryujinx run](build-switch/tmp/stage145/extended/log.txt) reported 2,347 game frames, 3,600 timed draws and both new records in 153/153 windows. The last schedule report had 435,830 jobs queued and executed, zero backpressure and 152 split-uniform reports with zero mismatches. No fatal or checksum failure appeared. Ryujinx reported a missing time-zone archive and a GPU syncpoint wait above one second. Settings and log restored byte for byte. Startup and attract scenes had zero tile-chain and packed-grid samples. Confirm these on Hoth. Emulator speeds are not hardware performance evidence.

**Reference.** Keep 4846 as the historical baseline and 4862 as the working reference. In stock handheld `LOGS 12192026-121059`, profiling stopped before action. Death Star averaged 58.94 FPS, Hoth 49.94 FPS and Hoth at 2,600+ Aurora draws 47.92 FPS (5,237 frames, 20.87 ms). Game CPU 20.19 ms, FIFO 17.74 ms and render 5.74 ms overlap. Six Hoth action frames exceeded 33.4 ms, one exceeded 50 ms. Heavy Hoth still needs 4.20 ms on average. Matched against 4858, 4862 won 13/33 heavy groups and cost 0.42 ms more on average. The profiled 4860 run is diagnostic only. No new GPU timing claim.

**Defaults.** Existing PERF LOG on, PROFILER, GPU TIMING, BRIDGE TIMING, 136 DETAIL and QUEUE TIMING off for normal play. Keep existing fast paths and STAGE 142 enabled. No new menu rows or saved settings. The new counters follow PERF LOG. Replay stays an explicit action and never starts on normal boot. No geometry, game timing, FIFO output or shader changes intended. Treat overhead as unmeasured until a matched hardware run.

**Validation.** From the repo root run `python switch/tools/test_stage145.py` and `python -m unittest discover -s switch/tools -p test_perf_report.py`. Six Stage 145 checks and eight report tests passed, including a simulated remote run, sampler and array accounting, profiler and replay rejection. The Stage 138 through 144 host replays passed. The grid harness now extracts the whole function across nested Switch guards. The new benchmark reproduced both 4862 mission averages and the 4858 heavy comparison from archived logs. No real tape has been replayed on 145 yet.

### Stage 145 measurement and replay procedure

- Ordinary testing needs no tape. Fly Death Star and Hoth once on stock handheld. Use `python switch/tools/benchmark145.py "<new>/log.txt" --previous "E:/ROGUELEADER-NXLOGS/LOGS 12192026-121059/log.txt"`. It reports mission/craft and pack settings, action at 1,000+ Aurora draws, heavy at 2,600+, time-weighted FPS (total frames / elapsed seconds), long frames and matched draw groups. It excludes active profiler windows. Use the craft log marker since the runtime level may lag. Inspect the clock line and other settings manually too.
- [Sampler](switch/deko/stage145.h) uses jittered intervals of 1 to 256 calls per stream, averaging roughly one sample per 128 calls. `[pm-145]` totals are 19.2 MHz elapsed ticks and sample counts per reporting window. Draw phases cover indexed arrays and eligibility, pipeline preparation, texture binding, uniform work including shader readiness and fog, then command recording. Chain samples cover successful native tile dispatch including linked continuations. Grid samples cover successful packed vertex and index filling after reservation. These are limited scopes with clock overhead and possible preemption. Do not sum them into thread CPU or infer GPU time.
- `[pm-geo]` contains recorded packet buffer sizes including padding, indexed array bytes sent or reused by the existing per-frame cache, and merged grid bytes already included in the vertex/index totals. Candidate bytes are a subset of sent bytes with a different source address, identical size (at least 24 bytes) and matching first, middle and last probes in a bounded same-frame table. Probe collisions and eviction are possible. Never skip a copy on that evidence. Sample and packet counters can cross reporter boundaries. Aggregate multiple windows and normalize by their own denominators.
- Optional automated replay starts **after** returning to the same paused checkpoint on a fresh boot with minus closed. Record once using [the existing tape actions](switch/tools/switch_remote.md#replay-and-abort) and preserve the latest tape locally under its exact name. End the recording paused. Use `python switch/tools/replay145.py --run "<path>/input-000001.r2i" --title <running-title-id> --build 4865 --mission 0 --craft 0031` for Hoth, substituting the real tape, title ID and build. The runner verifies the tape and active log, saves a screenshot, sends MINUS, RIGHT, UP, verifies Debug replay selection and sends A on 4865+, checks the armed CRC/count, then closes minus and collects evidence. Check the console on failure. No automatic checkpoint load or world/RNG restoration. Keep normal game pacing.
- For two completed tapes use `python switch/tools/benchmark145.py new.txt --replay 1 --previous old.txt --previous-replay 1` with the logged replay IDs. Compare only common input ranges for matching CRC/count and mission/craft. Inspect route, kills, objectives and screenshots. Reject divergent routes, interrupted or incomplete captures and unavailable groups. A recording alone does not establish determinism. Use ordinary flights until a hardware tape is validated.

### Prior research

The [SwitchWaker FIFO study](https://github.com/centollOS/SwitchWaker/blob/main/docs/FPS60_PLAN.md), [SSX benchmark](https://github.com/sBananz/SSXOnTourNX/blob/main/PORTING_PLAN.md), [LM-NX compiler study](https://github.com/StevensND/lm-nx/blob/main/docs/toolchain.md) and [MP2 map experiments](https://github.com/FurryLilManChild/MP2-nx/blob/main/docs/progress-log.md) inform these experiments. Their gains do not predict Hoth FPS. Keep 60 game updates per second as the target.

## Stage 144 hardware candidate

**Build 4862** [hardware NRO](build-switch/tmp/stage144/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage144/RL-NX-stage144-console.elf), [build log](build-switch/tmp/stage144/console.log), [hashes](build-switch/tmp/stage144/SHA256SUMS). FASTMEM on, probe off, deko3d, 4846 sample profile and section order. Rebuilt all 96 generated units. 25,838,422 bytes, SHA-256 `1024d7772a53168fa509bbcebfeb62229ec3e8c43ba55c9ab0ff4ce55e904eba`, ELF ID `856a638655e197afcf2b19a15e0a4bc7d595238c`. [Verified local backup of 4860](build-switch/tmp/pre-stage144/switch-backup.nro). Installed on 192.168.4.24. Both staged and installed files passed full readback. Preserved 4860 as `RogueLeader-NX.4860.bak` on the SD card. Settings unchanged. [Deployment receipt](build-switch/tmp/stage144/deployment.json).

[Probe 4861 extended startup](build-switch/tmp/stage144/extended/log.txt) ran for 240 seconds in Ryujinx with 2,895 reported game frames. All 535,596 jobs completed by the last sample with zero backpressure, zero uniform mismatches across 152 reports and two clean shared-data checks. No checksum failure, wild guest access or fatal appeared. Ryujinx warned about the missing time-zone archive and slow GPU processing. Previous emulator settings and log restored byte for byte. This checks startup and attract scenes only.

**4860 findings.** Stock handheld, Death Star then Hoth, `LOGS 12192026-100613`. PROFILER was on from boot. Death Star averaged 56.58 FPS across 53 action windows with seven below 50 and a low of 44.5. Hoth averaged 44.27 across 124 windows, 39.97 at 2,600+ Aurora draws, with a 27.9 FPS low. These are roughly one-second windows. The log cannot identify individual explosions. No repeat of the checksum error in these two levels.

Use the profiled 4858 run (`LOGS 12192026-083908`) only to diagnose the regression. Restrict it to gameplay before the failed transition. Compare equal-weight groups of 500 GX draws by 200 Aurora draws in the same mission and craft, with at least 1,000 Aurora draws in action. In 23 shared heavy Hoth groups (2,600+), 4860 lost 19. FPS fell from 43.15 to 41.63 (+0.84 ms/frame). FIFO CPU rose by 0.89 ms, game by 0.10 ms, bridge fell by 0.29 ms and render rose by 0.01 ms. These spans overlap. Death Star moved from 57.49 to 57.07 FPS in 16 shared groups. Workload and sampling overhead limit attribution. GPU timing was off. Neither the compiler profile nor the producer changes were isolated.

**Automatic changes.** Restore the pre-143 `gx_fifo.cpp` and both [4846 build inputs](switch/profiles/4846/README.md). Keep the Stage 143 VM checks, fault context and guarded resource recovery. No new settings. On the Aurora FIFO thread, compare the previous shader layout with the new material before replacing the cached shader. Compare split material inputs in place, skip clearing unused scalar storage and copy only active words. Full uniform hits still require all matrix generations, hash and exact values. Probe compact texture keys most recently used first. Preserve both ways, palette and data versions, generation checks, pinned references and frame touches.

**Validation.** Run `python switch/tools/test_stage144.py` for 50,000 uniform cases and 100,000 texture probes with forced collisions. Both passed, including 12,248 texture hits. The Stage 143 host test now expects unlinked small writes to use the general burst path. Both loader recoveries, 12 rejection cases and 5,280 FIFO cases passed. Stage 138 through 142 replays and eight report tests passed.

### Next decision

1. Keep 4846 as the reference and 4858 as the last pre-regression comparison. Use one normal session on stock handheld, Death Star followed by the familiar Hoth route, PERF LOG on and PROFILER off. Leave the existing performance defaults on. Check explosions, textures, terrain, audio and transitions. No toggle sweep. The earlier `l07/00` failure still needs coverage when that mission comes up.
2. Compare against profiler-off `LOGS 12192026-081218` and `LOGS 12182026-185134`. Use `python switch/tools/hoth_compare.py <new-log> --previous <4858-log>`. Report shared heavy groups, FIFO and game CPU, frames over 33.4 and 50 ms, and Death Star seconds below 50 FPS. Reject a repeatable loss or a correctness regression. Credit smaller gains when consistent across workloads.
3. The profiled FIFO samples still put memory copying near 15% in Hoth. That includes different callers and waits in the denominator. FIFO return addresses in 4858 parts 018–024 and 4860 parts 009–011 put 46.8% and 45.7% of those copy samples in frame buffer push, and 29.6% and 28.4% in the split uniform writer. Prioritize avoiding repeated uploads there. Preserve mapped-buffer bounds, donor lifetime, frame ownership and exact byte comparisons. Earlier hand-written copy replacements lost to libc. If the game thread leads again, target tile construction and culling together. A return to the 4858 range still leaves about 4 ms per heavy frame to reach 16.67 ms, with a larger gap in the worst scenes.

## Stage 143 history (superseded by Stage 144)

**Build 4860** [hardware NRO](build-switch/tmp/stage143/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage143/RL-NX-stage143-console.elf), [build log](build-switch/tmp/stage143/console.log), [hashes](build-switch/tmp/stage143/SHA256SUMS). FASTMEM on, probe off, deko3d, 4858 sample profile and section order. 25,830,230 bytes, SHA-256 `0725eeb35654afd236beaa16fcbc39f0a840aed32d545212b5f534871668ce5a`, ELF ID `00cf4bbb61651779a2e280384926d829e1f53125`. Installed on 192.168.4.24 with full staged and installed readback. Preserved 4858 as `RogueLeader-NX.4858.bak` on the SD card and a [verified local backup](build-switch/tmp/pre-stage143/switch-backup.nro). [Deployment receipt](build-switch/tmp/stage143/deployment.json). Settings unchanged.

[Probe 4859 startup](build-switch/tmp/stage143/smoke/log.txt) completed 120 s in Ryujinx with 582 game frames across reported intervals. All 303,079 queued jobs executed with zero backpressure and no uniform mismatches across 53 split reports. One shared-data check ran with zero stale mappings or changed aliases. No checksum error, wild access or fatal was logged. The emulator warned about the missing time-zone archive and slow GPU processing. The prior emulator settings and log were restored byte for byte. This run did not exercise the failing mission transition.

Keep **4846** as the performance reference and **4858** as the verified rollback build. The new compiler inputs, small FIFO changes and load recovery are automatic. No menu changes. The existing STAGE 142 row still controls the previous runtime package. Keep OPT PACK, STAGE 142, UBO SPLIT, QUEUE FAST, QUEUE WAKE, RENDER CORE2 and PERF LOG on. Turn PROFILER back off after the sampling session.

**4858 at stock clocks** (`LOGS 12192026-081218`, profiler off). Hoth averaged 49.77 FPS over 6,438 action frames and 47.28 FPS at 2,600+ Aurora draws. At 3,600+ draws it averaged 39.25 FPS. Death Star averaged 58.36 FPS over 3,051 action frames. Across 23 shared heavy draw groups, 4846 / 4856 / 4858 averaged 48.32 / 48.54 / 48.62 FPS. The group means for game CPU were 20.06 / 19.95 / 20.24 ms and bridge CPU 6.94 / 6.82 / 6.57 ms. Keep the smaller bridge savings. Overall performance remains effectively flat. CPU spans overlap. GPU timing was off.

**Load failure** (`LOGS 12192026-083908`). At 1121.713 s the guest reported a checksum mismatch for `l07/00`. Wild reads followed in 6 ms. Part 039 had zero game frames. The same sequence occurred on 4780 in `LOGS 12132026-200126`. Neither the profiler nor VM aliasing is established as the cause. The eight changed read-only pages were reported after the error. Exclude this session from profiler-off FPS baselines.

### Changes and acceptance

1. Check all 8,192 VM translations on shared-data reports and checksum errors. Snapshot live read-only alias changes on error. For the known GSWE64 load failure, cross-check the guest loader and retry from the mounted disc into private memory. Commit only verified data before the guest walks the directory. Watch for `[resource]` or the timestamped `resource` tag. An unexpected frame or failed validation leaves guest data untouched. The original corruption mechanism remains open.
2. Shorten the frequently sampled FIFO path for five-byte commands and unlinked 32-byte bursts. Keep wrap, breakpoint, linked and large packet behavior. The [4858 compiler inputs](switch/profiles/4858/README.md) merge gameplay with the previous baseline and refresh section placement. Among 387,474 mapped main-thread samples the leading non-wait sites were FIFO append (12,002), 7FD25E08 (8,545), plain tiles (8,433) and shadow filtering (5,472). These are sample counts, not frame savings.
3. Use one normal stock session, first Hoth on the familiar route and then the transition that previously froze. No toggle matrix. Verify game frames resume, visuals, audio, no wild accesses, and compare common heavy groups and slow frames with 4858 and 4846. Record any retry even if loading succeeds. A clean startup alone cannot prove recovery.
4. If heavy Hoth remains above 16.67 ms, focus on reducing work across tile construction, culling and FIFO submission together. Inspect generated register spills around 7FD264D4 before specializing calls. Preserve guest stack effects and interrupt exits. Attribute waits before treating them as removable CPU work. Use the existing captures first.

## Stage 142

**Hardware build 4858** [NRO](build-switch/tmp/stage142/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage142/RL-NX-stage142-console.elf), [build log](build-switch/tmp/stage142/console.log), [hashes](build-switch/tmp/stage142/SHA256SUMS). FASTMEM on, probe off, deko3d, 4846 Sample-PGO and section order. 25,834,326 bytes, SHA-256 `2f63efc57dfb810cf0967fb85ebdb1ecb18848382ff862b347c696447fd0edd6`, ELF ID `8434ce46483bc742d47d736188f0c6f644afef4c`. [4856 backup](build-switch/tmp/pre-stage142/switch-backup.nro) verified against its recorded SHA-256. Installed on 192.168.4.24. The staged and installed files both passed full readback. Preserved `RogueLeader-NX.4856.bak` on the SD card. Settings unchanged. [Deployment receipt](build-switch/tmp/stage142/deployment.json).

[Ryujinx probe 4857](build-switch/tmp/stage142/smoke/log.txt) completed 120 seconds of startup with 515 logged frames, zero uniform mismatches across 48 split windows and 298,436 jobs queued and executed with zero backpressure. All Stage 142 event totals were zero in startup. The emulator reported a missing time-zone archive and slow GPU processing. Settings and log restoration passed hash checks. Hoth coverage, visuals and hardware gains remain unverified.

**Stage 142 targets the game thread.** Keep 4846 as the reference and 4856 as the rollback. The existing Game menu row now reads STAGE 142 and still uses `R2_STAGE138`. It defaults on along with OPT PACK, UBO SPLIT, QUEUE FAST, QUEUE WAKE and RENDER CORE2. Saved overrides still apply. No new switches or settings migration.

### Why target Core 1

Stock Hoth flight on 4856, `LOGS 12192026-074210`, handheld 1020/460.8/1331 MHz. The 112 action windows use craft 0031 and PERF LOG. Thresholds are cumulative.

| Aurora draws/frame | Frames | Seconds | FPS | ms/frame | Over 33.4 ms |
|---|---:|---:|---:|---:|---:|
| 1,000+ | 5,713 | 113.16 | 50.49 | 19.81 | 3 |
| 2,600+ | 4,377 | 90.03 | 48.62 | 20.57 | 3 |
| 3,200+ | 1,083 | 25.33 | 42.75 | 23.39 | 2 |
| 3,600+ | 351 | 9.14 | 38.39 | 26.05 | 1 |

Heavy windows averaged 18.88, 19.97 and 12.54 CPU ms/frame on cores 0, 1 and 2. The 3.90 ms frame gap to 60 FPS grows to 9.38 ms in the last row. CPU work overlaps. GPU timing was off.

| 4856 vs prior build | Faster shared heavy groups | Frame delta | Game CPU | FIFO CPU | Bridge CPU | Render CPU |
|---|---:|---:|---:|---:|---:|---:|
| 4846 | 15/28 | -0.23 ms | +0.21 ms | -0.25 ms | -0.11 ms | +0.16 ms |
| 4854 | 15/26 | -0.30 ms | -0.13 ms | -0.68 ms | +0.46 ms | +0.16 ms |

Each pair equally weights shared 500 GX by 200 Aurora draw groups at 2,600+ Aurora draws. All-action GX-only matching also favored 4856 by 0.44 ms against 4846 and 1.05 ms against 4854. These small gains come from one flight. The 10,381,344 continued tiles and 12,749,792 packed draws show substantial coverage. Heavy windows averaged 1,995 grid submissions and 1,211 direct submissions per frame. The remaining scratch traffic warrants checking on hardware. The older 4846 profile also ranks the two strip emitters and shadow filter highly, but 4856 did not measure their self time.

### One game-thread package

- **Terrain strips.** In 7FCC3494 and 7FCC37DC, interpolate four signed bytes together using exact Q17 numerators and truncate toward zero. Retain floating-point color and blend, all seam choices, pointer rewinds and guest writes. PERF LOG reports `strip_x` and `strip_z` vertices and the `blended` subset including midpoint averages.
- **Terrain shadows.** Prove resident row and output spans once for up to 128 simple pixels. Stop before a rewind, compressed run or boundary. Preserve the two running filter values, signed overrides and sequential writes. `shadow_fast` and `shadow_scalar` count pixels inside the native filter.
- **FIFO producer.** Permit a linear raw reservation with a breakpoint strictly outside the reserved bytes while the reader is active and caught up. Count these reservations as `bp_space`. When recording unlinked or already stopped, copy committed scratch packets with their pending prefix straight into a linear MEM1 run. Keep the tail in the gather pipe. Wrap, linked watermark IRQs and uncertain cases retain the prior append path. `halted_bytes` includes read-disabled linked writes. `unlinked_bytes` measures display-list style writes. All [pm-142] counters publish in batches of 32 calls.

Host comparisons against the saved 4856 implementation passed 20,000 strips and 10,000 shadow cases. Another 568,480 FIFO cases covered all gather prefixes, sizes 32 through 3,584 and five reader modes. Separate guards covered breakpoints, watermarks, disabled package and wrap. Tile chains, grid, bridge, job ordering, uniform replay and eight reporting tests passed.

### Hardware decision

Run one ordinary handheld Hoth flight at stock clocks, with PERF LOG on and PROFILER, GPU TIMING, BRIDGE TIMING, 136 DETAIL and QUEUE TIMING off. No toggle sweep. Check terrain seams, shadows, object visibility, pacing and audio. Use `python switch/tools/hoth_compare.py "path/to/log.txt" --previous "E:/ROGUELEADER-NXLOGS/LOGS 12192026-074210/log.txt"` to compare against both 4846 and 4856.

Prioritize lower matched game CPU and frame time, then check 3,200+ draw windows, long frames and queue backpressure. Coverage alone earns no FPS credit. If game CPU still dominates, capture a separate fresh sample profile of Hoth and Death Star to rank model/material work around 7FD25E08 against terrain and simulation. Keep timing runs profiler-free. Refresh Sample-PGO and section order from representative samples only after validating the code paths. If Core 0 becomes limiting, inspect FIFO replay and draw preparation before further game-thread work. Sustain 16.67 ms in demanding scenes with unchanged gameplay and output before claiming 60 FPS.

## Stage 141

**Hardware build 4856 installed and verified on the Switch.** [NRO](build-switch/tmp/stage141/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage141/RL-NX-stage141-console.elf), [build log](build-switch/tmp/stage141/console.log), [hashes](build-switch/tmp/stage141/SHA256SUMS). FASTMEM on, probe off, deko3d with 4846 Sample-PGO and section order. 25,830,230 bytes, SHA-256 `b02b91db952eaa180f8a77d63ac04a853543cfa5489e4d33992ac80113aea299`, ELF ID `41c62a1cf822674d86e3054c5051859b4ea0189e`. [4854 backup](build-switch/tmp/pre-stage141/switch-backup.nro) downloaded and verified. Both staged and installed files on 192.168.4.24 passed full readback. Previous build preserved as `RogueLeader-NX.4854.bak`. Settings unchanged. [Deployment receipt](build-switch/tmp/stage141/deployment.json).

[Ryujinx probe 4855](build-switch/tmp/stage141/smoke/log.txt) completed 120 seconds of startup. It logged 591 frames, 360,768 packed draws, 302,095 jobs queued and executed, zero backpressure and zero uniform mismatches in 50 split windows. Startup had no terrain chains or packed grids. Ryujinx reported the missing time-zone archive. Emulator settings and log restoration passed hash checks. Hoth coverage, visuals and hardware gains remain unverified.

### What 4854 recovered

Stock handheld Hoth, `LOGS 12192026-070944`, CPU/GPU/EMC 1020/460.8/1331 MHz. The 114 action windows cover craft 0031 with PERF LOG and the default package enabled. The rows are cumulative thresholds.

| Aurora draws/frame | Frames | Seconds | FPS | ms/frame | Over 33.4 ms |
|---|---:|---:|---:|---:|---:|
| 1,000+ | 5,601 | 115.08 | 48.67 | 20.55 | 7 |
| 2,600+ | 4,539 | 96.98 | 46.81 | 21.37 | 6 |
| 3,200+ | 2,261 | 52.52 | 43.05 | 23.23 | 5 |
| 3,600+ | 553 | 15.18 | 36.42 | 27.46 | 4 |

Pairwise comparison uses equal weight per shared heavy group (500 GX draws by 200 Aurora draws, 2,600+ Aurora). Against 4852, 4854 won 29/31 groups and saved 0.83 ms/frame. Against 4846 it won 10/28 and cost 0.16 ms/frame. Group membership changes by pair. Matching GX alone across all action also favors 4846 by 0.56 ms. Keep 4846 as the reference.

| 23 heavy groups shared by all three | Frame ms | Game CPU ms | FIFO CPU ms | Bridge CPU ms | Render CPU ms |
|---|---:|---:|---:|---:|---:|
| 4846 | 20.35 | 19.75 | 17.07 | 6.83 | 5.60 |
| 4852 | 21.18 | 20.33 | 18.18 | 6.54 | 5.63 |
| 4854 | 20.39 | 19.29 | 17.35 | 6.22 | 5.46 |

4854 averaged 19.09, 19.29 and 11.69 ms of CPU work on cores 0, 1 and 2 respectively in those groups. These times overlap. GPU timing was off. The matched gap to 16.67 ms is 3.72 ms, rising to 10.79 ms in the raw 3,600+ sample. The 15,263,488 fused jobs and zero backpressure establish coverage. The remaining cost justifies work on both the game thread and FIFO.

### One default-on package

- **Game thread.** Continue the 7FCC0EBC material chain inside the existing 7FCC068C hook for up to 32 plain tiles per entry. This avoids repeated guest spills and reloads. Revalidate links and tile guards, stop on IRQ or rejection, and return r18 on the last completed tile so the caller resumes at the correct link.
- **Bridge and FIFO.** Let the bridge pack draws and grid runs up to 128 bytes into the 8 KiB ordered state block. This trades a small copy on the bridge for fewer FIFO jobs. Larger geometry keeps the two-payload route. Retain all publication and synchronization boundaries. Specialize grid replay for format 0 triangle strips through the shared draw code, preserving depth, projection, NBT and capacity handling. Keep thread placement unchanged.
- **Observability.** The existing STAGE 141 row uses `R2_STAGE138`. PERF LOG adds `[pm-141]`. The `chain` counter counts additional tiles, `small_draw` and `small_grid` count packed submissions, and `blocks` counts all state blocks applied, including standalone and fused blocks. Counters publish every 32 calls. Packed submissions can reduce pm-140 counts. Use pm-139 for tile and row totals. Job counts alone cannot establish a frame-time improvement.

Host checks matched 20,000 guest tiles, 60,000 guarded rejections and 2,000 chain prefixes, including pending interrupts, mid-chain rejection and the bound. Across 10,000 synthetic sequences, the unfused queue used 28,328 jobs, the Stage 140 control used 19,930 and Stage 141 used 6,139 with identical ordered events under source reuse and forced drains. Grid, bridge, uniform, packet, shader layout, terrain rewind and eight PERF LOG checks passed.

### Hardware decision

Run one stock Hoth flight with settings unchanged. Compare 4846 and 4854 using the command in [AGENTS.md](AGENTS.md#stage-141-hardware-test). Check game and FIFO CPU reductions against bridge cost, matched frame time, GX-only groups, long intervals and the busiest windows. Inspect snow seams, shadows, texture changes, depth, HUD, audio and mission transitions. Keep small repeatable savings. If game time still leads, target the outer bucket construction and model call sites. If FIFO leads, inspect dirty-state uniform preparation and draw construction before adding more batching.

## Stage 140

**Build 4854 installed and verified on the Switch.** [NRO](build-switch/tmp/stage140/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage140/RL-NX-stage140-console.elf), [build log](build-switch/tmp/stage140/console.log), [hashes](build-switch/tmp/stage140/SHA256SUMS). FASTMEM on, probe off, deko3d with 4846 Sample-PGO and section order. 25,826,134 bytes, SHA-256 `3b99669f2fa367f1aee0d7ce29bf5f0c8c52d0e176301c1d6980c9568bed9021`, ELF ID `089c99ce107f55fc97ffc1a41f14e4350e092c40`. [Installed 4852 backup](build-switch/tmp/pre-stage140/switch-backup.nro) verified locally. Both staged and installed files on 192.168.4.24 passed full readback. Previous build preserved as `RogueLeader-NX.4852.bak`. [Deployment receipt](build-switch/tmp/stage140/deployment.json). Settings unchanged.

[Probe 4853](build-switch/tmp/stage140/smoke/log.txt) completed 120 seconds in Ryujinx. It logged 645 frames, 145,856 fused draws, 283,456 fused meshes, zero uniform mismatches in 61 reporting windows and no grid jobs during startup. All 687,419 queued jobs completed by the last sample. Ryujinx reported a missing time-zone archive. Settings and log restoration verified by hash. The subsequent hardware timing and coverage appear in Stage 141 above.

**4846 remains the stock reference.** Build 4852 ran at 1020 / 460.8 / 1331 MHz in `LOGS 12182026-233606`. Hoth had a heavier route, including 58.72 s at 3,200+ Aurora draws compared with 29.36 s on 4846. Compare action windows separately from menus and cinematics.

| Action FPS | 4846 | 4852 |
|---|---:|---:|
| Hoth 1,000+ | 51.34 | 46.61 |
| Hoth 2,600+ | 48.45 | 44.95 |
| Hoth 3,200+ | 43.29 | 41.38 |
| Hoth 3,600+ | 39.26 | 36.44 |
| Death Star 1,000+ | 59.07 | 58.06 |

Across 28 shared heavy groups (500 GX by 200 Aurora draws, equal group weight), 4846 to 4852 went from 48.60 to 46.67 FPS, adding 0.85 ms/frame. FIFO CPU rose 17.27 to 18.41 ms and game CPU rose 20.03 to 20.45 ms. Bridge CPU fell 6.92 to 6.68 ms. Against 4849 repeat in a separate 30-group comparison, bridge CPU fell 0.89 ms while frame time rose 0.57 ms. Thread times overlap. GPU timing was off. Hoth recorded 18 game intervals over 33.4 ms versus 8 on 4846. Death Star was closer after matching, 58.60 versus 58.89 FPS. Draw groups reduce route bias but do not reproduce identical scenes.

Stage 139 reached 10,969,024 native tiles and 10,430,620 queued rows. Only 4,592,677 rows took the bulk append, with 5,835,648 scalar rows and 6,423,712 isolated strip observations. State and layout rejects were zero. Counts are approximate because publication is batched.

Run `python switch/tools/hoth_compare.py "path/to/log.txt" --previous "E:/ROGUELEADER-NXLOGS/LOGS 12182026-233606/log.txt"` to compare both references. Each pair uses its own shared groups. The first comparison is always against 4846.

### Consolidated changes

- **Producer.** Write XF/BP headers and grid bytes in one reservation after the final tile guard. Keep scratch fallback, guest stack and FP state, original traversal and shadow paths. Restore next-link prefetch alongside self-link reuse.
- **Bridge and FIFO.** Send pending state and eligible draw, grid or retained mesh in one existing native job. Both variable payloads are copied before publication. Preserve standalone state flushes, immediate mode, barriers, and separate submissions above 1 MiB. Keep the bridge on Core 2 with the existing render placement. No extra worker or new synchronization.
- **Renderer.** Accept a complete isolated row and the last row after a dirty draw using the same layout and merge guards. Write packed vertices directly into frame storage. Use the last source triangle for depth tracking. Keep scalar fallback for incompatible draws.
- **Measurement.** The existing default-on row becomes STAGE 140, retaining `R2_STAGE138`. PERF LOG adds `[pm-140]` draw, grid and mesh counts, each representing one avoided standalone state job. Stage 139 runs and bulk now include successful one-row submissions and appends. Single/split describe adjacent bytes, not rejection. Totals can lag by 31 events per counter.

### Validation

The [host queue test](switch/tools/test_stage140_jobs.py) replayed 10,000 synthetic submissions with the same ordered output in immediate, separate, fused and forced-drain modes. Jobs fell from 20,828 to 12,430 in that workload. This measures dispatch count only. Host checks also passed 20,000 generated tile comparisons, 60,000 rejected tiles, 5,000 scanner/append and 5,000 bridge cases including single rows, 40,000 grid packets, 200,000 simulated uniform draws, 685 cached shader modules, terrain rewinds and eight report tests. Packet checks passed 113,696 cases plus guards and all IMAGE3 addresses.

## Stage 139 consolidated candidate

**Build 4852 was installed and tested.** [Hardware NRO](build-switch/tmp/stage139/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage139/RL-NX-stage139-console.elf), [build log](build-switch/tmp/stage139/console.log), [deployment receipt](build-switch/tmp/stage139/deployment.json). FASTMEM on, probe off, deko3d with the 4846 compiler profile and section order. 25,822,038 bytes, SHA-256 `6ba19fbd9f864973bc9a939991278236f8ec51ad2f685624304cd9ed1d5cfd0e`, ELF ID `4c9ff50334ddfcd83494c34f5ee77b9d379affd5`. Both staged and installed files passed full readback. Previous NRO saved as `RogueLeader-NX.4849.bak` and [local backup](build-switch/tmp/pre-stage139/switch-backup.nro). Settings unchanged. Results are recorded above.

**Keep 4846 as the stock baseline.** Two 4849 flights reproduced a small loss in matched heavy windows. The new candidate targets the tile caller, bridge and FIFO together. It uses the existing default-on Game row, now labeled **STAGE 139**. Its persisted key remains `R2_STAGE138` so an existing explicit preference is respected. Leave the five Stage 137 defaults and PERF LOG on. Keep diagnostic timings and profiling off. No new menu rows or settings migration.

### Evidence from 4849

| Hoth action, craft 0031 | 4846 reference | 4849 first | 4849 repeat |
|---|---:|---:|---:|
| Frames | 7,508 | 6,024 | 5,883 |
| FPS | 51.34 | 48.49 | 48.14 |
| FPS at 2,600+ Aurora draws | 48.45 | 46.28 | 45.87 |
| Seconds at 3,200+ Aurora draws | 29.36 | 50.59 | 55.64 |
| FPS across 23 common heavy groups | 48.04 | 46.81 | 47.20 |
| Game CPU ms, matched | 20.53 | 20.08 | 20.19 |
| FIFO CPU ms, matched | 17.49 | 18.16 | 18.24 |
| Bridge CPU ms, matched | 7.11 | 7.69 | 7.62 |

[Reference](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-185134/log.txt>), [first](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-224907/log.txt>) and [repeat](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-225746/log.txt>) used the same handheld clock profile. Use the action selection below, bucket heavy windows by 500 GX and 200 Aurora draws, and give equal weight to each shared group's elapsed ms/frame before inversion. Pairwise comparisons use different intersections. The two candidates cost 0.55 and 0.37 ms more across the three-way intersection. First battle action remained close to the cap at 59.07 vs 59.41 FPS. Thread times overlap. GPU timing was off. These observations cannot isolate the contribution of any one change.

Across 11,907 Hoth action frames, 4849 reported 23,390,048 emitter calls, zero successful raw mesh batches, zero direct QPS bytes and zero mesh index rebases. The old matcher required full fixed groups, excluded single-row shapes and rejected every normal attribute. Its success-only counters cannot identify which condition dominated on hardware. QPS is a separate path. The Stage 138 game-side savings and uniform reuse remain worth checking.

### What changes in 139

- [Native tile submission](src/runtime/hle_hot_culling.cpp) hooks 7FCC068C. It checks resident data, shadow mask, callbacks, interrupt state and actual table targets before committing. Plain tiles emit optional XF and BP state plus geometry in one FIFO reservation. Preserve stack writes, register effects, guest cache updates, FIFO mirroring and gather tails. Special tiles use the regenerated original. The enclosing 7FCC0A00 traversal remains generated.
- [Run scanner](src/runtime/hw/grid_run.h) replaces the failed raw mesh lookup. It accepts up to 16 consecutive complete 4, 6, 10 or 18 vertex strips with stride eight, stopping at the first other command or incomplete row. Scalar handling covers isolated rows. A rejected run is dispatched once without repeatedly scanning its suffixes.
- [Bridge](src/runtime/gfx/gx_bridge.cpp) computes four independent 16-bit index peaks using NEON on the existing bridge worker, including eligible indexed XYZ normals. It checks mapped ranges before array sends and queues one owned snapshot. Original state order and guest command bytes remain intact. No thread affinity or shader layout changes.
- [FIFO](extern/aurora/lib/gx/command_processor.cpp) appends compatible rows to a clean indexed draw with one index reservation and one vertex upload. Restart winding for each row and retain the final depth reference. Dirty, unmergeable and capacity-limited draws use the existing ordered path. No new helper wakes or asynchronous guest reads.

### Stage 139 verification

The [tile differential](switch/tools/test_stage139_tile.py) compared 20,000 randomized cases against the local regenerated function, including guest registers, stack, cache and emitted bytes. Another 60,000 cases rejected before writes. Both sides share a separately tested emitter. The [strip replay](switch/tools/test_stage139_grid.py) covered 5,000 mixed runs with all byte splits, index winding, depth references and capacity guards. The [bridge replay](switch/tools/test_stage139_bridge.py) covered 5,000 runs with independent attribute indices and repeat sends. These are host simulations. Earlier regressions passed for 40,000 grids, 200,000 uniform draws, 113,696 packet combinations, terrain rewinds, 630 cached shader layouts and eight PERF LOG tests.

[Probe 4851](build-switch/tmp/stage139/RL-NX-stage139-probe.nro) completed a [120-second Ryujinx startup test](build-switch/tmp/stage139/smoke/log.txt) with 45 windows, 509 reported frames, approximately 128,818 CPU uniform comparisons and zero reported mismatches. The intro exercised other-stride fallback and no terrain emitters. Ryujinx reported its missing time-zone archive and GPU waits. Previous emulator settings and log were restored and hash checked. Probe builds are emulator-only.

### One-flight check

Use `python switch/tools/hoth_compare.py "path/to/log.txt"`. Check `[pm-139]` alongside `[pm-pace]`. Each event publishes in groups of 32 calls, so short windows can lag. Producer counters and raw observations have different scopes. Other geometry can use the same strip format.

| Fields | Meaning |
|---|---|
| tile, emit4/6/10/18, direct | Native tile calls, grid emitter calls by vertices per row, direct ring reservations |
| stride, split, single | Other stride, insufficient following bytes or another ungrouped strip, isolated command |
| state, layout | Run rejected by bridge state or by layout / array bounds |
| runs, queued | Accepted jobs and their total source rows |
| bulk, replay | Rows appended together and rows consumed individually, including state-establishing draws |

The old `pm-138 grid_hits/grid_new` counters are retired for this path. Use queued and bulk for coverage. Compare matched CPU and frame costs against 4846, plus raw and GX-only results in case Aurora draw counts change. Check tile seams, textures, lighting, depth, HUD, audio and transitions. The Stage 140 section records the 4852 results.

## Decision

**Build 4846 is the hardware baseline.** Keep its NRO and matching ELF for comparisons. The v0.2.4 release rebuild uses the same performance code, default settings, generated functions, compiler profile and section order. Release build **4847** has the same executable code as 4846. Only version strings, timestamps and build IDs differ. The following results belong to 4846.

| Stock handheld gameplay | Five off | Five on | Enabled frame cost |
|---|---:|---:|---:|
| First flight, craft 0023 | 54.36 FPS | 59.07 FPS | 16.93 ms |
| Hoth, craft 0031 | 40.80 FPS | 49.92 FPS | 20.03 ms |
| Hoth, 2,600+ Aurora draws | 38.22 FPS | 47.23 FPS | 21.17 ms |
| Hoth, 3,200+ Aurora draws | 34.74 FPS | 43.11 FPS | 23.20 ms |

The enabled Hoth flight had 17 of 10,027 frames over 33.4 ms (0.17%), down from 185 of 6,947 (2.66%). Frames over 50 ms persisted (10 versus 11). Heavy Hoth still needs about 4.50 ms/frame to average 60 FPS. GPU timing was off. These flights do not establish sustained 60 FPS or full visual correctness.

**Method.** Compare the [off capture](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-184204/log.txt>) and [on capture](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-185134/log.txt>) at CPU 1020, GPU 460.8 and EMC 1331 MHz. Use PERF LOG window end times 212–262 and 284–455.3 seconds for off, 42–96 and 111–313 seconds for on. Require at least 1,000 Aurora draws/frame. Divide total frames by summed durations. Both missions share a level ID, so use craft markers and log order.

With the grouping method below, all 42 shared heavy groups improved (37.37 to 46.17 FPS). Excluding windows with shader compilation or a backlog leaves 35 wins in 35 groups (37.67 to 46.25). Against 4844 with its queue changes enabled, 4846 won 24 of 31 shared groups (46.04 to 47.09 FPS). Different routes, warmer shaders and queue timing on 4844 limit attribution. Each comparison uses its own common groups.

**Stage 137 consolidated build** — [Hardware NRO](build-switch/tmp/stage137/RogueLeader-NX.nro) and [matching ELF](build-switch/tmp/stage137/RL-NX-stage137-console.elf). Build 4846, FASTMEM probe off, 25,805,654 bytes, ELF ID `f79520fdc4f5a1860a03e421ea45bd1413c18e6f`, SHA-256 `9ea400aa8ec15c5e311e6dea0d81e54070d557ddcc020b2cd062fc45e1a0e4db`. [Successful hardware build log](build-switch/tmp/stage137/resume.log) after reducing compiler concurrency. [Build 4846 installed and verified](build-switch/tmp/stage137/deployment.json) on the test console at /switch/RogueLeader-NX/RogueLeader-NX.nro. Both staged and installed files matched the local NRO byte for byte. The previous build is preserved beside it as RogueLeader-NX.4844.bak.

[Probe 4845 with diagnostics](build-switch/tmp/stage137/smoke-all/log.txt) ran for 120 seconds. All 32 reported comparison windows had zero CPU uniform mismatches. No direct terrain bytes appeared during startup. [Legacy settings smoke](build-switch/tmp/stage137/smoke-defaults/log.txt) reached 6,960 frames over a 180-second run with the new defaults. Ryujinx reported a missing time-zone archive and syncpoint delays in the detailed run. [Host validation](build-switch/tmp/stage137/validate.py) checked 215 generated shader modules and terrain rewind addressing. The console build further restricts direct array reads to mapped MEM1 and rejects reversed FIFO windows. Packet tests passed again after those guards. The subsequent hardware measurements are summarized above.

Play normally at stock clocks. QUEUE FAST, QUEUE WAKE, RENDER CORE2, UBO SPLIT and OPT PACK default on. QUEUE TIMING and 136 DETAIL default off. Existing pre-137 experiment values are superseded until settings.cfg is saved with R2_137_PACK. Other saved options survive. Keep PERF LOG enabled and PROFILER, BRIDGE TIMING and GPU TIMING disabled for ordinary play. The pack changes FIFO reservations, array growth, texture membership and mip checks, and GPU material reuse. Disabling OPT PACK still leaves the two-binding shader layout, native leaf changes, direct physical array lookup, compiler profile and code placement in place. Restore the complete 4844 NRO for binary rollback.

**Earlier queue comparison** — [4844 Hoth](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-153641/log.txt>) improved from 40.75 to 46.42 FPS across 30 common heavy workload groups with all three queue changes together. The matched frame cost is 21.54 ms, about 4.87 ms above budget. Both runs included QUEUE TIMING and excluded UBO SPLIT. There is no isolated attribution to an individual queue switch. [Results and methods](60FPS-PLAN.md#build-4844-hoth-results).

## Build 4844 Hoth results

[Original log](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-153641/log.txt>) and [action windows](build-switch/tmp/stage136d2/Hoth-4844.csv). Two flights separated by a restart in one boot, level IDs 22 and 3. Both enabled PERF LOG and QUEUE TIMING. PROFILER, GPU TIMING, 136 DETAIL and UBO SPLIT were off. Stock CPU, GPU and memory clocks. The second run can benefit from warm caches and differences in play.

| Measure | Queue changes off | FAST + WAKE + CORE2 |
|---|---:|---:|
| Action frames / seconds | 5,083 / 117.34 | 6,943 / 144.42 |
| Action FPS | 43.32 | 48.07 |
| 2,600+ Aurora draws, FPS | 40.53 | 45.89 |
| 2,600+ draws, ms/frame | 24.67 | 21.79 |
| 2,600+ draws, frames over 33.4 ms | 90 / 3,775 | 7 / 5,382 |
| 3,200+ draws, FPS | 36.41 | 42.19 |
| Matched heavy FPS | 40.75 | 46.42 |
| Matched heavy ms/frame | 24.54 | 21.54 |

For 2,600+ draws, group windows by Aurora draws in steps of 200 and GX draws in steps of 500. Sum elapsed time and frames within each group, then average the 30 shared group costs equally and invert. All 30 favored the bundle. With steps of 100 and 250, 35 of 36 favored it. These are workload controls, not identical replays. The remaining matched gap is **4.87 ms/frame**. The slowest workloads need more.

Queue acquisition fell from about 4.03 ms/frame to zero on direct submissions. Most of the old acquisition estimate was off CPU. Event signal-to-return time overlaps other work. Do not add it to the improvement or interpret it as free savings. Some per-thread window estimates exceed a single core, so use elapsed game throughput as the decision metric. This capture supplies no new GPU measurements.

## Stage 137 implementation

- **Model and terrain.** The object-cull leaf called by 7FD25E08 transposes the three big-endian model rows in NEON registers. The terrain strip emitter resolves color and both sides of a possible vertex row rewind as spans, retaining checked per-vertex reads across pages. The generated callers 7FD25E08, 7FCC068C and 7FCC0A00_orig remain in place. No whole-function replacement is claimed.
- **FIFO.** Eligible grid, terrain and quad packets write directly into an unpublished contiguous raw ring window. Commit mirrors complete bursts to MEM1 and keeps the partial gather tail. Breakpoints, wraps, insufficient space, incompatible CP state and oracle I/O keep the scratch path. [Host test](build-switch/tmp/stage137/tests.py) checked 113,696 length/prefix combinations plus fallback guards and the texture membership index.
- **GX bridge.** Track demand in 256-byte increments and grow on actual resends. Use direct in-range RAM and retain physical resolution otherwise. A bitmap tracks exact IMAGE3 copy destinations. Dirty sampler changes only when their effective mip request changes. Preserve image, palette, movie, copy and frame invalidations.
- **GPU uniforms.** Ordinary eligible shaders bind two independently addressed views of the frame uniform buffer. Binding 0 reads the 1,584-byte changing prefix. Binding 1 reads material fields at their original offsets from a complete same-frame allocation with the matching material key. Misses bind the full block twice. Both direct and compatibility packets carry both offsets. Native scene and uber shaders retain their existing reads. Modified WGSL has a different deko source hash, so first-use shader compilation may affect smoothness. No manual cache clearing. A detail comparison checks the CPU serializer, not GPU output.
- **Scheduling and compiler.** Promote the measured queue bundle and retain the smaller 4842 material optimization. Merge 15,993 generated-code line samples across 1,129 symbols from 4840 profiles 003–005 with the older Stage 133 profile. Order hot sections from the same capture with .crt0 first. [Mapping script](build-switch/tmp/stage137/pg.py), [merged profile](build-switch/tmp/stage137/combined.prof) and [section order](build-switch/tmp/stage137/order.txt). Sampled waits are not CPU savings.

## Controls and diagnostics

Minus → Game retains independent rollback controls. OPT PACK (R2_137_PACK) controls the grouped fast paths described above. UBO SPLIT requires UNIFORM DIRECT. A fresh install enables all five performance switches. For older saved 136 settings with no pack key, use the new defaults until the next menu save. Other options are preserved. No manual configuration sequence is needed.

| Row | Key | What changes |
|---|---|---|
| QUEUE FAST | `R2_136_FAST` | Only the registered FIFO producer can publish begin, encode and end items directly into the same bounded ring. A nonblocking atomic admission check keeps one producer at a time. Overlap, full capacity, legacy CV waiters, alternate producers, sync and shutdown use the locked path. The consumer retains its mutex. |
| QUEUE WAKE | `R2_136_WAKE` | Auto-clear UEvent signal after publication, with an occupancy recheck before parking. A 50 ms safety timeout replaces 1 ms idle polling. An attached native helper retains 1 ms service. Fast alone uses the same event with the 1 ms timeout so it can publish independently of the consumer mutex. |
| RENDER CORE2 | `R2_136_CORE2` | Request render worker mask 0x4 when allowed. Off restores the selected affinity policy, normally 0x5. Check THREAD actual mask and return codes at each change. Watch GX bridge interference. |
| OPT PACK | `R2_137_PACK` | FIFO reservations, array growth, texture checks and eligible GPU material reuse. |
| QUEUE TIMING | `R2_136_QUEUE` | Diagnostic only. Adds acquisition, ownership, CPU and wake observations to PERF LOG. |
| UBO SPLIT | `R2_136_SPLIT` | CPU material cache and, with OPT PACK, GPU reuse. Requires UNIFORM DIRECT, default on. |
| 136 DETAIL | `R2_136_DETAIL` | Expensive tracing and optional uniform verification. Keep off for queue work. |

## Build 4842 Hoth findings

[Hardware log](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-150356/log.txt>) and [action windows](build-switch/tmp/stage136cd/Hoth-4842-windows.csv). Build 4842 captured 22,760 action frames with PERF LOG on, CPU profiler, GPU and bridge timing off. Stock handheld clocks were confirmed. The first attempt reports level 22 and subsequent attempts report 3. Match action windows across both IDs.

| Setting | Action FPS | 2600+ FPS | Matched FPS | Matched FIFO CPU ms |
|---|---:|---:|---:|---:|
| Off | 42.18 | 39.64 | 41.22 | 17.87 |
| UBO SPLIT | 43.57 | 40.92 | 41.65 | 17.73 |
| OPT PACK | `R2_137_PACK` | FIFO reservations, array growth, texture checks and eligible GPU material reuse. |
| QUEUE TIMING | 43.60 | 40.58 | 40.38 | 18.23 |
| Split + detail | 35.43 | 33.14 | 33.87 | 22.52 |

Across the four attempts, 16 common groups using 200 Aurora / 500 GX draw widths gave a **0.43 FPS** improvement with split and 0.14 ms less FIFO CPU per frame. Matching only by 100 Aurora draws gave essentially flat results. One run each cannot resolve the effect. Keep split as a candidate and retest it both independently and with the best queue setting.

- Split validation recorded approximately 9,339,359 gameplay comparisons with zero reported mismatches. Material reuse reached 85.8%, but complete range reuse and bytes avoided were zero. Extreme frames staged about 6.82 MB of uniforms. Consider separate GPU bindings only if subsequent profiles still justify shader and cache changes.
- Across 120 extreme queue windows, lock acquisition on push averaged **4.147 ms/frame**. Begin accounted for 3.116, encode 0.938 and end 0.093. Median window average was 4.18 ms, with 10th to 90th percentiles of 3.83–4.63. Peak depth was 18/256 and full waits were zero. Consumer empty waits averaged 14.62 ms. Do not increase capacity based on this evidence.
- Acquisition includes scheduling and uncontended overhead. Its sum across pushes is not a predicted wall-time gain. The earlier sampled lock stacks ranked encode first by stack frequency. These direct timings rank begin first by duration.
- Extreme baseline game and FIFO CPU were 22.75 and 18.76 ms/frame. Registered total was 57.29 against 50 ms. Elapsed time was 25.23 against 16.67 ms. The CPU and elapsed deficits overlap. Game-side work remains a priority even if queue latency falls.

### Reading the log

Run `python -I switch/tools/perf_report.py log.txt`. Use configuration labels such as `136=fast+wake+core2+split+pack`. Skip changing, mixed, panel and transition windows. Use time bounds for repeated configurations. Menu timestamps and PERF LOG have different origins, so the parser tracks switches in log order. Keep the first and last partial windows out of comparisons.

- `[pm-queue]` reports per-frame pushes, acquisition times, per-item breakdown, capacity and legacy condition waits. Fast publishes contribute zero mutex acquisition, but still cost CPU. Check actual throughput with timing off. Depth is measured just after publication.
- `[pm-lock]` separates fast, fallback, immediate and contended paths. A failed try_lock followed by a blocking lock counts as contended. Fallback is a subset of locked submissions. Hold spans exclude condition waits. Off-CPU is a clamped estimate using thread tick deltas across acquisition, including scheduling and sampling error. Check cpu_samples, especially on older firmware. The instrumentation itself changes costs.
- `[pm-wake]` records event parks, failed waits including timeouts, signals, matched wake samples, elapsed signal-to-return lag and render-item core observations. Use mean_lag_us and max_lag_us. Observations count items rather than CPU residency. Compare park_ms with the old empty_ms separately.
- A drop in push_ms without faster gameplay can mean that work moved elsewhere. Look for lower CPU demand, more consistent tails and unchanged audio as well as FPS.

## Build 4840 findings

[Eight Hoth runs](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-125127/log.txt>) and [profile plus clean retest](<E:/ROGUELEADER-NXLOGS/LOGS 12182026-132418/log.txt>) used handheld 1020/460.8/1331 MHz. Use log order to correlate menu events and PERF LOG because their time origins differ. Hoth reported level 22 initially and 3 after restart. Include both when reviewing these sessions. Use action windows only.

| 136B configuration | Raw action FPS | Matched FPS |
|---|---:|---:|
| Off | 43.29 | 41.58 |
| FIFO WINDOW | 42.98 | 41.44 |
| TEX REUSE | 41.43 | 41.21 |
| LAYOUT MASK | 42.80 | 41.42 |
| INDEX REUSE | 41.53 | 41.76 |
| FAST DRAW | 41.43 | 41.93 |
| All | 40.62 | 41.27 |
| All with detail | 39.23 | 39.37 |

[Comparison CSV](build-switch/tmp/stage136/Hoth-4840.csv). For matching, restrict to 2600+ Aurora draws. Group by floor(au_draws/200) and floor(GX draws/500). Within each cell use summed duration over summed frames. Average ms/frame equally across cells shared by every run, then convert to FPS. These eight runs shared 16 cells. One run per setting, route variation, run order and sensitivity to bin width limit inference. The five paths showed no dependable gain and were removed. Detail carries substantial overhead.

The two clean runs gave **39.74 and 39.30 FPS** over all 2600+ windows. A separate three-way match of both controls and the profiled attempt gave 39.96 and 39.65 FPS for the controls. Its 16 shared cells differ from the earlier eight-way comparison. The latest matched control took 25.22 ms/frame and 56.91 registered CPU ms/frame. Game used 22.48, FIFO 18.59, bridge 8.00 and render 5.70 CPU ms/frame. The two deficits are **8.55 ms elapsed** and **6.91 ms aggregate CPU**. They overlap. The bridge rose from 7.51 to 8.00 across these controls. Progressive degradation remains unproven.

### Where the time went

[Symbolicated profile](build-switch/tmp/stage136/Hoth-132418-profile.txt) and [copy sites](build-switch/tmp/stage136/Hoth-132418-copies.txt) use the [4840 console ELF](build-switch/tmp/stage136/RL-NX-stage136-console.elf) with profiles 003–005. The middle 90 seconds contained 3,823 frames and 625,786 samples with zero failures or drops. Sampled wall time includes waits. These numbers describe costs, not guaranteed savings.

- FIFO `memmove` sampled at 3.276 ms/frame. General staging contributed 1.272, matrix copies 1.159, lighting 0.458 and post-transform matrices 0.059. Uniform construction and filling added 1.011 and 0.957 in self samples. The earlier detailed run staged 6.76 MB of uniforms per extreme frame, with 1,754 of 2,191 eligible consecutive keys differing only in matrix generations.
- FIFO lock arbitration sampled at 1.279 ms/frame. Captured queue push lock stacks split 71.1% encode, 25.5% begin and 3.3% end. Zero observed full-queue stalls in the earlier detail run cannot rule out mutex delay.
- Bridge array and texture preparation sampled at 2.360 and 2.020 ms/frame versus 0.542 in copies. Earlier logical array traffic was 3.11 MB sent versus 1.65 MB requested. Measure useful read-ahead before trimming sends.
- Game `gxNativeFifoAppend`, `burst32` and `gxGatherBurst` account for about 1.41 ms/frame together. Model renderer `7FD25E08` sampled at 0.669, Hoth tile renderer `7FCC068C` at 0.612 and terrain traversal `7FCC0A00_orig` at 0.264. Synchronization waits need separate attribution. GPU timing was off in both new captures.

## What the console measured

[Stage 134 capture, build 4829](<E:/ROGUELEADER-NXLOGS/LOGS 12142026-200257/log.txt>) reports handheld CPU 1020 MHz, GPU 460 MHz (460.8 profile), EMC 1331 MHz and profiling, performance logging and GPU timing enabled. Keep 720p output and full visual, simulation and audio fidelity.

### Historical throughput

These are the existing Stage 134 summary figures across workloads. The last column uses the reported frame time minus 1000/60. It measures the elapsed-time gap, independent of how much CPU work overlaps.

| Draws | Game FPS | ms/frame | Gap to 60 (ms) |
|---|---:|---:|---:|
| 1000–1799 | 57.74 | 17.32 | 0.65 |
| 1800–2599 | 48.71 | 20.53 | 3.86 |
| 2600+ | 39.86 | 25.09 | 8.42 |

### Corrected GPU measurements

[GPU timing implementation](switch/deko/gpu_timing.cpp#L149) records one frame roughly every 120 frames. Every fifth sample adds per-draw waits. Separate the summary lines tagged `(draw probe)` before computing ordinary means. Use one `gpu time #… frame …` summary per sampled frame, grouped by its own draw count. Ignore detail lines. Span runs from the first pass to present and includes gaps. Pass time sums timestamp intervals ending at a pass end. All times below are arithmetic means in ms, rounded independently.

| Draws | Ordinary n | Span | Passes | Gaps | Probe n | Probe span |
|---|---:|---:|---:|---:|---:|---:|
| 1000–1799 | 57 | 6.26 | 4.90 | 1.36 | 12 | 29.31 |
| 1800–2599 | 73 | 7.28 | 5.42 | 1.87 | 18 | 47.05 |
| 2600+ | 85 | 8.78 | 6.35 | 2.43 | 21 | 57.38 |

The largest ordinary span was 14.73 ms. All 215 ordinary spans fit the frame budget. The previous 9.56 / 14.88 / 18.26 ms figures are superseded for ordinary GPU comparisons. Their exact aggregation is unverified. Sparse samples can miss spikes, and filtering GPU summaries leaves probe stalls in the surrounding CPU and FPS windows. Use a separate timing-off run to establish gameplay speed.

### Level 22 CPU demand

Recalculated from the same capture using only `lvl=22`. Match [performance windows](switch/src/perfmon_switch.cpp#L311) by timestamp and group by `[pm-gx] au_draws`, the window average. These windows have a different population from both the historical summary and individual GPU samples.

| au_draws | Windows | Game frames | FPS | Core 0 | Core 1 | Core 2 | Unassigned | Total CPU ms/frame |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1000–1799 | 97 | 5,698 | 58.42 | 11.46 | 14.61 | 4.06 | 3.36 | 33.49 |
| 1800–2599 | 218 | 10,750 | 48.80 | 16.57 | 19.30 | 6.38 | 4.80 | 47.05 |
| 2600+ | 316 | 12,729 | 39.79 | 21.41 | 22.67 | 7.95 | 6.28 | 58.31 |

- FPS = total game frames / total duration in seconds. For each [registered CPU bucket](switch/src/perfmon_switch.cpp#L378), ms/frame = sum(percent × duration in seconds × 10) / total game frames. Sum before rounding.
- Pinned totals count registered threads with stable single-core affinity. Multi-core and changed masks contribute to unassigned time. Thread roles overlap these buckets. Count each tick once. Core 2 availability needs direct measurement.
- Three cores provide at most 50 CPU ms per game frame at 60 FPS. Extreme registered demand exceeds that by 8.31 ms under instrumentation. Even ideal redistribution would leave a deficit if this demand persists. Heavy demand fits in aggregate, but Core 1 alone exceeds 16.67 ms.
- The 8.31 CPU ms and 8.42 elapsed ms describe different quantities. Never add them or assume one translates directly into the other.

## Retained instrumentation and uniform implementation

**136C implementation** — [shader_info.cpp](extern/aurora/lib/gx/shader_info.cpp) splits the CPU serializer into a 96-byte dynamic header, a dirty-slot 1,488-byte matrix block and a reusable material tail. Only eligible owner draws after existing cache misses use this path. The frame-local key retains layout, lighting, fog, scales, viewport, channel masks and exact scalar words. Header bytes and the matrix revision must also agree to reuse a complete range. Build 4842 still uploaded complete changed blocks. Stage 137 can omit the material tail on a hit. In detail mode [pm-split] avoided_bytes includes both whole-range and tail savings, before alignment. [pm-pack] direct_bytes counts complete bursts written through reserved packet windows. Keep detailed counters off during normal performance measurements.

### 136A capture guide

Run `python -I switch/tools/perf_report.py log.txt --level 22`. Use repeated `--phase action:25:125` style intervals in log seconds to label a known route. Automatic phase labels use game state and level signals. Treat mixed windows and disc-heavy transition candidates separately. GPU summaries remain session-wide and separate ordinary samples from draw probes.

- Join `[pm-frame]` and `[pm-path]` by id. Flush is the last observed game queue kick. Bridge time marks an observed batch boundary. Done means the render callback returned on CPU. Absolute stamps are microseconds on a shared clock. Zero indicates missing data. Discard incomplete joins around toggles, gaps and ring overruns. Overlapping spans cannot be added. Frame percentiles include waits and do not establish display cadence.
- `[pm-copy]` reports per-frame logical bytes. Dual is a subset of append, bridge spans include ring overhead and staging can include padding. Resend counts events. Use requested versus sent bytes to investigate array traffic. Avoid summing overlapping counters as bus traffic.
- `[pm-state]` counts checks and hits. `[pm-ubo]` estimates consecutive uniform keys differing only in matrix state. This is an opportunity estimate. Compare this estimate with actual 136C tail and range hits.
- `[pm-136]` covers heap calls, sampled cross-thread frees, render queue blocking and callback wall time. The sampled owner table can lose entries. `[pm-core]` counts observations at game, FIFO, bridge and render events. Use these as clues only. They cannot establish core residency or runnable delay.

## Stage 138 consolidated hardware candidate

**Hardware candidate 4849** — [RogueLeader-NX.nro](build-switch/tmp/stage138/RogueLeader-NX.nro), [matching ELF](build-switch/tmp/stage138/RL-NX-stage138-console.elf), [build log](build-switch/tmp/stage138/console.log). FASTMEM on, probe off, 4846 compiler profile and section order. 25,817,942 bytes, SHA-256 `2e46a325d76fdc5c8d5111d1056d919e389923b27fe86bd620074ce89ce286e3`, ELF ID `667b00f41c2b45f341601eb5dac3f6cbf7feccd0`. The SD staging copy matches. Deployed and tested on Hoth twice. Stage 139 supersedes this candidate.

Keep the 4846 reference and the five Stage 137 options on. The Game tab adds one **STAGE 138** rollback row (`R2_STAGE138`, default on). PERF LOG stays on. Leave PROFILER, BRIDGE TIMING, GPU TIMING, QUEUE TIMING and 136 DETAIL off. A saved Stage 138 choice survives reboot. There is no per-feature hardware test matrix.

### Recalculated 4846 Hoth budget

The enabled flight above provides 136 one-second windows with at least 2,600 Aurora draws and 6,490 frames. The higher thresholds nest within that set. CPU numbers are registered busy time per game frame, weighted by window duration. Core totals and thread totals overlap. Three cores at 60 FPS provide at most 50 CPU ms per frame.

| Aurora draws | Frames | Elapsed ms | Game CPU | FIFO CPU | Bridge CPU | Render CPU | Registered cores total | Elapsed reduction needed |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1,800–2,599 | 3,137 | 17.98 | 17.14 | 13.26 | 5.01 | 4.75 | 41.80 | 1.31 |
| 2,600+ | 6,490 | 21.17 | 20.45 | 18.12 | 7.25 | 5.74 | 53.21 | 4.50 |
| 3,200+ | 2,139 | 23.20 | 22.19 | 20.26 | 8.00 | 6.30 | 58.63 | 6.53 |
| 3,600+ | 645 | 25.18 | 23.38 | 22.16 | 9.11 | 6.72 | 63.23 | 8.51 |

Excluding windows with shader builds, pending shaders or frames over 50 ms leaves 6,256 heavy frames averaging 20.99 ms. Core redistribution alone cannot absorb the busiest measured demand. The 4846 capture contains no GPU duration measurement.

### Implementation and limits

- **Terrain and FIFO.** The four grid emitters were already native. Specialize the known tile return address and actual table targets, then write packed big-endian grid pairs with NEON. Preserve the last row register convention and the ordinary dispatch path for other targets. Two QPS strip emitters can reserve the worst-case window and commit the actual bytes using the existing Stage 137 safety checks. Failed spans fall back before the raw cursor advances.
- **Object processing.** Evaluate four sphere planes in parallel with separate multiplies and adds. Preserve scalar guest register effects, box tests, oracle and original fallbacks. Reuse the loaded handle on self-linked table entries. No changes to visibility rules. The outer model renderer 7FD25E08 and terrain callers 7FCC0A00_orig and 7FCC068C still execute generated code. Full replacement requires differential coverage of their stateful passes and interrupt edges.
- **Prepared draws.** [Grid cache](src/runtime/hw/grid_mesh.h) admits only complete, contiguous groups of 8×18, 4×10 and 2×6 indexed strips. It checks the layout, every header, relevant CP registers and every command byte on hits. Renderer policy, overflow, lease lifetime and fallback checks remain active. It shares the existing live-byte budget. Single strips and partial groups use the normal parser. Rebase merged mesh indices directly into reserved output and aggregate source counts. Recheck array demand against current stride and sent size. Keep frame and texture dirtiness invalidations.
- **Uniforms.** Keep both 4846 shader bindings unchanged. Reuse an uploaded dynamic prefix only within one frame with an identical header and matrix revision, and only when a material donor exists. Compare full serialized material bytes before accepting a nonconsecutive donor. Preserve the complete serializer on misses. No compact shader ABI or quality changes.
- **Accounting.** PERF LOG now emits `[pm-pace]` and `[pm-138]`. Window quantiles use nearest ranks on game plus present duration. Nonidle subtracts the existing idle timer. Over16 and streak use 16,666,667 ns, so scheduler jitter can count even at nominal 60. These are game timing indicators. A display deadline requires separate presentation timestamps. Event counters publish in batches of 32 and can lag window boundaries. Grid hits/new count successful compiled raw groups. Grid fallback counts unknown targets at the specialized dispatch site. Prefix bytes count dynamic bytes avoided. Packet bytes count QPS bytes emitted directly. Totals are approximate coverage signals. The report sums window counters before dividing by frames and prints the worst window p99.

### Stage 138 validation

[Probe 4848](build-switch/tmp/stage138/RL-NX-stage138-probe.nro) used FASTMEM probe mode for a 120-second [Ryujinx smoke](build-switch/tmp/stage138/smoke/log.txt). Default STAGE 138 was on. The emulator reached rendering with 66 reporting windows, about 214,068 CPU uniform checks, zero reported mismatches, and 1,723,392 reported dynamic prefix bytes avoided. Culling, object iteration and mesh submission recorded activity. No grid groups, direct QPS packets or direct mesh rebases were reported in this startup sequence. Ryujinx warned about a missing time-zone archive and GPU waits. The test restored the prior emulator settings and log. No Hoth hardware performance or visual acceptance is inferred.

Host checks passed for 3,000 [grid runs](switch/tools/test_stage138.cpp) with all truncated prefixes, header mutations, payload changes outside the probe words, index winding and lease checks. [Replay](switch/tools/test_stage138_replay.py) exercised 40,000 simulated NEON packets and 200,000 simulated uniform submissions across frame changes, material changes, cache collisions and toggles. Existing packet tests passed 113,696 combinations and all IMAGE3 membership checks. Checked 407 cached shader layouts and terrain rewind cases. Eight PERF LOG tests passed. Host mocks do not exercise actual GPU consumption.

### Action-only reference and automated comparison

The historical 49.92 FPS Hoth sample uses draw count and time. It includes 145 action, 48 cinematic and six mixed windows. For future comparisons separate the cinematic windows. The action-only reference below uses the same 4846 interval and requires `[pm-phase] phase=action`.

| Aurora draws | Frames | FPS | Elapsed ms | Frames over 33.4 ms |
|---|---:|---:|---:|---:|
| 1,000+ | 7,508 | 51.34 | 19.48 | 8 |
| 2,600+ | 5,137 | 48.45 | 20.64 | 7 |
| 3,200+ | 1,271 | 43.29 | 23.10 | 4 |
| 3,600+ | 439 | 39.26 | 25.47 | 4 |

Run `python switch/tools/hoth_compare.py "path/to/new/log.txt"` from the checkout. The default reference is the enabled 185134 capture. Override with `--baseline` if moved. The script associates windows with the last mission/craft marker in log order, checks handheld mode and feature flags, skips switch transition windows, prints clocks, and reports raw results plus shared groups. Verify clock values and that other diagnostics stayed off before drawing conclusions. A self-comparison with simulated Stage 138 markers recovered all 7,508 frames and zero delta for 44 heavy and 19 GX-only groups.

### One-session evaluation

Play Hoth normally at stock clocks with craft 0031. Earlier flight is optional. No restart, menu changes or fixed duration required. Compare warmed action windows against the enabled log above, matching GX and Aurora workload groups. Keep raw FPS and GX-only groups alongside the two-dimensional comparison because batching can change Aurora counts. Report coverage, hitches, nonidle time and per-thread cost. Check terrain seams, missing models, lighting, HUD, audio and mission transitions. A single flight estimates the combined result. Reserve repeated runs for release validation or a specific regression.

## Roadmap

1. **Use 4846 with all five switches enabled as the reference.** Preserve the two flights above and compare future work against matching draw groups. Track the remaining long hitches separately.
2. **Evaluate Stage 141 in one stock Hoth flight.** Compare 4846 and 4854 as described above. Confirm both critical CPU paths improve and check the cost on core 2. Promote only after repeatable end-to-end gains.
3. **Target the largest remaining measured cost.** If the producer dominates, prioritize call boundaries and state spills between tile traversal, model rendering and their native leaves. Retain oracle coverage for guest state, memory, arithmetic and FIFO ordering. If the bridge dominates, inspect actual resend traffic and repeated texture work. If GPU spans approach budget, isolate pass and submission costs with frame-matched timers.
4. **Verify sustained delivery.** Check display deadlines, gameplay timing, stalls, audio and other missions. Keep cumulative wins that survive end-to-end measurement. Reserve repeated controlled comparisons for release validation or a specific regression.

## Sustained 60 FPS acceptance criteria

1. Match mission, craft, route, action interval, cache state, settings, output and clocks. Repeat each route at least three times. Separate menus and loading from action, and report transition stalls separately. Include medium flight, heavy combat and extreme Hoth. Track coverage across all missions.
2. Use minimal frame accounting with `R2_PROFILER=0`, `R2_GPU_TIMING=0` and detailed timing disabled. Measure logging overhead separately. Keep diagnostic runs distinct. Record game updates, presents and elapsed time. Duplicate presents cannot satisfy the game-rate target.
3. Aim for **59.9–60 game FPS** on each sustained action route, median critical-path work ≤14.5 ms for headroom, p99 work ≤16.67 ms and no recurring missed display deadlines. Exclude intentional pacing sleep from work time. Report worst frame, missed deadlines and longest consecutive miss streak. The [existing histogram](switch/src/perfmon_switch.cpp#L311) alone cannot establish p99 or display cadence. Add lightweight frame and display timestamps where missing.
4. Verify identical gameplay speed, graphics, cutscenes, sound, controls and saves. Respect the [project safeguards](AGENTS.md) for switchable experiments, oracle comparisons and rollback. Keep stock clocks and full quality throughout. Report unverified cases explicitly before claiming sustained 60 across all missions.

### Stage 185: decompiled game functions, PC trial and Switch test build (2026-12-24; not committed)

Step A of the plan above, tried on the PC only. 7,627 of 7,760 functions come from Red Two's `decomp/`; 133 stay recompiled. **Result: the game thread needs 12% less time in Yavin.**

| Yavin, game thread CPU ms per frame, equal mix of draw counts | old | decomp |
|---|---|---|
| PC -O2, 2 pairs (80 s) | 10.91 | 9.64 |
| PC -O3 with PGO, 2 pairs (74 s) | 10.83 | 9.49 |
| the same, 14-16k draws | 11.08 | 9.87 |
| the same, 16-18k draws | 12.30 | 10.53 |

All four pairs agree (-1.0 to -1.7 ms). The render thread did not change beyond noise. The decomp's PGO flight was Strike by mistake, the old one's Yavin, so that comparison is if anything unfair to the decomp. A third PGO pair was dropped: its decomp flight missed Yavin three times. Switch speed is unmeasured (other processor, fastmem, ThinLTO).

- Everything is in `build-switch/decomp/` (ignored; never commit it): `up/` = red_two d0b3a85, `nx/patch.py` makes `nx/decomp_nx.py` (direct calls across units with arguments in host registers; vectorising off, which brought in about 230 more functions), `nx/adapt.py` merges with our gen and writes the `_reg` forms, `nx/decomp_gen.h` maps their memory access to ours, `nx/gen.sh` does it all, `nx/ab.sh` + `nx/ab.py` fly and compare, `nx/pgo.sh` with PGO.
- `interface.txt` comes from their recompiler (`host/r2recomp-up.exe`) run with our hook list. Our gen has 344 more entries, which stay ours.
- **`nx/keep.txt`: ten terrain functions must stay recompiled.** Our terrain natives read the registers and stack frames of their callers (`TerrainTile139` reads r18, r27, r28, r30 of 7FCC0A00). Without it most of the ground is missing. Check any new hook that reads r14-r31 or a caller's frame.
- Constants without a place in the game go to 0x8F190000 (`R2_DECOMP` block in `memory_switch.cpp`; off in normal builds).
- Mission number 0x16 in the log is Yavin and Strike alike; only Yavin logs `heightmap terrain: room`. Check that line before using a flight.
- **Switch test build `4985`** (console, SHA-256 `4b29b059e108d673fa00e0dace44ed2ca8387fe3ad95bf4354ddbc123a9dc2a8`, 23,888,726 B, `build-switch/tmp/stage185/pkg/`), installed 2026-12-24 (rollback on the card: `RogueLeader-NX.4983.bak`), flown 2026-12-24 (result below). Game code 9.09 -> 6.65 MB. Exact PGO from decomp flights (Yavin, Kothlis, Strike, Hoth); function order = the 4929 list plus the `d_` names (`stage185/order.py`). Repeat: `stage185/all.sh`.
- How the Switch build takes it: `RL_NX_GENDIR=<folder>` for `switch/build.sh` (off by default; `R2_DECOMP`). ThinLTO covers it through the `gen2` pattern in `clang-game-cxx.sh`.
- PC check: all ten main missions and Yavin load and fly with the decomp code, 0 dropped-draw frames, 0 verify errors, pictures looked at (Academy and Strike only briefly, the route fails them early). 25 host tests pass, the 8 known ones fail as before. Every guest load and store form in the finished program is one `rl_fm_slow` decodes (`stage185/scan.py`; the few atomics are host counters, as in 4983). Not run in the emulator.

### Flight result, build 4985 (`LOGS 12242026-213447`, PERF LOG on, profiler off, all 16 missions, 42 minutes)

No crash, 0 undecoded faults, no drop-outs; the user saw nothing wrong. Average FPS: Yavin 58.0 (4983: 56.8), Hoth 58.5 (59.0), Strike 58.4 and 58.7 (55.6 in 4974), Tatooine 57.8, Asteroid 58.5, all others 59.5-59.8. 1,480 of 1,632 action seconds were at 59+ FPS. Seconds at 59+: Yavin 72% (4983: 44-59%), Strike 80-84% (4974: 24%).

Game thread, ms per frame, 4983 -> 4985: Yavin 10-12k draws 16.6 -> 14.6, 14-16k 19.1 -> 17.2, 16k+ 20.1 -> 19.8; Hoth 14-16k 16.0 -> 14.1. FPS at Yavin 14-16k 52.5 -> 55.3, 16k+ 48.1 -> 50.8; at 4983's draw mix 56.9 -> 58.2. Hoth at equal mix 59.0 -> 58.8: Core 2 limits it, so the game-thread gain does not show there.

**Hoth over the soldiers** (user report; t=952-963, 977-980, 1022-1033: 40-53 FPS). Compared with good seconds at 13-15.5k draws: Aurora draws 1,511 -> 2,361 and mesh pieces 360 -> 777 per frame; Core 0 10.8 -> 15.4 ms, Core 1 12.1 -> 15.9, Core 2 13.9 -> 18.4 (bridge 10.0, render 5.9, sound mixing 1.6, terrain jobs 0.9). Core 2 is over budget, and the game waits (up to 8.5 ms a frame as `cpread`/`overlap`, 4-6 ms idle otherwise). That the extra pieces are the soldiers fits the report but is not proven by the log. Tatooine's drops (t=492-497, 41-47 FPS, 6-8k Aurora draws) look like the same kind.

**Bespin fog** (t=1779-1780, about 54 FPS, longest frame 24.5 ms): the graphics card, `fence` 5.6 and 9.2 ms with every core under 10 ms a frame. Death Star Attack t=597 (48.8 FPS, `fence` 11.9) is the same kind.

Next: step C (small repeated model pieces as one packet) targets Hoth and Tatooine, and Yavin; step B then moves object drawing off Core 1 for Yavin. Fog needs GPU TIMING on in Bespin first.

## Stage 186 (2026-12-24): step C, repeated pieces as one draw

Built as 4986, not flown. Hoth soldiers: about 1,740 -> 950 draws a frame on the PC at equal load. Yavin gains little (8-11% fewer draws), so its next step is the game thread or step B. Details: AGENTS.md section 11.

## Stage 187 (2026-12-25): speed switches cannot be lost (GitHub issue 1)

A `settings.cfg` without the speed rows ran the slow paths: render thread 8.7-13.2 ms a frame instead of 1-5, Core 2 full, disc reads starved. Build 4987 fills and repairs the file at boot and runs the disc reader above the renderer. No speed change is expected on a console whose switches are already on. When a player reports low speed, look at the `opts` lines at the top of their log first.

## Stage 188 (2026-12-25): Core 2 order test, speed switches built in

Build 4988, not flown. The Hoth soldier drops start in 4973 (Stage 175), before the decomp code; the GPU is ruled out. With PERF LOG on, this build alternates the GX bridge between equal to and below the render worker on Core 2, so one flight compares both (`[pm-188]`). No gain is claimed. Speed switches now come from the NRO unless the Debug tab is shown. Details: AGENTS.md section 11.

Flown 2026-12-25: the Core 2 order does not help (same or slower), so it goes. Over the soldiers the GPU needs 16.6 ms in the slow seconds against 11.8 in the fast ones, together with many 96x72 texture copies and a longer scene pass; Core 0 is close behind. Next: identify those copies and draws on the PC and cut them. Details: AGENTS.md section 11.

## Stage 189 (2026-12-25): soldier shadows draw only the ground under them

Build 4989. Each soldier shadow redrew up to four whole ground blocks; about 80% of that is now left out, checked on the PC in flight (0 wrong pixels, with a control that shows the test sees shadows). No Switch gain is measured yet; the fit of the 4988 GPU samples suggests about 0.2 ms per visible soldier shadow. Left for later: one pass break and copy per shadow, about 0.13 ms each. Details: AGENTS.md section 11.

Flown 2026-12-25: the GPU limit over the soldiers is gone (16.8 -> 11.5 ms at 10+ copies, no sampled frame over 16 ms). Average 57.3 -> 58.5 FPS, seconds under 55 FPS 20% -> 10%. Above 13,500 draws the CPU still limits: Core 2 19.3 ms a frame, of which the GX bridge is 10.2. Next: cut the bridge work per draw, which Hoth and Yavin share.

## Stage 190 (2026-12-25): repeated register writes stop in the parser

Build 4991, installed and flown 2026-12-25. About 60% of the GX register writes repeat the value already set; the bridge now rejects them at the first look (75 million checked on the PC, 0 wrong) and the dispatcher no longer saves 20 registers per command. PC: bridge about 17% faster at 8,000-12,000 draws. The profile for the compiler was recorded again. Details: AGENTS.md section 11.

Flown on Hoth and Yavin. Hoth: 59.7 FPS avg, no busy second under 55 (4989: 58.4 and 11%). Yavin: 58.3 FPS, 14% under 55, unchanged from 4987, because its limit is Core 1, the game thread (19.5 ms a frame in the slow seconds). Next: profile Yavin and work on the game thread.

## Next: the game thread in Yavin's opening battle (proposed 2026-12-25, not started)

Slow frames take 20.7 ms, the goal is 16.7. Candidates, by measured self time in those frames: object lists (1.9 ms), ground shadows of ships (0.5), light selection and model drawing (2.3), and Core 0's backlog, which the game waits for (2.0). Details: AGENTS.md, Stage 190.
