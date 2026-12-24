# RL-NX (Stage173): the game thread's time by guest call tree, from R2_SAMPLE_FILE.stack (new side only when R2_COMPARE ran).
# usage: py -3 calls_pc.py <file.stack> [ms per frame] [min share %] [from=<address>: the tree below that function]
import bisect, collections, re, sys
root = 'E:/Red Two/RL-NX/'
starts = sorted(int(l.split()[0], 16) for l in open(root + 'build-switch/gen/functions.txt') if re.match(r'[0-9A-Fa-f]{8}\b', l))
names = {int(m[1], 16): m[2] for m in (re.match(r'([0-9A-Fa-f]{8})\s+(\S+)', l) for l in open(root + 'config/GSWE64/symbols.txt', encoding='utf8')) if m}
def fn(a):
    i = bisect.bisect_right(starts, a) - 1
    return starts[i] if i >= 0 else 0
def nm(a): return f'{a:08X} {names.get(a, "")}'
ms = float(sys.argv[2]) if len(sys.argv) > 2 else 100.; least = float(sys.argv[3]) if len(sys.argv) > 3 else 1.
top = next((int(a[5:], 16) for a in sys.argv if a.startswith('from=')), None)
rows = [l.split() for l in open(sys.argv[1]) if l.endswith('\n')]
rip = collections.Counter(r[1] for r in rows); asleep = {k for k, v in rip.items() if v > .02 * len(rows) and int(k, 16) >> 32 != 1}
rows = [r for r in rows if r[1] not in asleep and r[0] == '1']
incl = collections.Counter(); tree = collections.Counter()
for r in rows:
    path = []
    for a in reversed([int(x, 16) for x in r[2:]]):
        f = fn(a - 4)
        if not path or path[-1] != f: path.append(f)
    for f in set(path): incl[f] += 1
    if top is not None:
        if top not in path: continue
        path = path[path.index(top):]
    for d in range(1, len(path) + 1): tree[tuple(path[:d])] += 1
n = max(1, len(rows)); print(f'{n} samples; ms per frame of {ms}')
def show(p, d):
    if 100 * tree[p] / n < least or d > 14: return
    print(f'{ms * tree[p] / n:6.2f} {"  " * d}{nm(p[-1])}')
    for q in sorted((q for q in kids[p]), key=lambda q: -tree[q]): show(q, d + 1)
kids = collections.defaultdict(list)
for p in tree: kids[p[:-1]].append(p)
for p in sorted(kids[()], key=lambda q: -tree[q]): show(p, 0)
print('--- inclusive'); [print(f'{ms * v / n:6.2f} {nm(f)}') for f, v in incl.most_common(45)]
if 'host' in sys.argv:  # what the host was executing inside `from`
    import json, subprocess
    c = collections.Counter()
    for r in rows:
        if top is None or top in {fn(int(x, 16) - 4) for x in r[2:]}: c[r[1]] += 1
    a = [k for k in c if int(k, 16) >> 32 == 1]
    o = subprocess.run(['C:/Program Files/LLVM/bin/llvm-symbolizer.exe', '--obj=' + root + 'build-switch/pc/rlnx_pc.exe', '--output-style=JSON', '--demangle'], input='\n'.join('0x' + k for k in a), text=True, capture_output=True).stdout.splitlines()
    s = {k: (json.loads(l).get('Symbol') or [{'FunctionName': '?'}])[-1]['FunctionName'].replace('rt::', '').split('(rt')[0].split('(Ctx')[0][:70] for k, l in zip(a, o)}
    h = collections.Counter()
    for k, v in c.items(): h[s.get(k, 'library')] += v
    print('--- host'); [print(f'{ms * v / n:6.2f} {f}') for f, v in h.most_common(30)]
