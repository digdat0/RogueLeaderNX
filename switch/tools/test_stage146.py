"""RL-NX Stage 146. Check hardware menu coverage and the production copy shortcuts."""
from pathlib import Path
import re
import subprocess
import tempfile

menu = Path("switch/src/menu_switch.cpp").read_text(encoding="utf8")
shader = Path("extern/aurora/lib/gx/shader_info.cpp").read_text(encoding="utf8")


def rows(start):
    body = menu.split(start, 1)[1].split("};", 1)[0]
    return re.findall(r"\bk[A-Z]\w*", re.sub(r"//.*", "", body))


game = rows("int kGameRows[] = {")
debug = rows("int kDebugRows[] = {")
assert game == ["kFrameRate", "kInvertFlight", "kRumble", "kHdTextures", "kGameLog", "kUpdate"]
assert debug[:2] == ["kPerfLog", "kProfiler"]
assert debug[-2:] == ["kInputRecord", "kInputReplay"]
assert len(set(game + debug)) == len(game + debug)
assert set(game + debug) == set(rows("enum Row {")) - {"kRowCount"}


def extract(start, end):
    i = shader.index(start)
    return shader[i:shader.index(end, i)]


code = r"""
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <random>
using Bytes = std::array<uint8_t,48>;
int main() {
    std::mt19937 rng(146);
    for (int n=0;n<100000;++n) {
      bool compare = rng()%2;
      bool changed = false, expected = false;
""" + extract("    auto update = [&](auto& dst", "    static u64 s_posBlockGen") + r"""
      for (int i=0;i<5;++i) {
        Bytes dst{}, src{};
        if (rng()%4==0) src[rng()%48]=128;
        expected |= !compare || dst!=src;
        update(dst,src);
        assert(changed==expected && dst==src);
      }
      struct Owner { uint8_t header[96]; } ownerBlock{}, reference{};
      struct Last { struct Range { unsigned size; } range; unsigned length,revision; };
      Last last{{unsigned(rng()%2)},1,unsigned(rng()%2)};
      const bool same=rng()%2;
      constexpr unsigned header=96, matrixRevision=1;
      if (rng()%2) reference.header[rng()%96]=1;
      const bool expectedHit=same && last.range.size==1 && last.revision==1 &&
          !memcmp(ownerBlock.header,reference.header,96);
""" + extract("      const bool compareHeader =", "      gfx::UniformWriter hw(") + r"""
      memcpy(head,reference.header,96);
""" + extract("      const bool hit = compareHeader", "      // Validate against the unchanged serializer") + r"""
      assert(hit==expectedHit && !memcmp(ownerBlock.header,reference.header,96));
      assert(last.range.size==unsigned(hit) && last.revision==1);
    }
}
"""
with tempfile.TemporaryDirectory() as folder:
    path = Path(folder)
    (path / "cases.cpp").write_text(code, encoding="utf8")
    subprocess.run(["g++", "-O2", "-std=c++20", "cases.cpp", "-o", "cases.exe"], cwd=path, check=True)
    subprocess.run([path.resolve() / "cases.exe"], cwd=path, check=True)
print("Menu coverage and 100000 matrix/header cases passed")
