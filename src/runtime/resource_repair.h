// RL-NX (Stage182): repair a packed file that the game's loader (7FD5B1BC) unpacked wrongly.
// The loader compares the unpacked bytes with a checksum, prints "ERROR: Checksum for resource <name> does not match !" and
// then uses the damaged bytes anyway: black screen with sound (LOGS 12242026-081752, l21/00). Stage 143 repaired l07/00
// only; this covers every packed file. Called from that report, while the loader still owns the output and before it turns
// the file's offsets into pointers (7FD5B4E0).
//
// The file is found by its full name in the disc's own .dir lists and must also have the packed and unpacked size the game
// expects. It is unpacked twice in small pieces, so no large buffer is needed: once to prove that the disc copy is whole
// (size, zlib's end mark and zlib's own check value), then once more to compare it with memory byte by byte and correct
// what differs. When any check fails nothing is written and the game goes on as before.
#pragma once
#include <memory>
#include <new>
#include <string>
#include <zlib.h>

namespace rt {
struct RepairDisc182 {
    static u32 be(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }

    // The disc offset of the packed file `name` (listed length `packed`), or 0. A .dir line is: the name padded to 64
    // characters and the offset, then length, attribute (128 = folder) and depth, separated by tabs.
    static u64 inList(const std::string& dir, const std::string& name, u32 packed, u64 dat, u32 datLen) {
        for (size_t at = 0; at < dir.size();) {
            size_t end = dir.find('\n', at);
            if (end == std::string::npos) end = dir.size();
            const std::string line = dir.substr(at, end - at);
            at = end + 1;
            if (line.size() < 66 || line.compare(0, name.size(), name) != 0) continue;
            if (line.find_first_not_of(' ', name.size()) < 64) continue;  // a longer name
            unsigned off = 0, len = 0, attr = 0;
            if (sscanf(line.c_str() + 64, "%u\t%u\t%u", &off, &len, &attr) != 3) continue;
            if ((attr & 128) || len != packed || off > datLen || len > datLen - off) continue;
            return dat + off;
        }
        return 0;
    }

    // Looks through every <x>.dir / <x>.dat pair in the root of the disc.
    static u64 find(const std::string& name, u32 packed) {
        u8 h[8];
        if (name.empty() || name.size() > 63 || !discRead(0x424, h, 8)) return 0;
        const u32 fstOff = be(h), fstLen = be(h + 4);
        if (fstLen < 12 || fstLen > 0x100000) return 0;
        std::string fst(fstLen, '\0');
        if (!discRead(fstOff, fst.data(), fstLen)) return 0;
        const u8* f = reinterpret_cast<const u8*>(fst.data());
        const u32 n = be(f + 8);
        if (!n || n > fstLen / 12) return 0;
        const auto fileName = [&](u32 i) {
            const size_t at = size_t(n) * 12 + (be(f + i * 12) & 0xFFFFFF);
            return at < fst.size() ? std::string(fst.c_str() + at) : std::string();
        };
        for (u32 i = 1; i < n; i++) {
            const std::string d = fileName(i);
            if (f[i * 12] || d.size() < 5 || d.compare(d.size() - 4, 4, ".dir") != 0) continue;
            const u32 dirLen = be(f + i * 12 + 8);
            if (dirLen > 0x100000) continue;
            for (u32 j = 1; j < n; j++) {
                if (f[j * 12] || fileName(j) != d.substr(0, d.size() - 4) + ".dat") continue;
                std::string dir(dirLen, '\0');
                if (!discRead(be(f + i * 12 + 4), dir.data(), dirLen)) return 0;
                if (const u64 at = inList(dir, name, packed, be(f + j * 12 + 4), be(f + j * 12 + 8))) return at;
            }
        }
        return 0;
    }

