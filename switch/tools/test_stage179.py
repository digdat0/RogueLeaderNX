"""RL-NX Stage 179. HD TEXTURES switches itself on once when a pack is in mods/hd; PERF LOG is off in a new settings.cfg."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
code = r"""
#include "src/runtime/hd_auto.h"
using namespace rlnx::hd_auto;
int main(int argc, char** argv) {  // name <file> | apply <pack> <settings> <R2_HD_AUTO or ->
    if (!strcmp(argv[1], "names")) { for (int i = 2; i < argc; i++) putchar(packFile(argv[i]) ? '1' : '0'); return 0; }
    if (*argv[4] != '-') { static char e[32]; snprintf(e, sizeof e, "R2_HD_AUTO=%s", argv[4]); putenv(e); }
    putchar(apply(argv[2], argv[3]) ? '1' : '0');
}
"""
good = ["tex1_64x64_0123456789abcdef_14.dds", "tex1_64x64_m_0123456789ABCDEF_14.PNG", "tex1_8x8_0123456789abcdef_fedcba9876543210_9.dds",
        "tex1_8x8_$_9.png", "tex1_8x8_0123456789abcdef_$_9.dds", "tex1_8x8_0123456789abcdef_14_arb.dds", "tex1_8x8_m_0123456789abcdef_$_9.dds"]
bad = ["readme.txt", "tex1_64x64_0123456789abcdef_14.txt", "photo.png", "tex1_64x64_0123456789abcdef_14_mip1.dds", "tex1_64_0123456789abcdef_14.dds",
       "tex1_64x64_xyz_14.dds", "tex1_64x64_14.dds", "tex2_64x64_0123456789abcdef_14.dds", "tex1_64x64_0123456789abcdef_14", "tex1_.dds", ".dds",
       "tex1_64x64_0123456789abcdef_14.dds.part", "tex1_1x1_a_b_c_d_1.dds"]

def values(text):  # as loadOptions / menuLoadPrefs: the last line of a name counts
    return dict(l.split("=", 1) for l in text.splitlines() if "=" in l and not l.startswith("#"))

with tempfile.TemporaryDirectory() as d:
    d = Path(d); src = d / "t.cpp"; exe = d / "t.exe"; src.write_text(code)
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    run = lambda *a: subprocess.run([str(exe), *map(str, a)], check=True, capture_output=True, text=True).stdout
    assert run("names", *good) == "1" * len(good), run("names", *good)
    assert run("names", *bad) == "0" * len(bad), run("names", *bad)

    pack = d / "hd"; cfg = d / "settings.cfg"; fresh = "R2_FPS=0\nR2_HD_TEXTURES=0\nR2_RUMBLE=1"  # no line end: must not be glued on
    def start():  # one start of the game
        auto = values(cfg.read_text()).get("R2_HD_AUTO", "-")
        return run("apply", pack, cfg, auto) == "1"
    cfg.write_text(fresh)
    assert not start() and cfg.read_text() == fresh                       # no folder
    pack.mkdir(); assert not start() and cfg.read_text() == fresh         # empty folder
    sub = pack / "GSWE64/a b"; sub.mkdir(parents=True)
    (pack / "readme.txt").write_text("x"); (sub / good[0]).write_bytes(b"")
    assert not start() and cfg.read_text() == fresh                       # nothing usable: a text, an empty file
    (sub / good[0]).write_bytes(b"DDS ")
    assert start()                                                        # a pack: on
    v = values(cfg.read_text()); assert v == {"R2_FPS": "0", "R2_HD_TEXTURES": "1", "R2_RUMBLE": "1", "R2_HD_AUTO": "1"}, v
    cfg.write_text("R2_HD_TEXTURES=0\nR2_HD_AUTO=1\n")                     # the player switches it off (savePrefs keeps R2_HD_AUTO)
    assert not start() and values(cfg.read_text())["R2_HD_TEXTURES"] == "0"
    cfg.write_text("R2_HD_TEXTURES=1\n")                                   # already on: only remembered
    assert start() and not start()

main = (root / "switch/src/main_switch.cpp").read_text(encoding="utf8")
assert '"R2_PERFLOG=0\\n"' in main and '"R2_HD_TEXTURES=0\\n"' in main
assert main.index("    loadOptions();") < main.index("hd_auto::apply(") < main.index("    rt::gfx::menuLoadPrefs();")
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf8")
assert "R2_HD_AUTO" not in menu and "if (!row) keep += line;" in menu     # not a row, so savePrefs keeps the line
host = (root / "extern/aurora/lib/gfx/texture_replacement.cpp").read_text(encoding="utf8")
assert re.search(r'prefix = "tex1_"', host)
print("stage179 PASS")
