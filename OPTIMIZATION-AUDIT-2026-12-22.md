# Optimization audit, 2026-12-22

Neutral audit of the source at `28fa098` (build 4938). The code findings were written down before any log, plan or older audit was opened, then checked against the hardware logs. Nothing was changed in the source.

**Sources**
- Core times: unprofiled build 4929, `LOGS 12212026-181730` (Hoth and Death Star seconds together, grouped by GX draws).
- Function times: profiled build 4931, `LOGS 12212026-201908`, parts 008, 011, 012 (90 s, 4,293 frames, 20.96 ms/frame).
- When this was written build 4938 had not flown. It flew later the same day (Hoth 58.5 FPS average); see 60FPS-PLAN.md. Stage 168 acts on the reference, NBT, prefetch and flag items.
- Savings are estimates unless a line says "measured".

## 1. Where the time goes

Unprofiled 4929, CPU ms per frame:

| GX draws | FPS | Core 1 (game) | Core 0 (FIFO) | Core 2 (bridge, render, audio) | Sum | Available at 60 |
|---|---|---|---|---|---|---|
| 8-10k | 56.9 | 16.6 | 14.2 | 11.6 | 42.4 | 50.0 |
| 10-12k | 51.7 | 18.7 | 16.3 | 13.9 | 48.8 | 50.0 |
| 12k+ | 46.5 | 20.6 | 19.2 | 17.1 | 56.9 | 50.0 |

- Core 1 is the limit in every group. To reach 16.67 ms it must lose about 2.0 ms at 10-12k and 3.9 ms at 12k+.
- Core 0 is over budget only at 12k+ (about 2.5 ms). Core 2 is over by about 0.4 ms there.
- Saving time on Core 0 or 2 alone gives little FPS until Core 1 drops. It does make room to move Core 1 work.

## 2. Main finding: all three cores mostly wait for memory

| Core | Busy samples (ms/frame) | On a load instruction | Loads as a share of the code | Excess over neighbouring instructions |
|---|---|---|---|---|
| Core 1 game | 16.8 | 54% | 18% | 8.4 ms |
| Core 0 FIFO | 15.2 | 58% | 21% | 7.8 ms |
| Core 2 bridge | 12.2 (includes time preempted) | 59% | 21% | 6.4 ms |

The excess is an upper bound: it includes normal load latency, not only cache misses. It fits the history: removing instructions (stages 151 and 153) measured as noise, while removing data movement (stage 154) gained 0.68 ms.

On Core 1 the stalls are spread out: the top 20 load sites cover 0.86 ms, the top 100 cover 2.14 ms, the top 400 cover 3.68 ms.

## 3. Ranked gains

Bridge figures are profile samples. Real CPU time is about 0.6 of them, because the bridge shares Core 2.

| # | Finding | Measured cost | Expected saving | Risk |
|---|---|---|---|---|
| 1 | Aurora is compiled without profile data or cross-file inlining | Core 0: 15.2 ms total, 1.12 ms of it in tiny cross-file functions | 0.6-1.3 ms Core 0, some on Core 2 | Medium: link problems before |
| 2 | Cold load sites on the game thread | Core 1: top 100 sites 2.14 ms | 0.4-0.8 ms Core 1 | Low |
| 3 | Three-index normals skip every fast path in `prepareArrays` | Core 2: 0.90 ms of samples, about 0.55 ms CPU | 0.3-0.4 ms Core 2 | Low |
| 4 | Z-freeze and NBT bookkeeping on every draw | Core 0: 1.03 ms | 0.3-0.6 ms Core 0 | Low to medium |
| 5 | Pipeline config rebuilt and hashed on state changes | Core 0: 1.10 ms | 0.3-0.5 ms Core 0 | Medium |
| 6 | Unchanged BP/CP/XF writes forwarded to Core 0 | Core 0 state decode: 1.84 ms; about 33,600 non-draw commands per frame at 10k+ | Unknown: no counter. Perhaps 0.3-0.8 ms across Cores 0 and 2 | Medium |
| 7 | Audio mixer is scalar | Core 2: about 1.3 ms | 0.4-0.7 ms Core 2 | Low, bit-exact test possible |
| 8 | Texture identity looked up again for each grid run | Core 2: 1.07 ms of samples, about 0.65 ms CPU | 0.2-0.3 ms Core 2 | Low |
| 9 | Vertex arrays copied to GPU memory each frame | Core 0: 1.23 ms, 3.8-4.9 MB/frame requested, about 2.1 MB copied | Part done in 4938; read `arrays_kib` first | Low |
| 10 | Command buffers larger than the cache | Not measurable from these logs | Unknown | Medium |

