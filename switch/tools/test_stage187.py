"""RL-NX Stages 187 and 188 (GitHub issue 1). No settings.cfg may switch the speed work off unless the Debug tab is shown, the
player's own choices stay, and the disc reader is not below the renderer."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
main = (root / "switch/src/main_switch.cpp").read_text(encoding="utf8")
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf8")
block = main[main.index("kDefaultSettingsCfg[] ="):main.index("void loadOptions()")]
block = re.sub(r"#ifdef RL_NX_FASTMEM_PROBE.*?#else(.*?)#endif", r"\1", block, flags=re.S)
defaults = "".join(l + "\n" for l in re.findall(r'"(R2_[^"]*?)\\n"', block))

def values(text):  # as loadOptions / menuLoadPrefs: the last line of a name counts
    return dict(l.strip().split("=", 1) for l in text.splitlines() if "=" in l and not l.startswith("#"))

want = values(defaults)
assert len(want) > 60 and want["R2_SETTINGS_REPAIR"] == "1", len(want)
speed = {k for k, v in want.items() if v == "1"} - {"R2_RUMBLE", "R2_SETTINGS_REPAIR"}
header = (root / "src/runtime/settings_repair.h").read_text(encoding="utf8")
block = header[header.index("kPlayerRows[] = {"):]; player = set(re.findall(r'"(R2_\w+)"', block[:block.index("};")]))
assert not speed & player, speed & player
own = {k: v for k, v in want.items() if k in player}  # what a new file holds
rows = re.findall(r'"(R2_\w+)"', menu[menu.index("kPrefKeys[kRowCount] = {"):menu.index("constexpr const char* kPrefDir")])
# every row the boot code reads as "off when missing" must have a default in the file, or this bug comes back with the next row
off_when_missing = {k for k in re.findall(r'(?<!\|\| )envOn\("(R2_\w+)"\)', menu)} & set(rows)
assert off_when_missing >= {"R2_NATIVE_GX", "R2_HOT_NATIVES", "R2_GX_MESHES"} and off_when_missing <= set(want), off_when_missing - set(want)

# a menu row is the player's, or has a built-in value, or is one of the Stage 136-138 switches (their code defaults are right)
stage136 = {k for k in rows if k.startswith(("R2_136_", "R2_137_PACK", "R2_STAGE138"))}
assert set(rows) == set(rows) & (player | set(want) | stage136), set(rows) - player - set(want) - stage136

code = r"""
#include <cstdio>
#include <fstream>
#include <iterator>
#include "src/runtime/settings_repair.h"
static std::string slurp(const char* p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
int main(int, char** a) {  // <settings> <defaults> <file out> <run out>
    const auto r = rlnx::settings_repair::repair(slurp(a[1]), slurp(a[2]));
    std::ofstream(a[3], std::ios::binary) << r.text;
    std::ofstream(a[4], std::ios::binary) << r.run;
    printf("%d %d %d %d", r.changed, r.added, r.raised, r.removed);
}
"""
with tempfile.TemporaryDirectory() as d:
    d = Path(d); src = d / "t.cpp"; exe = d / "t.exe"; src.write_text(code)
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    (d / "def").write_bytes(defaults.encode())
    def fix(text):  # the file afterwards, the values of the run, (changed, added, raised, removed)
        (d / "in").write_bytes(text.encode())
        n = subprocess.run([str(exe), *(str(d / x) for x in ("in", "def", "out", "run"))], check=True, capture_output=True, text=True).stdout
        return (d / "out").read_bytes().decode(), values((d / "run").read_bytes().decode()), tuple(map(int, n.split()))
    def stable(text):  # the second start changes nothing
        out, run, n = fix(text); assert out == text and n == (0, 0, 0, 0), n
        return run

    out, run, n = fix(""); assert values(out) == own and run == want and n[0] == 1; assert stable(out) == want   # an empty file
    out, run, n = fix("R2_FPS=1"); assert run == want | {"R2_FPS": "1"} and stable(out) == run                   # old, short, no line end
    out, run, n = fix(defaults); assert values(out) == own and run == want and n[3] == len(want) - len(own)      # a file of 1.0.1

    # the player's file from the issue: every row the menu saved, "off when missing" ones as 0, their own choices around them
    mine = {"R2_PERFLOG": "1", "R2_GAME_LOG": "1", "R2_SKIP_CUTSCENES": "1", "R2_HD_TEXTURES": "0", "R2_HD_AUTO": "1", "R2_RUMBLE": "0",
            "R2_INVERT_FLIGHT": "1", "R2_RESOLUTION": "960x720", "R2_STICK_DEADZONE": "5", "R2_DEBUG_MENU": "0", "R2_FPS": "1"}
    saved = {k: "0" if k in off_when_missing | stage136 else want.get(k, "0") for k in rows} | mine
    text = "# RL-NX - settings. kept\n" + "".join(f"{k}={v}\n" for k, v in saved.items()) + "# my note\nR2_VM_DISABLE=80001234,80005678\n"
    out, run, n = fix(text)
    assert all(run[k] == "1" for k in speed) and all(run[k] == v for k, v in mine.items()) and not stage136 & set(run), run
    assert not (set(values(out)) & (speed | stage136)) and "# my note\n" in out and run["R2_VM_DISABLE"] == "80001234,80005678"
    assert stable(out) == run
    for eol in ("\r\n", " \n"):                                              # edited on a PC
        w = fix(text.replace("\n", eol))[1]; assert {k: x.strip() for k, x in w.items()} == run
    # nobody can switch them off without the Debug tab, now or later
    out2, run2, n = fix(out + "R2_NATIVE_GX=0\nR2_137_PACK=0\n"); assert run2 == run and out2 == out and n[3] == 2, n

    # with the Debug tab the file decides, after the one-time repair
    dbg = text.replace("R2_DEBUG_MENU=0", "R2_DEBUG_MENU=1")
    out, run, n = fix(dbg); assert n[2] == len(off_when_missing & speed) >= 20 and n[3] == 0 and all(run[k] == "1" for k in speed), n
    assert run["R2_137_PACK"] == "0" and stable(out) == run
    off = out.replace("R2_NATIVE_GX=1\n", "R2_NATIVE_GX=0\n"); assert off != out and stable(off)["R2_NATIVE_GX"] == "0"
    out2, run2, n = fix(out.replace("R2_GX_MESHES=1\n", "")); assert run2 == run and n == (1, 1, 0, 0), n           # a row of a later version
    out2, run2, n = fix(off.replace("R2_DEBUG_MENU=1", "R2_DEBUG_MENU=0")); assert run2["R2_NATIVE_GX"] == "1"     # tab hidden again: built in

# the real loadOptions, on real files (a rename onto an existing file fails on Windows as on the console)
load = main[main.index("static constexpr const char kDefaultSettingsCfg[] ="):main.index("// The boot report: the lines the screen shows")]
code = r"""
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "src/runtime/settings_repair.h"
#define RL_SD_ROOT "."
#define RL_NX_DEFAULTS_VERSION "test"
#define setenv(k, v, o) printf("SET %s=%s\n", k, v)
namespace rt { void logf(const char*, const char* f, ...) { if (*f == '%') return; va_list a; va_start(a, f); vprintf(f, a); va_end(a); puts(""); } }
""" + load + "\nint main() { loadOptions(); }\n"
with tempfile.TemporaryDirectory() as d:
    d = Path(d); src = d / "l.cpp"; exe = d / "l.exe"; src.write_text(code, encoding="utf8")
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    cfg = d / "config/settings.cfg"; cfg.parent.mkdir()
    def boot():
        out = subprocess.run([str(exe)], cwd=d, check=True, capture_output=True, text=True).stdout
        env = values("\n".join(l[4:] for l in out.splitlines() if l.startswith("SET ")))
        assert values(cfg.read_text()).items() <= env.items(), "the run and the file differ"   # menuLoadPrefs reads the file again
        assert not (d / "config/settings.cfg.tmp").exists()
        return env, out
    env, out = boot(); assert env == want and "extracted default" in out and values(cfg.read_text()) == own   # no file
    env, out = boot(); assert env == want and "settings repair" not in out                                    # the next start
    for start in ("", text, dbg, "R2_RUMBLE=0", defaults):
        cfg.write_text(start); env, out = boot()
        assert all(env[k] == "1" for k in speed) and "settings repair:" in out and "could not" not in out, out
        assert env["R2_RUMBLE"] == ("1" if start in ("", defaults) else "0")
        before = cfg.read_bytes(); env, out = boot(); assert "settings repair" not in out and cfg.read_bytes() == before
    cfg.unlink(); cfg.parent.rmdir()                                           # nothing can be written: still the fast settings
    out = subprocess.run([str(exe)], cwd=d, check=True, capture_output=True, text=True).stdout
    assert values("\n".join(l[4:] for l in out.splitlines() if l.startswith("SET "))) == want

assert "R2_SETTINGS_REPAIR" not in menu and "if (!row) keep += line;" in menu  # not a row, so savePrefs keeps the marker
assert menu.count("settings_repair::playerRow(kPrefKeys[i])") == 2             # neither saved nor loaded without the Debug tab
assert main.index("settings_repair::repair(") < main.index("hd_auto::apply(") < main.index("    rt::gfx::menuLoadPrefs();")
hw = (root / "src/runtime/hw/hw.cpp").read_text(encoding="utf8"); perf = (root / "switch/src/perf_switch.cpp").read_text(encoding="utf8")
assert 'background_thread("dvd read")' not in hw and "rlnxDiscThreadStarted();" in hw
body = perf[perf.index("void rlnxDiscThreadStarted(void) {"):]; body = body[:body.index("\n}")]
assert body.index("melee_nx_perf_background_thread") < body.index("svcSetThreadPriority(threadGetCurHandle(), 0x2B)")
print("stage187 PASS")
