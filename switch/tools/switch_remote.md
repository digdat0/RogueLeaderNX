<!-- // RL-NX: User-requested remote helper usage guide. Project rules remain in AGENTS.md. -->
# Switch remote testing

Run commands in PowerShell from `E:\Red Two\RL-NX`. Requires Python 3, sys-botbase and sys-ftpd-light on the Switch, and a reachable local network.

Defaults: Switch `192.168.4.24`, bot TCP `6000`, FTP TCP `5000`. Anonymous FTP is enabled by the user. Installed sys-botbase reports **2.5**; do not assume upstream 2.6 file or kill extensions are available.

```powershell
py -3 -I switch/tools/switch_remote.py --help
py -3 -I switch/tools/switch_remote.py status
py -3 -I switch/tools/switch_remote.py shot
py -3 -I switch/tools/switch_remote.py shot build-switch/tmp/my-screen.jpg
py -3 -I switch/tools/switch_remote.py click MINUS
py -3 -I switch/tools/switch_remote.py hold A 2000
py -3 -I switch/tools/switch_remote.py chord R A --ms 500
py -3 -I switch/tools/switch_remote.py stick LEFT 0.2 0 500
py -3 -I switch/tools/switch_remote.py neutral
```

`click` holds each listed button for 200 ms in sequence. `chord` holds buttons together. `hold` and `stick` durations are milliseconds (50–120000); axes are -1 to 1. Stick directions should be confirmed visually. Supported buttons: A B X Y L R ZL ZR PLUS MINUS HOME CAPTURE DUP DDOWN DLEFT DRIGHT LSTICK RSTICK. Inputs are released/centered after normal completion; use `neutral` after interruption. Each screenshot uses a new local filename and refuses overwriting.

## FTP and logs

Remote paths are relative to `/switch/RogueLeader-NX`; traversal outside that folder is rejected. No deletion, guest memory writes or clock controls are exposed.

```powershell
py -3 -I switch/tools/switch_remote.py ls
py -3 -I switch/tools/switch_remote.py ls config
py -3 -I switch/tools/switch_remote.py get config/settings.cfg build-switch/tmp/console-settings-new.cfg
py -3 -I switch/tools/switch_remote.py put build-switch/tmp/stage30/v21/RL-NX-stage30.nro RL-NX-4656.nro
py -3 -I switch/tools/switch_remote.py put build-switch/tmp/stage30/v21/settings-native-off.cfg config/settings.cfg --replace
py -3 -I switch/tools/switch_remote.py logs
```

Exit the game before replacing its NRO or settings. `put` refuses existing files unless `--replace`; replacements are downloaded first into a new `build-switch/tmp/pre-stage31/remote-<timestamp>/` backup, then uploaded and SHA256 checked by readback. Do not launch after a failed transfer until readback is verified: a timeout can leave a truncated or empty target. Never delete evidence to recover from failures.

`logs` checks the first line of current `log.txt` before importing, then downloads numbered archives and settings into a fresh `E:\ROGUELEADER-NXLOGS\LOGS MMDDYYYY-HHMM` folder. Its JSON manifest records failures; nonzero exit and INCOMPLETE mean the capture is partial. Local destinations are never overwritten. The folder timestamp is capture time, not necessarily the date of the game session.

Anonymous is the default. For authenticated FTP, place `--ftp-user abcd` before the subcommand; a hidden password prompt follows. Alternatively set process-local `RLNX_FTP_USER` / `RLNX_FTP_PASSWORD`. Never save credentials in source or documentation. Override connection defaults with `--host`, `--bot-port`, `--ftp-port` before the subcommand.

## Launch and measure

