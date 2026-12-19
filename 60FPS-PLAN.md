# Sustained 60 FPS on stock Switch hardware

Updated 2026-12-18 for v0.2.4 Stage 137. [AGENTS.md](AGENTS.md) covers build inputs, rollback and release procedures.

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

## Roadmap

1. **Use 4846 with all five switches enabled as the reference.** Preserve the two flights above and compare future work against matching draw groups. Track the remaining long hitches separately.
2. **Target the largest remaining measured cost.** If the producer dominates, prioritize call boundaries and state spills between tile traversal, model rendering and their native leaves. Retain oracle coverage for guest state, memory, arithmetic and FIFO ordering. If the bridge dominates, inspect actual resend traffic and repeated texture work. If GPU spans approach budget, isolate pass and submission costs with frame-matched timers.
3. **Verify sustained delivery.** Check display deadlines, gameplay timing, stalls, audio and other missions. Keep cumulative wins that survive end-to-end measurement. Reserve repeated controlled comparisons for release validation or a specific regression.

## Sustained 60 FPS acceptance criteria

1. Match mission, craft, route, action interval, cache state, settings, output and clocks. Repeat each route at least three times. Separate menus and loading from action, and report transition stalls separately. Include medium flight, heavy combat and extreme Hoth. Track coverage across all missions.
2. Use minimal frame accounting with `R2_PROFILER=0`, `R2_GPU_TIMING=0` and detailed timing disabled. Measure logging overhead separately. Keep diagnostic runs distinct. Record game updates, presents and elapsed time. Duplicate presents cannot satisfy the game-rate target.
3. Aim for **59.9–60 game FPS** on each sustained action route, median critical-path work ≤14.5 ms for headroom, p99 work ≤16.67 ms and no recurring missed display deadlines. Exclude intentional pacing sleep from work time. Report worst frame, missed deadlines and longest consecutive miss streak. The [existing histogram](switch/src/perfmon_switch.cpp#L311) alone cannot establish p99 or display cadence. Add lightweight frame and display timestamps where missing.
4. Verify identical gameplay speed, graphics, cutscenes, sound, controls and saves. Respect the [project safeguards](AGENTS.md) for switchable experiments, oracle comparisons and rollback. Keep stock clocks and full quality throughout. Report unverified cases explicitly before claiming sustained 60 across all missions.
