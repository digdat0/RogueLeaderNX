# RL-NX: using all three cores

Written 2026-11-28 at Stage 16e. This is the plan for the multithreading work still to do. Progress is
recorded in AGENTS.md rows and in memory (no PERF_HANDOFF sections), and each phase below gets its own Stage
number when it starts.

**Goal:** 60 fps in levels, handheld 720p, retail CPU clock (no boost). Each phase has to show its gain in a
hardware log on the same scene (level 22, then the explosion-heavy mission). Ryujinx runs prove correctness
only.

---

## 1. Where things stand

Homebrew gets cores 0-2; core 3 belongs to the system. Placement is in `switch/src/perf_switch.cpp`, policy
`tuned` by default (the − menu **Threads** row switches it live).

| Thread | Core | Prio | Work | Since |
|---|---|---|---|---|
| Game ("Main thread") | 1, alone | 0x2C | All recompiled PowerPC code, guest fibers, MMIO/HLE, CP stream hand-off | — |
| Aurora FIFO processor | 0 | 0x2C | Aurora's command processing (`extern/aurora/lib/gx/fifo.cpp`) | 9.35 |
| Aurora render worker | 2 | 0x2C | deko3d recording and submit | 9.35 |
| GX bridge worker | 2 | 0x2D | GX decode; with GP RAW it splits the raw CP stream and runs called display lists | 9.53 / Stage 6 |
| Audio out | 0 | 0x2B | Resample + audout | 9.57 |
| DSP mix (DSP THREAD) | 0 | 0x2B | MusyX command lists | Stage 13 |
| perf log, async log, timers, watchdog | 0 | 0x2E | Reporting, I/O | Stage 13 and earlier |

Done so far in the all-cores plan:
- **Stage 1** (port work off core 1): GX THREAD, GP THREAD, GP RAW, CP LAG, ASYNC VBLANK, FRAME OVERLAP, DSP
  THREAD and the PERF LOG reporter thread.
- **Stage 2** (faster generated code): r2recomp v12-v17 (liveness, SDA CONST, FMDOL, FPCC OFF) and FASTMEM
  16-16e. The fastmem console build is still being brought up on hardware.

**What the logs say.** Level-22 frames on hardware were about 32 ms. 17.9 ms of that was generated code, and
nothing else on core 1 came close. The game thread is 84-96 % busy (`[pm-thr] game=`); every other thread is
14-43 % busy. In the heavy seconds of log 1221, core 2 (render + bridge) was already at about 24 ms/frame and
core 0 (FIFO) at about 16 ms/frame.

**Two consequences follow:**
1. Core 1 can only get faster through Stage 2 (codegen + fastmem) and Phase 3 below (native and parallel game
   systems). The guest is one PowerPC, and its threads are fibers on one host thread (`threads.cpp`).
2. Once core 1 reaches 16 ms, cores 0 and 2 get about 1.7x more frames each second. Without Phase 1 they become
   the limit, starting with explosions.

---

## 2. Rules for every phase

- **Each change has an off switch.** It gets a − menu row, or an `R2_*` key in `config/menu.cfg` when no live
  switch is possible. Phases are A/B'd on the same route.
- **The game's view stays single-CPU.** Port threads may run ahead of the guest, but anything the guest reads
  back (CP read pointer, PE tokens and finish, EFB peeks, DSP mail, DVD status) must show the state a single
  GameCube CPU would see at that point. A pipelined value carries the place in the stream it belongs to (as
  CP LAG does).
- **No new waits on core 1.** A port thread that falls behind blocks itself or drops its own work, never the
  game thread. The exceptions are explicit sync points, and those are counted in `[pm-drain]`.
- **Correctness gates:** the oracle (`src/runtime/oracle.cpp`, run in place under FASTMEM) for every
  codegen or native-replacement change; a Ryujinx smoke with no fatal and the movie playing; and on hardware,
  draws per frame on the scene within ±1 % of the previous build.
- **Placement belongs to `perf_switch.cpp`.** Every new thread registers there with a named role, so `[pm-thr]`
  shows it and the Threads row moves it.