1. Relaunch the title for each comparison pass. **User policy (2026-12-02): reboot only after a crash.** Exit all software before installation; back up and verify uploads. Use the NRO and matching settings from the same pinned build directory.
2. On HOME select a retail title. Hold R while launching and through profile selection to enter full-memory homebrew. Do not use album applet mode. Select the exact `/switch/RogueLeader-NX/RogueLeader-NX.nro` and confirm launch. Existing forwarders may reference other files; inspect the launcher path.
3. Verify the build in the minus menu and later on the first log line. Navigate the normal START/pilot/mission/craft menus by screenshots and controller commands. Existing AAA pilot has unlocked missions; avoid ERASE GAME.
4. Stage 30 comparison: build 4656; PERF LOG on, PROFILER/GPU TIMING/TERRAIN TIMING off, GP RAW off. Supplied off/on presets differ only in NATIVE TERRAIN. Switch that one row via minus Debug for a live change; fresh title launch per comparison; reboot only after a crash per the user. Full row recipe is in AGENTS.md §11.
5. Death Star Attack: choose X-wing, allow intro/crawl/approach to finish, then shoot the large deflection towers with A. Aim and destroy each tower; tower explosions are a required heavy-workload sample. General flight alone does not establish explosion performance. The mission has a tower-destruction timeout.
6. Keep screenshots and FTP outside clean timing windows. Record route, controls, elapsed times, deaths/reloads and screenshot boundaries. Keep sysmodules/controller settings identical between passes. Never infer a speed gain from the displayed FPS or emulator.
7. End the measured segment, pause and exit the game, then collect logs. If no in-app exit is available, HOME → X → confirm closes the title; avoid doing so during a save. Read the build stamp before analysis. Use `py -3 -I switch/tools/perf_report.py <absolute-log-path> --from <seconds> --to <seconds>` to isolate mission windows and compare actual game frames per elapsed second.

## FTP limitations observed

sys-ftpd-light has intermittently returned 451, timeouts and connection resets. Read-only retries are bounded. Separate fresh FTP sessions for backup, upload and readback succeeded for the active settings after a reused-session transfer stalled; a reboot restored anonymous access. A live game log returned **450 failed to open file**: retry after closing the game and releasing its file handle. Do not assume a reboot fixed every archive transfer; inspect the manifest.

