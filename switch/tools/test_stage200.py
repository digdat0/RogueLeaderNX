"""RL-NX Stage 200: RETRY MISSION ends the mission like ABORT but with the game's restart step, gives the attempt's first part back (also from a
later part of the mission), resumes a paused game first, and does nothing outside a mission."""
from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[2]
hle = (root / "src/runtime/hle_game.cpp").read_text(encoding="utf-8")
a = hle.index("static std::atomic<bool> s_retryRequest"); body = hle[a:hle.index("// All craft (settings)", a)]
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf-8")
assert "kRetryMission, /* RL-NX (Stage200) */ kUpdate}" in menu and "kInputReplay, kResolution" in menu.split("kRowCount, kUpdate = kRowCount")[1]  # an action, never saved
assert menu.index("if (!s_retryAsk.exchange(true") < menu.index("rt::mission::retry();\n")
inp = (root / "src/runtime/input.cpp").read_text(encoding="utf-8")
assert inp.index("p.triggerR = st[i].triggerRight;") < inp.index("mission::retryButtons()")  # after the menu's own muting
code = r"""
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using s64 = int64_t;
std::map<u32, u32> mem;
u32 rd32(u32 a) { return mem[a]; } u32 rd8(u32 a) { return mem[a]; }
void wr32(u32 a, u32 v) { mem[a] = v; } void wr8(u32 a, u32 v) { mem[a] = v; }
void logf(const char*, const char*, ...) {}
static bool s_skip = false;
""" + body + r"""
int bad = 0;
void want(bool ok, const char* w) { if (!ok) { ++bad; printf("FAIL %s\n", w); } }
void start(u32 m, u32 part) {   // what MissionStart does with the words
    mem[0x7FDE8254] = 3; mem[0x7FDE8258] = m; mem[0x7FDE825C] = part; missionStarts();
    mem[0x7FDE822C] = mem[0x7FDE8258]; mem[0x7FDE8230] = mem[0x7FDE825C]; mem[0x7FDE8270] = mem[0x7FDE821A] = 0;
}
void over() {                   // its end
    if (mem[0x7FDE8254] == 4) mem[0x7FDE8254] = 3, mem[0x7FDE825C] = 0; else if (mem[0x7FDE8254] == 3) mem[0x7FDE8254] = 7;
}
int main() {
    start(0, 2); retryFrame(1, false); want(mission::retryAvailable(), "offered in flight");
    retryFrame(1, true); want(!mission::retryAvailable(), "not in a cutscene");
    retryFrame(0, false); want(!mission::retryAvailable(), "not without a craft");
    mem[0x7FDE8230] = 3;        // a later part of the same mission
    mission::retry(); retryFrame(1, false);
    want(mem[0x7FDE8254] == 4 && mem[0x7FDE8270] == 1 && mem[0x7FDE821A] == 1, "ends as an abort with the restart step");
    retryFrame(1, false); want(!mission::retryAvailable(), "not while it ends");
    over(); want(mem[0x7FDE8254] == 3, "restarts"); missionStarts(); want(mem[0x7FDE825C] == 2, "the first part comes back");
    start(5, 0); want(mem[0x7FDE8230] == 0, "the next mission keeps its own part");
    // paused: START first, then the restart
    start(7, 1); mem[0x7FDE8668] = 2; mission::retry(); retryFrame(1, false);
    want(mission::retryButtons() == 0x1000 && mem[0x7FDE8254] == 3, "START while paused");
    retryFrame(1, false); retryFrame(1, false); retryFrame(1, false); want(mission::retryButtons() == 0, "START let go");
    mem[0x7FDE8668] = 0; retryFrame(1, false); want(mem[0x7FDE8254] == 4, "then it restarts");
    // a pause screen that never closes: given up, and nothing happens later
    start(7, 1); mem[0x7FDE8668] = 2; mission::retry(); for (int i = 0; i < 400; i++) retryFrame(1, false);
    mem[0x7FDE8668] = 0; retryFrame(1, false); want(mem[0x7FDE8254] == 3 && mission::retryButtons() == 0, "given up");
    // not in a mission; the attract demo
    mem[0x7FDE8254] = 2; mission::retry(); retryFrame(1, false); want(mem[0x7FDE8254] == 2, "nothing in the menus");
    start(5, 0); mem[0x800962EF] = 5; mission::retry(); retryFrame(1, false); want(mem[0x7FDE8254] == 3, "nothing in the demo");
    return bad;
}
"""
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "t.cpp").write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "t.cpp", "-o", "t.exe"], cwd=d, check=True)
    r = subprocess.run([str(Path(d) / "t.exe")], capture_output=True, text=True)
    print(r.stdout, end=""); assert r.returncode == 0, r.returncode
print("stage 200 ok")
