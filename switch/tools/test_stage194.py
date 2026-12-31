"""RL-NX Stage 194: the Debug tab's MISSION TIME row. The time base is changed only for the game's own look at the hour when a mission
starts, and each choice lands in one version of Tatooine and Imperial Academy Heist."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
cpu = (root / "src/runtime/cpu.cpp").read_text(encoding="utf-8")
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf-8")
a = cpu.index("constexpr u32 kMissionTimeLr"); body = cpu[a:cpu.index("extern volatile u32 g_irqLine;", a)]
times = re.search(r"kMissionTimes\[\] = \{(.*?)\};", menu)[1]
rows = [(int(h), l) for h, l in re.findall(r'\{(-?\d+), "([^"]+)"\}', times)]
assert rows[0] == (-1, "SYSTEM TIME") and len(rows) == 5
assert all(len(l) <= 17 and (h < 0 or l.endswith(f"{h:02d}:00")) for h, l in rows)
def tatooine(h): return 3 if 6 <= h < 10 else 0 if 10 <= h < 16 else 1 if 16 <= h < 20 else 2   # BriefingFirstPart
def heist(h): return 1 if 6 <= h < 18 else 0
assert sorted(tatooine(h) for h, _ in rows[1:]) == [0, 1, 2, 3] and {heist(h) for h, _ in rows[1:]} == {0, 1}
save = menu[menu.index("void savePrefs() {"):menu.index("void apply(int row, bool on)")]
assert "issionTime" not in save     # never kept: a test setting must not stay on unseen
code = r"""
#include <atomic>
#include <cstdint>
#include <initializer_list>
using u32 = uint32_t; using u64 = uint64_t;
constexpr u64 kTbClock = 40500000;
struct Ctx { u32 lr = 0; };
bool g_oracleIo = false; u64 g_oracleTb = 0, s_tbOffset = 0, now = 0;
u64 tbNow() { return now; }
void logf(const char*, const char*, ...) {}
""" + body + r"""
int main() {
    Ctx other, start; start.lr = kMissionTimeLr;
    const u64 day = 86400 * kTbClock;
    for (u64 t : {u64(0), day * 9861 + 5 * kTbClock, day * 9861 + 23 * 3600 * kTbClock + 77, day * 366 - 1}) {
        now = t;
        for (int h = -1; h < 24; ++h) {
            clockForceHour(h);
            if ((u64(mftb(other, 269)) << 32 | mftb(other, 268)) != t) return 1;      // every other reader: the running clock
            const u64 g = u64(mftb(start, 269)) << 32 | mftb(start, 268);
            if (h < 0 ? g != t : g / day != t / day || int(g % day / kTbClock / 3600) != h) return 2;
        }
    }
    clockForceHour(24); return clockForcedHour() == -1 ? 0 : 3;
}
"""
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / "t.cpp"; e = Path(d) / "t.exe"
    c.write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "-o", str(e), str(c)], check=True)
    r = subprocess.run([str(e)]).returncode
    assert r == 0, r
print("Stage 194: ok")