- **Exit and relaunch.** Every new thread ends in `relaunch_switch.cpp` (its own step line) and waits in
  ≤100 ms slices. Check this with three hbmenu relaunches.

---

## 3. Remaining phases

Phases are ordered by gain per risk. Phase 0 blocks all the others. Phase 1 and Phase 2 can run in parallel
with each other. Phase 3 needs Phase 2. Phase 4 only runs if 1-3 still fall short.

### Phase 0 - Finish Stage 2 on hardware and take the new baseline (blocks everything)

Why: every split below is sized from core-1 numbers that fastmem changes (rdSlow/wrSlow 2.5 ms, VM test 6 %).
Planning threads on a pre-fastmem profile would put work in the wrong place.

1. Hardware test of `RL-NX-fm17f-2236.nro` (Stage 16e). Confirm it boots past the loading screen, the movie
   plays, and `read-only VM pages ... none changed`. FM RO ALIAS on/off A/B.
2. A 120 s level-22 run and the explosion mission with `R2_PROFILE=60`. Keep the logs as the **multithread
   baseline** and record the numbers in an AGENTS row.
3. If fastmem still fails on hardware: use `RL-NX-plain17-2112.nro` as the baseline and keep Phase 0 open.
   Phases 1-2 can still go ahead on it.

**Logging (exists):** `[pm]`, `[pm-thr]`, `[pm-drain]`, `[pm-vm]`, `[hitch]`, `logs/profile-NNN.txt`. Use
`switch/tools/perf_report.py` and `prof_report.py`. **To add:** `[pm-thr]` also prints a per-core sum (`c0= c1=
c2=`, busy % summed over the threads placed on each core), so core saturation is one number rather than
something added up by hand.

---

### Phase 1 - Balance the helper cores (cores 0 and 2), so they can carry 60 fps

Why: at 60 fps the helper threads have 16.7 ms per frame. Core 2 is already about 24 ms in explosions. This
phase is required for 60 in heavy scenes, independent of codegen.

**1a. Measure each helper thread's time first.**
- **To add (`[pm-wk]`, one line per second):** for the FIFO processor, render worker and bridge worker, the
  busy ms per game frame split into named buckets. Bridge: `parse`, `dl`, `tex`, `vtx`. FIFO: `cmd`, `tex`,
  `pipe`. Render: `record`, `submit`, `wait_gpu`, `pipe_create`. Each thread gets its own `RlPmCounters`-style
  block, written only by that thread, so no locks are needed.
- **To add:** `R2_PROFILE` already samples placed threads. Add per-thread sections to `prof_report.py` output
  (`--thread fifo|render|bridge`), so the hot functions of each helper are ranked separately.
- Exit: the buckets add up to within 10 % of each thread's `[pm-thr]` busy time.

**1b. Display-list translate cache (bridge worker).** Called display lists are parsed again every time they
run. Instead, translate each one once, keyed by guest address, length and a write generation, and replay the
cached result. FASTMEM's per-page write tracking can't supply that generation; it comes from the CP and
texture invalidation points the bridge already sees, plus a hash on first reuse. Switch: **DL CACHE**.
Expected: most of the bridge's `dl` bucket.

**1c. Texture decode and vertex conversion off the serial threads.** Move them onto the job pool (Phase 2)
once it exists. Until then, at least move the GC→RGBA texture decode from the FIFO thread to the job pool's
core-0 worker. Switch: **TEX JOBS**. Logging: `[pm-wk] tex=` should fall on the FIFO line and appear as
`[pm-job] tex=`.

**1d. Pipeline creation off the render worker.** Shaders that miss the cache are compiled on the
background pipeline worker (0x2E, core 0), and the render worker uses the uber shader until the result is
ready. This is the existing "queued" path: confirm it is on for every miss and that `[pm-gx] uber=` is not
zero when misses happen.

**1e. Re-place threads after the measurement.** One candidate layout, decided by the 1a numbers:
- core 0: FIFO + DSP mix + audio + background;
- core 2: render + bridge;
- core 1: game only. Core 1 must never get helper work, including in idle time (rule above).
If core 0 ends up at a third of core 2's load, try the bridge on core 0 (`perf.cfg` policy, no rebuild).

