# RL-NX (Stage173): sums a sample file by function, old and new side. Time asleep in the system is left out.
# usage: py -3 profile_pc.py <file> [rows] [in=<function>: split that function by the function inlined into it, and line]
import collections, json, re, subprocess, sys
exe = 'E:/Red Two/RL-NX/build-switch/pc/rlnx_pc.exe'
raw = [l.split() for l in open(sys.argv[1]) if l.endswith('\n')]
raw = [r for r in raw if len(r) >= 2]
lib = {r[1]: r[2] for r in raw if len(r) > 2}
# system calls: the instruction after `syscall` in ntdll/win32u; the thread is waiting there, not computing
stops = collections.Counter(lib[r[1]] for r in raw if r[1] in lib and re.match(r'(ntdll|win32u)', lib[r[1]]))
asleep = {k for k, v in stops.items() if v > .02 * len(raw)}
rows = [(r[0], r[1]) for r in raw if lib.get(r[1]) not in asleep]
addrs = sorted({a for _, a in rows if a not in lib})
out = subprocess.run(['C:/Program Files/LLVM/bin/llvm-symbolizer.exe', f'--obj={exe}', '--output-style=JSON', '--demangle'],
                     input='\n'.join('0x' + a for a in addrs), text=True, capture_output=True).stdout.splitlines()
frames = {}
for a, l in zip(addrs, out):
    frames[a] = json.loads(l).get('Symbol') or [{'FunctionName': '?', 'FileName': '', 'Line': 0}]
n = collections.Counter(side for side, _ in rows)
of = next((a[3:] for a in sys.argv if a.startswith('in=')), None)
c = collections.Counter()
for side, a in rows:
    if a in lib: name = 'library ' + lib[a].split('+')[0]
    else: name = frames[a][-1]['FunctionName']
    if of:
        if of not in name: continue
        f = frames[a]; o = f[-1]; i = f[-2]['FunctionName'] if len(f) > 1 else ''
        name = f"{re.split(r'[/' + chr(92) * 2 + ']', o['FileName'])[-1]}:{o['Line']} {i}"
    c[side, name] += 1
keys = collections.Counter()
for (side, f), v in c.items(): keys[f] += v
print(f'samples {len(raw)}, computing {100 * len(rows) / max(1, len(raw)):.0f}%, old {n["0"]} new {n["1"]}')
for f, v in keys.most_common(int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 40):
    print(f'{100 * v / len(rows):6.2f}%  old {100 * c["0", f] / max(1, n["0"]):6.2f}  new {100 * c["1", f] / max(1, n["1"]):6.2f}  {f[:120]}')
