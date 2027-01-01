// RL-NX (Stage202): draws pages of the - menu with menu_paint.h on the PC, over a picture of the game. Fonts come from a local dump
// (R2_FONT_DUMP of the PC test program); they are the game's and never go into the repository.
// menu_preview <font folder> <background.ppm or -> <out.ppm> <page> <selected> <height> <debug 0/1>
#include "../src/menu_paint.h"
#include <chrono>
#include <cstdlib>
#include <string>
using namespace rlnx;
menu_font::Font menu_font::g_fonts[menu_font::kFonts];
#include "menu_controls.inc"
static void load(menu_font::Font& f, const std::string& name) {
    FILE* i = fopen(name.c_str(), "rb"); if (!i) { printf("no %s\n", name.c_str()); exit(1); }
    int h[4]; fread(h, 4, 4, i); f.lineHeight = h[0]; f.width = h[1]; f.height = h[2];
    fread(f.glyphs, sizeof f.glyphs[0], 128, i); f.pairs.resize(size_t(h[3])); fread(f.pairs.data(), sizeof f.pairs[0], f.pairs.size(), i);
    f.cover.resize(size_t(h[1]) * size_t(h[2])); fread(f.cover.data(), 1, f.cover.size(), i); fclose(i);
}
// page 8: the loading screen at <selected> percent, over 100: no disc image found
static void boot(menu_paint::Canvas& c, int H, int sel, const menu_font::Font& a, const menu_font::Font& b) {
    if (sel > 100) menu_paint::paintBoot(c, H, -1, "NO DISC IMAGE FOUND", "PUT YOUR ROGUE LEADER .ISO OR .RVZ IN SDMC:/SWITCH/ROGUELEADER-NX   PRESS + TO EXIT", a, b);
    else menu_paint::paintBoot(c, H, float(sel) / 100, sel < 60 ? "FIRST START: UNPACKING SHADERS" : "LOADING SHADERS", nullptr, a, b);
}
int main(int, char** v) {
    using namespace menu_paint;
    menu_font::Font &title = menu_font::g_fonts[0], &text = menu_font::g_fonts[1];
    load(title, std::string(v[1]) + "/font0.bin"); load(text, std::string(v[1]) + "/font1.bin");
    const int page = atoi(v[4]), sel = atoi(v[5]), H = atoi(v[6]), W = H * 16 / 9; const bool debug = atoi(v[7]);
    State s; s.clear(); s.width = W; s.height = H; s.page = page; s.tab = page; s.tabs = debug ? 3 : 2; s.sel = sel;
    static const Item game[] = {{"FRAME RATE", "ON", kOn}, {"INVERT FLIGHT", "OFF", kOff}, {"RUMBLE", "ON", kOn}, {"HD TEXTURES", "ON", kOn}, {"DOCKED", "1080P", kValue},
        {"GAME LOGGING", "OFF", kOff}, {"SKIP LOGOS", "OFF", kOff}, {"SKIP CUTSCENES", "ON", kOn}, {"INVINCIBILITY", "OFF", kOff}, {"INFINITE LIVES", "OFF", kOff}, {"INFINITE BOMBS", "ON", kOn},
        {"ALL TECH UPGRADES", "OFF", kOff}, {"MISSION TIME", "MORNING 08:00", kValue}, {"STICK SENSITIVITY", "100%", kValue}, {"STICK DEADZONE", "15%", kValue}, {"STICK RESPONSE", "GAMECUBE", kValue},
        {"RETRY MISSION", "ARE YOU SURE?", kAsk}, {"UPDATE", "DOWNLOADING 42%", kValue}};
    if (page == kPageGame) { s.count = 18; for (int i = 0; i < 18; i++) s.items[i] = game[i]; s.progress = 42; snprintf(s.help, sizeof s.help, "LOST SHIPS DO NOT COUNT"); }
    if (page == kPageList) { s.count = kListRows; s.total = 80; s.first = 20; for (int i = 0; i < s.count; i++) s.items[i] = game[i % 6]; }
    if (page == kPageControls) { s.sel = -1; snprintf(s.help, sizeof s.help, "WHAT THE BUTTONS DO IN FLIGHT"); }
    snprintf(s.version, sizeof s.version, "VERSION 1.0.5   BUILD 5009");
    Canvas c; if (page == 8) placeBoot(c, W, H); else if (page == 9) placeFps(c, W, H); else place(c, W, H); c.clip = {0, 0, c.w, c.h};  // page 9: the FPS counter, <selected> is the number
    const auto t0 = std::chrono::steady_clock::now();
    if (page == 8) boot(c, H, sel, title, text); else if (page == 9) paintFps(c, H, sel, title); else paint(c, s, kControls, int(std::size(kControls)), title, text, 0.5f);
    const auto ms = [](auto from) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); };
    const double first = ms(t0);
    const auto t1 = std::chrono::steady_clock::now();
    if (page == 8) boot(c, H, sel, title, text); else if (page == 9) paintFps(c, H, sel, title); else paint(c, s, kControls, int(std::size(kControls)), title, text, 0.5f);
    const double again = ms(t1);
    if (page < kPageControls || page == kPageList) {                         // one row alone must give the same picture as all of it
        const std::vector<uint32_t> whole = c.px;
        c.clip = pixels(c, itemBox(s, sel), float(H) / 720);
        const auto t2 = std::chrono::steady_clock::now();
        paint(c, s, kControls, int(std::size(kControls)), title, text, 0.5f);
        printf("one row %.2f ms, %s; ", ms(t2), c.px == whole ? "same picture" : "<<< DIFFERENT");
    }
    printf("%dx%d panel: first %.1f ms, again %.1f ms\n", c.w, c.h, first, again);
    std::vector<unsigned char> o(size_t(W) * size_t(H) * 3, 110);
    if (FILE* b = fopen(v[2], "rb")) {
        int bw = 0, bh = 0, mx = 0; fscanf(b, "P6 %d %d %d", &bw, &bh, &mx); fgetc(b);
        std::vector<unsigned char> q(size_t(bw) * size_t(bh) * 3); fread(q.data(), 1, q.size(), b); fclose(b);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) memcpy(&o[size_t(y * W + x) * 3], &q[size_t((y * bh / H) * bw + x * bw / W) * 3], 3);
    }
    if (page == 8) for (auto& e : o) e = 0;
    if (page < 8) for (auto& e : o) e = (unsigned char)(e * 0.5f);   // the game darkened, as on the console
    for (int y = 0; y < c.h; y++) for (int x = 0; x < c.w; x++) {
        const uint32_t q = c.px[size_t(y * c.w + x)]; unsigned char* d = &o[size_t((y + c.top) * W + x + c.left) * 3];
        for (int j = 0; j < 3; j++) d[j] = (unsigned char)std::min(255u, (q >> (8 * j) & 255) + d[j] * (255 - (q >> 24)) / 255);
    }
    FILE* f = fopen(v[3], "wb"); fprintf(f, "P6\n%d %d\n255\n", W, H); fwrite(o.data(), 1, o.size(), f); fclose(f);
}
