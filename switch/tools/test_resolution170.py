"""RL-NX Stage 170. The RESOLUTION list: sizes, names, the start setting and where a picture with bars goes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf8")
font = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ")
code = r"""
#include "src/runtime/gfx/resolution.h"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace rlnx::resolution;
static void env(const char* k, const char* v) { _putenv_s(k, v ? v : ""); }
int main() {
    assert(!strcmp(kOptions[kDefault].key, "1280x720") && kOptions[kDefault].wide && !kOptions[kDefault].bars);
    for (int i = 0; i < kCount; i++) {
        const Option& o = kOptions[i];
        puts(o.label);
        assert(find(o.key) == i);                        // names are unique
        assert(strlen(o.label) <= 13);
        assert(!(o.wide && o.bars));
        assert(o.wide ? o.width * 9 == o.height * 16 : o.width * 3 == o.height * 4);  // exact shapes
        assert(o.width % 2 == 0 && o.height % 2 == 0 && o.width <= 1280 && o.height <= 720);
        env("R2_RESOLUTION", o.key); env("R2_RENDER_HEIGHT", "480");
        assert(fromEnvironment() == i);                  // the saved row wins over the old key
    }
    env("R2_RESOLUTION", nullptr); assert(fromEnvironment() == 0);
    env("R2_RENDER_HEIGHT", "720"); assert(fromEnvironment() == kDefault);
    env("R2_RENDER_HEIGHT", nullptr); assert(fromEnvironment() == kDefault);
    env("R2_RESOLUTION", "9999x1"); assert(fromEnvironment() == kDefault);
    const Rect play = barsRect(1280, 720, 960, 675);     // 450 lines: 4:3, full height
    assert(play.x == 160 && play.y == 0 && play.w == 960 && play.h == 720);
    const Rect dock = barsRect(1920, 1080, 960, 675);
    assert(dock.x == 240 && dock.w == 1440 && dock.h == 1080);
    const Rect film = barsRect(1280, 720, 960, 456);     // 304 lines: the screen's whole width
    assert(film.x == 0 && film.w == 1280 && film.h == 608 && film.y == 56);
    for (unsigned w = 1; w < 1300; w += 7) for (unsigned h = 1; h < 800; h += 5) {
        const Rect r = barsRect(1280, 720, w, h);
        assert(r.w && r.x + r.w <= 1280 && r.y + r.h <= 720);
    }
}
"""
with tempfile.TemporaryDirectory() as d:
    src = Path(d) / "t.cpp"
    src.write_text(code)
    exe = Path(d) / "t.exe"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    labels = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split("\n")
assert all(set(x.strip()) <= font for x in labels)
assert 'R2_RESOLUTION=%s' in menu and '"R2_RESOLUTION=", 14' in menu
print("resolution170 PASS")
