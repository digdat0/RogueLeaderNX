# RL-NX (Stage182): resource_repair.h against a small made-up disc (always) and against every packed file of a GSWE64 image
# (py -3 switch/tools/test_stage182.py <game.iso>). Needs g++ and zlib on PATH (C:/msys64/ucrt64/bin). Nothing is written to the image.
from pathlib import Path
import struct, subprocess, sys, tempfile, zlib

root = Path(__file__).resolve().parents[2]
code = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;
constexpr u32 kGuestRamBase = 0x80000000, kGuestRamSize = 24u << 20, kVmStart = 0x7e000000;
static u8 g_ram[kGuestRamSize]; static u8* g_vmRead[8192];
static bool isVm(u32 a) { return a - kVmStart < 0x2000000; }
static u32 ld32be(const u8* p) { u32 x; memcpy(&x, p, 4); return __builtin_bswap32(x); }
static void put(u32 a, u32 v) { v = __builtin_bswap32(v); memcpy(g_ram + (a - kGuestRamBase), &v, 4); }
static u32 s_faults = 0; static u32 rd32(u32) { ++s_faults; return 0; }
struct Ctx { u32 r[32]{}, lr = 0; };
template <class... T> void logf(const char*, const char*, T...) {}
static FILE* iso; static u64 s_flip = 0; static u32 s_reads = 0, s_failAt = 0;
static bool discRead(u64 off, void* d, u32 n) {
    if (s_failAt && ++s_reads >= s_failAt) return false;
    if (_fseeki64(iso, (long long)off, SEEK_SET) || fread(d, 1, n, iso) != n) return false;
    if (s_flip && s_flip >= off && s_flip < off + n) static_cast<u8*>(d)[s_flip - off] ^= 0x10;
    return true;
}
#include "resource_repair.h"
using namespace rt;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d %s: %s\n", __LINE__, #x, now.c_str()); exit(1); } } while (0)
static std::string now;
int main(int, char** v) {
    iso = fopen(v[1], "rb"); if (!iso) return 2;
    FILE* list = fopen(v[2], "r"); char nm[80]; unsigned long long at; unsigned packed, size, sum; int files = 0;
    constexpr u32 sp = 0x800A2000, h = 0x80010000, info = h + 64, dest = 0x80200000;
    std::vector<u8> good; u8* const out = g_ram + (dest - kGuestRamBase);
    while (fscanf(list, "%79s %llu %u %u %u", nm, &at, &packed, &size, &sum) == 5) {
        now = nm; Ctx c; c.r[1] = sp; c.r[3] = sp + 0x6C; c.lr = 0x7FC23788; c.r[26] = info; c.r[28] = h;
        put(sp, sp + 0x880); put(sp + 0x884, 0x7FD5B4E0); put(sp + 8, 0x7FDDDCD8);
        put(h + 8, info); put(h + 12, dest); put(info + 32, size); put(info + 36, packed); put(info + 40, sum);
        const auto progress = [&](u32 n) { put(sp + 0x8A0, dest + n); put(sp + 0x8A4, size - n); put(sp + 0x8A8, n); };
        const auto is = [&](const char* want) { return !strncmp(repairResource182(c, now), want, strlen(want)); };
        CHECK(RepairDisc182::find(now, packed) == at);                 // the right file, although several share a length
        // nothing unpacked at all, guard bytes on both sides
        memset(out - 64, 0xA5, size + 128); progress(0);
        CHECK(is("REPAIRED")); CHECK(adler32(1, out, size) == sum);
        for (u32 i = 0; i < 64; i++) CHECK(out[-1 - int(i)] == 0xA5 && out[size + i] == 0xA5);
        CHECK(is("nothing to repair"));
        // one page, then single bytes at both ends, with the whole file unpacked
        good.assign(out, out + size); progress(size);
        const u32 pg = size > 8192 ? (size / 2) & ~4095u : 0, n = size - pg < 4096 ? size - pg : 4096;
        for (u32 i = 0; i < n; i++) out[pg + i] ^= 0x5A;
        CHECK(is("REPAIRED")); CHECK(!memcmp(out, good.data(), size));
        out[0] ^= 1; out[size - 1] ^= 1; c.lr = 0x7FC237A0;
        CHECK(is("REPAIRED")); CHECK(!memcmp(out, good.data(), size)); c.lr = 0x7FC23788;
        if (files < 12) {                                              // every refusal leaves memory alone
            out[size / 2] ^= 0x80; good.assign(out, out + size);
            const auto refused = [&] { return is("not done") && !memcmp(out, good.data(), size); };
            for (u32 a : {sp, sp + 8, sp + 0x884, h + 8, h + 12, info + 32, info + 36, sp + 0x8A0, sp + 0x8A4, sp + 0x8A8}) {
                const u32 x = ld32be(g_ram + (a - kGuestRamBase)); put(a, ~x); CHECK(refused()); put(a, x);
            }
            put(info + 32, size + 1); progress(size); put(sp + 0x8A4, 1); CHECK(refused()); put(info + 32, size); progress(size);
            c.lr = 0; CHECK(refused()); c.lr = 0x7FC23788;
            s_flip = at + packed / 2; if (packed > 64) CHECK(refused());  // (in a tiny file that bit is unused padding)
            s_flip = at + packed - 3; CHECK(refused()); s_flip = 0;  // a damaged disc copy
            for (u32 k = 1; k < 5; k++) { s_reads = 0; s_failAt = k; CHECK(refused()); } s_failAt = 0;
            now = std::string(nm) + "x"; CHECK(refused()); now = std::string(nm).substr(0, strlen(nm) - 1); CHECK(refused());
            now = ""; CHECK(refused()); now = nm;
            CHECK(is("REPAIRED")); CHECK(adler32(1, out, size) == sum);
        }
        ++files;
    }
    printf("ok %d\n", files); return 0;
}
"""

def listing(f):
    """(name, disc offset, packed, unpacked, adler) of every packed file, read independently of the C++ code."""
    def rd(o, n): f.seek(o); return f.read(n)
    fo, fs = struct.unpack(">II", rd(0x424, 8)); fst = rd(fo, fs); n = struct.unpack(">I", fst[8:12])[0]; F = {}
    for i in range(1, n):
        a, o, s = struct.unpack(">III", fst[i * 12:i * 12 + 12])
        if a >> 24 == 0:
            p = n * 12 + (a & 0xFFFFFF); F[fst[p:fst.index(b"\0", p)].decode()] = (o, s)
    out = []
    for k in F:
        if not k.endswith(".dir"): continue
        base = F[k[:-4] + ".dat"][0]
        for l in rd(*F[k]).decode("latin1").split("\r\n")[1:]:
            p = l.split("\t")
            if len(p) != 4 or int(p[2]) & 128 or not int(p[1]): continue
            off, ln = base + int(p[0][64:]), int(p[1]); raw = rd(off, ln)
            if raw[0] != 0x78 or (raw[0] * 256 + raw[1]) % 31: continue
            u = zlib.decompress(raw); out.append((p[0][:64].strip(), off, ln, len(u), zlib.adler32(u)))
    return out

def made_up(path):
    """A disc with two archives; files of equal length, names that start alike, one that does not shrink."""
    import random
    r = random.Random(182); ent = lambda n, o, l, a: f"{n:<64}{o}\t{l}\t{a}\t1"
    img = bytearray(0x3000); names = b""; fst = []
    def add(name, data):
        nonlocal names
        while len(img) % 32: img.append(0)
        fst.append(struct.pack(">III", len(names), len(img), len(data))); names += name.encode() + b"\0"; img.extend(data)
    for a in range(2):
        dat = bytearray(); lines = ["resname".ljust(64) + "offset\tlength\tattrib\tdepth", ent(f"p{a}", 32, 0, 128)]
        for i, size in enumerate((2, 5000, 65536, 300001, 300001)):
            data = bytes(r.randrange(256) for _ in range(size)) if i == 3 else bytes((j * j >> 7) & 255 for j in range(size))
            z = zlib.compress(data, 6)
            while len(dat) % 32: dat.append(0)
            for nm in ((f"p{a}/0{i}",) if i else (f"p{a}/00", f"p{a}/00c0")): lines.append(ent(nm, len(dat), len(z), 0));
            dat += z
        add(f"pack{a}.dat", bytes(dat)); add(f"pack{a}.dir", ("\r\n".join(lines) + "\r\n").encode())
    table = struct.pack(">III", 1 << 24, 0, len(fst) + 1) + b"".join(fst) + names
    struct.pack_into(">II", img, 0x424, 0x440, len(table)); img[0x440:0x440 + len(table)] = table
    path.write_bytes(img)

with tempfile.TemporaryDirectory() as d:
    d = Path(d); (d / "t.cpp").write_text(code)
    (d / "resource_repair.h").write_bytes((root / "src/runtime/resource_repair.h").read_bytes())
    subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "t.cpp", "-lz", "-o", "t.exe"], cwd=d, check=True)
    made_up(d / "small.iso")
    for iso in [d / "small.iso"] + [Path(a) for a in sys.argv[1:2]]:
        with open(iso, "rb") as f: files = listing(f)
        (d / "list.txt").write_text("".join("%s %d %d %d %d\n" % x for x in files))
        r = subprocess.run([str(d / "t.exe"), str(iso), str(d / "list.txt")], capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == f"ok {len(files)}", r.stdout + r.stderr
        print(iso.name, "files repaired:", len(files))

rt = lambda p: (root / p).read_text(encoding="utf-8")
os_ = rt("src/runtime/hle_os.cpp")
assert "repairResource182(c,name)" in os_ and "l07/00 does not match" not in os_
prof = rt("switch/src/prof_switch.cpp"); loop = prof[prof.index("void sampler_main(void*)"):]
assert loop.index("g_rlLoadTick") < loop.index("svcSetThreadActivity")          # the loading test comes before any pause
assert "RL_NX_PCTEST" in rt("src/runtime/hw/hw.cpp").split('getenv("R2_DISC_FLIP")')[0][-400:]  # damage switch: PC test program only
print("PASS: Stage 182 resource repair")
