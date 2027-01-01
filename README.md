# Star Wars Rogue Squadron II: Rogue Leader Switch Port (RogueLeaderNX)

Star Wars Rogue Squadron II: Rogue Leader (GameCube, USA, `GSWE64` revision 0) running natively on a
Nintendo Switch as a homebrew `.nro`. It is a Switch port of [Red Two](https://github.com/gminustwo/red_two) 
by gminustwo, a static recompilation of the game. 

This repo and NRO do not include any Nintendo assets. You need your own legally obtained copy of Star Wars Rogue Squadron II: Rogue Leader, dumped to an .iso file or compressed to an .rvz file with Dolphin. We do not condone piracy and will not respond to requests for game image files!

> NOTE: This is an AI assisted project.

**License:** RogueLeader-NX is free software under the [GNU General Public License v3.0 (GPL-3.0)](switch/licenses/LICENSE.RogueLeader-NX). Parts by other authors keep their own licences, see [Legal](#legal).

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
- **Picture:** The game draws at 1280x720 widescreen by default. On the TV you can choose 1920x1080 (**DOCKED** in the `-` menu).

The game creates these folders itself:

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

- The **D-pad** or the **left stick** moves, **A** switches the row.
- **L / R** changes the tab. On the three stick rows, **Left / Right** changes the value.

**Game tab**

| Row | What it does |
|---|---|
| FRAME RATE | shows the frame counter at the top of the screen |
| INVERT FLIGHT | flips the stick's up/down while you are flying a craft (off by default) |
| RUMBLE | controller vibration on or off (on by default) |
| HD TEXTURES | uses the HD texture pack, if one is installed (below). Turns itself on the first time the game finds a pack |
| DOCKED | the picture on the TV: 720P (default) or 1080P. Handheld always uses 720p, and the game switches by itself when you dock or undock |
| GAME LOGGING | adds detail to the log for bug reports (off by default) |
| SKIP LOGOS | runs quickly through the notices and logos at start, from the next launch |
| SKIP CUTSCENES | press **B** in a cutscene or the opening crawl to run through it to the next gameplay |
| INVINCIBILITY | your ship cannot be destroyed |
| INFINITE LIVES | losing a ship does not cost a life |
| INFINITE BOMBS | bombs, torpedoes, missiles and the other secondary weapons do not run out |
| ALL TECH UPGRADES | every ship has every tech upgrade at its best, from the next mission. Off by default, also with a 100% save; your save is not changed |
| MISSION TIME | Tatooine Training and Imperial Academy Heist change with the time of day. SYSTEM TIME (default) uses the console's clock; MORNING, DAY, EVENING and NIGHT pick a version from the next mission start. Back to SYSTEM TIME at every launch |
| STICK SENSITIVITY | 50% to 200%: how soon the stick reaches a full turn (100% by default) |
| STICK DEADZONE | 0% to 50%: raise it if your ship drifts with the stick let go (15% by default) |
| STICK RESPONSE | SMOOTH (default), LINEAR, or GAMECUBE |
| RETRY MISSION | starts the mission over from the beginning, with 3 lives. Press **A** twice |
| UPDATE | looks for a newer release on GitHub and installs it |

**Controls tab**

Shows what every button does in flight. **ZL** is the full brake, **L** the gentle brake. **L + ZR** speeds up without the boost or moving the wings.

Settings are remembered between runs. Delete `config/settings.cfg` to go back to the defaults.

## Performance

Average frame rate in each mission, played on a Switch in handheld mode at 1280x720 widescreen with HD textures on.
The game's own maximum is 60 FPS. Pauses and loading are left out.

| Mission | Average FPS |
|---|---|
| Tatooine Training | 58.9 |
| Death Star Attack | 59.8 |
| Ison Corridor Ambush | 59.9 |
| Battle of Hoth | 59.7 |
| Prisons of the Maw | 59.6 |
| Razor Rendezvous | 59.8 |
| Vengeance on Kothlis | 59.9 |
| Imperial Academy Heist | 59.8 |
| Raid on Bespin | 59.5 |
| Battle of Endor | 59.8 |
| Strike at the Core | 59.9 |
| *Bonus:* Death Star Escape | 59.8 |
| *Bonus:* Asteroid Field | 59.5 |
| *Bonus:* Triumph of the Empire | 59.9 |
| *Bonus:* Revenge on Yavin | 59.1 |
| *Bonus:* Endurance | 59.8 |

**Docked at 1080p:** performance may be slower than at 720p, with short drops in big battles. A slight overclock can help
reduce that. For the smoothest play, leave **DOCKED** on 720P.

## HD textures

RL-NX can load a Dolphin-format texture pack from `sdmc:/switch/RogueLeader-NX/mods/hd/`.

**Credit goes to General_Han_Solo for the HD texture pack.** Nothing was changed in the textures except
down-sampling them to a size that performs well on the Switch 1. The conversion tool,
[`switch/tools/hd_pack_shrink.py`](switch/tools/hd_pack_shrink.py), is in this repository: run it on the
original pack with a different preset if you want a different size trade-off, for example higher
resolution.

- Down-sampled pack for the Switch (download): <https://mega.nz/file/JdcEgIbD#nBf-RO_Dn6s5dMkl3RvDQnQCSNSsV8avUvvA_zlKT_k>
- Original pack: <https://emulationking.com/nintendo/gamecube/games/starwarsroguesquadroniirogueleader/texturepacks/generalhansolo/>
- Dolphin Emulator Forum thread: <https://forums.dolphin-emu.org/Thread-star-wars-rogue-leader-rebel-strike-jedi-knight-23rd-march-2026>

To use it, start the game once (it creates the `mods/hd/` folder), unpack the pack's `GSWE64` folder into `sdmc:/switch/RogueLeader-NX/mods/hd/`, and start the game again. **HD TEXTURES** turns itself on the first time a pack
is found; you can switch it off in the `-` options menu, and it stays off.

## Reporting a problem

Open an issue on the [Issues](../../issues/new/choose) page. Please include:

- the version (shown in the log's first line),
- what happened, in which mission or menu, and whether it happens every time,
- **the log**: `sdmc:/switch/RogueLeader-NX/logs/log.txt` from the session where it happened (copy it before
  starting the game again, because each start replaces it). Turn **GAME LOGGING** on in the `-` menu first
  if you can, since it adds detail. The log shows paths from your SD card but nothing else personal,
- a screenshot or a short video for anything you can see.

## Credits

- **Red Two** by [gminustwo](https://github.com/gminustwo/red_two), the static recompilation this port is built on. Many thanks for your great port!
- **Aurora** by [encounter](https://github.com/encounter/aurora), the GX renderer.
- **General_Han_Solo**, the HD texture pack ([down-sampled Switch version](https://mega.nz/file/JdcEgIbD#nBf-RO_Dn6s5dMkl3RvDQnQCSNSsV8avUvvA_zlKT_k), see above).
- **davy** on SteamGridDB, the [Rogue Leader icon art](https://www.steamgriddb.com/grid/544663).
- Switch homebrew groundwork from [KartPadNX](https://github.com/KawaiiBunga/KartPadNX), [Melee-NX](https://github.com/KawaiiBunga/Melee-NX) and [SwitchWaker](https://github.com/centollOS/SwitchWaker) (notices in `switch/licenses/`).
- The Switch Port Zone Discord community, many learnings and information shared! 
- [devkitPro](https://devkitpro.org/), [libnx](https://github.com/switchbrew/libnx), [deko3d](https://github.com/devkitPro/deko3d), [uam](https://github.com/devkitPro/uam) and the Switch homebrew community.

The port was made by digdat0. The previous README for upstream Red Two on PC is kept in
[`docs/README.RedTwoPC.md`](docs/README.RedTwoPC.md). Please do not report issues to the RedTwo team for this port.

## Legal

RogueLeader-NX is licensed under the [GPL-3.0](switch/licenses/LICENSE.RogueLeader-NX). The parts it is built on
keep their own licences: Red Two ([`LICENSE.RedTwo`](LICENSE.RedTwo)) and Aurora are MIT, deko3d is zlib, Dawn is Apache-2.0,
and some Switch files are MPL-2.0 (notices in `switch/licenses/`).
It contains no code or assets from the game. Star Wars and Rogue Leader are trademarks of Lucasfilm Ltd.;
Nintendo Switch and GameCube are trademarks of Nintendo. This project is not affiliated with or endorsed
by them.
