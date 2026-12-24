"""RL-NX (Stage173): which shader configurations use the matrix pool, answered by the game's own build_shader_info (its text is
compiled into a small host program), so the seed tools never repeat the rule. Terrain-tile shaders exist only for those:
a tile row without the pool makes the game stop at start ("unresolved call target 'tile_word'").
pools(list of PipelineConfig blobs) -> list of bool. Needs the configured PC test program folder build-switch/pc."""
import json, os, subprocess, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]
NINJA = r'C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe'
def pools(blobs):
    src = R / 'extern/aurora/lib/gx/shader_info.cpp'; s = src.read_text(encoding='utf-8')
    e = s.index('\n}\n', s.index('ShaderInfo build_shader_info(const ShaderConfig& config) noexcept {')) + 3
    l = s.index('bool matrix_pool_latched() noexcept {'); assert l < e  # the only change: the pool is on, as in a normal game
    sh = (src.parent / 'attr_fmt.cpp').read_text(encoding='utf-8'); k = sh.rindex('\n', 0, sh.index('color_channel(GXChannelID id) noexcept {')) + 1
    chan = sh[k:sh.index('\n}\n', k) + 3]  # used by build_shader_info, also the game's own text
    prog = s[:l] + 'bool matrix_pool_latched() noexcept { return true; }' + s[s.index('\n}\n', l) + 2:e] + '}\n' \
        '#include <cstdio>\n#include <fcntl.h>\n#include <io.h>\n#include "pipeline.hpp"\n#include "gx_fmt.hpp"\n' \
        'namespace aurora::gx {\n' + chan + '}\nnamespace aurora { AuroraConfig g_config{}; void log_internal(AuroraLogLevel, const char*, const char* m, unsigned) noexcept { fputs(m, stderr); abort(); } }\n' \
        'namespace aurora::gfx { uint32_t align_uniform(uint32_t v) { return (v + 255u) & ~255u; } }\n' \
        'int main() { _setmode(0, _O_BINARY); alignas(16) static aurora::gx::PipelineConfig c; while (fread(&c, sizeof c, 1, stdin) == 1) ' \
        'putchar(aurora::gx::build_shader_info(c.shaderConfig).mtxPool ? \'1\' : \'0\'); }\n'
    D = R / 'build-switch/pc'
    db = json.loads(subprocess.run([NINJA, '-C', str(D), '-t', 'compdb'], capture_output=True, text=True, check=True).stdout)
    cmd = next(e['command'] for e in db if e['file'].replace('\\', '/').endswith('lib/gx/shader_info.cpp') and ' -c ' in e['command'])
    flags = cmd[:cmd.index(' -MD ')] if ' -MD ' in cmd else cmd[:cmd.index(' -o ')]
    with tempfile.TemporaryDirectory(dir=R / 'build-switch/tmp') as t:
        c = Path(t) / 'pool.cpp'; c.write_text(prog, encoding='utf-8'); exe = Path(t) / 'pool.exe'
        subprocess.run(f'{flags} "-I{src.parent}" -DFMT_HEADER_ONLY=1 "{c}" -o "{exe}" -O1 -ffunction-sections -fdata-sections -fuse-ld=lld -static -Wl,--gc-sections -lstdc++ -lwinpthread', cwd=D, check=True, env=dict(os.environ, PATH=r'C:\msys64\ucrt64\bin;' + os.environ['PATH']))
        out = subprocess.run([str(exe)], input=b''.join(blobs), capture_output=True, check=True).stdout.decode()
    assert len(out) == len(blobs), (len(out), len(blobs)); return [c == '1' for c in out]
