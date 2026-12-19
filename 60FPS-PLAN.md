# Sustained 60 FPS on stock Switch hardware

Stage 146 development retains the v0.2.4 Stage 137 performance baseline. [AGENTS.md](AGENTS.md) covers build inputs, rollback and release procedures.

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
