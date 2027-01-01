"""RL-NX Stage 198: L is the gentle brake. Its trigger value must be a gentle brake for the game's script (condition 7: -0.8..-0.4) and never
a full one (condition 9: below -0.9); ZL stays the full brake, alone or with L."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/input.cpp").read_text(encoding="utf-8")
def cut(start, end):
    i = src.index(start); return src[i:src.index(end, i) + len(end)]
gentle = cut("constexpr u8 kGentleBrake", "\n}\n")
curve = cut("void curveTrigger(", "\n}\n")
port = cut("void curvePort(", "\n}\n")
assert port.index("curveTrigger(e.triggerLeft") < port.index("gentleBrake(e.triggerLeft")  # the curve would change L's value
assert src.index("readGentleBrake();  // RL-NX") < src.index("memcpy(s_lastPads, st, sizeof st);")
code = r"""
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
using u8 = uint8_t;
""" + gentle + curve + r"""
float brake(u8 v, bool click) {  // PADClamp, then the game's BrakeNow and gStats.x3c_
    const float b = (std::clamp(int(v), 30, 170) - 30) / 140.f;
    return -std::clamp(b, 0.f, click ? 1.f : 0.8f);
}
int main() {
    int bad = 0;
    for (int zl = 0; zl < 2; ++zl) for (int l = 0; l < 2; ++l) {
        u8 v = zl ? 180 : 0;            // Aurora: the click reads 180
        curveTrigger(v, zl); gentleBrake(v, zl, l);
        const float b = brake(v, zl);
        const bool isGentle = b >= -0.8f && b <= -0.4f, full = b < -0.9f;
        bad += isGentle != (l && !zl); bad += full != bool(zl); bad += (b == 0.f) != (!l && !zl);
        printf("ZL %d L %d: %u -> %.3f\n", zl, l, v, b);
    }
    for (int t = 0; t < 256; ++t) {     // an analog trigger (GameCube controller): L never lowers it, and nothing changes without L
        u8 a = u8(t), c; curveTrigger(a, false); c = a; gentleBrake(c, false, false); bad += c != a;
        gentleBrake(c, false, true); bad += c < a || c < 114;
    }
    return bad;
}
"""
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "t.cpp").write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "t.cpp", "-o", "t.exe"], cwd=d, check=True)
    r = subprocess.run([str(Path(d) / "t.exe")], capture_output=True, text=True)
    print(r.stdout); assert r.returncode == 0, r.returncode
print("stage 198 ok")
