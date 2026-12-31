// RL-NX (Stage187): fills and repairs config/settings.cfg at boot (GitHub issue 1). Most speed switches count as off when
// their row is missing, so an empty or older settings.cfg ran the slow paths, and the next menu change saved them all as 0.
// The renderer then filled Core 2, a disc read got no answer for 10 seconds and the game showed its disc error screen.
// Stage 188: the switches a player has no use for are part of the game now. The file only decides them while the Debug tab is
// shown (R2_DEBUG_MENU=1). Without it their lines are taken out of the file and the built-in values run.
//  - player rows (kPlayerRows): always from the file, a missing one gets its default;
//  - Debug tab shown: every row from the file, a missing one gets its default, and once (R2_SETTINGS_REPAIR=1 remembers it)
//    a speed switch saved as 0 goes back to 1.
// Plain text in, plain text out, so switch/tools/test_stage187.py runs it on the PC.
#pragma once
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace rlnx::settings_repair {

inline constexpr std::string_view kMarker = "R2_SETTINGS_REPAIR";
// what the file decides for everybody: the Game and Extras tabs, RESOLUTION and the switches for a bug report
inline constexpr std::string_view kPlayerRows[] = {
    "R2_DEBUG_MENU", "R2_FPS", "R2_INVERT_FLIGHT", "R2_RUMBLE", "R2_HD_TEXTURES", "R2_GAME_LOG", "R2_RESOLUTION",
    "R2_DOCKED_1080",  // RL-NX (Stage192)
    "R2_INVINCIBLE", "R2_INFINITE_LIVES", "R2_INFINITE_BOMBS", "R2_TECH_UPGRADES" /* RL-NX (Stage195) */, "R2_SKIP_LOGOS", "R2_SKIP_CUTSCENES",
    "R2_STATS", "R2_PROFILER", "R2_PERFLOG", "R2_GPU_TIMING", "R2_SETTINGS_REPAIR"};
inline bool playerRow(std::string_view key) {
    for (std::string_view p : kPlayerRows) if (p == key) return true;
    return false;
}
// the Stage 136-138 switches have no line in the default text; their code defaults are right
inline bool stage136Row(std::string_view key) {
    return key.starts_with("R2_136_") || key == "R2_137_PACK" || key == "R2_STAGE138";
}

struct Row { std::string key, value; };

inline std::string_view trim(std::string_view s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    return a == s.npos ? std::string_view{} : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// KEY=VALUE as loadOptions reads it; false for comments, empty lines and anything else
inline bool parse(std::string_view line, Row& out) {
    line = trim(line);
    const size_t eq = line.find('=');
    if (line.empty() || line[0] == '#' || eq == line.npos) return false;
    out = {std::string(trim(line.substr(0, eq))), std::string(trim(line.substr(eq + 1)))};
    return !out.key.empty();
}

template <class F> void eachLine(std::string_view text, F&& f) {
    while (!text.empty()) {
        const size_t n = text.find('\n');
        f(text.substr(0, n));
        if (n == text.npos) break;
        text.remove_prefix(n + 1);
    }
}

struct Result {
    std::string text;  // the file
    std::string run;   // the values of this run: the built-in ones, then the file
    int added = 0, raised = 0, removed = 0;
    bool changed = false, debug = false;
};

inline Result repair(std::string_view text, std::string_view defaults) {
    std::vector<Row> want;
    std::vector<bool> have;
    Row r;
    eachLine(defaults, [&](std::string_view l) { if (parse(l, r)) { want.push_back(r); have.push_back(false); } });
    Result out;
    bool done = false;
    eachLine(text, [&](std::string_view l) {
        if (!parse(l, r)) return;
        if (r.key == kMarker) done = r.value == "1";
        if (r.key == "R2_DEBUG_MENU") out.debug = !r.value.empty() && r.value[0] != '0';  // as envOn
    });

    eachLine(text, [&](std::string_view l) {
        if (parse(l, r)) {
            if (r.key == kMarker && !done) return;  // written below
            size_t i = 0;
            while (i < want.size() && want[i].key != r.key) i++;
            const bool known = i < want.size();
            if (known) have[i] = true;
            if (!out.debug && !playerRow(r.key) && (known || stage136Row(r.key))) {
                out.removed++;
                return;
            }
            if (known && !done && !playerRow(r.key) && want[i].value == "1" && atoi(r.value.c_str()) == 0) {
                out.text += r.key + "=1\n";
                out.raised++;
                return;
            }
        }
        out.text += l;  // as written
        out.text += '\n';
    });
    for (size_t i = 0; i < want.size(); i++) {
        const std::string line = want[i].key + "=" + want[i].value + "\n";
        if (!out.debug && !playerRow(want[i].key)) out.run += line;
        else if (!have[i] && want[i].key != kMarker) { out.text += line; out.added++; }
    }
    if (!done) out.text += std::string(kMarker) + "=1\n";
    out.changed = !done || out.added || out.raised || out.removed;
    if (!out.changed) out.text = text;
    if (!out.run.empty()) out.run += '\n';
    out.run += out.text;
    return out;
}

}  // namespace rlnx::settings_repair
