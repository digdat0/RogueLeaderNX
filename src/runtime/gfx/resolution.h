// RL-NX (Stage170): the - menu's RESOLUTION row (settings.cfg R2_RESOLUTION=<key>). Plain C++, no other headers of ours:
// the menu and the deko3d present are built by GCC, gx_bridge.cpp by Clang, and test_resolution170.py on the PC.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace rlnx::resolution {

struct Option {
    const char* key;    // settings.cfg
    const char* label;  // the menu (capitals and digits only: the 3x5 font), 13 characters at most
    uint16_t width, height;  // what the game's 640x480 frame is drawn at
    bool wide;          // true 16:9: the game's cameras show more at the sides (else the game's own 4:3 view)
    bool bars;          // 4:3 shown in its own shape with black bars (else stretched over the whole screen)
};

inline constexpr Option kOptions[] = {
    {"640x480", "640X480", 640, 480, false, false},
    {"960x720", "960X720", 960, 720, false, false},
    {"960x720-bars", "960X720 BARS", 960, 720, false, true},
    {"1120x630", "1120X630 WIDE", 1120, 630, true, false},
    {"1152x648", "1152X648 WIDE", 1152, 648, true, false},
    {"1280x720", "1280X720 WIDE", 1280, 720, true, false},
};
inline constexpr int kCount = int(sizeof kOptions / sizeof kOptions[0]);
inline constexpr int kDefault = 5;  // RL-NX (Stage176): 1280x720 wide (960x720 from Stage 169 to 175)

// RL-NX (Stage192): the Game tab's DOCKED row (R2_DOCKED_1080). 1080P counts only while the console is docked; handheld is
// always the choice above, never more than the 1280x720 screen.
inline constexpr Option kTv{"1920x1080", "1080P", 1920, 1080, true, false};
inline const Option& effective(int i, bool docked, bool tv1080) { return docked && tv1080 ? kTv : kOptions[i]; }

inline int find(const char* key) {
    for (int i = 0; key && i < kCount; i++)
        if (strcmp(key, kOptions[i].key) == 0) return i;
    return -1;
}

// The start setting. R2_RENDER_HEIGHT (Stage 169) still works while R2_RESOLUTION is not in the file.
inline int fromEnvironment() {
    if (const int i = find(getenv("R2_RESOLUTION")); i >= 0) return i;
    const char* h = getenv("R2_RENDER_HEIGHT");
    return h && *h && atoi(h) < 600 ? 0 : kDefault;
}

struct Rect {
    uint32_t x, y, w, h;
};

// Where a 4:3 picture goes in the window with bars. A full frame (the game scans out 450 of 480 lines in play) is 4:3;
// a letterboxed cinematic (304 lines) is as wide as its lines make it, so it fills the screen's width.
inline Rect barsRect(uint32_t winW, uint32_t winH, uint32_t srcW, uint32_t srcH) {
    if (!winW || !winH || !srcW || !srcH) return {0, 0, winW, winH};
    double aspect = 4.0 / 3.0;
    if (double(srcH) < 0.85 * (double(srcW) * 0.75)) aspect = double(srcW) / double(srcH);
    uint32_t w = winW, h = uint32_t(double(winW) / aspect + 0.5);
    if (h > winH) {
        h = winH;
        w = uint32_t(double(winH) * aspect + 0.5);
        if (w > winW) w = winW;
    }
    return {(winW - w) / 2, (winH - h) / 2, w, h};
}

}  // namespace rlnx::resolution
