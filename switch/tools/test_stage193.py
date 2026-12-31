"""RL-NX Stage 193: a read of the CP read pointer (the game saving its FIFO) reports the true pointer, and since Stage 197 it
does so without waiting for the worker; and the time base starts at the console's local time."""
from pathlib import Path
import datetime
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
ff = (root / "src/runtime/hw/gx_fifo.cpp").read_text(encoding="utf-8")
cpu = (root / "src/runtime/cpu.cpp").read_text(encoding="utf-8")
main = (root / "switch/src/main_switch.cpp").read_text(encoding="utf-8")
def cut(s, a, b):
    i = s.index(a)
    return s[i:s.index(b, i)]
read = cut(ff, "u16 gxCpRead(u32 off) {", "void gxCpWrite(u32 off, u16 v) {")
secs = cut(cpu, "s64 secondsOf(", "}  // namespace")
assert "TEMP193" not in ff and "TEMP197" not in ff
assert main.index("rt::eventsInit();") < main.index("rt::clockInit();") < main.index("rt::tableInit();")
days = [datetime.datetime(2000, 1, 1), datetime.datetime(2000, 2, 29, 23, 59, 59), datetime.datetime(2026, 12, 30, 12), datetime.datetime(2028, 3, 1, 6), datetime.datetime(2100, 3, 1)]
epoch = datetime.datetime(1970, 1, 1)
checks = "".join(f"    if (secondsOf({d.year},{d.month},{d.day},{d.hour},{d.minute},{d.second}) != {int((d - epoch).total_seconds())}ll) return 10;\n" for d in days)
code = r"""
#include <cstdint>
using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using u64 = uint64_t; using s64 = int64_t;
constexpr u16 CR_READ = 1;
struct { u8* cur = nullptr; u64 wrLocal = 0; } g_rlnxRawFast;
bool s_gpAsync = true, s_gpRaw = true, s_bpHit = false, lag = true;
u16 s_cpCr = 1, s_cpReg[64]{};
u32 s_cpRp = 0x1530960, s_cpWp = 0x1530960, s_cpBase = 0x1450000, s_cpEnd = 0x1550000;
bool behind = true; int drains = 0;   // the worker still owes the last 32 bytes
void drainWorker() { behind = false; ++drains; }
void (*s_gpDrainBridge)() = drainWorker; void (*s_syncHook)() = nullptr;
bool cpLagActive() { return lag; }
u32 cpLagRp() { return behind ? s_cpRp - 32 : s_cpRp; }
void cpLagPushPos(u32, u64) {} void payReadOff() {} void gxGpKick() {} void gxGpPoll() {}
bool cpOverflow() { return false; } bool cpUnderflow() { return false; }
""" + secs + read + r"""
int main() {
""" + checks + r"""
    if (gxCpRead(0x00) & 4) return 1;            // status: the worker is behind, and nothing waited
    gxCpRead(0x30); gxCpRead(0x34); gxCpRead(0x02);
    if (drains) return 2;
    const u32 lo = gxCpRead(0x38), hi = gxCpRead(0x3A);
    if ((hi << 16 | lo) != s_cpWp) return 3;     // saved 32 bytes early before Stage 193
    if (drains) return 4;                        // Stage 197: no wait, it is read once a frame
    if (gxCpRead(0x30) || gxCpRead(0x32)) return 5;  // the distance saved with it agrees with it
    if (gxCpRead(0x00) & 4) return 6;            // and the status still says the worker is behind
    lag = false;                                 // CP LAG off: every read waits
    return u32(gxCpRead(0x3A) << 16 | gxCpRead(0x38)) == s_cpWp && drains ? 0 : 7;
}
"""
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / "t.cpp"
    e = Path(d) / "t.exe"
    c.write_text(code, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O1", "-o", str(e), str(c)], check=True)
    r = subprocess.run([str(e)]).returncode
    assert r == 0, r
print("Stage 193: ok")
