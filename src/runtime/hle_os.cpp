// OS-level hooks: the game's debug output and halts.
#include <cstdio>
#include <cstring>
#include <string>

#include "runtime.h"
#ifdef __SWITCH__
#include "resource_repair.h"  // RL-NX (Stage182)
#endif

namespace rt {

namespace {
// printf-style formatting of a guest call: integers from r4 (or r3 with fmtReg=3) onward,
// then the stack's parameter area; doubles from f1 onward (PowerPC EABI varargs).
std::string guestFormat(Ctx& c, u32 fmtAddr, u32 firstReg) {
    std::string out;
    u32 gpr = firstReg, fpr = 1, stackArg = c.r[1] + 8;
    auto nextInt = [&]() -> u32 {
        if (gpr <= 10) return c.r[gpr++];
        const u32 v = rd32(stackArg);
        stackArg += 4;
        return v;
    };
    auto nextDouble = [&]() -> double {
        if (fpr <= 8) return c.f[fpr++];
        stackArg = (stackArg + 7) & ~7u;
        const double v = bdbl(rd64(stackArg));
        stackArg += 8;
        return v;
    };
    for (u32 p = fmtAddr; out.size() < 4096; p++) {
        const char ch = char(rd8(p));
        if (!ch) break;
        if (ch != '%') {
            out += ch;
            continue;
        }
        std::string spec = "%";
        char t;
        for (;;) {
            t = char(rd8(++p));
            if (!t) return out;
            if (t == '*') {
                spec += std::to_string(s32(nextInt()));
                continue;
            }
            if (strchr("-+ #0123456789.", t)) {
                spec += t;
                continue;
            }
            if (t == 'h' || t == 'l' || t == 'L' || t == 'z' || t == 'j' || t == 't') continue;  // ints are 32-bit
            break;
        }
        char buf[512];
        switch (t) {
        case '%': out += '%'; continue;
        case 'd': case 'i': spec += 'd'; snprintf(buf, sizeof buf, spec.c_str(), s32(nextInt())); break;
        case 'u': case 'x': case 'X': case 'o': spec += t; snprintf(buf, sizeof buf, spec.c_str(), nextInt()); break;
        case 'c': spec += 'c'; snprintf(buf, sizeof buf, spec.c_str(), int(nextInt() & 0xFF)); break;
        case 'p': snprintf(buf, sizeof buf, "0x%08X", nextInt()); break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            spec += t;
            snprintf(buf, sizeof buf, spec.c_str(), nextDouble());
            break;
        case 's': {
            const u32 s = nextInt();
            std::string str;
            if (!s) str = "(null)";
            else
                for (u32 q = s; str.size() < 1024; q++) {
                    const char k = char(rd8(q));
                    if (!k) break;
                    str += k;
                }
            spec += 's';
            snprintf(buf, sizeof buf, spec.c_str(), str.c_str());
            break;
        }
        default: snprintf(buf, sizeof buf, "%%%c", t); break;
        }
        out += buf;
    }
    return out;
}

void report(const std::string& text) {
    std::string t = text;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    if (!t.empty()) logf("game", "%s", t.c_str());
}
}  // namespace

void hle_OSReport(Ctx& c) {
    const auto text=guestFormat(c, c.r[3], 4);
    report(text);
#ifdef __SWITCH__
    const bool failed=text.find("ERROR: Checksum for resource ")!=std::string::npos;
    if (failed)
        logf("resource", "lr=%08X sp=%08X fmt=%08X arg=%08X r5=%08X r6=%08X %s",
             c.lr,c.r[1],c.r[3],c.r[4],c.r[5],c.r[6],guestBacktrace().c_str());
    if (failed || text.find("--------- shared data loaded ")!=std::string::npos)
        vmResourceCheck(failed);
    if (failed) {  // RL-NX (Stage182): every packed file, not only l07/00
        const size_t a=text.find("resource ")+9, b=text.find(" does not match",a);
        const std::string name=b==std::string::npos ? std::string() : text.substr(a,b-a);
        logf("resource","%s: %s",name.c_str(),repairResource182(c,name));
    }
#endif
}

void hle_OSPanic(Ctx& c) {
    // OSPanic(file, line, fmt, ...)
    std::string file;
    for (u32 q = c.r[3]; q && file.size() < 256; q++) {
        const char k = char(rd8(q));
        if (!k) break;
        file += k;
    }
    fatal("the game panicked at %s:%u: %s", file.c_str(), c.r[4], guestFormat(c, c.r[5], 6).c_str());
}

void hle_PPCHalt(Ctx& c) { fatal("the game halted (PPCHalt, called from %08X)", c.lr); }

}  // namespace rt
