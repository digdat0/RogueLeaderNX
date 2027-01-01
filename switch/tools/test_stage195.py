"""RL-NX Stage 195: ALL TECH UPGRADES is a setting that starts off and decides over the save's own passcode flag; MISSION TIME is for players."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
rd = lambda p: (root / p).read_text(encoding="utf-8")
menu, hle, settings = rd("switch/src/menu_switch.cpp"), rd("src/runtime/hle_game.cpp"), rd("src/runtime/settings.h")
def rows(name):
    body = menu.split(f"int {name}[] = {{", 1)[1].split("};", 1)[0]
    return re.findall(r"\bk[A-Z]\w*", re.sub(r"//.*|/\*.*?\*/", "", body))
assert {"kTechUpgrades", "kMissionTime"} <= set(rows("kGameRows")) and "kMissionTime" not in rows("kDebugRows")
assert "bool techUpgrades = false;" in settings and "unlocks::" not in menu            # off by default, nothing set in the game's save
assert '"R2_TECH_UPGRADES"' in rd("src/runtime/settings_repair.h").split("kPlayerRows[] = {", 1)[1].split("};", 1)[0]   # kept without the Debug tab
assert "case kTechUpgrades: return &s.techUpgrades;" in menu and menu.count("*extraSwitch(kTechUpgrades)") == 2        # read at boot, shown
assert re.search(r"case kInfiniteBombs: case kTechUpgrades:.*\n\s*\*extraSwitch\(row\) = on;", menu)
assert re.search(r"^hle +UpgradeLevel$", rd("config/GSWE64/hooks.txt"), re.M)
a = hle.index("u32 techUpgradeWord("); body = hle[a:hle.index("// RL-NX (Stage200): RETRY MISSION", a)]
code = r"""
#include <cstdint>
#include <cstdio>
#include <initializer_list>
using u32 = uint32_t;
namespace settings { struct S { bool techUpgrades = false; }; S& get() { static S s; return s; } }
struct Ctx { u32 r[32]{}; };
constexpr u32 kCheatFlags = 0x7FE1CAF4; u32 word = 0; int writes = 0;
u32 rd32(u32) { return word; } void wr32(u32, u32 v) { word = v; ++writes; }
void logf(const char*, const char*, ...) {}
void f_7FD57FF0_orig(Ctx& c) { c.r[3] = word & 2 ? 3 : 1; }   // the pilot's own level is 1
""" + body + r"""
int main() {
    for (int on = 0; on < 2; ++on) for (u32 save : {0u, 2u, 0x001F0001u, 0x001F0003u}) {
        settings::get().techUpgrades = on; word = save; Ctx c;
        if (techUpgradeWord(save) != ((save & ~2u) | (on ? 2u : 0u))) return 1;
        hle_UpgradeLevel(c);
        if (c.r[3] != (on ? 3u : 1u)) return 2;
        if (word != save) return 3;                            // the save's flags stay as they were
    }
    return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / "t.cpp"; e = Path(d) / "t.exe"
    c.write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "-o", str(e), str(c)], check=True)
    r = subprocess.run([str(e)]).returncode
    assert r == 0, r
print("Stage 195: ok")
