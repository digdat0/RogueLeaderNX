# RogueLeaderNX: Star Wars Rogue Squadron II: Rogue Leader for Nintendo Switch

Star Wars Rogue Squadron II: Rogue Leader (GameCube, USA, `GSWE64` revision 0) running natively on a
Nintendo Switch as a homebrew `.nro`.

It is a Switch port of [Red Two](https://github.com/gminustwo/red_two) by gminustwo, a static
recompilation of the game. 

This repo and NRO do not include any Nintendo assets. You need your own legally obtained copy of Star Wars Rogue Squadron II: Rogue Leader, dumped to an .iso file or compressed to an .rvz file with Dolphin. We do not condone piracy and will not respond to requests for game image files!

> Status: **v0.2.0** — playable on retail Switch hardware in handheld mode at 720p. Significant CPU,
> fastmem, GX mesh caching, and shader pre-baking improvements over v0.1.0, plus a fix for level-load
> hangs. Menus and lighter missions run at or near 60 fps; heavy ground battles (e.g. Hoth) are still
> being optimized toward steady 60 fps. Installing the release shader cache zip eliminates most first-run
> shader compile stutter.

<!-- RL-NX (Stage82): User-requested current development checkpoint; authoritative details stay in AGENTS.md. -->
## Native renderer development status — December 5, 2026

The full native scene replacement is still in development. Internal build **4701** completes the
Stage81 component/coordinator library: versioned view/material/instance/light/draw data, reusable
constant slices, persistent geometry, parallel preparation, ordered ready-draw publication and
recorder lifecycle safeguards. Host checks and the Switch build passed. This internal build is
not a hardware performance candidate, and gameplay still uses the existing GX submission path.

Stages82–85 add source-backed Hoth material, resource-lifetime and setup/exit audits. They cover
shared shaders, texture callback phases, LRU eviction, palette ownership, lighting and persistent
texture-animation updates. The latest audit also records the existing gameDither setting override
and deferred cull-mode exit. These are overlapping semantic inventories, not completed native
replacements. Runtime code remains unchanged at the completed build4701 checkpoint.

Stage86 completes the Hoth phase coding handoff in [AGENTS.md §8.9.1](AGENTS.md#891-hoth-material-resources-lighting-and-phase-implementation-contract-stage86-2026-12-05):
owned data, phase order, resource rules, thread/API integration, coding steps and acceptance gates.
Implementation can start with the explicit-state material compiler. The native phase is not yet
implemented; unresolved equivalence and lifecycle proofs still block activation.

Stage87–88 (internal build **4704**, module `b4edd5eb6a0fd218ce2b43cb3fb1995e55c27bfc`) wire a live Core 0 `NativeSceneRuntime` (owning `SceneCoordinator`, persistent 64 MiB `GeometryStore`, O(1) MRU + XXH3-hashed `ResolvedMaterial` and geometry caches, and deduplicated `View/Material/Instance/Light/Draw` components) into `draw_compiled_mesh` for **both direct and indexed-array compiled meshes** across all levels behind a new saved boot-latched Debug row **`NATIVE SCENE`** (`R2_NATIVE_SCENE`, default OFF) with `[pm-scene]` telemetry. They also add the pure explicit-state H1 Hoth material/phase lowering compiler, the Hoth 4-LOD tile geometry builder (host-verified), and the Core 1 Hoth preflight adapter. Host tests and the Switch build passed using the validated 23-native baseline (`FASTMEM=0`, `ORACLE=0`).

Stage89–90 (internal build **4708**, module `167393292e18df779de0784658f267dcb5136430`, NRO SHA256 `5e5f4ba654bdd5177225034e5ec81cffaa5a87ea06fd67a453a402ffa26926d6`) extend `NativeSceneRuntime`, `SceneCoordinator`, Aurora encoding, and Deko3D direct recording (`switch/deko/direct.cpp`) to cover **100% of draws across all levels** — both persistent compiled meshes (1024-slot / 48 MiB mesh cache with polygon-only admission) and transient frame-ring immediate draws (`geometry == nullptr`, zero per-draw GPU buffer creation, zero mutex lock on Core 2, and preserved consecutive immediate draw merging) — with in-place zero-copy 5-block component change detection, expanded `[pm-scene]` telemetry (`imm=`/`imm_merged=`), and a full lowered Hoth semantic material/texmtx + 4-LOD geometry pass (`R2_NATIVE_SCENE_HOTH=1`, opt-in). Host tests and the full Switch build passed using the validated 23-native baseline (`FASTMEM=0`, `ORACLE=0`).

Stage91 (internal build **4709**, module `e2b16d897daccbdcb7652d3ed10025f4542440b8`, NRO SHA256 `902d5fc391bcf357a79d98a26b953ddcb9456664ffa4b1c0ee656c3056ad6876`) eliminates major per-draw CPU overhead on Core 2 and Core 0: flat contiguous GX draw batching in `switch/deko/direct.cpp` (`flush_gx_batch()`, eliminating per-draw closure dispatch and `shared_ptr` group/index churn), a 2048-slot O(1) hash-indexed circular ring in `SceneCoordinator` (removing 5×/draw O(1024) linear scans and `vector::erase(begin())` shifts), and a 5-instruction clean-state MRU material hit + 1-branch zero-`memcmp` component reuse + O(1) 4-way set-associative geometry/material caches in `NativeSceneRuntime`. Full Switch build passed on the validated 23-native baseline (`FASTMEM=0`, `ORACLE=0`).

Stage92 (internal build **4710**, module `e8a6f6a99cb075efbd0fbb57428d4cf902aceb65`, NRO SHA256 `af55db53d39df0b1ad6d30f662eb15691e711d65bd10afe780b2369e6c653c9a`) eliminates redundant per-draw Core 2 Bridge Translator and Core 0 texture-job work in `src/runtime/gfx/gx_bridge.cpp`: a 1-branch `s_texDirtyMask` + `s_tlutGen` gate in `prepareTextures()` (stopping per-draw palette FNV-1a hashes, `unordered_map` lookups, and tens of thousands of redundant `native::texture` Core 0 jobs/frame), `XXH3_64bits` palette hashing in `bindTlut()`, and cached VCD/VAT vertex layouts in `prepareArrays()` under native translator. Full Switch build passed on the validated 23-native baseline (`FASTMEM=0`, `ORACLE=0`).

Stage93 (internal build **4711**, module `b67822a8977ddcafec7ab0f0065c048c89eab75e`, NRO SHA256 `3924cfd3d891dc082da05aeee6927135ebe58fbec4cad6c63591afb696139c57`) fixes the boot crash with `NATIVE SCENE=1` diagnosed from `LOGS 12062026-0758` (guarding `gfx::find_bind_group(0)` on untextured draws in `native_scene_runtime.cpp` to use `g_emptyTextureBindGroup`).

Stage94 (internal build **4712**, module `ea9825baac07dbfb3ca3c804344ffe334d59561c`, NRO SHA256 `0b4f35212c58c493abe9f204c33757e0c6884456de48af7f2462db9ccf5a5e89`) fixes both bugs found in `LOGS 12062026-0831` (`NATIVE SCENE=1`): adds `sceneTransientGroup` (bindings `0:0`, `0:1`, `0:2`) for transient immediate scene draws (fixing `[dk] FATAL: Missing buffer binding 0:2` on fog-range draws) and adds a 1024-entry `m_planCache` (keyed on `PipelineConfig` alone) plus a 1024-entry `m_matCache` (eliminating the 750/sec `compile_scene_material()` WGSL regeneration storm on Core 0 that starved `uam`).

Stage95 (internal build **4713**, module `af4e8a636f3b0412cf3ac95929f0356120408fcc`, NRO SHA256 `cf84af68773700318627642028802c07ef305af108d3671349c80ddb50eff027`) fixes the three root causes identified in `LOGS 12062026-0856`: (1) fast-shader-first scheduling in `switch/deko/shaders.cpp::take_job()` (`<=4 KiB` GLSL before giant 45–86 s shaders, stopping head-of-line blocking of intro/menu shaders); (2) mixing `bgRef` + `targetKey` into `m_matCache`'s set index in `native_scene_runtime.cpp` (eliminating 4-way set thrashing across textures sharing a pipeline); and (3) detecting and rejecting mutable/skinned indexed arrays from immutable `GeometryStore` (stopping per-frame `dkMemBlockCreate` allocations).

Stage96–97 (internal build **4715**, module `20d1f724ea88b47c4ae8dc234c21dc9ba8727034`) fix both issues found in `LOGS 12062026-0917` and verified in Ryujinx (`E:\ryujinx_test`): (1) disable Switch Deko3D ubershaders end-to-end across `extern/aurora/lib/gx/uber.cpp`, `switch/src/host_switch.cpp::uberShaderMode()`, and `GXAurora.cpp` (`0 uber` draws; `longest` shader compile cut from **43.8 s → 1.9–2.9 s**, eliminating both the black intro video/menu stall and the Select Craft Maxwell GPU fence hang); and (2) flush `dksh_local.bin` every 8 compiled shaders in `switch/deko/shaders.cpp` (verified `0 → 56 → 99 → 131` shaders persisted across boots). Ryujinx pixel captures (`COS_DK_CAPTURE=1`) verified clean rendering of the Dolby/Star Wars splash, Stormtrooper intro movie, Start/Options (with background video and selector icon), Select Game (animated preview + 3D X-Wing), and Select Craft → Mission 2 load.

Stage98 (internal build **4717**, module `7982d873a42b857fb4859bbf61227e1b5f58cc0d`) adds a GameCube **GX Shader Variant Predictor** (`switch/tools/gx_variant_predict.py`), a **parallel native PC `uam` shader pre-baker** (`switch/tools/prebake_dksh_pc.py` + `build-switch/host-uam/uam.exe`), and **automatic side-by-side shader seed loading** (`initial_dksh_cache.bin` + `initial_pipeline_cache.db` placed next to the NRO in `sdmc:/switch/RogueLeader-NX/`, preserved by `updater_switch.cpp`). Pre-baked from `1,602` recorded + `2,400` predicted GX variants into **1,810 compiled Maxwell shaders** and **3,892 stage records** (`0` `uam` failures). Clean-install Ryujinx verification (with `cache/` completely wiped) loaded all 1,810 shaders in **71 ms**, seeded all 2,405 pipelines (`0.1 ms`/pipeline), and ran with `skipped=0`, `uber=0`, `queued=0`, `shaders_waiting=0`.

Stage99A (config A/B on build **4717**, real Switch drop `LOGS 12072026-0850`) confirmed `R2_GP_RAW=1` reproduces the Stage 26 pause/resume crash (`unknown FIFO opcode 12`) and increases Core 2 load (`R2_GP_RAW=0` kept permanently), excluded `R2_NATIVE_SCENE=1` (split-scene shaders stripped from Stage 98 seed), and kept `R2_FIFO_LIGHT_BLOCK=1` (`fill_uniform_state` `3.98 → 2.98 ms` on Core 0).

Stage99B (internal build **4718**, module `9582f6bd1dac3cad492ee46dbb91d1ccd7fb0829`) optimizes the Core 2 `gx_bridge` bottleneck (`33.8 ms` in heavy Hoth combat on 4717): fast-path `onCommand()` for BP/CP/XF/NOP under `native::active()`, inline `ensureFrameFast()`, single-call 128B `textureProbe()`, same-frame/epoch `outTexture` deduplication, power-of-2 `execute()` ring without `memcpy`/`% 48`, and TLS-free `flush_pending()`/`bp()`/`commit_native()` fast paths. Verified in Ryujinx (`0 FATAL / 0 OSPanic / 0 GPU stalled / 0 uber / 0 skipped`, 14 crisp captures) and on real Switch hardware (`LOGS 12072026-0923`, `407 s`, `9,248` frames, pause/resume crash fixed, `0` uber, `0` audio underruns): Hoth level-22 registered CPU dropped to `c0 26.08 / c1 32.89 / c2 25.56 ms` (`gx_bridge` 22% CPU / ~9.85 ms avg), and heavy Hoth `profile-007` dropped `53.6 → 50.23 ms` (`onCommandSlow` `10.87 → 7.01 ms`, `textureProbe`/`ensureFrame`/`flush_pending` gone from top 12, Core 2 total `-6.8 ms`).

Stage100 (internal build **4719**, module `9c56a6f9a2761990ca6fafccf4a144d3d1e96170`) eliminates Core 1 non-guest runtime overhead: coalesced 16 KiB immediate `GX DECODED` batching, direct linked-FIFO `burst32()` fast path, zero-`memmove` `s_walkCmd`, inline `cmdLengthFast()`, register-resident `native_reverb::process()`, and cached `aurora::pad::assign()` (`input::sources_generation()`). Verified in Ryujinx (`0 FATAL / 0 OSPanic / 0 GPU stalled / 0 uber / 0 skipped`, 18 crisp captures) and on real Switch hardware (`LOGS 12072026-0956`, `243.9 s`, `6,848` frames, `0` skipped/`0` uber/`0` shaders compiled): level 22 Hoth rose **`22.3 → 25.6 fps`** (`+14.8%`), cutting registered CPU across all 3 cores (`c0 26.08 → 22.96 ms`, `c1 32.89 → 29.67 ms`, `c2 25.56 → 21.20 ms`).

Stage101 (internal build **4720**, module `874cfdeda0909dc1c5f52da23e719eb479994e57`) combines major structural levers across all 3 cores: **`RL_NX_FASTMEM=1`** on the 23-native baseline, lock-free 64-entry TLS Dawn `--wrap` object lookup cache + unified `BindGroup` refcounting, zero-alloc `resolve_pipeline()`, branchless `pos_layout()`, TLS `onWorker()`, expanded `onCommand()` fast paths, and raw `s_decPayBuf`. Verified in Ryujinx (`0 FATAL / 0 OSPanic / 0 GPU stalled / 0 uber / 0 skipped`) and on real Switch hardware (`LOGS 12072026-1029`, `296 s`, `8,786` frames): level 22 Hoth rose **`25.6 → 29.4 fps`** (`+32%` vs 4718), **Core 2 dropped to `16.29 ms` avg (under 16.67 ms)**, **Core 0 dropped to `17.42 ms` avg** (`deko3d record` `8.60 → 5.88 ms`, `onCommandSlow` `7.76 → 1.35 ms`), isolating **Core 1 (`29.44 ms` avg, 89% CPU)** as the sole remaining bottleneck.

Stage102–102C (Console build **4725**, module `aacd53707cafb776ee99cf0a45dbdb430a4f8718`) lands Hybrid Zero-Fault Fastmem (static RAM/UC/LC zero-branch hardware fastmem + inline 3-insn soft-TLB for paged VM, eliminating Horizon `svcMapProcessMemory` VM aliasing), immediate `R2_GP_RAW=1` + Core 2 `GX MESHES`, full-ABI `R2RECOMP_REGCALL` (4,930 functions / 21,866 direct call sites), NEON `hle_PSMTXConcat`, and reduced `workerMain` spin. Real Switch hardware drop `LOGS 12072026-1602` ran **17 minutes (`1,019.6 s`, `21,752` frames)** with **0 crashes / 0 audio underruns**: level 22 = **59.0 fps**, level 3 = **54.0 fps**, full Hoth ground battle (level 1, `7,964` draws/frame) = **18.3 fps** (`c0 29.69 / c1 32.81 / c2 38.93 ms`, GPU median `9.72 ms`).

Stage103 (Console build **4727**, module `aaa73f8d13d4de6d28e7ad20f01383ef5892bdf4`) targeted all 3 cores (Core 1 PSQ hybrid fastmem + float `psqLoadQF`/`psqStoreQF`; Core 2 `execFast()` + O(1) `Group::byBinding[32]` + cached `DkResHandle`; Core 0 bulk `fill_uniform_state`/`copy_xf_data`). Real Switch drop `LOGS 12072026-1722` (`249.4 s`, `8,015` frames, `0` crashes/`0` shaders/`0` uber) cut `deko3d record` **`-34%` (`8.32 → 5.48 ms`)** and Core 2 `render` **`-17%` (`16.15 → 13.37 ms`)** at matched `~8k` draws (`40–50 fps` on `4.3k–6.5k` draw scenes), while exposing a `25–55 ms/frame` Core 2 `GX MESHES` O(K²) fallback thrashing bug on ultra-heavy scenes.

Stage104 (Console build **4729**, module `1b8e3d7a626dfdc54a601007580ff3105bead1c9`) eliminated the Core 2 `GX MESHES` O(K²) thrashing (`onMeshCanAccept` pre-filter + `meshSkipUntil` + 4,096-slot cache), added pass-local 16-entry pipeline + 32-entry texture caches in `switch/deko/direct.cpp`, fixed redundant per-draw zfreeze/NBT updates in `draw_compiled_mesh()`, and inlined VM TLB + Locked Cache into non-F `rd8..wr32`. Real Switch full-game drop `LOGS 12072026-1935` (`~49 min`, 106 profiles across all levels) confirmed `GX MESHES` admissions dropped ~7,400× (`4,857` in 34 min vs `4.49M` in 4 min), `native-cache` hit rate rose to `78.5%–91.3%`, `lc_rd=0`, median GPU = `5.19 ms`, Core 0 `45–65%`, Core 2 `37–55%`, leaving Core 1 (`70–98.2%`) as the #1 bottleneck and diagnosing a level-load `PE_FINISH` lost-wakeup deadlock in `f_7FD462B4` (`queue=0x7FE0C6F4`).

Stage105–105B (Console build **4733**, module `a96ebb8a4271d44d517ab6d9c99d911d475867c8`; Ryujinx Probe build **4734**, module `2a7f38e95dc3a4fd507e1acaafcec2aeea9e71cd`) fixes the `0x7FE0C6F4` level-load deadlock (`safepoint` deferral at `0x7FD46400`), inlines quantized `psqLdF`/`psqStF` fast paths into `ctx.h`, adds direct RAM `burst32` + contiguous bulk `gxNativeFifoAppend`, adds `s_rdCached` + `32 KiB` publish batching in `gx_bridge.cpp`, removes 3 `seq_cst` atomic barriers per call from `rt::run()` across all hot natives + tightens `nativeSpan()`, and enables `R2_QPS_37DC=1` & `R2_QPS_33C4=1` in `settings.cfg`. Verified in Ryujinx (`0 FATAL / 0 OSPanic / 0 GPU stalled / 0 uber / 0 skipped`, `psq_ld_q=0`); staged in `build-switch/tmp/stage105b/`.

Remaining work: real Switch hardware verification of Build **4733** (deadlock fix + Core 1 FPS gain).

For an agent handoff, read [AGENTS.md §8.9 and §11](AGENTS.md): the accepted architecture,
remaining milestones, Stage81 API contract and Stages82–85 semantic ledgers are authoritative. Build
and audit evidence is retained locally under `build-switch/tmp/stage81/` through `stage85/`. Ryujinx remains busy:
the current authorization is **build only**, with no deployment or emulator/device runs.

## What you need

- A Nintendo Switch running custom firmware with the Homebrew Menu (hbmenu).
- **Title takeover.** Start the homebrew by holding **R** while launching a game, not from the Album.
  Applet mode leaves too little memory for the game's 256 MiB address space, and the port says so on
  screen if it detects it.
- Your own disc image of Rogue Leader (USA, rev 0): `.iso`, `.gcm`, `.rvz` or `.wia`.

## Installing

1. Download **`RogueLeader-NX.nro`** and **`RogueLeader-NX-v0.2.0-shaders.zip`** from the [Releases](https://github.com/digdat0/RogueLeaderNX/releases) page.
2. Copy `RogueLeader-NX.nro`, your legally dumped disc image, and the extracted contents of `RogueLeader-NX-v0.2.0-shaders.zip` into the same folder on your SD card:

```
sdmc:/switch/RogueLeader-NX/RogueLeader-NX.nro
sdmc:/switch/RogueLeader-NX/<your Rogue Leader disc>.rvz      (any name; one image only)
sdmc:/switch/RogueLeader-NX/initial_dksh_cache.bin            (from shaders zip — 4,532 pre-compiled shaders)
sdmc:/switch/RogueLeader-NX/initial_pipeline_cache.db         (from shaders zip — 3,468 pre-seeded pipelines)
sdmc:/switch/RogueLeader-NX/config/settings.cfg               (from shaders zip — or auto-created on first boot)
```

3. Start **RogueLeader-NX** from the Homebrew Menu under **title takeover** (hold **R** while launching any game).

### First launch & upgrading from v0.1.0

- **Optimized settings (automatic on fresh install):** If `config/settings.cfg` does not exist yet, v0.2.0 automatically extracts its verified optimized settings on first boot.
- **Upgrading from v0.1.0:** Replace your old `config/settings.cfg` with the one from the zip (or delete `config/settings.cfg` so v0.2.0 generates a fresh one). To pick up the full 4,532-shader seed cleanly, also delete any old `cache/deko/dksh_local.bin` and `cache/aurora/pipeline_cache.db` before launching.
- **Pre-compiled shader cache:** Placing `initial_dksh_cache.bin` and `initial_pipeline_cache.db` next to `RogueLeader-NX.nro` pre-loads **4,532 compiled Maxwell shaders** (~350 ms) and **3,468 pipelines** on startup, eliminating almost all in-mission shader compilation stutter. The game creates its other folders itself:

| Folder | What is in it |
|---|---|
| `config/` | `settings.cfg` (the in-game menu's saved settings and any other option), Aurora's `input.json` |
| `cache/` | shader and pipeline caches, downloaded updates |
| `logs/` | `log.txt` for the last run (see *Reporting a problem*) |
| `saves/` | the memory card image |
| `mods/hd/` | optional HD texture pack (below) |

Saves are a GameCube memory card image in `saves/`. A `.raw` card from Dolphin or Nintendont can be copied
there as it is.

## The `-` menu

Tap **Minus** to open the options panel over the game and tap it again to close it. While it is open the
game sees no controller input.

- **Up / Down** moves, **A** switches the row.
- **L / R** (or **Left / Right**) changes the tab when the Debug tab is shown.

**Game tab**

| Row | What it does |
|---|---|
| FRAME RATE | shows the frame counter at the top of the screen |
| INVERT FLIGHT | flips the stick's up/down while you are flying a craft (off by default) |
| RUMBLE | controller vibration on or off (on by default) |
| HD TEXTURES | uses the HD texture pack, if one is installed (below) |
| GAME LOGGING | adds detail to the log for bug reports (off by default) |
| UPDATE | looks for a newer release on GitHub and installs it |

Settings are remembered between runs. Delete `config/settings.cfg` to go back to the defaults.

## HD textures

RL-NX can load a Dolphin-format texture pack from `sdmc:/switch/RogueLeader-NX/mods/hd/`.

**Credit goes to General_Han_Solo for the HD texture pack.** Nothing was changed in the textures except
down-sampling them to a size that performs well on the Switch 1. The conversion tool,
[`switch/tools/hd_pack_shrink.py`](switch/tools/hd_pack_shrink.py), is in this repository: run it on the
original pack with a different preset if you want a different size trade-off, for example higher
resolution.

- Down-sampled pack for the Switch (download): <https://mega.nz/file/IMdn2JQC#6VKreFPqE9n9Oyxu58Kpo3mcaDSFdwHkkxvephdvlzg>
- Original pack: <https://emulationking.com/nintendo/gamecube/games/starwarsroguesquadroniirogueleader/texturepacks/generalhansolo/>
- Dolphin Emulator Forum thread: <https://forums.dolphin-emu.org/Thread-star-wars-rogue-leader-rebel-strike-jedi-knight-23rd-march-2026>

To use it, unpack the pack's `GSWE64` folder into `sdmc:/switch/RogueLeader-NX/mods/hd/`, then switch **HD TEXTURES**
on in the `-` menu.

## Updating

The **UPDATE** row in the Game tab asks GitHub for the latest release of
[digdat0/RogueLeaderNX](https://github.com/digdat0/RogueLeaderNX/releases). If there is a newer release it
offers to download it; if there is none, nothing is offered. After the download it asks to restart and
starts the new version by itself. You can also copy a new `RogueLeader-NX.nro` over the old one by hand.

## Reporting a problem

Open an issue on the [Issues](../../issues/new/choose) page. Please include:

- the version (shown in the log's first line),
- what happened, in which mission or menu, and whether it happens every time,
- **the log**: `sdmc:/switch/RogueLeader-NX/logs/log.txt` from the session where it happened (copy it before
  starting the game again, because each start replaces it). Turn **GAME LOGGING** on in the `-` menu first
  if you can, since it adds detail. The log shows paths from your SD card but nothing else personal,
- a screenshot or a short video for anything you can see.

## Building

Requirements: devkitPro with devkitA64 and the Switch portlibs, CMake 3.25+, Ninja, Git Bash on Windows
(or any POSIX shell), and your own disc image. The first build recompiles the game from your disc into
`build-switch/gen/`, which is yours alone and is never committed or shared.

```bash
bash switch/tools/prepare-refs.sh   # once: fetches the reference trees
bash switch/build-dawn.sh           # once
bash switch/build-sdl.sh            # once

RL_NX_DEKO=1 bash switch/build.sh 8     # -> build-switch/RogueLeader-NX.nro (deko3d, the console build)
```

`AGENTS.md` is the complete developer handoff: architecture, build, debugging, current state and the
plan. Older port notes are kept for history in `docs/archive/`.

## Credits

- **Red Two** by [gminustwo](https://github.com/gminustwo/red_two), the static recompilation this port is built on.
- **Aurora** by [encounter](https://github.com/encounter/aurora), the GX renderer.
- **General_Han_Solo**, the HD texture pack ([down-sampled Switch version](https://mega.nz/file/IMdn2JQC#6VKreFPqE9n9Oyxu58Kpo3mcaDSFdwHkkxvephdvlzg), see above).
- **davy** on SteamGridDB, the [Rogue Leader icon art](https://www.steamgriddb.com/grid/544663).
- Switch homebrew groundwork from [KartPadNX](https://github.com/KawaiiBunga/KartPadNX), [Melee-NX](https://github.com/KawaiiBunga/Melee-NX) and [SwitchWaker](https://github.com/centollOS/SwitchWaker) (notices in `switch/licenses/`).
- [devkitPro](https://devkitpro.org/), [libnx](https://github.com/switchbrew/libnx), [deko3d](https://github.com/devkitPro/deko3d), [uam](https://github.com/devkitPro/uam) and the Switch homebrew community.

The port was made by digdat0. The previous README for upstream Red Two on PC is kept in
[`docs/README.RedTwoPC.md`](docs/README.RedTwoPC.md).

## Legal

This repository's own code is under the licences in `LICENSE` and `switch/licenses/`: Red Two and Aurora
are MIT, deko3d is zlib, Dawn is Apache-2.0, and the Switch layer is GPL-3.0 with MPL-2.0 file-level pieces.
It contains no code or assets from the game. Star Wars and Rogue Leader are trademarks of Lucasfilm Ltd.;
Nintendo Switch and GameCube are trademarks of Nintendo. This project is not affiliated with or endorsed
by them.
