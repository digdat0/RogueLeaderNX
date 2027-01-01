"""RL-NX Stage 202: the - menu in the game's own style. The cursor reaches every option and comes back to its column; nothing overlaps or leaves
the panel at 720p and 1080p; painting one part again gives exactly the picture that painting all of it gives; values never run into names."""
from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[2]
code = r"""
#include "switch/src/menu_paint.h"
#include <cstdlib>
#include <set>
using namespace rlnx::menu_paint;
rlnx::menu_font::Font rlnx::menu_font::g_fonts[rlnx::menu_font::kFonts];
#define want(x) do { if (!(x)) { printf("line %d: %s\\n", __LINE__, #x); return 1; } } while (0)
int main() {
    // the cursor
    for (int start = 0; start < kOptions + kBars; start++) {
        int col = 0, at = start;
        std::set<int> seen;
        for (int i = 0; i < 40; i++) { at = moveCursor(at, col, i % 11 == 10, i % 11 != 10); want(at >= 0 && at < kOptions + kBars); seen.insert(at); }
        for (int i = 0; i < 40; i++) { at = moveCursor(at, col, -(i % 11 == 10), -(i % 11 != 10)); want(at >= 0 && at < kOptions + kBars); seen.insert(at); }
        want(int(seen.size()) == kOptions + kBars);
        col = 0; const int down = moveCursor(start, col, 0, 1);
        want(moveCursor(down, col, 0, -1) == start || start == 17);             // UPDATE leads back to the last column, its way up is the same
        if (start < kOptions) { int c2 = 0; want(moveCursor(moveCursor(start, c2, 1, 0), c2, -1, 0) == start); }
        else want(moveCursor(start, col, 1, 0) == start);
    }
    { int col = 0; int at = 15; at = moveCursor(at, col, 0, 1); want(at == 16); at = moveCursor(at, col, 0, 1); want(at == 17); at = moveCursor(at, col, 0, 1); want(at == 8); }
    // a font of plain bars, different for each letter
    for (auto& f : rlnx::menu_font::g_fonts) {
        f.width = 128 * 24; f.height = 32; f.lineHeight = 46; f.cover.assign(size_t(f.width * f.height), 0);
        for (int c = 33; c < 127; c++) {
            f.glyphs[c] = {short(c * 24), 0, 22, 30, 30, 1, 1, 21, true};
            for (int y = 0; y < 30; y++) for (int x = 0; x < 22; x++) f.cover[size_t(y * f.width + c * 24 + x)] = (unsigned char)((x * c + y * 7) % 5 ? 255 : 90);
        }
        f.glyphs[32] = {0, 0, 0, 0, 0, 0, 0, 12, true};
        f.pairs.push_back({'A', 'B', -2});
    }
    const auto& T = rlnx::menu_font::g_fonts[0]; const auto& U = rlnx::menu_font::g_fonts[1];
    static const Control controls[] = {{"A", "B", "C"}, {"L + ZR", "B", "C"}, {"D-PAD", "B", "C"}, {"PLUS", "B", "C"}, {"LEFT STICK", "B", "C"}};
    for (int H : {720, 1080}) {
        static State s; s.clear(); s.width = H * 16 / 9; s.height = H; s.tabs = 3;
        const float k = float(H) / 720;
        Canvas c; place(c, s.width, H);
        want(c.left >= 0 && c.top >= 0 && c.left + c.w <= s.width && c.top + c.h <= H && c.w % 8 == 0);
        for (int page : {kPageGame, kPageList}) {
            s.page = page; s.tab = page; s.count = page == kPageGame ? kOptions + kBars : kListRows; s.total = page == kPageGame ? s.count : 68;
            for (int i = 0; i < s.count; i++) { snprintf(s.items[i].label, 24, "ALL TECH UPGRADES %d", i); snprintf(s.items[i].value, 24, "MORNING 08:00"); s.items[i].tone = uint8_t(i % 4); }
            snprintf(s.help, sizeof s.help, "MORE DETAIL IN THE LOG, FOR PROBLEM REPORTS"); snprintf(s.version, sizeof s.version, "VERSION 1.0.5   BUILD 5009");
            for (int i = 0; i < s.count; i++) {
                const Box b = itemBox(s, i);
                want(b.x >= kX && b.x + b.w <= kX + kW && b.y > kY + 102 && b.y + b.h < kFootY);
                for (int j = 0; j < i; j++) { const Box a = itemBox(s, j); want(a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y); }
            }
            const Rect all{0, 0, c.w, c.h};
            Canvas whole = c;
            s.sel = 0; s.progress = 30; c.clip = all; paint(c, s, controls, 5, T, U, 0.2f);
            for (int step = 0; step < 24; step++) {                            // move, change a value, other help: painted in parts, as menu_switch.cpp does
                const int before = s.sel; s.sel = (s.sel * 5 + 3) % s.count;
                Item& it = s.items[s.sel]; snprintf(it.value, sizeof it.value, "VALUE %d", step * 977); it.tone = uint8_t(step % 4);
                snprintf(s.help, sizeof s.help, "HELP %d", step);
                for (int i : {before, s.sel}) { c.clip = pixels(c, itemBox(s, i), k); paint(c, s, controls, 5, T, U, 0.2f); }
                c.clip = pixels(c, footBox(), k); paint(c, s, controls, 5, T, U, 0.2f);
                whole.clip = all; paint(whole, s, controls, 5, T, U, 0.2f);
                want(c.px == whole.px);
            }
            for (uint32_t q : c.px) { const uint32_t a = q >> 24; want((q & 255) <= a + 1 && (q >> 8 & 255) <= a + 1 && (q >> 16 & 255) <= a + 1); }  // premultiplied
        }
        {                                                                      // RL-NX (Stage203): the FPS counter
            Canvas f; placeFps(f, s.width, H);
            want(f.w % 8 == 0 && f.left >= 0 && f.left + f.w <= s.width && f.top + f.h <= H && std::abs(2 * f.left + f.w - s.width) <= 1);
            paintFps(f, H, 60, T); const auto sixty = f.px;
            paintFps(f, H, 7, T); want(f.px != sixty);
            bool same = true; const int half = f.w * 45 / 96;                   // "FPS" stays where it is
            for (int y = 0; y < f.h; y++) for (int x = 0; x < half; x++) same = same && f.px[size_t(y * f.w + x)] == sixty[size_t(y * f.w + x)];
            want(same);
            paintFps(f, H, 60, T); want(f.px == sixty);                        // nothing of the number before is left
            paintFps(f, H, 100000, T); paintFps(f, H, -5, T);
        }
        {                                                                      // RL-NX (Stage204): the loading screen: painting only the changing part = all of it
            Canvas a, b; placeBoot(a, s.width, H); placeBoot(b, s.width, H);
            want(a.w % 8 == 0 && a.left + a.w <= s.width && a.top + a.h <= H && a.w * a.h * 4 <= (3 << 20));   // one upload, or the first picture would be missing
            paintBoot(a, H, 0, "STARTING", nullptr, T, U);
            for (float q : {0.02f, 0.4f, 1.0f, 2.0f}) {
                a.clip = {0, bootChanging(a, H), a.w, a.h}; paintBoot(a, H, q, "LOADING SHADERS", nullptr, T, U);
                paintBoot(b, H, q, "LOADING SHADERS", nullptr, T, U); want(a.px == b.px);
            }
            paintBoot(b, H, -1, "NO DISC IMAGE FOUND", "HINT", T, U);
        }
        s.page = kPageControls; s.sel = -1; c.clip = {0, 0, c.w, c.h}; paint(c, s, controls, 5, T, U, 0);
    }
    return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "t.cpp").write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-O2", "-std=c++20", "-D_GLIBCXX_ASSERTIONS", "-I", str(root), "-I", str(root / "src/runtime"), str(Path(d) / "t.cpp"), "-o", str(Path(d) / "t.exe")], check=True)
    r = subprocess.run([str(Path(d) / "t.exe")], capture_output=True, text=True)
    assert r.returncode == 0, (r.returncode, r.stdout)
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf-8")
assert "static_assert(kGameN == rlnx::menu_paint::kOptions + rlnx::menu_paint::kBars)" in menu   # all on one page
assert "OPTIONS" not in (root / "switch/src/menu_paint.h").read_text(encoding="utf-8")
font = (root / "src/runtime/menu_font.cpp").read_text(encoding="utf-8")
assert "wr8(" not in font and "wr16(" not in font and "wr32(" not in font                       # the game's memory is only read
print("stage 202 ok")