Protocol references: [sys-botbase commands](https://github.com/masagrator/sys-botbase/blob/master/commands.md). The community switch_remote.py linked by the user was inspected for workflow; this helper was written independently using the Python standard library.


<!-- // RL-NX: User-requested reboot15 evaluation and updated operating procedure, 2026-12-02. -->
## Optional low-memory reboot15 module

Reviewed local package: `C:\Users\Steve\Downloads\sys-botbase-lowmem-reboot15`.
Its `SD/atmosphere/contents/430000000000000B/exefs.nsp` is 134,892 bytes;
SHA256 `9a451b6b8865130e50e140309d40be1b1362bed40abde977003d9f2daec0fbf8` matches its README.
This identifies the supplied file; it is not proof the console has installed it or that it matches a reproducible source build.

The patch reduces heap 4.5 MiB to 2 MiB, shrinks four thread stacks within that heap,
reserves a 500 KiB capture buffer once, fixes an empty-line allocation leak and adds
JPEG capture fallback, `pixelDiag`, `rebootCaps`, `rebootTo`. Those changes address
sysmodule memory/capture reliability; no game speed improvement is established.
It still reports **2.5**. It adds no FTP replacement or game-close command; existing
FTP errors remain a separate issue. The regular screenshot/button helper remains compatible.

### Switch installation

1. Wake the console on the network, end the game, and archive its current log before changing modules.
   The last terrain-ON 120-second interval completed locally but its console log was not yet retrieved.
2. Back up the existing `sdmc:/atmosphere/contents/430000000000000B/` folder to the PC.
3. Copy the package's `SD/` contents to the SD root: replace that module's `exefs.nsp`
   and retain/create `flags/boot2.flag`. Do not remove the backup or install a second duplicate module.
4. Reboot once manually to load the replacement. The TCP port remains 6000; FTP remains port 5000
   with the current anonymous configuration. No RL-NX NRO/settings change is required for this upgrade.
5. Verify module identity by installed file hash plus the capability/diagnostic replies below.

```powershell
py -3 -I switch/tools/switch_reboot.py caps
py -3 -I switch/tools/switch_reboot.py diag
```

Expected capability prefix: `rebootTo 1`, with `uptime=`. `pixelDiag` should report
`reserved=1`; repeat screenshots and check that failure counters do not climb.
An unchanged `getVersion=2.5` does not establish installation. The companion client passed 27 offline checks. On 2026-12-02, installed hash/flag and three captures were verified; a real entry-4/list-0 reboot also passed the socket-loss and uptime-reset check.

### Boot target must be verified first

Read the console's actual `bootloader/hekate_ipl.ini` and, if used, `bootloader/ini/*.ini`.
Use its existing stock-clock CFW entry and record the list/index; do not guess entry 2
from the package example. Keep CPU 1020 MHz, handheld 720p and existing full-quality settings.
No boot config or OC component should be added to satisfy this module's guard.

The supplied code defaults `kipmatch` to **hoc**. On **Mariko/OLED**, its guard requires
an existing `kip1=` line matching that text (or an explicitly supplied existing filename).
An ordinary stock CFW entry with no `kip1=` is refused by this package on Mariko;
that needs a reviewed stock-entry-compatible module change or manual reboot.
Installing/enabling an OC kip is not a workaround. On **Erista**, a no-kip entry is
allowed, but the selected entry/list must already match hekate autoboot for the normal route.
The known-hanging Erista payload override and forced hardware override are not exposed by our client.
The package's `ini/` entry ordering is described as an assumption; prefer a verified main-list entry.

After verifying the actual target, use numeric N/L and an existing kip filename only if applicable:

```powershell
# Replace N and L with the verified existing boot entry/list, not literal letters.
py -3 -I switch/tools/switch_reboot.py plan --entry N --list L
py -3 -I switch/tools/switch_reboot.py reboot --entry N --list L
# If the selected entry already uses a differently named kip, add --kipmatch its-filename.
```

`plan` is dry only. `reboot` checks capabilities, runs its own dry plan and requires a
positive result before sending a real command. A successful reboot requires both the
original socket to close and a new boot epoch demonstrated by uptime; a network drop
alone is insufficient. Request metadata is preserved in `build-switch/tmp/reboot-audit/`.
Do not use the current driver until boot target/guard are reviewed against the actual console.

Default is **nounlock**: the sysmodule's optional auto-unlock classifies lock/HOME by
compressed JPEG byte size, not image content. That heuristic is unvalidated here.
After reboot, capture the screen and unlock via observed button presses before launching.
`--auto-unlock` explicitly enables the package's flag/heuristic only after device validation.
The module can spend up to about 290 seconds in its pre-command unlock routine if enabled;
do not mistake an absent early TCP reply for a completed/failed reboot.

For a real reboot, the supplied code reads hekate configuration; the normal Erista route
requests system reboot, while Mariko writes/verifies RTC reboot-reason/alarm registers.
It does not rewrite `hekate_ipl.ini`. Auto-unlock additionally creates/consumes
`/config/bng40/unlock_once` and appends its log; nounlock avoids creating that flag
but does not remove a stale flag left by an earlier command.

### Revised comparison sequence

Archive the previous game log → back up/install/hash-check the next one-variable preset
→ verify HOME/screenshot/controls (normal cases use title relaunch; only after a crash use dry plan → reboot → uptime reset check)
→ launch exact 4656 forwarder/title takeover → verify stamp, settings and stock clocks
→ press A through the approach cinematic → run the same mission route including confirmed
tower destruction → pause/exit → retrieve current log → read first-line build stamp → analyze.

Hold the same module hash and sysmodule configuration for both A/B passes.
The existing December 1 title-relaunch samples used the old module and are screening
evidence, not a reboot15-matched comparison. Repeat the control after installing the new module.
QPS LOOP also needs positive specialized-loop execution; general flight without that marker
does not establish its speed effect. Tower-blast imagery alone does not prove every tower was destroyed.

Source-package caveat for a future rebuild: the supplied patch adds `reboot_core.h` under
`custom/sys-botbase/source/` but patches main/args under `sys-botbase/source/`.
Normalize that layout against the claimed upstream commit before assuming the patch rebuilds as-is.
The supplied PC client can fall back to socket-loss-only confirmation for older servers;
our client requires an uptime reply and does not use that fallback.


<!-- // RL-NX: Actual device boot target inspected read-only after the user supplied the new IP. -->
### Verified target on this console

At **192.168.4.24**, the current SD boot configuration has `autoboot=4`, `autoboot_list=0`;
entry **4 [CFW (EMUMMC)]** already contains `kip1=atmosphere/kips/hoc.kip`.
Use that existing target; **no Hekate or kip installation change is needed** for reboot15's guard.
RL-NX's preserved log confirms CPU **1020 MHz** despite the presence of that existing kip.
Keep the established stock-clock profile for every comparison; installing this sysmodule does not require increasing clocks.

After installing the candidate module and rebooting manually once:

```powershell
py -3 -I switch/tools/switch_reboot.py caps
py -3 -I switch/tools/switch_reboot.py diag
py -3 -I switch/tools/switch_reboot.py plan --entry 4 --list 0 --kipmatch hoc
# A real reboot is a separate explicit action, after the plan passes and current logs are saved:
py -3 -I switch/tools/switch_reboot.py reboot --entry 4 --list 0 --kipmatch hoc
```

The installed file read before this upgrade is 95,457 bytes, SHA256
`f2a2809656ed7ddfc96944d4f17a216df7d47e6787ff46a4b1f2a350d105c9c2`,
and returns no rebootCaps/pixelDiag response. Its backup is under
`build-switch/tmp/pre-stage34/console/atmosphere/contents/430000000000000B/exefs.nsp`.
Replace it with the reviewed 134,892-byte candidate, retain `flags/boot2.flag`, and reboot once.
No console files were changed during evaluation. Refresh this target check if the boot configuration changes.

<!-- // RL-NX: User correction, 2026-12-02. -->
Normal matrix/profiling cases must **not reboot**. Close the game, archive its case log, apply the next one-variable preset and relaunch. Reboot only after a crash. Record any recovery reboot with the affected case. A locked reboot screen can refuse pixelPeek with 0x668ce even while rebootCaps works; that is not a measured game failure. Stop screen-dependent automation until the console is unlocked.


<!-- // RL-NX: Stage 36 exact guest input recording/replay, new build required. -->
### Record a physical-controller route

Build 4656 has no recorder. Use the Stage 36 input-tape build after its validation.
No sys-botbase or sys-ftpd change is required. From build 4865, enable the Debug tab with `R2_DEBUG_MENU=1` in `config/settings.cfg`. Its last two rows are **INPUT RECORD**, **INPUT REPLAY**. These are actions,
not settings.cfg keys, and always start inactive after a title launch.

1. Launch the same mission, craft and checkpoint; use +/START to pause at the
   agreed starting position. Keep PROFILER off for a speed test and PERF LOG on.
2. Open minus, Debug tab, choose INPUT RECORD and press A. `REC/STOP` means armed.
   Close minus and release menu buttons. Capture begins on the first unblocked
   runtime input poll. Press + to unpause, then pilot the tower route and destroy
   each tower with A. Ending with + records the pause press too.
3. While paused, open minus and press A on INPUT RECORD again. Saving occurs only
   on this explicit action, never during the measured route. The log names the
   immutable `logs/input-NNNNNN.r2i` file and its sample count/CRC.
   `SAVE!` means the RAM buffer is full or a save failed: press RECORD to save/retry.
   Do not close the title before saving. The limit is 36,000 input polls (about
   ten minutes at 59.94 Hz); actual wall duration depends on guest progress.
4. Between tests, download the named tape into that case's evidence directory:

```powershell
py -3 -I switch/tools/switch_remote.py get logs/input-000001.r2i build-switch/tmp/stage36/tower-route-01.r2i
py -3 -I switch/tools/input_tape.py build-switch/tmp/stage36/tower-route-01.r2i --json build-switch/tmp/stage36/tower-route-01.json
```

Use the actual filename from the log; the example number is not a fixed slot.
Keep the tape, installed config, matching NRO/ELF, screenshots at start/end and
the complete current run log together for every case. The inspector refuses to
overwrite an existing JSON report. Bulk remote log capture also preserves the
recording as a normal file in logs; explicitly verify it appears in the manifest.

### Replay and abort

Return to the same mission/craft/start and pause with +. Set only the intended
A/B option, then open minus, select Debug, choose INPUT REPLAY and press A. It loads the highest
numbered recording from logs, validates length/version/disc/CRC and shows
`PLAY/STOP`. Close minus and release menu buttons. Do not press + manually:
the recorded + unpauses at the captured sample. Physical game inputs are replaced
by all four recorded pads; the physical minus menu remains available.

Opening minus suspends consumption and mutes game input. Press A on INPUT REPLAY
to abort; the next unblocked poll restores physical input. `DONE` means the last
sample was delivered and live input resumes on the next poll. A on either action
stops an active recording/replay first; it never switches modes without stopping.
For a new recording, stop/save the old operation and press RECORD again.

Replay is indexed by runtime input polls at VI, not Wi-Fi timing, wall seconds,
presented frames or guest PADRead calls. Samples contain final post-mapping SI
buttons, both sticks, triggers and connection state on all four ports, plus the
observed VI rate. Menu input is excluded. A VI-rate difference is logged.
No guest memory/RNG/world snapshot is restored: verify route, kills, deaths and
tower destruction before accepting an A/B. Never claim full deterministic game
replay or a performance gain just from identical input files.


<!-- // RL-NX: Stage 37 three-mission profiling procedure; this is tool usage, not a performance result. -->
### Profile a mission without relying on input replay

Use a separate title launch and local evidence folder for each mission. Confirm the
visible mission/craft and build first. Load with PROFILER off, pause live gameplay,
back up settings, then enable Debug > PROFILER and visually verify ON. PERF LOG
stays on; GP RAW and TERRAIN TIMING remain off for this control. Record the exact
settings and matching ELF. Do not change clocks, resolution or quality.

On heavy scenes a 200 ms remote in-game button hold can miss. Use a 650–800 ms hold for PLUS/MINUS,
release it and verify the resulting screen before assuming a menu action occurred.
Do not send repeated blind toggles. A sustained hold still produces only one edge.

Collect 2–3 minutes of actual gameplay. Screenshots and sampler overhead make this
a hotspot diagnostic, never a speed A/B. For Academy, fly below the canyon sensor
limit; a failure/retry screen must not be counted as gameplay. If the user pilots,
stop sending console input until they report done.

Pause, turn PROFILER off in minus to flush its final incremental report, return
HOME, wait for HOME, press X, wait for the close prompt, then A. Reboot only after
a crash. Live log RETR may fail 450; download it after title closure. Read its
first-line build stamp before analysis. Preserve the exact config, profile files,
mission/craft evidence, input intervals and matching ELF identity per case.

FTP can intermittently return 451, time out or reset for a profile that exists.
Preserve successful downloads immediately and record each failure. Retry only
missing files with fresh client processes and a short gap; never overwrite raw
evidence. A later successful retry supplements the original partial manifest.
Match every profile header to the ELF and choose gameplay-only parts using its
session/from/seconds fields plus log and screenshot evidence. Keep setup, paused
and mission-failed parts as evidence, but exclude them from mission aggregation.

Use prof_report.py with the pinned ELF and --thread fifo, render or bridge for
worker views. Samples include blocked/off-CPU thread residency; lock waits are
not CPU execution cost and percentages across all roles are not a main-thread
CPU-time denominator. Use hardware runs with PROFILER off for later speed claims.


<!-- // RL-NX: Stage 38 observed HOME/Sleep safety correction. -->
For **HOME**, use only a short **80–150 ms tap**. A long HOME hold opens Quick
Settings with Sleep Mode selected; a later A can put the console to sleep and
disconnect both remote services. Verify the full HOME application row/profile
icons before sending X/A to close a title. If the screenshot fails or shows Quick
Settings, stop the close sequence; B dismisses that panel. Never interpret the
resulting sleep/network loss as a game crash without checking the saved screen.
