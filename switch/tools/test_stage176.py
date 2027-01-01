"""RL-NX Stage 176. The Extras tab: stick steps and values, row tables that must stay as long as the row list, texts the font has."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf8")
font = set(re.findall(r"\{'(.)', \"[01]{15}\"\}", (root / "switch/deko/pixel_font.h").read_text(encoding="utf8"))) | {" "}
assert {"A", "%", "/", ",", ":"} <= font

rows = re.findall(r"\bk\w+", re.sub(r"//.*", "", menu.split("enum Row {", 1)[1].split("kRowCount", 1)[0]))
assert rows[-7:] == ["kInvincible", "kInfiniteLives", "kInfiniteBombs", "kSkipLogos", "kSkipCutscenes", "kDocked", "kTechUpgrades"]  # RL-NX (Stage192): kDocked; (Stage193): kTechUpgrades
for start in ("kPrefKeys[kRowCount] = {", "kLogNames[kRowCount] = {", "kNames[kRowCount] = {"):
    names = re.findall(r'"([^"]*)"', menu.split(start, 1)[1].split("};", 1)[0])
    assert len(names) == len(rows), (start, len(names), len(rows))  # a short table prints a null name
    if start.startswith("kNames"):
        assert all(set(n) <= font and len(n) <= 18 for n in names), names
help_ = re.findall(r'return "([^"]*)"', menu.split("const char* rowHelp(int r) {", 1)[1].split("\n}\n", 1)[0])  # RL-NX (Stage202)
assert len(help_) == 18 and all(set(t) <= font and len(t) <= 44 for t in help_), help_
keys = re.findall(r'"(R2_STICK_\w+)"', menu.split("void savePrefs()", 1)[1].split("\nvoid apply(", 1)[0])
assert keys == ["R2_STICK_SENSITIVITY", "R2_STICK_DEADZONE", "R2_STICK_CURVE"]  # not kept twice in the file

code = r"""
#include "src/runtime/stick_options.h"
#include "src/runtime/settings.h"
#include <cassert>
#include <string>
using namespace rlnx::stick;
int main() {
    rt::settings::Settings s;  // the menu's standards are the game's own
    assert(s.stickSensitivity == kSensitivity.standard && s.stickDeadzone == kDeadzone.standard && s.cStickDeadzone == kDeadzone.standard);
    assert(kCurveCount == int(rt::settings::StickCurve::Count) && int(s.stickCurve) == parseCurve(nullptr));
    assert(!s.invincible && !s.infiniteLives && !s.infiniteAmmo && !s.skipLogos && !s.skipCutscenes);
    for (const Range& r : {kSensitivity, kDeadzone}) {
        assert((r.max - r.min) % r.step == 0 && r.standard % r.step == 0);
        for (int v = r.min; v <= r.max; v++) {
            const int up = step(r, v, 1, false), down = step(r, v, -1, false);
            assert(up >= v && up <= r.max && up % r.step == 0 && (up > v || v == r.max) && up - v <= r.step);
            assert(down <= v && down >= r.min && down % r.step == 0 && (down < v || v == r.min) && v - down <= r.step);
            assert(step(r, v, 1, true) == (v == r.max ? r.min : up) && step(r, v, -1, true) == (v == r.min ? r.max : down));
            assert(parse(r, std::to_string(v).c_str()) == v);
        }
        int v = r.min, n = 0;
        do v = step(r, v, 1, true), n++; while (v != r.min);
        assert(n == (r.max - r.min) / r.step + 1);
        assert(parse(r, nullptr) == r.standard && parse(r, "") == r.standard && parse(r, "x") == r.standard && parse(r, "-5") == r.standard);
        assert(parse(r, "99999") == r.max && parse(r, "99999999999999999999") == r.max);
    }
    for (int i = 0; i < kCurveCount; i++) assert(parseCurve(kCurveKeys[i]) == i);
    assert(parseCurve("SMOOTH?") == 0);
}
"""
with tempfile.TemporaryDirectory() as d:
    src = Path(d) / "t.cpp"
    src.write_text(code)
    exe = Path(d) / "t.exe"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("stage176 PASS")
