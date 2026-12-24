# Architecture plan for 60 FPS at 1280x720 wide + HD textures

Written 2026-12-22 (Stage 173). Target: heavy Hoth at a steady 60 FPS on a stock Switch.

## Where heavy Hoth stands (build 4955, profiler off, measured on the console)

| Draws per frame | FPS | Core 0 | Core 1 | Core 2 |
|---|---|---|---|---|
| 8-10k | 56.6 | 14.4 ms | 16.8 ms | 12.4 ms |
| 10-12k | 51.7 | 17.0 ms | 18.6 ms | 14.2 ms |
| 12k+ | 46.4 | 18.6 ms | 19.0 ms | 16.3 ms |

A frame has 16.7 ms. Core 0 and Core 1 are both over it, so cutting only one of them gains nothing. Over half of the
samples on every core are waiting for memory, and only changes that moved less data have ever gained anything. The GPU
averages about 14 ms at the peaks, with worst frames of 18.4-19.5 ms.

Working targets for the 12k+ case: Core 0 and Core 1 at or under 14.5 ms, Core 2 at or under 13 ms, GPU at or under 14 ms.

## Finding 1: a terrain tile is one short formula, written out in full three times

About 2,900 of the 10,500 draws in a heavy frame are terrain tiles. Every tile is one of four fixed grids (8x8, 4x4, 2x2,
1x1 cells). Its vertex indices are `first + row * step + column`, the same value for all four attributes, and the tile
differs from the next one only in `first`, `step`, a texture offset and sometimes a texture.

- Core 1 writes this out as up to 1,176 bytes of strips plus 21-42 bytes of state per tile (`continueTiles141`).
- Core 2 scans it, checks the indices and forwards state and strips (`rlnxGridRun`, `onCommand`).
- Core 0 copies it again, writes triangle indices and a matrix table (`append_grid`).

**Change A1, tile instances.** Core 1 writes one packet per list with a 16-byte record per tile. Core 2 applies the final
state and passes the records on. Core 0 issues one indexed draw per texture, tiles of all sizes together: the index buffer
names tile, row and column, and the vertex shader works out the index and the texture offset from the record. (Instancing
was the first idea; it needs one draw per size and gains nothing here.) Every core can turn a packet back into the game's own
commands and use the old path. Packet: `extern/aurora/lib/gx/tile_packet.hpp`; test: `switch/tools/test_stage173.py`. Shared grid corners are also
shaded once instead of twice (81 instead of 144 for the large tile).

**Change A2, terrain vertices off Core 1.** `TerrainStrip3494/37DC/33C4` turn 7-byte height cells into 11-byte vertices
that only the GPU reads. They become jobs for a core with time to spare, or part of the vertex shader.

## Finding 2: models are uploaded again although nothing changed

97-100% of the uploaded model array bytes are the same as in the frame before (census build, Death Star mission). Heavy
Hoth uploads 2.4-3.1 MB of arrays, about 1.2 MB of uniforms, 1.1 MB of vertices and 0.5 MB of indices per frame. 52-76%
of state writes repeat the value already there.

**Change B, retained models and materials.** Arrays stay in GPU memory across frames and are replaced only when guest
memory changed. Materials get a handle, so a repeated material costs a lookup instead of a rebuild.
Constraint: a hash or a partial sample never counts as proof that memory is unchanged; every reuse needs either a write
barrier that catches every writer, or a full compare on a core with time to spare.

## Finding 3: once drawing is cheap, the cores need re-dividing

**Change C.** With A and B done, Core 0 and Core 2 have room for work that is on Core 1 today (matrices, bones, culling).
**Change D.** GPU peaks: fewer full-screen copies and pass breaks, no staging copies for data that is already resident.

## What was built (2026-12-23)

- **Tile packets (A1).** One packet per tile list, one indexed draw per texture.
- **Terrain vertices as jobs (A2).** `src/runtime/hle_terrain_build.cpp` records the rows on Core 1; Core 2 builds them. A thread that
  needs the vertices builds what is left. The bridge outranks the job worker on Core 2, so a row can be stuck half built; the thread that
  needs it then builds that row again (same bytes, same place) instead of waiting. 230,876 rows compared byte for byte with the
  game's own code (`R2_TERRAIN_VERIFY=1`); `R2_TERRAIN_JOBS=0` turns the jobs off.
- **Growing arrays.** A model array that was sent before and only got longer is sent once; a full compare decides, not a hash.
- **StableList.** The render worker reads a frame's texture sets while Core 0 still adds to them. The list was a vector that moved
  when it grew, so the worker could read freed memory. A possible cause of the two GPU page faults in Hoth with 4955; not proven.
- **Exact profile.** `RL_NX_INSTR_PGO`: the PC program counts every block of the game, runtime and Aurora on scripted Hoth flights and
  the attract demos, with the console's NEON paths (`RL_NX_PC_NEON`), and the Switch build uses those counts. Aurora and the deko
  backend are built with Clang for this (`switch/cmake/clang-aurora-cxx.sh`, `-ffixed-x18` because the fault path returns through x18).
- **No picture copy (part of D).** A display copy that covers the frame and clears it hands the frame buffer image itself to the
  present step; drawing goes on in the second image of the pair. The clear pass after it, which nobody sees, is dropped. Off: `R2_EFB_SWAP=0`.
  4955 spent about 1.7 ms of GPU time on these steps in heavy Hoth.
- **Seed database.** `switch/tools/seed_tile_pipelines.py` adds the tile versions of every pipeline and drops rows with old keys (8,869 -> 6,275);
  a tile version exists only for pipelines with the matrix pool (`pool_pipelines.py`).

## Expected savings (estimates from the 4955 profile, not measurements)

| Change | Core 1 | Core 2 | Core 0 |
|---|---|---|---|
| A1 tile instances | -0.7 to -0.9 ms | -1.5 to -2.0 ms | -1.5 to -2.0 ms |
| A2 terrain vertices | -1.0 to -1.5 ms | +0.5 ms if run there | 0 |
| B retained models and materials | -0.3 ms | -1.5 to -2.0 ms | -3 to -4 ms |
| C rebalance | -1 to -2 ms | +1 ms | +0.5 ms |

Part of Core 1's time is waiting for the other two cores, so its real gain can be larger than this table says.

## Why this is not the Stage 77-93 native scene attempt again

That attempt kept the original emitters running and built a second path beside them, so it added work. Every change here
removes the producer: a tile that becomes a record is never written as strips.

## How it is checked without the console

- `switch/pctest`: the same generated code, runtime and renderer as a Windows program, with scripted Hoth flights.
  It counts work per frame and compares pictures between the old and new path.
- The emulator checks that the real Switch build draws correctly.
- Neither can prove 60 FPS on the console. PC results show how much work is gone; the Switch figure stays an estimate
  until a hardware flight.
