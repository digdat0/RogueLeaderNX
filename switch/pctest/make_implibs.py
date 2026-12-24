# RL-NX (Stage173): import libraries for the DLLs the PC test program links to. args: <output folder>
import re, subprocess, sys
from pathlib import Path
L = Path('C:/Program Files/LLVM/bin'); dlls = Path(__file__).resolve().parents[3]; out = Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
for n in ('webgpu_dawn', 'SDL3', 'zlib1', 'libpng16'):
    t = subprocess.run([str(L / 'llvm-readobj.exe'), '--coff-exports', str(dlls / f'{n}.dll')], text=True, capture_output=True, check=True).stdout
    names = [x for x in re.findall(r'^\s*Name: (\S+)', t, re.M)]
    (out / f'{n}.def').write_text(f'LIBRARY {n}.dll\nEXPORTS\n' + ''.join(f'  {x}\n' for x in names))
    subprocess.run([str(L / 'llvm-lib.exe'), f'/def:{out / (n + ".def")}', f'/out:{out / (n + ".lib")}', '/machine:x64'], check=True)
    print(n, len(names))
# Aurora names this MSVC-only library but uses nothing from it: an empty archive satisfies the linker.
(out / 'libcomsuppw.a').write_bytes(b'!<arch>\n')
