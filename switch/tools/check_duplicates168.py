"""RL-NX (Stage168): -fno-semantic-interposition is only safe while no strong function of the Aurora or backend
archives is defined twice in the link. Lists strong text symbols defined in more than one place; exits 1 if any."""
from pathlib import Path
import collections, subprocess, sys
R = Path(__file__).resolve().parents[2]
B = R / 'build-switch'
NM = r'C:\devkitPro\devkitA64\bin\aarch64-none-elf-nm.exe'
libs = sorted(p for p in B.rglob('*.a') if not {'tmp', 'pc', 'pcgen', 'pcpgo', 'pcsmp'} & set(p.relative_to(B).parts) and 'deko3d_debug' not in p.name)
flagged = {p for p in libs if p.name in ('libaurora_gx.a', 'libaurora_core.a', 'libmelee_deko.a')}
assert len(flagged) == 3, flagged
where = collections.defaultdict(list)
for p in libs:
    member = ''
    for l in subprocess.run([NM, '--defined-only', str(p)], capture_output=True, text=True).stdout.splitlines():
        f = l.split()
        if len(f) == 1 and l.endswith(':'): member = l[:-1]
        elif len(f) == 3 and f[1] == 'T': where[f[2]].append((p, member))
bad = {k: v for k, v in where.items() if len(v) > 1 and any(p in flagged for p, _ in v)}
for k, v in sorted(bad.items()): print(k, [f'{p.name}:{m}' for p, m in v])
print(f'{len(where)} strong functions in {len(libs)} archives, {len(bad)} flagged duplicates')
sys.exit(bool(bad))