### 1. Aurora build
- `aurora_gx` is built by GCC with `-O3 -fPIC`: no profile, no link-time optimization, no `-fno-semantic-interposition`. The deko backend uses `-O2`.
- With `-fPIC`, GCC may not inline a non-static function even inside its own file, and reads globals through a table.
- Small functions called per draw: `push_draw_command` 0.22, `get_last_draw_command` 0.17, `reserve_indices` 0.14, `get_render_target_size` 0.10, `frame_has_room` 0.08, `reserve_uniform` 0.07 ms.
- Step A: `-fno-semantic-interposition` and `-O3` for the backend. Flag only.
- Step B: build Aurora with the Clang, ThinLTO and sample profile already used for the game.
- The project notes record a failed attempt with hidden visibility over whole archives (PIE link error), but no attempt at either step.

### 2. Game thread load sites
- Largest: `nextLiveObject` 0.145 + 0.055, `ModelRenderHot` 0.066 + 0.049, `gxNativeFifoAppend` 0.056, `objectHandle` 0.048, `BoneEvalHot` 0.045, `PSMTXConcat` 0.044 ms.
- 4938 already adds prefetches in the model, submesh and live-object walks. Fly it before adding more.
- Next: `objectHandle`, `BoneEvalHot`, `scaledObjectMatrix`, the `f_7FC0099C` object loop (0.27 ms), terrain tiles.

### 3. Three-index normals (`gx_bridge.cpp`, `prepareArrays`)
- Bump-mapped models carry three indices per normal (`ref.count == 3`). Both the 256-entry shortcut and the cached/NEON scan require `ref.count == 1`.
- These draws are scanned three times, one index at a time, every frame. The two inner loops alone are 0.75 ms of samples, the hottest spot in the bridge.
- Fix: for 8-bit indices, use the same 256-entry cap. For 16-bit, one exact NEON pass over all three. Neither needs a hash or partial comparison.

### 4. Per-draw reference bookkeeping (`command_processor.cpp`)
- `note_zfreeze_reference` 0.70 ms, `note_nbt` with `read_component` 0.33 ms. Both save data for a later draw that usually never reads it.
- NBT: keep the raw bytes and convert only when a draw reads the cache.
- Z-freeze: keep position bytes and matrix index; build the rest when z-freeze is switched on. A matrix overwritten in between must be saved first.
- Part of the cost is the first read of cold vertex data, which will move to the next reader.
- 4938 skips references the next draw overwrites, but that was only 7% in the host test.

### 5. Pipeline configuration
- Zeroing and filling the 2.2 KB config, rebuilding shader info and hashing it all, even when the result matches a recent one.
- Stage 162 tried a 148 KB cache and was slower. A retry must be materially different: a few entries, keyed on the inputs that changed, with full comparison.

### 6. Redundant register writes
- The bridge keeps shadow copies of the registers but still forwards every write. Core 0 decodes and rejects repeats.
- Count unchanged writes first. Build it only if they are at least a third of the total.
- Exclude the write mask, BP 0x45, 0x47, 0x48, 0x52, 0x65, 0x66 and any masked write.

### 7. Audio mixer (`musyx_dsp.cpp`)
- `resampleFast` does a four-tap filter with 64-bit scalar arithmetic and picks the sample format inside the loop. Bus loops swap bytes one value at a time.
- The cost is thread time from PERF LOG; the profile does not name these functions.

### 8. Texture identity
- `rlnxGridRun` calls `prepareTextures`, which probes a table of about 160 KB. A per-slot "same registers, same frame" check would come first.

### 9. Array uploads
- 4938 stops re-copying the unused 1.5x growth (host test: 578,048 to 384,512 bytes).
- Keeping static geometry on the GPU between frames needs reliable write tracking. Comparing the bytes again costs about as much as it saves.

### 10. Buffer sizes
- The command ring is 8 MB. The job arena uses two alternating buffers of about 1.3 MB per frame in heavy scenes. The three cores share a 2 MB L2 cache.
- A smaller circular arena could keep data in cache between Core 2 and Core 0, but may stall the producer when Core 0 falls behind. This is an experiment, not a planned gain.

## 4. Findings the logs ruled out

| Suspicion from the code | Result |
|---|---|
| Thread-local access through a function call (389 sites) | 0.13 ms in total |
| Function-call glue in generated code | Real, but stages 149, 153 and 159 already took the safe part |
| Rewriting the hottest generated functions | Flat: the top 10 of 1,080 are 1.59 ms of 8.48 ms |
| Three-point array probe counters | Already removed in 4938 (0.11 ms here) |
| GPU limit | Not checked in this audit |

## 5. Can this reach 60?

- **10-12k draws:** possible but tight. It needs about 2.0 ms off Core 1, and items 1-9 take only 0.4-0.8 ms there directly. The rest must come from 4938 or from moving Core 1 work into the room freed on Cores 0 and 2.
- **12k+ draws:** not with this list. The cores need 56.9 ms against 50 ms. The estimates add up to roughly 3-5 ms.

## 6. Suggested order

1. Fly 4938 with the profiler off and PERF LOG on. It already changes items 2, 4 and 9.
2. One build with items 3, 4, 7, 8 and step A of item 1, plus the counter for item 6.
3. Step B of item 1 as its own build, so a link or codegen fault is easy to trace.
4. Use the freed time on Cores 0 and 2 to take work off Core 1.
