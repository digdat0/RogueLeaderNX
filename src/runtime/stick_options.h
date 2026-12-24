// RL-NX (Stage176): the - menu's stick rows (settings.cfg R2_STICK_SENSITIVITY, R2_STICK_DEADZONE, R2_STICK_CURVE).
// Plain C++, no other headers of ours: the menu is built by GCC, and test_stage176.py checks it on the PC.
#pragma once
#include <cstdlib>
#include <cstring>

namespace rlnx::stick {

struct Range {
    int min, max, step, standard;
};
// input.cpp's shapeStick accepts 25..200 and 0..50; the standards are the values every build before this one used
inline constexpr Range kSensitivity{50, 200, 10, 100};
inline constexpr Range kDeadzone{0, 50, 5, 15};

inline constexpr const char* kCurveKeys[] = {"smooth", "linear", "gamecube"};  // the order of settings::StickCurve
inline constexpr const char* kCurveLabels[] = {"SMOOTH", "LINEAR", "GAMECUBE"};
inline constexpr int kCurveCount = 3;

// One press: to the next multiple of the step, so a value typed into the file joins the steps. Left and right stop at the
// ends, A (wrap) goes round.
inline int step(const Range& r, int v, int dir, bool wrap) {
    const int n = dir > 0 ? (v / r.step + 1) * r.step : (v + r.step - 1) / r.step * r.step - r.step;
    if (n > r.max) return wrap ? r.min : r.max;
    if (n < r.min) return wrap ? r.max : r.min;
    return n;
}

inline int parse(const Range& r, const char* text) {
    if (!text || *text < '0' || *text > '9') return r.standard;
    const long v = strtol(text, nullptr, 10);
    return v < r.min ? r.min : v > r.max ? r.max : int(v);
}

inline int parseCurve(const char* text) {
    for (int i = 0; text && i < kCurveCount; i++)
        if (strcmp(text, kCurveKeys[i]) == 0) return i;
    return 0;
}

}  // namespace rlnx::stick
