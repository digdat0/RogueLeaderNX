"""RL-NX Stage 199: L + ZR is the throttle without the R click (and no late click when L is let go first), L alone does not mute the game's buttons,
and the game's own reset (B + X + START for half a second) never reaches the game while a normal START does."""
from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/input.cpp").read_text(encoding="utf-8")
hot = (root / "src/runtime/hotkeys.cpp").read_text(encoding="utf-8")
def cut(start, end):
    i = src.index(start); return src[i:src.index(end, i) + len(end)]
only = cut("bool throttleOnly(", "\n}\n")
reset = cut("constexpr u16 kResetButtons", "\n}\n") + cut("u16 withoutReset(", "\n}\n") if src.index("u16 withoutReset(") > src.index("\n}\n", src.index("constexpr u16 kResetButtons")) else cut("constexpr u16 kResetButtons", "\n}\n")
mod = hot[hot.index("void refreshModifiers()"):hot.index("static unsigned s_fired")]
assert mod.index("key.push_back('L')") < mod.index("if (set.get()") < mod.index("if (lPlays) bound.push_back(int(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))") < mod.index("for (int x : c)")
assert src.index("withoutReset(resetGuard") < src.index("p.buttons = u16((st[i].button")
code = r"""
#include <cstdint>
#include <cstdio>
using u8 = uint8_t; using u16 = uint16_t; using u64 = uint64_t;
enum : u16 { PAD_TRIGGER_R = 0x20, PAD_BUTTON_B = 0x200, PAD_BUTTON_X = 0x400, PAD_BUTTON_START = 0x1000 };
""" + only + reset + r"""
int bad = 0;
void want(bool ok, const char* what) { if (!ok) { ++bad; printf("FAIL %s\n", what); } }
int main() {
    bool latch = false;
    auto step = [&](bool l, bool zl, bool zr, bool& o) { u16 b = zr ? PAD_TRIGGER_R : 0; u8 r = zr ? 180 : 0; o = throttleOnly(latch, l, zl, b, r); return int(b ? 1 : 0) * 1000 + r; };
    bool o;
    want(step(0, 0, 1, o) == 1180 && !o, "ZR alone clicks");
    step(0, 0, 0, o);
    want(step(1, 0, 1, o) == 170 && o, "L + ZR: no click, full throttle");
    want(step(0, 0, 1, o) == 170 && o, "L let go first: still no click");
    want(step(0, 0, 0, o) == 0 && !o, "nothing");
    want(step(0, 0, 1, o) == 1180 && !o, "ZR alone clicks again");
    step(0, 0, 0, o);
    want(step(1, 0, 0, o) == 0 && !o, "L alone is left to the brake");
    want(step(1, 1, 1, o) == 1180 && !o, "ZL + ZR with L: both clicks");
    // one poll every 1/60 s, limit 15 polls, the game resets at 30
    for (int first = 0; first < 3; ++first) for (int lift = 0; lift < 2; ++lift) {
        ResetGuard g; int run = 0, most = 0;
        for (int t = 0; t < 400; ++t) {
            u16 b = PAD_BUTTON_START | PAD_BUTTON_X | PAD_BUTTON_B;
            if (t < first * 7) b = PAD_BUTTON_X | PAD_BUTTON_B;
            if (lift && t % 50 == 49) b = PAD_BUTTON_START | PAD_BUTTON_X;     // B let go for a moment, START still held
            const u16 s = withoutReset(g, b, u64(t), 15);
            run = (s & 0x1600) == 0x1600 ? run + 1 : 0; most = run > most ? run : most;
            if (t == first * 7) want(s & PAD_BUTTON_START, "the press of START arrives");
        }
        want(most > 0 && most < 30, "the reset never completes");
    }
    ResetGuard g;
    for (int t = 0; t < 200; ++t) want(withoutReset(g, PAD_BUTTON_START, u64(t), 15) == PAD_BUTTON_START, "START alone held");
    return bad;
}
"""
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "t.cpp").write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "t.cpp", "-o", "t.exe"], cwd=d, check=True)
    r = subprocess.run([str(Path(d) / "t.exe")], capture_output=True, text=True)
    print(r.stdout, end=""); assert r.returncode == 0, r.returncode
print("stage 199 ok")
