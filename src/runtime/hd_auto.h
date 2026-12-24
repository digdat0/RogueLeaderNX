// RL-NX (Stage179): HD TEXTURES switches itself on the first time a start finds a texture pack in mods/hd (user request).
// A new settings.cfg says R2_HD_TEXTURES=0, and players copied a pack and saw no change. Done once: R2_HD_AUTO=1 in
// settings.cfg says so, and the player's own choice in the - menu counts from then on.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

namespace rlnx::hd_auto {

// The names Aurora's parse_replacement_filename (extern/aurora/lib/gfx/texture_replacement.cpp) takes:
// tex1_<w>x<h>[_m]_<hash or $>[_<palette hash or $>]_<format>[_arb].dds or .png
inline bool packFile(std::string_view name) {
    const size_t dot = name.rfind('.');
    if (dot == name.npos || name.size() - dot != 4) return false;
    const std::string ext(name.substr(dot));
    if (strcasecmp(ext.c_str(), ".dds") != 0 && strcasecmp(ext.c_str(), ".png") != 0) return false;
    std::string_view rest = name.substr(0, dot), part[6];
    int n = 0;
    for (bool more = true; more;) {
        if (n == 6) return false;
        const size_t at = rest.find('_');
        more = at != rest.npos;
        part[n++] = rest.substr(0, at);
        if (more) rest.remove_prefix(at + 1);
    }
    const auto all = [](std::string_view s, const char* set, size_t most) {
        return !s.empty() && s.size() <= most && s.find_first_not_of(set) == s.npos;
    };
    const auto number = [&](std::string_view s) { return all(s, "0123456789", 9); };
    const auto hash = [&](std::string_view s) { return s == "$" || all(s, "0123456789abcdefABCDEF", 16); };
    if (n < 4 || part[0] != "tex1") return false;
    const size_t x = part[1].find('x');
    if (x == part[1].npos || !number(part[1].substr(0, x)) || !number(part[1].substr(x + 1))) return false;
    int first = part[2] == "m" ? 3 : 2, last = n - 1;
    if (part[last] == "arb") last--;
    const int hashes = last - first;
    if (hashes < 1 || hashes > 2 || !number(part[last])) return false;
    for (int i = first; i < last; i++)
        if (!hash(part[i])) return false;
    return true;
}

// Stops at the first usable file: a pack is found at once, and the empty folder every install has costs one look.
inline bool packIn(const std::string& dir, int depth = 0) {
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    bool found = false;
    while (const dirent* e = found ? nullptr : readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string path = dir + "/" + e->d_name;
        struct stat st;
        if (stat(path.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) found = depth < 8 && packIn(path, depth + 1);
        else found = st.st_size > 0 && packFile(e->d_name);
    }
    closedir(d);
    return found;
}

// After the settings are in the environment and before the - menu reads its rows from the same file, where the last
// line of a name counts. The marker is also written when HD is already on: a player who then turns it off keeps it off.
inline bool apply(const char* packDir, const char* settings) {
    if (const char* done = getenv("R2_HD_AUTO"); done && *done == '1') return false;
    if (!packIn(packDir)) return false;
    FILE* f = fopen(settings, "a");
    if (!f) return false;
    const bool written = fputs("\nR2_HD_TEXTURES=1\nR2_HD_AUTO=1\n", f) >= 0;
    return (fclose(f) == 0) && written;
}

}  // namespace rlnx::hd_auto