Exit for Phase 1: in the explosion mission, on the baseline build, no helper core above 13 ms per game frame
(80 % of 16.7) in `[pm-thr]` per-core sums, and fps not lower than the baseline.

---

### Phase 2 - A job pool (infrastructure for Phases 1c and 3)

A small fork-join pool owned by the port:
- **Workers:** one on core 0 and one on core 2, priority 0x2D (below the FIFO and render threads, which are
  latency-sensitive, above background). Optional third participant: the caller itself (the game thread runs
  one share of each job while it waits, so a fork-join never makes core 1 slower than doing the work alone).
- **API (`switch/src/jobs_switch.cpp`, `src/runtime/jobs.h`):** `jobRun(fn, ctx, count, grain)` splits a
  range and returns when all parts are done. Tasks write disjoint output ranges, so the result is deterministic
  and does not depend on the schedule. No allocation per job; fixed queue.
- **Fallback:** with the switch off, or under `R2_DETERMINISTIC`, `R2_WATCH` or the oracle, `jobRun` runs
  inline on the caller. Switch: **JOB POOL**.
- **Exit:** both workers end at relaunch (steps `jobs 0`, `jobs 2`).

**Logging to add (`[pm-job]`, one line per second):** jobs per frame, per-client ms (`tex`, `vtx`, and each
Phase 3 system by name), worker busy %, the caller's wait ms (time core 1 spent waiting for the slowest
worker), and steals/inline runs. The caller wait is the number that decides whether a split pays.

Exit: a unit job (sum over 1 MiB, checked against the inline result) runs at boot and logs `jobs self-test`.
Phase 1c moves onto it with no fps loss.

---

### Phase 3 - Native and parallel game systems (the big core-1 lever after codegen)

Why: the guest code is the cap (17.9 ms on level 22, 33-41 ms frames in heavy combat), and its profile is a
long tail. The top 100 functions are 62 % of the time and the top 400 are 90 %. NATIVE MTX (Stage 9) halved
matrix time by replacing guest code with native code. Phase 3 does the same to whole systems and spreads their
loops across the pool.

**3a. Rank the systems, not the functions.**
- **To add:** `code_audit.py --systems`, which groups profile samples by call tree under a set of root
  functions (the per-object update loop, particle update, scene/terrain traversal, collision, skinning/vertex
  transform, the display-list builder). It reports ms per frame per system on level 22 and in explosions.
  `prof_switch.cpp` samples only the host pc and one caller (lr), which is not enough to group a call tree.
  **To add:** an `R2_SYSPROF` build flag. It wraps each root function's entry and exit with a tick counter (the
  same shape as the NATIVE MTX hooks) and writes inclusive ms per root into `[pm-sys]`. First list the
  candidate roots from the top-400 functions of `code_audit.py`, and from their callers in the (pc, lr) pairs.
- Pick systems that are hot **and** are loops over independent elements (particles, vertices, culling
  tests). Leave those with chains of dependent steps (game logic, AI state machines) on the guest.

**3b. Native replacement, serial first.** For each chosen system:
1. Write a native C++ version that reads and writes guest memory through `fmPtr`/`fmPtrW` with the same
   layout and the same float rounding (single precision where the guest uses `fadds`/`ps_*`).
2. Hook it at the guest entry (as `hle_mtx.cpp` does). Switch row per system (**NATIVE PFX**, **NATIVE
   CULL**, ...).
3. Gate it with the oracle: same arena and context after the call, on the probes the oracle hits in the
   attract loop. Float differences within the Stage 1 tolerance are allowed; any integer or pointer difference
   fails.

**3c. Then parallel.** Split the native loop over the job pool by element range, only after 3b passes.
Each part writes its own range. Reductions (counts, bounds) use per-part partial results that are combined
in order on the caller, so the result is the same as serial. A system goes parallel only if `[pm-job]`
caller wait < half of its serial ms.

**Hazards:**
- Guest callbacks inside the loop (function pointers into game code): those elements run serially on the
  caller, because generated code is only safe on the game thread (fibers, `Ctx`, the gather pipe).
