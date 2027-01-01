// RL-NX (Stage202): the game's own two fonts for the - menu (menu_font.cpp). Plain C++: the menu and its drawing do not know ctx.h.
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

namespace rlnx::menu_font {

struct Glyph {
    int16_t x = 0, y = 0, w = 0, h = 0;              // in the picture, in its pixels
    int8_t rise = 0, before = 0, after = 0;          // from the line up to its top; free room on both sides
    uint8_t advance = 0;
    bool has = false;
};

struct Font {
    int lineHeight = 0, width = 0, height = 0;       // of a line; of the picture
    std::vector<uint8_t> cover;                      // the picture: 0 (nothing) to 255 (letter)
    Glyph glyphs[128];
    struct Pair { uint8_t first, second; int8_t distance; };
    std::vector<Pair> pairs;
    std::atomic<bool> ready{false};                  // written once by the game thread, only read after that
};

enum { kTitle = 0, kText = 1, kFonts };              // the bold slanted one of the game's titles, the upright one of its small print
extern Font g_fonts[kFonts];

bool loadFromDisc();                                 // RL-NX (Stage204): at start, before any other thread: both fonts from the disc, for the loading screen
void capture();                                      // game thread, once a frame: what the disc did not give: copies each font once, as soon as the game has loaded it

}  // namespace rlnx::menu_font
