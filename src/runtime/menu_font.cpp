// RL-NX (Stage202): copies the game's fonts out of its memory for the - menu, so that the menu is written like the game's own and no font
// has to be shipped. The game loads them from the player's disc (Text.cpp, Font.cpp of the decompilation): gText 0x7FE1CB00 has a list of
// eight loaded fonts at +0x18 (pointer, users); a font has its name at +0, its glyph list at +0x40, its picture (a GXTexObj) at +0x44.
// Reads only; nothing in the game changes.
#include "menu_font.h"

#include <cstdio>
#include <cstring>

#include "runtime.h"

namespace rlnx::menu_font {
using rt::s16, rt::s32, rt::s8, rt::u16, rt::u32, rt::u64, rt::u8;

Font g_fonts[kFonts];

namespace {

bool inRam(u32 a, u32 size) { return a >= 0x80000000u && a < 0x81800000u && size <= 0x81800000u - a; }

// The data of a font, from the game's memory or from the disc (the same bytes, big-endian).
struct Bytes {
    std::vector<u8> d;
    u32 u8At(size_t o) const { return d[o]; }
    u32 u16At(size_t o) const { return u32(d[o]) << 8 | d[o + 1]; }
    u32 u32At(size_t o) const { return u16At(o) << 16 | u16At(o + 2); }
};

// Bytes the picture takes, 0 for a format no font of the game has. The chip stores it in blocks: I4 8x8, I8 and IA4 8x4, IA8 4x4.
u32 pictureBytes(int w, int h, int format) {
    const int bw = format == 3 ? 4 : 8, bh = format == 0 ? 8 : 4;
    return format < 0 || format > 3 ? 0 : u32((w + bw - 1) / bw) * u32((h + bh - 1) / bh) * 32;
}

// The picture as coverage
void decode(Font& f, const u8* p, int format) {
    const int w = f.width, h = f.height, bw = format == 3 ? 4 : 8, bh = format == 0 ? 8 : 4;
    f.cover.assign(size_t(w) * size_t(h), 0);
    for (int by = 0; by < h; by += bh)
        for (int bx = 0; bx < w; bx += bw, p += 32)
            for (int i = 0; i < bw * bh; i++) {
                const int x = bx + i % bw, y = by + i / bw;
                if (x >= w || y >= h) continue;
                u32 v = 0;
                if (format == 0) v = (p[i / 2] >> (i & 1 ? 0 : 4) & 15) * 17;
                else if (format == 1) v = p[i];
                else if (format == 2) v = (p[i] >> 4) * 17;  // alpha in the upper half
                else v = p[i * 2];                           // alpha first
                f.cover[size_t(y) * size_t(w) + size_t(x)] = uint8_t(v);
            }
}

// info: line height +0, number of letters +4 and of pairs +6, from +0x40 the letters (16 bytes each), then the pairs (8 each)
bool read(Font& f, const Bytes& info, const Bytes& picture, size_t pixels, int format, const char* from) {
    const u32 count = info.d.size() >= 0x40 ? info.u16At(4) : 0, numPairs = count ? info.u16At(6) : 0, bytes = pictureBytes(f.width, f.height, format);
    f.lineHeight = count ? int(info.u32At(0)) : 0;
    if (!count || info.d.size() < 0x40 + size_t(count) * 16 + size_t(numPairs) * 8 || f.lineHeight <= 0 || f.lineHeight > 200 || !bytes || picture.d.size() < pixels + bytes) {
        rt::logf("menu", "font: cannot use it (%s, %dx%d format %d, %u glyphs, line %d)", from, f.width, f.height, format, count, f.lineHeight);
        return false;
    }
    decode(f, picture.d.data() + pixels, format);
    int have = 0;
    for (u32 i = 0; i < count; i++) {
        const u32 g = 0x40 + i * 16, code = info.u16At(g + 12);
        if (code >= 128) continue;
        const int l = s16(info.u16At(g)), t = s16(info.u16At(g + 2)), r = s16(info.u16At(g + 4)), b = s16(info.u16At(g + 6));
        if (l < 0 || t < 0 || r > f.width || b > f.height || r < l || b < t) continue;
        f.glyphs[code] = {s16(l), s16(t), s16(r - l), s16(b - t), s8(info.u8At(g + 8)), s8(info.u8At(g + 9)), s8(info.u8At(g + 11)), u8(info.u8At(g + 10)), true};
        have++;
    }
    f.pairs.clear();
    for (u32 i = 0; i < numPairs; i++) {
        const u32 p = 0x40 + count * 16 + i * 8, a = info.u16At(p), b = info.u16At(p + 2);
        if (a < 128 && b < 128) f.pairs.push_back({u8(a), u8(b), s8(s32(info.u32At(p + 4)))});
    }
    rt::logf("menu", "font: %dx%d format %d, %d glyphs, %zu pairs, line %d, from %s", f.width, f.height, format, have, f.pairs.size(), f.lineHeight, from);
    return true;
}

bool copy(Font& f, u32 font) {
    const u32 info = rt::rd32(font + 0x40), texture = rt::rd32(font + 0x44);
    if (!inRam(info, 0x40) || !inRam(texture, 0x20)) return false;
    const u32 image0 = rt::rd32(texture + 8), image3 = rt::rd32(texture + 12);
    f.width = int(image0 & 0x3FF) + 1;
    f.height = int(image0 >> 10 & 0x3FF) + 1;
    const int format = int(image0 >> 20 & 15);
    const u32 pixels = 0x80000000u | (image3 & 0x1FFFFF) << 5;
    const u32 size = 0x40 + rt::rd16(info + 4) * 16 + rt::rd16(info + 6) * 8, bytes = pictureBytes(f.width, f.height, format);
    Bytes i, p;
    if (inRam(info, size)) for (u32 k = 0; k < size; k++) i.d.push_back(rt::rd8(info + k));
    if (bytes && inRam(pixels, bytes)) for (u32 k = 0; k < bytes; k++) p.d.push_back(rt::rd8(pixels + k));
    return read(f, i, p, 0, format, "memory");
}

constexpr const char* kNames[kFonts] = {"FranklinGotCdITC_24_400_N", "FranklinGothicNo2_24_400_N"};

bool fromDisc(Bytes& b, u64 at, u32 size) {
    b.d.resize(size);
    return rt::discRead(at, b.d.data(), size);
}

}  // namespace

// RL-NX (Stage204): the loading screen is up before the game runs. The disc keeps the fonts as they are in memory: data.dir is a list in
// plain text (name, offset in data.dat, size, ...), <font>/info and <font>/map (32 bytes: width, height, ...; then the picture, I4, with its
// smaller copies). Anything that does not fit: false, and the loading screen has the pixel font.
bool loadFromDisc() {
    Bytes head, fst, dir;
    if (!fromDisc(head, 0x424, 8)) return false;
    const u64 table = head.u32At(0);
    const u32 tableSize = head.u32At(4);
    if (tableSize < 24 || tableSize > 0x100000 || !fromDisc(fst, table, tableSize)) return false;
    const u32 files = fst.u32At(8);
    if (files < 2 || files > tableSize / 12) return false;
    u64 data = 0, list = 0;
    u32 listSize = 0;
    fst.d.push_back(0);
    for (u32 i = 1; i < files; i++) {
        const u32 name = files * 12 + (fst.u32At(i * 12) & 0xFFFFFF);
        if (fst.d[i * 12] != 0 || name >= tableSize) continue;
        const char* n = reinterpret_cast<const char*>(&fst.d[name]);
        if (strcmp(n, "data.dat") == 0) data = fst.u32At(i * 12 + 4);
        if (strcmp(n, "data.dir") == 0) list = fst.u32At(i * 12 + 4), listSize = fst.u32At(i * 12 + 8);
    }
    if (!data || !list || listSize > 0x100000 || !fromDisc(dir, list, listSize)) return false;
    dir.d.push_back(0);
    const auto part = [&](const char* font, const char* what, Bytes& out) {
        char name[64];
        snprintf(name, sizeof name, "\nfonts/%s/%s ", font, what);
        const char* l = strstr(reinterpret_cast<const char*>(dir.d.data()), name);
        unsigned at = 0, size = 0;
        return l && sscanf(l + strlen(name), "%u %u", &at, &size) == 2 && size >= 64 && size <= 0x100000 && fromDisc(out, data + at, size);
    };
    bool all = true;
    for (int k = 0; k < kFonts; k++) {
        Font& f = g_fonts[k];
        Bytes info, map;
        bool ok = part(kNames[k], "info", info) && part(kNames[k], "map", map);
        if (ok) {
            f.width = int(map.u16At(0)), f.height = int(map.u16At(2));
            const size_t i4 = size_t(f.width) * size_t(f.height) / 2;
            ok = f.width >= 8 && f.width <= 1024 && f.height >= 8 && f.height <= 1024 && map.d.size() >= 32 + i4 && map.d.size() <= 32 + i4 * 3 / 2 && read(f, info, map, 32, 0, "the disc");
        }
        if (ok) f.ready.store(true, std::memory_order_release);
        else all = false;
    }
    if (!all) rt::logf("menu", "font: not read from the disc, taken from the game's memory later");
    return all;
}

void capture() {
    static int tries[kFonts] = {};
    for (int k = 0; k < kFonts; k++) {
        if (g_fonts[k].ready.load(std::memory_order_relaxed) || tries[k] >= 5) continue;
        for (u32 i = 0; i < 8; i++) {
            const u32 font = rt::rd32(0x7FE1CB18u + i * 8);
            if (!inRam(font, 0x594)) continue;
            char name[40] = {};
            for (u32 j = 0; j < sizeof name - 1 && (name[j] = char(rt::rd8(font + j))) != 0; j++) {}
            if (strcmp(name, kNames[k]) != 0) continue;
            if (copy(g_fonts[k], font)) g_fonts[k].ready.store(true, std::memory_order_release);
            else tries[k]++;
            break;
        }
    }
}

}  // namespace rlnx::menu_font