- Gather-pipe writes inside the loop: never parallel. They must stay in program order.
- Guest allocations inside the loop: keep serial.

**Logging (to add):** a per-system `[pm-sys]` line (calls, elements, native ms, guest ms when switched off)
so each row's gain shows up in the log without a second profile run.

Exit for Phase 3: level-22 core 1 ≤ 14 ms per frame, with the oracle green for every row that is on.

---

### Phase 4 - Frame pipelining (only if Phases 0-3 fall short)

Today the game thread already runs ahead of Aurora by one frame (FRAME OVERLAP, ASYNC VBLANK). What is left
is the game's own work: its update and its draw traversal run in sequence on core 1.

**4a. Present-side depth.** Allow two frames in flight between the bridge and render (a third Aurora fifo
buffer). It costs 16 ms of input latency. Switch: **DEEP PIPE**. Cheap to try. It helps when the helpers are
bursty rather than saturated.

**4b. Draw traversal on another thread: research, not scheduled.** It would need a copy of every guest
object the draw pass reads (positions, matrices, visibility), taken at the end of update, and a native draw
traversal that runs on that copy on core 0/2 and writes its own GX stream. It only makes sense after Phase 3
has made the traversal native, because generated code can't run off the game thread. Measure the traversal's
share first (`code_audit.py --systems`, root = the frame's draw entry). If it is under 3 ms, drop 4b.

**Logging (to add):** `[pm-pipe]` per second: frames in flight (min/avg/max), the age of the presented frame
in ms, and drops.

---

## 4. Not planned (and why)

- **Running guest threads on more than one core.** The game was written for one CPU and uses
  `OSDisableInterrupts` as its lock. Running two guest fibers at once would break every critical section. A
  big guest lock gives no parallelism, because nearly all the time is in one guest thread.
- **CPU boost.** Refused (stock clocks only).
- **Lower resolution.** Refused.
- **Splitting the gather pipe or the CP stream across threads.** The CP stream is ordered by definition. The
  GP RAW / bridge split is the most parallel it can be.

---

## 5. Test recipe per phase (hardware)

1. Check the build stamp in `boot.txt` before reading anything.
2. Level 22, 120 s, `R2_PROFILE=60`, all perf rows on; then the same with the phase's new row off.
3. The explosion mission, same two runs.
4. Log drop in `E:\ROGUELEADER-NXLOGS\LOGS MMDDYYYY-HHMM`. Read it with `check_log.py`, then compare the two
   runs with `perf_report.py`: fps, `[pm] game=`, `[pm-thr]` per core, and the phase's own line.
5. Three hbmenu relaunches for every phase that adds a thread.

## 6. Logging summary

| Line | Status | Phase | Content |
|---|---|---|---|
| `[pm]`, `[pm-mem]`, `[pm-gx]`, `[pm-dk]`, `[pm-vm]`, `[pm-drain]`, `[hitch]` | exists | all | frame split, MMIO, GX, deko3d, VM, waits on core 1, slow frames |
| `[pm-thr]` | exists, **extend** | 0 | per-thread busy %; add per-core sums `c0= c1= c2=` |
| `logs/profile-NNN.txt` + `prof_report.py` | exists, **extend** | 1a | per-thread ranking (`--thread`) |
| `[pm-wk]` | **new** | 1a | helper-thread buckets (bridge parse/dl/tex/vtx, FIFO cmd/tex/pipe, render record/submit/wait_gpu/pipe_create) |
| `[pm-job]` | **new** | 2 | jobs/frame, per-client ms, worker busy, caller wait, inline runs |
| `jobs self-test` | **new** | 2 | boot check of the pool |
| `code_audit.py --systems` | **new** | 3a | ms per frame per guest system |
| `[pm-sys]` | **new** | 3 | per native system: calls, elements, ms |
| `[pm-pipe]` | **new** | 4 | frames in flight, presented-frame age, drops |

New lines go through the PERF LOG reporter thread (Stage 13). They are on with the PERF LOG row and cost the
game thread only counter increments.
