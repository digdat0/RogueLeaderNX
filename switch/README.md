# RL-NX: the Switch layer

Status, architecture, build, debugging and the plan are in `../AGENTS.md` (the one current document).
This file only records where the layer's parts came from. The 2026-11-23 version, with its old status,
black-screen checklist and boot.cfg notes, is `../docs/archive/switch-README-2026-11-23.md`.

## What came from where

| Part | Origin | Licence |
|---|---|---|
| `src/` (log, dlmalloc, threads/exit, updater, vsync, perf, profiler, SQLite VFS) | SFA-NX via `kit/new_port.py`, renamed `sfa*`/`SFA*` → `rl*`/`RL_NX*` | GPL-3.0, MPL-2.0 pieces — see `licenses/` |
| `deko/` (kd shim, direct recorder, pipelines, present, shader cache) | SFA-NX (Melee-NX / KartPadNX / SwitchWaker) | MPL-2.0 + MIT — see `deko/THIRD_PARTY.md` |
| `uam/` (Mesa GLSL front end + Maxwell codegen) | Melee-NX | see `uam/LICENSE` |
| `third_party/deko3d` | patched build (see `references/deko3d.md` in the skill) | zlib |
| `builder/`, `cmake/`, `tools/` | SFA-NX | GPL-3.0 |

`switch/tools/hooks/pre-push` and `switch/tools/sync-upstream.sh` still describe Foxhollow's upstream;
retarget them at `gminustwo/red_two` (or drop `sync-upstream.sh`, since we follow a 4-day-old upstream
by hand) before the first push.
