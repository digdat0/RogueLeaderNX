"""RL-NX Stage 178. The left stick in the - menu: one push is one step, held or trembling near the edge adds none."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
code = r"""
#include "src/runtime/menu_stick.h"
#include <cassert>
#include <initializer_list>
using namespace rlnx::menu_stick;
static int steps(std::initializer_list<int> ys, int& sum) {  // as hotkeys.cpp counts them
    int last = 0, n = 0; sum = 0;
    for (int y : ys) { const int d = direction(last, y); if (d && d != last) n++, sum += d; last = d; }
    return n;
}
int main() {
    int sum;
    assert(steps({0, 5000, -5000, 11999, -11999, 19999, -19999, 0}, sum) == 0);          // rest, drift, half way
    assert(steps({0, -32768, -32768, -32768, 0}, sum) == 1 && sum == -1);                 // held up: one row up
    assert(steps({0, 32767, 32767, 0}, sum) == 1 && sum == 1);                            // held down: one row down
    assert(steps({0, 20000, 19999, 20001, 15000, 20000, 12000, 25000}, sum) == 1);        // trembling at the edge
    assert(steps({0, 32767, 11999, 32767, 0, 32767}, sum) == 3 && sum == 3);              // let go and pushed again
    assert(steps({0, 32767, -32768, 32767}, sum) == 3 && sum == 1);                       // straight over to the other side
    for (int last = -1; last <= 1; last++)
        for (int y = -32768; y <= 32767; y++) {
            const int d = direction(last, y);
            assert(d >= -1 && d <= 1 && (d == 0 || (d < 0) == (y < 0)));
        }
}
"""
with tempfile.TemporaryDirectory() as d:
    src = Path(d) / "t.cpp"
    src.write_text(code)
    exe = Path(d) / "t.exe"
    subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root), str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
hot = (root / "src/runtime/hotkeys.cpp").read_text(encoding="utf8")
poll = hot.split("void pollMenuPad(", 1)[1].split("\n}\n", 1)[0]
assert "menu_stick::direction(lastStick, sideways ? 0 : s_leftStickY)" in poll and "menu_stick::direction(lastSide, sideways ? s_leftStickX : 0)" in poll  # RL-NX (Stage202)
assert "!minus" in poll.split("menu_stick::direction", 1)[1]
print("stage178 PASS")
