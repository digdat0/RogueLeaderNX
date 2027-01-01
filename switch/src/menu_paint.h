// RL-NX (Stage202): paints the - menu into a picture in memory: the game's own fonts (menu_font.h), smooth edges, see-through panel. Plain
// C++ without any Switch or game header, so the PC draws exactly what the console shows (switch/tools/menu_preview.cpp).
// Everything is laid out for 1280x720 and scaled to the screen (1920x1080 docked). Colours in the picture are premultiplied by their alpha.
//
// The look follows the game: yellow slanted titles, white items, the selected one glowing between red and yellow (its title menu), the
// thin gold lines with cut corners of its flight displays, green for what is on (its reached objectives).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "menu_font.h"

namespace rlnx::menu_paint {

using rlnx::menu_font::Font;

// ---- what to show -------------------------------------------------------------------------------------------------------------------

enum Tone : uint8_t { kOff = 0, kOn, kValue, kAsk };     // grey, green, white, yellow

struct Item {
    char label[24] = {};
    char value[24] = {};
    uint8_t tone = kOff;
};

struct Control { const char* button; const char* what; const char* more; };

constexpr int kColumns = 2, kColumnRows = 8, kOptions = kColumns * kColumnRows, kBars = 2;  // the Game tab: two columns, then RETRY MISSION, UPDATE
constexpr int kListRows = 10;                                                             // the Debug tab: one list that scrolls
enum Page : int { kPageGame = 0, kPageControls = 1, kPageList = 2 };

// Everything the picture depends on. Compared byte for byte to see whether it has to be painted again, so clear() also clears the padding.
struct State {
    int width, height;                                   // of the screen
    int page, tabs, tab;                                 // tabs shown, and which of them is this one
    int sel;                                             // item under the cursor (Game), or the row of `items` (list)
    int first, total;                                    // list: number of the first row shown, and of all
    int progress;                                        // UPDATE: percent, -1 none
    int fonts;                                           // whether the game's fonts are there yet
    Item items[kOptions + kBars];
    int count;
    char help[64];
    char version[48];
    void clear() { memset(static_cast<void*>(this), 0, sizeof *this); progress = -1; }
};

// ---- the picture --------------------------------------------------------------------------------------------------------------------

struct Rect { int x0, y0, x1, y1; bool empty() const { return x0 >= x1 || y0 >= y1; } };
struct Color { float r, g, b, a; };
inline Color mix(Color a, Color b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
inline Color fade(Color c, float a) { c.a *= a; return c; }

constexpr Color kYellow{1.00f, 0.86f, 0.25f, 1}, kWhite{1, 1, 1, 1}, kGold{0.86f, 0.66f, 0.24f, 1}, kGreen{0.36f, 0.90f, 0.33f, 1},
    kGrey{0.60f, 0.62f, 0.66f, 1}, kSoft{0.80f, 0.82f, 0.86f, 1}, kRed{1.00f, 0.30f, 0.12f, 1}, kBlack{0, 0, 0, 1};

class Canvas {
public:
    int left = 0, top = 0, w = 0, h = 0;                 // where the picture lies on the screen, and its size
    std::vector<uint32_t> px;                            // RGBA, R in the lowest byte
    Rect clip{};

    void blend(int x, int y, const Color& c, float cover) {  // x, y inside the clip
        const float a = c.a * cover;
        if (a <= 0.002f) return;
        uint32_t& d = px[size_t(y) * size_t(w) + size_t(x)];
        const float k = 1 - a;
        const uint32_t r = uint32_t(c.r * a * 255 + float(d & 255) * k + 0.5f), g = uint32_t(c.g * a * 255 + float(d >> 8 & 255) * k + 0.5f),
                       b = uint32_t(c.b * a * 255 + float(d >> 16 & 255) * k + 0.5f), e = uint32_t(a * 255 + float(d >> 24) * k + 0.5f);
        d = std::min(r, 255u) | std::min(g, 255u) << 8 | std::min(b, 255u) << 16 | std::min(e, 255u) << 24;
    }
    void run(int x0, int x1, int y, const Color& c, float cover) {  // the same colour along a row
        const float a = c.a * cover;
        if (a <= 0.002f) return;
        const auto part = [&](float v) { return uint32_t(v * a * 255 + 0.5f); };
        const uint32_t keep = 256 - std::min(256u, uint32_t(a * 256 + 0.5f));  // two channels at a time
        const uint32_t rb = part(c.r) | part(c.b) << 16, ga = part(c.g) | part(1) << 16;
        uint32_t* d = px.data() + size_t(y) * size_t(w);
        for (int x = x0; x < x1; x++) d[x] = (((d[x] & 0xFF00FF) * keep >> 8) & 0xFF00FF) + rb | ((((d[x] >> 8) & 0xFF00FF) * keep >> 8) & 0xFF00FF) + ga << 8;
    }
    Rect inside(float x0, float y0, float x1, float y1) const {
        return {std::max(clip.x0, int(std::floor(x0))), std::max(clip.y0, int(std::floor(y0))), std::min(clip.x1, int(std::ceil(x1))), std::min(clip.y1, int(std::ceil(y1)))};
    }
    void wipe() { for (int y = clip.y0; y < clip.y1; y++) std::fill(px.begin() + y * w + clip.x0, px.begin() + y * w + clip.x1, 0u); }
};

// ---- painting, in 1280x720 units -----------------------------------------------------------------------------------------------------

// A box's form: cut or round corners, line > 0: only an outline that wide, down: its two colours from top to bottom.
struct Shape { float cut = 0, round = 0, line = 0; bool down = false; };

class Painter {
public:
    Painter(Canvas& canvas, const Font& title, const Font& text, float scale) : c(canvas), m_title(title), m_text(text), k(scale) {}
    Canvas& c;
    const Font &m_title, &m_text;
    float k;

    // A box with cut (cut > 0) or round (round > 0) corners. The colour goes from `a` to `b`, left to right or (down) top to bottom.
    // line > 0: only an outline that wide.
    void box(float x, float y, float w, float h, Color a, Color b, Shape s = Shape()) {
        const float X = x * k - float(c.left), Y = y * k - float(c.top), W = w * k, H = h * k, cut = s.cut * k, rd = s.round * k, line = std::max(s.line * k, s.line > 0 ? 1.0f : 0.0f);
        const Rect r = c.inside(X, Y, X + W, Y + H);
        const float cx = X + W / 2, cy = Y + H / 2, hx = W / 2, hy = H / 2;
        const bool even = s.down || (a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a);  // one colour along a row
        const float margin = std::max({cut, rd, line}) + 2;  // only this close to its left and right edge does a row differ from its middle
        const int m0 = std::clamp(int(std::ceil(X + margin)), r.x0, std::max(r.x0, r.x1)), m1 = std::clamp(int(std::floor(X + W - margin)), m0, std::max(m0, r.x1));
        for (int py = r.y0; py < r.y1; py++) {
            const float dy = std::fabs(float(py) + 0.5f - cy), down = (float(py) + 0.5f - Y) / H;
            const Color rowColor = mix(a, b, down);
            const auto shape = [&](float d) {
                float cover = std::clamp(0.5f - d, 0.0f, 1.0f);
                if (line > 0) cover *= std::clamp(d + line + 0.5f, 0.0f, 1.0f);
                return cover;
            };
            const auto edge = [&](int from, int to) {
                for (int p = from; p < to; p++) {
                    const float dx = std::fabs(float(p) + 0.5f - cx);
                    float d = std::max(dx - hx, dy - hy);    // distance from the edge, negative inside
                    if (cut > 0) d = std::max(d, (dx + dy - (hx + hy - cut)) * 0.70710678f);
                    if (rd > 0 && dx > hx - rd && dy > hy - rd) d = std::hypot(dx - (hx - rd), dy - (hy - rd)) - rd;
                    const float cover = shape(d);
                    if (cover > 0) c.blend(p, py, s.down ? rowColor : mix(a, b, (float(p) + 0.5f - X) / W), cover);
                }
            };
            edge(r.x0, m0);
            if (const float cover = shape(dy - hy); cover > 0 && m0 < m1) {
                if (even) c.run(m0, m1, py, rowColor, cover);
                else for (int p = m0; p < m1; p++) c.blend(p, py, mix(a, b, (float(p) + 0.5f - X) / W), cover);
            }
            edge(m1, r.x1);
        }
    }
    void box(float x, float y, float w, float h, Color a) { box(x, y, w, h, a, a); }

    static const Font::Pair* pair(const Font& f, char a, char b) {
        for (const auto& p : f.pairs) if (p.first == uint8_t(a) && p.second == uint8_t(b)) return &p;
        return nullptr;
    }
    // size: the height of a capital. Returns the width.
    static float unit(const Font& f, float size) { const auto& h = f.glyphs[int('H')]; return size / float(h.h > 0 ? h.h : 30); }
    float width(const Font& f, const char* t, float size) const {
        float x = 0;
        for (; *t; ++t) {
            const auto& g = f.glyphs[*t & 127];
            x += float(g.before + g.advance + g.after);
            if (const auto* p = t[1] ? pair(f, t[0], t[1]) : nullptr) x += float(p->distance);
        }
        return x * unit(f, size);
    }
    // x, y: left end and top of the capitals
    void glyphs(const Font& f, const char* t, float x, float y, float size, Color col) {
        const float u = unit(f, size) * k;
        const float base = y * k - float(c.top) + float(f.glyphs[int('H')].rise) * u;  // the line, as the game counts it
        float at = x * k - float(c.left);
        for (; *t; ++t) {
            const auto& g = f.glyphs[*t & 127];
            at += float(g.before) * u;
            if (g.has && g.w > 0 && g.h > 0) {
                const Mask& m = mask(f, *t & 127, u, at, base - float(g.rise) * u);
                const int y0 = std::max(c.clip.y0, m.y), y1 = std::min(c.clip.y1, m.y + m.h), x0 = std::max(c.clip.x0, m.x), x1 = std::min(c.clip.x1, m.x + m.w);
                for (int py = y0; py < y1; py++) {
                    const uint8_t* from = m.cover.data() + (py - m.y) * m.w - m.x;
                    for (int p = x0; p < x1; p++) if (from[p]) c.blend(p, py, col, float(from[p]) * (1.0f / 255.0f));
                }
            }
            at += float(g.advance + g.after) * u;
            if (const auto* q = t[1] ? pair(f, t[0], t[1]) : nullptr) at += float(q->distance) * u;
        }
    }
    // A letter at its size, kept: the menu prints the same ones again and again. Its place counts in quarters of a pixel.
    struct Mask { const Font* font; int code, size, px, py; int x, y, w, h; std::vector<uint8_t> cover; };
    static const Mask& mask(const Font& f, int code, float u, float gx, float gy) {
        static std::vector<Mask> kept;                   // drawing thread only
        static std::vector<uint16_t> index[menu_font::kFonts * 128];
        const int qx = int(std::floor(gx * 4 + 0.5f)), qy = int(std::floor(gy * 4 + 0.5f)), size = int(u * 4096 + 0.5f), px = qx & 3, py = qy & 3;
        auto& list = index[size_t((&f == &menu_font::g_fonts[menu_font::kText]) * 128 + code)];
        for (const uint16_t i : list) {
            Mask& m = kept[i];
            if (m.font != &f || m.size != size || m.px != px || m.py != py) continue;
            m.x = (qx >> 2) - 1, m.y = (qy >> 2) - 1;
            return m;
        }
        if (kept.size() >= 3000) { kept.clear(); for (auto& l : index) l.clear(); }  // another screen size; some 600 are in use at a time
        const auto& g = f.glyphs[code];
        Mask m{&f, code, size, px, py, (qx >> 2) - 1, (qy >> 2) - 1, int(std::ceil(float(g.w) * u)) + 3, int(std::ceil(float(g.h) * u)) + 3, {}};
        m.cover.resize(size_t(m.w) * size_t(m.h));
        const float ox = 1 + float(px) / 4, oy = 1 + float(py) / 4, step = 0.5f / u;
        // two samples each way, each between four points of the picture: enough for letters a little smaller than the picture's
        for (int y = 0; y < m.h; y++) {
            const float sy = (float(y) + 0.25f - oy) / u - 0.5f;
            for (int x = 0; x < m.w; x++) {
                const float sx = (float(x) + 0.25f - ox) / u - 0.5f;
                float v = (sample(f, g, sx, sy) + sample(f, g, sx + step, sy) + sample(f, g, sx, sy + step) + sample(f, g, sx + step, sy + step)) * 0.25f;
                if (u > 1.3f) v = std::clamp((v - 127.5f) * u + 127.5f, 0.0f, 255.0f);  // RL-NX (Stage204): much larger than the picture: keep the edge sharp
                m.cover[size_t(y * m.w + x)] = uint8_t(v + 0.5f);
            }
        }
        list.push_back(uint16_t(kept.size()));
        kept.push_back(std::move(m));
        return kept.back();
    }
    static float sample(const Font& f, const menu_font::Glyph& g, float x, float y) {
        const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
        const float fx = x - float(x0), fy = y - float(y0);
        const auto at = [&](int a, int b) { return a < 0 || b < 0 || a >= g.w || b >= g.h ? 0.0f : float(f.cover[size_t(g.y + b) * size_t(f.width) + size_t(g.x + a)]); };
        return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
    }
    enum Align { kLeft, kCentre, kRight };
    float text(const Font& f, const char* t, float x, float y, float size, Color col, Align align = kLeft, float most = 0) {
        float w = width(f, t, size);
        if (most > 0 && w > most) { size *= most / w; w = most; }  // never over the edge
        if (align == kCentre) x -= w / 2;
        if (align == kRight) x -= w;
        glyphs(f, t, x + 1.5f, y + 1.75f, size, fade(kBlack, 0.75f));  // the shadow all of the game's text has
        glyphs(f, t, x, y, size, col);
        return w;
    }
    void title(const char* t, float x, float y, float size, Color col, Align a = kLeft, float most = 0) { text(m_title, t, x, y, size, col, a, most); }
    void small(const char* t, float x, float y, float size, Color col, Align a = kLeft, float most = 0) { text(m_text, t, x, y, size, col, a, most); }

    // A button as it looks on the controller, centred at x, y. Returns its width.
    float button(const char* name, float x, float y, float h) {
        const Color face{0.13f, 0.14f, 0.17f, 1}, rim = fade(kSoft, 0.9f);
        const size_t n = strlen(name);
        if (strcmp(name, "D-PAD") == 0) {
            const float a = h * 0.34f;
            for (int pass = 0; pass < 2; pass++) {       // a cross: first the rim, then the face on it
                const float g = pass ? 1.5f : 0;
                const Color col = pass ? face : rim;
                box(x - h / 2 + g, y - a / 2 + g, h - 2 * g, a - 2 * g, col, col, {0, 2, 0});
                box(x - a / 2 + g, y - h / 2 + g, a - 2 * g, h - 2 * g, col, col, {0, 2, 0});
            }
            return h;
        }
        const bool stick = strcmp(name, "LEFT STICK") == 0 || strcmp(name, "RIGHT STICK") == 0, plus = strcmp(name, "PLUS") == 0, minus = strcmp(name, "MINUS") == 0;
        if (stick) {
            box(x - h / 2, y - h / 2, h, h, face, face, {0, h / 2, 0});
            box(x - h / 2, y - h / 2, h, h, rim, rim, {0, h / 2, 1.5f});
            box(x - h * 0.34f, y - h * 0.34f, h * 0.68f, h * 0.68f, fade(kSoft, 0.45f), fade(kSoft, 0.45f), {0, h * 0.34f, 1.2f});
            const char t[2] = {name[0], 0};
            glyph(t, x, y, h * 0.36f);
            return h;
        }
        const float w = n == 1 || plus || minus ? h : h * 1.45f;
        const float rd = n == 1 && *name != 'L' && *name != 'R' ? h / 2 : plus || minus ? h / 2 : h * 0.28f;
        const float W = n == 1 && (*name == 'L' || *name == 'R') ? h * 1.45f : w, H = rd < h / 2 ? h * 0.82f : h;
        box(x - W / 2, y - H / 2, W, H, face, face, {0, rd, 0});
        box(x - W / 2, y - H / 2, W, H, rim, rim, {0, rd, 1.5f});
        if (plus || minus) {
            box(x - h * 0.24f, y - h * 0.055f, h * 0.48f, h * 0.11f, kWhite);
            if (plus) box(x - h * 0.055f, y - h * 0.24f, h * 0.11f, h * 0.48f, kWhite);
        } else glyph(name, x, y, h * 0.42f);
        return W;
    }
    void glyph(const char* t, float x, float y, float size) { glyphs(m_text, t, x - width(m_text, t, size) / 2, y - size / 2, size, kWhite); }
};

// ---- the layout ----------------------------------------------------------------------------------------------------------------------

constexpr float kX = 64, kY = 26, kW = 1152, kH = 668;   // the panel
constexpr float kPad = 36;
constexpr float kRowH = 44, kRowsY = kY + 124;
constexpr float kColGap = 40, kColW = (kW - 2 * kPad - kColGap) / 2;
constexpr float kBarsY = kRowsY + kColumnRows * kRowH + 16, kBarH = 46;
constexpr float kFootY = kY + kH - 66;

struct Box { float x, y, w, h; };
inline Box itemBox(const State& s, int i) {
    if (s.page == kPageList) return {kX + kPad, kRowsY + float(i) * kRowH, kW - 2 * kPad - 22, kRowH};
    if (i < kOptions) return {kX + kPad + float(i / kColumnRows) * (kColW + kColGap), kRowsY + float(i % kColumnRows) * kRowH, kColW, kRowH};
    return {kX + kPad, kBarsY + float(i - kOptions) * (kBarH + 6), kW - 2 * kPad, kBarH};
}

inline void paintItem(Painter& p, const State& s, int i, float glow) {
    const Item& it = s.items[i];
    const Box b = itemBox(s, i);
    const bool here = i == s.sel, bar = s.page == kPageGame && i >= kOptions;
    if (bar) {
        p.box(b.x, b.y, b.w, b.h, {0.10f, 0.11f, 0.14f, 0.75f}, {0.05f, 0.06f, 0.08f, 0.75f}, {10, 0, 0, true});
        if (i == kOptions + 1 && s.progress >= 0) p.box(b.x + 4, b.y + b.h - 8, (b.w - 8) * float(std::min(s.progress, 100)) / 100, 4, kGreen);
    }
    if (here) {
        const Color l{0.75f, 0.16f, 0.06f, 0.62f + 0.18f * glow}, r{0.55f, 0.20f, 0.04f, bar ? 0.35f : 0.06f};
        p.box(b.x, b.y + (bar ? 0 : 2), b.w, b.h - (bar ? 0 : 4), l, r, {bar ? 10.0f : 8.0f});
    }
    if (bar) p.box(b.x, b.y, b.w, b.h, fade(here ? kYellow : kGold, here ? 0.95f : 0.5f), fade(here ? kYellow : kGold, here ? 0.95f : 0.5f), {10, 0, 1.5f});
    else if (!here) p.box(b.x + 8, b.y + b.h - 1, b.w - 16, 1, fade(kGold, 0.22f));
    const float cap = 20, ty = b.y + (b.h - cap) / 2;
    const Color label = here ? mix(kYellow, kWhite, glow * 0.6f) : kWhite;
    p.title(it.label, b.x + 18, ty, cap, label);
    const Color tones[] = {kGrey, kGreen, kWhite, kYellow};
    const Color v = here && it.tone == kOff ? kSoft : tones[it.tone & 3];
    p.title(it.value, b.x + b.w - 18, ty, cap, v, Painter::kRight, b.w - 56 - p.width(p.m_title, it.label, cap));
}

inline void paintControls(Painter& p, const Control* controls, int n) {
    const int rows = (n + 1) / 2;
    const float h = 66, top = kY + 112;
    for (int i = 0; i < n; i++) {
        const float x = kX + kPad + float(i / rows) * (kColW + kColGap), y = top + float(i % rows) * h, mid = y + h / 2;
        const Control& ct = controls[i];
        if (strcmp(ct.button, "L + ZR") == 0) {          // two at once
            p.button("L", x + 25, mid, 32);
            p.small("+", x + 55, mid - 7, 13, kSoft, Painter::kCentre);
            p.button("ZR", x + 85, mid, 32);
        } else p.button(ct.button, x + 55, mid, 42);
        p.title(ct.what, x + 124, y + 11, 20, kYellow);
        p.small(ct.more, x + 124, y + 40, 12.5f, kSoft, Painter::kLeft, kColW - 128);
        if (i % rows != rows - 1) p.box(x + 8, y + h - 1, kColW - 16, 1, fade(kGold, 0.22f));
    }
}

inline void hint(Painter& p, float& x, const char* button, const char* what, float y) {  // from the right end to the left
    const float w = p.width(p.m_text, what, 12.5f);
    p.small(what, x - w, y - 6, 12.5f, kSoft);
    x -= w + 22;
    x -= p.button(button, x, y, 26) / 2 + 26;
}

// Paints the parts of the menu that lie in the canvas's clip. glow: 0 to 1, the selected item's.
inline void paint(Canvas& c, const State& s, const Control* controls, int controlCount, const Font& title, const Font& text, float glow) {
    c.wipe();
    Painter p(c, title, text, float(s.height) / 720.0f);
    // the panel: dark and a little see-through, a gold line inside its edge, as the flight displays have
    p.box(kX, kY, kW, kH, {0.035f, 0.045f, 0.065f, 0.90f}, {0.012f, 0.014f, 0.022f, 0.94f}, {26, 0, 0, true});
    p.box(kX + 5, kY + 5, kW - 10, kH - 10, fade(kGold, 0.85f), fade(kGold, 0.85f), {24, 0, 1.6f});
    p.box(kX + 10, kY + 10, kW - 20, kH - 20, fade(kGold, 0.20f), fade(kGold, 0.20f), {22, 0, 1});
    // the head: name, version
    p.title("RogueLeader-NX", kX + kPad, kY + 26, 25, kYellow);
    p.small(s.version, kX + kW - kPad, kY + 32, 14, kSoft, Painter::kRight);
    // the tabs, between the two shoulder buttons that change them
    static const char* const kTabs[] = {"GAME", "CONTROLS", "DEBUG"};
    float total = 0;
    for (int i = 0; i < s.tabs; i++) total += p.width(title, kTabs[i], 19) + 44;
    float x = 640 - total / 2;
    p.button("L", x - 26, kY + 80, 28);
    for (int i = 0; i < s.tabs; i++) {
        const float w = p.width(title, kTabs[i], 19) + 44;
        const bool here = i == s.tab;
        if (here) p.box(x, kY + 62, w, 36, {0.75f, 0.16f, 0.06f, 0.0f}, {0.75f, 0.16f, 0.06f, 0.55f}, {0, 0, 0, true});
        p.title(kTabs[i], x + w / 2, kY + 70, 19, here ? kYellow : kGrey, Painter::kCentre);
        if (here) p.box(x, kY + 98, w, 3, kYellow);
        x += w;
    }
    p.button("R", x + 26, kY + 80, 28);
    p.box(kX + kPad, kY + 101, kW - 2 * kPad, 1, fade(kGold, 0.55f));

    if (s.page == kPageControls) paintControls(p, controls, controlCount);
    else for (int i = 0; i < s.count; i++) paintItem(p, s, i, glow);
    if (s.page == kPageList && s.total > s.count) {      // where in the list
        const float h = kListRows * kRowH, bh = std::max(24.0f, h * float(s.count) / float(s.total));
        p.box(kX + kW - kPad - 8, kRowsY, 8, h, {1, 1, 1, 0.08f}, {1, 1, 1, 0.08f}, {0, 4, 0});
        p.box(kX + kW - kPad - 8, kRowsY + (h - bh) * float(s.first) / float(s.total - s.count), 8, bh, kGold, kGold, {0, 4, 0});
    }

    // the foot: what the selected item does, and the buttons
    p.box(kX + kPad, kFootY, kW - 2 * kPad, 1, fade(kGold, 0.55f));
    const float fy = kFootY + 28;
    float fx = kX + kW - kPad;
    hint(p, fx, "MINUS", "CLOSE", fy);
    if (s.page != kPageControls) hint(p, fx, "A", "CHANGE", fy);
    p.small(s.help, kX + kPad, fy - 7, 14, kWhite, Painter::kLeft, fx - kX - kPad - 20);
}

// The Game tab's cursor. Down a column, then RETRY MISSION, UPDATE and round to the column it came from; dx changes columns.
inline int moveCursor(int sel, int& column, int dx, int dy) {
    const int last = kOptions + kBars - 1;
    if (sel < kOptions) column = sel / kColumnRows;
    if (dy != 0) {
        if (sel >= kOptions) {
            if (dy > 0) return sel < last ? sel + 1 : column * kColumnRows;
            return sel > kOptions ? sel - 1 : column * kColumnRows + kColumnRows - 1;
        }
        const int row = sel % kColumnRows + dy;
        return row < 0 ? last : row >= kColumnRows ? kOptions : column * kColumnRows + row;
    }
    if (dx != 0 && sel < kOptions) {
        column = (column + dx + kColumns) % kColumns;
        return column * kColumnRows + sel % kColumnRows;
    }
    return sel;
}

// The parts of the screen, in the canvas's pixels.
inline Rect pixels(const Canvas& c, const Box& b, float k) {
    Rect r{int(std::floor(b.x * k)) - c.left - 2, int(std::floor(b.y * k)) - c.top - 2, int(std::ceil((b.x + b.w) * k)) - c.left + 2, int(std::ceil((b.y + b.h) * k)) - c.top + 2};
    return {std::max(r.x0, 0), std::max(r.y0, 0), std::min(r.x1, c.w), std::min(r.y1, c.h)};
}
inline Box footBox() { return {kX + kPad, kFootY + 2, kW - 2 * kPad, 60}; }

// The canvas is the panel's part of the screen.
inline void place(Canvas& c, int width, int height) {
    const float k = float(height) / 720.0f;
    (void)width;
    c.left = int(std::floor(kX * k));
    c.top = int(std::floor(kY * k));
    c.w = int(std::ceil((kX + kW) * k)) - c.left;
    c.h = int(std::ceil((kY + kH) * k)) - c.top;
    c.px.assign(size_t(c.w) * size_t(c.h), 0);
}

// RL-NX (Stage203): the FPS counter, top middle. "FPS" and the number have places of their own, so that nothing moves when it changes.
constexpr float kFpsW = 96, kFpsH = 32, kFpsY = 8;
inline void placeFps(Canvas& c, int width, int height) {
    const float k = float(height) / 720.0f;
    c.w = (int(std::ceil(kFpsW * k)) + 7) & ~7, c.h = int(std::ceil(kFpsH * k));
    c.left = std::max(0, (width - c.w) / 2), c.top = int(kFpsY * k);
    c.px.assign(size_t(c.w) * size_t(c.h), 0u);
    c.clip = {0, 0, c.w, c.h};
}
inline void paintFps(Canvas& c, int height, int fps, const Font& font) {
    const float k = float(height) / 720.0f, x = float(c.left) / k, y = float(c.top) / k, cap = 18, ty = y + (kFpsH - cap) / 2;
    c.wipe();
    Painter p(c, font, font, k);
    p.box(x, y, kFpsW, kFpsH, fade(kBlack, 0.6f), fade(kBlack, 0.6f), {7});
    char number[12];
    snprintf(number, sizeof number, "%d", std::clamp(fps, 0, 999));
    p.title("FPS", x + 12, ty, cap, kWhite);
    p.title(number, x + kFpsW - 12, ty, cap, kWhite, Painter::kRight, 36);
}

// RL-NX (Stage204): the loading screen's middle part; the rest of the screen is black. fraction < 0: no bar (no disc image found).
constexpr float kBootX = 160, kBootY = 236, kBootW = 960, kBootH = 250, kBootBarY = kBootY + 124;
inline void placeBoot(Canvas& c, int width, int height) {
    const float k = float(height) / 720.0f;
    c.w = int(kBootW * k) & ~7, c.h = int(kBootH * k);
    c.left = std::max(0, (width - c.w) / 2), c.top = int(kBootY * k);
    c.px.assign(size_t(c.w) * size_t(c.h), 0u);
    c.clip = {0, 0, c.w, c.h};
}
// Everything that changes lies under this row of the canvas.
inline int bootChanging(const Canvas& c, int height) { return int((kBootBarY - 6) * float(height) / 720.0f) - c.top; }
inline void paintBoot(Canvas& c, int height, float fraction, const char* detail, const char* hint, const Font& title, const Font& text) {
    c.wipe();
    Painter p(c, title, text, float(height) / 720.0f);
    p.title("RogueLeader-NX", 640, kBootY + 20, 52, kYellow, Painter::kCentre);
    constexpr float x = 320, w = 640, h = 24;
    if (fraction >= 0) {
        const float part = std::min(fraction, 1.0f);
        p.box(x, kBootBarY, w, h, {0.10f, 0.11f, 0.14f, 1}, {0.05f, 0.06f, 0.08f, 1}, {8, 0, 0, true});
        if (part > 0.03f) p.box(x + 5, kBootBarY + 5, (w - 10) * part, h - 10, {0.75f, 0.16f, 0.06f, 1}, mix({0.75f, 0.16f, 0.06f, 1}, kYellow, part), {4});
        p.box(x, kBootBarY, w, h, fade(kGold, 0.9f), fade(kGold, 0.9f), {8, 0, 1.6f});
        char percent[8];
        snprintf(percent, sizeof percent, "%d%%", int(part * 100 + 0.5f));
        p.title(detail ? detail : "", x + 2, kBootBarY + 44, 20, kWhite, Painter::kLeft, 540);
        p.title(percent, x + w - 2, kBootBarY + 44, 20, kYellow, Painter::kRight);
    } else p.title(detail ? detail : "", 640, kBootBarY - 4, 26, kWhite, Painter::kCentre, 900);
    if (hint && *hint) p.small(hint, 640, kBootBarY + 84, 14, kSoft, Painter::kCentre, 940);
}

}  // namespace rlnx::menu_paint
