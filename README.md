# RogueLeaderNX: Star Wars Rogue Squadron II: Rogue Leader for Nintendo Switch

Star Wars Rogue Squadron II: Rogue Leader (GameCube, USA, `GSWE64` revision 0) running natively on a
Nintendo Switch as a homebrew `.nro`.

It is a Switch port of [Red Two](https://github.com/gminustwo/red_two) by gminustwo, a static
recompilation of the game. 

This repo and NRO do not include any Nintendo assets. You need your own legally obtained copy of Star Wars Rogue Squadron II: Rogue Leader, dumped to an .iso file or compressed to an .rvz file with Dolphin. We do not condone piracy and will not respond to requests for game image files!

> Status: **v0.2.4** — playable on retail Switch hardware in handheld mode at 720p (stock 1020 MHz CPU).
> The five performance options below are enabled by default. On the development build used for this
> release (4846), two stock handheld flights averaged 59.07 FPS and 49.92 FPS on Hoth respectively.
> Heavy Hoth combat still drops below 60 FPS. New shaders may stutter on first use.

## What you need

- A Nintendo Switch running custom firmware with the Homebrew Menu (hbmenu).
- **Title takeover.** Start the homebrew by holding **R** while launching a game, not from the Album.
  Applet mode leaves too little memory for the game's 256 MiB address space, and the port says so on
  screen if it detects it.
- Your own disc image of Rogue Leader (USA, rev 0): `.iso`, `.gcm`, `.rvz` or `.wia`.

## Installing

1. Download **`RogueLeader-NX.nro`** and **`initial_cache.bin`** from the [Releases](https://github.com/digdat0/RogueLeaderNX/releases) page.
2. Copy `RogueLeader-NX.nro`, `initial_cache.bin`, and your legally dumped disc image into the same folder on your SD card:

```
sdmc:/switch/RogueLeader-NX/RogueLeader-NX.nro
sdmc:/switch/RogueLeader-NX/initial_cache.bin                 (pre-compiled shader + pipeline cache seed)
sdmc:/switch/RogueLeader-NX/<your Rogue Leader disc>.rvz      (any name; one image only)
```

3. Start **RogueLeader-NX** from the Homebrew Menu under **title takeover** (hold **R** while launching any game).

### First launch & upgrading

- **Optimized settings (automatic):** On first boot, if `config/settings.cfg` does not exist yet, RL-NX automatically writes its verified optimized settings.
- **Pre-compiled shader cache (`initial_cache.bin`):** On launch, RL-NX automatically extracts `initial_cache.bin` once into `cache/seed/` and pre-loads the seeded Maxwell shaders and pipelines, eliminating almost all in-mission shader compilation stutter.
- **Upgrading from an older release:** Replace `RogueLeader-NX.nro` and `initial_cache.bin` in `sdmc:/switch/RogueLeader-NX/`. If upgrading from v0.1.x, delete your old `config/settings.cfg` so v0.2.4 generates a fresh one, and delete any legacy `initial_dksh_cache.bin` / `initial_pipeline_cache.db` files next to the NRO. The game creates its other folders itself:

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
| UBO SPLIT | reuses unchanged material data (on) |
| QUEUE FAST | reduces locking when submitting render work (on) |
| QUEUE WAKE | signals the render worker when work arrives (on) |
| RENDER CORE2 | requests CPU core 2 for the render worker (on) |
| OPT PACK | enables faster geometry, texture and uniform handling (on) |
| PERF LOG | records performance summaries for troubleshooting |
| PROFILER, GPU TIMING, BRIDGE TIMING, 136 DETAIL, QUEUE TIMING | diagnostic tools, normally off |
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
