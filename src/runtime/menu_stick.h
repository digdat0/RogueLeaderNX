// RL-NX (Stage178): the left stick as up and down in the - menu. One push moves one row, as one press of the d-pad does.
// Plain C++, no other headers of ours: test_stage178.py checks it on the PC.
#pragma once

namespace rlnx::menu_stick {

inline constexpr int kPush = 20000;     // of 32767: this far counts as a push
inline constexpr int kRelease = 12000;  // back inside this the next push counts, so a stick held near kPush cannot repeat

// y as SDL gives it: negative is up. Returns -1 (up), 1 (down) or 0, from the last answer and where the stick is now.
inline int direction(int last, int y) {
    if (y <= -kPush) return -1;
    if (y >= kPush) return 1;
    if (last < 0 && y <= -kRelease) return -1;
    if (last > 0 && y >= kRelease) return 1;
    return 0;
}

}  // namespace rlnx::menu_stick