    static constexpr u32 kPiece = 0x10000;
    // Unpacks the file at `at` piece by piece into sink(offset, bytes, length). True when the whole file came out right.
    template <class Sink>
    static bool unpack(u64 at, u32 packed, u32 size, u8* buf, Sink sink) {  // buf: 2 * kPiece bytes
        z_stream z{};
        if (inflateInit(&z) != Z_OK) return false;
        u32 in = 0, out = 0;
        int rc = Z_OK;
        while (rc == Z_OK && in < packed) {
            const u32 n = packed - in < kPiece ? packed - in : kPiece;
            if (!discRead(at + in, buf, n)) break;
            in += n;
            z.next_in = buf;
            z.avail_in = n;
            do {
                z.next_out = buf + kPiece;
                z.avail_out = kPiece;
                rc = inflate(&z, Z_NO_FLUSH);
                const u32 got = kPiece - z.avail_out;
                if (got > size - out) rc = Z_DATA_ERROR;
                else sink(out, buf + kPiece, got), out += got;
            } while (rc == Z_OK && z.avail_out == 0);
            if (rc == Z_BUF_ERROR) rc = Z_OK;  // this piece is used up, the next one goes on
        }
        inflateEnd(&z);
        return rc == Z_STREAM_END && out == size;  // Z_STREAM_END: zlib compared its own check value too
    }
};

inline const char* repairResource182(const Ctx& c, const std::string& name) {
    const u32 sp = c.r[1], info = c.r[26], handle = c.r[28];
    const auto ram = [](u32 a, u32 n) { return n <= kGuestRamSize && a - kGuestRamBase <= kGuestRamSize - n; };
    // The game keeps the file's descriptor in paged memory and reads it again right after this report, so a page that is
    // not present may be paged in here as well (guestFormat has just read the file's name the same way).
    const auto word = [&](u32 a) -> u32 {
        if (a & 3) return 0;
        if (ram(a, 4)) return ld32be(g_ram + (a - kGuestRamBase));
        if (!isVm(a)) return 0;
        if (const u8* p = g_vmRead[(a - kVmStart) >> 12]) return ld32be(p + (a & 4095));
        return rd32(a);
    };
    // 7FC236E8 saves LR at caller SP+4 and formats into SP+6C (0x880-byte frame).
    if ((c.lr != 0x7FC23788 && c.lr != 0x7FC237A0) || c.r[3] != sp + 0x6C || !ram(sp, 0x900) || word(sp) != sp + 0x880 ||
        word(sp + 0x884) != 0x7FD5B4E0 || word(sp + 8) != 0x7FDDDCD8)
        return "not done: another report";
    if ((!ram(info, 44) && !isVm(info)) || (!ram(handle, 16) && !isVm(handle)) || word(handle + 8) != info)
        return "not done: unexpected descriptor";
    const u32 size = word(info + 32), packed = word(info + 36), sum = word(info + 40);
    const u32 dest = word(handle + 12), produced = word(sp + 0x880 + 0x28);
    logf("resource", "%s: packed %u, unpacked %u at %08X, the game got %u bytes, check value %08X instead of %08X",
         name.c_str(), packed, size, dest, produced, c.r[24], sum);
    // The output must agree with the loader's own z_stream, also when the unpacking stopped early, and must not cover
    // the loader's stack or descriptors.
    if (!size || !packed || !ram(dest, size) || dest < 0x800A0000 || (dest & 31) || produced > size ||
        word(sp + 0x8A0) != dest + produced || word(sp + 0x8A4) != size - produced ||
        (dest < sp + 0x900 && dest + size > sp) || (dest < info + 44 && dest + size > info) ||
        (dest < handle + 16 && dest + size > handle))
        return "not done: unexpected destination";
    const u64 at = RepairDisc182::find(name, packed);
    if (!at) return "not done: file not found on the disc";
    std::unique_ptr<u8[]> buf(new (std::nothrow) u8[2 * RepairDisc182::kPiece]);
    if (!buf) return "not done: no memory";
    if (!RepairDisc182::unpack(at, packed, size, buf.get(), [](u32, const u8*, u32) {}))
        return "not done: the disc copy did not pass its check";
    u8* const out = g_ram + (dest - kGuestRamBase);
    u32 bad = 0, first = 0, last = 0;
    const bool whole = RepairDisc182::unpack(at, packed, size, buf.get(), [&](u32 o, const u8* p, u32 n) {
        if (!memcmp(out + o, p, n)) return;
        for (u32 i = 0; i < n; i++)
            if (out[o + i] != p[i]) {
                if (!bad++) first = o + i;
                last = o + i;
            }
        memcpy(out + o, p, n);
    });
    // where the damage was: one page, one run or everything after a point tells the causes apart
    logf("resource", "%s: %u bytes were wrong, first at %u, last at %u", name.c_str(), bad, first, last);
    if (!whole) return "FAILED: the second read of the disc differed from the first";
    return bad ? "REPAIRED from the disc" : "nothing to repair (the check value was wrong, not the file)";
}
}  // namespace rt
